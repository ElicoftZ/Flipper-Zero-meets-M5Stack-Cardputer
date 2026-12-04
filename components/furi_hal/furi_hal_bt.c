#include "furi_hal_bt.h"
#include "boards/board.h"

#include <furi.h>
#include <ble_hid.h>
#include <ble_serial.h>
#include <ble_stack.h>
#include <ble_profile/extra_profiles/hid_profile.h>
#include <ble_profile/extra_profiles/serial_profile.h>
#include <esp_log.h>
#include <stddef.h>
#include <string.h>

#include <esp_bt.h>
#include <host/ble_gap.h>

#define TAG "FuriHalBt"

/* ---- BLE Glue stubs ---- */

static const BleGlueC2Info ble_glue_c2_info = {
    .mode = BleGlueC2ModeStack,
    .StackType = 0,
    .VersionMajor = 0,
    .VersionMinor = 0,
    .VersionSub = 0,
    .VersionBranch = 0,
    .VersionReleaseType = 0,
    .FusVersionMajor = 0,
    .FusVersionMinor = 0,
    .FusVersionSub = 0,
    .MemorySizeSram2B = 0,
    .MemorySizeSram2A = 0,
    .FusMemorySizeSram2B = 0,
    .FusMemorySizeSram2A = 0,
    .FusMemorySizeFlash = 0,
    .StackTypeString = "ESP-BLE",
};

const BleGlueHardfaultInfo* ble_glue_get_hardfault_info(void) {
    return NULL;
}

const BleGlueC2Info* ble_glue_get_c2_info(void) {
    return &ble_glue_c2_info;
}

/* ---- GAP event bridge ---- */

static GapEventCallback gap_event_cb = NULL;
static void* gap_event_ctx = NULL;

/** Emit a GapEvent to the stored callback. Called from profile state callbacks. */
void furi_hal_bt_emit_gap_event(GapEvent event) {
    if(gap_event_cb) {
        gap_event_cb(event, gap_event_ctx);
    }
}

static void bt_gap_event_bridge_hid(bool connected, void* context) {
    (void)context;
    GapEvent event = {0};
    event.type = connected ? GapEventTypeConnected : GapEventTypeDisconnected;
    furi_hal_bt_emit_gap_event(event);

    if(!connected && ble_hid_is_advertising()) {
        GapEvent adv_event = {.type = GapEventTypeStartAdvertising};
        furi_hal_bt_emit_gap_event(adv_event);
    }
}

static void bt_gap_event_bridge_serial(bool connected, void* context) {
    (void)context;
    GapEvent event = {0};
    event.type = connected ? GapEventTypeConnected : GapEventTypeDisconnected;
    furi_hal_bt_emit_gap_event(event);

    if(!connected && ble_serial_is_advertising()) {
        GapEvent adv_event = {.type = GapEventTypeStartAdvertising};
        furi_hal_bt_emit_gap_event(adv_event);
    }
}

/* ---- Radio stack ---- */

bool furi_hal_bt_start_radio_stack(void) {
    return true;
}

bool furi_hal_bt_is_available(void) {
#if defined(BOARD_HAS_BLE) && (BOARD_HAS_BLE == 0)
    return false;
#else
    return true;
#endif
}

bool furi_hal_bt_is_gatt_gap_supported(void) {
    return true;
}

bool furi_hal_bt_is_active(void) {
    return ble_hid_is_active() || ble_serial_is_active();
}

/* ---- Profile management ---- */

static FuriHalBleProfileBase* current_profile = NULL;

void furi_hal_bt_reinit(void) {
    current_profile = NULL;
    gap_event_cb = NULL;
    gap_event_ctx = NULL;
}

FuriHalBleProfileBase* furi_hal_bt_change_app(
    const FuriHalBleProfileTemplate* profile_template,
    FuriHalBleProfileParams params,
    const GapRootSecurityKeys* root_keys,
    GapEventCallback event_cb,
    void* context) {
    (void)root_keys;

    /* Stop the old profile if any */
    if(current_profile) {
        furi_hal_bt_stop_advertising();
        current_profile->config->stop(current_profile);
        current_profile = NULL;
        /* NimBLE cannot re-register GATT services while the host is running:
         * tear the stack down (cheap + reversible) so the new profile brings
         * it back up with its own service set. */
        furi_ble_stack_stop();
        /* The host's GATT database died with the stack: let the serial
         * profile register its services again on the next start. */
        ble_serial_reset_initialized();
    } else if(furi_ble_stack_is_up()) {
        /* Stack up with no tracked profile (e.g. a partial start left it
         * running): recycle it so services register cleanly. */
        furi_ble_stack_stop();
        ble_serial_reset_initialized();
    }

    /* Store the GAP event callback */
    gap_event_cb = event_cb;
    gap_event_ctx = context;

    /* Start the new profile */
    FuriHalBleProfileBase* profile = profile_template->start(params);
    if(!profile) {
        ESP_LOGE(TAG, "Failed to start BLE profile");
        gap_event_cb = NULL;
        gap_event_ctx = NULL;
        return NULL;
    }

    current_profile = profile;

    /* Install the right state callback based on profile type */
    if(furi_hal_bt_check_profile_type(profile, ble_profile_hid)) {
        ble_profile_hid_set_state_callback(profile, bt_gap_event_bridge_hid, NULL);
    } else if(furi_hal_bt_check_profile_type(profile, ble_profile_serial)) {
        ble_profile_serial_set_state_callback(profile, bt_gap_event_bridge_serial, NULL);
    }

    ESP_LOGI(TAG, "BLE profile started");
    return profile;
}

bool furi_hal_bt_check_profile_type(
    FuriHalBleProfileBase* profile,
    const FuriHalBleProfileTemplate* profile_template) {
    return profile && profile->config == profile_template;
}

/* ---- Advertising ---- */

void furi_hal_bt_start_advertising(void) {
    bool started = false;

    ESP_LOGI(TAG, "furi_hal_bt_start_advertising: profile=%p", (void*)current_profile);
    if(current_profile) {
        bool is_hid = furi_hal_bt_check_profile_type(current_profile, ble_profile_hid);
        bool is_serial = furi_hal_bt_check_profile_type(current_profile, ble_profile_serial);
        ESP_LOGI(TAG, "  is_hid=%d is_serial=%d", is_hid, is_serial);
        if(is_hid) {
            started = ble_hid_start_advertising();
        } else if(is_serial) {
            started = ble_serial_start_advertising();
        } else {
            ESP_LOGW(TAG, "  unknown profile type!");
        }
    } else {
        ESP_LOGW(TAG, "  no current profile!");
    }

    ESP_LOGI(TAG, "  started=%d", started);
    if(started && gap_event_cb) {
        GapEvent event = {.type = GapEventTypeStartAdvertising};
        gap_event_cb(event, gap_event_ctx);
    }
}

void furi_hal_bt_stop_advertising(void) {
    if(current_profile) {
        if(furi_hal_bt_check_profile_type(current_profile, ble_profile_hid)) {
            ble_hid_stop_advertising();
        } else if(furi_hal_bt_check_profile_type(current_profile, ble_profile_serial)) {
            ble_serial_stop_advertising();
        }
    }

    if(gap_event_cb) {
        GapEvent event = {.type = GapEventTypeStopAdvertising};
        gap_event_cb(event, gap_event_ctx);
    }
}

/* ---- Battery / power stubs ---- */

void furi_hal_bt_update_battery_level(uint8_t battery_level) {
    (void)battery_level;
}

void furi_hal_bt_update_power_state(bool charging) {
    (void)charging;
}

/* ---- Key storage stubs (ESP32 Bluedroid uses NVS) ---- */

static uint8_t key_storage_dummy[16];

void furi_hal_bt_get_key_storage_buff(uint8_t** key_buff_addr, uint16_t* key_buff_size) {
    if(key_buff_addr) *key_buff_addr = key_storage_dummy;
    if(key_buff_size) *key_buff_size = sizeof(key_storage_dummy);
}

void furi_hal_bt_nvm_sram_sem_acquire(void) {
}

void furi_hal_bt_nvm_sram_sem_release(void) {
}

bool furi_hal_bt_clear_white_list(void) {
    return ble_hid_remove_pairing();
}

void furi_hal_bt_set_key_storage_change_callback(
    BleGlueKeyStorageChangedCallback callback,
    void* context) {
    (void)callback;
    (void)context;
}

/* ---- Extra Beacon (non-connectable advertising) ---- */

#include <extra_beacon.h>
#include <host/ble_gap.h>
#include <host/ble_hs.h>
#include <host/ble_hs_id.h>
#include <ble_stack.h>

/* volatile: written from the NimBLE host task, polled by the beacon
 * state getters — without it the compiler may hoist the read. */
static volatile GapExtraBeaconState s_beacon_state = GapExtraBeaconStateStopped;
static GapExtraBeaconConfig s_beacon_config;
static uint8_t s_beacon_data[EXTRA_BEACON_MAX_DATA_SIZE];
static uint8_t s_beacon_data_len;
static bool s_beacon_use_random_addr;

static int beacon_gap_event(struct ble_gap_event* event, void* arg) {
    (void)arg;
    if(event->type == BLE_GAP_EVENT_ADV_COMPLETE) {
        s_beacon_state = GapExtraBeaconStateStopped;
    }
    return 0;
}

void gap_extra_beacon_init(void) {
    s_beacon_state = GapExtraBeaconStateStopped;
    memset(&s_beacon_config, 0, sizeof(s_beacon_config));
    s_beacon_data_len = 0;
}

GapExtraBeaconState gap_extra_beacon_get_state(void) {
    return s_beacon_state;
}

bool gap_extra_beacon_set_config(const GapExtraBeaconConfig* config) {
    if(!config) return false;
    memcpy(&s_beacon_config, config, sizeof(GapExtraBeaconConfig));
    /* Intervals/address type are converted when the beacon starts: the
     * NimBLE host must be up before a random address can be installed. */
    s_beacon_use_random_addr = (config->address_type == GapAddressTypeRandom);
    return true;
}

const GapExtraBeaconConfig* gap_extra_beacon_get_config(void) {
    return &s_beacon_config;
}

bool gap_extra_beacon_set_data(const uint8_t* data, uint8_t length) {
    if(length > EXTRA_BEACON_MAX_DATA_SIZE) return false;
    memcpy(s_beacon_data, data, length);
    s_beacon_data_len = length;
    return true;
}

uint8_t gap_extra_beacon_get_data(uint8_t* data) {
    if(data) {
        memcpy(data, s_beacon_data, s_beacon_data_len);
    }
    return s_beacon_data_len;
}

/* The extra-beacon config carries the BLE "TX Power Level" AD encoding
 * (0x00 = -40 dBm, 0x19 = 0 dBm, 0x1F = +6 dBm), which is not the ESP32 level
 * enum. Convert to dBm and pick the nearest level, so the user-facing
 * "transmit power" option actually changes the output instead of being stored
 * and ignored. */
static esp_power_level_t beacon_power_level(GapAdvPowerLevelInd code) {
    const int dbm = (code == GapAdvPowerLevel_Neg40dBm) ? -40 : ((int)code - 0x19);
    if(dbm <= -12) return ESP_PWR_LVL_N12;
    if(dbm <= -9) return ESP_PWR_LVL_N9;
    if(dbm <= -6) return ESP_PWR_LVL_N6;
    if(dbm <= -3) return ESP_PWR_LVL_N3;
    if(dbm <= 0) return ESP_PWR_LVL_N0;
    if(dbm <= 3) return ESP_PWR_LVL_P3;
    if(dbm <= 6) return ESP_PWR_LVL_P6;
    return ESP_PWR_LVL_P9;
}

bool gap_extra_beacon_start(void) {
    if(s_beacon_state == GapExtraBeaconStateStarted) return true;
    /* The NimBLE host must be up (the Bluedroid version required
     * esp_bluedroid_get_status() == ENABLED for the same reason). */
    if(!furi_ble_stack_is_up()) return false;

    /* Apply the configured transmit power before advertising starts: TX power
     * cannot be changed for a running advertising instance. */
    esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_ADV, beacon_power_level(s_beacon_config.adv_power_level));

    if(s_beacon_use_random_addr) {
        uint8_t addr[6];
        memcpy(addr, s_beacon_config.address, 6);
        addr[5] |= 0xC0; /* ensure static-random MSBs (NimBLE infers the type) */
        if(ble_hs_id_set_rnd(addr) != 0) return false;
    }

    if(ble_gap_adv_set_data(s_beacon_data, s_beacon_data_len) != 0) return false;

    /* Convert intervals from ms to BLE units (0.625 ms), same clamps as before */
    uint16_t itvl_min = (uint16_t)((s_beacon_config.min_adv_interval_ms * 1000) / 625);
    uint16_t itvl_max = (uint16_t)((s_beacon_config.max_adv_interval_ms * 1000) / 625);
    if(itvl_min < 0x20) itvl_min = 0x20;
    if(itvl_max < itvl_min) itvl_max = itvl_min;

    struct ble_gap_adv_params adv_params = {
        /* non-connectable, like ADV_TYPE_NONCONN_IND */
        .conn_mode = BLE_GAP_CONN_MODE_NON,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
        .itvl_min = itvl_min,
        .itvl_max = itvl_max,
        .channel_map = (uint8_t)s_beacon_config.adv_channel_map,
    };

    uint8_t own_addr_type = s_beacon_use_random_addr ? BLE_OWN_ADDR_RANDOM : BLE_OWN_ADDR_PUBLIC;
    if(ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER, &adv_params, beacon_gap_event, NULL) !=
       0) {
        return false;
    }

    s_beacon_state = GapExtraBeaconStateStarted;
    return true;
}

bool gap_extra_beacon_stop(void) {
    if(s_beacon_state != GapExtraBeaconStateStarted) return true;

    if(ble_gap_adv_stop() != 0) return false;

    s_beacon_state = GapExtraBeaconStateStopped;
    return true;
}

bool furi_hal_bt_extra_beacon_is_active(void) {
    return gap_extra_beacon_get_state() == GapExtraBeaconStateStarted;
}

bool furi_hal_bt_extra_beacon_set_config(const GapExtraBeaconConfig* config) {
    return gap_extra_beacon_set_config(config);
}

const GapExtraBeaconConfig* furi_hal_bt_extra_beacon_get_config(void) {
    return gap_extra_beacon_get_config();
}

bool furi_hal_bt_extra_beacon_set_data(const uint8_t* data, uint8_t len) {
    return gap_extra_beacon_set_data(data, len);
}

uint8_t furi_hal_bt_extra_beacon_get_data(uint8_t* data) {
    return gap_extra_beacon_get_data(data);
}

bool furi_hal_bt_extra_beacon_start(void) {
    return gap_extra_beacon_start();
}

bool furi_hal_bt_extra_beacon_stop(void) {
    return gap_extra_beacon_stop();
}
