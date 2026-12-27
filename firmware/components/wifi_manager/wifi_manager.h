#pragma once
#include <stdbool.h>
#include <stddef.h>

typedef enum {
    WIFI_STATE_DISCONNECTED,
    WIFI_STATE_CONNECTING,
    WIFI_STATE_CONNECTED,
    WIFI_STATE_AP_MODE,
} wifi_state_t;

void         wifi_manager_init(void);
wifi_state_t wifi_manager_get_state(void);

// Ilu klientow jest podlaczonych do naszego AP (0 = nikt).
int wifi_manager_ap_clients(void);

// beta466: haslo sieci modulu (tryb AP). Kazdy modul z wyswietlaczem losuje
// wlasne i pokazuje je na ekranie; bez wyswietlacza zostaje fabryczne, bo nie
// byloby go gdzie odczytac. Wlasne haslo z panelu dziala w obu przypadkach.
#define AP_PASS_MIN 8
#define AP_PASS_MAX 30          // tyle miesci sie w jednej linii e-inka
void         wifi_manager_ap_display(bool present);          // po wykryciu wyswietlacza
void         wifi_manager_ap_info(char *ssid, size_t sl, char *pass, size_t pl);
// Puste = wroc do hasla losowanego. NULL albo komunikat bledu.
const char  *wifi_manager_ap_pass_set(const char *pass);
void         wifi_manager_ap_pass_apply(void);               // ustaw w dzialajacym AP
void         wifi_manager_ap_pass_reset(void);               // BOOT 10 s: usun wlasne
int          wifi_manager_get_rssi(void);
// Kanal AP, z ktorym jestesmy polaczeni (0 = brak polaczenia).
// Z niego panel wyprowadza pasmo: 1-14 to 2,4 GHz, 32 i wyzej to 5 GHz.
int          wifi_manager_get_channel(void);
void         wifi_manager_get_ip(char *buf, size_t len);
void         wifi_manager_reconnect(const char *ssid, const char *pass);

// Skanowanie dostepnych sieci WiFi. Wynik jako JSON do bufora:
// [{"ssid":"...","rssi":-60,"auth":3}, ...]. Dziala w trybie STA i AP (APSTA).
// Zwraca liczbe znalezionych sieci, lub -1 przy bledzie.
int          wifi_manager_scan(char *json_buf, int cap);

// Ostatni powod rozlaczenia STA (kod wifi_err_reason_t z ESP-IDF).
// 15 = AUTH_FAIL (zle haslo), 201 = NO_AP_FOUND. 0 = brak/OK.
// Pozwala UI wykryc zle haslo po restarcie (podejscie B - sprawdzenie po polaczeniu).
int          wifi_manager_last_disc_reason(void);

// beta394: staly adres IP w sieci domowej (tryb AP bez zmian).
// JSON dla panelu: zapisane ustawienia i obecny adres z routera.
int          wifi_manager_netcfg_json(char *buf, int cap);
// Zapis ustawien (adresy jako tekst "a.b.c.d", dns moze byc pusty = brama).
// Zwraca NULL albo komunikat bledu. Zmiana dziala po restarcie - robi go wolajacy.
// Nowy staly adres jest na probe: bez potwierdzenia w 5 min modul wraca do DHCP.
const char  *wifi_manager_netcfg_save(bool on, const char *ip, const char *mask,
                                      const char *gw, const char *dns);
// Potwierdzenie: panel otwarty pod nowym adresem.
void         wifi_manager_netcfg_confirm(void);
