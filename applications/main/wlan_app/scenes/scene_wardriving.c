#include "../wlan_app.h"
#include "../wlan_wardrive.h"

#include <stdio.h>
#include <string.h>

typedef enum {
    WardriveStateStart = 0,
    WardriveStateRunning,
    WardriveStateStopped,
    WardriveStateError,
} WardriveState;

static void wd_scene_set_state(WlanApp* app, WardriveState state) {
    scene_manager_set_scene_state(app->scene_manager, WlanAppSceneWardriving, state);
}

/* 4 decimals is ~11 m: enough to see where on the drive the row came from and
 * short enough to share the line with the satellite count text. */
static void wd_scene_coord(char* out, size_t cap, double deg) {
    int32_t value = (int32_t)(deg * 10000.0 + (deg >= 0.0 ? 0.5 : -0.5));
    const bool neg = value < 0;
    if(neg) value = -value;
    snprintf(
        out,
        cap,
        "%s%ld.%04ld",
        neg ? "-" : "",
        (long)(value / 10000),
        (long)(value % 10000));
}

static void wd_scene_publish(WlanApp* app, WardriveState state) {
    WlanWardriveStatus status;
    wlan_wardrive_get_status(app->wardrive, &status);

    const char* state_text = (state == WardriveStateError) ? "ERR" :
                             (state == WardriveStateStopped) ? "STOP" :
                                                              "REC";

    char aps[24];
    snprintf(
        aps,
        sizeof(aps),
        "APs %lu  uniq %lu",
        (unsigned long)status.ap_rows,
        (unsigned long)status.unique_bssid);

    char file[48];
    if(status.file[0]) {
        snprintf(file, sizeof(file), "wr_%s", status.file);
    } else {
        strncpy(file, "opening...", sizeof(file) - 1);
        file[sizeof(file) - 1] = '\0';
    }

    char gps[20];
    char coords[40];
    coords[0] = '\0';
    if(!status.gps_unit) {
        /* Present on the board but the UART never installed: log rows without a
         * position rather than pretending a fix exists. */
        strncpy(gps, "no GPS unit", sizeof(gps) - 1);
        gps[sizeof(gps) - 1] = '\0';
        strncpy(coords, "no position", sizeof(coords) - 1);
    } else if(!status.fix) {
        strncpy(gps, "no fix yet", sizeof(gps) - 1);
        gps[sizeof(gps) - 1] = '\0';
        snprintf(coords, sizeof(coords), "%u sats", (unsigned)status.sats);
    } else {
        snprintf(gps, sizeof(gps), "fix %u sats", (unsigned)status.sats);
        char lat[16];
        char lon[16];
        wd_scene_coord(lat, sizeof(lat), status.latitude);
        wd_scene_coord(lon, sizeof(lon), status.longitude);
        snprintf(coords, sizeof(coords), "%s %s", lat, lon);
    }

    const char* error = status.error[0] ? status.error :
                       (state == WardriveStateError) ? "logging stopped" :
                                                      "";

    wlan_wardrive_view_update(
        app->view_wardrive, state_text, aps, file, gps, coords, error);
}

void wlan_app_scene_wardriving_on_enter(void* context) {
    WlanApp* app = context;

    /* Allocated per visit: the 128-entry dedup table and the 256-point track
     * buffer (~6 KB) are only needed while this scene owns the radio. */
    if(!app->wardrive) {
        app->wardrive = wlan_wardrive_alloc();
    }

    view_dispatcher_switch_to_view(app->view_dispatcher, WlanAppViewWardrive);
    wd_scene_set_state(app, WardriveStateStart);
    wd_scene_publish(app, WardriveStateStart);
}

bool wlan_app_scene_wardriving_on_event(void* context, SceneManagerEvent event) {
    WlanApp* app = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeCustom) {
        if(event.event == WlanAppCustomEventWardriveStop) {
            const WardriveState state = (WardriveState)scene_manager_get_scene_state(
                app->scene_manager, WlanAppSceneWardriving);
            /* OK stops the logging but keeps the numbers on screen; BACK
             * leaves the scene, which stops and joins in on_exit. */
            if(state != WardriveStateStopped && app->wardrive) {
                wlan_wardrive_stop(app->wardrive);
                wd_scene_set_state(app, WardriveStateStopped);
                wd_scene_publish(app, WardriveStateStopped);
            }
            consumed = true;
        }
    } else if(event.type == SceneManagerEventTypeTick) {
        const WardriveState state = (WardriveState)scene_manager_get_scene_state(
            app->scene_manager, WlanAppSceneWardriving);

        if(state == WardriveStateStart) {
            if(!app->wardrive || !wlan_wardrive_start(app->wardrive)) {
                wd_scene_set_state(app, WardriveStateError);
                wd_scene_publish(app, WardriveStateError);
            } else {
                wd_scene_set_state(app, WardriveStateRunning);
                wd_scene_publish(app, WardriveStateRunning);
            }
            consumed = true;
        } else if(state == WardriveStateRunning) {
            WlanWardriveStatus status;
            wlan_wardrive_get_status(app->wardrive, &status);
            if(status.error[0] || !status.running) {
                /* A short SD write ends the logging: show why, do not spin. */
                wd_scene_set_state(app, WardriveStateError);
                wd_scene_publish(app, WardriveStateError);
            } else {
                wd_scene_publish(app, state);
            }
            consumed = true;
        }
    }

    return consumed;
}

void wlan_app_scene_wardriving_on_exit(void* context) {
    WlanApp* app = context;

    if(app->wardrive) {
        /* Joins the worker, writes the GPX/KML tails and the summary, closes
         * the files, then releases the ~6 KB of session state. */
        wlan_wardrive_stop(app->wardrive);
        wlan_wardrive_free(app->wardrive);
        app->wardrive = NULL;
    }
    wd_scene_set_state(app, WardriveStateStopped);
}
