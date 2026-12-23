#include "wmbus_decoder.h"
#include "nvs_config.h"
#include "meter_total.h"
#include "mqtt_pub.h"
#include "esphome_api.h"
#include "history.h"
#include "led_rx.h"
#include "sih_wd.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"     // beta378: kolejka ramek
#include "freertos/task.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "WMBUS";

// Odczyty dla API i historii są wyciągane przez meter_total.  Pełne wsparcie
// kolejnych sterowników można dodawać właśnie do tego komponentu.

static meter_data_t  s_meters[MAX_ACTIVE_METERS] = {0};
static int           s_meter_count = 0;

// Rejestr WSZYSTKICH uslyszanych ID. s_meters[] ma MAX_ACTIVE_METERS slotow
// (pelne dane pol), a w eterze slychac tez liczniki sasiadow - System pokazywal
// wiec zanizona liczbe. Tu trzymamy same identyfikatory z czasem ostatniej
// ramki: seen_t to 9 B napisu + 3 B dopelnienia + 4 B uint32 = 16 B,
// czyli 64 x 16 = 1024 B w .bss. Po zapelnieniu tablicy seen_add() nadpisuje
// wpis najdawniej slyszany - odbior i historia dzialaja dalej bez zmian,
// nasyca sie tylko sama liczba na ekranie System.
#define MAX_SEEN_IDS 64
// Licznik "znika" z zestawienia, gdy nie odezwie sie przez ten czas. Bez tego
// wartosc tylko rosla i po testach w innej lokalizacji wisiala na maksimum.
// 6 h jest bezpieczne nawet dla licznikow nadajacych raz na godzine.
#define SEEN_TTL_MS (6UL * 3600UL * 1000UL)

typedef struct {
    char     id[9];
    uint32_t last_ms;   // uptime ostatniej ramki
} seen_t;
static seen_t        s_seen[MAX_SEEN_IDS];
static int           s_seen_used = 0;   // ile pozycji tablicy jest w uzyciu

static void seen_add(const char *id_hex) {
    if (!id_hex || !id_hex[0]) return;
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    for (int i = 0; i < s_seen_used; i++)
        if (strcasecmp(s_seen[i].id, id_hex) == 0) { s_seen[i].last_ms = now_ms; return; }
    if (s_seen_used < MAX_SEEN_IDS) {
        snprintf(s_seen[s_seen_used].id, sizeof(s_seen[0].id), "%.8s", id_hex);
        s_seen[s_seen_used].last_ms = now_ms;
        s_seen_used++;
        return;
    }
    // Tablica pelna - nadpisz najdawniej slyszany wpis.
    int oldest = 0;
    for (int i = 1; i < MAX_SEEN_IDS; i++)
        if ((uint32_t)(now_ms - s_seen[i].last_ms) > (uint32_t)(now_ms - s_seen[oldest].last_ms))
            oldest = i;
    snprintf(s_seen[oldest].id, sizeof(s_seen[0].id), "%.8s", id_hex);
    s_seen[oldest].last_ms = now_ms;
}
static SemaphoreHandle_t s_mutex = NULL;

// Bufor pierścieniowy surowych ramek
// Bufor podgladu ramek (20 x 272 B = 5,4 KB) alokowany PRZY PIERWSZEJ RAMCE, nie w .bss -
// nie obciaza startu, gdy najwiecej RAM potrzebuja WiFi/OTA.
static raw_frame_t  *s_raw = NULL;
static int           s_raw_head  = 0;   // następny indeks do zapisu
static int           s_raw_count = 0;   // ile ramek w buforze (max MAX_RAW_FRAMES)

static void store_raw_frame(const wmbus_frame_t *frame) {
    if (!s_raw) {
        s_raw = calloc(MAX_RAW_FRAMES, sizeof(raw_frame_t));
        if (!s_raw) return;   // brak RAM - pomijamy podglad ramek (odbior dziala dalej)
    }
    raw_frame_t *r = &s_raw[s_raw_head];
    size_t n = frame->len;
    if (n > MAX_RAW_BYTES) n = MAX_RAW_BYTES;
    // Kopia binarna - bez konwersji na tekst. To goraca sciezka, wolana dla
    // KAZDEJ odebranej ramki, wiec memcpy jest tu takze szybsze niz petla hex.
    memcpy(r->data, frame->data, n);
    r->len   = (uint16_t)n;
    r->rssi  = frame->rssi;
    r->lqi   = frame->lqi;
    r->ts_ms = (uint32_t)(esp_timer_get_time() / 1000);
    time_t now = time(NULL);
    r->ts_unix = (now > 1700000000) ? (uint32_t)now : 0;  // tylko gdy czas zsynchronizowany (SNTP)

    s_raw_head = (s_raw_head + 1) % MAX_RAW_FRAMES;
    if (s_raw_count < MAX_RAW_FRAMES) s_raw_count++;
}

// Parsuj ID licznika z ramki wMbus (bajty 4-7, little-endian BCD)
static void parse_meter_id(const uint8_t *data, char *out, size_t out_len) {
    if (out_len > 0) out[0] = 0;   // wynik zawsze zdefiniowany (strlen u wolajacego)
    if (data[0] < 0x0C) return; // za krótka ramka
    snprintf(out, out_len, "%02x%02x%02x%02x",
             data[7], data[6], data[5], data[4]);
}

static bool c1_is_own(const char *id);

static meter_data_t *find_or_create(const char *id_hex) {
    for (int i = 0; i < s_meter_count; i++) {
        if (strcmp(s_meters[i].id_hex, id_hex) == 0)
            return &s_meters[i];
    }
    meter_data_t *m = NULL;
    if (s_meter_count < MAX_ACTIVE_METERS) {
        m = &s_meters[s_meter_count++];
    } else {
        // beta463: w bloku miejsca moga zajac same liczniki sasiadow. Wlasny
        // licznik (przypiety albo z kluczem) dostaje wtedy miejsce obcego,
        // ktory milczy najdluzej - inaczej nie pojawial sie w panelu.
        if (!c1_is_own(id_hex)) return NULL;
        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        for (int i = 0; i < s_meter_count; i++) {
            if (c1_is_own(s_meters[i].id_hex)) continue;
            if (!m || (uint32_t)(now_ms - s_meters[i].last_seen) > (uint32_t)(now_ms - m->last_seen))
                m = &s_meters[i];
        }
        if (!m) return NULL;
        free(m->fields);
    }
    memset(m, 0, sizeof(meter_data_t));
    strlcpy(m->id_hex, id_hex, sizeof(m->id_hex));
    return m;
}

static void add_field(meter_data_t *m, const char *field,
                      float value, const char *unit) {
    // Znajdź istniejące pole lub dodaj nowe
    for (int i = 0; i < m->field_count; i++) {
        if (strcmp(m->fields[i].field, field) == 0) {
            m->fields[i].value = value;
            return;
        }
    }
    if (m->field_count >= MAX_METER_VALUES) return;
    if (m->field_count >= m->field_cap) {
        // beta460: tablica pol rosnie po 4 - tyle, ile licznik naprawde nadaje.
        int cap = m->field_cap + 4;
        if (cap > MAX_METER_VALUES) cap = MAX_METER_VALUES;
        meter_field_t *nf = realloc(m->fields, (size_t)cap * sizeof(meter_field_t));
        if (!nf) return;
        m->fields = nf;
        m->field_cap = (uint8_t)cap;
    }
    meter_field_t *f = &m->fields[m->field_count++];
    strlcpy(f->field, field, sizeof(f->field));
    strlcpy(f->unit,  unit,  sizeof(f->unit));
    f->value = value;
}

// Mapuj typ z konfiguracji na nazwę
static void apply_config(meter_data_t *m) {
    const sih_config_t *cfg = nvs_config_ptr();
    for (int i = 0; i < cfg->meter_count; i++) {
        if (strcasecmp(cfg->meters[i].id_hex, m->id_hex) == 0) {
            // beta363: pusty typ w konfiguracji NIE kasuje typu rozpoznanego
            // z ramki. Wpis bez typu powstaje przy samym zapisie klucza AES.
            if (cfg->meters[i].type[0])
                strlcpy(m->type, cfg->meters[i].type, sizeof(m->type));
            strlcpy(m->name, cfg->meters[i].name, sizeof(m->name));
            return;
        }
    }
    // Nieznany licznik — ustaw ID jako nazwę
    if (strlen(m->name) == 0) strlcpy(m->name, m->id_hex, sizeof(m->name));
}

// Zwraca zapisany klucz AES dla licznika albo pusty napis.  Dekoder i
// historia muszą korzystać z identycznego klucza; inaczej API mogłoby
// pokazywać inne dane niż te zapisane na flashu.
static const char *meter_key_for_id(const char *id_hex) {
    const sih_config_t *cfg = nvs_config_ptr();
    for (int i = 0; i < cfg->meter_count; i++) {
        if (strcasecmp(cfg->meters[i].id_hex, id_hex) == 0)
            return cfg->meters[i].key;
    }
    return "";
}

// Dekoduje pola obsługiwane przez meter_total.  Ten sam ekstraktor zasila
// trwałą historię, dzięki czemu /api/meters nie jest już atrapą z samym RSSI.
// Zwraca true, gdy udało się rozpoznać poprawne ID ramki; brak pól oznacza np.
// nieobsługiwany typ licznika albo brak klucza AES.
// beta378: fields/out_nf/out_kind - gotowa tablica pol dla wolajacego, zeby
// historia nie musiala drugi raz deszyfrowac tej samej ramki.
static bool decode_frame(const uint8_t *data, size_t len, meter_data_t *out,
                         mtf_field_t *fields, int *out_nf, int *out_kind) {
    if (len < 12) return false;

    char id[12];
    parse_meter_id(data, id, sizeof(id));
    if (strlen(id) == 0) return false;

    strlcpy(out->id_hex, id, sizeof(out->id_hex));
    out->valid = true;

    // Medium jest w adresie DLL, w bajcie 9 (bajt 3 należy do producenta).
    uint8_t medium = data[9];
    switch (medium) {
        case 0x02: strlcpy(out->type, "electricity", sizeof(out->type)); break;
        case 0x03:
        case 0x0C: strlcpy(out->type, "gas",         sizeof(out->type)); break;
        case 0x04:
        case 0x0A:
        case 0x0B:
        case 0x0D: strlcpy(out->type, "heat",        sizeof(out->type)); break;
        // 0x06 woda ciepla, 0x07 woda, 0x16 woda zimna (standard),
        // 0x62/0x72 warianty Techem (ciepla/zimna) - bez nich licznik Techem
        // mial typ "unknown" mimo poprawnie zdekodowanego stanu.
        case 0x06:
        case 0x07:
        case 0x16:
        case 0x62:
        case 0x72: strlcpy(out->type, "water",       sizeof(out->type)); break;
        default:   strlcpy(out->type, "unknown",     sizeof(out->type)); break;
    }

    // beta363: nazwa sterownika ma pierwszenstwo nad samym medium - niesie
    // MODEL, wiec panel pokaze "Techem MK Radio 4 (woda)" zamiast ogolnego
    // "Licznik wody", a ikone dobierze po nazwie sterownika tak samo jak dla
    // IZAR-a. Zgadywanki konczace sie znakiem zapytania ("woda?", "gaz?")
    // pomijamy - dla nich medium jest lepszym zrodlem.
    const char *drv = meter_total_driver_name(data, len);
    if (drv && drv[0] && !strchr(drv, '?')) {
        strlcpy(out->type, drv, sizeof(out->type));
    } else if (drv && strcmp(drv, "techem?") == 0 &&
               strcmp(out->type, "unknown") == 0) {
        // Techem o medium spoza tabeli. Nie rozrozniamy cieplej i zimnej wody -
        // kazdy rozpoznany Techem to licznik wody i taka ma dostac ikone.
        strlcpy(out->type, "techem", sizeof(out->type));
    }

    int kind = 0;
    int nf = meter_total_extract_fields(data, len, meter_key_for_id(id),
                                        fields, MTF_MAX_FIELDS, &kind);
    // beta460: pola trafiaja do slotu licznika wprost z fields[] (bez kopii
    // w tymczasowym meter_data_t na stosie).
    *out_nf = nf;
    *out_kind = kind;

    return true;
}

// beta378: kolejka ramek miedzy taskiem radia a obrobka. Glebokosc 6: przy
// jednej ramce na minute z licznika to zapas na najdluzszy zastoj (save_meter
// dla kilkunastu pol, ~1 s), a przy sasiadach w eterze - na ich naklad.
#define FRAME_Q_LEN 6
#define FRAME_Q_C1_MIN_FREE 3
static QueueHandle_t s_frame_q = NULL;
static volatile uint32_t s_frames_dropped = 0;
static void process_frame(const wmbus_frame_t *frame);

static void worker_task(void *arg) {
    (void)arg;
    static wmbus_frame_t frame;       // 520 B - statyczny, nie na stosie
    int cnt = 0;
    while (1) {
        // beta436: czekamy najwyzej 5 s, zeby straznik widzial, ze zadanie zyje
        sih_wd_worker_stage(NULL);
        sih_wd_worker_alive();
        if (xQueueReceive(s_frame_q, &frame, pdMS_TO_TICKS(5000)) != pdTRUE) continue;
        process_frame(&frame);
        // Ta sama diagnostyka co w rx_task: minimalny wolny stos co 50 ramek.
        // Stos 8 KB jest dobrany z zapasem; te liczby pozwola go przyciac.
        if (++cnt % 50 == 0) {
            UBaseType_t hw = uxTaskGetStackHighWaterMark(NULL);
            ESP_LOGI(TAG, "wmbus_work min. wolny stos: %u B, odrzuconych ramek: %u",
                     (unsigned)(hw * sizeof(StackType_t)), (unsigned)s_frames_dropped);
        }
    }
}

void wmbus_decoder_init(void) {
    s_mutex = xSemaphoreCreateMutex();
    s_frame_q = xQueueCreate(FRAME_Q_LEN, sizeof(wmbus_frame_t));
    if (!s_frame_q) {
        ESP_LOGE(TAG, "brak RAM na kolejke ramek - odbior nie ruszy");
        return;
    }
    // Priorytet 6: ponizej radia (7), powyzej HTTP, MQTT i e-inka - ramka ma
    // trafic do historii szybciej, niz panel zdazy o nia zapytac.
    xTaskCreate(worker_task, "wmbus_work", 8192, NULL, 6, NULL);
    ESP_LOGI(TAG, "Dekoder wMbus gotowy (kolejka %d ramek)", FRAME_Q_LEN);
}

// --- FAZA 4a-1: CRC-16/EN13757 per-block WARN-ONLY -------------------------
// Standard EN 13757-4 wMbus: ramka jest podzielona na bloki, kazdy z wlasnym CRC.
// - Block 1: 10 bajtow danych (L + C + M + A) + 2 bajty CRC = 12 na "wire"
// - Block 2..N-1: 16 bajtow danych + 2 CRC = 18 na "wire"
// - Ostatni: 1..16 bajtow + 2 CRC
// CRC-16/EN13757: poly 0x3D65, init 0x0000, RefIn=false, RefOut=false, XorOut=0xFFFF.
// Byte order na wire: MSB pierwszy.
//
// TRYB WARN-ONLY: liczy CRC per-block i loguje mismatch (przy silnym zakloceniu
// radia widac ile ramek jest uszkodzonych), ALE nie odrzuca ramki - nadal
// idzie do meter_total i history. Powod: nie wszystkie liczniki w praktyce
// nadaja idealnie CRC-poprawne, a bez pewnosci ze zero % Twoich licznikow
// nadaje "poza standardem" wolimy dane niz brak danych. Po tygodniu obserwacji
// mozna przelaczyc w strict-mode (odrzucanie).
static uint16_t wmbus_crc16_en13757(const uint8_t *data, size_t len) {
    uint16_t crc = 0x0000;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x3D65) : (uint16_t)(crc << 1);
        }
    }
    return crc ^ 0xFFFF;
}

static void wmbus_check_block_crc_warn(const uint8_t *data, size_t len, const char *id_hex) {
    if (!data || len < 12) return;
    size_t pos = 0;
    int block_num = 0;
    int blocks_ok = 0, blocks_fail = 0;
    while (pos + 2 <= len) {
        // Rozmiar danych w tym bloku (bez CRC).
        size_t data_size;
        if (block_num == 0) {
            data_size = 10;
        } else {
            size_t remaining = len - pos - 2;   // co zostalo minus miejsce na CRC
            data_size = (remaining > 16) ? 16 : remaining;
        }
        if (data_size == 0) break;
        if (pos + data_size + 2 > len) break;   // niekompletny blok - nie licz

        uint16_t crc_calc  = wmbus_crc16_en13757(data + pos, data_size);
        uint16_t crc_frame = ((uint16_t)data[pos + data_size] << 8) |
                              (uint16_t)data[pos + data_size + 1];
        if (crc_calc == crc_frame) {
            blocks_ok++;
        } else {
            blocks_fail++;
            ESP_LOGW(TAG, "Ramka %s: CRC blok %d ZLY (calc=0x%04X vs frame=0x%04X, off=%u data=%uB) - PRZEPUSZCZONA (warn-only)",
                     id_hex, block_num, crc_calc, crc_frame,
                     (unsigned)pos, (unsigned)data_size);
        }
        pos += data_size + 2;
        block_num++;
    }
    if (blocks_fail > 0) {
        ESP_LOGW(TAG, "Ramka %s: %d/%d blokow CRC zle - ramka moze zawierac smieci",
                 id_hex, blocks_fail, blocks_ok + blocks_fail);
    }
}


// Sprawdza czy ramka jest zaszyfrowana (na podstawie CI-field i tpl-cfg)
// oraz czy dla danego ID jest zapisany klucz w konfiguracji.
// UWAGA: ramka z eteru zawiera CRC blokow (CI jest na [12], nie [10]),
// a tryb szyfrowania to bity 8-12 slowa CFG - cala logika (usuwanie CRC,
// naglowek krotki/dlugi, wykrywanie payloadu juz jawnego 2F2F) jest
// w meter_total_needs_key(), przetestowanym na wektorach wmbusmeters.
static void check_encryption_key(const uint8_t *data, size_t len, const char *id) {
    if (!meter_total_needs_key(data, len)) return;

    // Sprawdz czy jest klucz w konfiguracji dla tego ID
    const sih_config_t *cfg = nvs_config_ptr();
    bool has_key = false;
    for (int i = 0; i < cfg->meter_count; i++) {
        if (strcasecmp(cfg->meters[i].id_hex, id) == 0) {
            if (strlen(cfg->meters[i].key) >= 32) has_key = true;
            break;
        }
    }
    if (!has_key) {
        ESP_LOGW(TAG, "Licznik %s jest ZASZYFROWANY (AES) - podaj klucz w zakladce Liczniki", id);
    }
}

// beta378: wolane z rx_task. Robi TYLKO kopie ramki do kolejki i wraca -
// radio ma byc z powrotem przy FIFO zanim nadejdzie kolejna ramka. Wszystko,
// co trwa (log przez UART, AES, flash, MQTT), dzieje sie w worker_task.
void wmbus_decoder_on_frame(const wmbus_frame_t *frame) {
    if (!frame || frame->len < 12) return;
    // Ochrona przed wywolaniem callbacku PRZED wmbus_decoder_init() -
    // kolejnosc bootu w app_main: cc1101_start_receive jest po init, ale
    // gdyby ktos to kiedys przestawil, xQueueSend(NULL) wywali system.
    if (!s_mutex || !s_frame_q) return;
    // beta430: liczniki C1 nadaja nawet co 16 s - nie moga zapchac kolejki
    // ramkom T1. Gdy obrobka nie nadaza, ramki C1 odpadaja jako pierwsze.
    if (frame->mode_c && uxQueueSpacesAvailable(s_frame_q) < FRAME_Q_C1_MIN_FREE) return;
    if (xQueueSend(s_frame_q, frame, 0) != pdTRUE) {
        // Kolejka pelna = obrobka nie nadaza od 6 ramek. Nie czekamy - lepiej
        // stracic te ramke niz zablokowac radio i stracic kilka nastepnych.
        s_frames_dropped++;
        static uint32_t s_last_warn_ms = 0;
        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if (now_ms - s_last_warn_ms > 60000) {
            s_last_warn_ms = now_ms;
            ESP_LOGW(TAG, "Kolejka ramek pelna - odrzucono (razem %u)",
                     (unsigned)s_frames_dropped);
        }
    }
}

// beta430: ochrona licznikow T1 przed ruchem C1. Sloty s_meters[] zajmuje ten,
// kto odezwie sie pierwszy, a bufor ramek ma 40 pozycji - sasiedzi C1 nadajacy
// co 16 s wypchneliby z panelu wolniejsze liczniki T1. Dlatego:
// - obcy licznik C1 dostaje slot tylko do limitu C1_MAX_SLOTS,
// - ramki C1 sa przerzedzane: wlasne (klucz/dashboard) co minute, obce co 5 min.
#define C1_MAX_SLOTS     8
#define C1_OWN_EVERY_MS  60000u
#define C1_OTHER_EVERY_MS 300000u
static bool c1_is_own(const char *id) {
    if (nvs_config_is_pinned(id)) return true;
    const sih_config_t *cfg = nvs_config_ptr();
    for (int i = 0; i < cfg->meter_count; i++)
        if (strcasecmp(cfg->meters[i].id_hex, id) == 0) return true;
    return false;
}
static bool c1_frame_wanted(const char *id) {
    bool own = c1_is_own(id);
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    bool in_slot = false, want = true;
    int c1_slots = 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < s_meter_count; i++) {
        if (s_meters[i].mode_c) c1_slots++;
        if (strcmp(s_meters[i].id_hex, id) == 0) {
            in_slot = true;
            want = (uint32_t)(now_ms - s_meters[i].last_seen) >=
                   (own ? C1_OWN_EVERY_MS : C1_OTHER_EVERY_MS);
        }
    }
    xSemaphoreGive(s_mutex);
    if (!in_slot && !own && (c1_slots >= C1_MAX_SLOTS || s_meter_count >= MAX_ACTIVE_METERS)) want = false;
    return want;
}

// Pelna obrobka jednej ramki - na worker_task, nigdy na tasku radia.
static void process_frame(const wmbus_frame_t *frame) {
    if (frame->mode_c) {
        char c1_id[12];
        parse_meter_id(frame->data, c1_id, sizeof(c1_id));
        if (!c1_id[0]) return;
        sih_wd_worker_stage("filtr C1");
        if (!c1_frame_wanted(c1_id)) { seen_add(c1_id); return; }
    }

    // Blysk diody RX: domyslnie przy KAZDYM telegramie; w trybie
    // "tylko dashboard" wylacznie gdy ramka pochodzi od licznika
    // przypietego do dashboardu.
    {
        char blink_id[12];
        parse_meter_id(frame->data, blink_id, sizeof(blink_id));
        if (!nvs_config_led_only_pinned() || nvs_config_is_pinned(blink_id))
            led_rx_blink();
    }

    int maxb = (int)frame->len;
    if (maxb > 290) maxb = 290;  // zabezpieczenie bufora

    // Wersja ze spacjami - czytelna w logach.
    // beta378: tablica nibbli zamiast snprintf na kazdy bajt - to samo wyjscie,
    // ~10x mniej pracy; przy 290 bajtach snprintf bylo wolane 580 razy na ramke.
    static const char HEXU[] = "0123456789ABCDEF";
    static const char HEXL[] = "0123456789abcdef";
    char hex_log[900];
    {
        int p = 0;
        for (int i = 0; i < maxb; i++) {
            uint8_t b = frame->data[i];
            hex_log[p++] = HEXU[b >> 4];
            hex_log[p++] = HEXU[b & 0x0F];
            hex_log[p++] = ' ';
        }
        hex_log[p] = 0;
    }
    // ID licznika i sterownik od razu w naglowku - bez tego przy kilkudziesieciu
    // licznikach w zasiegu nie da sie rozpoznac, czyja jest ktora ramka.
    char id_log[12] = "????????";
    parse_meter_id(frame->data, id_log, sizeof(id_log));
    if (!id_log[0]) snprintf(id_log, sizeof(id_log), "????????");
    ESP_LOGI(TAG, "Ramka [%d B] %s/%s RSSI:%ddBm: %s",
             (int)frame->len, id_log,
             meter_total_driver_name(frame->data, frame->len),
             frame->rssi, hex_log);

    // Wersja bez spacji + gotowy link do analizatora wmbusmeters.org
    // (wmbusmeters sam usuwa CRC blokow, wiec podajemy surowa ramke z CRC)
    char hex_raw[600];
    {
        int p = 0;
        for (int i = 0; i < maxb; i++) {
            uint8_t b = frame->data[i];
            hex_raw[p++] = HEXL[b >> 4];
            hex_raw[p++] = HEXL[b & 0x0F];
        }
        hex_raw[p] = 0;
    }
    ESP_LOGI(TAG, "  -> https://wmbusmeters.org/analyze/%s", hex_raw);

    // FAZA 4a-1: weryfikacja CRC-16/EN13757 per-block (WARN-ONLY - nie odrzuca).
    // Warning w logu = ramka miala uszkodzony blok, oznacza zakłocenia radiowe
    // albo licznik nadaje niestandardowo. Warto obserwowac przez tydzien i
    // ewentualnie przelaczyc w strict-mode (odrzucanie) w kolejnej fazie.
    wmbus_check_block_crc_warn(frame->data, frame->len, id_log);

    // Zachowaj surową ramkę do bufora (nawet jeśli dekoder jej nie rozpozna)
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    sih_wd_worker_stage("bufor ramek");
    store_raw_frame(frame);
    xSemaphoreGive(s_mutex);

    meter_data_t tmp = {0};
    tmp.rssi = frame->rssi;
    tmp.last_seen = (uint32_t)(esp_timer_get_time() / 1000);
    time_t frame_time = time(NULL);
    tmp.last_seen_unix = (frame_time > 1700000000) ? (uint32_t)frame_time : 0;

    // beta378: pola z ramki wyciagane RAZ - decode_frame oddaje je tutaj,
    // a blok historii ponizej korzysta z nich wprost.
    mtf_field_t fields[MTF_MAX_FIELDS];
    int nf = 0, kind = 0;
    sih_wd_worker_stage("dekodowanie");
    if (!decode_frame(frame->data, frame->len, &tmp, fields, &nf, &kind)) {
        ESP_LOGW(TAG, "Nie można zdekodować ramki");
        return;
    }

    seen_add(tmp.id_hex);   // licz KAZDY uslyszany licznik, nie tylko 8 aktywnych

    // Sygnalizuj w logach jesli licznik zaszyfrowany a brak klucza
    sih_wd_worker_stage("konfiguracja");
    check_encryption_key(frame->data, frame->len, tmp.id_hex);

    // --- HISTORIA 24/7: wyciagnij wszystkie pola i zapisz sledzone ---
    {
        time_t now = time(NULL);
        uint32_t ts_unix = (now > 1700000000) ? (uint32_t)now : 0;
        if (ts_unix) {
            // beta378: dotad w tym miejscu bylo DRUGIE meter_total_extract_fields
            // na te sama ramke (AES + DIF/VIF od nowa). Pola juz mamy z decode_frame.
            bool mq_any = false;
            for (int i = 0; i < nf; i++) {
                // zapis tylko sledzonych pol (filtr w history_on_field)
                sih_wd_worker_stage("historia");
                history_on_field(tmp.id_hex, fields[i].field, fields[i].value,
                                 kind, fields[i].cumulative, ts_unix);
                // Publikacja przez MQTT - kolejkuje i wraca, nie blokuje odbioru.
                sih_wd_worker_stage("MQTT");
                if (mqtt_pub_field(tmp.id_hex, fields[i].field, fields[i].value,
                                   fields[i].unit, frame->rssi, kind))
                    mq_any = true;
                // beta390: to samo pole dla Home Assistanta przez API ESPHome.
                sih_wd_worker_stage("ESPHome");
                esphome_api_field(tmp.id_hex, fields[i].field, fields[i].value,
                                  fields[i].unit, kind);
            }
            // beta389: RSSI tylko dla licznikow, z ktorych cos publikujemy.
            sih_wd_worker_stage("MQTT RSSI");
            if (mq_any) mqtt_pub_rssi(tmp.id_hex, frame->rssi);
        }
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    sih_wd_worker_stage("lista licznikow");
    meter_data_t *m = find_or_create(tmp.id_hex);
    if (m) {
        m->rssi      = tmp.rssi;
        m->last_seen = tmp.last_seen;
        m->last_seen_unix = tmp.last_seen_unix;
        m->valid     = true;
        m->mode_c    = frame->mode_c != 0;
        // beta363: typ rozpoznany z ramki. Dotad NIE byl przepisywany z tmp,
        // wiec trwaly slot mial typ wylacznie z konfiguracji - a licznik bez
        // zapisanego klucza AES (np. Techem) szedl do panelu z pustym typem
        // i dostawal ikone ze znakiem zapytania.
        if (tmp.type[0]) strlcpy(m->type, tmp.type, sizeof(m->type));
        for (int i = 0; i < nf; i++)
            add_field(m, fields[i].field, (float)fields[i].value, fields[i].unit);
        apply_config(m);
    }
    xSemaphoreGive(s_mutex);
}

int wmbus_decoder_get_count(void) { return s_meter_count; }

int wmbus_decoder_get_seen_count(void) {
    // Licz tylko te, ktore odezwaly sie w ostatnich SEEN_TTL_MS.
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    int n = 0;
    for (int i = 0; i < s_seen_used; i++)
        if ((uint32_t)(now_ms - s_seen[i].last_ms) <= SEEN_TTL_MS) n++;
    return n;
}

// FAZA 7: kasuje z s_meters[] i s_seen[] liczniki ktore NIE sa dodane do
// konfiguracji ani sledzone w historii. Uzyteczne przy zmianie lokalizacji
// modulu (inkasent) - kasuje sasiadow z eteru, wlasne liczniki zostaja.
int wmbus_decoder_clear_untracked(void) {
    if (!s_mutex) return 0;

    // beta344: zachowujemy WYLACZNIE liczniki przypiete do dashboardu.
    // Wczesniej wpis chronil takze zapisany klucz AES i sledzenie w historii -
    // przez to po "Wymaz liste" lista odbudowywala sie w sekunde z zachowanych
    // ramek i wygladalo to jak brak reakcji na przycisk. Teraz lista zostaje
    // pusta (poza przypietymi) az do nastepnej ramki. Nic sie nie gubi: klucze
    // siedza w NVS, historia na flashu, a licznik wraca na liste sam, gdy nada.
    // nvs_config_is_pinned czyta kopie konfiguracji w RAM i nie bierze zadnego
    // mutexa, wiec bezpiecznie wolac je pod s_mutex.
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int cleared = 0;

    // Kompresja s_meters[] od tylu - jesli i-ty nie jest przypiety,
    // przesun ostatni na jego miejsce i zmniejsz licznik.
    for (int i = s_meter_count - 1; i >= 0; i--) {
        bool keep = nvs_config_is_pinned(s_meters[i].id_hex);
        if (!keep) {
            free(s_meters[i].fields);   // beta460: pola na stercie
            if (i != s_meter_count - 1)
                s_meters[i] = s_meters[s_meter_count - 1];
            memset(&s_meters[s_meter_count - 1], 0, sizeof(meter_data_t));
            s_meter_count--;
            cleared++;
        }
    }

    // Analogicznie dla s_seen[] (surowa lista widzianych ID)
    for (int i = s_seen_used - 1; i >= 0; i--) {
        bool keep = nvs_config_is_pinned(s_seen[i].id);
        if (!keep) {
            if (i != s_seen_used - 1)
                s_seen[i] = s_seen[s_seen_used - 1];
            memset(&s_seen[s_seen_used - 1], 0, sizeof(seen_t));
            s_seen_used--;
            cleared++;
        }
    }

    // FAZA 7 fix: rowniez wyczysc s_raw[] (surowe ramki - z tej listy panel
    // Liczniki dekoduje wykryte liczniki po stronie przegladarki). Bez tego
    // panel dalej pokazywalby wszystkie liczniki. Ring buffer - kompresja
    // przez tymczasowy bufor: zebrac zachowane, przepisac od poczatku ringa.
    if (s_raw && s_raw_count > 0) {
        raw_frame_t *tmp = calloc(s_raw_count, sizeof(raw_frame_t));
        if (tmp) {
            int kept = 0;
            for (int i = 0; i < s_raw_count; i++) {
                int phys = (s_raw_head - s_raw_count + i + 2 * MAX_RAW_FRAMES) % MAX_RAW_FRAMES;
                char id[12] = "";
                parse_meter_id(s_raw[phys].data, id, sizeof(id));
                bool keep = (id[0] && nvs_config_is_pinned(id));
                if (keep) tmp[kept++] = s_raw[phys];
                else cleared++;
            }
            // Przepisz zachowane od poczatku ringa, reszta zero
            memset(s_raw, 0, sizeof(raw_frame_t) * MAX_RAW_FRAMES);
            for (int i = 0; i < kept; i++) s_raw[i] = tmp[i];
            s_raw_head = kept % MAX_RAW_FRAMES;
            s_raw_count = kept;
            free(tmp);
        } else {
            // Brak RAM na tmp - jako fallback wyczysc caly ring (utrata swierze ramek
            // wlasnych licznikow do momentu ich najblizszej transmisji, ale sasiedzi
            // znikaja tak jak trzeba).
            ESP_LOGW(TAG, "clear_untracked: brak RAM na tmp - czyszcze caly s_raw[]");
            cleared += s_raw_count;
            memset(s_raw, 0, sizeof(raw_frame_t) * MAX_RAW_FRAMES);
            s_raw_head = 0;
            s_raw_count = 0;
        }
    }

    xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "Wyczyszczono %d wpisow (zachowano tylko liczniki przypiete do dashboardu)",
             cleared);
    return cleared;
}

bool wmbus_decoder_meter_copy(int index, meter_data_t *out, meter_field_t *fields) {
    if (!out || !fields || !s_mutex) return false;
    bool ok = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (index >= 0 && index < s_meter_count) {
        const meter_data_t *m = &s_meters[index];
        *out = *m;
        int n = m->field_count;
        if (n > MAX_METER_VALUES) n = MAX_METER_VALUES;
        if (n > 0) memcpy(fields, m->fields, (size_t)n * sizeof(meter_field_t));
        out->fields = fields;
        out->field_count = (uint8_t)n;
        out->field_cap = MAX_METER_VALUES;
        ok = true;
    }
    xSemaphoreGive(s_mutex);
    return ok;
}



int wmbus_decoder_raw_count(void) { return s_raw_count; }

// newest_index 0 = najnowsza ramka, 1 = poprzednia, ...
const raw_frame_t *wmbus_decoder_raw_get(int newest_index) {
    if (!s_raw || newest_index < 0 || newest_index >= s_raw_count) return NULL;
    // s_raw_head wskazuje na następne wolne miejsce, więc najnowsza jest head-1
    int idx = (s_raw_head - 1 - newest_index + 2 * MAX_RAW_FRAMES) % MAX_RAW_FRAMES;
    return &s_raw[idx];
}
