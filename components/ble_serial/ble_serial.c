/**
 * @file ble_serial.c
 * BLE Serial Service — ESP32 implementation on the NimBLE host
 *
 * Registers the Flipper serial GATT service (TX/RX/Flow Control/RPC Status,
 * same UUIDs as the STM32 Flipper Zero) plus the Device Information and
 * Battery services required by the Flipper mobile apps, and drives connectable
 * advertising + pairing. Replaces the previous Bluedroid implementation; the
 * public API in ble_serial.h is unchanged.
 *
 * NimBLE specifics:
 *  - Services are registered while the GATT database is still mutable, via
 *    the furi_ble_stack register hook (see ble_stack.h).
 *  - CCCDs are managed by the stack; subscriptions trigger
 *    BLE_GAP_EVENT_SUBSCRIBE. Values are re-notified with
 *    ble_gatts_chr_updated() to all subscribed peers.
 *  - Bonding is persisted in NVS by the NimBLE store (ble_store_config_init)
 *    — note this is a DIFFERENT NVS namespace than the old Bluedroid bonds, so
 *    existing phones must re-pair once after this migration.
 */

#include "ble_serial.h"
#include <protobuf_version.h>

#include <string.h>
#include <stdlib.h>

#define BLE_SERIAL_STR_HELPER(x) #x
#define BLE_SERIAL_STR(x)        BLE_SERIAL_STR_HELPER(x)

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <esp_err.h>
#include <esp_log.h>
#include <esp_mac.h>

#include <gap.h>
#include <ble_stack.h>
#include <furi_hal_diag.h>

#include <host/ble_hs.h>
#include <host/ble_gap.h>
#include <host/ble_gatt.h>
#include <host/ble_hs_id.h>
#include <host/ble_hs_hci.h>
#include <host/ble_hs_mbuf.h>
#include <host/ble_sm.h>
#include <host/ble_att.h>
#include <host/ble_store.h>
#include <services/gap/ble_svc_gap.h>
#include <services/gatt/ble_svc_gatt.h>
#include <os/os_mbuf.h>

/* Defined in furi_hal_bt.c — bridges BLE events to the BT service */
extern void furi_hal_bt_emit_gap_event(GapEvent event);

/* NVS-backed NimBLE bond store (components/bt .../store/config) */
extern void ble_store_config_init(void);

#define TAG "ble_serial"

#define BLE_SERIAL_ADV_TYPE_FLAGS     0x01
#define BLE_SERIAL_ADV_TYPE_UUID16    0x03
#define BLE_SERIAL_ADV_TYPE_NAME_FULL 0x09
#define BLE_SERIAL_ADV_TYPE_NAME_SHORT 0x08

/* Max bytes in a legacy advertising packet */
#define BLE_SERIAL_ADV_MAX_LEN 31

/* ---- UUIDs ----
 *
 * NimBLE stores 128-bit UUIDs in little-endian order: ble_uuid_flat() memcpy's
 * value[16] straight onto the wire ("most significant byte last", the same
 * convention it uses for put_le16 on 16-bit UUIDs). So each initializer lists
 * the UUID string's bytes REVERSED, starting from the last byte.
 *
 * Getting this backwards advertises a UUID that no client asks for - the Flipper
 * app then fails to find the API-version characteristic and the serial service,
 * reports "outdated firmware" (a null version maps to DEPRECATED_FLIPPER) and
 * never opens an RPC session. These arrays must match the official firmware's
 * byte order exactly. */

/* Service: 8fe5b3d5-2e7f-4a98-2a48-7acc60fe0000 */
static const ble_uuid128_t serial_svc_uuid =
    BLE_UUID128_INIT(0x00, 0x00, 0xfe, 0x60, 0xcc, 0x7a, 0x48, 0x2a,
                     0x98, 0x4a, 0x7f, 0x2e, 0xd5, 0xb3, 0xe5, 0x8f);

/* TX (Flipper->Client): 19ed82ae-ed21-4c9d-4145-228e61fe0000 */
static const ble_uuid128_t serial_tx_uuid =
    BLE_UUID128_INIT(0x00, 0x00, 0xfe, 0x61, 0x8e, 0x22, 0x45, 0x41,
                     0x9d, 0x4c, 0x21, 0xed, 0xae, 0x82, 0xed, 0x19);

/* RX (Client->Flipper): 19ed82ae-ed21-4c9d-4145-228e62fe0000 */
static const ble_uuid128_t serial_rx_uuid =
    BLE_UUID128_INIT(0x00, 0x00, 0xfe, 0x62, 0x8e, 0x22, 0x45, 0x41,
                     0x9d, 0x4c, 0x21, 0xed, 0xae, 0x82, 0xed, 0x19);

/* Flow Control: 19ed82ae-ed21-4c9d-4145-228e63fe0000 */
static const ble_uuid128_t serial_flow_uuid =
    BLE_UUID128_INIT(0x00, 0x00, 0xfe, 0x63, 0x8e, 0x22, 0x45, 0x41,
                     0x9d, 0x4c, 0x21, 0xed, 0xae, 0x82, 0xed, 0x19);

/* RPC Status: 19ed82ae-ed21-4c9d-4145-228e64fe0000 */
static const ble_uuid128_t serial_rpc_uuid =
    BLE_UUID128_INIT(0x00, 0x00, 0xfe, 0x64, 0x8e, 0x22, 0x45, 0x41,
                     0x9d, 0x4c, 0x21, 0xed, 0xae, 0x82, 0xed, 0x19);

/* Standard 16-bit UUIDs (BLE_UUID16_INIT takes the value, not bytes) */
static const ble_uuid16_t dis_svc_uuid = BLE_UUID16_INIT(0x180A);
static const ble_uuid16_t dis_manufacturer_uuid = BLE_UUID16_INIT(0x2A29);
static const ble_uuid16_t dis_hw_revision_uuid = BLE_UUID16_INIT(0x2A27);
static const ble_uuid16_t dis_sw_revision_uuid = BLE_UUID16_INIT(0x2A28);
static const ble_uuid16_t bas_svc_uuid = BLE_UUID16_INIT(0x180F);
static const ble_uuid16_t bas_battery_level_uuid = BLE_UUID16_INIT(0x2A19);

/* Custom Flipper API Version characteristic:
 * 03f6666d-ae5e-47c8-8e1a-5d873eb5a933 */
static const ble_uuid128_t dis_api_version_uuid =
    BLE_UUID128_INIT(0x33, 0xa9, 0xb5, 0x3e, 0x87, 0x5d, 0x1a, 0x8e,
                     0xc8, 0x47, 0x5e, 0xae, 0x6d, 0x66, 0xf6, 0x03);

static const char dis_manufacturer[] = "Flipper Devices Inc.";
static const char dis_hw_revision[] = "ESP32-S3 1.0";
/* Matches the value the upstream ESP32 port advertises (its ble_serial.c).
 * The mobile app reads this as the firmware revision, so reporting a version
 * the app has never shipped for ("2.0.0") invites "unsupported firmware". */
static const char dis_sw_revision[] = "1.4.3";
/* API version format: "major.minor", sent as the raw bytes of this string —
 * the same two-component form the upstream ESP32 port sends.
 *
 * The app compares the components as INTEGERS, so the minor field of "0.25" is
 * twenty-five, not two tenths: 0.25 is a HIGHER version than 0.3 or 0.9. That
 * is why "0.3.0" and "0.9.0" both came back as "Outdated Firmware Version"
 * while official firmware passes — the accepted window is anchored at the
 * official value 0.25, and anything numerically below it is rejected.
 *
 * Any failure to read this characteristic is mapped to 0.0 by the app, which
 * produces the same dialog, so a stale bond or cached GATT database can mimic
 * an outdated firmware too. */
static const char dis_api_version[] =
    BLE_SERIAL_STR(PROTOBUF_MAJOR_VERSION) "." BLE_SERIAL_STR(PROTOBUF_MINOR_VERSION);

/* ---- Characteristic value handles (filled at GATT registration) ---- */
static uint16_t h_tx;
static uint16_t h_rx;
static uint16_t h_flow;
static uint16_t h_rpc;
static uint16_t h_dis_manufacturer;
static uint16_t h_dis_hw;
static uint16_t h_dis_sw;
static uint16_t h_dis_api;
static uint16_t h_battery;

/* ---- Instance ---- */

struct BleSerial {
    SemaphoreHandle_t mutex;
    BleSerialConfig config;
    bool connected;
    uint16_t conn_handle;

    SerialServiceEventCallback event_callback;
    void* event_context;
    uint16_t buff_size;
    uint16_t bytes_ready;

    BleSerialStateCallback state_callback;
    void* state_context;
};

/* ---- Global state ---- */
static struct {
    SemaphoreHandle_t mutex;
    BleSerial* active;
    volatile bool advertising;
    bool advertising_requested;
    bool services_registered;
    uint8_t own_addr_type;
    bool use_random_addr;
    uint8_t random_addr[6];
    /* Current characteristic values (reads return these) */
    uint32_t flow_value_be; /* big-endian, like STM32 REVERSE_BYTES_U32 */
    uint32_t rpc_value;     /* native LE uint32, like STM32 */
    uint8_t battery_level;
    /* Config captured before stack start (needed by the register hook) */
    BleSerialConfig pending;
    uint8_t raw_adv[BLE_SERIAL_ADV_MAX_LEN];
    uint16_t raw_adv_len;
} serial_state = {0};

/* ---- Helpers ---- */

static void serial_lock(BleSerial* s) {
    xSemaphoreTake(s->mutex, portMAX_DELAY);
}
static void serial_unlock(BleSerial* s) {
    xSemaphoreGive(s->mutex);
}
static void serial_lock_global(void) {
    if(serial_state.mutex) xSemaphoreTake(serial_state.mutex, portMAX_DELAY);
}
static void serial_unlock_global(void) {
    if(serial_state.mutex) xSemaphoreGive(serial_state.mutex);
}

static void serial_update_connection(BleSerial* s, bool connected) {
    BleSerialStateCallback cb = NULL;
    void* ctx = NULL;

    serial_lock(s);
    s->connected = connected;
    cb = s->state_callback;
    ctx = s->state_context;
    serial_unlock(s);

    if(cb) cb(connected, ctx);
}

static void serial_make_random_static_addr(uint8_t mac[6]) {
    /* NimBLE infers static-random from the MSB; set the top two bits. */
    mac[5] |= 0xC0;
}

/* ---- GATT service definitions (all three services, registered at
 * stack start while the GATT database is still mutable) ---- */

static int serial_gatt_access(
    uint16_t conn_handle,
    uint16_t attr_handle,
    struct ble_gatt_access_ctxt* ctxt,
    void* arg);

static const struct ble_gatt_svc_def serial_gatt_services[] = {
    /* Serial service */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &serial_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]){ {
            .uuid = &serial_tx_uuid.u,
            .access_cb = serial_gatt_access,
            .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_INDICATE,
            .val_handle = &h_tx,
        }, {
            .uuid = &serial_rx_uuid.u,
            .access_cb = serial_gatt_access,
            .flags =
                BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
            .val_handle = &h_rx,
        }, {
            .uuid = &serial_flow_uuid.u,
            .access_cb = serial_gatt_access,
            .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
            .val_handle = &h_flow,
        }, {
            .uuid = &serial_rpc_uuid.u,
            .access_cb = serial_gatt_access,
            .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY,
            .val_handle = &h_rpc,
        }, {
            0, /* no more characteristics */
        } },
    },
    /* Device Information service (0x180A) — required by the Flipper Android
     * app's FirstPairBleManager. */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &dis_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]){ {
            .uuid = &dis_manufacturer_uuid.u,
            .access_cb = serial_gatt_access,
            .flags = BLE_GATT_CHR_F_READ,
            .val_handle = &h_dis_manufacturer,
        }, {
            .uuid = &dis_hw_revision_uuid.u,
            .access_cb = serial_gatt_access,
            .flags = BLE_GATT_CHR_F_READ,
            .val_handle = &h_dis_hw,
        }, {
            .uuid = &dis_sw_revision_uuid.u,
            .access_cb = serial_gatt_access,
            .flags = BLE_GATT_CHR_F_READ,
            .val_handle = &h_dis_sw,
        }, {
            /* Custom Flipper API Version characteristic inside DIS */
            .uuid = &dis_api_version_uuid.u,
            .access_cb = serial_gatt_access,
            .flags = BLE_GATT_CHR_F_READ,
            .val_handle = &h_dis_api,
        }, {
            0,
        } },
    },
    /* Battery service (0x180F) — required by the Flipper Android app to show
     * DeviceStatus.Connected. */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &bas_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]){ {
            .uuid = &bas_battery_level_uuid.u,
            .access_cb = serial_gatt_access,
            .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
            .val_handle = &h_battery,
        }, {
            0,
        } },
    },
    {
        0, /* no more services */
    },
};

/* ---- GATT access callback (runs on the NimBLE host task) ---- */

static int serial_append_str(struct ble_gatt_access_ctxt* ctxt, const char* s) {
    int rc = os_mbuf_append(ctxt->om, s, strlen(s));
    return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int serial_gatt_access(
    uint16_t conn_handle,
    uint16_t attr_handle,
    struct ble_gatt_access_ctxt* ctxt,
    void* arg) {
    (void)conn_handle;
    (void)arg;

    switch(ctxt->op) {
    case BLE_GATT_ACCESS_OP_READ_CHR:
        if(attr_handle == h_tx || attr_handle == h_rx) {
            /* Matches the Bluedroid behavior: reads return an empty value. */
            return 0;
        } else if(attr_handle == h_flow) {
            uint32_t v = serial_state.flow_value_be;
            int rc = os_mbuf_append(ctxt->om, &v, sizeof(v));
            return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        } else if(attr_handle == h_rpc) {
            uint32_t v = serial_state.rpc_value;
            int rc = os_mbuf_append(ctxt->om, &v, sizeof(v));
            return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        } else if(attr_handle == h_dis_manufacturer) {
            return serial_append_str(ctxt, dis_manufacturer);
        } else if(attr_handle == h_dis_hw) {
            return serial_append_str(ctxt, dis_hw_revision);
        } else if(attr_handle == h_dis_sw) {
            return serial_append_str(ctxt, dis_sw_revision);
        } else if(attr_handle == h_dis_api) {
            /* TEMP diagnostic: proves whether the phone actually reads this
             * characteristic and what it receives (a stale bond can leave the
             * app serving a cached value, which it maps to 0.0). */
            fw_diag_log("GATT api=%.8s", dis_api_version);
            return serial_append_str(ctxt, dis_api_version);
        } else if(attr_handle == h_battery) {
            uint8_t v = serial_state.battery_level;
            int rc = os_mbuf_append(ctxt->om, &v, sizeof(v));
            return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        return BLE_ATT_ERR_UNLIKELY;

    case BLE_GATT_ACCESS_OP_WRITE_CHR: {
        if(attr_handle == h_rx) {
            /* RX data from client. LOGD-level only: this fires per packet on
             * the NimBLE host task. */
            BleSerial* s = serial_state.active;
            if(!s) return BLE_ATT_ERR_UNLIKELY;

            uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
            if(len > BLE_SVC_SERIAL_DATA_LEN_MAX) {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
            uint8_t buf[BLE_SVC_SERIAL_DATA_LEN_MAX];
            uint16_t got = 0;
            int rc = ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof(buf), &got);
            if(rc != 0) return BLE_ATT_ERR_UNLIKELY;

            SerialServiceEventCallback cb = NULL;
            void* ctx = NULL;
            serial_lock(s);
            cb = s->event_callback;
            ctx = s->event_context;
            if(s->bytes_ready >= got) {
                s->bytes_ready -= got;
            } else {
                s->bytes_ready = 0;
            }
            serial_unlock(s);

            uint16_t new_bytes_ready = 0;
            if(cb) {
                SerialServiceEvent ev = {
                    .event = SerialServiceEventTypeDataReceived,
                    .data = {.buffer = buf, .size = got},
                };
                new_bytes_ready = cb(ev, ctx);
            }
            /* Update internal flow tracking. Don't notify here — the
             * STM32 only sends flow notifications via
             * notify_buffer_is_empty. */
            if(new_bytes_ready > 0) {
                serial_lock(s);
                s->bytes_ready = new_bytes_ready;
                serial_unlock(s);
            }
            return 0;
        } else if(attr_handle == h_rpc) {
            uint32_t val = 0;
            if(OS_MBUF_PKTLEN(ctxt->om) >= 4) {
                ble_hs_mbuf_to_flat(ctxt->om, &val, sizeof(val), NULL);
                serial_state.rpc_value = val;
                ESP_LOGI(TAG, "RPC Status write: 0x%08lx", (unsigned long)val);
                if(val == FuriHalBtSerialRpcStatusNotActive) {
                    BleSerial* s = serial_state.active;
                    SerialServiceEventCallback cb = NULL;
                    void* ctx = NULL;
                    if(s) {
                        serial_lock(s);
                        cb = s->event_callback;
                        ctx = s->event_context;
                        serial_unlock(s);
                    }
                    if(cb) {
                        SerialServiceEvent ev = {
                            .event = SerialServiceEventTypesBleResetRequest,
                        };
                        cb(ev, ctx);
                    }
                }
            }
            return 0;
        }
        return BLE_ATT_ERR_UNLIKELY;
    }

    default:
        return BLE_ATT_ERR_UNLIKELY;
    }
}

/* ---- Advertising ---- */

static bool serial_append_adv_field(
    uint8_t* raw,
    size_t* offset,
    uint8_t type,
    const void* payload,
    size_t len) {
    if(*offset + len + 2 > BLE_SERIAL_ADV_MAX_LEN) return false;
    raw[*offset] = len + 1;
    raw[*offset + 1] = type;
    if(len && payload) memcpy(&raw[*offset + 2], payload, len);
    *offset += len + 2;
    return true;
}

/* Built once at sync time (device name is known by then). */
static void serial_build_adv_data(const char* device_name) {
    /* General discoverable, BR/EDR not supported (same as before) */
    const uint8_t adv_flags = 0x02 | 0x04;
    size_t name_len = strlen(device_name);
    uint8_t raw[BLE_SERIAL_ADV_MAX_LEN] = {0};
    size_t raw_len = 0;

    serial_append_adv_field(raw, &raw_len, BLE_SERIAL_ADV_TYPE_FLAGS, &adv_flags, 1);

    /* Advertise 16-bit UUID 0x3080 (same as STM32 — this is what qFlipper and
     * the mobile apps scan for). */
    const uint8_t svc_uuid16[] = {0x80, 0x30}; /* 0x3080 little-endian */
    serial_append_adv_field(raw, &raw_len, BLE_SERIAL_ADV_TYPE_UUID16, svc_uuid16, 2);

    /* Try to fit the device name */
    size_t adv_name_len = name_len;
    while(adv_name_len > 0 &&
          !serial_append_adv_field(
              raw,
              &raw_len,
              (adv_name_len == name_len) ? BLE_SERIAL_ADV_TYPE_NAME_FULL :
                                            BLE_SERIAL_ADV_TYPE_NAME_SHORT,
              device_name,
              adv_name_len)) {
        adv_name_len--;
    }

    serial_lock_global();
    memcpy(serial_state.raw_adv, raw, raw_len);
    serial_state.raw_adv_len = raw_len;
    serial_unlock_global();

    ESP_LOGI(TAG, "adv data: name_len=%u adv_name_len=%u raw_len=%u",
        (unsigned)name_len, (unsigned)adv_name_len, (unsigned)raw_len);
}

static int serial_gap_event(struct ble_gap_event* event, void* arg);

static void serial_try_start_advertising_locked(void) {
    if(!serial_state.advertising_requested) return;
    if(serial_state.advertising) return;
    if(!serial_state.active) return;
    if(serial_state.active->connected) return;
    if(!serial_state.raw_adv_len) return;

    struct ble_gap_adv_params adv_params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
        /* 0x20..0x40 units of 0.625 ms — same as the Bluedroid setup */
        .itvl_min = 0x20,
        .itvl_max = 0x40,
        .channel_map = BLE_GAP_ADV_DFLT_CHANNEL_MAP,
    };

    int rc = ble_gap_adv_start(
        serial_state.own_addr_type, NULL, BLE_HS_FOREVER, &adv_params, serial_gap_event, NULL);
    if(rc == 0) {
        serial_state.advertising = true;
        ESP_LOGI(TAG, "advertising started");
    } else {
        ESP_LOGE(TAG, "ble_gap_adv_start failed: %d", rc);
    }
}

/* ---- Stack hooks (see ble_stack.h) ---- */

static void serial_apply_security_config(const BleSerialConfig* config) {
    /* Same security posture as the Bluedroid implementation:
     *  - Legacy pairing (no Secure Connections) with MITM: SC forces Numeric
     *    Comparison when the phone's IO is DisplayYesNo, but the Flipper app
     *    expects Passkey Entry (PIN display -> user enters on phone).
     *    sm_sc=0 + DISPLAY_ONLY/KEYBOARD_ONLY -> Passkey Entry.
     *  - Bond + distribute ENC and ID keys, MITM required, key size 16
     *    (NimBLE default).
     */
    switch(config->pairing) {
    case BleSerialPairingDisplayOnly:
        ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_DISP_ONLY;
        break;
    case BleSerialPairingInputOnly:
        ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_KEYBOARD_ONLY;
        break;
    case BleSerialPairingPinCodeVerifyYesNo:
    default:
        ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_DISP_YES_NO;
        break;
    }
    ble_hs_cfg.sm_bonding = config->bonding ? 1 : 0;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 0; /* legacy pairing -> Passkey Entry */
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
}

static int serial_register_services(void* context) {
    (void)context;
    if(serial_state.services_registered) return 0;

    /* ble_svc_gap_init / ble_svc_gatt_init return void in IDF 5.4.1's NimBLE. */
    ble_svc_gap_init();
    ble_svc_gatt_init();

    int rc = ble_gatts_count_cfg(serial_gatt_services);
    if(rc != 0) return rc;
    rc = ble_gatts_add_svcs(serial_gatt_services);
    if(rc != 0) return rc;

    serial_apply_security_config(&serial_state.pending);
    ble_svc_gap_device_name_set(serial_state.pending.device_name);

    /* Same ATT MTU the Bluedroid build negotiated (486 + 3 overhead). */
    rc = ble_att_set_preferred_mtu(BLE_SVC_SERIAL_DATA_LEN_MAX + 3);
    if(rc != 0) return rc;

    serial_state.services_registered = true;
    return 0;
}

static void serial_on_sync(void* context) {
    (void)context;
    if(serial_state.use_random_addr) {
        uint8_t mac[6];
        memcpy(mac, serial_state.random_addr, 6);
        serial_make_random_static_addr(mac);
        int rc = ble_hs_id_set_rnd(mac);
        if(rc == 0) {
            serial_state.own_addr_type = BLE_OWN_ADDR_RANDOM;
        } else {
            ESP_LOGE(TAG, "ble_hs_id_set_rnd failed: %d", rc);
            serial_state.own_addr_type = BLE_OWN_ADDR_PUBLIC;
        }
    } else {
        serial_state.own_addr_type = BLE_OWN_ADDR_PUBLIC;
    }

    serial_build_adv_data(serial_state.pending.device_name);
    int rc = ble_gap_adv_set_data(serial_state.raw_adv, serial_state.raw_adv_len);
    if(rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_set_data failed: %d", rc);
        serial_state.raw_adv_len = 0;
    }
}

static const FuriBleStackHooks serial_stack_hooks = {
    .register_services = serial_register_services,
    .on_sync = serial_on_sync,
};

/* ---- GAP event callback (runs on the NimBLE host task) ---- */

static int serial_gap_event(struct ble_gap_event* event, void* arg) {
    (void)arg;
    BleSerial* s = serial_state.active;
    switch(event->type) {
    case BLE_GAP_EVENT_CONNECT:
        serial_lock_global();
        serial_state.advertising = false;
        serial_unlock_global();
        if(event->connect.status == 0 && s) {
            serial_lock(s);
            s->conn_handle = event->connect.conn_handle;
            serial_unlock(s);
            serial_update_connection(s, true);
            GapEvent gap_ev = {.type = GapEventTypeConnected};
            furi_hal_bt_emit_gap_event(gap_ev);
            /* Request encryption with MITM — triggers pairing (Passkey Entry
             * with legacy pairing), same as the Bluedroid path. */
            int rc = ble_gap_security_initiate(event->connect.conn_handle);
            if(rc != 0) {
                ESP_LOGW(TAG, "security initiate failed: %d", rc);
            }
        } else {
            if(event->connect.status != 0) {
                ESP_LOGE(TAG, "connect failed, status=%d", event->connect.status);
            }
            /* Restart advertising (e.g. connection dropped before we saw it) */
            serial_lock_global();
            serial_try_start_advertising_locked();
            serial_unlock_global();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        fw_diag_log("GAP disc r=0x%x", (unsigned)event->disconnect.reason);
        ESP_LOGI(TAG, "disconnected, reason=0x%x", event->disconnect.reason);
        if(s) {
            serial_update_connection(s, false);
        }
        GapEvent gap_ev = {.type = GapEventTypeDisconnected};
        furi_hal_bt_emit_gap_event(gap_ev);
        serial_lock_global();
        serial_try_start_advertising_locked();
        serial_unlock_global();
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        serial_lock_global();
        serial_state.advertising = false;
        serial_try_start_advertising_locked();
        serial_unlock_global();
        return 0;

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "MTU=%d", event->mtu.value);
        if(s && s->connected) {
            GapEvent gap_ev = {
                .type = GapEventTypeUpdateMTU,
                .data.max_packet_size = (event->mtu.value > 3) ? (event->mtu.value - 3) : 0,
            };
            furi_hal_bt_emit_gap_event(gap_ev);
        }
        return 0;

    case BLE_GAP_EVENT_NOTIFY_TX:
        /* Indication confirmed on the TX characteristic == DataSent.
         * Flow Control and RPC Status are notifications (indication==0) and
         * are ignored here, matching the Bluedroid CONF filtering. */
        if(event->notify_tx.indication && event->notify_tx.attr_handle == h_tx &&
           event->notify_tx.status == BLE_HS_EDONE) {
            if(s) {
                SerialServiceEventCallback cb = NULL;
                void* ctx = NULL;
                serial_lock(s);
                cb = s->event_callback;
                ctx = s->event_context;
                serial_unlock(s);
                if(cb) {
                    SerialServiceEvent ev = {.event = SerialServiceEventTypeDataSent};
                    cb(ev, ctx);
                }
            }
        }
        return 0;

    case BLE_GAP_EVENT_SUBSCRIBE:
        /* A phone can subscribe after encryption and miss the initial state. */
        if(event->subscribe.cur_notify && !event->subscribe.prev_notify &&
           (event->subscribe.attr_handle == h_flow || event->subscribe.attr_handle == h_rpc)) {
            ble_gatts_chr_updated(event->subscribe.attr_handle);
        }
        return 0;

    case BLE_GAP_EVENT_ENC_CHANGE: {
        int status = event->enc_change.status;
        ESP_LOGI(TAG, "encryption change, status=%d", status);
        if(status == 0 || status == BLE_HS_ENOTCONN) {
            /* After pairing/encryption completes, re-send Flow Control and
             * RPC Status to all subscribed peers (the notifications sent at
             * connection time are typically lost because the client has not
             * subscribed to the CCCDs yet). Matches the Bluedroid AUTH_CMPL
             * re-send. */
            ble_gatts_chr_updated(h_flow);
            ble_gatts_chr_updated(h_rpc);
        }
        return 0;
    }

    case BLE_GAP_EVENT_PASSKEY_ACTION: {
        struct ble_sm_io pkey = {0};
        pkey.action = event->passkey.params.action;
        switch(pkey.action) {
        case BLE_SM_IOACT_DISP:
            /* Generate a random 6-digit passkey and display it on the
             * Flipper, like the STM32/Bluedroid behavior. */
            ble_hs_hci_util_rand(&pkey.passkey, sizeof(pkey.passkey));
            pkey.passkey %= 1000000;
            ESP_LOGI(TAG, "passkey notify: %06lu", (unsigned long)pkey.passkey);
            {
                GapEvent gap_ev = {
                    .type = GapEventTypePinCodeShow,
                    .data.pin_code = pkey.passkey,
                };
                furi_hal_bt_emit_gap_event(gap_ev);
            }
            break;
        case BLE_SM_IOACT_NUMCMP:
            ESP_LOGI(TAG, "numeric comparison: %06lu",
                (unsigned long)event->passkey.params.numcmp);
            {
                GapEvent gap_ev = {
                    .type = GapEventTypePinCodeShow,
                    .data.pin_code = event->passkey.params.numcmp,
                };
                furi_hal_bt_emit_gap_event(gap_ev);
            }
            /* Auto-confirm (same as the Bluedroid NC auto-accept). */
            pkey.numcmp_accept = 1;
            break;
        case BLE_SM_IOACT_INPUT:
            /* Peer displays the passkey; this device has no input method, so
             * accept 000000 (kept for parity with the old InputOnly mode). */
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

    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        /* New pairing for an already-bonded peer: delete the old bond and
         * accept the new one (mirrors the Bluedroid bond replacement). */
        struct ble_gap_conn_desc desc;
        if(ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
            ble_gap_unpair(&desc.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }

    default:
        return 0;
    }
}

/* ---- Public API ---- */

void ble_serial_get_default_mac(uint8_t mac[6]) {
    esp_read_mac(mac, ESP_MAC_BT);
}

BleSerial* ble_serial_alloc(const BleSerialConfig* config) {
    if(!config) return NULL;

    if(!serial_state.mutex) {
        serial_state.mutex = xSemaphoreCreateMutex();
        if(!serial_state.mutex) return NULL;
    }

    serial_lock_global();
    if(serial_state.active) {
        serial_unlock_global();
        return NULL;
    }
    memcpy(&serial_state.pending, config, sizeof(serial_state.pending));
    serial_state.advertising = false;
    serial_state.advertising_requested = false;
    serial_state.flow_value_be = 0;
    serial_state.rpc_value = FuriHalBtSerialRpcStatusNotActive;
    serial_state.battery_level = 100;
    serial_state.use_random_addr = false;
    {
        static const uint8_t zero[6] = {0};
        if(memcmp(config->mac, zero, 6) != 0) {
            serial_state.use_random_addr = true;
            memcpy(serial_state.random_addr, config->mac, 6);
        }
    }
    serial_unlock_global();

    ESP_LOGI(TAG, "alloc name=%s bonding=%d pairing=%d",
        config->device_name, config->bonding, config->pairing);

    /* Bring up controller + NimBLE host and register the serial services.
     * The heap gate (BT_MIN_FREE_INTERNAL) must already have been checked by
     * the BT service before reaching here — OOM inside IDF aborts. */
    if(!furi_ble_stack_start(&serial_stack_hooks, NULL)) {
        ESP_LOGE(TAG, "BLE stack start failed");
        return NULL;
    }

    BleSerial* serial = calloc(1, sizeof(BleSerial));
    if(!serial) return NULL;

    serial->mutex = xSemaphoreCreateMutex();
    if(!serial->mutex) {
        free(serial);
        return NULL;
    }

    memcpy(&serial->config, config, sizeof(serial->config));
    serial->bytes_ready = 0;

    serial_lock_global();
    serial_state.active = serial;
    serial_unlock_global();

    return serial;
}

void ble_serial_free(BleSerial* serial) {
    if(!serial) return;

    serial_lock_global();
    if(serial_state.advertising) {
        ble_gap_adv_stop();
        serial_state.advertising = false;
    }
    serial_state.advertising_requested = false;
    if(serial_state.active == serial) serial_state.active = NULL;
    serial_unlock_global();

    /* Terminate an open connection: the DISCONNECT event arrives later on the
     * host task and is ignored (active already NULL). */
    serial_lock(serial);
    bool connected = serial->connected;
    uint16_t conn_handle = serial->conn_handle;
    serial_unlock(serial);
    if(connected) {
        ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }

    if(serial->mutex) vSemaphoreDelete(serial->mutex);
    free(serial);
}

void ble_serial_reset_initialized(void) {
    /* Called by the BT service after a full stack teardown: our services are
     * gone with the host, so the next alloc must re-register them. */
    if(!serial_state.mutex) {
        serial_state.services_registered = false;
        return;
    }
    serial_lock_global();
    serial_state.services_registered = false;
    serial_state.advertising = false;
    serial_state.advertising_requested = false;
    serial_state.raw_adv_len = 0;
    serial_unlock_global();
}

void ble_serial_set_state_callback(BleSerial* serial, BleSerialStateCallback callback, void* context) {
    if(!serial) return;
    serial_lock(serial);
    serial->state_callback = callback;
    serial->state_context = context;
    bool connected = serial->connected;
    serial_unlock(serial);
    if(callback) callback(connected, context);
}

bool ble_serial_is_connected(BleSerial* serial) {
    if(!serial) return false;
    serial_lock(serial);
    bool c = serial->connected;
    serial_unlock(serial);
    return c;
}

void ble_serial_set_event_callback(
    BleSerial* serial,
    uint16_t buff_size,
    SerialServiceEventCallback callback,
    void* context) {
    if(!serial) return;

    serial_lock(serial);
    serial->event_callback = callback;
    serial->event_context = context;
    serial->buff_size = buff_size;
    serial->bytes_ready = buff_size;
    serial_unlock(serial);

    /* Update flow control characteristic (big-endian, like STM32) and
     * re-notify all subscribed peers. */
    serial_lock_global();
    serial_state.flow_value_be = __builtin_bswap32((uint32_t)buff_size);
    serial_unlock_global();
    ble_gatts_chr_updated(h_flow);
}

bool ble_serial_tx(BleSerial* serial, uint8_t* data, uint16_t size) {
    if(!serial || !data || size == 0) return false;

    serial_lock(serial);
    bool connected = serial->connected;
    uint16_t conn_handle = serial->conn_handle;
    serial_unlock(serial);

    if(!connected || !h_tx) return false;

    /* Send as an indication. The client's confirm arrives as
     * BLE_GAP_EVENT_NOTIFY_TX (status BLE_HS_EDONE) -> DataSent. */
    struct os_mbuf* om = ble_hs_mbuf_from_flat(data, size);
    if(!om) return false;
    int rc = ble_gatts_indicate_custom(conn_handle, h_tx, om);
    return rc == 0;
}

void ble_serial_set_rpc_active(BleSerial* serial, FuriHalBtSerialRpcStatus status) {
    if(!serial) return;

    /* RPC Status is sent as native LE uint32 (no byte-swap), matching STM32
     * behavior. Flow Control uses big-endian, but RPC Status does not. */
    serial_lock_global();
    serial_state.rpc_value = (uint32_t)status;
    serial_unlock_global();
    ble_gatts_chr_updated(h_rpc);
}

void ble_serial_notify_buffer_is_empty(BleSerial* serial) {
    if(!serial) return;

    /* Match STM32: only send flow control update when buffer was fully
     * consumed */
    serial_lock(serial);
    bool was_empty = (serial->bytes_ready == 0);
    if(was_empty) {
        serial->bytes_ready = serial->buff_size;
    }
    serial_unlock(serial);

    if(was_empty) {
        serial_lock_global();
        serial_state.flow_value_be = __builtin_bswap32((uint32_t)serial->buff_size);
        serial_unlock_global();
        ble_gatts_chr_updated(h_flow);
    }
}

bool ble_serial_start_advertising(void) {
    bool accepted = false;
    serial_lock_global();
    if(serial_state.active) {
        serial_state.advertising_requested = true;
        serial_try_start_advertising_locked();
        accepted = true;
    } else {
        ESP_LOGW(TAG, "ble_serial_start_advertising: no active instance!");
    }
    serial_unlock_global();
    return accepted;
}

void ble_serial_stop_advertising(void) {
    serial_lock_global();
    serial_state.advertising_requested = false;
    if(serial_state.advertising) {
        ble_gap_adv_stop();
        serial_state.advertising = false;
    }
    serial_unlock_global();
}

bool ble_serial_is_advertising(void) {
    bool adv = false;
    serial_lock_global();
    adv = serial_state.advertising_requested && serial_state.advertising &&
          serial_state.active && !serial_state.active->connected;
    serial_unlock_global();
    return adv;
}

bool ble_serial_is_active(void) {
    bool active = false;
    serial_lock_global();
    active = serial_state.active != NULL;
    serial_unlock_global();
    return active;
}

bool ble_serial_remove_pairing(void) {
    /* Remove all bonds known to the NimBLE store (NVS-persisted). */
    ble_addr_t peers[8];
    int num_peers = 0;
    int rc = ble_store_util_bonded_peers(peers, &num_peers, 8);
    if(rc != 0 || num_peers <= 0) return true;
    bool ok = true;
    for(int i = 0; i < num_peers; i++) {
        if(ble_gap_unpair(&peers[i]) != 0) ok = false;
    }
    return ok;
}
