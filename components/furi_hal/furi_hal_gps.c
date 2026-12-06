#include <boards/board.h>

#include "furi_hal_gps.h"

#ifdef BOARD_HAS_GPS

#include <string.h>
#include <time.h>

#include <esp_log.h>
#include <driver/uart.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <furi.h>
#include <furi_hal_rtc.h>

#define TAG "FuriHalGps"

#define GPS_UART ((uart_port_t)1)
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

typedef struct {
    FuriMutex* mutex;
    FuriThread* worker;
    FuriHalGpsFix fix;
    volatile bool present;
    volatile bool running;
} GpsState;

static GpsState gps;

/* ---- NMEA ---------------------------------------------------------------- */

static bool gps_checksum_ok(const char* line) {
    const char* star = strchr(line, '*');
    if(!star || star - line < 2) return false;

    uint8_t sum = 0;
    for(const char* p = line + 1; p < star; p++) {
        sum ^= (uint8_t)*p;
    }

    char expected[3] = {0};
    expected[0] = star[1];
    expected[1] = star[2];
    if(expected[0] == 0 || expected[1] == 0) return false;

    char* end = NULL;
    const unsigned long value = strtoul(expected, &end, 16);
    return end && *end == 0 && (uint8_t)value == sum;
}

/* ddmm.mmmm / dddmm.mmmm to decimal degrees, hemisphere applied. */
static bool gps_parse_coord(const char* value, const char* hemi, double* out) {
    if(!value || !hemi || !*value || !*hemi) return false;

    char* end = NULL;
    const double raw = strtod(value, &end);
    if(end == value || raw == 0.0) return false;

    const double degrees = (double)((int)(raw / 100.0));
    const double minutes = raw - degrees * 100.0;
    double result = degrees + minutes / 60.0;

    if(hemi[0] == 'S' || hemi[0] == 'W') result = -result;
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

/* Splits in place; returns field `index` or NULL past the end. */
static char* gps_field(char** cursor, int index) {
    char* p = *cursor;
    for(int i = 0; i < index; i++) {
        p = strchr(p, ',');
        if(!p) return NULL;
        p++;
    }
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
    gps_field(&cursor, 0); /* sentence id */
    char* time_field = gps_field(&cursor, 1);
    char* status = gps_field(&cursor, 2);
    char* lat = gps_field(&cursor, 3);
    char* ns = gps_field(&cursor, 4);
    char* lon = gps_field(&cursor, 5);
    char* ew = gps_field(&cursor, 6);
    char* speed_knots = gps_field(&cursor, 7);
    char* course = gps_field(&cursor, 8);
    char* date = gps_field(&cursor, 9);

    if(!status || (status[0] != 'A' && status[0] != 'a')) return;

    FuriHalGpsFix fix;
    furi_mutex_acquire(gps.mutex, FuriWaitForever);
    fix = gps.fix;
    fix.valid = true;
    furi_mutex_release(gps.mutex);

    if(!gps_parse_coord(lat, ns, &fix.latitude)) return;
    if(!gps_parse_coord(lon, ew, &fix.longitude)) return;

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
    gps_field(&cursor, 0);
    gps_field(&cursor, 1); /* time */
    gps_field(&cursor, 2); /* lat */
    gps_field(&cursor, 3);
    gps_field(&cursor, 4); /* lon */
    gps_field(&cursor, 5);
    char* quality = gps_field(&cursor, 6);
    char* satellites = gps_field(&cursor, 7);
    char* hdop = gps_field(&cursor, 8);
    char* altitude = gps_field(&cursor, 9);

    if(!quality || quality[0] == '0') return;

    FuriHalGpsFix fix;
    furi_mutex_acquire(gps.mutex, FuriWaitForever);
    fix = gps.fix;
    furi_mutex_release(gps.mutex);

    fix.valid = true;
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

/* ---- API ----------------------------------------------------------------- */

bool furi_hal_gps_init(void) {
    if(gps.running) return true;

    if(!gps.mutex) gps.mutex = furi_mutex_alloc(FuriMutexTypeNormal);

    const uart_config_t config = {
        .baud_rate = BOARD_PIN_GPS_BAUD,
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
        err = uart_set_pin(
            GPS_UART, BOARD_PIN_GPS_TX, BOARD_PIN_GPS_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    if(err != ESP_OK) {
        ESP_LOGW(TAG, "uart config failed: %s", esp_err_to_name(err));
        uart_driver_delete(GPS_UART);
        return false;
    }

    gps.running = true;
    gps.worker = furi_thread_alloc_ex("GpsWorker", GPS_WORKER_STACK, gps_worker, NULL);
    furi_thread_set_priority(gps.worker, GPS_WORKER_PRIO);
    furi_thread_start(gps.worker);
    ESP_LOGI(TAG, "receiver started on UART1 (rx=%u tx=%u baud=%u)", (unsigned)BOARD_PIN_GPS_RX, (unsigned)BOARD_PIN_GPS_TX, (unsigned)BOARD_PIN_GPS_BAUD);
    return true;
}

void furi_hal_gps_deinit(void) {
    if(!gps.running) return;

    gps.running = false;
    furi_thread_join(gps.worker);
    furi_thread_free(gps.worker);
    gps.worker = NULL;

    uart_driver_delete(GPS_UART);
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
