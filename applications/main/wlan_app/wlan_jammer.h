#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "wlan_jammer_c5.h"

/*
 * WiFi jammer engine for the WiFi app.
 *
 * Two sources, one target/strategy model:
 *   - Cardputer S3: the board's own 2.4 GHz radio. PRIMARY source, always
 *                   available, complete on its own.
 *   - ESP32-C5:     external board over the Grove I2C link, 2.4 + 5 GHz.
 *                   OPTIONAL: only selectable while the link answers, and a
 *                   missing C5 never blocks or degrades the S3 jammer.
 *
 * Targets and strategies follow the nRF24 jammer presets
 * (applications/main/nrf24/helpers/nrf24_jam_presets.h and
 * nrf24_jam_config.h), adapted to the 802.11 radio the S3 actually has.
 */
#define WJ_SRC_S3 0
#define WJ_SRC_C5 1

#define WJ_BAND_24 0
#define WJ_BAND_5G 1

/* Frame shapes the S3 blaster can emit. */
#define WJ_FRAME_BEACON 0
#define WJ_FRAME_DEAUTH 1
#define WJ_FRAME_MIXED  2

/* Target presets, adapted from Nrf24JamPreset. */
typedef enum {
    /* Whole 2.4 GHz band: two HT40 carriers tile 2402-2482 at the shortest
     * legal dwell. This is a fast wideband sweep, NOT one simultaneous
     * instant: an 802.11 radio transmits on one carrier at a time. */
    WJ_TARGET_ALL = 0,
    /* WiFi: channels 1..13 (manual country, nchan 13; 1..11 if refused). */
    WJ_TARGET_WIFI,
    /* BLE: advertising 37/38/39 (2402/2426/2480) then the 2 MHz data grid. */
    WJ_TARGET_BLE,
    /* Classic Bluetooth: every FHSS channel, 1..13. */
    WJ_TARGET_BLUETOOTH,
    /* Zigbee ch 11..26 (2405..2480): Wi-Fi primaries 1..13 cover them. */
    WJ_TARGET_ZIGBEE,
    /* Drone FHSS: random hop over 1..13. */
    WJ_TARGET_DRONE,
    WJ_TARGET_COUNT,
} WjTarget;

/* Strategies, same order as Nrf24JamStrategy. */
typedef enum {
    WJ_STRATEGY_CW = 0, /* dense beacon stream parked per channel */
    WJ_STRATEGY_FLOOD, /* beacons + deauth/disassoc, mixed */
    WJ_STRATEGY_TURBO, /* deauth/disassoc only, shortest dwell */
    WJ_STRATEGY_AFH, /* deauth, long dwell, drives AFH bad-channel maps */
    WJ_STRATEGY_COUNT,
} WjStrategy;

#define WJ_HOP_MS 120
/* Dwell is sent to the C5 in 10 ms units (reg 4). */
#define WJ_HOP_UNITS (WJ_HOP_MS / 10)

/* TX power levels for the S3 radio (Nrf24Pa_* order). The C5 pins its own
 * 20 dBm at init, so this row only drives the local radio. */
typedef enum {
    WJ_PA_MIN = 0,
    WJ_PA_LOW,
    WJ_PA_HIGH,
    WJ_PA_MAX,
    WJ_PA_COUNT,
} WjPa;

typedef struct {
    uint8_t source;
    uint8_t target;
    uint8_t strategy;
    uint8_t pa;
    uint8_t band;
    uint8_t channel; /* 0 = hop the target's channel set */

    bool running;
    bool c5_present;
    uint8_t c5_version;
    uint8_t c5_state;
    uint8_t c5_error;
    uint8_t live_channel;
    uint8_t live_band;
    uint32_t frames;
    uint32_t deauths;

    /* Link diagnostics for the menu line and the run screen. */
    WlanJammerC5Info c5_info;

    /* One-time defaults applied on first probe. */
    bool initialised;

    /* Last rendered config; drives menu rebuilds. */
    uint32_t menu_state;
} WlanJammer;

/* Probes the C5. Never touches a running S3 jammer; a lost C5 only drops the
 * source back to the S3. */
void wlan_jammer_detect(WlanJammer* jam);
/* Forced bus scan + register read for the "C5 link" menu row. */
void wlan_jammer_scan(WlanJammer* jam);

bool wlan_jammer_start(WlanJammer* jam);
void wlan_jammer_stop(WlanJammer* jam);

/* Refreshes counters / live channel and notices a dropped C5. */
void wlan_jammer_poll(WlanJammer* jam);

const char* wlan_jammer_target_name(uint8_t target);
const char* wlan_jammer_target_short(uint8_t target);
const char* wlan_jammer_strategy_name(uint8_t strategy);
const char* wlan_jammer_frame_name(uint8_t frame);
const char* wlan_jammer_pa_name(uint8_t pa);

/* Next entry in the channel row: 0 = HOP, then the 2.4 GHz set; the C5 source
 * also offers the 5 GHz set. */
uint8_t wlan_jammer_next_channel(uint8_t source, uint8_t current);
/* Band a fixed channel lives in (36+ = 5 GHz). */
uint8_t wlan_jammer_channel_band(uint8_t channel);
