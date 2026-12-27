#pragma once
#include <stdbool.h>

// beta466: kopia ustawien w pamieci historii (LittleFS).
//
// Gdy pamiec NVS jest zapelniona albo uszkodzona, jedynym wyjsciem przy starcie
// jest jej skasowanie - dotad przepadaly wtedy po cichu Wi-Fi, liczniki i klucze
// AES. Teraz modul trzyma obok kopie ustawien i po takim skasowaniu sam ja
// wgrywa. Kopia nie trafia do pliku .sihbak, a reset fabryczny ja usuwa.

bool cfg_mirror_restore(void);      // po zamontowaniu historii; true = wgrano, zrestartuj
void cfg_mirror_drop(void);         // reset fabryczny: usun kopie
void cfg_mirror_sync(void);         // zapisz kopie, jesli ustawienia sie zmienily
void cfg_mirror_touch(void);        // ustawienia mogly sie zmienic
void cfg_mirror_poll(void);         // okresowo z serwera WWW: zapis po chwili od zmiany
