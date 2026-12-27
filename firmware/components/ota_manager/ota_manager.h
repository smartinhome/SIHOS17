#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    OTA_STATE_IDLE,
    OTA_STATE_DOWNLOADING,
    OTA_STATE_WRITING,
    OTA_STATE_SUCCESS,
    OTA_STATE_FAILED,
    OTA_STATE_UPTODATE,
} ota_state_t;

typedef struct {
    ota_state_t state;
    int         progress_pct;
    char        error[64];
} ota_status_t;

void          ota_manager_init(void);
// beta466: nowa wersja jest na probie, dopoki modul nie popracuje poprawnie
// (Wi-Fi albo AP, serwer WWW, obrobka ramek). Wolac na samym koncu startu.
void          ota_manager_boot_done(void);
// Potwierdz od razu (uzytkownik zaczyna kolejna aktualizacje z panelu).
void          ota_confirm_now(const char *why);
bool          ota_in_progress(void);
// Poczatek obrazu (co najmniej OTA_HEAD_NEED bajtow): NULL = firmware tego
// modulu, inaczej komunikat dla panelu.
#define OTA_HEAD_NEED 288
const char   *ota_image_check(const void *head, size_t len);
void          ota_start_from_url(const char *url);
// tag: najnowszy tag bety znany panelowi (NULL/"" = znajdz przez API GitHub)
void          ota_start_from_github(bool beta_channel, const char *tag);
ota_status_t  ota_get_status(void);
const char   *ota_get_running_version(void);
const char   *ota_get_partition_label(void);

// beta411: sprawdzanie nowej wersji oficjalnej (bety pomijane)
void          ota_update_check_now(void);           // od razu, w tle
void          ota_update_set_auto(bool on);         // po zmianie przelacznika
int           ota_update_json(char *buf, size_t cap);   // "upd":{...} do /api/status
int           ota_version_cmp(const char *a, const char *b);  // >0: a nowsza

// Whitelist source-of-truth dla OTA. Zwraca true tylko dla https:// URL-i
// zaczynajacych sie od dozwolonego prefiksu (wydania smartinhome/SIHOS17 na GitHubie
// i www.smartinhome.pl). Wolane rowniez z api_handlers.c
// przed uruchomieniem OTA - defence-in-depth (fail-fast 400 zanim task startuje).
bool          ota_url_allowed(const char *url);
