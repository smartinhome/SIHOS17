#include "api_handlers.h"
#include "auth.h"
#include "weather.h"
#include "sih_wd.h"
#include "display_eink.h"
#include <time.h>
#include <ctype.h>   // beta453: isxdigit - dekodowanie id w eksporcie
#include <sys/time.h>
#include <errno.h>    // beta442: kontrola zapisu przy przywracaniu kopii
#include <unistd.h>
#include "wmbus_decoder.h"
#include "nvs_config.h"
#include "wifi_manager.h"
#include "ota_manager.h"
#include "history.h"
#include "mqtt_pub.h"
#include "esphome_api.h"
#include "led_rx.h"
#include "led_status.h"
#include "log_buffer.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_app_desc.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_app_format.h"
#include "driver/temperature_sensor.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cJSON.h"
#include <stdlib.h>
#include <inttypes.h>
#include <string.h>
#include <stdio.h>
#include <dirent.h>
#include "cfg_mirror.h"
#include <ctype.h>
#include <math.h>     // beta446: fabs (pogoda)

static const char *TAG = "API";

// Rzeczywisty rozmiar obrazu aplikacji w uruchomionej partycji.
// ESP-IDF nie udostepnia tego wprost, wiec idziemy po naglowku obrazu i po
// kolejnych segmentach, tak jak robi to bootloader. Zwraca 0, gdy naglowek
// jest nieczytelny - panel pokazuje wtedy "--" zamiast zmyslonej liczby.
static uint32_t app_image_size(const esp_partition_t *part)
{
    if (!part) return 0;
    esp_image_header_t hdr;
    if (esp_partition_read(part, 0, &hdr, sizeof(hdr)) != ESP_OK) return 0;
    if (hdr.magic != ESP_IMAGE_HEADER_MAGIC) return 0;

    uint32_t off = sizeof(esp_image_header_t);
    for (uint32_t i = 0; i < hdr.segment_count; i++) {
        esp_image_segment_header_t seg;
        if (esp_partition_read(part, off, &seg, sizeof(seg)) != ESP_OK) return 0;
        off += sizeof(esp_image_segment_header_t) + seg.data_len;
        if (off > part->size) return 0;          // naglowek niespojny
    }
    off += 1;                                    // bajt sumy kontrolnej
    off = (off + 15) & ~((uint32_t)15);          // wyrownanie do 16 B
    if (hdr.hash_appended) off += 32;            // SHA-256 doklejone na koncu
    return off;
}

static void resp_json(httpd_req_t *req, const char *json) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

// beta463: tekst wpisany przez uzytkownika (SSID, nazwa licznika, login MQTT)
// do wnetrza napisu JSON. Bez tego jeden cudzyslow psul cala odpowiedz i panel
// nie wczytywal danych. Zwraca dst, zeby dalo sie wstawic wprost do snprintf.
static const char *json_esc(const char *src, char *dst, size_t cap) {
    size_t n = 0;
    for (; *src && n + 2 < cap; src++) {
        if ((unsigned char)*src < 0x20) continue;
        if (*src == '"' || *src == '\\') dst[n++] = '\\';
        dst[n++] = *src;
    }
    dst[n] = 0;
    return dst;
}

// beta463: nazwa licznika trafia do JSON, HTML, MQTT i na e-ink. Znaki, ktore
// maja tam znaczenie, zamieniamy na podobne; litera ucieta w polowie na koncu
// bufora (polskie znaki maja 2 bajty) znika w calosci.
static void name_clean(char *s) {
    char *w = s;
    for (char *r = s; *r; r++) {
        char c = *r;
        if ((unsigned char)c < 0x20) continue;
        if (c == '"') c = '\'';
        else if (c == '\\') c = '/';
        else if (c == '<') c = '(';
        else if (c == '>') c = ')';
        *w++ = c;
    }
    *w = 0;
    size_t n = strlen(s), k = n;
    while (k > 0 && ((unsigned char)s[k - 1] & 0xC0) == 0x80) k--;
    if (k == 0) return;
    unsigned char lead = (unsigned char)s[k - 1];
    size_t need = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xE ? 3 : (lead >> 3) == 0x1E ? 4 : 1;
    if (n - (k - 1) < need) s[k - 1] = 0;
}

static void resp_ok(httpd_req_t *req) {
    resp_json(req, "{\"status\":\"ok\"}");
}

static void resp_err(httpd_req_t *req, const char *msg) {
    char buf[128];
    snprintf(buf, sizeof(buf), "{\"error\":\"%s\"}", msg);
    httpd_resp_set_status(req, "400 Bad Request");
    resp_json(req, buf);
}

// Zwraca liczbe bajtow tresci lub -1 przy bledzie. Wolajacy powinien sprawdzic
// wartosc zwrotna PRZED parsowaniem - poprzednia wersja ignorowala ujemne
// wartosci z httpd_req_recv (timeout HTTPD_SOCK_ERR_TIMEOUT = -408) i cicho
// zapisywala fragmentarycznie odebrany JSON jako "poprawny" (klucze AES, wifi
// pass, mqtt pass moglo trafic w NVS urwane w polowie).
// Odrzucamy tez zadania z content_len >= max (potrzeba miejsca na terminator).
// beta466: laczny czas odbioru ograniczony (BODY_MAX_US) - serwer obsluguje jedno
// zapytanie naraz i nadawca slacy bajt co kilka sekund blokowal caly panel.
#define BODY_MAX_US   (15 * 1000000LL)      // male zapytania (ustawienia)
#define UPLOAD_MAX_US (900 * 1000000LL)     // plik firmware albo kopia
static int read_body(httpd_req_t *req, char *buf, size_t max) {
    if (!buf || max < 1) return -1;
    // Terminator na buf[0] ustawiamy PRZED czymkolwiek innym. Starsze handlery
    // nie sprawdzaja return value i wolaja strstr(body, ...) - bez terminatora
    // strstr czytalby smieci ze stosu. Terminator + return -1 = deterministycznie
    // pusty bufor przy bledzie, zaden pattern strstr nie zostanie znaleziony.
    buf[0] = 0;
    if (max < 2) return -1;
    // req->content_len jest 0 dla chunked-encoding albo braku naglowka; wtedy
    // limit max i tak nas chroni. Dla zadeklarowanego content_len sprawdzamy.
    if (req->content_len > 0 && req->content_len >= max) return -1;
    int total = 0;
    int64_t t0 = esp_timer_get_time();
    while ((size_t)total < max - 1) {
        if (esp_timer_get_time() - t0 > BODY_MAX_US) { buf[0] = 0; return -1; }
        int ret = httpd_req_recv(req, buf + total, max - total - 1);
        if (ret > 0) { total += ret; continue; }
        if (ret == 0) break;                        // koniec strumienia
        if (ret == HTTPD_SOCK_ERR_TIMEOUT) { buf[0] = 0; return -1; }  // niekompletne body
        buf[0] = 0; return -1;                       // inny blad socketu
    }
    buf[total] = 0;
    return total;
}

// ---------- Historia ----------
// beta380: jeden wspolny bufor odpowiedzi zamiast czterech statycznych
// (3200 + 1600 + 1536 + 1024 B). Handlery httpd wykonuja sie sekwencyjnie na
// jednym tasku, wiec nigdy nie sa potrzebne dwa naraz. Statyczny, a nie na
// stosie, bo stos httpd (12 KB) ma zostac z zapasem na TLS i littlefs.
static char s_resp_buf[3200];

static esp_err_t handle_history_list(httpd_req_t *req) {
    // 24 klucze x ~125 B (id do 40 znakow + wartosci) = ~3 kB. Bufor 1 kB
    // urywal liste juz przy 9 kluczach.
    char *buf = s_resp_buf;
    history_list_json(buf, sizeof(s_resp_buf));
    resp_json(req, buf);
    return ESP_OK;
}

static esp_err_t handle_history(httpd_req_t *req) {
    char id[40] = {0};
    char res[8] = "hour";
    char query[96];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char val[40];
        if (httpd_query_key_value(query, "id", val, sizeof(val)) == ESP_OK)
            strlcpy(id, val, sizeof(id));
        if (httpd_query_key_value(query, "res", val, sizeof(val)) == ESP_OK)
            strlcpy(res, val, sizeof(res));
    }
    if (strlen(id) == 0) { resp_err(req, "brak id"); return ESP_OK; }
    char *buf = malloc(8192);
    if (!buf) { httpd_resp_send_500(req); return ESP_OK; }
    history_get_json(id, res, buf, 8192);
    resp_json(req, buf);
    free(buf);
    return ESP_OK;
}

// GET /api/history/day?id=...&date=YYYY-MM-DD -> godzinowe zuzycie z danego dnia
// GET /api/history/range?id=...&from=UNIX&to=UNIX&unit=d|m
// Kubelki kalendarzowe: dni (tydzien pn-nd, miesiac 1..31) lub miesiace (rok).
// GET /api/history/debug?id=KLUCZ&date=RRRR-MM-DD
// Diagnostyka: co widzi kod w RAM i w archiwum dla wskazanej doby.
static esp_err_t handle_history_debug(httpd_req_t *req) {
    char query[192] = {0}, val[64] = {0}, id[40] = {0};
    struct tm tmd = {0};
    time_t now = time(NULL);
    localtime_r(&now, &tmd);
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "id", val, sizeof(val)) == ESP_OK)
            strlcpy(id, val, sizeof(id));
        if (httpd_query_key_value(query, "date", val, sizeof(val)) == ESP_OK) {
            int y, mo, d;
            if (sscanf(val, "%d-%d-%d", &y, &mo, &d) == 3) {
                tmd.tm_year = y - 1900; tmd.tm_mon = mo - 1; tmd.tm_mday = d;
            }
        }
    }
    tmd.tm_hour = 12; tmd.tm_min = 0; tmd.tm_sec = 0; tmd.tm_isdst = -1;
    uint32_t day_ts = (uint32_t)mktime(&tmd);
    if (!id[0]) { resp_json(req, "{\"error\":\"brak id\"}"); return ESP_OK; }
    char *buf = malloc(4096);
    if (!buf) { httpd_resp_send_500(req); return ESP_OK; }
    history_debug_day(id, day_ts, buf, 4096);
    resp_json(req, buf);
    free(buf);
    return ESP_OK;
}

static esp_err_t handle_history_range(httpd_req_t *req) {
    char query[192] = {0}, val[64] = {0};
    char id[40] = {0}; uint32_t from = 0, to = 0; char unit = 'd';
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "id", val, sizeof(val)) == ESP_OK)
            strlcpy(id, val, sizeof(id));
        if (httpd_query_key_value(query, "from", val, sizeof(val)) == ESP_OK)
            from = (uint32_t)strtoul(val, NULL, 10);
        if (httpd_query_key_value(query, "to", val, sizeof(val)) == ESP_OK)
            to = (uint32_t)strtoul(val, NULL, 10);
        if (httpd_query_key_value(query, "unit", val, sizeof(val)) == ESP_OK)
            unit = val[0];
    }
    if (!id[0] || from == 0 || to <= from) { resp_json(req, "{\"points\":[]}"); return ESP_OK; }
    char *buf = malloc(4096);
    if (!buf) { httpd_resp_send_500(req); return ESP_OK; }
    history_range_json(id, from, to, unit, buf, 4096);
    resp_json(req, buf);
    free(buf);
    return ESP_OK;
}

// GET /api/history/export?id=KLUCZ&from=UNIX&to=UNIX&res=h|5   (beta452)
// Surowe rekordy do eksportu CSV dowolnego zakresu, tekst wiersz po wierszu:
//  res=h  "ts;wartosc" - archiwum godzinowe (stan licznika albo ostatni odczyt
//         godziny); pierwszy wiersz moze byc sprzed from (baza dla roznic),
//  res=5  "ts;srednia;max" - krzywa 5-min, najwyzej 15 dob.
// Wysylane porcjami (chunked), historia jest tylko czytana, a mutex historii
// zwalniany po kazdym miesiacu / dobie.
typedef struct { httpd_req_t *req; char *buf; int n; esp_err_t err; } exp_out_t;

static void exp_flush(exp_out_t *o) {
    if (o->n > 0 && o->err == ESP_OK) o->err = httpd_resp_send_chunk(o->req, o->buf, o->n);
    o->n = 0;
}

#define EXP_BUF 2048
// beta459: 5-min dla napiec ma czwarta kolumne - minimum: "ts;sr;max;min".
// Brakujace maksimum przy obecnym minimum zostaje pustym polem.
static void exp_line(exp_out_t *o, uint32_t ts, float v, bool has_max, float mx,
                     bool has_min, float mn) {
    if (o->n > EXP_BUF - 80) exp_flush(o);
    o->n += snprintf(o->buf + o->n, EXP_BUF - o->n, "%u;%.3f", (unsigned)ts, (double)v);
    if (has_max || has_min) {
        if (has_max) o->n += snprintf(o->buf + o->n, EXP_BUF - o->n, ";%.3f", (double)mx);
        else         o->n += snprintf(o->buf + o->n, EXP_BUF - o->n, ";");
    }
    if (has_min) o->n += snprintf(o->buf + o->n, EXP_BUF - o->n, ";%.3f", (double)mn);
    o->n += snprintf(o->buf + o->n, EXP_BUF - o->n, "\n");
}

static esp_err_t handle_history_export(httpd_req_t *req) {
    char query[192] = {0}, val[64] = {0}, id[40] = {0};
    uint32_t from = 0, to = 0;
    char res = 'h';
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "id", val, sizeof(val)) == ESP_OK)
            strlcpy(id, val, sizeof(id));
        if (httpd_query_key_value(query, "from", val, sizeof(val)) == ESP_OK)
            from = (uint32_t)strtoul(val, NULL, 10);
        if (httpd_query_key_value(query, "to", val, sizeof(val)) == ESP_OK)
            to = (uint32_t)strtoul(val, NULL, 10);
        if (httpd_query_key_value(query, "res", val, sizeof(val)) == ESP_OK)
            res = val[0];
    }
    // httpd_query_key_value nie dekoduje %XX - "56989134%3Amoc_kw" nie
    // trafilby w zadne archiwum i eksport bylby pusty.
    for (char *r = id, *w = id; ; r++, w++) {
        if (r[0] == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2])) {
            char hx[3] = { r[1], r[2], 0 };
            *w = (char)strtol(hx, NULL, 16);
            r += 2;
        } else {
            *w = *r;
        }
        if (!*r) break;
    }
    uint32_t now = (uint32_t)time(NULL);
    if (to > now + 3600) to = now + 3600;
    if (!id[0] || from == 0 || to <= from) { resp_err(req, "zly zakres"); return ESP_OK; }
    bool crv = (res == '5');
    if (crv && to - from > 15u * 86400u) { resp_err(req, "krzywa 5-min: najwyzej 15 dob"); return ESP_OK; }

    int cap = crv ? 300 : 800;   // doba 5-min (do 25 h) / miesiac godzin z poprzednikiem
    hist_bucket_t *a = malloc(cap * sizeof(hist_bucket_t));
    hist_bucket_t *b = crv ? malloc(cap * sizeof(hist_bucket_t)) : NULL;
    // beta459: minima tylko dla napiec - dla innych pol bez trzeciego bufora
    const char *fld = strchr(id, ':');
    bool want_min = crv && fld && strncmp(fld + 1, "napiecie", 8) == 0;
    hist_bucket_t *c = want_min ? malloc(cap * sizeof(hist_bucket_t)) : NULL;
    char *buf = malloc(EXP_BUF);
    if (!a || !buf || (crv && !b) || (want_min && !c)) {
        free(a); free(b); free(c); free(buf);
        httpd_resp_send_500(req);
        return ESP_OK;
    }
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    exp_out_t o = { .req = req, .buf = buf, .n = 0, .err = ESP_OK };

    if (!crv) {
        bool first = true;
        for (uint32_t m = history_month_start(from); m < to && o.err == ESP_OK; ) {
            uint32_t m1 = history_next_month(m);
            if (m1 <= m) break;
            uint32_t f = m < from ? from : m, t = m1 < to ? m1 : to;
            int k = history_export_hours(id, f, t, first, a, cap);
            for (int i = 0; i < k; i++) exp_line(&o, a[i].ts, a[i].total, false, 0, false, 0);
            first = false;
            m = m1;
        }
    } else {
        for (uint32_t d = history_day_start(from); d < to && o.err == ESP_OK; ) {
            uint32_t d1 = history_next_day(d);
            if (d1 <= d) break;
            uint32_t f = d < from ? from : d, t = d1 < to ? d1 : to;
            int na = history_export_curve(id, f, t, 0, a, cap);
            int nb = history_export_curve(id, f, t, 1, b, cap);
            int nc = want_min ? history_export_curve(id, f, t, 2, c, cap) : 0;
            for (int i = 0, j = 0, k = 0; i < na; i++) {
                while (j < nb && b[j].ts < a[i].ts) j++;
                while (k < nc && c[k].ts < a[i].ts) k++;
                bool hm = (j < nb && b[j].ts == a[i].ts);
                bool hn = (k < nc && c[k].ts == a[i].ts);
                exp_line(&o, a[i].ts, a[i].total, hm, hm ? b[j].total : 0,
                         hn, hn ? c[k].total : 0);
            }
            d = d1;
        }
    }
    exp_flush(&o);
    if (o.err == ESP_OK) httpd_resp_send_chunk(req, NULL, 0);
    free(a); free(b); free(c); free(buf);
    return ESP_OK;
}

static esp_err_t handle_history_day(httpd_req_t *req) {
    char id[40] = {0};
    char date[16] = {0};
    char query[96];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char val[40];
        if (httpd_query_key_value(query, "id", val, sizeof(val)) == ESP_OK)
            strlcpy(id, val, sizeof(id));
        if (httpd_query_key_value(query, "date", val, sizeof(val)) == ESP_OK)
            strlcpy(date, val, sizeof(date));
    }
    if (strlen(id) == 0) { resp_err(req, "brak id"); return ESP_OK; }
    // Parsuj YYYY-MM-DD na unix timestamp (poludnie lokalne, by floor_day trafil w dzien).
    struct tm tmd = {0};
    int y, mo, d;
    if (sscanf(date, "%d-%d-%d", &y, &mo, &d) != 3) { resp_err(req, "zla data"); return ESP_OK; }
    tmd.tm_year = y - 1900; tmd.tm_mon = mo - 1; tmd.tm_mday = d;
    tmd.tm_hour = 12; tmd.tm_min = 0; tmd.tm_sec = 0;
    uint32_t day_ts = (uint32_t)mktime(&tmd);

    // Krzywa dnia 1-min (pola chwilowe): do 1440 punktow (~40KB JSON) -
    // strumieniowanie chunked zamiast jednego wielkiego bufora.
    bool curve_tried = false;   // beta395: archiwum 5-min juz przeszukane
    hist_bucket_t *pts = malloc(HIST_CURVE_DAY_MAX * sizeof(hist_bucket_t));
    // beta370: obwiednia maksimow. Brak RAM na te tablice nie jest bledem -
    // wykres narysuje sie wtedy bez tla, jak przed ta wersja.
    float *pmax = pts ? malloc(HIST_CURVE_DAY_MAX * sizeof(float)) : NULL;
    // beta459: obwiednia minimow (napiecia) - tak samo opcjonalna jak maksima.
    float *pmin = pts ? malloc(HIST_CURVE_DAY_MAX * sizeof(float)) : NULL;
    if (pts) {
        int np = history_curve_day(id, day_ts, pts, pmax, pmin, HIST_CURVE_DAY_MAX);
        curve_tried = true;
        if (np > 0) {
            httpd_resp_set_type(req, "application/json");
            char chunk[2048];
            int n = snprintf(chunk, sizeof(chunk),
                             "{\"id\":\"%s\",\"cumulative\":0,\"curve\":1,\"points\":[", id);
            for (int i = 0; i < np; i++) {
                n += snprintf(chunk + n, sizeof(chunk) - n, "%s{\"t\":%u,\"v\":%.3f",
                              i ? "," : "", (unsigned)pts[i].ts, pts[i].total);
                // beta370: maksimum kubelka jako "m". Wartosc mniejsza od sredniej
                // znaczy "brak danych" - wtedy pola nie wypisujemy, a panel rysuje
                // sama linie (doby sprzed tej wersji wygladaja jak dotad).
                if (pmax && pmax[i] >= pts[i].total)
                    n += snprintf(chunk + n, sizeof(chunk) - n, ",\"m\":%.3f", pmax[i]);
                // beta459: minimum jako "n"; NAN albo wiecej od sredniej = brak.
                if (pmin && isfinite(pmin[i]) && pmin[i] <= pts[i].total)
                    n += snprintf(chunk + n, sizeof(chunk) - n, ",\"n\":%.3f", pmin[i]);
                n += snprintf(chunk + n, sizeof(chunk) - n, "}");
                if (n > (int)sizeof(chunk) - 120) {
                    httpd_resp_send_chunk(req, chunk, n);
                    n = 0;
                }
            }
            n += snprintf(chunk + n, sizeof(chunk) - n, "]}");
            httpd_resp_send_chunk(req, chunk, n);
            httpd_resp_send_chunk(req, NULL, 0);
            free(pts); free(pmax); free(pmin);
            return ESP_OK;
        }
        free(pts);
    }
    free(pmax); free(pmin);

    // Pola kumulacyjne (slupki godzinowe) - dotychczasowa sciezka buforowana.
    char *buf = malloc(12288);
    if (!buf) { httpd_resp_send_500(req); return ESP_OK; }
    if (curve_tried) history_get_day_json_hours(id, day_ts, buf, 12288);
    else             history_get_day_json(id, day_ts, buf, 12288);
    resp_json(req, buf);
    free(buf);
    return ESP_OK;
}

// POST /api/history/track  body: {"id":"...","tracked":true|false}
static esp_err_t handle_history_tracked(httpd_req_t *req) {
    char *buf = s_resp_buf;
    history_tracked_json(buf, sizeof(s_resp_buf));
    resp_json(req, buf);
    return ESP_OK;
}

// GET  /api/history/opts -> {"stan":bool}
// POST /api/history/opts body {"stan":true|false}
// beta429: opcje widoku Historii zapisane w module (dzialaja w kazdej przegladarce).
static esp_err_t handle_history_opts(httpd_req_t *req) {
    if (req->method == HTTP_POST) {
        char body[64];
        read_body(req, body, sizeof(body));
        if (!strstr(body, "\"stan\":")) { resp_err(req, "nieznane polecenie"); return ESP_OK; }
        nvs_config_set_hist_stan(strstr(body, "\"stan\":true") != NULL);
        resp_ok(req);
        return ESP_OK;
    }
    char buf[32];
    snprintf(buf, sizeof(buf), "{\"stan\":%s}", nvs_config_hist_stan() ? "true" : "false");
    resp_json(req, buf);
    return ESP_OK;
}

static esp_err_t handle_history_track(httpd_req_t *req) {
    char body[128];
    read_body(req, body, sizeof(body));
    char id[40] = {0};
    char *p;
    if ((p = strstr(body, "\"id\":\""))) sscanf(p, "\"id\":\"%39[^\"]\"", id);
    if (strlen(id) == 0) { resp_err(req, "brak id"); return ESP_OK; }
    bool tracked = (strstr(body, "\"tracked\":true") != NULL);
    if (tracked && !history_fs_ok()) {
        resp_err(req, "brak pamieci historii (system plikow nie dziala)");
        return ESP_OK;
    }
    history_set_tracked(id, tracked);
    // Potwierdz, ze wpis faktycznie istnieje - inaczej UI pokazywalby ptaszek
    // mimo cichego odrzucenia (pelna lista lub nieudany zapis).
    if (tracked && !history_is_tracked(id)) {
        int used = 0, mx = 0;
        history_tracked_limits(&used, &mx);
        char msg[96];
        snprintf(msg, sizeof(msg), "limit sledzonych wartosci (%d/%d)", used, mx);
        resp_err(req, msg);
        return ESP_OK;
    }
    resp_ok(req);
    return ESP_OK;
}

// Globalny uchwyt czujnika temperatury (inicjalizowany raz)
static temperature_sensor_handle_t s_temp_sensor = NULL;
static bool s_temp_ready = false;

static void system_temp_init(void) {
    // Wycisz jednorazowy log "Range [-10C ~ 80C]" z komponentu ESP-IDF.
    esp_log_level_set("temperature_sensor", ESP_LOG_WARN);
    temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    if (temperature_sensor_install(&cfg, &s_temp_sensor) == ESP_OK &&
        temperature_sensor_enable(s_temp_sensor) == ESP_OK) {
        s_temp_ready = true;
    }
}

// beta445: obciazenie procesora = 100% minus udzial zadania bezczynnosci (IDLE)
// w ostatnich 5 s. Probka z timera, wiec wynik nie zalezy od tego, ile
// przegladarek odpytuje modul. -1 = liczniki czasu wylaczone w konfiguracji.
static volatile int s_cpu_pct = -1;
#if configGENERATE_RUN_TIME_STATS
static configRUN_TIME_COUNTER_TYPE s_cpu_idle_prev = 0;
static int64_t s_cpu_t_prev = 0;
static void cpu_sample(void *arg) {
    (void)arg;
    configRUN_TIME_COUNTER_TYPE idle = ulTaskGetIdleRunTimeCounter();
    int64_t t = esp_timer_get_time();
    if (s_cpu_t_prev) {
        int64_t dt = t - s_cpu_t_prev;
        int64_t di = (int64_t)(configRUN_TIME_COUNTER_TYPE)(idle - s_cpu_idle_prev);
        if (dt > 0) {
            int64_t busy = 100 - di * 100 / dt;
            s_cpu_pct = busy < 0 ? 0 : (busy > 100 ? 100 : (int)busy);
        }
    }
    s_cpu_idle_prev = idle;
    s_cpu_t_prev = t;
}
#endif

static void cpu_load_init(void) {
#if configGENERATE_RUN_TIME_STATS
    static esp_timer_handle_t tm = NULL;
    const esp_timer_create_args_t ta = { .callback = cpu_sample, .name = "cpu_load" };
    if (!tm && esp_timer_create(&ta, &tm) == ESP_OK) esp_timer_start_periodic(tm, 5000000);
#endif
}

static const char *reset_reason_str(void) {
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:   return "wlaczenie zasilania";
        case ESP_RST_SW:        return "restart programowy";
        case ESP_RST_PANIC:     return "panika (crash)";
        case ESP_RST_INT_WDT:   return "watchdog (przerwania)";
        case ESP_RST_TASK_WDT:  return "watchdog (task)";
        case ESP_RST_WDT:       return "watchdog (inny)";
        case ESP_RST_DEEPSLEEP: return "wybudzenie z deep sleep";
        case ESP_RST_BROWNOUT:  return "spadek napiecia (brownout)";
        case ESP_RST_SDIO:      return "SDIO";
        default:                return "nieznany";
    }
}

static esp_err_t handle_system(httpd_req_t *req) {
    // IP biezacego polaczenia (do informacji systemowych)
    char sys_ip[16];
    wifi_manager_get_ip(sys_ip, sizeof(sys_ip));

    // Chip info
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    const char *model = "nieznany";
    if (chip.model == CHIP_ESP32C6) model = "ESP32-C6";
    else if (chip.model == CHIP_ESP32) model = "ESP32";
    else if (chip.model == CHIP_ESP32C3) model = "ESP32-C3";
    else if (chip.model == CHIP_ESP32S3) model = "ESP32-S3";

    // Pamiec RAM (heap)
    uint32_t heap_free = esp_get_free_heap_size();
    uint32_t heap_min  = esp_get_minimum_free_heap_size();
    uint32_t heap_total = heap_caps_get_total_size(MALLOC_CAP_DEFAULT);
    uint32_t heap_largest = heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT);
    int heap_used_pct = heap_total ? (int)(100 - (heap_free * 100 / heap_total)) : 0;
    // beta458: udzial historii w zajetej stercie (sloty pol + krzywe 5-min)
    int hist_slots = 0;
    size_t hist_ram = history_ram_bytes(&hist_slots);

    // Flash
    uint32_t flash_size = 0;
    esp_flash_get_size(NULL, &flash_size);

    // Zajetosc partycji historii (pliki h_/ha_ licznikow) - littlefs/SPIFFS.
    size_t hist_used = 0, hist_total = 0;
    bool hist_ok = history_fs_usage(&hist_used, &hist_total);
    int hist_pct = (hist_ok && hist_total) ? (int)(hist_used * 100 / hist_total) : 0;

    // Aplikacja - rozmiar partycji ORAZ realne zajecie obrazem
    const esp_partition_t *run = esp_ota_get_running_partition();
    uint32_t app_part_size = run ? run->size : 0;
    uint32_t app_used = app_image_size(run);
    int app_pct = app_part_size ? (int)(((uint64_t)app_used * 100) / app_part_size) : 0;

    // CPU - czestotliwosc z konfiguracji kompilacji (pewne, bez zaleznosci od wersji API)
    uint32_t cpu_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;

    // Temperatura wewnetrzna
    float temp_c = 0;
    bool temp_ok = false;
    if (s_temp_ready && temperature_sensor_get_celsius(s_temp_sensor, &temp_c) == ESP_OK) {
        temp_ok = true;
    }

    // MAC
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char mac_str[18];
    snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    // Taski + uptime
    UBaseType_t task_count = uxTaskGetNumberOfTasks();
    int64_t uptime_s = esp_timer_get_time() / 1000000;

    // App description
    const esp_app_desc_t *app = esp_app_get_description();

    char buf[1200];
    snprintf(buf, sizeof(buf),
        "{"
        "\"chip_model\":\"%s\",\"chip_rev\":%d,\"cpu_cores\":%d,"
        "\"cpu_freq_mhz\":%u,"
        "\"features\":{\"wifi\":%s,\"bt\":%s,\"ieee802154\":%s},"
        "\"heap_free\":%u,\"heap_min\":%u,\"heap_total\":%u,"
        "\"heap_largest\":%u,\"heap_used_pct\":%d,\"hist_ram\":%u,\"hist_slots\":%d,"
        "\"hist_used\":%u,\"hist_total\":%u,\"hist_pct\":%d,"
        "\"cpu_pct\":%d,"
        "\"fs_degraded\":%s,\"fs_worst_ms\":%u,\"fs_stall_s\":%u,"
        "\"flash_size\":%u,\"app_part_size\":%u,"
        "\"app_used\":%u,\"app_pct\":%d,"
        "\"temp_c\":%.1f,\"temp_ok\":%s,"
        "\"mac\":\"%s\",\"task_count\":%u,\"uptime_s\":%lld,"
        "\"wifi_rssi\":%d,\"ip\":\"%s\",\"meter_count\":%d,"
        "\"reset_reason\":\"%s\","
        "\"idf_ver\":\"%s\",\"compile_time\":\"%s %s\",\"app_ver\":\"%s\""
        "}",
        model, chip.revision, chip.cores,
        (unsigned)cpu_freq_mhz,
        (chip.features & CHIP_FEATURE_WIFI_BGN) ? "true" : "false",
        (chip.features & CHIP_FEATURE_BT) ? "true" : "false",
        (chip.features & CHIP_FEATURE_IEEE802154) ? "true" : "false",
        (unsigned)heap_free, (unsigned)heap_min, (unsigned)heap_total,
        (unsigned)heap_largest, heap_used_pct, (unsigned)hist_ram, hist_slots,
        (unsigned)hist_used, (unsigned)hist_total, hist_pct,
        s_cpu_pct,
        history_fs_degraded() ? "true" : "false", (unsigned)history_fs_worst_ms(), (unsigned)history_write_stall_s(),
        (unsigned)flash_size, (unsigned)app_part_size,
        (unsigned)app_used, app_pct,
        temp_ok ? temp_c : 0.0f, temp_ok ? "true" : "false",
        mac_str, (unsigned)task_count, (long long)uptime_s,
        wifi_manager_get_rssi(), sys_ip, wmbus_decoder_get_seen_count(),
        reset_reason_str(),
        app->idf_ver, app->date, app->time, app->version
    );
    resp_json(req, buf);
    return ESP_OK;
}

static esp_err_t handle_status(httpd_req_t *req) {
    char ip[16];
    wifi_manager_get_ip(ip, sizeof(ip));
    wifi_state_t ws = wifi_manager_get_state();
    const char *wifi_str[] = {"disconnected","connecting","connected","ap_mode"};
    char ssid_e[2 * sizeof(((sih_config_t *)0)->wifi_ssid)];
    char buf[768];
    snprintf(buf, sizeof(buf),
        "{\"version\":\"%s\",\"uptime_ms\":%" PRId64 ","
        "\"wifi_state\":\"%s\",\"wifi_rssi\":%d,"
        "\"ssid\":\"%s\",\"wifi_ch\":%d,"
        "\"wifi_disc_reason\":%d,"
        "\"ip\":\"%s\",\"meter_count\":%d,\"partition\":\"%s\","
        "\"fs_degraded\":%s,\"fs_stall_s\":%u}",
        ota_get_running_version(),
        esp_timer_get_time() / 1000,
        wifi_str[ws],
        wifi_manager_get_rssi(),
        json_esc(nvs_config_ptr()->wifi_ssid, ssid_e, sizeof(ssid_e)),
        wifi_manager_get_channel(),
        wifi_manager_last_disc_reason(),
        ip,
        wmbus_decoder_get_seen_count(),
        ota_get_partition_label(),
        history_fs_degraded() ? "true" : "false",
        (unsigned)history_write_stall_s()
    );
    // Doklej stan MQTT i czas modulu - pasek naglowka pokazuje je na kazdej
    // podstronie, wiec musza przyjsc razem ze statusem, bez osobnego zapytania.
    {
        const sih_config_t *mc2 = nvs_config_ptr();
        time_t now2 = time(NULL);
        size_t l2 = strlen(buf);
        if (l2 > 1 && buf[l2 - 1] == '}')
            snprintf(buf + l2 - 1, sizeof(buf) - l2 + 1,
                     ",\"mqtt_on\":%s,\"mqtt_conn\":%s,\"now\":%" PRIu32 "}",
                     mc2->mqtt_enabled ? "true" : "false",
                     mqtt_pub_connected() ? "true" : "false",
                     (uint32_t)(now2 > 1700000000 ? now2 : 0));
    }
    // beta411: wynik sprawdzania wersji oficjalnej - plakietka przy "System"
    {
        size_t l3 = strlen(buf);
        if (l3 > 1 && buf[l3 - 1] == '}' && sizeof(buf) - l3 > 140) {
            buf[l3 - 1] = ',';
            int n = ota_update_json(buf + l3, sizeof(buf) - l3 - 1);
            if (n > 0 && (size_t)n < sizeof(buf) - l3 - 1) strcat(buf, "}");
            else { buf[l3 - 1] = '}'; buf[l3] = 0; }
        }
    }
    resp_json(req, buf);
    return ESP_OK;
}

// FAZA 7: kasuje z listy widzianych licznikow (s_meters + s_seen w wmbus_decoder)
// te ktore NIE sa dodane do konfiguracji ani sledzone w historii. Uzyteczne przy
// zmianie lokalizacji modulu (inkasent) - zachowuje wlasne liczniki, kasuje
// sasiadow z eteru. Nowa ramka od licznika odbuduje jego wpis automatycznie.
static esp_err_t handle_meters_clear(httpd_req_t *req) {
    int cleared = wmbus_decoder_clear_untracked();
    char buf[80];
    snprintf(buf, sizeof(buf), "{\"status\":\"ok\",\"cleared\":%d}", cleared);
    resp_json(req, buf);
    return ESP_OK;
}

static esp_err_t handle_meters(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr_chunk(req, "[");
    int count = wmbus_decoder_get_count();   // petla po slotach z danymi
    bool first_meter = true;
    meter_field_t fl[MAX_METER_VALUES];   // beta460: kopia pol pod mutexem dekodera
    meter_data_t md;
    for (int i = 0; i < count; i++) {
        if (!wmbus_decoder_meter_copy(i, &md, fl)) continue;
        const meter_data_t *m = &md;
        // Nie buduj calego licznika w jednym buforze: Amiplus ma do 24 pol
        // i poprawny JSON bez problemu przekracza 512 B.
        char header[320], name_e[2 * sizeof(m->name)];
        snprintf(header, sizeof(header),
            "{\"id\":\"%s\",\"type\":\"%s\",\"name\":\"%s\","
            "\"rssi\":%d,\"last_seen\":%" PRIu32 ",\"last_seen_unix\":%" PRIu32 ",\"fields\":[",
            m->id_hex, m->type, json_esc(m->name, name_e, sizeof(name_e)), m->rssi, m->last_seen, m->last_seen_unix
        );
        if (!first_meter) httpd_resp_sendstr_chunk(req, ",");
        first_meter = false;
        httpd_resp_sendstr_chunk(req, header);
        for (int j = 0; j < m->field_count; j++) {
            char field[128];
            snprintf(field, sizeof(field),
                "%s{\"field\":\"%s\",\"value\":%.3f,\"unit\":\"%s\"}",
                j > 0 ? "," : "",
                m->fields[j].field, m->fields[j].value, m->fields[j].unit
            );
            httpd_resp_sendstr_chunk(req, field);
        }
        httpd_resp_sendstr_chunk(req, "]}");
    }
    httpd_resp_sendstr_chunk(req, "]");
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

// Surowe ramki wMbus z bufora (najnowsze pierwsze) — Web UI dekoduje je lokalnie
static esp_err_t handle_frames(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr_chunk(req, "[");
    int count = wmbus_decoder_raw_count();
    for (int i = 0; i < count; i++) {
        const raw_frame_t *r = wmbus_decoder_raw_get(i);
        if (!r) continue;
        // Ramki trzymane sa binarnie (oszczednosc RAM) - na tekst zamieniamy
        // dopiero tutaj, przy budowaniu odpowiedzi.
        char hex[MAX_RAW_HEX + 1];
        static const char HEXD[] = "0123456789ABCDEF";
        int hn = r->len;
        if (hn > MAX_RAW_BYTES) hn = MAX_RAW_BYTES;
        for (int k = 0; k < hn; k++) {
            hex[k * 2]     = HEXD[r->data[k] >> 4];
            hex[k * 2 + 1] = HEXD[r->data[k] & 0x0F];
        }
        hex[hn * 2] = 0;
        char buf[MAX_RAW_HEX + 96];
        snprintf(buf, sizeof(buf),
            "%s{\"hex\":\"%s\",\"rssi\":%d,\"lqi\":%u,\"ts\":%" PRIu32 ",\"ts_unix\":%" PRIu32 "}",
            i > 0 ? "," : "", hex, r->rssi, (unsigned)r->lqi, r->ts_ms, r->ts_unix);
        httpd_resp_sendstr_chunk(req, buf);
    }
    httpd_resp_sendstr_chunk(req, "]");
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

// Dodaj/zaktualizuj licznik wraz z kluczem AES (zapis do NVS)
// GET /api/led -> {"enabled":true,"brightness":50}
// POST /api/led body: {"enabled":true,"brightness":70}
// GET /api/dashboard -> {"pinned":["56989134","215f1155"]}
// POST /api/dashboard body: {"id":"56989134","pinned":true}
// Sprawdza czy ID licznika jest poprawne (hex, dlugosc 6-10).
// Chroni przed smieciami w NVS (np. "   ") po migracji starej struktury.
static bool valid_meter_id(const char *id) {
    size_t n = strlen(id);
    if (n < 6 || n > 10) return false;
    for (size_t i = 0; i < n; i++) {
        char ch = id[i];
        bool hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
        if (!hex) return false;
    }
    return true;
}

// Po pierwszym zapisaniu licznika od razu śledź jego główny licznik
// skumulowany.  Wcześniej użytkownik musiał później ręcznie kliknąć "+" przy
// odpowiednim polu, przez co pierwsze dni zużycia łatwo przepadały.
// Dodatkowe pola (moc, napięcia, taryfy) nadal są włączane świadomie z UI.
// Pole, ktore ma sens wlaczyc do historii bez pytania - jedno na licznik.
// Reszta (moc, napiecia, taryfy) zostaje swiadomym wyborem z UI.
static const char *default_field_for_type(const char *type) {
    if (!type || !type[0]) return NULL;
    if (strcasecmp(type, "amiplus") == 0 ||
        strcasecmp(type, "gama350") == 0 ||          // beta392
        strcasecmp(type, "electricity") == 0 ||
        strcasecmp(type, "sontex") == 0) {
        return "energia_kwh";
    }
    if (strcasecmp(type, "izar") == 0 ||
        strcasecmp(type, "apator") == 0 ||
        strcasecmp(type, "apator162") == 0 ||
        // beta363: napisy, ktore od teraz zwraca dekoder wprost z nazwy
        // sterownika - bez nich automat historii spadal na awaryjny skan pol.
        strcasecmp(type, "apator16-2") == 0 ||
        strcasecmp(type, "techem") == 0 ||
        strcasecmp(type, "op041a") == 0 ||
        strcasecmp(type, "mkradio4") == 0 ||
        strcasecmp(type, "water") == 0 ||
        strcasecmp(type, "unismart") == 0 ||
        strcasecmp(type, "bmeters") == 0 ||          // beta406
        strcasecmp(type, "gas") == 0) {
        return "total_m3";
    }
    // beta384: podzielnik ogrzewania - domyslnie sledzimy jednostki biezacego
    // okresu (temperatury zostaja swiadomym wyborem z UI).
    if (strcasecmp(type, "fhkvdata3") == 0) return "jednostki_hca";
    return NULL;   // nie zgadujemy dla nieznanych sterownikow
}

static void enable_default_history(const char *id_hex, const char *type) {
    if (!id_hex || !history_fs_ok()) return;
    const char *field = default_field_for_type(type);
    if (!field) {
        ESP_LOGW(TAG, "Historia: nieznany typ '%s' dla %s - pole domyslne pominiete",
                 type ? type : "?", id_hex);
        return;
    }
    char key[40];
    snprintf(key, sizeof(key), "%s:%s", id_hex, field);
    if (history_is_tracked(key)) return;
    history_set_tracked(key, true);
    if (history_is_tracked(key))
        ESP_LOGI(TAG, "Historia wlaczona automatycznie: %s", key);
    else
        ESP_LOGW(TAG, "Brak wolnego slotu historii dla %s", key);
}

static void track_default_meter_field(const meter_config_t *meter) {
    if (!meter) return;
    enable_default_history(meter->id_hex, meter->type);
}

// beta346: to samo, ale dla licznika, ktorego NIE MA w cfg.meters[] - a wiec dla
// kazdego nieszyfrowanego, bo tam trafiaja tylko liczniki z zapisanym kluczem AES.
// Typ bierzemy wtedy wprost z dekodera (zna go, bo wypisuje w logu ramki).
// beta347: pole domyslne prosto z listy pol, ktore dekoder juz wyprodukowal.
// Potrzebne, bo meter_data_t.type jest kopiowane Z KONFIGURACJI - dla licznika
// bez zapisanego klucza AES zostaje puste i mapowanie po typie nie ma na czym
// pracowac (log: "nieznany typ '' dla 814fb7a6").
static const char *default_field_from_decoder(const char *id) {
    int n = wmbus_decoder_get_count();
    meter_field_t fl[MAX_METER_VALUES];
    meter_data_t md;
    for (int i = 0; i < n; i++) {
        if (!wmbus_decoder_meter_copy(i, &md, fl) || strcasecmp(md.id_hex, id) != 0) continue;
        // beta460: zwracamy stala, nie wskaznik do lokalnej kopii pol
        for (int f = 0; f < md.field_count; f++) {
            const char *fn = md.fields[f].field;
            if (strcmp(fn, "energia_kwh") == 0) return "energia_kwh";
            if (strcmp(fn, "total_m3") == 0)    return "total_m3";
        }
        break;                      // licznik znaleziony, ale bez pola domyslnego
    }
    return NULL;
}

static void track_default_for_id(const char *id, const sih_config_t *cfg) {
    if (!id || !history_fs_ok()) return;

    const char *type = NULL;
    if (cfg) {
        for (int i = 0; i < cfg->meter_count; i++) {
            if (strcasecmp(cfg->meters[i].id_hex, id) == 0) {
                type = cfg->meters[i].type;
                break;
            }
        }
    }
    char dec_type[sizeof(((meter_data_t *)0)->type)] = "";
    if (!type || !type[0]) {
        int n = wmbus_decoder_get_count();
        meter_field_t fl[MAX_METER_VALUES];
        meter_data_t md;
        for (int i = 0; i < n; i++) {
            if (wmbus_decoder_meter_copy(i, &md, fl) && strcasecmp(md.id_hex, id) == 0) {
                strlcpy(dec_type, md.type, sizeof(dec_type));
                type = dec_type;
                break;
            }
        }
    }

    const char *field = default_field_for_type(type);
    if (!field) field = default_field_from_decoder(id);
    if (!field) {
        ESP_LOGW(TAG, "Historia: dla %s brak pola domyslnego (typ '%s')",
                 id, type ? type : "");
        return;
    }
    char key[40];
    snprintf(key, sizeof(key), "%s:%s", id, field);
    if (history_is_tracked(key)) return;
    history_set_tracked(key, true);
    if (history_is_tracked(key))
        ESP_LOGI(TAG, "Historia wlaczona automatycznie: %s", key);
    else
        ESP_LOGW(TAG, "Brak wolnego slotu historii dla %s", key);
}

// beta423: kolejnosc kart dashboardu (i stron e-inka) to kolejnosc w cfg.pins.
// Zbija wpisy do poczatku tablicy, zachowujac ich kolejnosc - dziura po
// odpietym liczniku nie moze przyjac nowego przypiecia w srodku listy.
static void pins_compact(sih_config_t *cfg) {
    int k = 0;
    for (int i = 0; i < MAX_PINS; i++) {
        if (!valid_meter_id(cfg->pins[i])) continue;
        if (k != i) memcpy(cfg->pins[k], cfg->pins[i], sizeof(cfg->pins[0]));
        k++;
    }
    for (int i = k; i < MAX_PINS; i++) cfg->pins[i][0] = 0;
}

static esp_err_t handle_dashboard(httpd_req_t *req) {
    sih_config_t cfg = nvs_config_get();
    if (req->method == HTTP_POST) {
        // 512 B: {"order":[...]} z 32 identyfikatorami to ok. 400 B.
        char body[512];
        read_body(req, body, sizeof(body));
        // POST {"order":["id1","id2",...]} - nowa kolejnosc przypietych.
        // Bierzemy tylko ID, ktore SA przypiete (z zapisu, nie z zapytania);
        // przypiete, ktorych zapytanie nie wymienia, ida na koniec w dotychczasowej
        // kolejnosci. Dzieki temu zapytanie nie moze niczego przypiac ani zgubic.
        char *op = strstr(body, "\"order\":[");
        if (op) {
            char out[MAX_PINS][12];
            memset(out, 0, sizeof(out));
            int k = 0;
            pins_compact(&cfg);
            op += 9;
            while (*op && *op != ']' && k < MAX_PINS) {
                char *q = strchr(op, '"');
                if (!q) break;
                char *e = strchr(q + 1, '"');
                if (!e) break;
                char id[12] = {0};
                int n = (int)(e - q - 1);
                if (n > 0 && n < (int)sizeof(id)) {
                    memcpy(id, q + 1, n);
                    for (int i = 0; i < MAX_PINS; i++) {
                        if (!valid_meter_id(cfg.pins[i]) || strcasecmp(cfg.pins[i], id) != 0) continue;
                        bool dup = false;
                        for (int j = 0; j < k; j++) if (strcasecmp(out[j], cfg.pins[i]) == 0) dup = true;
                        if (!dup) strlcpy(out[k++], cfg.pins[i], sizeof(out[0]));
                        break;
                    }
                }
                op = e + 1;
            }
            for (int i = 0; i < MAX_PINS && k < MAX_PINS; i++) {
                if (!valid_meter_id(cfg.pins[i])) continue;
                bool have = false;
                for (int j = 0; j < k; j++) if (strcasecmp(out[j], cfg.pins[i]) == 0) have = true;
                if (!have) strlcpy(out[k++], cfg.pins[i], sizeof(out[0]));
            }
            memcpy(cfg.pins, out, sizeof(out));
            nvs_config_save(&cfg);
            ESP_LOGI(TAG, "DASH POST: nowa kolejnosc (%d przypietych)", k);
            display_eink_wake();   // strony e-inka w nowej kolejnosci od razu
            resp_ok(req);
            return ESP_OK;
        }
        char id[12] = {0};
        char *p = strstr(body, "\"id\":\"");
        if (p) {
            p += 6;
            int n = 0;
            while (*p && *p != '"' && n < 11) id[n++] = *p++;
            id[n] = 0;
        }
        if (!valid_meter_id(id)) { resp_err(req, "zle id"); return ESP_OK; }
        bool want = (strstr(body, "\"pinned\":true") != NULL);
        ESP_LOGI(TAG, "DASH POST: id='%s' want=%d", id, want);
        // znajdz ID na liscie; slot pusty LUB ze smieciem (niepoprawne id) = wolny
        int idx = -1, freeIdx = -1;
        for (int i = 0; i < MAX_PINS; i++) {
            if (!valid_meter_id(cfg.pins[i])) {
                cfg.pins[i][0] = 0;       // wyczysc smiec
                if (freeIdx < 0) freeIdx = i;
            } else if (strcasecmp(cfg.pins[i], id) == 0) {
                idx = i;
            }
        }
        ESP_LOGI(TAG, "DASH POST: idx=%d freeIdx=%d", idx, freeIdx);
        if (want && idx < 0 && freeIdx >= 0) {
            // beta423: nowo przypiety licznik zawsze na KONIEC listy (kolejnosc kart)
            pins_compact(&cfg);
            freeIdx = -1;
            for (int i = 0; i < MAX_PINS; i++) if (!cfg.pins[i][0]) { freeIdx = i; break; }
            if (freeIdx < 0) { resp_err(req, "brak miejsca"); return ESP_OK; }
            strlcpy(cfg.pins[freeIdx], id, sizeof(cfg.pins[freeIdx]));
            nvs_config_save(&cfg);
            ESP_LOGI(TAG, "DASH POST: ZAPISANO '%s' na pozycji %d", id, freeIdx);
            // beta346: bez tego historia nie ruszala dla licznikow nieszyfrowanych -
            // automat siedzial wylacznie na sciezce zapisu klucza AES.
            track_default_for_id(id, &cfg);
            display_eink_wake();   // beta393: strona pojawia sie od razu
        } else if (!want && idx >= 0) {
            cfg.pins[idx][0] = 0;
            nvs_config_save(&cfg);
            ESP_LOGI(TAG, "DASH POST: USUNIETO z pozycji %d", idx);
            // beta393: strona e-inka znika od razu, nie po minucie.
            display_eink_wake();
        } else {
            ESP_LOGW(TAG, "DASH POST: NIC nie zapisano (want=%d idx=%d freeIdx=%d)", want, idx, freeIdx);
        }
        resp_ok(req);
        return ESP_OK;
    }
    // Statyczny bufor: 32 przypiecia + 32 pola nie zmieszcza sie w 256 B, a
    // handlery httpd i tak trzymaja juz na stosie kopie konfiguracji (3 kB).
    // snprintf zwraca dlugosc, ktora BY sie zapisala - bez clampowania pos
    // moglby przekroczyc rozmiar bufora i sizeof(s_resp_buf)-pos podwinelo by sie
    // do ogromnego size_t (zapis poza buforem przy wielu przypieciach).
    char *buf = s_resp_buf;
    int cap = (int)sizeof(s_resp_buf);
    int pos = snprintf(buf, cap, "{\"pinned\":[");
    bool first = true;
    for (int i = 0; i < MAX_PINS && pos < cap - 2; i++) {
        if (valid_meter_id(cfg.pins[i])) {
            int w = snprintf(buf + pos, cap - pos, "%s\"%s\"",
                             first ? "" : ",", cfg.pins[i]);
            if (w < 0 || w >= cap - pos) break;
            pos += w;
            first = false;
        }
    }
    if (pos < cap - 2) pos += snprintf(buf + pos, cap - pos, "],\"fields\":");
    if (pos < cap - 2) pos += nvs_config_dash_fields_json(buf + pos, cap - pos);
    // beta407: wodomierze cieplej wody - panel barwi im kropelke na czerwono.
    if (pos < cap - 2) pos += snprintf(buf + pos, cap - pos, ",\"hot\":");
    if (pos < cap - 2) pos += nvs_config_hot_water_json(buf + pos, cap - pos);
    if (pos < cap - 1) snprintf(buf + pos, cap - pos, "}");
    buf[cap - 1] = 0;
    resp_json(req, buf);
    return ESP_OK;
}

// POST /api/dashboard/field  body: {"field":"56989134:moc_kw","pinned":true}
// Wybor, KTORE pola licznika pokazuja sie jako kafelki na dashboardzie.
// Wczesniej dashboard pokazywal dokladnie te pola, ktore byly sledzone w
// historii - nie dalo sie miec kafelka bez zapisu na flash ani zapisu bez
// kafelka. Lista pol siedzi w osobnym blobie NVS (patrz nvs_config.c), wiec
// ten endpoint nie dotyka blobu "config".
static esp_err_t handle_dashboard_field(httpd_req_t *req) {
    char body[128];
    read_body(req, body, sizeof(body));
    char key[DASH_FIELD_LEN] = {0};
    char *p = strstr(body, "\"field\":\"");
    if (p) {
        p += 9;
        int n = 0;
        while (*p && *p != '"' && n < DASH_FIELD_LEN - 1) key[n++] = *p++;
        key[n] = 0;
    }
    // Klucz musi miec postac ID:pole - samo ID obsluguje /api/dashboard.
    char *colon = strchr(key, ':');
    if (!colon || colon == key || !colon[1]) { resp_err(req, "zle pole"); return ESP_OK; }
    *colon = 0;
    bool id_ok = valid_meter_id(key);
    *colon = ':';
    if (!id_ok) { resp_err(req, "zle id"); return ESP_OK; }

    bool want = (strstr(body, "\"pinned\":true") != NULL);
    ESP_LOGI(TAG, "DASH FIELD: '%s' want=%d", key, want);
    if (!nvs_config_dash_fields_set(key, want)) {
        resp_err(req, "lista pol dashboardu jest pelna");
        return ESP_OK;
    }
    resp_ok(req);
    return ESP_OK;
}

// POST /api/meter/hot  body: {"id":"19199688","hot":true|false}
// beta407: rodzaj wody dla wodomierza (zimna/ciepla). Odczyt idzie razem
// z GET /api/dashboard jako "hot":[...], wiec wystarcza jeden nowy URI.
static esp_err_t handle_meter_hot(httpd_req_t *req) {
    char body[96];
    read_body(req, body, sizeof(body));
    char id[12] = {0};
    char *p = strstr(body, "\"id\":\"");
    if (p) {
        p += 6;
        int n = 0;
        while (*p && *p != '"' && n < 11) id[n++] = *p++;
        id[n] = 0;
    }
    if (!valid_meter_id(id)) { resp_err(req, "zle id"); return ESP_OK; }
    bool hot = (strstr(body, "\"hot\":true") != NULL);
    if (!nvs_config_hot_water_set(id, hot)) { resp_err(req, "lista jest pelna"); return ESP_OK; }
    ESP_LOGI(TAG, "Wodomierz %s: %s woda", id, hot ? "ciepla" : "zimna");
    resp_ok(req);
    return ESP_OK;
}

// GET  /api/eink  -> {"clock":true}
// POST /api/eink  body {"clock":true|false}
// Wlacza/wylacza strone z zegarem na wyswietlaczu e-ink.
static esp_err_t handle_eink(httpd_req_t *req) {
    if (req->method == HTTP_POST) {
        char body[64];
        read_body(req, body, sizeof(body));
        // Akcje chwilowe sprawdzamy PRZED flaga zegara: cialo {"action":...}
        // nie zawiera klucza "clock", wiec wpadloby nizej w zapis clock=false
        // i przy okazji wylaczalo strone zegara.
        if (strstr(body, "\"action\":\"next\"")) {
            display_eink_request_next_page();
            resp_ok(req);
            return ESP_OK;
        }
        if (strstr(body, "\"action\":\"full\"")) {
            display_eink_request_full_refresh();
            resp_ok(req);
            return ESP_OK;
        }
        bool on = (strstr(body, "\"clock\":true") != NULL);
        nvs_config_set_eink_clock(on);
        // Nie rysujemy tutaj: e-ink to SPI wspoldzielone z CC1101, a handler
        // HTTP nie jest miejscem na taka operacje. Budzimy task odswiezania,
        // ktory zrobi to u siebie w ciagu chwili.
        display_eink_wake();
        resp_ok(req);
        return ESP_OK;
    }
    char buf[32];
    snprintf(buf, sizeof(buf), "{\"clock\":%s}", nvs_config_eink_clock() ? "true" : "false");
    resp_json(req, buf);
    return ESP_OK;
}

// GET  /api/meter/names -> {"id1":"nazwa1","id2":"nazwa2",...}
// POST /api/meter/name  body {"id":"56989134","name":"Licznik glowny"}
//   pusta nazwa kasuje wpis (powrot do ID).
static esp_err_t handle_meter_name(httpd_req_t *req) {
    if (req->method == HTTP_POST) {
        char body[512];
        int blen = read_body(req, body, sizeof(body));
        char id[12] = {0};
        char name[32] = {0};
        // beta463: cJSON zamiast szukania cudzyslowow - nazwa z cudzyslowem
        // urywala sie na znaku "\" i psula liste nazw w panelu.
        cJSON *j = blen > 0 ? cJSON_Parse(body) : NULL;
        const cJSON *ji = cJSON_GetObjectItemCaseSensitive(j, "id");
        const cJSON *jn = cJSON_GetObjectItemCaseSensitive(j, "name");
        if (cJSON_IsString(ji) && ji->valuestring) strlcpy(id, ji->valuestring, sizeof(id));
        if (cJSON_IsString(jn) && jn->valuestring) strlcpy(name, jn->valuestring, sizeof(name));
        cJSON_Delete(j);
        name_clean(name);
        if (!valid_meter_id(id)) { resp_err(req, "zle id"); return ESP_OK; }
        nvs_config_set_meter_name(id, name);
        ESP_LOGI(TAG, "NAZWA: id='%s' name='%s'", id, name);
        resp_ok(req);
        return ESP_OK;
    }
    // GET - zwroc mape ID -> nazwa (tylko wpisy z nazwa).
    const sih_config_t *cfg = nvs_config_ptr();
    char *buf = s_resp_buf;
    const int cap = (int)sizeof(s_resp_buf);
    int pos = snprintf(buf, cap, "{");
    bool first = true;
    for (int i = 0; i < MAX_PINS; i++) {
        if (cfg->names[i].id_hex[0] && cfg->names[i].name[0]) {
            char ne[2 * sizeof(cfg->names[0].name)];
            int w = snprintf(buf + pos, cap - pos, "%s\"%s\":\"%s\"",
                             first ? "" : ",", cfg->names[i].id_hex,
                             json_esc(cfg->names[i].name, ne, sizeof(ne)));
            if (w < 0 || w >= cap - pos - 1) break;
            pos += w;
            first = false;
        }
    }
    snprintf(buf + pos, cap - pos, "}");
    resp_json(req, buf);
    return ESP_OK;
}

static esp_err_t handle_led(httpd_req_t *req) {
    sih_config_t cfg = nvs_config_get();
    if (req->method == HTTP_POST) {
        char body[160];
        read_body(req, body, sizeof(body));
        cfg.led_enabled = (strstr(body, "\"enabled\":true") != NULL);
        cfg.led_only_pinned = (strstr(body, "\"only_pinned\":true") != NULL);
        char *p = strstr(body, "\"brightness\":");
        if (p) {
            int b = atoi(p + 13);
            if (b < 0) b = 0;
            if (b > 100) b = 100;
            cfg.led_brightness = (uint8_t)b;
        }
        p = strstr(body, "\"blink_ms\":");
        if (p) {
            int ms = atoi(p + 11);
            if (ms < 20) ms = 20;
            if (ms > 5000) ms = 5000;
            cfg.led_blink_ms = (uint16_t)ms;
        }
        nvs_config_save(&cfg);
        led_rx_set(cfg.led_enabled, cfg.led_brightness, cfg.led_blink_ms);
        resp_ok(req);
        return ESP_OK;
    }
    char buf[128];
    snprintf(buf, sizeof(buf),
             "{\"enabled\":%s,\"brightness\":%d,\"only_pinned\":%s,\"blink_ms\":%d}",
             cfg.led_enabled ? "true" : "false", cfg.led_brightness,
             cfg.led_only_pinned ? "true" : "false", cfg.led_blink_ms);
    resp_json(req, buf);
    return ESP_OK;
}

static esp_err_t handle_time(httpd_req_t *req) {
    if (req->method == HTTP_POST) {
        char body[64];
        read_body(req, body, sizeof(body));
        char *p = strstr(body, "\"ts\":");
        if (!p) { resp_json(req, "{\"ok\":false}"); return ESP_OK; }
        long long ts = atoll(p + 5);
        // sanity: 2023-11-14 .. 2036 (jak ARC_TS_MIN/MAX w history.c)
        if (ts < 1700000000LL || ts > 2100000000LL) {
            resp_json(req, "{\"ok\":false}");
            return ESP_OK;
        }
        // Nie nadpisuj czasu juz zsynchronizowanego przez SNTP - ten jest
        // dokladniejszy niz zegar przegladarki.
        time_t now = time(NULL);
        if (now > 1700000000) { resp_json(req, "{\"ok\":true,\"kept\":true}"); return ESP_OK; }
        setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
        tzset();
        struct timeval tv = { .tv_sec = (time_t)ts, .tv_usec = 0 };
        settimeofday(&tv, NULL);
        ESP_LOGI(TAG, "Czas ustawiony z przegladarki: %lld", ts);
        resp_json(req, "{\"ok\":true}");
        return ESP_OK;
    }
    time_t now = time(NULL);
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"ts\":%lld,\"valid\":%s}",
             (long long)now, (now > 1700000000) ? "true" : "false");
    resp_json(req, buf);
    return ESP_OK;
}

static esp_err_t handle_logs_cfg(httpd_req_t *req) {
    sih_config_t cfg = nvs_config_get();
    if (req->method == HTTP_POST) {
        char body[64];
        read_body(req, body, sizeof(body));
        cfg.logs_enabled = (strstr(body, "\"enabled\":true") != NULL);
        nvs_config_save(&cfg);
        resp_ok(req);
        return ESP_OK;
    }
    char buf[32];
    snprintf(buf, sizeof(buf), "{\"enabled\":%s}",
             cfg.logs_enabled ? "true" : "false");
    resp_json(req, buf);
    return ESP_OK;
}

static esp_err_t handle_led_status(httpd_req_t *req) {
    sih_config_t cfg = nvs_config_get();
    if (req->method == HTTP_POST) {
        char body[96];
        read_body(req, body, sizeof(body));
        cfg.led_status_enabled = (strstr(body, "\"enabled\":true") != NULL);
        char *p = strstr(body, "\"brightness\":");
        if (p) {
            int b = atoi(p + 13);
            if (b < 0) b = 0;
            if (b > 100) b = 100;
            cfg.led_status_brightness = (uint8_t)b;
        }
        nvs_config_save(&cfg);
        led_status_set(cfg.led_status_enabled, cfg.led_status_brightness);
        resp_ok(req);
        return ESP_OK;
    }
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"enabled\":%s,\"brightness\":%d}",
             cfg.led_status_enabled ? "true" : "false", cfg.led_status_brightness);
    resp_json(req, buf);
    return ESP_OK;
}

static esp_err_t handle_config_meter(httpd_req_t *req) {
    char body[512];
    int blen = read_body(req, body, sizeof(body));
    if (blen <= 0) { resp_err(req, "pusty lub uszkodzony body"); return ESP_OK; }

    // Poprzednio bylo strstr(body, "\"id\":\"") + sscanf - podatne na injection
    // (np. wartosc "foo\"id\":\"HACK" innego pola sprawiala ze sscanf lapal
    // podszyte ID) i na sfalszowane typy JSON. cJSON parsuje ze scisla typologia
    // i zapewnia terminator na kazdym stringu.
    cJSON *root = cJSON_Parse(body);
    if (!root) { resp_err(req, "zly JSON"); return ESP_OK; }
    const cJSON *jid   = cJSON_GetObjectItemCaseSensitive(root, "id");
    const cJSON *jtype = cJSON_GetObjectItemCaseSensitive(root, "type");
    const cJSON *jkey  = cJSON_GetObjectItemCaseSensitive(root, "key");
    const cJSON *jname = cJSON_GetObjectItemCaseSensitive(root, "name");
    const cJSON *jdel  = cJSON_GetObjectItemCaseSensitive(root, "del");
    if (!cJSON_IsString(jid) || !jid->valuestring || !*jid->valuestring) {
        cJSON_Delete(root); resp_err(req, "brak id"); return ESP_OK;
    }
    char id[12]   = {0}; strlcpy(id, jid->valuestring, sizeof(id));
    char type[16] = {0}; if (cJSON_IsString(jtype) && jtype->valuestring) strlcpy(type, jtype->valuestring, sizeof(type));
    char key[33]  = {0}; if (cJSON_IsString(jkey)  && jkey->valuestring)  strlcpy(key,  jkey->valuestring,  sizeof(key));
    char name[32] = {0}; if (cJSON_IsString(jname) && jname->valuestring) strlcpy(name, jname->valuestring, sizeof(name));
    name_clean(name);
    bool do_del = (jdel != NULL);   // dowolna obecnosc pola "del" oznacza usun
    cJSON_Delete(root);

    sih_config_t cfg = nvs_config_get();
    int idx = -1;
    for (int i = 0; i < cfg.meter_count; i++)
        if (strcasecmp(cfg.meters[i].id_hex, id) == 0) { idx = i; break; }

    // Usuwanie licznika: body zawiera "del":1 (lub cokolwiek pod kluczem "del")
    if (do_del) {
        if (idx >= 0) {
            for (int i = idx; i < cfg.meter_count - 1; i++)
                cfg.meters[i] = cfg.meters[i + 1];
            cfg.meter_count--;
            memset(&cfg.meters[cfg.meter_count], 0, sizeof(meter_config_t));
            nvs_config_save(&cfg);
        }
        resp_ok(req);
        return ESP_OK;
    }
    bool new_meter = false;
    if (idx < 0) {
        if (cfg.meter_count >= MAX_METERS) { resp_err(req, "limit licznikow"); return ESP_OK; }
        idx = cfg.meter_count++;
        new_meter = true;
        memset(&cfg.meters[idx], 0, sizeof(meter_config_t));
        strlcpy(cfg.meters[idx].id_hex, id, sizeof(cfg.meters[idx].id_hex));
    }
    if (strlen(type)) strlcpy(cfg.meters[idx].type, type, sizeof(cfg.meters[idx].type));
    strlcpy(cfg.meters[idx].key, key, sizeof(cfg.meters[idx].key)); // pusty = brak klucza
    if (strlen(name))
        strlcpy(cfg.meters[idx].name, name, sizeof(cfg.meters[idx].name));
    else if (strlen(cfg.meters[idx].name) == 0)
        strlcpy(cfg.meters[idx].name, id, sizeof(cfg.meters[idx].name));
    cfg.meters[idx].enabled = true;
    nvs_config_save(&cfg);
    if (new_meter) track_default_meter_field(&cfg.meters[idx]);
    resp_ok(req);
    return ESP_OK;
}

static esp_err_t handle_config_get(httpd_req_t *req) {
    // beta463: 8 licznikow z kluczami AES i dlugimi nazwami nie miescilo sie
    // w 1024 B - odpowiedz sie urywala, a zapis wychodzil poza bufor na stosie.
    const sih_config_t *cfg = nvs_config_ptr();
    char *buf = s_resp_buf;
    const int cap = (int)sizeof(s_resp_buf);
    char e1[2 * sizeof(cfg->wifi_ssid)], e2[2 * sizeof(cfg->meters[0].key)], e3[2 * sizeof(cfg->meters[0].name)];
    int n = snprintf(buf, cap,
        "{\"wifi_ssid\":\"%s\",\"ap_ssid\":\"%s\","
        "\"freq_mhz\":%.3f,\"meters\":[",
        json_esc(cfg->wifi_ssid, e1, sizeof(e1)), cfg->ap_ssid, cfg->freq_mhz
    );
    for (int i = 0; i < cfg->meter_count && i < MAX_METERS; i++) {
        const meter_config_t *m = &cfg->meters[i];
        char e4[2 * sizeof(m->id_hex)], e5[2 * sizeof(m->type)];
        int w = snprintf(buf + n, cap - n,
            "%s{\"id\":\"%s\",\"type\":\"%s\",\"name\":\"%s\",\"key\":\"%s\",\"enabled\":%s}",
            i > 0 ? "," : "",
            json_esc(m->id_hex, e4, sizeof(e4)), json_esc(m->type, e5, sizeof(e5)),
            json_esc(m->name, e3, sizeof(e3)), json_esc(m->key, e2, sizeof(e2)),
            m->enabled ? "true" : "false"
        );
        if (w < 0 || w >= cap - n - 2) break;
        n += w;
    }
    snprintf(buf + n, cap - n, "]}");
    resp_json(req, buf);
    return ESP_OK;
}

static esp_err_t handle_config_wifi(httpd_req_t *req) {
    char body[256];
    int blen = read_body(req, body, sizeof(body));
    if (blen <= 0) { resp_err(req, "pusty lub uszkodzony body"); return ESP_OK; }
    cJSON *root = cJSON_Parse(body);
    if (!root) { resp_err(req, "zly JSON"); return ESP_OK; }
    const cJSON *jssid = cJSON_GetObjectItemCaseSensitive(root, "ssid");
    const cJSON *jpass = cJSON_GetObjectItemCaseSensitive(root, "password");
    if (!cJSON_IsString(jssid) || !jssid->valuestring || !*jssid->valuestring) {
        cJSON_Delete(root); resp_err(req, "brak ssid"); return ESP_OK;
    }
    char ssid[64] = {0}; strlcpy(ssid, jssid->valuestring, sizeof(ssid));
    char pass[64] = {0};
    if (cJSON_IsString(jpass) && jpass->valuestring)
        strlcpy(pass, jpass->valuestring, sizeof(pass));
    cJSON_Delete(root);
    resp_ok(req);
    vTaskDelay(pdMS_TO_TICKS(500));
    wifi_manager_reconnect(ssid, pass);
    return ESP_OK;
}

static esp_err_t handle_ota_url(httpd_req_t *req) {
    char body[512];
    int blen = read_body(req, body, sizeof(body));
    if (blen <= 0) { resp_err(req, "pusty lub uszkodzony body"); return ESP_OK; }
    cJSON *root = cJSON_Parse(body);
    if (!root) { resp_err(req, "zly JSON"); return ESP_OK; }
    const cJSON *jurl = cJSON_GetObjectItemCaseSensitive(root, "url");
    if (!cJSON_IsString(jurl) || !jurl->valuestring || !*jurl->valuestring) {
        cJSON_Delete(root); resp_err(req, "brak url"); return ESP_OK;
    }
    char url[480] = {0};
    strlcpy(url, jurl->valuestring, sizeof(url));
    cJSON_Delete(root);

    // Fail-fast whitelist: jesli URL nie zaczyna sie od dozwolonego prefiksu,
    // NIE uruchamiamy nawet taska OTA - zwracamy 400 od razu. Zapisujemy do
    // logu dla diagnostyki (userpanel widzi tez blad). ota_url_task ma ten sam
    // check jako defence-in-depth (URL z GitHub API mogl teoretycznie podac cos
    // spoza whitelisty gdyby response byl zmanipulowany).
    if (!ota_url_allowed(url)) {
        ESP_LOGW(TAG, "OTA: URL '%s' odrzucony (poza whitelist)", url);
        httpd_resp_set_status(req, "400 Bad Request");
        resp_json(req, "{\"error\":\"Dozwolone tylko wydania smartinhome/SIHOS17 na GitHubie i www.smartinhome.pl (https)\"}");
        return ESP_OK;
    }
    resp_ok(req);
    history_flush();   // beta466: jak przy aktualizacji z GitHuba - nie gub biezacej godziny
    ota_start_from_url(url);
    return ESP_OK;
}

static esp_err_t handle_ota_upload(httpd_req_t *req) {
    // Zapis STRUMIENIOWY wprost do partycji OTA. Wczesniej caly obraz ladowal
    // do RAM przez malloc(len) - przy firmware wazacym ponad 1 MB i ok. 240 kB
    // wolnej sterty alokacja nie miala prawa sie udac, wiec wgrywanie pliku
    // nigdy nie dzialalo. To jedyna droga aktualizacji w trybie AP, gdzie modul
    // nie ma dostepu do internetu i nie pobierze niczego z GitHuba.
    size_t len = req->content_len;
    if (len < 1024 || len > 2 * 1024 * 1024) {
        resp_err(req, "nieprawidlowy rozmiar pliku");
        return ESP_OK;
    }
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) { resp_err(req, "brak partycji OTA"); return ESP_OK; }
    // Sanity: content_len ktore nie miesci sie w partycji nigdy nie moze byc
    // poprawnym obrazem. Wczesniej brak tego checka pozwalal esp_ota_end zwrocic
    // sukces z niepelnym obrazem (jesli klient zamknal polaczenie w polowie) i
    // esp_ota_set_boot_partition ustawial cegle - restart w nieuruchamialny bin.
    if (len > part->size) {
        ESP_LOGW(TAG, "OTA upload: content_len %u > partycja %u", (unsigned)len, (unsigned)part->size);
        httpd_resp_set_status(req, "413 Payload Too Large");
        resp_json(req, "{\"error\":\"obraz wiekszy od partycji OTA\"}");
        return ESP_OK;
    }

    // beta466: dwa zapisy naraz do tej samej partycji daja uszkodzony obraz.
    if (ota_in_progress()) { resp_err(req, "aktualizacja z internetu juz trwa"); return ESP_OK; }

    const int CH = 4096;
    char *buf = malloc(CH);
    if (!buf) { resp_err(req, "brak pamieci"); return ESP_OK; }

    // beta466: najpierw poczatek pliku - obcy albo uszkodzony plik odpada, zanim
    // cokolwiek zapisze sie na flash (tam lezy poprzednia wersja, do ktorej
    // modul moze wrocic).
    int64_t t0 = esp_timer_get_time();
    int head = 0, stall = 0;
    while (head < OTA_HEAD_NEED) {
        int r = httpd_req_recv(req, buf + head, OTA_HEAD_NEED - head);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++stall <= 6) continue;
        if (r <= 0) { free(buf); resp_err(req, "blad odbioru pliku"); return ESP_OK; }
        head += r;
    }
    const char *bad = ota_image_check(buf, (size_t)head);
    if (bad) {
        free(buf);
        ESP_LOGW(TAG, "OTA upload: %s", bad);
        resp_err(req, bad);
        return ESP_OK;
    }
    ota_confirm_now("aktualizacja z panelu");   // bez tego esp_ota_begin odmawia

    esp_ota_handle_t h = 0;
    if (esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &h) != ESP_OK) {
        free(buf); resp_err(req, "esp_ota_begin nieudane"); return ESP_OK;
    }
    // beta444: na LittleFS zrzut jest szybki - wraca, zeby aktualizacja nie gubila
    // do godziny stanu. Gdyby zapis jednak utknal, sih_wd zrestartuje modul.
    history_flush();

    size_t got = (size_t)head;
    bool ok = esp_ota_write(h, buf, (size_t)head) == ESP_OK;
    stall = 0;
    while (ok && got < len) {
        if (esp_timer_get_time() - t0 > UPLOAD_MAX_US) { ok = false; break; }
        int want = (len - got > (size_t)CH) ? CH : (int)(len - got);
        int r = httpd_req_recv(req, buf, want);
        // beta463: chwilowy zastoj WiFi (timeout 5 s) nie przerywa wgrywania.
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++stall <= 6) continue;
        if (r <= 0) { ok = false; break; }
        stall = 0;
        sih_wd_http_enter(req->uri);   // kazda porcja to postep dla straznika WWW
        if (esp_ota_write(h, buf, r) != ESP_OK) { ok = false; break; }
        got += r;
    }
    free(buf);

    if (!ok || got != len) {
        esp_ota_abort(h);
        resp_err(req, "blad odbioru pliku");
        return ESP_OK;
    }
    if (esp_ota_end(h) != ESP_OK) {
        resp_err(req, "obraz niepoprawny");
        return ESP_OK;
    }
    if (esp_ota_set_boot_partition(part) != ESP_OK) {
        resp_err(req, "nie mozna ustawic partycji");
        return ESP_OK;
    }
    ESP_LOGI(TAG, "OTA z pliku: %u B zapisane do %s, restart", (unsigned)got, part->label);
    resp_ok(req);
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

static esp_err_t handle_ota_github(httpd_req_t *req) {
    // ?channel=beta -> kanal beta; domyslnie (lub channel=stable) -> oficjalny
    // beta410: &tag= - najnowszy tag bety znany panelowi, modul nie pyta API
    bool beta = false;
    char query[128];
    char tag[48] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char val[16];
        if (httpd_query_key_value(query, "channel", val, sizeof(val)) == ESP_OK)
            beta = (strcmp(val, "beta") == 0);
        if (httpd_query_key_value(query, "tag", tag, sizeof(tag)) != ESP_OK) tag[0] = 0;
    }
    resp_ok(req);
    // beta444: na LittleFS zrzut jest szybki - wraca, zeby aktualizacja nie gubila
    // do godziny stanu. Gdyby zapis jednak utknal, sih_wd zrestartuje modul.
    history_flush();
    ota_start_from_github(beta, tag);
    return ESP_OK;
}

// beta411: {"auto":true|false} - przelacznik, {"action":"check"} - sprawdz teraz
static esp_err_t handle_update(httpd_req_t *req) {
    char body[64];
    read_body(req, body, sizeof(body));
    if (strstr(body, "\"action\":\"check\"")) {
        ota_update_check_now();
        resp_ok(req);
        return ESP_OK;
    }
    if (strstr(body, "\"auto\":")) {
        bool on = (strstr(body, "\"auto\":true") != NULL);
        nvs_config_set_upd_check(on);
        ota_update_set_auto(on);
        resp_ok(req);
        return ESP_OK;
    }
    resp_err(req, "nieznane polecenie");
    return ESP_OK;
}

static esp_err_t handle_ota_status(httpd_req_t *req) {
    ota_status_t st = ota_get_status();
    const char *states[] = {"idle","downloading","writing","success","failed","uptodate"};
    char buf[200];
    snprintf(buf, sizeof(buf),
        "{\"state\":\"%s\",\"progress\":%d,\"error\":\"%s\"}",
        states[st.state], st.progress_pct, st.error
    );
    resp_json(req, buf);
    return ESP_OK;
}

static esp_err_t handle_restart(httpd_req_t *req) {
    history_flush();   // nie trac krzywej dnia i biezacej godziny przy restarcie
    resp_ok(req);
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

static esp_err_t handle_factory_reset(httpd_req_t *req) {
    resp_ok(req);
    vTaskDelay(pdMS_TO_TICKS(500));
    // Historia i lista sledzonych pol leza na OSOBNYM systemie plikow, nie w NVS -
    // bez tego po resecie zostawaly wykresy i zaznaczone wartosci.
    cfg_mirror_drop();    // beta466: najpierw kopia ustawien, inaczej wrocilyby po starcie
    history_erase_all();
    nvs_config_reset();   // kasuje cala konfiguracje (liczniki, klucze, wifi, dashboard)
    esp_restart();
    return ESP_OK;
}

// ===== Kopia zapasowa =====
// Format pliku .sihbak (binarny):
//   [4B "SBAK"][1B wersja=1]
//   [4B len config][config: sih_config_t]
//   powtarzane dla kazdego pliku historii:
//     [1B len nazwy][nazwa][4B len danych][dane]
//   [1B 0x00 = koniec listy plikow]
#define BACKUP_MAGIC "SBAK"
#define BACKUP_VER   4   // v3: przypiecia i nazwy licznikow; v4: pliki historii w ukladzie LittleFS (beta443)

// helper: dopisz do bufora z kontrola pojemnosci
static int buf_append(char *buf, int *pos, int cap, const void *data, int len) {
    if (*pos + len > cap) return 0;
    memcpy(buf + *pos, data, len);
    *pos += len;
    return 1;
}

static esp_err_t handle_mqtt_cfg(httpd_req_t *req) {
    sih_config_t cfg = nvs_config_get();
    if (req->method == HTTP_GET) {
        uint32_t sent = 0, failed = 0;
        mqtt_pub_stats(&sent, &failed);
        uint32_t sent_d = 0, failed_d = 0;
        mqtt_pub_stats_day(&sent_d, &failed_d);
        char buf[700];
        char he[2 * sizeof(cfg.mqtt_host)], ue[2 * sizeof(cfg.mqtt_user)], pe[2 * sizeof(cfg.mqtt_prefix)];
        // Hasla NIE zwracamy - panel pokazuje tylko, czy jest ustawione.
        snprintf(buf, sizeof(buf),
            "{\"enabled\":%s,\"host\":\"%s\",\"port\":%u,\"user\":\"%s\","
            "\"has_pass\":%s,\"prefix\":\"%s\",\"ha\":%s,"
            "\"connected\":%s,\"sent\":%" PRIu32 ",\"failed\":%" PRIu32 ","
            "\"sent_today\":%" PRIu32 ",\"failed_today\":%" PRIu32 "}",
            cfg.mqtt_enabled ? "true" : "false", json_esc(cfg.mqtt_host, he, sizeof(he)),
            (unsigned)cfg.mqtt_port, json_esc(cfg.mqtt_user, ue, sizeof(ue)),
            cfg.mqtt_pass[0] ? "true" : "false", json_esc(cfg.mqtt_prefix, pe, sizeof(pe)),
            cfg.mqtt_ha_discovery ? "true" : "false",
            mqtt_pub_connected() ? "true" : "false", sent, failed,
            sent_d, failed_d);
        resp_json(req, buf);
        return ESP_OK;
    }
    // beta463: cJSON zamiast sscanf. Haslo ze znakiem " albo \\ zapisywalo sie
    // z ukosnikami z JSON-a i broker je odrzucal, a wyczyszczony login zostawal.
    char body[768];
    int len = read_body(req, body, sizeof(body));
    cJSON *js = len > 0 ? cJSON_Parse(body) : NULL;
    if (!js) { resp_err(req, "brak danych"); return ESP_OK; }
    const cJSON *v;
    cfg.mqtt_enabled      = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(js, "enabled"));
    cfg.mqtt_ha_discovery = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(js, "ha"));
    v = cJSON_GetObjectItemCaseSensitive(js, "host");
    if (cJSON_IsString(v) && v->valuestring[0]) strlcpy(cfg.mqtt_host, v->valuestring, sizeof(cfg.mqtt_host));
    v = cJSON_GetObjectItemCaseSensitive(js, "prefix");
    if (cJSON_IsString(v) && v->valuestring[0]) {
        strlcpy(cfg.mqtt_prefix, v->valuestring, sizeof(cfg.mqtt_prefix));
        // znaki niedozwolone w temacie MQTT albo psujace JSON ogloszen HA
        for (char *c = cfg.mqtt_prefix; *c; c++)
            if (*c == '"' || *c == '\\' || *c == '#' || *c == '+' || (unsigned char)*c < 0x20) *c = '_';
    }
    // Puste haslo = zostaw dotychczasowe (panel go nie zna i wysyla pusty ciag).
    v = cJSON_GetObjectItemCaseSensitive(js, "pass");
    if (cJSON_IsString(v) && v->valuestring[0]) strlcpy(cfg.mqtt_pass, v->valuestring, sizeof(cfg.mqtt_pass));
    // Pusty login = broker bez logowania, wtedy haslo tez jest zbedne.
    v = cJSON_GetObjectItemCaseSensitive(js, "user");
    if (cJSON_IsString(v)) {
        strlcpy(cfg.mqtt_user, v->valuestring, sizeof(cfg.mqtt_user));
        if (!cfg.mqtt_user[0]) cfg.mqtt_pass[0] = 0;
    }
    v = cJSON_GetObjectItemCaseSensitive(js, "port");
    if (cJSON_IsNumber(v) && v->valueint > 0 && v->valueint < 65536) cfg.mqtt_port = (uint16_t)v->valueint;
    cJSON_Delete(js);
    if (!cfg.mqtt_port) cfg.mqtt_port = 1883;
    if (!cfg.mqtt_prefix[0]) snprintf(cfg.mqtt_prefix, sizeof(cfg.mqtt_prefix), "sihos17");

    nvs_config_save(&cfg);
    // Przelacz klienta od razu, bez restartu modulu.
    mqtt_pub_stop();
    if (cfg.mqtt_enabled && wifi_manager_get_state() == WIFI_STATE_CONNECTED)
        mqtt_pub_start();
    resp_ok(req);
    return ESP_OK;
}

// beta388: test publikacji MQTT. POST startuje test, GET odpytuje o wynik
// (panel pyta co 300 ms). Obie metody zwracaja ten sam JSON ze stanem.
static esp_err_t handle_mqtt_test(httpd_req_t *req) {
    if (req->method == HTTP_POST) mqtt_pub_test_start();
    char buf[512];
    mqtt_pub_test_status(buf, sizeof(buf));
    resp_json(req, buf);
    return ESP_OK;
}

// beta390: serwer API ESPHome. GET - stan, POST {"enabled":bool}.
static esp_err_t handle_esphome(httpd_req_t *req) {
    if (req->method == HTTP_POST) {
        char body[64];
        if (read_body(req, body, sizeof(body)) <= 0) { resp_err(req, "brak danych"); return ESP_OK; }
        bool on = (strstr(body, "\"enabled\":true") != NULL);
        esphome_api_set_enabled(on);
        esphome_api_stop();
        if (on && wifi_manager_get_state() == WIFI_STATE_CONNECTED)
            esphome_api_start();
    }
    char buf[512];
    esphome_api_status_json(buf, sizeof(buf));
    resp_json(req, buf);
    return ESP_OK;
}

// beta394: staly adres IP. GET - ustawienia i obecny adres; POST
// {"static":bool,"ip","mask","gw","dns"} zapisuje i restartuje modul,
// POST {"confirm":true} potwierdza adres (panel otwarty pod nowym IP).
static esp_err_t handle_netcfg(httpd_req_t *req) {
    if (req->method == HTTP_POST) {
        char body[256];
        if (read_body(req, body, sizeof(body)) <= 0) { resp_err(req, "brak danych"); return ESP_OK; }
        if (strstr(body, "\"confirm\":true")) {
            wifi_manager_netcfg_confirm();
        } else if (strstr(body, "\"ap_pass\":")) {
            // beta466: haslo sieci modulu (AP). Puste = nowe losowe.
            cJSON *j = cJSON_Parse(body);
            const cJSON *p = j ? cJSON_GetObjectItemCaseSensitive(j, "ap_pass") : NULL;
            const char *err = cJSON_IsString(p) ? wifi_manager_ap_pass_set(p->valuestring) : "zly JSON";
            cJSON_Delete(j);
            if (err) { resp_err(req, err); return ESP_OK; }
            char out[640];
            wifi_manager_netcfg_json(out, sizeof(out));
            resp_json(req, out);
            vTaskDelay(pdMS_TO_TICKS(500));   // zmiana rozlacza klientow AP - najpierw odpowiedz
            wifi_manager_ap_pass_apply();
            display_eink_wake();
            return ESP_OK;
        } else {
            bool on = (strstr(body, "\"static\":true") != NULL);
            char ip[16] = "", mask[16] = "", gw[16] = "", dns[16] = "";
            const char *p;
            if ((p = strstr(body, "\"ip\":\"")))   sscanf(p, "\"ip\":\"%15[^\"]\"", ip);
            if ((p = strstr(body, "\"mask\":\""))) sscanf(p, "\"mask\":\"%15[^\"]\"", mask);
            if ((p = strstr(body, "\"gw\":\"")))   sscanf(p, "\"gw\":\"%15[^\"]\"", gw);
            if ((p = strstr(body, "\"dns\":\"")))  sscanf(p, "\"dns\":\"%15[^\"]\"", dns);
            const char *err = wifi_manager_netcfg_save(on, ip, mask, gw, dns);
            if (err) { resp_err(req, err); return ESP_OK; }
            resp_ok(req);
            vTaskDelay(pdMS_TO_TICKS(800));   // odpowiedz musi dojsc przed restartem
            esp_restart();
            return ESP_OK;
        }
    }
    char buf[640];
    wifi_manager_netcfg_json(buf, sizeof(buf));
    resp_json(req, buf);
    return ESP_OK;
}

// beta396: zuzycie na dashboardzie - wartosci dla sledzonych pol narastajacych
// (to samo wyliczenie co e-ink: history_display_summary, dane godzinowe z RAM,
// bez czytania flasha). beta402: zawsze wlaczone, bez przelacznika w Systemie;
// "enabled" zostaje w odpowiedzi dla zgodnosci panelu.
static esp_err_t handle_dash_usage(httpd_req_t *req) {
    const int cap = 6144;
    char *buf = malloc(cap);
    if (!buf) { httpd_resp_send_500(req); return ESP_OK; }
    int n = snprintf(buf, cap, "{\"enabled\":true,\"items\":[");
    {
        static char ids[24][12];       // statyczne - stos zadania httpd jest wspolny
        // beta408: do 24 pol na licznik (tyle, ile miejsc na liste sledzonych) -
        // przy 8 licznik energii z taryfami T1/T2 tracil czesc pol.
        static char keys[24][40];
        int nid = history_tracked_meter_ids(ids, 24);
        bool first = true;
        for (int i = 0; i < nid && n < cap - 256; i++) {
            int nk = history_keys_for_id(ids[i], keys, 24);
            for (int k = 0; k < nk && n < cap - 256; k++) {
                if (!strchr(keys[k], ':')) continue;   // stary klucz bez nazwy pola
                hist_display_t s;
                if (!history_display_summary(keys[k], &s) || !s.cumulative || !s.has_value) continue;
                char d0[24] = "null", d1[24] = "null", d2[24] = "null";
                if (s.has_today)      snprintf(d0, sizeof(d0), "%.3f", s.today);
                if (s.has_yesterday)  snprintf(d1, sizeof(d1), "%.3f", s.yesterday);
                if (s.has_day_before) snprintf(d2, sizeof(d2), "%.3f", s.day_before);
                n += snprintf(buf + n, cap - n,
                              "%s{\"k\":\"%s\",\"kind\":%d,\"ts\":%u,\"d0\":%s,\"d1\":%s,\"d2\":%s}",
                              first ? "" : ",", keys[k], s.kind, (unsigned)s.last_ts, d0, d1, d2);
                first = false;
            }
        }
    }
    if (n < cap) snprintf(buf + n, cap - n, "]}");
    resp_json(req, buf);
    free(buf);
    return ESP_OK;
}

// beta443: jeden plik historii do strumienia kopii.
typedef struct { httpd_req_t *req; char *ch; int cap; long sent; esp_err_t err; } bk_ctx_t;

// beta463: po zerwaniu polaczenia nie ma do kogo wysylac. Wczesniej petla szla
// dalej przez cala historie i trzymala serwer WWW oraz zapis historii.
static void bk_send(bk_ctx_t *c, const void *d, int n) {
    if (c->err == ESP_OK) c->err = httpd_resp_send_chunk(c->req, (const char *)d, n);
    if (c->err == ESP_OK) c->sent += n;
}

static void bk_send_file(void *vctx, const char *rel, const char *path) {
    bk_ctx_t *c = (bk_ctx_t *)vctx;
    if (c->err != ESP_OK) return;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz <= 0) { fclose(f); return; }
    sih_wd_http_enter(c->req->uri);   // kazdy plik to postep dla straznika WWW
    uint8_t nlen = (uint8_t)strlen(rel);
    uint32_t dlen = (uint32_t)fsz;
    int pos = 0;
    buf_append(c->ch, &pos, c->cap, &nlen, 1);
    buf_append(c->ch, &pos, c->cap, rel, nlen);
    buf_append(c->ch, &pos, c->cap, &dlen, 4);
    bk_send(c, c->ch, pos);
    long left = fsz;
    while (left > 0 && c->err == ESP_OK) {
        int want = (left > c->cap) ? c->cap : (int)left;
        int rd = fread(c->ch, 1, want, f);
        if (rd <= 0) break;
        bk_send(c, c->ch, rd);
        left -= rd;
    }
    // Plik krotszy niz zapowiedziany rozmiar rozjechalby caly format kopii -
    // dopelniamy zerami (przy odtwarzaniu plik i tak zostanie sprawdzony).
    if (left > 0 && c->err == ESP_OK) {
        ESP_LOGW(TAG, "Kopia: %s odczytany czesciowo (brakuje %ld B)", rel, left);
        memset(c->ch, 0, c->cap);
        while (left > 0 && c->err == ESP_OK) {
            int z = (left > c->cap) ? c->cap : (int)left;
            bk_send(c, c->ch, z);
            left -= z;
        }
    }
    fclose(f);
}

static esp_err_t handle_backup_get(httpd_req_t *req) {
    // Kopia wysylana STRUMIENIOWO. Wczesniej budowala sie w buforze 60 kB w RAM,
    // przez co miescily sie w niej tylko biezace pliki historii (168 godzin =
    // 7 dni), a dwuletnie archiwum ha_*.bin bylo pomijane - po roku samo
    // archiwum to ok. 68 kB na jedno pole. Strumieniowanie znosi limit rozmiaru
    // i zbija zuzycie pamieci z 60 kB do 2 kB.
    const int CH = 2048;
    char *ch = malloc(CH);
    if (!ch) { resp_err(req, "brak pamieci na kopie"); return ESP_OK; }

    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition",
                       "attachment; filename=\"sih-backup.sihbak\"");

    int pos = 0;
    bk_ctx_t bc = { .req = req, .ch = ch, .cap = CH, .sent = 0, .err = ESP_OK };
    buf_append(ch, &pos, CH, BACKUP_MAGIC, 4);
    uint8_t ver = BACKUP_VER;
    buf_append(ch, &pos, CH, &ver, 1);

    const sih_config_t *cfg = nvs_config_ptr();
    uint8_t mc = cfg->meter_count;
    if (mc > MAX_METERS) mc = MAX_METERS;
    buf_append(ch, &pos, CH, &mc, 1);
    uint32_t mlen = (uint32_t)mc * sizeof(meter_config_t);
    buf_append(ch, &pos, CH, &mlen, 4);
    bk_send(&bc, ch, pos);
    if (mlen) bk_send(&bc, cfg->meters, (int)mlen);

    // przypiecia do dashboardu i wlasne nazwy licznikow
    uint8_t np = 0, nn = 0;
    for (int i = 0; i < MAX_PINS; i++) {
        if (cfg->pins[i][0]) np++;
        if (cfg->names[i].id_hex[0] && cfg->names[i].name[0]) nn++;
    }
    bk_send(&bc, &np, 1);
    for (int i = 0; i < MAX_PINS; i++)
        if (cfg->pins[i][0]) bk_send(&bc, cfg->pins[i], 12);
    bk_send(&bc, &nn, 1);
    for (int i = 0; i < MAX_PINS; i++)
        if (cfg->names[i].id_hex[0] && cfg->names[i].name[0])
            bk_send(&bc, &cfg->names[i], (int)sizeof(cfg->names[0]));

    // pliki historii: najpierw stan (h_), lista sledzonych i archiwum godzinowe,
    // krzywe 5-min na koncu - gdyby pobieranie sie urwalo, kopia ma przynajmniej
    // to, co potrzebne do slupkow godzinowych. beta443: uklad katalogow LittleFS.
    history_fs_hold();
    history_export_each(0, bk_send_file, &bc);
    history_export_each(1, bk_send_file, &bc);
    history_fs_release();
    uint8_t endmark = 0;
    bk_send(&bc, &endmark, 1);
    free(ch);
    if (bc.err != ESP_OK) {
        ESP_LOGW(TAG, "Kopia przerwana po %ld B - przegladarka sie rozlaczyla", bc.sent);
        return ESP_FAIL;   // serwer zamknie polaczenie, pobieranie nie uda sie jawnie
    }
    httpd_resp_send_chunk(req, NULL, 0);   // zamknij strumien
    ESP_LOGI(TAG, "Backup wyeksportowany: %ld B (cala historia)", bc.sent);
    return ESP_OK;
}

// Dociagnij DOKLADNIE n bajtow z ciala zadania. Bufor pierscieniowy pozwala
// czytac pola dowolnej dlugosci niezaleznie od tego, jak HTTP podzieli dane.
static bool bk_read(httpd_req_t *req, void *out, int n,
                    char *ring, int ring_cap, int *rlen, int *rpos) {
    char *dst = (char *)out;
    int got = 0, stall = 0;
    while (got < n) {
        if (*rpos < *rlen) {
            int take = *rlen - *rpos;
            if (take > n - got) take = n - got;
            memcpy(dst + got, ring + *rpos, take);
            *rpos += take; got += take;
            continue;
        }
        int r = httpd_req_recv(req, ring, ring_cap);
        // beta466: chwilowy zastoj Wi-Fi nie przerywa wgrywania (jak w OTA)
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++stall <= 6) continue;
        if (r <= 0) return false;
        *rlen = r; *rpos = 0;
    }
    return true;
}

// beta466: liczniki z pliku kopii. Teksty musza miec koniec i zwykle znaki, a
// klucz AES postac 32 znakow hex - uszkodzony plik nie moze wprowadzic odczytu
// poza pole ani zepsuc odpowiedzi API.
static bool bk_plain(const char *s) {
    for (; *s; s++)
        if (*s < 0x20 || *s > 0x7E || *s == '"' || *s == '\\' || *s == '<') return false;
    return true;
}

static bool bk_meters_ok(meter_config_t *m, int n) {
    for (int i = 0; i < n; i++, m++) {
        m->id_hex[sizeof(m->id_hex) - 1] = 0;
        m->type[sizeof(m->type) - 1] = 0;
        m->key[sizeof(m->key) - 1] = 0;
        m->name[sizeof(m->name) - 1] = 0;
        uint8_t en;
        memcpy(&en, &m->enabled, 1);         // bool o wartosci innej niz 0/1 jest niedozwolony
        m->enabled = en != 0;
        name_clean(m->name);
        if (!bk_plain(m->id_hex) || !bk_plain(m->type)) return false;
        size_t k = 0;
        while (isxdigit((unsigned char)m->key[k])) k++;
        if (m->key[0] && (k != 32 || m->key[k])) {
            ESP_LOGW(TAG, "Kopia: licznik %s - klucz AES uszkodzony, pomijam", m->id_hex);
            m->key[0] = 0;
        }
    }
    return true;
}

// POST /api/backup?need=N   N = miejsce na flashu potrzebne na pliki (liczy panel)
//                 rebuild=1 formatuj pamiec historii (przycisk "Odbudowa")
static esp_err_t handle_backup_post(httpd_req_t *req) {
    // Odczyt STRUMIENIOWY - kopia z archiwum ma setki kilobajtow, a wczesniej
    // musiala zmiescic sie w calosci w buforze 60 kB w RAM.
    const int CH = 2048;
    char *ring = malloc(CH);
    char *tmp  = malloc(CH);
    if (!ring || !tmp) {
        free(ring); free(tmp);
        resp_err(req, "brak pamieci na kopie"); return ESP_OK;
    }
    int rlen = 0, rpos = 0;
    int restored = 0;
    long bytes = 0;
    uint8_t mc = 0;
    // Liczniki zapisu - zeby nieudany zapis pliku nie konczyl sie komunikatem
    // "przywrocono".
    // beta466: domyslnie pliki ida do przygotowalni obok dzialajacej historii
    // (staged) i przerwane wgrywanie nic nie psuje. Formatowanie zostaje dla
    // "Odbudowy" i gdy obie historie naraz sie nie mieszcza.
    bool formatted = false, staged = false, rebuild = false;
    size_t need = (size_t)req->content_len * 2 + 128 * 1024;
    int64_t t0 = esp_timer_get_time();
    {
        char q[64], v[16];
        if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
            if (httpd_query_key_value(q, "rebuild", v, sizeof(v)) == ESP_OK) rebuild = (v[0] == '1');
            if (httpd_query_key_value(q, "need", v, sizeof(v)) == ESP_OK) {
                unsigned long x = strtoul(v, NULL, 10);
                if (x >= req->content_len && x < 16UL * 1024 * 1024) need = x;
            }
        }
    }
    int failed = 0;

    char hdr[5];
    if (!bk_read(req, hdr, 5, ring, CH, &rlen, &rpos)) goto bad;
    if (memcmp(hdr, BACKUP_MAGIC, 4) != 0) goto bad;
    uint8_t ver = (uint8_t)hdr[4];
    // v2 (bez przypiec i nazw) i v3 (pliki SPIFFS) nadal wczytujemy - starsze
    // kopie maja dzialac; archiwa z nich sa przeliczane na nowy uklad.
    if (ver < 2 || ver > BACKUP_VER) {
        free(ring); free(tmp);
        resp_err(req, "zla wersja kopii"); return ESP_OK;
    }

    sih_config_t cfg = nvs_config_get();
    if (!bk_read(req, &mc, 1, ring, CH, &rlen, &rpos)) goto bad;
    if (mc > MAX_METERS) goto bad;
    uint32_t mlen;
    if (!bk_read(req, &mlen, 4, ring, CH, &rlen, &rpos)) goto bad;
    if (mlen != (uint32_t)mc * sizeof(meter_config_t)) goto bad;
    memset(cfg.meters, 0, sizeof(cfg.meters));
    if (mlen && !bk_read(req, cfg.meters, (int)mlen, ring, CH, &rlen, &rpos)) goto bad;
    if (!bk_meters_ok(cfg.meters, mc)) goto bad;
    cfg.meter_count = mc;

    if (ver >= 3) {
        uint8_t np;
        if (!bk_read(req, &np, 1, ring, CH, &rlen, &rpos)) goto bad;
        if (np > MAX_PINS) goto bad;
        memset(cfg.pins, 0, sizeof(cfg.pins));
        for (int i = 0; i < np; i++) {
            if (!bk_read(req, cfg.pins[i], 12, ring, CH, &rlen, &rpos)) goto bad;
            cfg.pins[i][11] = 0;
        }
        uint8_t nn;
        if (!bk_read(req, &nn, 1, ring, CH, &rlen, &rpos)) goto bad;
        if (nn > MAX_PINS) goto bad;
        memset(cfg.names, 0, sizeof(cfg.names));
        for (int i = 0; i < nn; i++) {
            if (!bk_read(req, &cfg.names[i], (int)sizeof(cfg.names[0]),
                         ring, CH, &rlen, &rpos)) goto bad;
            cfg.names[i].id_hex[sizeof(cfg.names[0].id_hex) - 1] = 0;
            cfg.names[i].name[sizeof(cfg.names[0].name) - 1] = 0;
            name_clean(cfg.names[i].name);   // beta463: nazwy uszkodzone w starszych wersjach
        }
        cfg.pins_migrated = true;
    }
    // beta442: konfiguracje zapisujemy DOPIERO po wgraniu historii. Dotad szla
    // na poczatku - przerwane wgrywanie zostawialo konfiguracje z kopii i
    // historie bez kopii.

    // Wyczysc dotychczasowa historie PRZED wgraniem kopii - inaczej stare pliki
    // zostaja i przy budowaniu wykresu mieszaja sie z przywroconymi (stany
    // licznika z dwoch roznych momentow dawaly absurdalne slupki).
    // beta442: zawsze formatowanie - kasowanie pliku po pliku trzymalo blokade
    // historii dluzej, niz pozwala jej straznik (restart w polowie przywracania).
    // beta466: tylko gdy przygotowalnia nie wchodzi w gre.
    if (!rebuild) staged = history_import_begin(need);
    if (!staged) {
        if (!history_fs_rebuild()) {
            free(ring); free(tmp);
            resp_err(req, "formatowanie pamieci historii nieudane");
            return ESP_OK;
        }
        formatted = true;
    }
    sih_wd_http_enter(req->uri);   // po formatowaniu liczymy od nowa

    while (1) {
        uint8_t nlen;
        if (esp_timer_get_time() - t0 > UPLOAD_MAX_US) goto bad;
        if (!bk_read(req, &nlen, 1, ring, CH, &rlen, &rpos)) goto bad;
        if (nlen == 0) break;              // znacznik konca
        if (nlen >= 64) goto bad;
        char nm[64] = {0};
        if (!bk_read(req, nm, nlen, ring, CH, &rlen, &rpos)) goto bad;
        uint32_t dlen;
        if (!bk_read(req, &dlen, 4, ring, CH, &rlen, &rpos)) goto bad;
        // Walidacja nazwy: path traversal jest tu realny, bo nm pochodzi ze
        // strumienia HTTP wgrywanego z panelu. Dopuszczalne tylko pliki historii:
        // nowy uklad (a|c|m/<klucz>/<data>.bin, h_*.bin, tracked.txt) albo stare
        // archiwa ha_/hc_/hm_ z kopii do beta442 - bez "..", bez innych katalogow.
        bool nm_ok = history_import_name_ok(nm);
        if (!nm_ok) {
            ESP_LOGW(TAG, "backup_post: odrzucona nazwa '%.63s' (walidacja)", nm);
            goto bad;
        }
        sih_wd_http_enter(req->uri);   // kazdy plik to postep dla straznika WWW
        FILE *f = history_import_open();
        bool wok = (f != NULL);
        uint32_t left = dlen;
        while (left > 0) {
            int want = (left > (uint32_t)CH) ? CH : (int)left;
            if (!bk_read(req, tmp, want, ring, CH, &rlen, &rpos)) {
                if (f) fclose(f);
                history_import_abort();
                goto bad;
            }
            if (wok && fwrite(tmp, 1, want, f) != (size_t)want) wok = false;
            left -= (uint32_t)want; bytes += want;
        }
        // beta442: dotad plik liczyl sie jako przywrocony takze wtedy, gdy zapis
        // na flash sie nie udal. beta443: commit przenosi plik na miejsce albo
        // przelicza stare archiwum na nowy uklad.
        if (f && fflush(f) != 0) wok = false;
        if (f && fclose(f) != 0) wok = false;
        if (wok) wok = history_import_commit(nm);
        else history_import_abort();
        if (wok) {
            restored++;
        } else {
            failed++;
            ESP_LOGE(TAG, "Przywracanie: zapis %s nieudany (errno=%d)", nm, errno);
            if (staged) goto bad;      // obecna historia zostaje nietknieta
        }
    }
    if (staged) {
        // Od znacznika podmiana sie dokonczy, chocby zaraz zabraklo pradu.
        sih_wd_http_enter(req->uri);
        if (!history_import_arm()) { failed++; goto bad; }
    }
    nvs_config_save(&cfg);   // beta442: dopiero po wgraniu wszystkich plikow
    if (staged) history_import_swap();

    // Znacznik: po restarcie pierwsza ramka ma zaczac biezaca dobe od nowa.
    history_mark_rebase();
    ESP_LOGI(TAG, "Backup przywrocony: %d licznikow, %d plikow, %ld B, nieudanych %d",
             mc, restored, bytes, failed);
    free(ring); free(tmp);
    if (failed) {
        char em[96];
        snprintf(em, sizeof(em), "nie zapisano %d z %d plikow - po restarcie powtorz z tym samym plikiem",
                 failed, failed + restored);
        resp_err(req, em);
    } else {
        resp_ok(req);
    }
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();   // restart wczyta przywrocona konfiguracje i historie
    return ESP_OK;

bad:
    free(ring); free(tmp);
    if (staged) {
        sih_wd_http_enter(req->uri);
        history_import_cancel();
        ESP_LOGW(TAG, "Przywracanie kopii przerwane - historia bez zmian");
        resp_err(req, failed ? "zapis kopii nieudany - dotychczasowa historia zostala bez zmian"
                             : "plik kopii uszkodzony albo wgrywanie przerwane - historia bez zmian");
        return ESP_OK;
    }
    if (formatted) {
        // beta442: pamiec juz sformatowana, a kopia urwana. Bez restartu historia
        // zostalaby wylaczona do nastepnego uruchomienia.
        resp_err(req, "wgrywanie przerwane - po restarcie powtorz z tym samym plikiem");
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
        return ESP_OK;
    }
    resp_err(req, "zly plik kopii");
    return ESP_OK;
}


// GET  /api/weather -> stan i ustawienia pogody
// POST /api/weather {"enabled":bool,"city":"...","lat":..,"lon":..,"interval":30}
//                   albo {"action":"refresh"}
// beta446: pogoda tylko na e-inku; miejscowosc wyszukuje przegladarka.
static esp_err_t handle_weather(httpd_req_t *req) {
    char buf[384];
    if (req->method == HTTP_POST) {
        int n = read_body(req, buf, sizeof(buf));
        cJSON *j = n > 0 ? cJSON_Parse(buf) : NULL;
        if (!j) { resp_err(req, "zly JSON"); return ESP_OK; }
        const cJSON *act = cJSON_GetObjectItemCaseSensitive(j, "action");
        if (cJSON_IsString(act) && strcmp(act->valuestring, "refresh") == 0) {
            weather_refresh_now();
        } else {
            const cJSON *en = cJSON_GetObjectItemCaseSensitive(j, "enabled");
            const cJSON *ci = cJSON_GetObjectItemCaseSensitive(j, "city");
            const cJSON *la = cJSON_GetObjectItemCaseSensitive(j, "lat");
            const cJSON *lo = cJSON_GetObjectItemCaseSensitive(j, "lon");
            const cJSON *iv = cJSON_GetObjectItemCaseSensitive(j, "interval");
            bool have_place = cJSON_IsString(ci) && cJSON_IsNumber(la) && cJSON_IsNumber(lo) &&
                              fabs(la->valuedouble) <= 90 && fabs(lo->valuedouble) <= 180;
            weather_configure(cJSON_IsTrue(en),
                              have_place ? ci->valuestring : NULL,
                              have_place ? (float)la->valuedouble : 0,
                              have_place ? (float)lo->valuedouble : 0,
                              cJSON_IsNumber(iv) ? iv->valueint : 0);
            display_eink_wake();   // strona pogody pojawia sie / znika od razu
        }
        cJSON_Delete(j);
        resp_ok(req);
        return ESP_OK;
    }
    weather_status_json(buf, sizeof(buf));
    resp_json(req, buf);
    return ESP_OK;
}

static esp_err_t handle_logs(httpd_req_t *req) {
    // Bufor alokowany dynamicznie tylko na czas zadania. beta463: 8 KB, tyle co
    // caly bufor logow - 16 KB w jednym kawalku czesto juz nie bylo.
    const size_t LCAP = 8192 + 1;
    char *logbuf = malloc(LCAP);
    if (!logbuf) { httpd_resp_send_500(req); return ESP_OK; }
    size_t n = log_buffer_dump(logbuf, LCAP);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_send(req, logbuf, n);
    free(logbuf);
    return ESP_OK;
}

static esp_err_t handle_logs_clear(httpd_req_t *req) {
    log_buffer_clear();
    resp_ok(req);
    return ESP_OK;
}

static esp_err_t handle_wifi_scan(httpd_req_t *req) {
    char *buf = s_resp_buf;
    int n = wifi_manager_scan(buf, sizeof(s_resp_buf));
    if (n < 0) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "[]");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

void api_register_handlers(httpd_handle_t server) {
    system_temp_init();   // czujnik temperatury ESP32-C6
    cpu_load_init();      // beta445: obciazenie procesora
    const httpd_uri_t handlers[] = {
        { .uri="/api/status",      .method=HTTP_GET,  .handler=handle_status,      .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/led",         .method=HTTP_GET,  .handler=handle_led,         .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/led",         .method=HTTP_POST, .handler=handle_led,         .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/led-status",  .method=HTTP_GET,  .handler=handle_led_status,  .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/led-status",  .method=HTTP_POST, .handler=handle_led_status,  .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/dashboard",   .method=HTTP_GET,  .handler=handle_dashboard,   .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/dashboard",   .method=HTTP_POST, .handler=handle_dashboard,   .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/dashboard/field", .method=HTTP_POST, .handler=handle_dashboard_field, .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/meter/hot",   .method=HTTP_POST, .handler=handle_meter_hot,   .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/eink",        .method=HTTP_GET,  .handler=handle_eink,        .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/eink",        .method=HTTP_POST, .handler=handle_eink,        .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/meter/names", .method=HTTP_GET,  .handler=handle_meter_name,  .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/meter/name",  .method=HTTP_POST, .handler=handle_meter_name,  .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/system",      .method=HTTP_GET,  .handler=handle_system,      .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/history/list", .method=HTTP_GET,  .handler=handle_history_list, .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/history",      .method=HTTP_GET,  .handler=handle_history,      .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/history/day",  .method=HTTP_GET,  .handler=handle_history_day,  .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/history/range", .method=HTTP_GET, .handler=handle_history_range, .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/history/export", .method=HTTP_GET, .handler=handle_history_export, .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/history/debug", .method=HTTP_GET, .handler=handle_history_debug, .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/history/track",.method=HTTP_POST, .handler=handle_history_track,.user_ctx=NULL, .is_websocket=false },
        { .uri="/api/history/tracked",.method=HTTP_GET, .handler=handle_history_tracked,.user_ctx=NULL, .is_websocket=false },
        { .uri="/api/history/opts", .method=HTTP_GET,  .handler=handle_history_opts, .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/history/opts", .method=HTTP_POST, .handler=handle_history_opts, .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/meters",      .method=HTTP_GET,  .handler=handle_meters,      .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/meters/clear",.method=HTTP_POST, .handler=handle_meters_clear,.user_ctx=NULL, .is_websocket=false },
        { .uri="/api/frames",      .method=HTTP_GET,  .handler=handle_frames,      .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/config",      .method=HTTP_GET,  .handler=handle_config_get,  .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/config/meter",.method=HTTP_POST, .handler=handle_config_meter,.user_ctx=NULL, .is_websocket=false },
        { .uri="/api/config/wifi", .method=HTTP_POST, .handler=handle_config_wifi, .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/wifi/scan",   .method=HTTP_GET,  .handler=handle_wifi_scan,   .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/ota/url",     .method=HTTP_POST, .handler=handle_ota_url,     .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/ota/github",  .method=HTTP_POST, .handler=handle_ota_github,  .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/ota/upload",  .method=HTTP_POST, .handler=handle_ota_upload,  .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/ota/status",  .method=HTTP_GET,  .handler=handle_ota_status,  .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/update",      .method=HTTP_POST, .handler=handle_update,      .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/restart",     .method=HTTP_POST, .handler=handle_restart,     .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/factory-reset",.method=HTTP_POST,.handler=handle_factory_reset,.user_ctx=NULL, .is_websocket=false },
        { .uri="/api/mqtt",        .method=HTTP_GET,  .handler=handle_mqtt_cfg,    .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/mqtt",        .method=HTTP_POST, .handler=handle_mqtt_cfg,    .user_ctx=NULL, .is_websocket=false },
        // beta388: 45 z 48 uchwytow (max_uri_handlers w webserver.c)
        { .uri="/api/mqtt/test",   .method=HTTP_GET,  .handler=handle_mqtt_test,   .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/mqtt/test",   .method=HTTP_POST, .handler=handle_mqtt_test,   .user_ctx=NULL, .is_websocket=false },
        // beta390: 47 z 48 uchwytow
        { .uri="/api/esphome",     .method=HTTP_GET,  .handler=handle_esphome,     .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/esphome",     .method=HTTP_POST, .handler=handle_esphome,     .user_ctx=NULL, .is_websocket=false },
        // beta394: 49 z 52 uchwytow
        { .uri="/api/netcfg",      .method=HTTP_GET,  .handler=handle_netcfg,      .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/netcfg",      .method=HTTP_POST, .handler=handle_netcfg,      .user_ctx=NULL, .is_websocket=false },
        // beta402: 50 z 52 uchwytow (bez POST /api/dashboard/usage)
        { .uri="/api/dashboard/usage", .method=HTTP_GET,  .handler=handle_dash_usage, .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/backup",      .method=HTTP_GET,  .handler=handle_backup_get,  .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/backup",      .method=HTTP_POST, .handler=handle_backup_post, .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/logs",        .method=HTTP_GET,  .handler=handle_logs,        .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/weather",     .method=HTTP_GET,  .handler=handle_weather,     .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/weather",     .method=HTTP_POST, .handler=handle_weather,     .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/time",        .method=HTTP_GET,  .handler=handle_time,        .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/time",        .method=HTTP_POST, .handler=handle_time,        .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/logs/cfg",    .method=HTTP_GET,  .handler=handle_logs_cfg,    .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/logs/cfg",    .method=HTTP_POST, .handler=handle_logs_cfg,    .user_ctx=NULL, .is_websocket=false },
        { .uri="/api/logs/clear",  .method=HTTP_POST, .handler=handle_logs_clear,  .user_ctx=NULL, .is_websocket=false },
    };
    // beta404: kazdy endpoint przechodzi przez bramke logowania. Oryginalny
    // handler jedzie w user_ctx (wszystkie mialy NULL i go nie czytaja).
    // Przy wylaczonym logowaniu bramka od razu wola handler - jak dotad.
    for (int i = 0; i < (int)(sizeof(handlers)/sizeof(handlers[0])); i++) {
        httpd_uri_t u = handlers[i];
        u.user_ctx = (void *)handlers[i].handler;
        u.handler  = auth_gate;
        httpd_register_uri_handler(server, &u);
    }
    // Stan logowania i samo logowanie - bez bramki (ekran logowania).
    const httpd_uri_t auth_get  = { .uri="/api/auth", .method=HTTP_GET,  .handler=auth_handle, .user_ctx=NULL, .is_websocket=false };
    const httpd_uri_t auth_post = { .uri="/api/auth", .method=HTTP_POST, .handler=auth_handle, .user_ctx=NULL, .is_websocket=false };
    httpd_register_uri_handler(server, &auth_get);
    httpd_register_uri_handler(server, &auth_post);
    ESP_LOGI(TAG, "%d endpointow API zarejestrowanych (+2 logowanie)", (int)(sizeof(handlers)/sizeof(handlers[0])));
}
