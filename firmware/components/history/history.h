#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>      // FILE - wgrywanie kopii (beta443)

// Liczba kubelkow per rozdzielczosc (jak HA Energy, z zapasem)
#define HIST_HOURS   168   // 7 dni godzinowo (w RAM)
// Pojemnosc ringu godzinowego dla NOWO zakladanych plikow archiwum.
// Od beta362 kazdy plik nosi swoja pojemnosc w naglowku (format v3), wiec
// zmiana tej stalej NIE rusza juz zebranych archiwow - stare pliki pracuja
// dalej ze swoja pojemnoscia, dopoki nie zostana zmigrowane.
// 87600 h = 10 lat = ~700 KB na sledzone pole. Partycja historii ma ~4.1 MB,
// wiec przy kilku polach limitem robi sie miejsce, a nie czas - o to chodzilo.
#define HIST_ARCHIVE_HOURS 87600
// Pojemnosc plikow v1/v2 (do beta361 wlacznie) - byla zaszyta w kodzie, nie
// w pliku. Potrzebna, zeby poprawnie odczytac archiwa sprzed migracji.
#define HIST_ARCHIVE_HOURS_LEGACY 17520
#define HIST_DAYS    90    // 90 dni
#define HIST_MONTHS  24    // 24 miesiace
#define HIST_YEARS   10    // 10 lat
#define HIST_REALTIME 60   // ostatnie 60 surowych odczytow
// FAZA 5a: krzywa dnia dla pol chwilowych - kubelki 5-MINUTOWE (24h = 288 pkt).
// Wczesniej 1440 (1-min) zjadalo 11.5 KB heap per aktywna krzywa; przy 4 polach
// chwilowych to bylo 46 KB co grozilo fragmentacja przy OTA HTTPS handshake.
// 288 pkt × 2 (dzis + wczoraj) = 4.6 KB per krzywa = ~18 KB dla 4 pol = oszczednosc ~28 KB.
// Wartosc w kazdym kubelku = SREDNIA z ramek w tym oknie (jak HA state_class=measurement),
// nie last-write-wins jak wczesniej - dokladniejsza reprezentacja szumu (np. wahania napiecia).
#define HIST_CURVE 288
#define HIST_CURVE_DAY_MAX 300        // beta463: doba zmiany czasu na zimowy ma 25 h
#define HIST_CURVE_INTERVAL_SEC 300   // dlugosc jednego kubelka (5 min)

// FAZA 9b: ARCHIWUM krzywej 5-min na flashu (pliki hc_*.bin, ring buffer).
// Wczesniej 5-min mialy tylko DZIS i WCZORAJ (dwa bufory w RAM), a starsze dni
// spadaly na slupki godzinowe z ha_*.bin. Teraz kazdy zamkniety kubelek 5-min
// trafia dodatkowo w hc_*.bin, wiec wykres dnia jest 5-minutowy dla calego
// okna retencji ponizej.
// Koszt flasha: HIST_CURVE_ARC_DAYS * 288 * 8 B na KAZDE sledzone pole
// CHWILOWE (moc, napiecie) - przy 90 dniach to ~207 KB na pole.
// Partycja littlefs ma 4.5 MB, archiwum godzinowe zjada ~140 KB na pole.
// Zmniejsz te liczbe (np. 30 lub 60), jesli sledzisz duzo pol chwilowych.
#define HIST_CURVE_ARC_DAYS 90
#define HIST_CURVE_ARC      (HIST_CURVE_ARC_DAYS * HIST_CURVE)

// Pojedynczy kubelek: czas poczatku okresu + total licznika na koniec okresu
typedef struct {
    uint32_t ts;      // unix timestamp poczatku okresu (godzina/doba/mc/rok)
    float    total;   // skumulowany stan licznika na koniec tego okresu
} hist_bucket_t;

// Punkt czasu realnego
typedef struct {
    uint32_t ts;
    float    total;
} hist_rt_t;

// Inicjalizacja: montuje SPIFFS, wczytuje zapisana historie wszystkich licznikow.
void history_init(void);

// Wywolywane przy KAZDEJ odebranej ramce z wyciagnietym total.
// id_hex - identyfikator licznika, total - skumulowany stan, kind - 1=m3, 2=kWh.
void history_on_reading(const char *id_hex, double total, int kind, uint32_t ts_unix);

// Per-pole: zapisuje wartosc konkretnego pola licznika (klucz id+pole).
// cumulative=1 (energia/woda/gaz -> wykres roznic), 0 (moc/napiecie -> wartosc).
// Zapisuje TYLKO gdy pole jest sledzone (history_is_tracked("id:pole")).
void history_on_field(const char *id_hex, const char *field, double value,
                      int kind, int cumulative, uint32_t ts_unix);

// Zwraca JSON z historia danego licznika dla danej rozdzielczosci.
// res: "rt"|"hour"|"day"|"month"|"year". Zapisuje do buf (zwraca dlugosc).
// Zwraca zuzycie (roznice) miedzy kolejnymi kubelkami - styl HA Energy.
int history_get_json(const char *id_hex, const char *res, char *buf, int buf_cap);

// Seria dla ZAKRESU KALENDARZOWEGO: kubelki dobowe (unit='d') od from do to
// (unix, [from,to)) albo miesieczne (unit='m'). Uzywane przez widoki
// "ten tydzien" (7 dni pn-nd), "ten miesiac" (1..28/31) i "ten rok" (12 mies).
// Dni spoza okna serii dziennej (90 dni) sa dobierane z 2-letniego archiwum.
int history_range_json(const char *id_hex, uint32_t from, uint32_t to,
                       char unit, char *buf, int buf_cap);

// beta452: eksport CSV dowolnego zakresu - tylko odczyt archiwum.
// Godziny: rekordy archiwum [from,to) (stan licznika / ostatni odczyt godziny),
// with_pre dodaje na poczatek ostatni rekord sprzed from (baza dla roznic).
// Krzywa: kubelki 5-min [d0,d1) - srednie (maxfile=false) albo maksima.
uint32_t history_month_start(uint32_t t);
uint32_t history_next_month(uint32_t m0);
uint32_t history_day_start(uint32_t t);
uint32_t history_next_day(uint32_t d0);
int history_export_hours(const char *id, uint32_t from, uint32_t to,
                         bool with_pre, hist_bucket_t *out, int cap);
// kind: 0 srednie, 1 maksima, 2 minima (beta459, tylko napiecia)
int history_export_curve(const char *id, uint32_t d0, uint32_t d1, int kind,
                         hist_bucket_t *out, int cap);

// Zwraca godzinowe zuzycie z konkretnego dnia (archiwum miesieczne na flash).
// day_ts: dowolny unix timestamp z wybranego dnia (uzywany jest floor do doby).
// Format JSON jak history_get_json: {"id":..,"kind":..,"cumulative":..,"points":[{"t":..,"v":..}]}
int history_get_day_json(const char *id_hex, uint32_t day_ts, char *buf, int buf_cap);
// beta395: to samo, ale bez proby archiwum 5-min - dla API po history_curve_day(),
// ktore to archiwum juz przeszukalo (dzien spoza niego idzie wprost do godzin).
int history_get_day_json_hours(const char *id_hex, uint32_t day_ts, char *buf, int buf_cap);

// Lista licznikow ktore maja historie (dla zakladki). JSON tablica.
int history_list_json(char *buf, int buf_cap);

// Ostatni znany stan licznika (do trwalosci - pokaz po restarcie zanim wplynie ramka).
// Zwraca true gdy znaleziono. out_total, out_kind, out_ts wypelniane.

// Sledzenie: ktore liczniki pokazywac w Historii (reszta np. sasiedzi - ukryte).
void history_set_tracked(const char *id_hex, bool tracked);

// Czy system plikow historii jest sprawny (false = nic sie nie zapisze).
// Po przywroceniu kopii: przy pierwszej ramce zacznij biezaca dobe od nowa
// (zuzycie z okresu miedzy kopia a teraz nie zostalo zarejestrowane).
void history_mark_rebase(void);

bool history_fs_ok(void);

// Suma zuzycia za dobe - liczona tak samo jak slupki wykresu w panelu.
bool history_day_sum(const char *key, uint32_t day_ts, float *out_sum);

// beta458: ile sterty zajmuje historia w RAM (sloty pol) i ile pol ma slot.
// beta460: krzywe 5-min nie siedza juz w RAM (archiwum na flashu).
size_t history_ram_bytes(int *slots);

// Reset fabryczny: kasuje cala historie z flasha oraz liste sledzonych pol.
void history_erase_all(void);
// Ile pozycji zajetych / ile maksymalnie na liscie sledzonych.
void history_tracked_limits(int *used, int *max);
bool history_is_tracked(const char *id_hex);
// Czy lista sledzonych pol jest juz wczytana z flasha (false tez przy
// niesprawnym systemie plikow).
bool history_tracked_ready(void);

// Lista sledzonych kluczy (id:pole) jako JSON tablica stringow.
int history_tracked_json(char *buf, int buf_cap);

// ----- API dla wyswietlacza e-ink -----

// Podsumowanie jednego sledzonego pola/licznika dla ekranu.
typedef struct {
    char     key[28];       // klucz historii (id lub id:pole)
    int      kind;          // 1=woda, 2=prad, 3=gaz
    int      cumulative;    // 1=kumulacyjne (woda/energia/gaz), 0=chwilowe (moc/napiecie)
    bool     has_value;     // czy jest jakikolwiek odczyt
    double   last_total;    // biezacy stan licznika (lub wartosc chwilowa)
    uint32_t last_ts;       // czas ostatniego odczytu
    bool     has_today;     // czy mozna policzyc zuzycie dzis
    double   today;         // zuzycie dzis (cumulative) lub wartosc (chwilowe)
    bool     has_yesterday;
    double   yesterday;     // zuzycie wczoraj
    bool     has_day_before;
    double   day_before;    // zuzycie przedwczoraj
} hist_display_t;

// Wypelnia podsumowanie dla danego klucza. Zwraca true gdy licznik istnieje.
bool history_display_summary(const char *key, hist_display_t *out);

// Liczba unikalnych licznikow (ID) ze sledzonymi polami - liczba stron na e-ink.
// Wypelnia tablice unikalnych ID (do max_ids). Zwraca liczbe.
int history_tracked_meter_ids(char ids[][12], int max_ids);

// Wypelnia pelne klucze sledzenia (id:pole lub id) dla danego ID licznika.
// keys: tablica bufow [n][28]. Zwraca liczbe znalezionych kluczy.
int history_keys_for_id(const char *id, char keys[][40], int max_keys);

// Diagnostyka dla ekranu: liczba sledzonych kluczy + pierwszy klucz (do podgladu).
int history_tracked_count(void);
void history_tracked_first(char *out, int cap);

// Zrzuc na flash stan wszystkich zaladowanych licznikow (przed restartem/OTA).
void history_flush(void);

// Uzycie partycji historii (littlefs/SPIFFS) w bajtach. Zwraca false przy bledzie.
bool history_fs_usage(size_t *used, size_t *total);
// beta440: system plikow nie nadaza z zapisem - tryb awaryjny (do odbudowy)
bool history_fs_degraded(void);
uint32_t history_fs_worst_ms(void);   // najdluzszy zapis od startu, ms
// beta441: formatuje partycje historii przed wgraniem kopii (odbudowa)
bool history_fs_rebuild(void);
// beta442: czytanie plikow historii poza modulem historii (kopia zapasowa).
// Na czas hold ponowne montowanie systemu plikow jest wstrzymane.
void history_fs_hold(void);
void history_fs_release(void);
// beta443: od ilu sekund archiwum nie przyjmuje zapisow (0 = zapisy dzialaja).
uint32_t history_write_stall_s(void);

// beta443: kopia zapasowa. Pliki historii (wzgledne do /spiffs): h_*.bin,
// tracked.txt, a/<klucz>/*.bin (pass 0), c/ i m/ - krzywe 5-min (pass 1).
typedef void (*history_file_fn)(void *ctx, const char *rel, const char *path);
void history_export_each(int pass, history_file_fn fn, void *ctx);
// Wgrywanie pliku z kopii: nazwa z kopii (nowy uklad albo stare ha_/hc_/hm_),
// dane do pliku tymczasowego, potem commit przenosi albo przelicza.
// beta466: bezpieczne przywracanie. Pliki z kopii trafiaja najpierw do katalogu
// roboczego obok dzialajacej historii, a podmiana (same zmiany nazw) rusza
// dopiero, gdy cala kopia jest na miejscu. Przerwane wgrywanie nic nie zmienia,
// a przerwana podmiane konczy nastepny start modulu.
bool history_import_begin(size_t need);   // false = nie zmiesci sie obok obecnej historii
void history_import_cancel(void);         // posprzataj po nieudanym wgrywaniu
bool history_import_arm(void);            // kopia kompletna - od teraz podmiana sie dokonczy
bool history_import_swap(void);           // podmien; potem trzeba zrestartowac modul
bool history_import_name_ok(const char *name);
FILE *history_import_open(void);
bool history_import_commit(const char *name);   // po fclose pliku z open
void history_import_abort(void);

// Diagnostyka: surowy obraz zrodel danych dla klucza i doby (RAM vs archiwum) -
// co widzi kod przy budowaniu wykresu i co odrzuca. Tylko do debugowania.
int history_debug_day(const char *key, uint32_t day_ts, char *buf, int cap);

// Punkty krzywej dnia (pola chwilowe) dla podanej doby - do strumieniowania
// przez API (1440 pkt nie miesci sie w jednym buforze JSON). Zwraca liczbe
// punktow skopiowanych do out (moze byc 0 gdy brak krzywej / pole kumulacyjne).
// beta370: out_max (opcjonalne, moze byc NULL) to tablica RoWNOLEGLA do out -
// out_max[i] jest najwyzszym odczytem kubelka out[i]. Wartosc mniejsza od
// out[i].total oznacza "nie mam tych danych" (kubelek sprzed bety 370 albo pole
// spoza listy, dla ktorej zbieramy maksima).
// beta459: out_min[i] - najnizszy odczyt kubelka (tylko napiecia); NAN = brak.
int history_curve_day(const char *key, uint32_t day_ts, hist_bucket_t *out,
                      float *out_max, float *out_min, int cap);
