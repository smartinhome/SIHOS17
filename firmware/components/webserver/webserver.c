#include "webserver.h"
#include "api_handlers.h"
#include "auth.h"
#include "display_eink.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "sih_wd.h"
#include "wifi_manager.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "WEBSERVER";
static httpd_handle_t s_server = NULL;

// Panel WWW (webui/index.html) jest WBUDOWANY w firmware jako spakowany gzipem
// blob (~36 KB, vs ~126 KB rozpakowanego). Wczesniej caly HTML/JS siedzial tu
// jako gigantyczny string literal ROOT_HTML - kazda zmiana panelu wymagala
// ekranowania cudzyslowow w kodzie C (\") i lamania linii na "\n", edytor nie
// podswietlal skladni HTML, nie bylo browser preview.
//
// Teraz: zrodlem jest zwykly plik webui/index.html (edytowalny w VS Code),
// gzip webui/index.html.gz jest w repo (regenerowany skryptem po edycji),
// CMake (patrz webserver/CMakeLists.txt) kopiuje ten .gz do build/ przez
// configure_file(COPYONLY), a EMBED_FILES tworzy z niego symbole binarne:
//   _binary_index_html_gz_start / _binary_index_html_gz_end
// Serwer HTTP wysyla surowe bajty gz z naglowkiem Content-Encoding: gzip -
// przegladarka sama rozpakowuje (natywne wsparcie od HTTP/1.1).
//
// Regeneracja index.html.gz po edycji webui/index.html:
//   python -c "import gzip; open('webui/index.html.gz','wb').write(gzip.compress(open('webui/index.html','rb').read(), 9))"
extern const uint8_t index_html_gz_start[] asm("_binary_index_html_gz_start");
extern const uint8_t index_html_gz_end[]   asm("_binary_index_html_gz_end");

static esp_err_t root_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    // Cache-Control: no-cache pozwala przegladarce trzymac plik w cache,
    // ale zawsze pyta serwer If-None-Match przed uzyciem. Przy zmianie
    // firmware panel odswiezy sie sam bez Ctrl+F5.
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    const size_t len = index_html_gz_end - index_html_gz_start;
    return httpd_resp_send(req, (const char *)index_html_gz_start, len);
}

static esp_err_t favicon_handler(httpd_req_t *req) {
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// ── beta466: sonda serwera ──
// Serwer obsluguje polaczenia po kolei jednym zadaniem. Polaczenie, ktore
// wysyla naglowki po bajcie co kilka sekund, zajmowalo go bez konca, a straznik
// tego nie widzial, bo zadne zapytanie jeszcze sie nie zaczelo. Co 10 s
// podrzucamy serwerowi puste zlecenie: niewykonane po PROBE_CLOSE_S (gdy nic nie
// jest obslugiwane) = zamykamy polaczenia. Gdy i to nie pomoze - restart
// (WD_PROBE_S w sih_wd.c).
#define WEB_SOCKETS    7
#define PROBE_CLOSE_S  60

static volatile bool s_probe_out = false;
static TickType_t    s_probe_since, s_probe_closed;

static void probe_work(void *arg) { (void)arg; s_probe_out = false; }

static uint32_t web_probe(void) {
    TickType_t now = xTaskGetTickCount();
    if (!s_server) return 0;
    if (!s_probe_out || sih_wd_http_busy()) {
        if (!s_probe_out) {
            s_probe_out = true;
            if (httpd_queue_work(s_server, probe_work, NULL) != ESP_OK) s_probe_out = false;
        }
        s_probe_since = s_probe_closed = now;   // trwajacego zapytania pilnuje straznik
        return 0;
    }
    uint32_t s = (uint32_t)(now - s_probe_since) / configTICK_RATE_HZ;
    if ((uint32_t)(now - s_probe_closed) / configTICK_RATE_HZ >= PROBE_CLOSE_S) {
        s_probe_closed = now;
        int fds[WEB_SOCKETS];
        size_t n = WEB_SOCKETS;
        if (httpd_get_client_list(s_server, &n, fds) == ESP_OK) {
            ESP_LOGW(TAG, "Serwer WWW zajety od %u s - zamykam polaczenia (%u)", (unsigned)s, (unsigned)n);
            for (size_t i = 0; i < n; i++) shutdown(fds[i], SHUT_RDWR);
        }
        httpd_queue_work(s_server, probe_work, NULL);   // na wypadek zgubionego zlecenia
    }
    return s;
}

// BOOT przez 10 s: wylacz logowanie i usun wlasne haslo sieci modulu. Zadanie
// przycisku ma 3 KB stosu, wiec zapis do NVS idzie osobno.
static void ap_reset_task(void *arg) {
    (void)arg;
    wifi_manager_ap_pass_reset();
    display_eink_wake();
    vTaskDelete(NULL);
}

static void boot_hold(void) {
    auth_button_reset();
    xTaskCreate(ap_reset_task, "ap_reset", 4096, NULL, 3, NULL);
}

void webserver_init(void) {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 64;   // beta452: 61 w uzyciu (/api/history/export) - zapas na kolejne
    // 12 kB: handlery robia lokalna KOPIE konfiguracji (ponad 3 kB po
    // rozszerzeniu przypiec do 32), bo modyfikuja ja przed zapisem.
    cfg.stack_size       = 12288;
    cfg.lru_purge_enable = true;
    cfg.max_open_sockets = WEB_SOCKETS;   // limit gniazd httpd; reszta z puli LWIP wolna dla OTA
    // beta404: logowanie do panelu. Ustawienia z NVS przed pierwszym zapytaniem;
    // przycisk BOOT trzymany 10 s wylacza logowanie (zapomniane haslo).
    auth_init();
    display_eink_set_hold_cb(boot_hold);
    ESP_ERROR_CHECK(httpd_start(&s_server, &cfg));
    httpd_uri_t root = {
        .uri          = "/",
        .method       = HTTP_GET,
        .handler      = root_handler,
        .user_ctx     = NULL,
        .is_websocket = false,
    };
    httpd_register_uri_handler(s_server, &root);
    httpd_uri_t favicon = {
        .uri = "/favicon.ico", .method = HTTP_GET,
        .handler = favicon_handler, .user_ctx = NULL, .is_websocket = false,
    };
    httpd_register_uri_handler(s_server, &favicon);
    api_register_handlers(s_server);
    sih_wd_set_http_probe(web_probe);
    ESP_LOGI(TAG, "Serwer HTTP uruchomiony na porcie 80 (panel wbudowany, %u B gz)",
             (unsigned)(index_html_gz_end - index_html_gz_start));
}


