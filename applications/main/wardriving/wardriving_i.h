#pragma once

#include "wardriving_radio.h"

#include <furi.h>
#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <storage/storage.h>
#include <esp_netif.h>
#include <subghz/devices/devices.h>

#define WD_DIR "/ext/wardriving"
#define WD_WIFI_MAX 32
#define WD_BLE_MAX 64
#define WD_BLE_RING 32
#define WD_SG_FREQ_COUNT 4
#define WD_UI_INTERVAL_MS 250
#define WD_CSV_FLUSH_MS 5000
/* All mode time-slices the radios: Wi-Fi, then BLE, then Sub-GHz. */
#define WD_SLICE_MS 3000

typedef enum {
    WdModeAll = 0, /* every radio that can run together */
    WdModeWifi,
    WdModeBle,
    WdModeSubGhz,
    WdModeCount,
} WdMode;

typedef struct {
    bool recording;
    bool sd_ok;
    uint8_t mode;
    uint8_t active_mask;
    uint8_t avail_mask;
    uint32_t wifi_count;
    uint32_t ble_count;
    uint32_t sg_count;
    uint32_t sg_freq;
    int sg_rssi;
    char file[96];
    char error[32];
    uint32_t error_until;
} WardrivingModel;

typedef struct {
    uint8_t mac[6];
    int8_t rssi;
} WardrivingBleHit;

struct WardrivingApp {
    Gui* gui;
    ViewDispatcher* dispatcher;
    View* view;
    Storage* storage;

    FuriThread* worker;
    volatile bool stop;
    volatile bool recording;
    volatile bool slice_req;

    FuriMutex* csv_lock;
    File* csv_wifi;
    File* csv_sg;
    char file_label[96];
    bool sd_ok;

    uint8_t mode;
    uint8_t active_mask;
    uint8_t avail_mask;

    /* radio lifecycle: UI posts requests, the worker acts on them */
    volatile bool start_req;
    volatile bool stop_req;
    volatile uint32_t slice_idx;
    uint32_t slice_tick;

    /* Wi-Fi */
    bool wifi_up;
    bool netif_inited;
    bool netif_ours;
    bool loop_ours;
    esp_netif_t* netif_sta;
    uint8_t wifi_mac[WD_WIFI_MAX][6];
    uint32_t wifi_n;
    uint32_t wifi_scan_tick;
    bool bt_was_on;

    /* BLE */
    bool ble_up;
    bool ble_scanning;
    uint32_t ble_scan_tick;
    uint8_t ble_mac[WD_BLE_MAX][6];
    uint32_t ble_n;
    WardrivingBleHit ble_ring[WD_BLE_RING];
    volatile uint32_t ble_head;
    volatile uint32_t ble_tail;

    /* Sub-GHz */
    const SubGhzDevice* sg;
    bool sg_up;
    bool sg_owned;
    uint8_t sg_idx;
    uint32_t sg_tick;
    uint32_t sg_last_hit[WD_SG_FREQ_COUNT];
    bool sg_hit_valid[WD_SG_FREQ_COUNT];
    volatile uint32_t sg_freq;
    volatile int sg_rssi;

    /* XP is awarded once per radio per session (same policy as the BLE
     * detector and nRF24 jammer): a busy scan must not fire a deed per hit. */
    uint8_t deed_awarded;
    /* Status LED: 0 off, 1 Wi-Fi, 2 BLE, 3 Sub-GHz (last applied color). */
    uint8_t led_state;

    volatile uint32_t wifi_count;
    volatile uint32_t ble_count;
    volatile uint32_t sg_count;
};

/* Shared plumbing, implemented in wardriving_app.c. */
void wd_time(char* buf, size_t len);
void wd_mac_str(char* out, const uint8_t* mac);
void wd_csv_wifi(WardrivingApp* app, const char* line);
void wd_csv_sg(WardrivingApp* app, const char* line);
void wd_set_error(WardrivingApp* app, const char* fmt, ...);
