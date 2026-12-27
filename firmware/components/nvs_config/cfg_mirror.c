#include "cfg_mirror.h"
#include "nvs_config.h"
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "nvs.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "CFG_KOPIA";

// Nazwy cfg.tmp/cfg.bin celowo: przerwany zapis sprzata hist_recover_stale_tmp()
// w history.c (docelowy plik jest -> .tmp kasowany, nie ma -> .tmp przejmuje).
#define MIR_PATH   "/spiffs/cfg.bin"
#define MIR_TMP    "/spiffs/cfg.tmp"
#define MIR_MAGIC  0x31464353u        // "SCF1"
#define MIR_MAX    (16 * 1024)        // NVS ma 24 KB, ustawienia zajmuja ok. 6 KB
#define SES_KEY    "authses"          // sesje logowania - nie sa ustawieniem
#define CFG_KEY    "config"           // glowny blok: Wi-Fi, liczniki, klucze AES

#define ENT_HDR    19

typedef struct { uint32_t magic, len, crc; } mir_hdr_t;

static bool s_ready = false;
static bool s_dirty = false;
static TickType_t s_dirty_at = 0;

// Wpis: typ (1 B), klucz (16 B), dlugosc (2 B), dane. Firmware zapisuje w tej
// przestrzeni tylko u8 i blob. buf == NULL: sama dlugosc. 0 = blad albo pusto.
static size_t collect(uint8_t *buf, size_t cap) {
    size_t n = 0;
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return 0;
    bool ok = true;
    nvs_iterator_t it = NULL;
    esp_err_t e = nvs_entry_find(NVS_DEFAULT_PART_NAME, NVS_NAMESPACE, NVS_TYPE_ANY, &it);
    while (e == ESP_OK && ok) {
        nvs_entry_info_t inf;
        nvs_entry_info(it, &inf);
        if (strcmp(inf.key, SES_KEY) != 0 && (inf.type == NVS_TYPE_U8 || inf.type == NVS_TYPE_BLOB)) {
            size_t len = 1;
            if (inf.type == NVS_TYPE_BLOB && nvs_get_blob(h, inf.key, NULL, &len) != ESP_OK) len = 0;
            // niepelna kopia jest gorsza niz poprzednia pelna - przerywamy
            if (len == 0 || len > 0xFFFF || n + ENT_HDR + len > (buf ? cap : MIR_MAX)) {
                ok = false;
            } else if (buf) {
                buf[n] = (uint8_t)inf.type;
                memset(buf + n + 1, 0, 16);
                memcpy(buf + n + 1, inf.key, strnlen(inf.key, 15));
                uint16_t l16 = (uint16_t)len;
                memcpy(buf + n + 17, &l16, 2);
                uint8_t *d = buf + n + ENT_HDR;
                ok = (inf.type == NVS_TYPE_U8 ? nvs_get_u8(h, inf.key, d)
                                              : nvs_get_blob(h, inf.key, d, &len)) == ESP_OK;
            }
            n += ENT_HDR + len;
        }
        e = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
    nvs_close(h);
    return ok ? n : 0;
}

static bool load_hdr(FILE *f, mir_hdr_t *hd) {
    return fread(hd, sizeof(*hd), 1, f) == 1 && hd->magic == MIR_MAGIC &&
           hd->len > 0 && hd->len <= MIR_MAX;
}

void cfg_mirror_sync(void) {
    s_ready = true;
    s_dirty = false;
    size_t n = collect(NULL, 0);
    if (n == 0) return;
    uint8_t *buf = malloc(n);
    if (!buf) { cfg_mirror_touch(); return; }   // sprobujemy pozniej
    if (collect(buf, n) != n) { free(buf); return; }
    mir_hdr_t hd = { .magic = MIR_MAGIC, .len = (uint32_t)n, .crc = esp_rom_crc32_le(0, buf, n) };

    mir_hdr_t old = { 0 };
    FILE *f = fopen(MIR_PATH, "rb");
    if (f) {
        bool same = load_hdr(f, &old) && old.len == hd.len && old.crc == hd.crc;
        fclose(f);
        if (same) { free(buf); return; }
    }
    f = fopen(MIR_TMP, "wb");
    bool ok = f != NULL;
    if (ok) ok = fwrite(&hd, sizeof(hd), 1, f) == 1 && fwrite(buf, 1, n, f) == n && fflush(f) == 0;
    if (ok) ok = fsync(fileno(f)) == 0;
    if (f && fclose(f) != 0) ok = false;
    free(buf);
    if (ok) ok = rename(MIR_TMP, MIR_PATH) == 0;
    if (!ok) remove(MIR_TMP);
    if (ok) ESP_LOGI(TAG, "Kopia ustawien zapisana (%u B)", (unsigned)n);
    else    ESP_LOGW(TAG, "Kopia ustawien: zapis nieudany");
}

// Szuka wpisu o podanym kluczu; zwraca pozycje naglowka albo -1.
static int find_entry(const uint8_t *buf, size_t n, const char *key) {
    for (size_t p = 0; p + ENT_HDR <= n; ) {
        uint16_t len;
        memcpy(&len, buf + p + 17, 2);
        if (len == 0 || p + ENT_HDR + len > n) return -1;
        if (strncmp((const char *)buf + p + 1, key, 16) == 0) return (int)p;
        p += ENT_HDR + len;
    }
    return -1;
}

bool cfg_mirror_restore(void) {
    // Glowny blok ustawien jest na miejscu - nie ma czego odzyskiwac.
    nvs_handle_t h;
    size_t len = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        esp_err_t e = nvs_get_blob(h, CFG_KEY, NULL, &len);
        nvs_close(h);
        if (e == ESP_OK && len > 0) return false;
    }
    FILE *f = fopen(MIR_PATH, "rb");
    if (!f) return false;            // nowy modul albo po resecie fabrycznym
    mir_hdr_t hd;
    uint8_t *buf = NULL;
    bool ok = load_hdr(f, &hd);
    if (ok) { buf = malloc(hd.len); ok = buf != NULL; }
    if (ok) ok = fread(buf, 1, hd.len, f) == hd.len && esp_rom_crc32_le(0, buf, hd.len) == hd.crc;
    fclose(f);
    if (!ok || find_entry(buf, hd.len, CFG_KEY) < 0) { free(buf); return false; }

    int cnt = 0;
    bool main_ok = false;            // bez niego restart krecilby sie w kolko
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        for (size_t p = 0; p + ENT_HDR <= hd.len; ) {
            uint8_t type = buf[p];
            char key[17] = { 0 };
            uint16_t l16;
            memcpy(key, buf + p + 1, 16);
            memcpy(&l16, buf + p + 17, 2);
            p += ENT_HDR;
            if (l16 == 0 || p + l16 > hd.len) break;
            esp_err_t e = (type == NVS_TYPE_U8) ? nvs_set_u8(h, key, buf[p])
                                                : nvs_set_blob(h, key, buf + p, l16);
            if (e == ESP_OK) {
                cnt++;
                if (strcmp(key, CFG_KEY) == 0) main_ok = true;
            } else {
                ESP_LOGE(TAG, "Wgranie %s: %s", key, esp_err_to_name(e));
            }
            p += l16;
        }
        if (nvs_commit(h) != ESP_OK) main_ok = false;
        nvs_close(h);
    }
    free(buf);
    if (main_ok) ESP_LOGW(TAG, "Ustawienia przepadly z pamieci NVS - wgrano %d wpisow z kopii", cnt);
    else         ESP_LOGE(TAG, "Ustawienia przepadly, a wgranie kopii sie nie udalo");
    return main_ok;
}

void cfg_mirror_drop(void) {
    remove(MIR_TMP);
    remove(MIR_PATH);
    s_dirty = false;
    s_ready = false;     // do restartu nic juz nie zapisujemy
}

void cfg_mirror_touch(void) {
    s_dirty_at = xTaskGetTickCount();
    s_dirty = true;
}

void cfg_mirror_poll(void) {
    if (s_ready && s_dirty && xTaskGetTickCount() - s_dirty_at > pdMS_TO_TICKS(5000))
        cfg_mirror_sync();
}
