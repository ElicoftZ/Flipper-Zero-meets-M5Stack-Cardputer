#include "wardriving_i.h"

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_light.h>
#include <furi_hal_rtc.h>
#include <dolphin/dolphin.h>
#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <input/input.h>
#include <storage/storage.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#define TAG "Wardriving"

_Static_assert(sizeof(WardrivingApp) == 840, "TEMP size probe");

/* The radios themselves live in wardriving_radio_wifi.c,
 * wardriving_radio_ble.c and wardriving_radio_subghz.c. This file only
 * owns the UI, the CSV logs, the worker loop and the session policy. */

static const char* wd_mode_name(uint8_t mode) {
    switch(mode) {
    case WdModeWifi:
        return "WiFi";
    case WdModeBle:
        return "BLE";
    case WdModeSubGhz:
        return "Sub";
    default:
        return "All";
    }
}

/* ------------------------------------------------------------------ */
/* shared helpers                                                      */
/* ------------------------------------------------------------------ */

static void wd_stamp(DateTime* dt) {
    if(dt->year < 2000 || dt->year > 2099) dt->year = 2000;
    if(dt->month < 1 || dt->month > 12) dt->month = 1;
    if(dt->day < 1 || dt->day > 31) dt->day = 1;
    if(dt->hour > 23) dt->hour = 0;
    if(dt->minute > 59) dt->minute = 0;
    if(dt->second > 59) dt->second = 0;
}

void wd_time(char* buf, size_t len) {
    DateTime dt;
    furi_hal_rtc_get_datetime(&dt);
    wd_stamp(&dt);
    snprintf(
        buf,
        len,
        "%04u-%02u-%02u %02u:%02u:%02u",
        (unsigned)dt.year,
        (unsigned)dt.month,
        (unsigned)dt.day,
        (unsigned)dt.hour,
        (unsigned)dt.minute,
        (unsigned)dt.second);
}

void wd_mac_str(char* out, const uint8_t* mac) {
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

/* The receiver flags a fix as valid as soon as a GGA sentence carries a fix
 * quality, but only RMC has coordinates: until it arrives the position is 0/0,
 * which is not a place anyone recorded from. */
bool wd_gps_fix(FuriHalGpsFix* fix) {
    if(!furi_hal_gps_get_fix(fix)) return false;
    return fix->latitude != 0.0 || fix->longitude != 0.0;
}

/* Integer fixed point rather than %f: exact rounding of the last decimal
 * without depending on the nano float formatter. */
void wd_fmt_coord(char* out, size_t len, double deg) {
    /* Micro-degrees: +-180.000000 fits in int32 with room to spare. */
    int32_t micro = (int32_t)(deg * 1000000.0 + (deg >= 0.0 ? 0.5 : -0.5));
    const bool neg = micro < 0;
    if(neg) micro = -micro;
    snprintf(
        out,
        len,
        "%s%ld.%06ld",
        neg ? "-" : "",
        (long)(micro / 1000000),
        (long)(micro % 1000000));
}

void wd_fmt_alt(char* out, size_t len, float altitude_m) {
    int32_t decimeters = (int32_t)(altitude_m * 10.0f + (altitude_m >= 0.0f ? 0.5f : -0.5f));
    const bool neg = decimeters < 0;
    if(neg) decimeters = -decimeters;
    snprintf(
        out,
        len,
        "%s%ld.%01ld",
        neg ? "-" : "",
        (long)(decimeters / 10),
        (long)(decimeters % 10));
}

void wd_set_error(WardrivingApp* app, const char* fmt, ...) {
    char text[32];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    uint32_t until = furi_get_tick() + 3000;
    with_view_model(
        app->view,
        WardrivingModel * m,
        {
            snprintf(m->error, sizeof(m->error), "%s", text);
            m->error_until = until;
        },
        true);
}

/* A radio module may have set a specific reason (WiFi OOM, RAM low, ...)
 * right before returning false. Keep that line instead of overwriting it with
 * the generic session error. */
static void wd_set_error_fallback(WardrivingApp* app, const char* text) {
    bool have;
    uint32_t now = furi_get_tick();
    with_view_model(
        app->view,
        WardrivingModel * m,
        { have = (m->error[0] != 0) && m->error_until && now < m->error_until; },
        false);
    if(!have) wd_set_error(app, "%s", text);
}

void wd_csv_wifi(WardrivingApp* app, const char* line) {
    furi_mutex_acquire(app->csv_lock, FuriWaitForever);
    if(app->csv_wifi) storage_file_write(app->csv_wifi, line, strlen(line));
    furi_mutex_release(app->csv_lock);
}

void wd_csv_sg(WardrivingApp* app, const char* line) {
    furi_mutex_acquire(app->csv_lock, FuriWaitForever);
    if(app->csv_sg) storage_file_write(app->csv_sg, line, strlen(line));
    furi_mutex_release(app->csv_lock);
}

static bool wd_open_csv(WardrivingApp* app, bool with_sg) {
    storage_common_mkdir(app->storage, WD_DIR);

    DateTime dt;
    furi_hal_rtc_get_datetime(&dt);
    wd_stamp(&dt);
    char base[40];
    snprintf(
        base,
        sizeof(base),
        "wr_%04u%02u%02u_%02u%02u%02u",
        (unsigned)dt.year,
        (unsigned)dt.month,
        (unsigned)dt.day,
        (unsigned)dt.hour,
        (unsigned)dt.minute,
        (unsigned)dt.second);

    char path[80];
    snprintf(path, sizeof(path), WD_DIR "/%s.csv", base);
    File* wifi = storage_file_alloc(app->storage);
    if(!wifi) return false;
    if(!storage_file_open(wifi, path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        storage_file_free(wifi);
        return false;
    }
    const char* hdr =
        "WigleWifi-1.6,appRelease=Wardriving-1.0,model=CardputerADV,release=1.0,"
        "device=Cardputer,display=240x135,board=ESP32S3,brand=M5Stack\n"
        "MAC,SSID,AuthMode,FirstSeen,Channel,RSSI,CurrentLatitude,CurrentLongitude,"
        "AltitudeMeters,AccuracyMeters,Type\n";
    storage_file_write(wifi, hdr, strlen(hdr));

    File* sg = NULL;
    if(with_sg) {
        char spath[80];
        snprintf(spath, sizeof(spath), WD_DIR "/%s_sg.csv", base);
        sg = storage_file_alloc(app->storage);
        if(sg && storage_file_open(sg, spath, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
            const char* shdr = "timestamp,freq_hz,rssi,latitude,longitude\n";
            storage_file_write(sg, shdr, strlen(shdr));
        } else {
            if(sg) storage_file_free(sg);
            sg = NULL;
        }
    }

    app->csv_wifi = wifi;
    app->csv_sg = sg;
    snprintf(app->file_label, sizeof(app->file_label), "%s.csv", base);
    app->sd_ok = true;
    return true;
}

static void wd_close_csv(WardrivingApp* app) {
    furi_mutex_acquire(app->csv_lock, FuriWaitForever);
    if(app->csv_wifi) {
        storage_file_sync(app->csv_wifi);
        storage_file_close(app->csv_wifi);
        storage_file_free(app->csv_wifi);
        app->csv_wifi = NULL;
    }
    if(app->csv_sg) {
        storage_file_sync(app->csv_sg);
        storage_file_close(app->csv_sg);
        storage_file_free(app->csv_sg);
        app->csv_sg = NULL;
    }
    furi_mutex_release(app->csv_lock);
}

static void wd_flush(WardrivingApp* app) {
    furi_mutex_acquire(app->csv_lock, FuriWaitForever);
    if(app->csv_wifi) storage_file_sync(app->csv_wifi);
    if(app->csv_sg) storage_file_sync(app->csv_sg);
    furi_mutex_release(app->csv_lock);
}

/* ------------------------------------------------------------------ */
/* session                                                             */
/* ------------------------------------------------------------------ */

/* Status LED: one fixed color per radio while recording, dark otherwise.
 * Writing the WS2812 directly (like power.c on sleep) instead of sending
 * notification color sequences, because those are gated on the user's
 * Status LED setting and default off. */
static void wd_led_update(WardrivingApp* app) {
    uint8_t state = 0;
    if(app->recording) {
        if(app->active_mask & WD_RADIO_WIFI) {
            state = 1;
        } else if(app->active_mask & WD_RADIO_BLE) {
            state = 2;
        } else if(app->active_mask & WD_RADIO_SG) {
            state = 3;
        }
    }
    if(app->led_state == state) return;
    app->led_state = state;
    switch(state) {
    case 1:
        furi_hal_light_set_rgb_all(0, 0, 96); /* Wi-Fi: blue */
        break;
    case 2:
        furi_hal_light_set_rgb_all(96, 0, 96); /* BLE: magenta */
        break;
    case 3:
        furi_hal_light_set_rgb_all(0, 96, 0); /* Sub-GHz: green */
        break;
    default:
        furi_hal_light_set_rgb_all(0, 0, 0);
        break;
    }
}

static void wd_session_stop(WardrivingApp* app) {
    /* Order matters: BLE first (it may hand the shared radio back), then
     * Sub-GHz, then Wi-Fi last because its stop restores Bluetooth with the
     * heap budget only Wi-Fi teardown can give back. */
    wd_radio_ble_stop(app);
    wd_radio_sg_stop(app);
    wd_radio_wifi_stop(app);
    app->recording = false;
    app->active_mask = 0;
    app->deed_awarded = 0; /* a new session can earn again */
    wd_led_update(app);
    /* The receiver belongs to the session, not to the radio slices, so rows
     * from all three radios are logged against the same position. */
    furi_hal_gps_deinit();
}

/* The receiver is fitted either on the Cap LoRa (ATGM336H on G15/G13) or on the
 * Grove port (a UART GNSS unit on GPIO2/GPIO1). The receiver belongs to no
 * radio slice, so it starts unconditionally: with nothing wired, init fails
 * cleanly after a one-second probe and the rows just have no position. */
static void wd_gps_start(void) {
    furi_hal_gps_init();
}

/* All mode rotates Wi-Fi -> BLE -> Sub-GHz. The three never run together:
 * the 2.4 GHz stacks cannot coexist and internal RAM is tight, so a slice
 * boundary shuts one radio down completely before the next comes up. */
static const uint8_t wd_slice_radios[] = {WD_RADIO_WIFI, WD_RADIO_BLE, WD_RADIO_SG};

static void wd_radio_stop_mask(WardrivingApp* app, uint8_t r) {
    if(r & WD_RADIO_BLE) wd_radio_ble_stop(app);
    if(r & WD_RADIO_SG) wd_radio_sg_stop(app);
    /* Wi-Fi last: its stop restores Bluetooth with the memory its teardown
     * just gave back. */
    if(r & WD_RADIO_WIFI) wd_radio_wifi_stop(app);
}

/* Dolphin XP: one deed per radio that actually came up in this session. The
 * deed's daily limit in dolphin_deed.c caps the rest, and awarding per hit
 * would fire a queue message for every AP of a scan. */
static void wd_award_xp(WardrivingApp* app, uint8_t r) {
    if(app->deed_awarded & r) return;
    app->deed_awarded |= r;
    if(r & WD_RADIO_WIFI) {
        dolphin_deed(DolphinDeedWifiScan);
    } else if(r & WD_RADIO_BLE) {
        dolphin_deed(DolphinDeedBleScan);
    } else if(r & WD_RADIO_SG) {
        dolphin_deed(DolphinDeedSubGhzReceiverInfo);
    }
}

/* Brings up exactly one radio. Never aborts a session: a radio that is
 * absent or fails to start just reports why and leaves the mask alone. */
static bool wd_radio_start_one(WardrivingApp* app, uint8_t r) {
    bool ok;
    switch(r) {
    case WD_RADIO_WIFI:
        ok = wd_radio_wifi_start(app);
        break;
    case WD_RADIO_BLE:
        ok = wd_radio_ble_start(app);
        break;
    case WD_RADIO_SG:
        ok = wd_radio_sg_present() && wd_radio_sg_start(app);
        break;
    default:
        ok = false;
        break;
    }
    if(ok) wd_award_xp(app, r);
    return ok;
}

/* One-shot modes: WiFi = Wi-Fi, BLE = BLE, Sub = Sub-GHz. */
static void wd_session_start(WardrivingApp* app) {
    /* A retry while the previous session is still winding down must start
     * from a clean state; every module stop is idempotent. */
    wd_session_stop(app);
    app->slice_req = false;

    app->avail_mask = 0;
    if(wd_radio_wifi_present()) app->avail_mask |= WD_RADIO_WIFI;
    if(wd_radio_ble_present()) app->avail_mask |= WD_RADIO_BLE;
    if(wd_radio_sg_present()) app->avail_mask |= WD_RADIO_SG;

    uint8_t want = (app->mode == WdModeSubGhz) ? WD_RADIO_SG :
                   (app->mode == WdModeBle)    ? WD_RADIO_BLE :
                                                 WD_RADIO_WIFI;

    if(!(app->avail_mask & want)) {
        wd_set_error(
            app, want == WD_RADIO_SG ? "Sub-GHz radio absent" : "radio unavailable");
        return;
    }

    if(!wd_open_csv(app, want == WD_RADIO_SG)) {
        wd_set_error(app, "SD write failed");
        return;
    }

    app->active_mask = wd_radio_start_one(app, want) ? want : 0;
    if(app->active_mask == 0) {
        wd_session_stop(app);
        wd_close_csv(app);
        wd_set_error_fallback(app, "radio start failed");
        return;
    }

    app->recording = true;
    app->slice_idx = 0;
    app->slice_tick = furi_get_tick();
    /* After the first radio is up: Wi-Fi gates its bring-up on free internal
     * heap, and the receiver's ~4 KB must not be what tips it under. A start
     * that fails just leaves the rows without a position. */
    wd_gps_start();
}

/* All mode: exactly one radio runs at a time and the radio is handed over
 * every WD_SLICE_MS. The first slice is brought up synchronously (the screen
 * shows `starting...` meanwhile); later ones only set a request so a handover
 * never stalls the worker's UI updates. */
static void wd_all_start(WardrivingApp* app) {
    wd_session_stop(app);
    app->slice_req = false;

    app->avail_mask = 0;
    if(wd_radio_wifi_present()) app->avail_mask |= WD_RADIO_WIFI;
    if(wd_radio_ble_present()) app->avail_mask |= WD_RADIO_BLE;
    if(wd_radio_sg_present()) app->avail_mask |= WD_RADIO_SG;

    /* The Sub-GHz side log is opened up front so any Sub slice can write. */
    if(!wd_open_csv(app, true)) {
        wd_set_error(app, "SD write failed");
        return;
    }

    app->slice_idx = 0;
    app->active_mask = 0;
    const uint32_t n = sizeof(wd_slice_radios);
    for(uint32_t i = 0; i < n; i++) {
        uint8_t r = wd_slice_radios[i];
        app->slice_idx = i;
        if((app->avail_mask & r) && wd_radio_start_one(app, r)) {
            app->active_mask = r;
            break;
        }
    }
    if(!app->active_mask) {
        wd_session_stop(app);
        wd_close_csv(app);
        wd_set_error_fallback(app, "no radio available");
        return;
    }

    app->recording = true;
    app->slice_tick = furi_get_tick();
    wd_gps_start(); /* same heap-gate ordering as wd_session_start */
}

/* Moves All mode to the next radio. Worker context only. */
static void wd_slice_advance(WardrivingApp* app) {
    wd_radio_stop_mask(app, app->active_mask);
    app->active_mask = 0;

    const uint32_t n = sizeof(wd_slice_radios);
    for(uint32_t step = 1; step <= n; step++) {
        uint32_t idx = (app->slice_idx + step) % n;
        uint8_t r = wd_slice_radios[idx];
        if(!(app->avail_mask & r)) continue;
        app->slice_idx = idx;
        app->slice_tick = furi_get_tick();
        if(wd_radio_start_one(app, r)) {
            app->active_mask = r;
            return;
        }
        /* Failed or absent: report and keep rotating rather than dying. */
        wd_set_error_fallback(app, r == WD_RADIO_SG ? "Sub-GHz absent" : "radio start failed");
    }

    wd_session_stop(app);
    wd_close_csv(app);
    wd_set_error_fallback(app, "no radio available");
}

/* ------------------------------------------------------------------ */
/* worker                                                              */
/* ------------------------------------------------------------------ */

static int32_t wd_worker(void* context) {
    WardrivingApp* app = context;
    uint32_t last_ui = 0;
    uint32_t last_flush = 0;
    uint32_t ui_wifi = 0, ui_ble = 0, ui_sg = 0, ui_freq = 0;
    int ui_rssi = 0;
    bool ui_rec = false, ui_err = false;
    uint8_t ui_mode = 0xFF, ui_active = 0xFF, ui_avail = 0xFF;
    uint8_t ui_gps_sats = 0xFF;
    bool ui_gps_fix = false;

    while(!app->stop) {
        uint32_t now = furi_get_tick();

        if(app->start_req) {
            app->start_req = false;
            app->recording = false;
            if(app->mode == WdModeAll) {
                wd_all_start(app);
            } else {
                wd_session_start(app);
            }
            last_flush = now;
        }

        if(app->stop_req) {
            app->stop_req = false;
            wd_session_stop(app);
            wd_close_csv(app);
        }

        /* All mode: hand the radio over to the next one each slice. Stop is
         * checked first so a user BACK is never delayed by a handover. */
        if(app->recording && app->slice_req && !app->stop && !app->stop_req) {
            app->slice_req = false;
            if(app->mode == WdModeAll) {
                wd_slice_advance(app);
                now = furi_get_tick();
            } else {
                /* Mode changed away from All mid-session: plain one-radio
                 * session for the new mode. */
                wd_session_start(app);
                now = furi_get_tick();
            }
        }

        if(app->recording && app->mode == WdModeAll && app->active_mask &&
           (now - app->slice_tick) >= WD_SLICE_MS) {
            app->slice_req = true;
        }

        if(app->recording) {
            wd_radio_wifi_tick(app, now);
            wd_radio_ble_tick(app, now);
            wd_radio_sg_tick(app, now);
            if(last_flush == 0 || (now - last_flush) >= WD_CSV_FLUSH_MS) {
                wd_flush(app);
                last_flush = now ? now : 1;
            }
        } else {
            last_flush = 0;
        }

        if(last_ui == 0 || (now - last_ui) >= WD_UI_INTERVAL_MS) {
            last_ui = now ? now : 1;
            wd_led_update(app); /* cheap: only writes when the radio changes */
            bool err_before = ui_err;
            FuriHalGpsFix gps;
            const bool gps_fix = wd_gps_fix(&gps);
            const uint8_t gps_sats = gps_fix ? gps.satellites : 0;
            bool changed = (ui_wifi != app->wifi_count) || (ui_ble != app->ble_count) ||
                           (ui_sg != app->sg_count) || (ui_freq != app->sg_freq) ||
                           (ui_rssi != app->sg_rssi) || (ui_rec != app->recording) ||
                           (ui_mode != app->mode) || (ui_active != app->active_mask) ||
                           (ui_avail != app->avail_mask) || (ui_gps_fix != gps_fix) ||
                           (ui_gps_sats != gps_sats);
            if(changed) {
                ui_wifi = app->wifi_count;
                ui_ble = app->ble_count;
                ui_sg = app->sg_count;
                ui_freq = app->sg_freq;
                ui_rssi = app->sg_rssi;
                ui_rec = app->recording;
                ui_mode = app->mode;
                ui_active = app->active_mask;
                ui_avail = app->avail_mask;
                ui_gps_fix = gps_fix;
                ui_gps_sats = gps_sats;
            }
            bool errActive;
            with_view_model(
                app->view,
                WardrivingModel * m,
                {
                    m->wifi_count = ui_wifi;
                    m->ble_count = ui_ble;
                    m->sg_count = ui_sg;
                    m->sg_freq = ui_freq;
                    m->sg_rssi = ui_rssi;
                    m->recording = ui_rec;
                    m->mode = ui_mode;
                    m->active_mask = ui_active;
                    m->avail_mask = ui_avail;
                    m->gps_fix = ui_gps_fix;
                    m->gps_sats = ui_gps_sats;
                    m->sd_ok = true;
                    if(m->error[0] && m->error_until && now >= m->error_until) {
                        m->error[0] = 0;
                        m->error_until = 0;
                    }
                    errActive = (m->error[0] != 0);
                },
                changed || (err_before != errActive));
            ui_err = errActive;
        }

        furi_delay_ms(20);
    }

    wd_session_stop(app);
    wd_close_csv(app);
    return 0;
}

/* ------------------------------------------------------------------ */
/* view                                                                */
/* ------------------------------------------------------------------ */

static void wd_draw(Canvas* canvas, void* model) {
    WardrivingModel* m = model;
    char line[40];

    canvas_clear(canvas);
    canvas_set_font(canvas, FontSecondary);

    canvas_draw_str(canvas, 1, 9, "WARDRIVING");
    if(m->recording && m->mode == WdModeAll) {
        /* All mode shows which radio owns this slice. */
        const char* cur = (m->active_mask & WD_RADIO_SG) ? "SUB" :
                          (m->active_mask & WD_RADIO_BLE) ? "BLE" :
                          (m->active_mask & WD_RADIO_WIFI) ? "WIFI" :
                                                            "..";
        snprintf(line, sizeof(line), "ALL %s REC", cur);
    } else {
        snprintf(line, sizeof(line), "%s%s", wd_mode_name(m->mode), m->recording ? " REC" : "");
    }
    canvas_draw_str_aligned(canvas, 127, 9, AlignRight, AlignBottom, line);
    canvas_draw_line(canvas, 0, 11, 127, 11);

    /* Row 2 and 3 describe the one radio that owns this session: the
     * counters of the other radios are never shown while recording. */
    if(!m->recording) {
        snprintf(line, sizeof(line), "OK to start recording");
        canvas_draw_str(canvas, 1, 23, line);
        snprintf(line, sizeof(line), "one radio at a time");
        canvas_draw_str(canvas, 1, 34, line);
    } else if(m->active_mask & WD_RADIO_SG) {
        snprintf(line, sizeof(line), "SUB-GHZ  %lu hits", (unsigned long)m->sg_count);
        canvas_draw_str(canvas, 1, 23, line);
        if(m->sg_freq) {
            snprintf(
                line,
                sizeof(line),
                "%lu.%03lu MHz  %d dBm",
                (unsigned long)(m->sg_freq / 1000000),
                (unsigned long)((m->sg_freq % 1000000) / 1000),
                m->sg_rssi);
        } else {
            snprintf(line, sizeof(line), "listening 315/433/868/915");
        }
        canvas_draw_str(canvas, 1, 34, line);
    } else if(m->active_mask & WD_RADIO_BLE) {
        snprintf(line, sizeof(line), "BLE  %lu devices", (unsigned long)m->ble_count);
        canvas_draw_str(canvas, 1, 23, line);
        snprintf(line, sizeof(line), "scanning 2.4 GHz");
        canvas_draw_str(canvas, 1, 34, line);
    } else if(m->active_mask & WD_RADIO_WIFI) {
        snprintf(line, sizeof(line), "WIFI  %lu APs", (unsigned long)m->wifi_count);
        canvas_draw_str(canvas, 1, 23, line);
        snprintf(line, sizeof(line), "scanning 2.4 GHz");
        canvas_draw_str(canvas, 1, 34, line);
    } else {
        snprintf(line, sizeof(line), "no radio");
        canvas_draw_str(canvas, 1, 23, line);
        snprintf(line, sizeof(line), "starting...");
        canvas_draw_str(canvas, 1, 34, line);
    }

    if(m->error[0]) {
        canvas_draw_str(canvas, 1, 45, m->error);
    } else if(m->file[0]) {
        canvas_draw_str(canvas, 1, 45, m->file);
    } else {
        canvas_draw_str(canvas, 1, 45, "no log yet");
    }

    /* Shares the file/error row: the 128x64 canvas has no sixth line and
     * every row above is full. Dropped for as long as that row's text is too
     * long to sit next to it. */
    char gps[16];
    const char* gps_str = "GPS: no fix";
    if(m->gps_fix) {
        snprintf(gps, sizeof(gps), "GPS: %u sats", (unsigned)m->gps_sats);
        gps_str = gps;
    }
    const char* row = m->error[0] ? m->error : (m->file[0] ? m->file : "no log yet");
    if(canvas_string_width(canvas, row) + 4 + canvas_string_width(canvas, gps_str) <= 126) {
        canvas_draw_str_aligned(canvas, 127, 45, AlignRight, AlignBottom, gps_str);
    }

    if(m->recording) {
        snprintf(line, sizeof(line), "OK stop   BACK exit");
    } else if(m->mode == WdModeAll) {
        snprintf(line, sizeof(line), "OK start  <>/ switches");
    } else {
        snprintf(line, sizeof(line), "OK start  </> mode");
    }
    canvas_draw_str(canvas, 1, 58, line);
}

/* UI thread only flips state and posts requests; the worker does the actual
 * radio bring-up/teardown behind the heap gates. Idempotent: a second press
 * while the worker is busy is a no-op request re-check. */
static void wd_toggle(WardrivingApp* app) {
    if(!app->recording) {
        if(app->start_req) return; /* worker is mid bring-up */
        app->recording = true;
        app->start_req = true;
    } else {
        if(app->stop_req || app->stop) return; /* mid teardown, or exiting */
        app->recording = false;
        app->stop_req = true;
    }
    with_view_model(
        app->view,
        WardrivingModel * m,
        {
            m->recording = app->recording;
            m->mode = app->mode;
        },
        true);
}

static void wd_mode_cycle(WardrivingApp* app, int dir) {
    if(app->recording || app->start_req) return; /* change before starting */
    int mode = (int)app->mode + dir;
    if(mode < 0) mode = WdModeCount - 1;
    if(mode >= WdModeCount) mode = 0;
    app->mode = (uint8_t)mode;
    with_view_model(
        app->view,
        WardrivingModel * m,
        { m->mode = app->mode; },
        true);
}

static bool wd_input(InputEvent* event, void* context) {
    WardrivingApp* app = context;
    if(event->type == InputTypeShort && event->key == InputKeyOk) {
        wd_toggle(app);
        return true;
    }
    if(event->type == InputTypeShort && event->key == InputKeyLeft) {
        wd_mode_cycle(app, -1);
        return true;
    }
    if(event->type == InputTypeShort && event->key == InputKeyRight) {
        wd_mode_cycle(app, 1);
        return true;
    }
    if((event->type == InputTypeShort || event->type == InputTypeLong) &&
       event->key == InputKeyBack) {
        app->recording = false;
        app->stop_req = true; /* worker (or its exit teardown) releases radios */
        app->slice_req = false;
        view_dispatcher_stop(app->dispatcher);
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* app                                                                 */
/* ------------------------------------------------------------------ */

int32_t wardriving_app(void* p) {
    UNUSED(p);

    WardrivingApp* app = malloc(sizeof(WardrivingApp));
    if(!app) return -1;
    memset(app, 0, sizeof(WardrivingApp));
    app->mode = WdModeAll;
    app->csv_lock = furi_mutex_alloc(FuriMutexTypeNormal);
    app->storage = furi_record_open(RECORD_STORAGE);
    app->gui = furi_record_open(RECORD_GUI);

    app->view = view_alloc();
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(WardrivingModel));
    view_set_context(app->view, app);
    view_set_draw_callback(app->view, wd_draw);
    view_set_input_callback(app->view, wd_input);

    app->dispatcher = view_dispatcher_alloc();
    view_dispatcher_attach_to_gui(app->dispatcher, app->gui, ViewDispatcherTypeFullscreen);
    view_dispatcher_add_view(app->dispatcher, 0, app->view);
    view_dispatcher_switch_to_view(app->dispatcher, 0);

    with_view_model(
        app->view,
        WardrivingModel * m,
        {
            memset(m, 0, sizeof(WardrivingModel));
            m->sd_ok = true;
            m->mode = app->mode;
        },
        true);

    app->worker = furi_thread_alloc();
    furi_thread_set_name(app->worker, "Wardriving");
    /* 12 KB: this worker drives esp_wifi_init/scan plus SubGHz, and the
     * port's WiFi worker uses a 16 KB task stack for the same calls. */
    furi_thread_set_stack_size(app->worker, 12 * 1024);
    furi_thread_set_callback(app->worker, wd_worker);
    furi_thread_set_context(app->worker, app);
    furi_thread_start(app->worker);

    view_dispatcher_run(app->dispatcher);

    app->stop = true;
    furi_thread_join(app->worker);
    furi_thread_free(app->worker);

    wd_session_stop(app);
    wd_close_csv(app);

    view_dispatcher_remove_view(app->dispatcher, 0);
    view_free(app->view);
    view_dispatcher_free(app->dispatcher);
    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_STORAGE);
    furi_mutex_free(app->csv_lock);
    free(app);
    return 0;
}
