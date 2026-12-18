#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <furi.h>

/** WiGLE-importable CSV plus a GPX track, a KML copy of the same sighting
 *  points and a session summary, all under WLAN_WARDRIVE_DIR. */
#define WLAN_WARDRIVE_DIR "/ext/apps_data/wlan"

/** One snapshot of the logging session for the status screen. Copied under the
 *  module lock, so the screen thread never touches worker-owned state. */
typedef struct {
    bool running;          /* worker still logging */
    bool gps_unit;         /* furi_hal_gps_init() succeeded */
    bool fix;              /* a valid fix with non-zero coordinates */
    uint8_t sats;          /* satellites from the last fix */
    double latitude;       /* decimal degrees, 0.0 without a fix */
    double longitude;      /* decimal degrees, 0.0 without a fix */
    uint32_t ap_rows;      /* CSV rows written this session */
    uint32_t unique_bssid; /* distinct BSSIDs seen this session */
    int8_t best_rssi;      /* strongest RSSI logged, 0 when none yet */
    char file[40];         /* basename of the session, no extension */
    char error[32];        /* non-empty: logging stopped, text for the screen */
} WlanWardriveStatus;

typedef struct WlanWardrive WlanWardrive;

/** Allocate the session state. ~6 KB: the 128-entry dedup table and the
 *  256-point track buffer are inside it. Returns NULL on OOM. */
WlanWardrive* wlan_wardrive_alloc(void);

/** Stop (join the worker, write the tails, close the files) and free. */
void wlan_wardrive_free(WlanWardrive* wardrive);

/** Refuse when the SD card is not mounted or the files cannot be opened;
 *  start the WiFi stack and the GNSS receiver, then the logging worker.
 *  Returns false with status->error set. Idempotent while running. */
bool wlan_wardrive_start(WlanWardrive* wardrive);

/** Stop the worker, write the GPX/KML tails and the summary, close the files.
 *  Safe to call when not running. */
void wlan_wardrive_stop(WlanWardrive* wardrive);

/** Copy the current session state. Safe from any thread. */
void wlan_wardrive_get_status(WlanWardrive* wardrive, WlanWardriveStatus* out);
