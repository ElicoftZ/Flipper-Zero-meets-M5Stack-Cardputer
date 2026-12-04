#pragma once

#include <furi.h>

typedef struct WardrivingApp WardrivingApp;

/* One module owns one radio for a whole session. Every module reports
 * availability and failure as a return value; nothing here may abort the app
 * when a radio is missing or busy. All lifecycle calls run on the worker
 * thread only, serialized with the UI thread through the app model. */
typedef enum {
    WdRadioWifi = 0,
    WdRadioBle,
    WdRadioSubGhz,
    WdRadioCount,
} WdRadio;

#define WD_RADIO_WIFI (1u << WdRadioWifi)
#define WD_RADIO_BLE (1u << WdRadioBle)
#define WD_RADIO_SG (1u << WdRadioSubGhz)
#define WD_RADIO_ALL ((1u << WdRadioCount) - 1u)

/* Cheap probe: no radio bring-up, safe from any thread. False only means
 * "show unavailable". */
bool wd_radio_wifi_present(void);
bool wd_radio_ble_present(void);
bool wd_radio_sg_present(void);

/* Wi-Fi: owns the BT-to-WiFi handover and the internal-heap gate. */
bool wd_radio_wifi_start(WardrivingApp* app);
void wd_radio_wifi_stop(WardrivingApp* app);
void wd_radio_wifi_tick(WardrivingApp* app, uint32_t now);

/* BLE: owns the NimBLE host. Cannot run while the Wi-Fi module is up. */
bool wd_radio_ble_start(WardrivingApp* app);
void wd_radio_ble_stop(WardrivingApp* app);
void wd_radio_ble_tick(WardrivingApp* app, uint32_t now);

/* Sub-GHz: owns the CC1101 registry. Must never call begin() on the internal
 * device: its interconnect has begin == NULL and begin() would always report
 * the radio missing even when furi_hal_subghz_is_connected() is true. */
bool wd_radio_sg_start(WardrivingApp* app);
void wd_radio_sg_stop(WardrivingApp* app);
void wd_radio_sg_tick(WardrivingApp* app, uint32_t now);
