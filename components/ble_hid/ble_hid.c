/**
 * @file ble_hid.c
 * BLE HID device — ESP32 implementation on the NimBLE host
 *
 * Uses the esp-hidd component's NimBLE backend (nimble_hidd.c, requires
 * CONFIG_BT_NIMBLE_HID_SERVICE), which registers the HID, DIS, BAS, GAP and
 * GATT services itself. This module:
 *  - brings the stack up through furi_ble_stack (services must be registered
 *    while the GATT database is still mutable),
 *  - configures the SMP parameters on ble_hs_cfg,
 *  - drives connectable advertising with ble_gap_adv_start().
 *
 * Known behavioral change vs the Bluedroid backend: the NimBLE esp-hidd
 * backend does not post ESP_HIDD_OUTPUT_EVENT, so ble_hid_get_led_state()
 * always reads 0 (keyboard LED state is not tracked).
 */

#include "ble_hid.h"

#include <inttypes.h>
#include <string.h>
#include <stdlib.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <esp_bt.h>
#include <esp_err.h>
#include <esp_hid_common.h>
#include <esp_hidd.h>
#include <esp_log.h>
#include <esp_mac.h>

#include <ble_stack.h>

#include <host/ble_gap.h>
#include <host/ble_hs.h>
#include <host/ble_hs_hci.h>
#include <host/ble_hs_id.h>
#include <host/ble_sm.h>
#include <host/ble_store.h>
#include <services/gap/ble_svc_gap.h>

#define TAG "ble_hid"

#define BLE_HID_REPORT_ID_KEYBOARD 1
#define BLE_HID_REPORT_ID_MOUSE    2
#define BLE_HID_REPORT_ID_CONSUMER 3
#define BLE_HID_SERVICE_UUID       0x1812
#define BLE_HID_ADV_TYPE_FLAGS     0x01
#define BLE_HID_ADV_TYPE_UUID16    0x03
#define BLE_HID_ADV_TYPE_NAME_SHORT 0x08
#define BLE_HID_ADV_TYPE_NAME_FULL  0x09

#define BLE_HID_KEYBOARD_KEYS_MAX 6

/* Max bytes in a legacy advertising packet */
#define BLE_HID_ADV_MAX_LEN 31

typedef struct {
    uint8_t modifiers;
    uint8_t reserved;
    uint8_t keys[BLE_HID_KEYBOARD_KEYS_MAX];
} __attribute__((packed)) BleHidKeyboardReport;

typedef struct {
    uint8_t buttons;
    int8_t x;
    int8_t y;
    int8_t wheel;
} __attribute__((packed)) BleHidMouseReport;

typedef struct {
    uint16_t key;
} __attribute__((packed)) BleHidConsumerReport;

struct BleHid {
    esp_hidd_dev_t* dev;
    BleHidConfig config;
    SemaphoreHandle_t mutex;
    BleHidStateCallback state_callback;
    void* state_context;
    BleHidKeyboardReport keyboard_report;
    BleHidMouseReport mouse_report;
    BleHidConsumerReport consumer_report;
    uint8_t led_state;
    bool connected;
};

typedef struct {
    SemaphoreHandle_t mutex;
    bool advertising_requested;
    volatile bool advertising;
    bool use_random_addr;
    uint8_t random_addr[6];
    uint8_t own_addr_type;
    BleHid* active;
    uint8_t raw_adv[BLE_HID_ADV_MAX_LEN];
    uint16_t raw_adv_len;
} BleHidGlobalState;

static BleHidGlobalState ble_hid_state = {0};

static const uint8_t ble_hid_report_map[] = {
    0x05, 0x01,
    0x09, 0x06,
    0xA1, 0x01,
    0x85, BLE_HID_REPORT_ID_KEYBOARD,
    0x05, 0x07,
    0x19, 0xE0,
    0x29, 0xE7,
    0x15, 0x00,
    0x25, 0x01,
    0x75, 0x01,
    0x95, 0x08,
    0x81, 0x02,
    0x95, 0x01,
    0x75, 0x08,
    0x81, 0x01,
    0x05, 0x08,
    0x95, 0x08,
    0x75, 0x01,
    0x19, 0x01,
    0x29, 0x08,
    0x91, 0x02,
    0x95, BLE_HID_KEYBOARD_KEYS_MAX,
    0x75, 0x08,
    0x15, 0x00,
    0x25, 0x65,
    0x05, 0x07,
    0x19, 0x00,
    0x29, 0x65,
    0x81, 0x00,
    0xC0,
    0x05, 0x01,
    0x09, 0x02,
    0xA1, 0x01,
    0x09, 0x01,
    0xA1, 0x00,
    0x85, BLE_HID_REPORT_ID_MOUSE,
    0x05, 0x09,
    0x19, 0x01,
    0x29, 0x03,
    0x15, 0x00,
    0x25, 0x01,
    0x95, 0x03,
    0x75, 0x01,
    0x81, 0x02,
    0x95, 0x01,
    0x75, 0x05,
    0x81, 0x03,
    0x05, 0x01,
    0x09, 0x30,
    0x09, 0x31,
    0x09, 0x38,
    0x15, 0x81,
    0x25, 0x7F,
    0x75, 0x08,
    0x95, 0x03,
    0x81, 0x06,
    0xC0,
    0xC0,
    0x05, 0x0C,
    0x09, 0x01,
    0xA1, 0x01,
    0x85, BLE_HID_REPORT_ID_CONSUMER,
    0x15, 0x00,
    0x26, 0xFF, 0x03,
    0x19, 0x00,
    0x2A, 0xFF, 0x03,
    0x95, 0x01,
    0x75, 0x10,
    0x81, 0x00,
    0xC0,
};

static esp_hid_raw_report_map_t ble_report_maps[] = {
    {
        .data = ble_hid_report_map,
        .len = sizeof(ble_hid_report_map),
    },
};

static esp_hid_device_config_t ble_device_config = {
    .vendor_id = 0x16C0,
    .product_id = 0x05DF,
    .version = 0x0100,
    .device_name = NULL,
    .manufacturer_name = "Flipper Devices",
    .serial_number = "badusb",
    .report_maps = ble_report_maps,
    .report_maps_len = 1,
};

static void ble_hid_lock_global(void) {
    if(ble_hid_state.mutex) {
        xSemaphoreTake(ble_hid_state.mutex, portMAX_DELAY);
    }
}

static void ble_hid_unlock_global(void) {
    if(ble_hid_state.mutex) {
        xSemaphoreGive(ble_hid_state.mutex);
    }
}

static void ble_hid_lock(BleHid* ble_hid) {
    if(ble_hid && ble_hid->mutex) {
        xSemaphoreTake(ble_hid->mutex, portMAX_DELAY);
    }
}

static void ble_hid_unlock(BleHid* ble_hid) {
    if(ble_hid && ble_hid->mutex) {
        xSemaphoreGive(ble_hid->mutex);
    }
}

static void ble_hid_make_random_static_addr(uint8_t mac[6]) {
    mac[5] |= 0xC0; /* top two bits: static random (NimBLE infers the type) */
}

void ble_hid_get_default_mac(uint8_t mac[6]) {
    if(esp_read_mac(mac, ESP_MAC_BT) != ESP_OK) {
        memset(mac, 0, 6);
        return;
    }

    esp_derive_local_mac(mac, mac);
    ble_hid_make_random_static_addr(mac);
}

static void ble_hid_update_connection(BleHid* ble_hid, bool connected) {
    if(!ble_hid) {
        return;
    }

    ble_hid_lock(ble_hid);
    ble_hid->connected = connected;
    BleHidStateCallback callback = ble_hid->state_callback;
    void* context = ble_hid->state_context;
    ble_hid_unlock(ble_hid);

    if(callback) {
        callback(connected, context);
    }
}

static void ble_hid_device_event_handler(
    void* handler_arg,
    esp_event_base_t base,
    int32_t id,
    void* event_data) {
    (void)handler_arg;
    (void)base;
    esp_hidd_event_t event = (esp_hidd_event_t)id;
    esp_hidd_event_data_t* data = event_data;

    ble_hid_lock_global();
    BleHid* ble_hid = ble_hid_state.active;
    ble_hid_unlock_global();

    if(!ble_hid) {
        return;
    }

    switch(event) {
    case ESP_HIDD_START_EVENT:
        ESP_LOGI(TAG, "hidd event: START");
        break;
    case ESP_HIDD_CONNECT_EVENT:
        ESP_LOGI(TAG, "hidd event: CONNECT");
        ble_hid_lock_global();
        ble_hid_state.advertising = false;
        ble_hid_unlock_global();
        ble_hid_update_connection(ble_hid, true);
        break;
    case ESP_HIDD_DISCONNECT_EVENT:
        ESP_LOGI(TAG, "hidd event: DISCONNECT");
        ble_hid_update_connection(ble_hid, false);
        ble_hid_lock_global();
        ble_hid_state.advertising = false;
        ble_hid_unlock_global();
        break;
    case ESP_HIDD_OUTPUT_EVENT:
        /* Not posted by the NimBLE esp-hidd backend (kept for the Bluedroid
         * backend shape); LED state stays 0. */
        if(data && data->output.length > 0 && data->output.data) {
            ble_hid_lock(ble_hid);
            ble_hid->led_state = data->output.data[0];
            ble_hid_unlock(ble_hid);
        }
        break;
    default:
        break;
    }
}

static void ble_hid_apply_security_config(const BleHidConfig* config) {
    /* Secure Connections with MITM, like the Bluedroid setup (SC_MITM_BOND).
     * The NimBLE host generates its own passkey/numeric comparison value —
     * the static 123456 passkey of the Bluedroid build is not supported. */
    switch(config->pairing) {
    case BleHidPairingModeDisplayOnly:
        ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_DISP_ONLY;
        break;
    case BleHidPairingModeInputOnly:
        ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_KEYBOARD_ONLY;
        break;
    case BleHidPairingModeVerifyYesNo:
    default:
        ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_DISP_YES_NO;
        break;
    }
    ble_hs_cfg.sm_bonding = config->bonding ? 1 : 0;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
}

static bool ble_hid_append_adv_field(
    uint8_t* raw_adv,
    size_t* offset,
    uint8_t type,
    const void* payload,
    size_t payload_len) {
    if(!raw_adv || !offset || ((*offset + payload_len + 2) > BLE_HID_ADV_MAX_LEN)) {
        return false;
    }

    raw_adv[*offset] = payload_len + 1;
    raw_adv[*offset + 1] = type;
    if(payload_len && payload) {
        memcpy(&raw_adv[*offset + 2], payload, payload_len);
    }
    *offset += payload_len + 2;

    return true;
}

/* Build the raw advertising payload at sync time (name is known by then). */
static void ble_hid_build_adv_data(const char* device_name) {
    /* General discoverable, BR/EDR not supported */
    const uint8_t adv_flags = 0x02 | 0x04;
    const uint8_t service_uuid[] = {BLE_HID_SERVICE_UUID & 0xFF, BLE_HID_SERVICE_UUID >> 8};
    const size_t device_name_len = strlen(device_name);
    uint8_t raw_adv[BLE_HID_ADV_MAX_LEN] = {0};
    size_t raw_adv_len = 0;
    size_t advertised_name_len = device_name_len;

    if(!ble_hid_append_adv_field(raw_adv, &raw_adv_len, BLE_HID_ADV_TYPE_FLAGS, &adv_flags, 1)) {
        return;
    }

    if(!ble_hid_append_adv_field(
           raw_adv, &raw_adv_len, BLE_HID_ADV_TYPE_UUID16, service_uuid, sizeof(service_uuid))) {
        return;
    }

    while(advertised_name_len > 0 &&
          !ble_hid_append_adv_field(
               raw_adv,
               &raw_adv_len,
               (advertised_name_len == device_name_len) ? BLE_HID_ADV_TYPE_NAME_FULL :
                                                          BLE_HID_ADV_TYPE_NAME_SHORT,
               device_name,
               advertised_name_len)) {
        advertised_name_len--;
    }

    if(advertised_name_len == 0) {
        ESP_LOGW(TAG, "adv_config omitted device name: no space in raw ADV");
    }

    ESP_LOGI(
        TAG,
        "adv_config name_len=%u adv_name_len=%u uuid=0x%04x raw_len=%u",
        (unsigned)device_name_len,
        (unsigned)advertised_name_len,
        BLE_HID_SERVICE_UUID,
        (unsigned)raw_adv_len);

    ble_hid_lock_global();
    memcpy(ble_hid_state.raw_adv, raw_adv, raw_adv_len);
    ble_hid_state.raw_adv_len = raw_adv_len;
    ble_hid_unlock_global();
}

/* The GAP event callback only tracks advertising completion; connection
 * events come through the esp-hidd event loop (global GAP listener). */
static int ble_hid_gap_event(struct ble_gap_event* event, void* arg) {
    (void)arg;
    switch(event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if(event->connect.status != 0) {
            /* Connection failed: advertising already stopped by the host. */
            ble_hid_lock_global();
            ble_hid_state.advertising = false;
            ble_hid_unlock_global();
        }
        return 0;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        ble_hid_lock_global();
        ble_hid_state.advertising = false;
        ble_hid_unlock_global();
        return 0;
    case BLE_GAP_EVENT_PASSKEY_ACTION: {
        struct ble_sm_io pkey = {0};
        pkey.action = event->passkey.params.action;
        switch(pkey.action) {
        case BLE_SM_IOACT_DISP:
            ble_hs_hci_util_rand(&pkey.passkey, sizeof(pkey.passkey));
            pkey.passkey %= 1000000;
            ESP_LOGI(TAG, "passkey display: %06lu", (unsigned long)pkey.passkey);
            break;
        case BLE_SM_IOACT_NUMCMP:
            /* Auto-confirm, same as the Bluedroid NC_REQ auto-accept. */
            ESP_LOGI(
                TAG, "numeric comparison: %06lu", (unsigned long)event->passkey.params.numcmp);
            pkey.numcmp_accept = 1;
            break;
        case BLE_SM_IOACT_INPUT:
            pkey.passkey = 0;
            break;
        default:
            return 0;
        }
        int rc = ble_sm_inject_io(event->passkey.conn_handle, &pkey);
        if(rc != 0) {
            ESP_LOGE(TAG, "ble_sm_inject_io failed: %d", rc);
        }
        return 0;
    }
    default:
        return 0;
    }
}

static bool ble_hid_try_start_advertising_locked(void) {
    if(!ble_hid_state.active) {
        return false;
    }

    if(!ble_hid_state.advertising_requested || ble_hid_state.advertising ||
       !ble_hid_state.raw_adv_len || ble_hid_state.active->connected) {
        return false;
    }

    struct ble_gap_adv_params adv_params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
        /* 0x20..0x30 units of 0.625 ms — same as the Bluedroid setup */
        .itvl_min = 0x20,
        .itvl_max = 0x30,
        .channel_map = BLE_GAP_ADV_DFLT_CHANNEL_MAP,
    };

    int rc = ble_gap_adv_start(
        ble_hid_state.own_addr_type, NULL, BLE_HS_FOREVER, &adv_params, ble_hid_gap_event, NULL);
    if(rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_start failed: %d", rc);
        return false;
    }

    ble_hid_state.advertising = true;
    return true;
}

/* ---- Stack hooks (see ble_stack.h) ---- */

static int ble_hid_register_services(void* context) {
    BleHid* ble_hid = context;
    if(!ble_hid) return -1;

    ble_hid_apply_security_config(&ble_hid->config);

    /* Registers HID + DIS + BAS + GAP + GATT services. Must run while the
     * GATT database is still mutable (before host start). Also overwrites
     * ble_hs_cfg.sync_cb/reset_cb with its own; furi_ble_stack chains them
     * behind its sync wrappers. */
    esp_err_t err = esp_hidd_dev_init(
        &ble_device_config, ESP_HID_TRANSPORT_BLE, ble_hid_device_event_handler, &ble_hid->dev);
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "BLE HID init failed: %s", esp_err_to_name(err));
        return -1;
    }

    /* ble_svc_gap was initialized by the hidd backend just now; set the name. */
    int rc = ble_svc_gap_device_name_set(ble_hid->config.device_name);
    if(rc != 0) {
        ESP_LOGW(TAG, "ble_svc_gap_device_name_set failed: %d", rc);
    }

    return 0;
}

static void ble_hid_on_sync(void* context) {
    (void)context;

    if(ble_hid_state.use_random_addr) {
        uint8_t mac[6];
        memcpy(mac, ble_hid_state.random_addr, 6);
        ble_hid_make_random_static_addr(mac);
        if(ble_hs_id_set_rnd(mac) == 0) {
            ble_hid_state.own_addr_type = BLE_OWN_ADDR_RANDOM;
        } else {
            ESP_LOGE(TAG, "ble_hs_id_set_rnd failed");
            ble_hid_state.own_addr_type = BLE_OWN_ADDR_PUBLIC;
        }
    } else {
        ble_hid_state.own_addr_type = BLE_OWN_ADDR_PUBLIC;
    }

    ble_hid_lock_global();
    const char* name =
        ble_hid_state.active ? ble_hid_state.active->config.device_name : "Flipper HID";
    ble_hid_unlock_global();

    ble_hid_build_adv_data(name);
    int rc = ble_gap_adv_set_data(ble_hid_state.raw_adv, ble_hid_state.raw_adv_len);
    if(rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_set_data failed: %d", rc);
        ble_hid_lock_global();
        ble_hid_state.raw_adv_len = 0;
        ble_hid_unlock_global();
    }
}

static const FuriBleStackHooks ble_hid_stack_hooks = {
    .register_services = ble_hid_register_services,
    .on_sync = ble_hid_on_sync,
};

static bool ble_hid_send_report(BleHid* ble_hid, uint8_t report_id, void* data, size_t length) {
    if(!ble_hid || !ble_hid->dev) {
        return false;
    }

    if(!esp_hidd_dev_connected(ble_hid->dev)) {
        return false;
    }

    return esp_hidd_dev_input_set(ble_hid->dev, 0, report_id, data, length) == ESP_OK;
}

BleHid* ble_hid_alloc(const BleHidConfig* config) {
    if(!config) {
        return NULL;
    }

    if(!ble_hid_state.mutex) {
        ble_hid_state.mutex = xSemaphoreCreateMutex();
        if(!ble_hid_state.mutex) {
            return NULL;
        }
    }

    BleHid* ble_hid = calloc(1, sizeof(BleHid));
    if(!ble_hid) {
        return NULL;
    }

    ble_hid->mutex = xSemaphoreCreateMutex();
    if(!ble_hid->mutex) {
        free(ble_hid);
        return NULL;
    }

    memcpy(&ble_hid->config, config, sizeof(ble_hid->config));
    ESP_LOGI(
        TAG,
        "alloc name=%s mac=%02x:%02x:%02x:%02x:%02x:%02x bonding=%d pairing=%d",
        ble_hid->config.device_name,
        ble_hid->config.mac[0],
        ble_hid->config.mac[1],
        ble_hid->config.mac[2],
        ble_hid->config.mac[3],
        ble_hid->config.mac[4],
        ble_hid->config.mac[5],
        ble_hid->config.bonding,
        ble_hid->config.pairing);

    ble_hid_lock_global();
    if(ble_hid_state.active) {
        ble_hid_unlock_global();
        vSemaphoreDelete(ble_hid->mutex);
        free(ble_hid);
        return NULL;
    }
    ble_hid_state.active = ble_hid;
    ble_hid_state.advertising = false;
    ble_hid_state.advertising_requested = false;
    ble_hid_state.raw_adv_len = 0;
    ble_hid_state.use_random_addr = false;
    {
        static const uint8_t zero_mac[6] = {0};
        if(memcmp(config->mac, zero_mac, 6) != 0) {
            ble_hid_state.use_random_addr = true;
            memcpy(ble_hid_state.random_addr, config->mac, 6);
        }
    }
    ble_hid_unlock_global();

    ble_device_config.device_name = ble_hid->config.device_name;

    /* Bring up controller + NimBLE host and register the HID services.
     * The heap gate (BT_MIN_FREE_INTERNAL) must already have been checked by
     * the BT service before reaching here. */
    if(!furi_ble_stack_start(&ble_hid_stack_hooks, ble_hid)) {
        ESP_LOGE(TAG, "BLE stack start failed");
        goto error;
    }

    return ble_hid;

error:
    ble_hid_lock_global();
    if(ble_hid_state.active == ble_hid) {
        ble_hid_state.active = NULL;
    }
    ble_hid_unlock_global();

    if(ble_hid->mutex) {
        vSemaphoreDelete(ble_hid->mutex);
    }

    free(ble_hid);
    return NULL;
}

void ble_hid_free(BleHid* ble_hid) {
    if(!ble_hid) {
        return;
    }

    ble_hid_lock_global();
    if(ble_hid_state.advertising) {
        ble_gap_adv_stop();
        ble_hid_state.advertising = false;
    }
    ble_hid_state.advertising_requested = false;
    if(ble_hid_state.active == ble_hid) {
        ble_hid_state.active = NULL;
    }
    ble_hid_unlock_global();

    if(ble_hid->dev) {
        esp_hidd_dev_deinit(ble_hid->dev);
    }

    if(ble_hid->mutex) {
        vSemaphoreDelete(ble_hid->mutex);
    }

    free(ble_hid);
}

void ble_hid_set_state_callback(BleHid* ble_hid, BleHidStateCallback callback, void* context) {
    if(!ble_hid) {
        return;
    }

    ble_hid_lock(ble_hid);
    ble_hid->state_callback = callback;
    ble_hid->state_context = context;
    bool connected = ble_hid->connected;
    ble_hid_unlock(ble_hid);

    if(callback) {
        callback(connected, context);
    }
}

bool ble_hid_is_connected(BleHid* ble_hid) {
    if(!ble_hid) {
        return false;
    }

    ble_hid_lock(ble_hid);
    bool connected = ble_hid->connected;
    ble_hid_unlock(ble_hid);
    return connected;
}

bool ble_hid_kb_press(BleHid* ble_hid, uint16_t button) {
    if(!ble_hid) {
        return false;
    }

    ble_hid_lock(ble_hid);
    for(size_t i = 0; i < BLE_HID_KEYBOARD_KEYS_MAX; i++) {
        if(ble_hid->keyboard_report.keys[i] == (button & 0xFF)) {
            break;
        }
        if(ble_hid->keyboard_report.keys[i] == 0) {
            ble_hid->keyboard_report.keys[i] = button & 0xFF;
            break;
        }
    }
    ble_hid->keyboard_report.modifiers |= (button >> 8);
    bool result = ble_hid_send_report(
        ble_hid,
        BLE_HID_REPORT_ID_KEYBOARD,
        &ble_hid->keyboard_report,
        sizeof(ble_hid->keyboard_report));
    ble_hid_unlock(ble_hid);
    return result;
}

bool ble_hid_kb_release(BleHid* ble_hid, uint16_t button) {
    if(!ble_hid) {
        return false;
    }

    ble_hid_lock(ble_hid);
    for(size_t i = 0; i < BLE_HID_KEYBOARD_KEYS_MAX; i++) {
        if(ble_hid->keyboard_report.keys[i] == (button & 0xFF)) {
            ble_hid->keyboard_report.keys[i] = 0;
            break;
        }
    }
    ble_hid->keyboard_report.modifiers &= ~(button >> 8);
    bool result = ble_hid_send_report(
        ble_hid,
        BLE_HID_REPORT_ID_KEYBOARD,
        &ble_hid->keyboard_report,
        sizeof(ble_hid->keyboard_report));
    ble_hid_unlock(ble_hid);
    return result;
}

bool ble_hid_kb_release_all(BleHid* ble_hid) {
    if(!ble_hid) {
        return false;
    }

    ble_hid_lock(ble_hid);
    memset(&ble_hid->keyboard_report, 0, sizeof(ble_hid->keyboard_report));
    bool result = ble_hid_send_report(
        ble_hid,
        BLE_HID_REPORT_ID_KEYBOARD,
        &ble_hid->keyboard_report,
        sizeof(ble_hid->keyboard_report));
    ble_hid_unlock(ble_hid);
    return result;
}

bool ble_hid_mouse_move(BleHid* ble_hid, int8_t dx, int8_t dy) {
    if(!ble_hid) {
        return false;
    }

    ble_hid_lock(ble_hid);
    ble_hid->mouse_report.x = dx;
    ble_hid->mouse_report.y = dy;
    bool result = ble_hid_send_report(
        ble_hid, BLE_HID_REPORT_ID_MOUSE, &ble_hid->mouse_report, sizeof(ble_hid->mouse_report));
    ble_hid->mouse_report.x = 0;
    ble_hid->mouse_report.y = 0;
    ble_hid_unlock(ble_hid);
    return result;
}

bool ble_hid_mouse_press(BleHid* ble_hid, uint8_t button) {
    if(!ble_hid) {
        return false;
    }

    ble_hid_lock(ble_hid);
    ble_hid->mouse_report.buttons |= button;
    bool result = ble_hid_send_report(
        ble_hid, BLE_HID_REPORT_ID_MOUSE, &ble_hid->mouse_report, sizeof(ble_hid->mouse_report));
    ble_hid_unlock(ble_hid);
    return result;
}

bool ble_hid_mouse_release(BleHid* ble_hid, uint8_t button) {
    if(!ble_hid) {
        return false;
    }

    ble_hid_lock(ble_hid);
    ble_hid->mouse_report.buttons &= ~button;
    bool result = ble_hid_send_report(
        ble_hid, BLE_HID_REPORT_ID_MOUSE, &ble_hid->mouse_report, sizeof(ble_hid->mouse_report));
    ble_hid_unlock(ble_hid);
    return result;
}

bool ble_hid_mouse_release_all(BleHid* ble_hid) {
    if(!ble_hid) {
        return false;
    }

    ble_hid_lock(ble_hid);
    ble_hid->mouse_report.buttons = 0;
    ble_hid->mouse_report.x = 0;
    ble_hid->mouse_report.y = 0;
    ble_hid->mouse_report.wheel = 0;
    bool result = ble_hid_send_report(
        ble_hid, BLE_HID_REPORT_ID_MOUSE, &ble_hid->mouse_report, sizeof(ble_hid->mouse_report));
    ble_hid_unlock(ble_hid);
    return result;
}

bool ble_hid_mouse_scroll(BleHid* ble_hid, int8_t delta) {
    if(!ble_hid) {
        return false;
    }

    ble_hid_lock(ble_hid);
    ble_hid->mouse_report.wheel = delta;
    bool result = ble_hid_send_report(
        ble_hid, BLE_HID_REPORT_ID_MOUSE, &ble_hid->mouse_report, sizeof(ble_hid->mouse_report));
    ble_hid->mouse_report.wheel = 0;
    ble_hid_unlock(ble_hid);
    return result;
}

bool ble_hid_consumer_press(BleHid* ble_hid, uint16_t button) {
    if(!ble_hid) {
        return false;
    }

    ble_hid_lock(ble_hid);
    ble_hid->consumer_report.key = button;
    bool result = ble_hid_send_report(
        ble_hid,
        BLE_HID_REPORT_ID_CONSUMER,
        &ble_hid->consumer_report,
        sizeof(ble_hid->consumer_report));
    ble_hid_unlock(ble_hid);
    return result;
}

bool ble_hid_consumer_release(BleHid* ble_hid, uint16_t button) {
    if(!ble_hid) {
        return false;
    }

    ble_hid_lock(ble_hid);
    if(ble_hid->consumer_report.key == button) {
        ble_hid->consumer_report.key = 0;
    }
    bool result = ble_hid_send_report(
        ble_hid,
        BLE_HID_REPORT_ID_CONSUMER,
        &ble_hid->consumer_report,
        sizeof(ble_hid->consumer_report));
    ble_hid_unlock(ble_hid);
    return result;
}

bool ble_hid_consumer_release_all(BleHid* ble_hid) {
    if(!ble_hid) {
        return false;
    }

    ble_hid_lock(ble_hid);
    ble_hid->consumer_report.key = 0;
    bool result = ble_hid_send_report(
        ble_hid,
        BLE_HID_REPORT_ID_CONSUMER,
        &ble_hid->consumer_report,
        sizeof(ble_hid->consumer_report));
    ble_hid_unlock(ble_hid);
    return result;
}

uint8_t ble_hid_get_led_state(BleHid* ble_hid) {
    if(!ble_hid) {
        return 0;
    }

    ble_hid_lock(ble_hid);
    uint8_t led_state = ble_hid->led_state;
    ble_hid_unlock(ble_hid);
    return led_state;
}

bool ble_hid_start_advertising(void) {
    bool accepted = false;

    ble_hid_lock_global();
    if(ble_hid_state.active) {
        ESP_LOGI(TAG, "start_advertising requested");
        ble_hid_state.advertising_requested = true;
        ble_hid_try_start_advertising_locked();
        accepted = true;
    }
    ble_hid_unlock_global();

    return accepted;
}

void ble_hid_stop_advertising(void) {
    ble_hid_lock_global();
    ESP_LOGI(TAG, "stop_advertising requested");
    ble_hid_state.advertising_requested = false;
    if(ble_hid_state.advertising) {
        ble_gap_adv_stop();
        ble_hid_state.advertising = false;
    }
    ble_hid_unlock_global();
}

bool ble_hid_is_advertising(void) {
    bool advertising = false;

    ble_hid_lock_global();
    advertising = ble_hid_state.advertising_requested && ble_hid_state.advertising &&
                  ble_hid_state.active != NULL && !ble_hid_state.active->connected;
    ble_hid_unlock_global();

    return advertising;
}

bool ble_hid_is_active(void) {
    bool active = false;

    ble_hid_lock_global();
    active = ble_hid_state.active != NULL;
    ble_hid_unlock_global();

    return active;
}

bool ble_hid_remove_pairing(void) {
    /* Remove all bonds known to the NimBLE store (NVS-persisted). */
    ble_addr_t peers[8];
    int num_peers = 0;
    int rc = ble_store_util_bonded_peers(peers, &num_peers, 8);
    if(rc != 0 || num_peers <= 0) return true;
    bool success = true;
    for(int i = 0; i < num_peers; i++) {
        if(ble_gap_unpair(&peers[i]) != 0) {
            success = false;
        }
    }
    return success;
}
