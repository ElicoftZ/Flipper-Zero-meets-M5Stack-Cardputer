#include <boards/board.h>

#include "furi_hal_gps.h"

#ifdef BOARD_HAS_GPS

#include <math.h>
#include <string.h>
#include <time.h>

#include <esp_log.h>
#include <driver/gpio.h>
#include <driver/uart.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <furi.h>
#include <furi_hal_rtc.h>
#include <furi_hal_subghz.h>

#define TAG "FuriHalGps"

/* The board header picks the UART number; both receivers use the same one. */
#define GPS_UART ((uart_port_t)BOARD_PIN_GPS_UART)
#define GPS_RX_BUFFER 512
/* 82 characters is the NMEA maximum; 96 leaves room for a CRLF plus noise. */
#define GPS_LINE_SIZE 96
/* 3.5 KB: the parser touches only stack buffers and strtod, so a deeper stack
 * would be paid for on every boot of a board with no PSRAM. */
#define GPS_WORKER_STACK 3584
#define GPS_WORKER_PRIO 4
#define GPS_READ_TIMEOUT_MS 200
/* A receiver that is absent reads nothing, but the UART still wakes us; this
 * throttles the "no data" log to one line a minute. */
#define GPS_ABSENT_LOG_MS 60000
/* Bounded wait for the first sentence before the worker starts. AGNSS module
 * emits NMEA continuously once it is powered, so silence over this window means
 * nothing is wired; the wait happens on the caller's thread (an app entry),
 * never at boot. */
#define GPS_PROBE_MS 1000
#define GPS_PROBE_POLL_MS 50

typedef struct {
    uint16_t rx;
    uint16_t tx;
    uint32_t baud;
    bool grove; /* pins are the Grove port, not the Cap LoRa pair */
} GpsPins;

typedef struct {
    FuriMutex* mutex;
    FuriThread* worker;
    FuriHalGpsFix fix;
    GpsPins pins;
    volatile bool present;
    volatile bool running;
} GpsState;

static GpsState gps;

/* ---- NMEA ---------------------------------------------------------------- */

static bool gps_is_hex_digit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
}

static bool gps_checksum_ok(const char* line) {
    const char* star = strchr(line, '*');
    if(!star || star - line < 2) return false;

    uint8_t sum = 0;
    for(const char* p = line + 1; p < star; p++) {
        sum ^= (uint8_t)*p;
    }

    /* Check both characters before reading them: the probe runs this over
     * arbitrary garbage, and the '*' may be the last byte before the NUL. */
    const char hi = star[1];
    if(!gps_is_hex_digit(hi)) return false;
    const char lo = star[2];
    if(!gps_is_hex_digit(lo)) return false;

    char expected[3] = {hi, lo, 0};
    char* end = NULL;
    const unsigned long value = strtoul(expected, &end, 16);
    return end && *end == 0 && (uint8_t)value == sum;
}

/* ddmm.mmmm / dddmm.mmmm to decimal degrees, hemisphere applied. Rejects
 * malformed values, NaN/inf and coordinates outside the valid range. */
static bool gps_parse_coord(const char* value, const char* hemi, double* out) {
    if(!value || !hemi || !*value || !*hemi) return false;
    const char h = hemi[0];
    if(h != 'N' && h != 'S' && h != 'E' && h != 'W') return false;

    char* end = NULL;
    const double raw = strtod(value, &end);
    if(end == value || !isfinite(raw) || raw < 0.0) return false;
    if(*end != 0 && *end != ' ') return false;

    const double degrees = (double)((int)(raw / 100.0));
    const double minutes = raw - degrees * 100.0;
    if(minutes >= 60.0) return false;

    double result = degrees + minutes / 60.0;
    if(h == 'S' || h == 'W') result = -result;

    if(h == 'N' || h == 'S') {
        if(result < -90.0 || result > 90.0) return false;
    } else {
        if(result < -180.0 || result > 180.0) return false;
    }

    *out = result;
    return true;
}

/* Howard Hinnant's days-from-civil. newlib-nano ships no timegm(), and
 * mktime() would drag the local timezone into a value that is UTC by
 * definition, so the arithmetic is done here. */
static int64_t gps_days_from_civil(int year, unsigned month, unsigned day) {
    year -= month <= 2;
    const int64_t era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = (unsigned)(year - era * 400);
    const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

/* dd/mm/yy + hhmmss.ss to Unix UTC. Returns 0 when either half is unusable. */
static uint32_t gps_parse_epoch(const char* date, const char* time_field) {
    if(!date || !time_field) return 0;
    if(strlen(date) < 6 || strlen(time_field) < 6) return 0;

    int day = 0;
    int month = 0;
    int year = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;

    if(sscanf(date, "%2d%2d%2d", &day, &month, &year) != 3) return 0;
    if(sscanf(time_field, "%2d%2d%2d", &hour, &minute, &second) != 3) return 0;
    if(day < 1 || day > 31 || month < 1 || month > 12) return 0;

    const int full_year = year < 70 ? 2000 + year : 1900 + year;
    const int64_t days = gps_days_from_civil(full_year, (unsigned)month, (unsigned)day);
    const int64_t epoch = days * 86400 + hour * 3600 + minute * 60 + second;
    return epoch > 0 ? (uint32_t)epoch : 0;
}

static void gps_publish(const FuriHalGpsFix* fix) {
    furi_mutex_acquire(gps.mutex, FuriWaitForever);
    gps.fix = *fix;
    furi_mutex_release(gps.mutex);
}

/* Splits in place and returns the next field in NMEA order, advancing the
 * cursor past it and its comma. Each call consumes exactly one field. */
static char* gps_field(char** cursor) {
    char* p = *cursor;
    char* comma = strchr(p, ',');
    if(comma) {
        *comma = 0;
        *cursor = comma + 1;
    } else {
        *cursor = p + strlen(p);
    }
    return p;
}

static void gps_handle_rmc(char* body) {
    char* cursor = body;
    gps_field(&cursor); /* sentence id */
    char* time_field = gps_field(&cursor);
    char* status = gps_field(&cursor);
    char* lat = gps_field(&cursor);
    char* ns = gps_field(&cursor);
    char* lon = gps_field(&cursor);
    char* ew = gps_field(&cursor);
    char* speed_knots = gps_field(&cursor);
    char* course = gps_field(&cursor);
    char* date = gps_field(&cursor);
    (void)gps_field(&cursor); /* magnetic variation: not in the fix */

    if(!status || (status[0] != 'A' && status[0] != 'a')) return;

    double latitude = 0.0;
    double longitude = 0.0;
    if(!gps_parse_coord(lat, ns, &latitude)) return;
    if(!gps_parse_coord(lon, ew, &longitude)) return;

    FuriHalGpsFix fix;
    furi_mutex_acquire(gps.mutex, FuriWaitForever);
    fix = gps.fix;
    furi_mutex_release(gps.mutex);

    fix.valid = true;
    fix.latitude = latitude;
    fix.longitude = longitude;

    if(speed_knots && *speed_knots) {
        /* One knot is 1.852 km/h. */
        fix.speed_kph = (float)(strtod(speed_knots, NULL) * 1.852);
    }
    if(course && *course) {
        fix.course_deg = (float)strtod(course, NULL);
    }

    const uint32_t epoch = gps_parse_epoch(date, time_field);
    if(epoch) {
        fix.utc_epoch = epoch;
        /* Same setter the NTP client uses: one clock, three sources. */
        furi_hal_rtc_set_timestamp(epoch);
    }

    if(!gps.present) gps.present = true;
    gps_publish(&fix);
}

static void gps_handle_gga(char* body) {
    char* cursor = body;
    gps_field(&cursor); /* sentence id */
    gps_field(&cursor); /* time */
    char* lat = gps_field(&cursor);
    char* ns = gps_field(&cursor);
    char* lon = gps_field(&cursor);
    char* ew = gps_field(&cursor);
    char* quality = gps_field(&cursor);
    char* satellites = gps_field(&cursor);
    char* hdop = gps_field(&cursor);
    char* altitude = gps_field(&cursor);

    if(!quality || !quality[0] || quality[0] == '0') return;

    double latitude = 0.0;
    double longitude = 0.0;
    const bool gga_has_coords =
        gps_parse_coord(lat, ns, &latitude) && gps_parse_coord(lon, ew, &longitude);

    FuriHalGpsFix fix;
    furi_mutex_acquire(gps.mutex, FuriWaitForever);
    fix = gps.fix;
    furi_mutex_release(gps.mutex);

    if(gga_has_coords) {
        /* GGA may arrive before the first RMC: publish its coordinates so the
         * screen has a position immediately. */
        fix.latitude = latitude;
        fix.longitude = longitude;
        fix.valid = true;
    } else if(!fix.valid) {
        /* Neither GGA nor an earlier RMC has coordinates: do not mark an
         * empty snapshot as a fix. */
        return;
    }

    if(satellites && *satellites) fix.satellites = (uint8_t)strtoul(satellites, NULL, 10);
    if(hdop && *hdop) fix.hdop = (float)strtod(hdop, NULL);
    if(altitude && *altitude) fix.altitude_m = (float)strtod(altitude, NULL);

    if(!gps.present) gps.present = true;
    gps_publish(&fix);
}

static void gps_handle_line(char* line) {
    const size_t length = strlen(line);
    if(length < 9 || line[0] != '$') return;
    if(strchr(line, '*')) {
        if(!gps_checksum_ok(line)) return;
        /* Drop the checksum before field splitting. */
        char* star = strchr(line, '*');
        *star = 0;
    }

    /* Talker id varies (GP/GN/GL/GA/BD); only the sentence type matters. */
    char* body = line + 1;
    if(strncmp(body + 2, "RMC", 3) == 0) {
        gps_handle_rmc(body);
    } else if(strncmp(body + 2, "GGA", 3) == 0) {
        gps_handle_gga(body);
    }
}

static int32_t gps_worker(void* context) {
    UNUSED(context);

    char line[GPS_LINE_SIZE];
    size_t used = 0;
    uint8_t chunk[64];
    uint32_t last_data_tick = furi_get_tick();

    while(gps.running) {
        const int read = uart_read_bytes(GPS_UART, chunk, sizeof(chunk), pdMS_TO_TICKS(GPS_READ_TIMEOUT_MS));
        if(read <= 0) {
            if(furi_get_tick() - last_data_tick > furi_ms_to_ticks(GPS_ABSENT_LOG_MS)) {
                /* Expected with no cap fitted: the pins float. */
                ESP_LOGD(TAG, "no NMEA data, receiver may be absent");
                last_data_tick = furi_get_tick();
            }
            continue;
        }
        last_data_tick = furi_get_tick();

        for(int i = 0; i < read; i++) {
            const char c = (char)chunk[i];
            if(c == '\r') continue;
            if(c == '\n') {
                line[used] = 0;
                gps_handle_line(line);
                used = 0;
                continue;
            }
            if(used < sizeof(line) - 1) {
                line[used++] = c;
            } else {
                /* Overlong and therefore garbage: resync on the next '$'. */
                used = 0;
            }
        }
    }

    return 0;
}

/* ---- pin selection -------------------------------------------------------- */

/* Two receivers share the UART and only one is ever fitted:
 *   Cap LoRa    ATGM336H on G15/G13 at 115200 — detected by the SX1262 probe.
 *   Grove port  a UART GNSS unit on GPIO2/GPIO1 at 9600 — the fallback.
 * The SX1262 probe is the only way to tell a LoRa cap from a bare EXT header,
 * so it decides; the Grove unit is what is left when it answers nothing. */
static GpsPins gps_select_pins(void) {
#ifdef BOARD_HAS_GPS_GROVE
    if(!furi_hal_subghz_is_lora()) {
        return (GpsPins){
            .rx = BOARD_PIN_GPS_GROVE_RX,
            .tx = BOARD_PIN_GPS_GROVE_TX,
            .baud = BOARD_PIN_GPS_GROVE_BAUD,
            .grove = true,
        };
    }
#endif
    return (GpsPins){
        .rx = BOARD_PIN_GPS_RX,
        .tx = BOARD_PIN_GPS_TX,
        .baud = BOARD_PIN_GPS_BAUD,
        .grove = false,
    };
}

/* The Grove UART borrows IR RX (GPIO1) and the Grove I2C SCL (GPIO2); park
 * them as inputs on release so the next owner can claim them. The Cap LoRa pins
 * belong to the Sub-GHz radio and must not be touched here. */
static void gps_release_pins(const GpsPins* pins) {
    if(!pins->grove) return;
    gpio_reset_pin((gpio_num_t)pins->rx);
    gpio_reset_pin((gpio_num_t)pins->tx);
}

static bool gps_talker_known(const char* talker) {
    static const char* const talkers[] = {"GP", "GN", "GL", "GA", "GB", "BD", "GQ"};
    for(size_t i = 0; i < sizeof(talkers) / sizeof(talkers[0]); i++) {
        if(strncmp(talker, talkers[i], 2) == 0) return true;
    }
    return false;
}

/* A complete line that the worker would accept as RMC or GGA: starts with
 * '$', carries a matching checksum and a known talker. Garbage at the wrong
 * baud does not satisfy this. */
static bool gps_sentence_detectable(const char* line) {
    if(!line || line[0] != '$') return false;
    if(strlen(line) < 9) return false;
    if(!gps_checksum_ok(line)) return false;

    const char* body = line + 1;
    if(!gps_talker_known(body)) return false;
    return strncmp(body + 2, "RMC", 3) == 0 || strncmp(body + 2, "GGA", 3) == 0;
}

/* One bounded probe: accumulate bytes into lines and require at least one
 * complete, checksum-valid RMC/GGA sentence from a known talker. Bytes are
 * discarded here; the worker decodes the next sentence, so a probe never
 * publishes a half-parsed fix. */
static bool gps_probe_receiver(void) {
    uint8_t chunk[32];
    char line[GPS_LINE_SIZE];
    size_t used = 0;
    const uint32_t deadline = furi_get_tick() + furi_ms_to_ticks(GPS_PROBE_MS);

    while((int32_t)(deadline - furi_get_tick()) > 0) {
        const int read = uart_read_bytes(GPS_UART, chunk, sizeof(chunk), pdMS_TO_TICKS(GPS_PROBE_POLL_MS));
        if(read <= 0) continue;

        for(int i = 0; i < read; i++) {
            const char c = (char)chunk[i];
            if(c == '\r') continue;
            if(c == '\n') {
                line[used] = 0;
                used = 0;
                if(gps_sentence_detectable(line)) return true;
                continue;
            }
            if(used < sizeof(line) - 1) {
                line[used++] = c;
            } else {
                used = 0;
            }
        }
    }
    return false;
}

/* ---- API ----------------------------------------------------------------- */

bool furi_hal_gps_init(void) {
    if(gps.running) return true;

    if(!gps.mutex) gps.mutex = furi_mutex_alloc(FuriMutexTypeNormal);

    const GpsPins pins = gps_select_pins();
    gps.pins = pins;

    const uart_config_t config = {
        .baud_rate = pins.baud,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    esp_err_t err = uart_driver_install(GPS_UART, GPS_RX_BUFFER, 0, 0, NULL, 0);
    if(err != ESP_OK) {
        ESP_LOGW(TAG, "uart install failed: %s", esp_err_to_name(err));
        return false;
    }
    err = uart_param_config(GPS_UART, &config);
    if(err == ESP_OK) {
        err = uart_set_pin(GPS_UART, pins.tx, pins.rx, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    if(err != ESP_OK) {
        ESP_LOGW(TAG, "uart config failed: %s", esp_err_to_name(err));
        uart_driver_delete(GPS_UART);
        gps_release_pins(&pins);
        return false;
    }

    uint32_t active_baud = pins.baud;
    bool detected = gps_probe_receiver();
    if(!detected) {
        /* Wrong-baud garbage would otherwise count as a present receiver; try
         * the other supported rate once (Grove 9600 / Cap LoRa 115200). */
        const uint32_t alt_baud = (pins.baud == 9600) ? 115200 : 9600;
        ESP_LOGW(
            TAG,
            "no valid NMEA on %s (uart%u rx=%u tx=%u baud=%u), retrying at baud=%u",
            pins.grove ? "Grove" : "Cap LoRa",
            (unsigned)GPS_UART,
            (unsigned)pins.rx,
            (unsigned)pins.tx,
            (unsigned)pins.baud,
            (unsigned)alt_baud);
        err = uart_set_baudrate(GPS_UART, alt_baud);
        if(err == ESP_OK) {
            uart_flush_input(GPS_UART);
            if(gps_probe_receiver()) {
                active_baud = alt_baud;
                detected = true;
            }
        }
    }

    if(!detected) {
        /* Expected with nothing on the port: fail here instead of leaving a
         * worker that waits forever on a silent line. */
        ESP_LOGW(
            TAG,
            "no NMEA from %s (uart%u rx=%u tx=%u baud=%u or %u), receiver absent",
            pins.grove ? "Grove" : "Cap LoRa",
            (unsigned)GPS_UART,
            (unsigned)pins.rx,
            (unsigned)pins.tx,
            (unsigned)pins.baud,
            (unsigned)((pins.baud == 9600) ? 115200 : 9600));
        uart_driver_delete(GPS_UART);
        gps_release_pins(&pins);
        return false;
    }

    gps.pins.baud = active_baud;

    gps.running = true;
    gps.worker = furi_thread_alloc_ex("GpsWorker", GPS_WORKER_STACK, gps_worker, NULL);
    furi_thread_set_priority(gps.worker, GPS_WORKER_PRIO);
    furi_thread_start(gps.worker);
    ESP_LOGI(
        TAG,
        "receiver started on uart%u (rx=%u tx=%u baud=%u) from %s",
        (unsigned)GPS_UART,
        (unsigned)pins.rx,
        (unsigned)pins.tx,
        (unsigned)active_baud,
        pins.grove ? "Grove" : "Cap LoRa");
    return true;
}

void furi_hal_gps_deinit(void) {
    if(!gps.running) return;

    gps.running = false;
    furi_thread_join(gps.worker);
    furi_thread_free(gps.worker);
    gps.worker = NULL;

    uart_driver_delete(GPS_UART);
    gps_release_pins(&gps.pins);
    gps.present = false;
    furi_mutex_acquire(gps.mutex, FuriWaitForever);
    memset(&gps.fix, 0, sizeof(gps.fix));
    furi_mutex_release(gps.mutex);
}

bool furi_hal_gps_is_present(void) {
    return gps.present;
}

bool furi_hal_gps_get_fix(FuriHalGpsFix* fix) {
    if(!fix || !gps.mutex) return false;

    furi_mutex_acquire(gps.mutex, FuriWaitForever);
    const bool valid = gps.fix.valid;
    if(valid) *fix = gps.fix;
    furi_mutex_release(gps.mutex);
    return valid;
}

#else /* !BOARD_HAS_GPS */

/* UNUSED() lives in furi/core/core_defines.h, pulled in by furi.h above —
 * that include sits inside the BOARD_HAS_GPS branch, so the stubs need it too. */
#include <furi.h>

bool furi_hal_gps_init(void) {
    return false;
}

void furi_hal_gps_deinit(void) {
}

bool furi_hal_gps_is_present(void) {
    return false;
}

bool furi_hal_gps_get_fix(FuriHalGpsFix* fix) {
    UNUSED(fix);
    return false;
}

#endif
