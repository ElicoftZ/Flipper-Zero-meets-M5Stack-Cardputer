#include "ble_walk_hal.h"

#include <esp_bt.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <furi.h>
#include <btshim.h>
#include <string.h>

#include <ble_stack.h>
#include <host/ble_gap.h>
#include <host/ble_hs.h>
#include <host/ble_gatt.h>
#include <host/ble_hs_mbuf.h>
#include <os/os_mbuf.h>

/* See ble_spam_hal.c for the measured reality: a running controller costs only
 * ~36 KB and the first-boot host init costs a one-time ~13 KB, so after any
 * BLE session the floor is ~60 KB. The old 72 KB gate could never clear that
 * floor again, so walk/tracker/race were permanently "not enough RAM" once spam
 * (or a prior walk) had run. Match spam's 54 KB. Walk also runs a GATT *client*
 * (discovery allocates more than spam's advertising), so the "HAL ready
 * free=..." log is left in to confirm walk keeps enough runtime headroom; raise
 * this if discovery is seen to OOM. */
#define BLE_WALK_MIN_FREE_INTERNAL (54 * 1024)

#define TAG "BleWalkHal"

static BleWalkDevice s_devices[BLE_WALK_MAX_DEVICES];
static uint16_t s_device_count = 0;
static volatile bool s_scanning = false;
static volatile bool s_disc_active = false;

static BleWalkService s_services[BLE_WALK_MAX_SERVICES];
static uint16_t s_service_count = 0;
static volatile bool s_services_ready = false;

static BleWalkChar s_chars[BLE_WALK_MAX_CHARS];
static uint16_t s_char_count = 0;
static volatile bool s_chars_ready = false;

static uint8_t s_read_buf[BLE_WALK_MAX_VALUE_LEN];
static uint16_t s_read_len = 0;
static volatile bool s_read_ready = false;
static volatile uint8_t s_read_status = 0;

static uint16_t s_conn_handle = 0;
static volatile bool s_connected = false;
static bool s_hal_started = false;
static esp_bd_addr_t s_last_connect_addr;

/* Stack bring-up hooks: walk registers no GATT services (it is a client).
 * furi_ble_stack_start() is idempotent and keeps bonds in NVS. */
static const FuriBleStackHooks walk_stack_hooks = {0};

// ---------------------------------------------------------------------------
// Discovery callback — scanning
// ---------------------------------------------------------------------------

static int walk_disc_event(struct ble_gap_event* event, void* arg) {
    (void)arg;
    if(event->type == BLE_GAP_EVENT_DISC) {
        const struct ble_gap_disc_desc* d = &event->disc;

        /* d->data is the adv payload, or the scan-response payload when
         * d->event_type == BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP (NimBLE reports
         * adv and scan response as separate events; Bluedroid merged both
         * into one ble_adv buffer). */
        bool is_scan_rsp = (d->event_type == BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP);

        // Parse name from AD data
        char parsed_name[32] = "";
        {
            const uint8_t* adv = d->data;
            uint8_t adv_len = d->length_data;
            uint8_t pos = 0;
            while(pos < adv_len) {
                uint8_t len = adv[pos];
                if(len == 0 || pos + len >= adv_len) break;
                uint8_t type = adv[pos + 1];
                if(type == 0x09 || type == 0x08) {
                    uint8_t name_len = len - 1;
                    if(name_len > 31) name_len = 31;
                    memcpy(parsed_name, &adv[pos + 2], name_len);
                    parsed_name[name_len] = '\0';
                    break;
                }
                pos += len + 1;
            }
        }

        esp_bd_addr_t addr;
        ble_compat_addr_from_nimble(addr, &d->addr);
        esp_ble_addr_type_t addr_type = (esp_ble_addr_type_t)d->addr.type;

        // Check if device already in list. Match the address type too: a public
        // and a random address can carry the same six bytes and are different
        // devices (the detector already compares both).
        int found = -1;
        for(int i = 0; i < s_device_count; i++) {
            if(s_devices[i].addr_type == addr_type &&
               memcmp(s_devices[i].addr, addr, 6) == 0) {
                found = i;
                break;
            }
        }

        if(found >= 0) {
            BleWalkDevice* dev = &s_devices[found];
            dev->rssi = d->rssi;
            if(dev->name[0] == '\0' && parsed_name[0] != '\0') {
                strncpy(dev->name, parsed_name, 31);
                dev->name[31] = '\0';
            }
            if(is_scan_rsp) {
                // Update raw scan response data
                dev->scan_rsp_len = d->length_data;
                if(dev->scan_rsp_len > 31) dev->scan_rsp_len = 31;
                memcpy(dev->scan_rsp_data, d->data, dev->scan_rsp_len);
            } else {
                // Update raw AD data
                dev->adv_data_len = d->length_data;
                if(dev->adv_data_len > 31) dev->adv_data_len = 31;
                memcpy(dev->adv_data, d->data, dev->adv_data_len);
            }
        } else if(s_device_count < BLE_WALK_MAX_DEVICES) {
            BleWalkDevice* dev = &s_devices[s_device_count];
            memcpy(dev->addr, addr, 6);
            dev->addr_type = addr_type;
            dev->rssi = d->rssi;
            strncpy(dev->name, parsed_name, 31);
            dev->name[31] = '\0';

            if(is_scan_rsp) {
                dev->adv_data_len = 0;
                dev->scan_rsp_len = d->length_data;
                if(dev->scan_rsp_len > 31) dev->scan_rsp_len = 31;
                memcpy(dev->scan_rsp_data, d->data, dev->scan_rsp_len);
            } else {
                // Store raw AD data for cloning
                dev->adv_data_len = d->length_data;
                if(dev->adv_data_len > 31) dev->adv_data_len = 31;
                memcpy(dev->adv_data, d->data, dev->adv_data_len);
                dev->scan_rsp_len = 0;
            }

            s_device_count++;
        }
    } else if(event->type == BLE_GAP_EVENT_DISC_COMPLETE) {
        s_disc_active = false;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Connection GAP callback (runs on the NimBLE host task)
// ---------------------------------------------------------------------------

static int walk_gap_event(struct ble_gap_event* event, void* arg) {
    (void)arg;
    switch(event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if(event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            s_connected = true;
            /* Mirror the old esp_ble_gattc_send_mtu_req(): exchange MTU right
             * after connecting so reads/writes can use the larger payloads. */
            int rc = ble_gattc_exchange_mtu(s_conn_handle, NULL, NULL);
            if(rc != 0) {
                ESP_LOGW(TAG, "MTU exchange failed: %d", rc);
            }
        } else {
            ESP_LOGW(TAG, "connect failed, status=%d", event->connect.status);
            s_connected = false;
        }
        break;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "disconnected, reason=%d", event->disconnect.reason);
        s_connected = false;
        break;

    case BLE_GAP_EVENT_NOTIFY_RX:
        /* Walk does not subscribe; peer-initiated notifications are ignored
         * (the NimBLE host frees the mbuf after this callback). */
        break;

    default:
        break;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// GATT client callbacks — service/char discovery, read/write
// ---------------------------------------------------------------------------

static int walk_disc_svc_cb(uint16_t conn_handle, const struct ble_gatt_error* error,
                            const struct ble_gatt_svc* service, void* arg) {
    (void)conn_handle;
    (void)arg;
    if(error == NULL) {
        if(s_service_count < BLE_WALK_MAX_SERVICES) {
            BleWalkService* svc = &s_services[s_service_count];
            ble_compat_uuid_from_nimble(&svc->uuid, &service->uuid);
            svc->start_handle = service->start_handle;
            svc->end_handle = service->end_handle;
            s_service_count++;
        }
    } else {
        /* BLE_HS_EDONE = discovery finished */
        s_services_ready = true;
        ESP_LOGI(TAG, "Service discovery complete: %d services (status=%d)",
                 s_service_count, error->status);
    }
    return 0;
}

static int walk_disc_chr_cb(uint16_t conn_handle, const struct ble_gatt_error* error,
                            const struct ble_gatt_chr* chr, void* arg) {
    (void)conn_handle;
    (void)arg;
    if(error == NULL) {
        if(s_char_count < BLE_WALK_MAX_CHARS) {
            BleWalkChar* c = &s_chars[s_char_count];
            ble_compat_uuid_from_nimble(&c->uuid, &chr->uuid);
            c->handle = chr->val_handle;
            c->properties = chr->properties;
            s_char_count++;
        }
    } else {
        s_chars_ready = true;
        ESP_LOGI(TAG, "Found %d characteristics (status=%d)", s_char_count, error->status);
    }
    return 0;
}

static int walk_read_cb(uint16_t conn_handle, const struct ble_gatt_error* error,
                        struct ble_gatt_attr* attr, void* arg) {
    (void)conn_handle;
    (void)arg;
    if(error == NULL) {
        uint16_t len = OS_MBUF_PKTLEN(attr->om);
        if(len > BLE_WALK_MAX_VALUE_LEN) len = BLE_WALK_MAX_VALUE_LEN;
        os_mbuf_copydata(attr->om, 0, len, s_read_buf);
        s_read_len = len;
        s_read_status = 0;
    } else {
        s_read_len = 0;
        s_read_status = (error->status == BLE_HS_EDONE) ? 0 : (uint8_t)error->status;
    }
    s_read_ready = true;
    return 0;
}

static int walk_write_cb(uint16_t conn_handle, const struct ble_gatt_error* error,
                         struct ble_gatt_attr* attr, void* arg) {
    (void)conn_handle;
    (void)attr;
    (void)arg;
    ESP_LOGI(TAG, "Write complete: status=%d",
             error ? error->status : 0);
    return 0;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

bool ble_walk_hal_start(void) {
    if(s_hal_started) {
        ESP_LOGI(TAG, "BLE Walk HAL already started");
        return true;
    }

    // WiFi released the BLE controller's RAM this boot — it cannot be re-inited
    // until reboot. Refuse cleanly; the radio needs a reboot to come back.
    if(bt_is_mem_released()) {
        ESP_LOGE(TAG, "BLE controller RAM was released for WiFi; reboot to use BLE");
        return false;
    }

    ESP_LOGI(TAG, "Starting BLE Walk HAL...");

    Bt* bt = furi_record_open(RECORD_BT);
    bt_stop_stack(bt);
    furi_record_close(RECORD_BT);
    /* bt_stop_stack() is synchronous; the old fixed furi_delay_ms(100) covered
     * nothing. Bounded poll for the state the memory gate below reads. */
    bt_wait_radio_idle(500);

    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if(free_internal < BLE_WALK_MIN_FREE_INTERNAL) {
        ESP_LOGE(
            TAG,
            "Not enough RAM for BLE walk: %u free, need >= %u",
            (unsigned)free_internal,
            (unsigned)BLE_WALK_MIN_FREE_INTERNAL);
        return false;
    }

    /* Bring up controller + NimBLE host (replaces the old controller init /
     * bluedroid init / GATTC app-register chain; NimBLE clients need no
     * registration — each procedure carries its own callback). */
    if(!furi_ble_stack_start(&walk_stack_hooks, NULL)) {
        ESP_LOGE(TAG, "BLE stack start failed");
        return false;
    }

    // Reset state
    s_device_count = 0;
    s_scanning = false;
    s_disc_active = false;
    s_connected = false;

    s_hal_started = true;
    ESP_LOGI(TAG, "BLE Walk HAL ready (free=%u)", (unsigned)free_internal);
    return true;
}

void ble_walk_hal_stop(void) {
    ESP_LOGI(TAG, "Stopping BLE Walk HAL...");

    if(s_connected) {
        ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        furi_delay_ms(100);
    }
    if(s_disc_active) {
        ble_gap_disc_cancel();
        furi_delay_ms(50);
    }
    s_connected = false;
    s_disc_active = false;
    s_scanning = false;

    /* Centralized teardown with bounded status polling; this also fixes the
     * old dead "deinit when already IDLE" branch that left the controller
     * INITED (RAM not reclaimed) on this path. */
    bt_radio_teardown(1000);

    Bt* bt = furi_record_open(RECORD_BT);
    bt_start_stack(bt);
    furi_record_close(RECORD_BT);

    s_hal_started = false;
    ESP_LOGI(TAG, "BLE Walk HAL stopped");
}

// ---------------------------------------------------------------------------
// Scanning
// ---------------------------------------------------------------------------

bool ble_walk_hal_start_scan(void) {
    // Preserve the existing device list — the scan keeps populating it. On
    // first start after ble_walk_hal_start() the list is already empty (HAL
    // init zeroes it), so no explicit clear is needed here. Callers that
    // want a fresh list can call ble_walk_hal_clear_devices() first.
    if(s_disc_active) return true;

    /* Another BLE scene (the tracker scan) can leave a discovery of its own
     * running. ble_gap_disc() then returns BLE_HS_EALREADY and this callback
     * would never fire, so the list would stay empty with no error. Take the
     * procedure over instead of failing. */
    if(ble_gap_disc_active()) ble_gap_disc_cancel();

    /* Active scan, all devices, 50 ms interval / 30 ms window — same as the
     * old esp_ble_scan_params. BLE_HS_FOREVER: runs until
     * ble_walk_hal_stop_scan(). */
    struct ble_gap_disc_params disc_params = {
        .itvl = 0x50,           // 50 ms
        .window = 0x30,         // 30 ms
        .filter_policy = 0,     // BLE_HCI_SCAN_FILT_NO_WL
        .limited = 0,
        .passive = 0,           // BLE_SCAN_TYPE_ACTIVE
        .filter_duplicates = 0,
    };

    int rc = ble_gap_disc(BLE_OWN_ADDR_PUBLIC, BLE_HS_FOREVER, &disc_params,
                          walk_disc_event, NULL);
    if(rc != 0) {
        ESP_LOGE(TAG, "ble_gap_disc: %d", rc);
        return false;
    }
    s_disc_active = true;
    s_scanning = true;
    return true;
}

void ble_walk_hal_stop_scan(void) {
    if(s_disc_active || ble_gap_disc_active()) {
        /* ble_gap_disc_cancel() disables scanning synchronously and clears the
         * host state, but it does NOT emit BLE_GAP_EVENT_DISC_COMPLETE, so the
         * shadow flag has to be cleared here. Leaving it set made start_scan()
         * below return early and scanning silently never resumed, and the old
         * poll always burned its full 100 ms waiting for an event that never
         * came. */
        ble_gap_disc_cancel();
    }
    s_disc_active = false;
    s_scanning = false;
}

bool ble_walk_hal_is_scanning(void) {
    return s_scanning;
}

BleWalkDevice* ble_walk_hal_get_devices(uint16_t* count) {
    *count = s_device_count;
    return s_devices;
}

// ---------------------------------------------------------------------------
// GATT Client
// ---------------------------------------------------------------------------

bool ble_walk_hal_connect(BleWalkDevice* device, volatile bool* abort_flag) {
    ble_walk_hal_stop_scan();
    furi_delay_ms(100);

    s_connected = false;
    s_service_count = 0;
    s_services_ready = false;

    memcpy(s_last_connect_addr, device->addr, 6);

    ESP_LOGI(TAG, "Connecting to %02X:%02X:%02X:%02X:%02X:%02X (type=%d, name='%s')",
             device->addr[0], device->addr[1], device->addr[2],
             device->addr[3], device->addr[4], device->addr[5],
             device->addr_type, device->name);

    ble_addr_t peer;
    ble_compat_addr_to_nimble(&peer, device->addr);
    peer.type = (uint8_t)device->addr_type;

    /* No stack-level timeout: the caller polls and can abort (the old code
     * also used its own 4 s polling loop). */
    int rc = ble_gap_connect(BLE_OWN_ADDR_PUBLIC, &peer, 0, NULL, walk_gap_event, NULL);
    if(rc != 0) {
        ESP_LOGE(TAG, "ble_gap_connect: %d", rc);
        return false;
    }

    // Wait for connection (max 4s) — abortable
    bool aborted = false;
    for(int i = 0; i < 80 && !s_connected; i++) {
        if(abort_flag && *abort_flag) {
            aborted = true;
            ESP_LOGW(TAG, "connect aborted after %d ms", i * 50);
            break;
        }
        furi_delay_ms(50);
    }

    if(!s_connected) {
        ESP_LOGW(TAG, "Connection %s, cancelling", aborted ? "aborted" : "timeout after 4s");
        /* Cancel the pending attempt (or terminate if the link came up in
         * between the flag poll and this check). */
        if(ble_gap_conn_cancel() != 0) {
            ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        if(!aborted) {
            // Normal timeout path: short grace window for stack callbacks,
            // but stay abortable so the GUI thread doesn't have to wait the
            // full window when the user backs out.
            for(int i = 0; i < 10; i++) {
                if(abort_flag && *abort_flag) break;
                furi_delay_ms(20);
            }
        }
    }
    return s_connected;
}

void ble_walk_hal_disconnect(void) {
    if(!s_connected) return;

    ESP_LOGI(TAG, "Disconnecting conn_handle=%u...", s_conn_handle);
    ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    for(int i = 0; i < 40 && s_connected; i++) {
        furi_delay_ms(50);
    }
    if(s_connected) {
        // Terminate should always work; force the flag so callers do not hang.
        s_connected = false;
        ESP_LOGW(TAG, "Disconnect forced");
    }
}

bool ble_walk_hal_is_connected(void) {
    return s_connected;
}

bool ble_walk_hal_discover_services(void) {
    if(!s_connected) return false;

    s_service_count = 0;
    s_services_ready = false;

    int rc = ble_gattc_disc_all_svcs(s_conn_handle, walk_disc_svc_cb, NULL);
    if(rc != 0) {
        ESP_LOGE(TAG, "disc_all_svcs: %d", rc);
        s_services_ready = true;
        return false;
    }
    return true;
}

bool ble_walk_hal_services_ready(void) {
    return s_services_ready;
}

BleWalkService* ble_walk_hal_get_services(uint16_t* count) {
    *count = s_service_count;
    return s_services;
}

bool ble_walk_hal_discover_chars(BleWalkService* service) {
    if(!s_connected) return false;

    s_char_count = 0;
    s_chars_ready = false;

    int rc = ble_gattc_disc_all_chrs(
        s_conn_handle, service->start_handle, service->end_handle,
        walk_disc_chr_cb, NULL);
    if(rc != 0) {
        ESP_LOGE(TAG, "disc_all_chrs: %d", rc);
        s_chars_ready = true;
        return false;
    }
    return true;
}

bool ble_walk_hal_chars_ready(void) {
    return s_chars_ready;
}

BleWalkChar* ble_walk_hal_get_chars(uint16_t* count) {
    *count = s_char_count;
    return s_chars;
}

bool ble_walk_hal_read_char(uint16_t handle) {
    if(!s_connected) return false;

    s_read_ready = false;
    s_read_len = 0;

    int rc = ble_gattc_read(s_conn_handle, handle, walk_read_cb, NULL);
    if(rc != 0) {
        ESP_LOGE(TAG, "gattc_read: %d", rc);
        return false;
    }
    return true;
}

bool ble_walk_hal_read_ready(void) {
    return s_read_ready;
}

uint8_t* ble_walk_hal_get_read_value(uint16_t* len) {
    *len = s_read_len;
    return s_read_buf;
}

uint8_t ble_walk_hal_get_read_status(void) {
    return s_read_status;
}

bool ble_walk_hal_write_char(uint16_t handle, const uint8_t* data, uint16_t len) {
    if(!s_connected) return false;

    /* Write WITH response, like the old ESP_GATT_WRITE_TYPE_RSP path. */
    struct os_mbuf* om = ble_hs_mbuf_from_flat(data, len);
    if(!om) return false;
    int rc = ble_gattc_write(s_conn_handle, handle, om, walk_write_cb, NULL);
    if(rc != 0) {
        /* The stack does not consume the mbuf on immediate failure. */
        os_mbuf_free_chain(om);
        ESP_LOGE(TAG, "gattc_write: %d", rc);
        return false;
    }
    return true;
}
