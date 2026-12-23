#include "cc1101.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

static const char *TAG = "CC1101";

// ── Rejestry CC1101 ────────────────────────────────────────
#define R_IOCFG2    0x00
#define R_IOCFG1    0x01
#define R_IOCFG0    0x02
#define R_FIFOTHR   0x03
#define R_SYNC1     0x04
#define R_SYNC0     0x05
#define R_PKTLEN    0x06
#define R_PKTCTRL1  0x07
#define R_PKTCTRL0  0x08
#define R_ADDR      0x09
#define R_CHANNR    0x0A
#define R_FSCTRL1   0x0B
#define R_FSCTRL0   0x0C
#define R_FREQ2     0x0D
#define R_FREQ1     0x0E
#define R_FREQ0     0x0F
#define R_MDMCFG4   0x10
#define R_MDMCFG3   0x11
#define R_MDMCFG2   0x12
#define R_MDMCFG1   0x13
#define R_MDMCFG0   0x14
#define R_DEVIATN   0x15
#define R_MCSM2     0x16
#define R_MCSM1     0x17
#define R_MCSM0     0x18
#define R_FOCCFG    0x19
#define R_BSCFG     0x1A
#define R_AGCCTRL2  0x1B
#define R_AGCCTRL1  0x1C
#define R_AGCCTRL0  0x1D
#define R_WOREVT1   0x1E
#define R_WOREVT0   0x1F
#define R_WORCTRL   0x20
#define R_FREND1    0x21
#define R_FREND0    0x22
#define R_FSCAL3    0x23
#define R_FSCAL2    0x24
#define R_FSCAL1    0x25
#define R_FSCAL0    0x26
#define R_RCCTRL1   0x27
#define R_RCCTRL0   0x28
#define R_FSTEST    0x29
#define R_PTEST     0x2A
#define R_AGCTEST   0x2B
#define R_TEST2     0x2C
#define R_TEST1     0x2D
#define R_TEST0     0x2E

// ── Stroby ─────────────────────────────────────────────────
#define S_SRES      0x30
#define S_SRX       0x34
#define S_SIDLE     0x36
#define S_SFTX      0x3B
#define S_SFRX      0x3A
#define S_SCAL      0x33
#define S_SNOP      0x3D

// ── Status (burst read 0xC0) ───────────────────────────────
#define ST_PARTNUM    0x30
#define ST_VERSION    0x31
#define ST_RSSI       0x34
#define ST_MARCSTATE  0x35
#define ST_RXBYTES    0x3B

#define ST_TXBYTES    0x3A
#define ST_PKTSTATUS  0x38

// Stale strumieniowego odbioru
#define RX_FIFO_THRESHOLD 10
#define MAX_FRAME_SIZE    450   // bylo 290; Amiplus 3-faz zakodowany 3of6 = 326B
#define MARC_RETRY        5

#define RXFIFO        0x3F
#define WRITE_BURST   0x40
#define READ_SINGLE   0x80
#define READ_BURST    0xC0

static spi_device_handle_t s_spi = NULL;
static cc1101_config_t     s_cfg = {0};
static wmbus_frame_cb_t    s_callback = NULL;
static TaskHandle_t        s_rx_task = NULL;
static volatile bool       s_rx_stop = false;

// ── Konfiguracja wMbus T1/C1 (z bodek85, sprawdzona; C1 odbierane od beta430) ───────
// SYNC word 0x543D — to klucz do wykrywania ramek zamiast szumu
static const uint8_t WMBUS_CFG[][2] = {
    {R_IOCFG2,   0x06}, // GDO2: sync word sent/received
    {R_IOCFG1,   0x2E},
    {R_IOCFG0,   0x00}, // GDO0: RX FIFO threshold
    {R_FIFOTHR,  0x0A},
    {R_SYNC1,    0x54}, // SYNC word high
    {R_SYNC0,    0x3D}, // SYNC word low
    {R_PKTLEN,   0xFF},
    {R_PKTCTRL1, 0x00},
    {R_PKTCTRL0, 0x00}, // Fixed length, no CRC
    {R_ADDR,     0x00},
    {R_CHANNR,   0x00},
    {R_FSCTRL1,  0x08},
    {R_FSCTRL0,  0x00},
    {R_FREQ2,    0x21}, // 868.95 MHz
    {R_FREQ1,    0x6B},
    {R_FREQ0,    0xD0},
    {R_MDMCFG4,  0x5C}, // RX BW + data rate exp
    {R_MDMCFG3,  0x04}, // data rate mantissa (~100 kbps)
    {R_MDMCFG2,  0x06}, // 2-FSK, sync 16/16
    {R_MDMCFG1,  0x22},
    {R_MDMCFG0,  0xF8},
    {R_DEVIATN,  0x44},
    {R_MCSM2,    0x07},
    {R_MCSM1,    0x00},
    {R_MCSM0,    0x18},
    {R_FOCCFG,   0x2E},
    {R_BSCFG,    0xBF},
    {R_AGCCTRL2, 0x43},
    {R_AGCCTRL1, 0x09},
    {R_AGCCTRL0, 0xB5},
    {R_WOREVT1,  0x87},
    {R_WOREVT0,  0x6B},
    {R_WORCTRL,  0xFB},
    {R_FREND1,   0xB6},
    {R_FREND0,   0x10},
    {R_FSCAL3,   0xEA},
    {R_FSCAL2,   0x2A},
    {R_FSCAL1,   0x00},
    {R_FSCAL0,   0x1F},
    {R_RCCTRL1,  0x41},
    {R_RCCTRL0,  0x00},
    {R_FSTEST,   0x59},
    {R_PTEST,    0x7F},
    {R_AGCTEST,  0x3F},
    {R_TEST2,    0x81},
    {R_TEST1,    0x35},
    {R_TEST0,    0x09},
};

// ── SPI helpers ────────────────────────────────────────────
// Maks. liczba ponowien odczytu gdy status byte = 0xFF (chip/SPI niegotowy).
// Wzorowane na dzialajacym forku bodek85/esphome-components - kluczowe dla
// niezawodnego odbioru, zwlaszcza dlugich ramek (Amiplus): gdy chip jest zajety
// odbiorem, pierwszy bajt SPI bywa 0xFF; bez retry bralismy to za blad i ucinali ramke.
#define SPI_MAX_RETRIES     5
#define SPI_RETRY_DELAY_US  50

static uint8_t spi_rw(uint8_t addr, uint8_t val) {
    spi_transaction_t t = {
        .flags   = SPI_TRANS_USE_TXDATA | SPI_TRANS_USE_RXDATA,
        .length  = 16,
        .tx_data = {addr, val},
    };
    ESP_ERROR_CHECK(spi_device_transmit(s_spi, &t));
    return t.rx_data[1];
}

// Odczyt z ponowieniem gdy status byte (rx_data[0]) == 0xFF (chip niegotowy).
// Zwraca wartosc rejestru; po wyczerpaniu prob zwraca 0xFF.
static uint8_t spi_read_retry(uint8_t addr, uint8_t val) {
    for (uint8_t attempt = 0; attempt < SPI_MAX_RETRIES; attempt++) {
        spi_transaction_t t = {
            .flags   = SPI_TRANS_USE_TXDATA | SPI_TRANS_USE_RXDATA,
            .length  = 16,
            .tx_data = {addr, val},
        };
        ESP_ERROR_CHECK(spi_device_transmit(s_spi, &t));
        if (t.rx_data[0] != 0xFF)   // status byte != 0xFF -> chip gotowy
            return t.rx_data[1];
        esp_rom_delay_us(SPI_RETRY_DELAY_US);
    }
    return 0xFF;  // chip naprawde niegotowy po wszystkich probach
}

static void write_reg(uint8_t addr, uint8_t val) { spi_rw(addr, val); }



static uint8_t read_status(uint8_t addr) {
    return spi_read_retry(addr | READ_BURST, 0x00);
}

static uint8_t strobe(uint8_t cmd) {
    spi_transaction_t t = {
        .flags   = SPI_TRANS_USE_TXDATA | SPI_TRANS_USE_RXDATA,
        .length  = 8,
        .tx_data = {cmd},
    };
    ESP_ERROR_CHECK(spi_device_transmit(s_spi, &t));
    return t.rx_data[0];
}

// Odczyt burst z RX FIFO. Bufory statyczne (wolane tylko z rx_task) -
// bez calloc/free w goracej sciezce odbioru (poprzednio brak testu NULL
// groził crashem przy fragmentacji sterty). FIFO ma 64 B; licznik RXBYTES
// jest 7-bitowy, wiec 128+1 pokrywa kazda mozliwa wartosc.
#define FIFO_BURST_MAX 128
static void read_fifo_burst(uint8_t *buf, size_t len) {
    static uint8_t tx[FIFO_BURST_MAX + 1];
    static uint8_t rx[FIFO_BURST_MAX + 1];
    if (len == 0) return;
    if (len > FIFO_BURST_MAX) len = FIFO_BURST_MAX;
    memset(tx, 0, len + 1);
    tx[0] = RXFIFO | READ_BURST;
    spi_transaction_t t = {
        .length    = (len + 1) * 8,
        .tx_buffer = tx,
        .rx_buffer = rx,
    };
    ESP_ERROR_CHECK(spi_device_transmit(s_spi, &t));
    memcpy(buf, rx + 1, len);
}

static int8_t convert_rssi(uint8_t raw) {
    int16_t r = raw;
    if (r >= 128) r -= 256;
    return (int8_t)((r / 2) - 74);
}

// ── Konfiguracja radia ─────────────────────────────────────
static void configure_wmbus(void) {
    strobe(S_SRES);
    vTaskDelay(pdMS_TO_TICKS(10));

    uint8_t partnum = read_status(ST_PARTNUM);
    uint8_t version = read_status(ST_VERSION);
    ESP_LOGI(TAG, "PARTNUM=0x%02X VERSION=0x%02X (oczekiwane 0x00 / 0x04|0x14)",
             partnum, version);
    if (version == 0x00 || version == 0xFF) {
        // Chip nieobecny lub sink SPI zwrocil same 0/1. Przerywamy KONFIGURACJE
        // zamiast leciec dalej z ESP_ERROR_CHECK na kazdym write_reg - kazde
        // takie pisanie po nieobecnym chipie konczylo sie panic i reboot loop.
        // Task RX (linia ~340) rozpozna brak konfiguracji po braku ramek i
        // panel HTTP w trybie AP pozwoli userowi zdiagnozowac SPI.
        ESP_LOGE(TAG, "CC1101 nie wykryty! Sprawdz SPI (CS/MOSI/MISO/SCK/VCC/GND) - konfiguracja pominieta");
        return;
    }

    for (size_t i = 0; i < sizeof(WMBUS_CFG)/sizeof(WMBUS_CFG[0]); i++)
        write_reg(WMBUS_CFG[i][0], WMBUS_CFG[i][1]);

    // Nadpisz częstotliwość jeśli użytkownik podał inną niż domyślna
    if (s_cfg.freq_mhz > 0.1f) {
        uint32_t fw = (uint32_t)((s_cfg.freq_mhz * 65536.0f) / 26.0f);
        write_reg(R_FREQ2, (fw >> 16) & 0xFF);
        write_reg(R_FREQ1, (fw >>  8) & 0xFF);
        write_reg(R_FREQ0, (fw      ) & 0xFF);
    }

    ESP_LOGI(TAG, "CC1101 skonfigurowany dla wMbus @ %.3f MHz", s_cfg.freq_mhz);
}

// ── Dekodowanie 3-of-6 (tryb T1) ───────────────────────────
// Zwraca liczbę zdekodowanych bajtów lub 0 przy błędzie
// Rozmiar zakodowany 3of6 dla N bajtow zdekodowanych:
// kazde 2 bajty danych = 3 bajty zakodowane (4 nibble x 6 bitow = 24b)
static size_t encoded_size_3of6(size_t decoded_size) {
    return (3 * decoded_size + 1) / 2;
}

static int s_decode_err_seg = -1;  // diagnostyka: segment na ktorym pekl dekoder
static int s_decode_partial_len = 0; // ile bajtow zdekodowano przed bledem

static int decode_3of6(const uint8_t *coded, size_t coded_len,
                       uint8_t *out, size_t out_max) {
    // Tablica: domyślnie 0 to też 0x0, więc oznaczmy nieprawidłowe jako -1
    static int8_t lut_valid[64];
    static bool lut_init = false;
    if (!lut_init) {
        for (int i = 0; i < 64; i++) lut_valid[i] = -1;
        lut_valid[0b010110]=0x0; lut_valid[0b001101]=0x1;
        lut_valid[0b001110]=0x2; lut_valid[0b001011]=0x3;
        lut_valid[0b011100]=0x4; lut_valid[0b011001]=0x5;
        lut_valid[0b011010]=0x6; lut_valid[0b010011]=0x7;
        lut_valid[0b101100]=0x8; lut_valid[0b100101]=0x9;
        lut_valid[0b100110]=0xA; lut_valid[0b100011]=0xB;
        lut_valid[0b110100]=0xC; lut_valid[0b110001]=0xD;
        lut_valid[0b110010]=0xE; lut_valid[0b101001]=0xF;
        lut_init = true;
    }

    size_t segments = coded_len * 8 / 6;
    int out_len = 0;
    for (size_t i = 0; i < segments; i++) {
        size_t bit_idx    = i * 6;
        size_t byte_idx   = bit_idx / 8;
        size_t bit_offset = bit_idx % 8;

        uint8_t code = coded[byte_idx] << bit_offset;
        if (bit_offset > 0 && byte_idx + 1 < coded_len)
            code |= coded[byte_idx + 1] >> (8 - bit_offset);
        code >>= 2;

        int8_t nibble = lut_valid[code & 0x3F];
        if (nibble < 0) {
            s_decode_err_seg = (int)i;
            s_decode_partial_len = out_len;  // ile bajtow zdazylo sie zdekodowac
            return 0;
        } // nieprawidlowy kod

        if (i % 2 == 0) {
            if (out_len >= (int)out_max) break;
            out[out_len] = nibble << 4;
        } else {
            out[out_len] |= nibble;
            out_len++;
        }
    }
    return out_len;
}

// ── Task odbioru ───────────────────────────────────────────
// ─────────── Strumieniowy odbior wMbus (wzor: bodek85/SzczepanLeon) ───────────
// Oblicz dlugosc zdekodowanej ramki mode A z L-field
static size_t mode_a_decoded_size(uint8_t l){
    size_t nb = (l < 26) ? 2 : ((l - 26)/16 + 3);
    return l + 1 + 2*nb;
}
// Ile bajtow zakodowanych 3of6 dla mode T
static size_t mode_t_packet_size(uint8_t l){
    return encoded_size_3of6(mode_a_decoded_size(l));
}

// ─────────── Tryb C1 (beta430) ───────────
// Ten sam kanal, predkosc i slowo synchronizacji co T1, ale bez kodowania 3of6.
// Za synchronizacja stoja dwa bajty znacznika: 54 CD = format A, 54 3D = format B.
// T1 nigdy nie zaczyna sie od 0x54 (010101 to nie jest kod 3of6), wiec znacznik
// jednoznacznie rozdziela tryby i sciezka T1 zostaje bez zmian.
// C1 nie ma kontroli 3of6, wiec ramke bez poprawnego CRC odrzucamy tutaj.
static uint16_t crc_en13757(const uint8_t *d, size_t n){
    uint16_t crc = 0;
    for (size_t i = 0; i < n; i++) {
        crc ^= (uint16_t)d[i] << 8;
        for (int b = 0; b < 8; b++)
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x3D65) : (uint16_t)(crc << 1);
    }
    return crc ^ 0xFFFF;
}
// CRC n bajtow z d, zapisane zaraz za nimi (starszy bajt pierwszy)
static bool crc_ok(const uint8_t *d, size_t n){
    return crc_en13757(d, n) == (uint16_t)((d[n] << 8) | d[n + 1]);
}
// Dlugosc ramki w eterze, bez znacznika. Format B: L liczy juz bajty CRC.
static size_t mode_c_frame_size(bool fmt_b, uint8_t l){
    return fmt_b ? (size_t)l + 1 : mode_a_decoded_size(l);
}
// Sprawdza CRC i oddaje ramke w formacie A (L bez CRC, bloki 10 + 16 + ... z CRC),
// bo taki format czyta cala reszta firmware i panel. Zwraca dlugosc lub 0.
static int mode_c_to_format_a(const uint8_t *in, size_t len, bool fmt_b,
                              uint8_t *out, size_t cap){
    uint8_t l = in[0];
    if (len != mode_c_frame_size(fmt_b, l)) return 0;
    if (!fmt_b) {
        size_t pos = 0, left = (size_t)l + 1;
        for (int blk = 0; left > 0; blk++) {
            size_t n = blk == 0 ? 10 : (left > 16 ? 16 : left);
            if (!crc_ok(in + pos, n)) return 0;
            pos += n + 2;
            left -= n;
        }
        if (len > cap) return 0;
        memcpy(out, in, len);
        return (int)len;
    }
    // Format B: pierwsze CRC obejmuje do 126 bajtow od L, drugie reszte ramki
    static uint8_t plain[256];
    if (l < 12) return 0;
    size_t n1 = (size_t)l - 1 > 126 ? 126 : (size_t)l - 1, n = n1;
    if (!crc_ok(in, n1)) return 0;
    memcpy(plain, in, n1);
    if (l > 127) {
        if (l < 130) return 0;
        size_t n2 = (size_t)l - 129;
        if (!crc_ok(in + 128, n2)) return 0;
        memcpy(plain + n, in + 128, n2);
        n += n2;
    }
    plain[0] = (uint8_t)(n - 1);
    size_t pos = 0, o = 0;
    for (int blk = 0; pos < n; blk++) {
        size_t b = blk == 0 ? 10 : (n - pos > 16 ? 16 : n - pos);
        if (o + b + 2 > cap) return 0;
        memcpy(out + o, plain + pos, b);
        uint16_t c = crc_en13757(plain + pos, b);
        out[o + b] = (uint8_t)(c >> 8);
        out[o + b + 1] = (uint8_t)c;
        o += b + 2;
        pos += b;
    }
    return (int)o;
}

// Odczyt N bajtow z RX FIFO (burst) do bufora
static void rx_fifo_read(uint8_t *dst, size_t n){
    if(n) read_fifo_burst(dst, n);
}

static int      s_no_resp = 0;   // beta437: kolejne odczyty 0xFF
static uint32_t s_reinit = 0;

static void rx_task(void *arg) {
    uint8_t  rxbuf[MAX_FRAME_SIZE];
    uint8_t  decoded[MAX_FRAME_SIZE];

    while (1) {
        if (s_rx_stop) {           // bezpieczne zatrzymanie (np. przed OTA)
            strobe(S_SIDLE);
            s_rx_task = NULL;
            vTaskDelete(NULL);
            return;
        }
        // ---- INIT_RX: reset, czyszczenie FIFO, wejscie w RX, infinite length ----
        strobe(S_SIDLE);
        strobe(S_SFTX);
        strobe(S_SFRX);
        write_reg(R_FIFOTHR, 0x0A);
        write_reg(R_PKTCTRL0, 0x02);   // infinite length na start
        size_t  rxlen = 0, expected = 0;
        uint8_t l_field = 0;
        strobe(S_SRX);

        // ---- WAIT_FOR_SYNC: czekaj na naglowek (>=4 bajty w FIFO) ----
        // beta433: odpytywanie co 2 ms zamiast 5 ms. FIFO (64 B) pelnilo sie po
        // 5,04 ms, wiec ramka zlapana pod koniec okna przepelniala je, zanim
        // kod zdazyl je oproznic. Ramki do 64 B to nie dotyczy, dluzsze ginely
        // okolo raz na 10.
        int waited = 0;
        bool got_header = false, no_resp = false;
        // beta463: takze s_rx_stop - inaczej przed OTA zadanie bywalo usuwane sila
        // po 2 s, czasem w polowie transmisji SPI.
        while (waited < 1000 && !s_rx_stop) {
            uint8_t st = read_status(ST_RXBYTES);
            if (st == 0xFF) { no_resp = true; break; }
            if (st & 0x80) {                      // overflow
                ESP_LOGW(TAG, "Przepelnienie FIFO przed odczytem naglowka - ramka stracona");
                strobe(S_SFRX);
                break;
            }
            if ((st & 0x7F) >= 4) { got_header = true; break; }
            vTaskDelay(pdMS_TO_TICKS(2));
            waited++;
        }
        if (!got_header) {
            // beta437: radio nie odpowiada (status 0xFF). Dotad petla wracala na
            // poczatek BEZ pauzy i krecila sie bez konca z priorytetem 7 - radio
            // milklo, a reszta modulu byla zaglodzona. Teraz pauza, a po ~1 s
            // ciszy ponowna konfiguracja ukladu.
            if (no_resp) {
                if (++s_no_resp >= 50) {
                    s_no_resp = 0;
                    ESP_LOGE(TAG, "CC1101 nie odpowiada - ponowna konfiguracja (razem %u)",
                             (unsigned)++s_reinit);
                    configure_wmbus();
                }
                vTaskDelay(pdMS_TO_TICKS(20));
            }
            continue;
        }
        s_no_resp = 0;

        // ---- Naglowek: odczytaj 3 bajty, zdekoduj 3of6 by poznac L-field ----
        uint8_t header[4];
        rx_fifo_read(header, 4);
        bool mode_c = header[0] == 0x54 && (header[1] == 0xCD || header[1] == 0x3D);
        bool fmt_b  = mode_c && header[1] == 0x3D;
        if (mode_c) {
            l_field = header[2];
            if (l_field < 10 || l_field > 250) continue;  // nieprawidlowa dlugosc
            expected = 2 + mode_c_frame_size(fmt_b, l_field);
        } else {
            uint8_t hdec[4];
            int hn = decode_3of6(header, 3, hdec, sizeof(hdec));
            if (hn < 1) continue;   // szum - restart
            l_field = hdec[0];
            if (l_field < 10 || l_field > 250) continue;  // nieprawidlowa dlugosc
            expected = mode_t_packet_size(l_field);
        }
        if (expected > MAX_FRAME_SIZE) expected = MAX_FRAME_SIZE;

        // Naglowek (4 zakodowane bajty) trafiaja do bufora
        memcpy(rxbuf, header, 4);
        rxlen = 4;

        // ---- Ustaw tryb dlugosci ----
        // Ramki < 256 B: fixed length od razu (PKTLEN = expected).
        // Ramki >= 256 B (np. Amiplus 326B): PKTLEN to rejestr 8-bit (max 255),
        // wiec zostajemy w infinite i przelaczymy na fixed gdy zostanie < 256 B.
        // Wtedy PKTLEN = expected % 256 (chip dolicza do wielokrotnosci 256).
        bool length_fixed = false;
        if (expected < 256) {
            write_reg(R_PKTLEN, (uint8_t)expected);
            write_reg(R_PKTCTRL0, 0x00); // fixed
            length_fixed = true;
        } else {
            // PKTLEN ustaw juz teraz na docelowe modulo 256 - chip uzyje go
            // gdy przelaczymy na fixed ponizej granicy 256.
            write_reg(R_PKTLEN, (uint8_t)(expected % 256));
            // pozostajemy w infinite (0x02 ustawione w INIT_RX)
        }
        write_reg(R_FIFOTHR, RX_FIFO_THRESHOLD);

        // ---- READ_DATA: opróżniaj FIFO porcjami az do expected ----
        int8_t rssi = convert_rssi(read_status(ST_RSSI));
        int guard = 0;
        bool complete = false;
        while (guard++ < 300) {
            uint8_t st = read_status(ST_RXBYTES);
            if (st == 0xFF) break;
            if (st & 0x80) { strobe(S_SFRX); break; } // overflow -> porzuc
            uint8_t nfifo = st & 0x7F;
            uint8_t marc  = read_status(ST_MARCSTATE) & 0x1F;

            size_t remaining = expected - rxlen;

            // Wykrycie konca ramki przez GDO2 (jak fork bodek85): GDO2 jest HIGH
            // podczas odbioru ramki (sync word), a spada na LOW gdy ramka sie konczy.
            // Gdy GDO2 LOW i mamy juz dane - doczytaj reszte z FIFO i zakoncz.
            // To precyzyjniejsze niz zgadywanie przez MARCSTATE/RXBYTES.
            if (rxlen > 4 && gpio_get_level(s_cfg.pin_gdo2) == 0) {
                uint8_t fin = read_status(ST_RXBYTES) & 0x7F;
                if (fin > 0) {
                    size_t td = (remaining < fin) ? remaining : fin;
                    if (td > 0 && rxlen + td <= MAX_FRAME_SIZE) {
                        rx_fifo_read(rxbuf + rxlen, td);
                        rxlen += td;
                    }
                }
                if (rxlen >= expected) complete = true;
                break;
            }

            // Dla dlugich ramek: gdy zostanie < 256 B, przelacz infinite->fixed,
            // by chip sam zakonczyl odbior na PKTLEN (expected % 256).
            if (!length_fixed && remaining < 256) {
                write_reg(R_PKTCTRL0, 0x00); // fixed
                length_fixed = true;
            }

            if (nfifo > 0) {
                // Zostaw 1 bajt w FIFO podczas odbioru (errata), chyba ze to koniec
                size_t to_read;
                if (remaining <= nfifo) to_read = remaining;
                else to_read = (nfifo > 1) ? (nfifo - 1) : 0;
                if (to_read > 0 && rxlen + to_read <= MAX_FRAME_SIZE) {
                    rx_fifo_read(rxbuf + rxlen, to_read);
                    rxlen += to_read;
                }
            }

            if (rxlen >= expected) { complete = true; break; }

            // Fallback: chip wrocil do IDLE/RX_END a my mamy juz dane -> dociagnij reszte
            if ((marc == 0x01 || marc == 0x0E) && rxlen > 4) {
                for (int r = 0; r < MARC_RETRY && rxlen < expected; r++) {
                    uint8_t rem = read_status(ST_RXBYTES) & 0x7F;
                    if (rem > 0) {
                        size_t td = (expected - rxlen < rem) ? (expected - rxlen) : rem;
                        if (rxlen + td <= MAX_FRAME_SIZE) {
                            rx_fifo_read(rxbuf + rxlen, td);
                            rxlen += td;
                        }
                    } else {
                        esp_rom_delay_us(200);
                    }
                }
                if (rxlen >= expected) complete = true;
                break;
            }

            // Oddaj CPU przez vTaskDelay - to pozwala radiu nasluchiwac kolejnych
            // ramek i nie glodzi systemu (busy-wait z esp_rom_delay_us pogarszal
            // ogolny zasieg/czestotliwosc odbioru). Przy 1000Hz tick = ~1ms,
            // w 1ms przychodzi ~12B, FIFO 64B ma zapas. Czytamy co iteracje wyzej.
            vTaskDelay(1);
        }
        strobe(S_SFRX);

        if (!complete || rxlen < expected) {
            ESP_LOGW(TAG, "%s: ramka niepelna %d/%d (L=%d rssi=%d)", mode_c ? "C1" : "T1",
                     (int)rxlen, (int)expected, l_field, rssi);
            continue;
        }

        // ---- Tryb C1: bez 3of6, ramka idzie dalej jako format A ----
        if (mode_c) {
            static wmbus_frame_t cframe;   // tylko ten task; 520 B poza stosem
            int clen = mode_c_to_format_a(rxbuf + 2, rxlen - 2, fmt_b,
                                          cframe.data, sizeof(cframe.data));
            if (clen <= 0) {
                ESP_LOGD(TAG, "C1: zle CRC (format %c, L=%d rssi=%d)",
                         fmt_b ? 'B' : 'A', l_field, rssi);
                continue;
            }
            cframe.len = (size_t)clen;
            cframe.rssi = rssi;
            cframe.lqi = 0;
            cframe.mode_c = 1;
            ESP_LOGD(TAG, "C1 OK: format %c L=%d frame=%dB rssi=%d",
                     fmt_b ? 'B' : 'A', l_field, clen, rssi);
            if (s_callback) s_callback(&cframe);
            continue;
        }

        // ---- Dekoduj cala ramke 3of6 ----
        s_decode_err_seg = -1;
        s_decode_partial_len = 0;
        int dlen = decode_3of6(rxbuf, rxlen, decoded, sizeof(decoded));
        if (dlen <= 0) {
            // Diagnostyka: na ktorym segmencie/bajcie pekl dekoder.
            // Segment 6-bitowy -> bajt zrodlowy = seg*6/8. Jesli blad blisko konca,
            // to prawdopodobnie overflow/zgubione bajty; jesli rozproszony - bledy radiowe.
            int errbyte = s_decode_err_seg >= 0 ? (s_decode_err_seg * 6 / 8) : -1;

            // Jesli naglowek (>=8 bajtow) zdekodowal sie przed bledem, pokaz manufacturer
            // i ID - by odroznic ramki wlasnych licznikow od obcych/zakloconych.
            if (s_decode_partial_len >= 8) {
                uint16_t mfct = decoded[2] | (decoded[3] << 8);
                char mstr[4] = {
                    (char)(((mfct >> 10) & 0x1F) + 64),
                    (char)(((mfct >> 5) & 0x1F) + 64),
                    (char)((mfct & 0x1F) + 64), 0
                };
                ESP_LOGW(TAG, "T1: blad 3of6 (L=%d rxlen=%d) %s id=%02X%02X%02X%02X bajt=%d/%d rssi=%d",
                         l_field, (int)rxlen, mstr,
                         decoded[7], decoded[6], decoded[5], decoded[4],
                         errbyte, (int)rxlen, rssi);
            } else {
                // Blad za wczesnie by odczytac ID - pokaz tylko pozycje.
                ESP_LOGW(TAG, "T1: blad 3of6 (L=%d rxlen=%d) bajt=%d/%d rssi=%d (naglowek nieczytelny)",
                         l_field, (int)rxlen, errbyte, (int)rxlen, rssi);
            }
            continue;
        }

        wmbus_frame_t frame = {0};
        frame.rssi = rssi;
        size_t flen = mode_a_decoded_size(l_field);
        if ((size_t)dlen < flen) flen = dlen;
        if (flen > sizeof(frame.data)) flen = sizeof(frame.data);
        memcpy(frame.data, decoded, flen);
        frame.len = flen;

        ESP_LOGD(TAG, "T1 OK: L=%d frame=%dB decoded=%dB rssi=%d",
                 l_field, (int)flen, dlen, rssi);

        if (frame.len >= 10 && s_callback)
            s_callback(&frame);

        // Diagnostyka stosu rx_task co 50 ramek (weryfikacja zapasu po zmniejszeniu).
        static int s_frame_cnt = 0;
        if (++s_frame_cnt % 50 == 0) {
            UBaseType_t hw = uxTaskGetStackHighWaterMark(NULL);
            ESP_LOGI(TAG, "rx_task min. wolny stos: %u B", (unsigned)(hw * sizeof(StackType_t)));
        }
    }
}

void cc1101_init(const cc1101_config_t *cfg) {
    memcpy(&s_cfg, cfg, sizeof(cc1101_config_t));

    spi_bus_config_t bus = {
        .mosi_io_num   = cfg->pin_mosi,
        .miso_io_num   = cfg->pin_miso,
        .sclk_io_num   = cfg->pin_clk,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 512,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(cfg->spi_host, &bus, SPI_DMA_CH_AUTO));

    spi_device_interface_config_t dev = {
        .clock_speed_hz = 4 * 1000 * 1000,
        .mode           = 0,
        .spics_io_num   = cfg->pin_cs,
        .queue_size     = 4,
    };
    ESP_ERROR_CHECK(spi_bus_add_device(cfg->spi_host, &dev, &s_spi));

    // GDO piny jako wejścia (na razie polling, nie przerwania)
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << cfg->pin_gdo0) | (1ULL << cfg->pin_gdo2),
        .mode         = GPIO_MODE_INPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
    };
    gpio_config(&io);

    configure_wmbus();
    ESP_LOGI(TAG, "CC1101 init OK");
}

void cc1101_start_receive(wmbus_frame_cb_t callback) {
    s_callback = callback;
    s_rx_stop = false;
    // beta378: 10240 -> 6144. Task radia nie wola juz dekodera, historii ani
    // logu z hex ramki - to poszlo na wmbus_work. Zostaly bufory odbioru
    // (2 x 450 B), ramka (520 B) i formatowanie ostrzezen. Log "min. wolny
    // stos" co 50 ramek pokaze, ile naprawde zostaje.
    xTaskCreate(rx_task, "cc1101_rx", 6144, NULL, 7, &s_rx_task);
    ESP_LOGI(TAG, "Odbior wMbus uruchomiony");
}

void cc1101_stop(void) {
    if (!s_rx_task) { strobe(S_SIDLE); return; }
    // Popros task by sam wyszedl w bezpiecznym miejscu (nie w trakcie SPI)
    s_rx_stop = true;
    // Czekaj do 2s az task sie zakonczy
    for (int i = 0; i < 200 && s_rx_task != NULL; i++)
        vTaskDelay(pdMS_TO_TICKS(10));
    // Gdyby utknal — wymus
    if (s_rx_task) { vTaskDelete(s_rx_task); s_rx_task = NULL; }
    s_rx_stop = false;
    strobe(S_SIDLE);
}


