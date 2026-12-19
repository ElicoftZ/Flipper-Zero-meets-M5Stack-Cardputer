#include "furi_hal_rtc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <esp_attr.h>
#include <esp_timer.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

typedef struct {
    FuriHalRtcHeapTrackMode heap_track_mode;
    FuriHalRtcBootMode boot_mode;
    FuriHalRtcLogDevice log_device;
    FuriHalRtcLogBaudRate log_baud_rate;
    uint8_t log_level;
    uint32_t flags;
    uint32_t fault_data;
    uint32_t pin_fails;
    uint32_t pin_value;
    int64_t time_offset;
    FuriHalRtcLocaleTimeFormat locale_timeformat;
    FuriHalRtcLocaleDateFormat locale_dateformat;
    FuriHalRtcLocaleUnits locale_units;
} FuriHalRtcState;

static FuriHalRtcState furi_hal_rtc = {
    .heap_track_mode = FuriHalRtcHeapTrackModeNone,
    .boot_mode = FuriHalRtcBootModeNormal,
    .log_device = FuriHalRtcLogDeviceNone,
    .log_baud_rate = FuriHalRtcLogBaudRate115200,
    .log_level = 0,
    .flags = 0,
    .fault_data = 0,
    .pin_fails = 0,
    .pin_value = 0,
    .time_offset = 0,
    .locale_timeformat = FuriHalRtcLocaleTimeFormat24h,
    .locale_dateformat = FuriHalRtcLocaleDateFormatDMY,
    .locale_units = FuriHalRtcLocaleUnitsMetric,
};


/* This board has no battery-backed RTC: there is no clock domain that keeps
 * counting while the power is off. What exists is RTC slow memory, which
 * survives a software reset and a deep-sleep wake. The UTC offset is kept
 * there so a firmware reboot keeps the time instead of snapping back to 1970,
 * and a cold boot falls back to the build timestamp (below) so the clock is
 * never older than the image that is running. A real wall-clock value still
 * has to come from the network, the GNSS receiver, or the user. */
#define FURI_HAL_RTC_RETAINED_MAGIC 0x52544331u /* "RTC1" */

RTC_SLOW_ATTR static int64_t furi_hal_rtc_retained_offset;
RTC_SLOW_ATTR static uint32_t furi_hal_rtc_retained_magic;

/* The offset is 64-bit and this core is 32-bit, so a reader can catch a write
 * halfway and see a timestamp that never existed. Readers take a copy under a
 * short critical section; time() is called outside it because newlib may touch
 * its own locks. */
static portMUX_TYPE furi_hal_rtc_mux = portMUX_INITIALIZER_UNLOCKED;

static int64_t furi_hal_rtc_offset_read(void) {
    taskENTER_CRITICAL(&furi_hal_rtc_mux);
    const int64_t offset = furi_hal_rtc.time_offset;
    taskEXIT_CRITICAL(&furi_hal_rtc_mux);
    return offset;
}

static void furi_hal_rtc_offset_write(int64_t offset) {
    taskENTER_CRITICAL(&furi_hal_rtc_mux);
    furi_hal_rtc.time_offset = offset;
    taskEXIT_CRITICAL(&furi_hal_rtc_mux);
    furi_hal_rtc_retained_offset = offset;
    furi_hal_rtc_retained_magic = FURI_HAL_RTC_RETAINED_MAGIC;
}


/* Last clock value that survived a power cycle. NVS rather than the SD card:
 * the card may be absent when the clock is set, and eight bytes need no
 * filesystem to read back at boot. */
#define FURI_HAL_RTC_NVS_NAMESPACE "furi_hal"
#define FURI_HAL_RTC_NVS_KEY_TIME  "utc_epoch"
#define FURI_HAL_RTC_NVS_MAGIC     0x52544354u /* "RTCT" */
/* Outside this range the blob is garbage, or older than the build timestamp
 * and therefore a worse starting point than the image itself. */
#define FURI_HAL_RTC_MIN_EPOCH 946684800u  /* 2000-01-01 */
#define FURI_HAL_RTC_MAX_EPOCH 4102444800u /* 2100-01-01 */
/* Every GNSS fix and every NTP reply calls the setter. Writing NVS at that
 * rate would burn the partition for a value nobody reads to the second, so a
 * save only happens when the clock moved by a minute or ten minutes passed. */
#define FURI_HAL_RTC_SAVE_INTERVAL_MS (10u * 60u * 1000u)
#define FURI_HAL_RTC_SAVE_MIN_DELTA_S 60u
typedef struct {
    uint32_t magic;
    uint32_t epoch;
} FuriHalRtcSavedTime;
static uint32_t furi_hal_rtc_saved_epoch;
/* Wall-clock timebase (esp_timer), not the FreeRTOS tick: the tick stops while
 * the CPU is in light sleep, so a tick-based "10 minutes passed" never expires
 * on a device that idles through sleeps — the clock would never be saved. */
static int64_t furi_hal_rtc_saved_us;
static int64_t furi_hal_rtc_offset_read(void);
static bool furi_hal_rtc_load_saved(uint32_t* epoch) {
    nvs_handle_t nvs;
    if(nvs_open(FURI_HAL_RTC_NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) return false;
    FuriHalRtcSavedTime saved = {0};
    size_t size = sizeof(saved);
    const esp_err_t err = nvs_get_blob(nvs, FURI_HAL_RTC_NVS_KEY_TIME, &saved, &size);
    nvs_close(nvs);
    if(err != ESP_OK || size != sizeof(saved) || saved.magic != FURI_HAL_RTC_NVS_MAGIC) {
        return false;
    }
    if(saved.epoch < FURI_HAL_RTC_MIN_EPOCH || saved.epoch > FURI_HAL_RTC_MAX_EPOCH) return false;
    *epoch = saved.epoch;
    return true;
}
static void furi_hal_rtc_store_saved(uint32_t epoch) {
    if(epoch < FURI_HAL_RTC_MIN_EPOCH || epoch > FURI_HAL_RTC_MAX_EPOCH) return;
    nvs_handle_t nvs;
    if(nvs_open(FURI_HAL_RTC_NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) return;
    const FuriHalRtcSavedTime saved = {.magic = FURI_HAL_RTC_NVS_MAGIC, .epoch = epoch};
    if(nvs_set_blob(nvs, FURI_HAL_RTC_NVS_KEY_TIME, &saved, sizeof(saved)) == ESP_OK) {
        nvs_commit(nvs);
    }
    nvs_close(nvs);
    furi_hal_rtc_saved_epoch = epoch;
    furi_hal_rtc_saved_us = esp_timer_get_time();
}
static void furi_hal_rtc_store_throttled(void) {
    const int64_t now = (int64_t)time(NULL) + furi_hal_rtc_offset_read();
    if(now <= 0) return;
    const uint32_t epoch = (uint32_t)now;
    if(furi_hal_rtc_saved_epoch != 0) {
        const int64_t delta = (int64_t)epoch - (int64_t)furi_hal_rtc_saved_epoch;
        const int64_t elapsed_us = esp_timer_get_time() - furi_hal_rtc_saved_us;
        if(delta < (int64_t)FURI_HAL_RTC_SAVE_MIN_DELTA_S &&
           elapsed_us < (int64_t)FURI_HAL_RTC_SAVE_INTERVAL_MS * 1000) {
            return;
        }
    }
    furi_hal_rtc_store_saved(epoch);
}


static time_t furi_hal_rtc_now(void) {
    return time(NULL) + (time_t)furi_hal_rtc_offset_read();
}

void furi_hal_rtc_init_early(void) {
}

void furi_hal_rtc_deinit_early(void) {
}

/* "Mmm dd yyyy HH:MM:SS" from the compiler, converted to UTC. */
static time_t furi_hal_rtc_build_time(void) {
    static const char stamp[] = __DATE__ " " __TIME__;
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";

    int month = -1;
    for(int i = 0; i < 12; i++) {
        if(strncmp(stamp, months + (i * 3), 3) == 0) {
            month = i;
            break;
        }
    }
    if(month < 0) return 0;

    int day = 0;
    int year = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    if(sscanf(stamp + 4, "%d %d %d:%d:%d", &day, &year, &hour, &minute, &second) != 5) {
        return 0;
    }

    struct tm built = {0};
    built.tm_year = year - 1900;
    built.tm_mon = month;
    built.tm_mday = day;
    built.tm_hour = hour;
    built.tm_min = minute;
    built.tm_sec = second;
    built.tm_isdst = -1;
    return mktime(&built);
}

static bool furi_hal_rtc_nvs_read_str_or_blob(
    nvs_handle_t nvs,
    const char* key,
    char* out,
    size_t out_len) {
    if(!out || out_len == 0) return false;
    out[0] = '\0';
    size_t len = out_len;
    if(nvs_get_str(nvs, key, out, &len) == ESP_OK) {
        out[out_len - 1] = '\0';
        return out[0] != '\0';
    }
    len = out_len - 1;
    if(nvs_get_blob(nvs, key, out, &len) == ESP_OK && len > 0) {
        out[len] = '\0';
        while(len > 0 && (out[len - 1] == '\0' || out[len - 1] == '\r' ||
                          out[len - 1] == '\n' || out[len - 1] == ' ')) {
            out[--len] = '\0';
        }
        return out[0] != '\0';
    }
    return false;
}

static bool s_dst_enabled = false;

void furi_hal_rtc_set_dst(bool enabled) {
    s_dst_enabled = enabled;
}

bool furi_hal_rtc_apply_timezone_str(const char* tz_raw) {
    if(!tz_raw || tz_raw[0] == '\0') return false;

    const char* p = tz_raw;
    if((p[0] == 'G' || p[0] == 'g') && (p[1] == 'M' || p[1] == 'm') &&
       (p[2] == 'T' || p[2] == 't')) {
        p += 3;
    } else if(
        (p[0] == 'U' || p[0] == 'u') && (p[1] == 'T' || p[1] == 't') &&
        (p[2] == 'C' || p[2] == 'c')) {
        p += 3;
    }

    if(*p == '+' || *p == '-') {
        int dir = (*p == '+') ? 1 : -1;
        p++;
        int hrs = 0;
        int mins = 0;
        if(sscanf(p, "%d:%d", &hrs, &mins) >= 1 && hrs >= 0 && hrs <= 14 && mins >= 0 &&
           mins < 60) {
            int total_mins = dir * (hrs * 60 + mins) + (s_dst_enabled ? 60 : 0);
            char posix_sign = (total_mins >= 0) ? '-' : '+';
            int abs_mins = (total_mins >= 0) ? total_mins : -total_mins;
            int out_h = abs_mins / 60;
            int out_m = abs_mins % 60;
            char posix_tz[24];
            if(out_m > 0) {
                snprintf(posix_tz, sizeof(posix_tz), "UTC%c%d:%02d", posix_sign, out_h, out_m);
            } else {
                snprintf(posix_tz, sizeof(posix_tz), "UTC%c%d", posix_sign, out_h);
            }
            setenv("TZ", posix_tz, 1);
            tzset();
            return true;
        }
        return false;
    }

    setenv("TZ", tz_raw, 1);
    tzset();
    return true;
}

void furi_hal_rtc_apply_uiflow_timezone(void) {
    bool applied = false;
    nvs_handle_t nvs;
    if(nvs_open("uiflow", NVS_READONLY, &nvs) == ESP_OK) {
        char tz_raw[32];
        bool ok = furi_hal_rtc_nvs_read_str_or_blob(nvs, "tz", tz_raw, sizeof(tz_raw));
        nvs_close(nvs);
        if(ok) {
            applied = furi_hal_rtc_apply_timezone_str(tz_raw);
        }
    }
    if(!applied) {
        setenv("TZ", s_dst_enabled ? "UTC-1" : "UTC0", 1);
        tzset();
    }
}

static void furi_hal_rtc_load_locale_fmt(void) {
    nvs_handle_t nvs;
    if(nvs_open(FURI_HAL_RTC_NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) return;
    uint16_t val = 0;
    if(nvs_get_u16(nvs, "locale_fmt", &val) == ESP_OK) {
        uint8_t tf = (uint8_t)(val & 0xFF);
        uint8_t df = (uint8_t)((val >> 8) & 0xFF);
        if(tf <= FuriHalRtcLocaleTimeFormat12h) {
            furi_hal_rtc.locale_timeformat = (FuriHalRtcLocaleTimeFormat)tf;
        }
        if(df <= FuriHalRtcLocaleDateFormatYMD) {
            furi_hal_rtc.locale_dateformat = (FuriHalRtcLocaleDateFormat)df;
        }
    }
    nvs_close(nvs);
}

static void furi_hal_rtc_save_locale_fmt(void) {
    nvs_handle_t nvs;
    if(nvs_open(FURI_HAL_RTC_NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) return;
    uint16_t val = ((uint16_t)furi_hal_rtc.locale_timeformat & 0xFFu) |
                   (((uint16_t)furi_hal_rtc.locale_dateformat & 0xFFu) << 8);
    if(nvs_set_u16(nvs, "locale_fmt", val) == ESP_OK) {
        nvs_commit(nvs);
    }
    nvs_close(nvs);
}

void furi_hal_rtc_init(void) {
    const time_t built = furi_hal_rtc_build_time();
    furi_hal_rtc_apply_uiflow_timezone();
    furi_hal_rtc_load_locale_fmt();
    int64_t offset = built > 0 ? (int64_t)built - (int64_t)time(NULL) : 0;
    uint32_t restored = 0;

    if(furi_hal_rtc_retained_magic == FURI_HAL_RTC_RETAINED_MAGIC) {
        /* Warm reset: RTC slow memory still holds the live offset. */
        offset = furi_hal_rtc_retained_offset;
        restored = (uint32_t)((int64_t)time(NULL) + offset);
    } else {
        uint32_t saved = 0;
        if(furi_hal_rtc_load_saved(&saved) && (int64_t)saved > (int64_t)built) {
            /* Powered off later than this image was built. Starting from the
             * last known minute beats starting from the build date. */
            offset = (int64_t)saved - (int64_t)time(NULL);
            restored = saved;
        }
    }

    furi_hal_rtc_offset_write(offset);

    /* Seed the throttle so a clock that did not actually move is not written
     * back just for having been read. */
    furi_hal_rtc_saved_epoch = restored;
    furi_hal_rtc_saved_us = esp_timer_get_time();
}

void furi_hal_rtc_prepare_for_shutdown(void) {
}

void furi_hal_rtc_sync_shadow(void) {
}

void furi_hal_rtc_reset_registers(void) {
    furi_hal_rtc.flags = 0;
    furi_hal_rtc.fault_data = 0;
    furi_hal_rtc.pin_fails = 0;
    furi_hal_rtc.pin_value = 0;
    furi_hal_rtc.boot_mode = FuriHalRtcBootModeNormal;
}

void furi_hal_rtc_set_log_level(uint8_t level) {
    furi_hal_rtc.log_level = level;
}

uint8_t furi_hal_rtc_get_log_level(void) {
    return furi_hal_rtc.log_level;
}

void furi_hal_rtc_set_log_device(FuriHalRtcLogDevice device) {
    furi_hal_rtc.log_device = device;
}

FuriHalRtcLogDevice furi_hal_rtc_get_log_device(void) {
    return furi_hal_rtc.log_device;
}

void furi_hal_rtc_set_log_baud_rate(FuriHalRtcLogBaudRate baud_rate) {
    furi_hal_rtc.log_baud_rate = baud_rate;
}

FuriHalRtcLogBaudRate furi_hal_rtc_get_log_baud_rate(void) {
    return furi_hal_rtc.log_baud_rate;
}

void furi_hal_rtc_set_fault_data(uint32_t value) {
    furi_hal_rtc.fault_data = value;
}

uint32_t furi_hal_rtc_get_fault_data(void) {
    return furi_hal_rtc.fault_data;
}

void furi_hal_rtc_set_pin_fails(uint32_t value) {
    furi_hal_rtc.pin_fails = value;
}

uint32_t furi_hal_rtc_get_pin_fails(void) {
    return furi_hal_rtc.pin_fails;
}

void furi_hal_rtc_set_pin_value(uint32_t value) {
    furi_hal_rtc.pin_value = value;
}

uint32_t furi_hal_rtc_get_pin_value(void) {
    return furi_hal_rtc.pin_value;
}

bool furi_hal_rtc_is_flag_set(FuriHalRtcFlag flag) {
    return (furi_hal_rtc.flags & flag) != 0;
}

void furi_hal_rtc_set_flag(FuriHalRtcFlag flag) {
    furi_hal_rtc.flags |= flag;
}

void furi_hal_rtc_reset_flag(FuriHalRtcFlag flag) {
    furi_hal_rtc.flags &= ~flag;
}

FuriHalRtcBootMode furi_hal_rtc_get_boot_mode(void) {
    return furi_hal_rtc.boot_mode;
}

void furi_hal_rtc_set_boot_mode(FuriHalRtcBootMode mode) {
    furi_hal_rtc.boot_mode = mode;
}

FuriHalRtcHeapTrackMode furi_hal_rtc_get_heap_track_mode(void) {
    return furi_hal_rtc.heap_track_mode;
}

void furi_hal_rtc_set_heap_track_mode(FuriHalRtcHeapTrackMode mode) {
    furi_hal_rtc.heap_track_mode = mode;
}

void furi_hal_rtc_get_datetime(DateTime* datetime) {
    if(!datetime) {
        return;
    }

    time_t now = furi_hal_rtc_now();
    struct tm now_tm = {0};
    localtime_r(&now, &now_tm);

    datetime->hour = now_tm.tm_hour;
    datetime->minute = now_tm.tm_min;
    datetime->second = now_tm.tm_sec;
    datetime->day = now_tm.tm_mday;
    datetime->month = now_tm.tm_mon + 1;
    datetime->year = now_tm.tm_year + 1900;
    datetime->weekday = ((now_tm.tm_wday + 6) % 7) + 1;
}

void furi_hal_rtc_set_datetime(DateTime* datetime) {
    if(!datetime) {
        return;
    }

    struct tm desired = {
        .tm_sec = datetime->second,
        .tm_min = datetime->minute,
        .tm_hour = datetime->hour,
        .tm_mday = datetime->day,
        .tm_mon = datetime->month - 1,
        .tm_year = datetime->year - 1900,
        .tm_isdst = -1,
    };

    const time_t target = mktime(&desired);
    if(target != (time_t)-1) {
        furi_hal_rtc_offset_write((int64_t)target - (int64_t)time(NULL));
        furi_hal_rtc_store_throttled();
    }
}

void furi_hal_rtc_set_timestamp(uint32_t timestamp) {
    furi_hal_rtc_offset_write((int64_t)timestamp - (int64_t)time(NULL));
    furi_hal_rtc_store_throttled();
}

uint32_t furi_hal_rtc_get_timestamp(void) {
    return (uint32_t)furi_hal_rtc_now();
}

FuriHalRtcLocaleTimeFormat furi_hal_rtc_get_locale_timeformat(void) {
    return furi_hal_rtc.locale_timeformat;
}

void furi_hal_rtc_set_locale_timeformat(FuriHalRtcLocaleTimeFormat format) {
    if(furi_hal_rtc.locale_timeformat != format) {
        furi_hal_rtc.locale_timeformat = format;
        furi_hal_rtc_save_locale_fmt();
    }
}

FuriHalRtcLocaleDateFormat furi_hal_rtc_get_locale_dateformat(void) {
    return furi_hal_rtc.locale_dateformat;
}

void furi_hal_rtc_set_locale_dateformat(FuriHalRtcLocaleDateFormat format) {
    if(furi_hal_rtc.locale_dateformat != format) {
        furi_hal_rtc.locale_dateformat = format;
        furi_hal_rtc_save_locale_fmt();
    }
}

FuriHalRtcLocaleUnits furi_hal_rtc_get_locale_units(void) {
    return furi_hal_rtc.locale_units;
}

void furi_hal_rtc_set_locale_units(FuriHalRtcLocaleUnits format) {
    furi_hal_rtc.locale_units = format;
}

bool furi_hal_rtc_get_uiflow_wifi(char* ssid, size_t ssid_len, char* pswd, size_t pswd_len) {
    nvs_handle_t nvs;
    if(nvs_open("uiflow", NVS_READONLY, &nvs) != ESP_OK) return false;
    bool ok = furi_hal_rtc_nvs_read_str_or_blob(nvs, "ssid0", ssid, ssid_len);
    if(ok && pswd && pswd_len > 0) {
        furi_hal_rtc_nvs_read_str_or_blob(nvs, "pswd0", pswd, pswd_len);
    }
    nvs_close(nvs);
    return ok;
}

bool furi_hal_rtc_get_uiflow_ntp(char* server, size_t server_len) {
    nvs_handle_t nvs;
    if(nvs_open("uiflow", NVS_READONLY, &nvs) != ESP_OK) return false;
    bool ok = furi_hal_rtc_nvs_read_str_or_blob(nvs, "ntp", server, server_len) ||
              furi_hal_rtc_nvs_read_str_or_blob(nvs, "ntp_server", server, server_len) ||
              furi_hal_rtc_nvs_read_str_or_blob(nvs, "server", server, server_len);
    nvs_close(nvs);
    return ok;
}

static volatile bool s_boot_sync_active = false;
static volatile bool s_boot_sync_cancelled = false;

void furi_hal_rtc_boot_sync_set_active(bool active) {
    if(active) s_boot_sync_cancelled = false;
    s_boot_sync_active = active;
}

bool furi_hal_rtc_boot_sync_is_cancelled(void) {
    return s_boot_sync_cancelled;
}

void furi_hal_rtc_boot_sync_abort(void) {
    s_boot_sync_cancelled = true;
    for(int i = 0; i < 150 && s_boot_sync_active; i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
