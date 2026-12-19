/* Host test for components/furi_hal/furi_hal_gps.c NMEA parser + probe.
 * Compiles the real firmware file directly against tests/host/gps_shim. */
#include "gps_shim.h"
#include "../components/furi_hal/furi_hal_gps.c"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

/* Real sentences, checksums recalculated by XOR of the bytes between '$' and '*'. */
static const char* const RMC_NORTH_EAST =
    "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6A";
static const char* const GGA_FIX =
    "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47";
static const char* const RMC_SOUTH_WEST =
    "$GPRMC,235959,A,3352.000,S,15112.000,W,010.0,000.0,311224,000.0,E*7F";
static const char* const GGA_SOUTH_WEST =
    "$GPGGA,235959,3352.000,S,15112.000,W,1,07,1.2,012.3,M,0.0,M,,*79";
static const char* const RMC_VOID =
    "$GPRMC,123519,V,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*7D";
static const char* const GGA_Q0 =
    "$GPGGA,123519,4807.038,N,01131.000,E,0,00,99.9,000.0,M,0.0,M,,*45";
static const char* const GGA_LAT_RANGE =
    "$GPGGA,123519,9500.000,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*4B";
static const char* const GGA_LON_RANGE =
    "$GPGGA,123519,4807.038,N,18100.000,E,1,08,0.9,545.4,M,46.9,M,,*4D";
static const char* const GGA_NAN =
    "$GPGGA,123519,nan,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*38";
static const char* const GGA_INF =
    "$GPGGA,123519,4807.038,N,inf,E,1,08,0.9,545.4,M,46.9,M,,*0A";
static const char* const GGA_UNKNOWN_TALKER =
    "$XXGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*50";
static const char* const GGA_BAD_CHECKSUM =
    "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*00";

/* Expected decimal coordinates:
 *   4807.038 N -> 48 + 7.038/60 = 48.117300
 *   01131.000 E -> 11 + 31/60   = 11.516667
 *   3352.000 S -> -(33 + 52/60) = -33.866667
 *   15112.000 W -> -(151 + 12/60) = -151.200000
 */
#define LAT_NE 48.1173
#define LON_NE 11.5166666667
#define LAT_SW (-33.8666666667)
#define LON_SW (-151.2)

static int checks = 0;

#define CHECK(cond) do { checks++; if(!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); return 1; } } while(0)

static bool near_d(double a, double b) {
    return fabs(a - b) < 1e-5;
}

static bool near_f(float a, float b) {
    return fabsf(a - b) < 1e-2f;
}

static void reset_fix(void) {
    if(!gps.mutex) gps.mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    furi_mutex_acquire(gps.mutex, FuriWaitForever);
    memset(&gps.fix, 0, sizeof(gps.fix));
    furi_mutex_release(gps.mutex);
    gps.present = false;
    gps_shim_rtc_epoch = 0;
}

static void feed(const char* sentence) {
    char buf[GPS_LINE_SIZE];
    const size_t n = strlen(sentence);
    assert(n < sizeof(buf));
    memcpy(buf, sentence, n + 1);
    gps_handle_line(buf);
}

static int test_rmc_fix(void) {
    reset_fix();
    feed(RMC_NORTH_EAST);

    FuriHalGpsFix fix;
    CHECK(furi_hal_gps_get_fix(&fix));
    CHECK(fix.valid);
    CHECK(near_d(fix.latitude, LAT_NE));
    CHECK(near_d(fix.longitude, LON_NE));
    CHECK(near_f(fix.speed_kph, 22.4f * 1.852f));
    CHECK(near_f(fix.course_deg, 84.4f));
    CHECK(fix.utc_epoch == 764426119u); /* 1994-03-23 12:35:19 UTC */
    CHECK(gps_shim_rtc_epoch == 764426119u);
    CHECK(gps.present);
    return 0;
}

static int test_gga_before_rmc(void) {
    reset_fix();
    feed(GGA_FIX);

    FuriHalGpsFix fix;
    CHECK(furi_hal_gps_get_fix(&fix));
    CHECK(fix.valid);
    CHECK(near_d(fix.latitude, LAT_NE));
    CHECK(near_d(fix.longitude, LON_NE));
    CHECK(fix.satellites == 8);
    CHECK(near_f(fix.hdop, 0.9f));
    CHECK(near_f(fix.altitude_m, 545.4f));
    CHECK(fix.utc_epoch == 0);
    CHECK(gps.present);

    /* A following RMC adds time/speed/course without breaking the position. */
    feed(RMC_NORTH_EAST);
    CHECK(furi_hal_gps_get_fix(&fix));
    CHECK(near_d(fix.latitude, LAT_NE));
    CHECK(near_d(fix.longitude, LON_NE));
    CHECK(fix.satellites == 8);
    CHECK(near_f(fix.speed_kph, 22.4f * 1.852f));
    CHECK(fix.utc_epoch == 764426119u);
    return 0;
}

static int test_south_west(void) {
    reset_fix();
    feed(RMC_SOUTH_WEST);
    FuriHalGpsFix fix;
    CHECK(furi_hal_gps_get_fix(&fix));
    CHECK(near_d(fix.latitude, LAT_SW));
    CHECK(near_d(fix.longitude, LON_SW));
    CHECK(near_f(fix.speed_kph, 10.0f * 1.852f));
    CHECK(near_f(fix.course_deg, 0.0f));
    CHECK(fix.utc_epoch == 1735689599u); /* 2024-12-31 23:59:59 UTC */

    reset_fix();
    feed(GGA_SOUTH_WEST);
    CHECK(furi_hal_gps_get_fix(&fix));
    CHECK(near_d(fix.latitude, LAT_SW));
    CHECK(near_d(fix.longitude, LON_SW));
    CHECK(fix.satellites == 7);
    CHECK(near_f(fix.hdop, 1.2f));
    CHECK(near_f(fix.altitude_m, 12.3f));
    return 0;
}

static int test_rmc_void_and_checksum(void) {
    FuriHalGpsFix fix;
    reset_fix();
    feed(RMC_VOID);
    CHECK(!furi_hal_gps_get_fix(&fix));
    CHECK(!gps.present);

    /* A void sentence after a good fix must not overwrite it. */
    feed(RMC_NORTH_EAST);
    CHECK(furi_hal_gps_get_fix(&fix));
    const uint32_t epoch = fix.utc_epoch;
    feed(RMC_VOID);
    CHECK(furi_hal_gps_get_fix(&fix));
    CHECK(fix.utc_epoch == epoch);

    reset_fix();
    feed(GGA_BAD_CHECKSUM);
    CHECK(!furi_hal_gps_get_fix(&fix));
    CHECK(!gps.present);
    return 0;
}

static int test_gga_quality_and_range(void) {
    FuriHalGpsFix fix;

    reset_fix();
    feed(GGA_Q0);
    CHECK(!furi_hal_gps_get_fix(&fix));
    CHECK(!gps.present);

    /* Quality 0 after a good fix must not alter the snapshot. */
    feed(RMC_NORTH_EAST);
    feed(GGA_Q0);
    CHECK(furi_hal_gps_get_fix(&fix));
    CHECK(fix.satellites == 0);
    CHECK(near_f(fix.altitude_m, 0.0f));

    reset_fix();
    feed(GGA_LAT_RANGE);
    CHECK(!furi_hal_gps_get_fix(&fix));
    feed(GGA_LON_RANGE);
    CHECK(!furi_hal_gps_get_fix(&fix));
    feed(GGA_NAN);
    CHECK(!furi_hal_gps_get_fix(&fix));
    feed(GGA_INF);
    CHECK(!furi_hal_gps_get_fix(&fix));

    double v = 0.0;
    CHECK(!gps_parse_coord("9100.000", "N", &v));
    CHECK(!gps_parse_coord("18100.000", "E", &v));
    CHECK(!gps_parse_coord("nan", "N", &v));
    CHECK(!gps_parse_coord("inf", "E", &v));
    CHECK(!gps_parse_coord("4860.000", "N", &v)); /* minutes >= 60 */
    CHECK(gps_parse_coord("4807.038", "S", &v));
    CHECK(near_d(v, -LAT_NE));
    return 0;
}

static void set_stream_line(uint32_t baud, const char* sentence) {
    static char bufs[8][GPS_LINE_SIZE];
    static int next = 0;
    char* b = bufs[next];
    next = (next + 1) % 8;
    snprintf(b, GPS_LINE_SIZE, "%s\r\n", sentence);
    gps_shim_set_stream(baud, b);
}

static void set_stream_line_on(uint32_t baud, int rx, int tx, const char* sentence) {
    static char bufs[8][GPS_LINE_SIZE];
    static int next = 0;
    char* b = bufs[next];
    next = (next + 1) % 8;
    snprintf(b, GPS_LINE_SIZE, "%s\r\n", sentence);
    gps_shim_set_stream_on(baud, rx, tx, b);
}

static int test_probe_and_baud(void) {
    /* Wrong-baud garbage must not count as a receiver: no valid NMEA at either
     * rate, so init fails after retrying the other rate once. */
    reset_fix();
    gps_shim_reset_uart();
    gps_shim_set_stream(9600, "garbage garbage\r\n$GPGGA,123519,4807.038,N,");
    CHECK(!furi_hal_gps_init());
    CHECK(strstr(gps_shim_log_text(), "no valid NMEA on Grove") != NULL);
    CHECK(strstr(gps_shim_log_text(), "uart1 rx=2 tx=1 baud=9600") != NULL);
    CHECK(strstr(gps_shim_log_text(), "retrying at baud=115200") != NULL);
    CHECK(strstr(gps_shim_log_text(), "receiver absent") != NULL);
    CHECK(strstr(furi_hal_gps_error(), "no NMEA on Cap/Grove") != NULL);

    /* Valid checksum but unknown talker, or RMC/GGA with a bad checksum: still
     * rejected by the probe. */
    reset_fix();
    gps_shim_reset_uart();
    set_stream_line(9600, GGA_UNKNOWN_TALKER);
    set_stream_line(115200, GGA_BAD_CHECKSUM);
    CHECK(!furi_hal_gps_init());

    /* Good sentence at the configured Grove rate (9600): accepted as is. */
    reset_fix();
    gps_shim_reset_uart();
    set_stream_line(9600, GGA_FIX);
    CHECK(furi_hal_gps_init());
    CHECK(gps.pins.baud == 9600);
    CHECK(gps_shim_baud == 9600);
    CHECK(strstr(gps_shim_log_text(), "receiver started on uart1 (rx=2 tx=1 baud=9600) from Grove") != NULL);
    furi_hal_gps_deinit();

    /* Grove configured at 9600 but the unit talks 115200: retry once at 115200
     * and keep that rate. */
    reset_fix();
    gps_shim_reset_uart();
    gps_shim_set_stream(9600, "garbage garbage garbage\r\n");
    set_stream_line(115200, GGA_FIX);
    CHECK(furi_hal_gps_init());
    CHECK(gps.pins.baud == 115200);
    CHECK(gps_shim_baud == 115200);
    CHECK(strstr(gps_shim_log_text(), "retrying at baud=115200") != NULL);
    CHECK(strstr(gps_shim_log_text(), "receiver started on uart1 (rx=2 tx=1 baud=115200) from Grove") != NULL);
    furi_hal_gps_deinit();

    /* Cap LoRa (115200 pins) with the unit at 9600: the other direction of the
     * retry, keeping 9600. */
    reset_fix();
    gps_shim_reset_uart();
    gps_shim_lora = true;
    gps_shim_set_stream(115200, "wrong baud noise\r\n");
    set_stream_line(9600, GGA_FIX);
    CHECK(furi_hal_gps_init());
    CHECK(gps.pins.baud == 9600);
    CHECK(gps_shim_baud == 9600);
    CHECK(strstr(gps_shim_log_text(), "retrying at baud=9600") != NULL);
    CHECK(strstr(gps_shim_log_text(), "receiver started on uart1 (rx=15 tx=13 baud=9600) from Cap LoRa") != NULL);
    furi_hal_gps_deinit();
    gps_shim_lora = false;
    return 0;
}

/* Cap LoRa GNSS on the header pins must be found even when the SX1262 probe
 * did not answer (some caps' GNSS is on the header alone). */
static int test_runtime_header_fallback(void) {
    reset_fix();
    gps_shim_reset_uart();
    gps_shim_lora = false;
    set_stream_line_on(115200, 15, 13, GGA_FIX);
    CHECK(furi_hal_gps_init());
    CHECK(!gps.pins.grove);
    CHECK(gps.pins.rx == 15);
    CHECK(gps.pins.tx == 13);
    CHECK(gps.pins.baud == 115200);
    CHECK(gps_shim_rx == 15);
    CHECK(gps_shim_tx == 13);
    CHECK(strstr(gps_shim_log_text(), "receiver started on uart1 (rx=15 tx=13 baud=115200) from Cap LoRa") != NULL);
    furi_hal_gps_deinit();
    return 0;
}

/* A Grove GNSS unit plugged in beside the LoRa cap must be found after the
 * header pair answers nothing (the two receivers share one UART). */
static int test_runtime_grove_with_lora_cap(void) {
    reset_fix();
    gps_shim_reset_uart();
    gps_shim_lora = true;
    set_stream_line_on(9600, 2, 1, GGA_FIX);
    CHECK(furi_hal_gps_init());
    CHECK(gps.pins.grove);
    CHECK(gps.pins.rx == 2);
    CHECK(gps.pins.tx == 1);
    CHECK(gps.pins.baud == 9600);
    CHECK(gps_shim_rx == 2);
    CHECK(gps_shim_tx == 1);
    CHECK(strstr(gps_shim_log_text(), "receiver started on uart1 (rx=2 tx=1 baud=9600) from Grove") != NULL);
    furi_hal_gps_deinit();

    /* Custom Grove module at 115200 with the LoRa cap still fitted. */
    reset_fix();
    gps_shim_reset_uart();
    gps_shim_lora = true;
    set_stream_line_on(115200, 2, 1, GGA_FIX);
    CHECK(furi_hal_gps_init());
    CHECK(gps.pins.grove);
    CHECK(gps.pins.baud == 115200);
    CHECK(strstr(gps_shim_log_text(), "receiver started on uart1 (rx=2 tx=1 baud=115200) from Grove") != NULL);
    furi_hal_gps_deinit();
    gps_shim_lora = false;
    return 0;
}

int main(void) {
    int failed = 0;
    if(test_rmc_fix()) failed = 1;
    if(test_gga_before_rmc()) failed = 1;
    if(test_south_west()) failed = 1;
    if(test_rmc_void_and_checksum()) failed = 1;
    if(test_gga_quality_and_range()) failed = 1;
    if(test_probe_and_baud()) failed = 1;
    if(test_runtime_header_fallback()) failed = 1;
    if(test_runtime_grove_with_lora_cap()) failed = 1;

    if(failed) {
        printf("FAIL (%d checks)\n", checks);
        return 1;
    }
    printf("PASS gps parser/probe host test (%d checks)\n", checks);
    return 0;
}
