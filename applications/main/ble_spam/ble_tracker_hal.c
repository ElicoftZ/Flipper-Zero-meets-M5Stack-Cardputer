#include "ble_tracker_hal.h"

#include <esp_log.h>
#include <furi.h>
#include <string.h>
#include <dolphin/dolphin.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <ble_stack.h>
#include <host/ble_gap.h>
#include <host/ble_hs.h>

#define TAG "BleTracker"

/* Stack bring-up hooks: the tracker only scans, it registers no GATT
 * services. furi_ble_stack_start() is idempotent, so this is a no-op when
 * another BLE app (e.g. walk) already brought the stack up. */
static const FuriBleStackHooks tracker_stack_hooks = {0};

/* One discovery procedure at a time: the disc callback of the running one.
 * (NimBLE routes reports through the callback passed to ble_gap_disc, not a
 * global registered callback like the old Bluedroid code.) */
static volatile bool s_disc_active = false;
/* Kept for the public is-scanning signal the old code tracked from GAP
 * events; NimBLE starts/stops synchronously, so it is set directly. */
static volatile bool s_scanning = false;

static TrackerDevice s_devices[TRACKER_MAX_DEVICES];
static uint16_t s_device_count = 0;
/* The table is written on the NimBLE host task (discovery callback) and read on
 * the GUI thread. get_devices() hands out a copy so a reader can never see a
 * half-written name or a row being replaced in place; only the writer touches
 * s_devices. */
static TrackerDevice s_snapshot[TRACKER_MAX_DEVICES];
static StaticSemaphore_t s_table_mutex_storage;
static SemaphoreHandle_t s_table_mutex;

static SemaphoreHandle_t tracker_table_lock(void) {
    if(!s_table_mutex) {
        s_table_mutex = xSemaphoreCreateMutexStatic(&s_table_mutex_storage);
    }
    return s_table_mutex;
}

// ---------------------------------------------------------------------------
// Apple Proximity Pairing model table — ported from Poseidon ble_db.cpp:154
// ---------------------------------------------------------------------------

typedef struct {
    uint8_t key;
    const char* name;
} apple_pp_model_t;

static const apple_pp_model_t APPLE_PP[] = {
    {0x01, "AirPods 1"},
    {0x02, "AirPods Pro"},
    {0x03, "AirPods Max"},
    {0x04, "AppleTV Setup"},
    {0x05, "Beats X"},
    {0x06, "Beats Solo 3"},
    {0x07, "Beats Studio 3"},
    {0x09, "Beats Studio Pro"},
    {0x0A, "Beats Fit Pro"},
    {0x0B, "Beats Flex"},
    {0x0C, "Beats Solo Pro"},
    {0x0D, "Beats Studio Buds"},
    {0x0E, "Beats Studio Buds+"},
    {0x0F, "AirPods 2"},
    {0x10, "AirPods 3"},
    {0x11, "AirPods 4"},
    {0x13, "AirPods Pro 2"},
    {0x14, "AirPods Pro 2 USB-C"},
    {0x19, "PowerBeats Pro"},
    {0x1A, "Beats Fit Pro 2"},
    {0x00, NULL},
};

static const char* apple_pp_lookup(uint8_t model) {
    for(const apple_pp_model_t* p = APPLE_PP; p->name; ++p) {
        if(p->key == model) return p->name;
    }
    return "Apple pairing";
}

// ---------------------------------------------------------------------------
// AD parsing helpers
// ---------------------------------------------------------------------------

// Walks one BLE advertisement TLV buffer and looks for any of:
//   - manufacturer data (type 0xFF) for tracker matchers
//   - 16-bit Service UUID lists (types 0x02/0x03) for Tile (0xFEED, 0xFD84)
// Outputs classification + optional model name into kind_out, name_out.
// Returns true if a tracker kind was identified.
static bool classify_buffer(
    const uint8_t* buf,
    uint8_t len,
    TrackerKind* kind_out,
    char* name_out,
    uint8_t name_out_sz) {
    uint8_t pos = 0;
    while(pos + 1 < len) {
        uint8_t fld_len = buf[pos];
        if(fld_len == 0) break;
        if(pos + fld_len >= len) break;
        uint8_t type = buf[pos + 1];
        const uint8_t* val = &buf[pos + 2];
        uint8_t val_len = fld_len - 1;

        if(type == 0xFF && val_len >= 2) {
            uint16_t cid = val[0] | (val[1] << 8);
            // Apple
            if(cid == 0x004C && val_len >= 3) {
                uint8_t sub = val[2];
                if(sub == 0x12) {
                    *kind_out = TrackerKindAirTag;
                    name_out[0] = '\0';
                    return true;
                }
                if(sub == 0x10) {
                    *kind_out = TrackerKindAppleNearby;
                    name_out[0] = '\0';
                    return true;
                }
                if(sub == 0x07 && val_len >= 6) {
                    *kind_out = TrackerKindApplePP;
                    /* Apple Proximity Pairing layout is
                     *   4C 00 | 07 | 19 | 01 | <model hi> <model lo> ...
                     * so val[3] is the constant TLV length 0x19 (which mapped
                     * every earbud to APPLE_PP[0x19] = "PowerBeats Pro") and the
                     * model key is val[5]. ble_detector_parse.c reads the same
                     * byte pair as p[5]<<8 | p[6] from its offset. */
                    strncpy(name_out, apple_pp_lookup(val[5]), name_out_sz - 1);
                    name_out[name_out_sz - 1] = '\0';
                    return true;
                }
            }
            // Samsung
            if(cid == 0x0075) {
                *kind_out = TrackerKindSmartTag;
                name_out[0] = '\0';
                return true;
            }
        } else if((type == 0x02 || type == 0x03) && val_len >= 2) {
            // Incomplete / Complete list of 16-bit Service Class UUIDs
            for(uint8_t i = 0; i + 1 < val_len; i += 2) {
                uint16_t u = val[i] | (val[i + 1] << 8);
                if(u == 0xFEED || u == 0xFD84) {
                    *kind_out = TrackerKindTile;
                    name_out[0] = '\0';
                    return true;
                }
            }
        }

        pos += fld_len + 1;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Discovery callback
// ---------------------------------------------------------------------------

static int tracker_disc_event(struct ble_gap_event* event, void* arg) {
    (void)arg;
    if(event->type == BLE_GAP_EVENT_DISC) {
        const struct ble_gap_disc_desc* d = &event->disc;
        TrackerKind kind = TrackerKindUnknown;
        char name[24] = "";
        /* d->data holds the adv payload, or the scan-response payload for
         * BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP reports (NimBLE reports them as
         * separate events, unlike the combined Bluedroid ble_adv buffer). */
        bool match = classify_buffer(d->data, d->length_data, &kind, name, sizeof(name));
        if(!match) return 0;

        uint32_t now = furi_get_tick();

        esp_bd_addr_t addr;
        ble_compat_addr_from_nimble(addr, &d->addr);
        esp_ble_addr_type_t addr_type = (esp_ble_addr_type_t)d->addr.type;

        SemaphoreHandle_t lock = tracker_table_lock();
        if(lock) xSemaphoreTake(lock, portMAX_DELAY);

        // Dedup by MAC + address type. A public and a random address can carry
        // the same six bytes and are different devices; matching on the bytes
        // alone merges them (the detector already compares both).
        int found = -1;
        for(int i = 0; i < s_device_count; i++) {
            if(s_devices[i].addr_type == addr_type &&
               memcmp(s_devices[i].addr, addr, 6) == 0) {
                found = i;
                break;
            }
        }
        if(found >= 0) {
            TrackerDevice* dev = &s_devices[found];
            dev->rssi = d->rssi;
            if(d->rssi > dev->best_rssi) dev->best_rssi = d->rssi;
            dev->last_seen_ms = now;
            // Upgrade name if PP gave us a model after a generic match
            if(dev->name[0] == '\0' && name[0] != '\0') {
                strncpy(dev->name, name, sizeof(dev->name) - 1);
                dev->name[sizeof(dev->name) - 1] = '\0';
            }
            // Upgrade the kind only on a specificity gain: AirPods/Beats send
            // both 0x07 (proximity pairing, carries the model) and 0x10 (nearby
            // info), so with duplicate filtering off the last packet wins and
            // the row would flicker between the model and "iPhone/Watch".
            if(dev->kind == TrackerKindUnknown || dev->kind == TrackerKindAppleNearby) {
                dev->kind = kind;
            }
        } else if(s_device_count < TRACKER_MAX_DEVICES) {
            TrackerDevice* dev = &s_devices[s_device_count];
            memcpy(dev->addr, addr, 6);
            dev->addr_type = addr_type;
            dev->kind = kind;
            dev->rssi = d->rssi;
            dev->best_rssi = d->rssi;
            dev->last_seen_ms = now;
            strncpy(dev->name, name, sizeof(dev->name) - 1);
            dev->name[sizeof(dev->name) - 1] = '\0';
            s_device_count++;
        }
        if(lock) xSemaphoreGive(lock);
    } else if(event->type == BLE_GAP_EVENT_DISC_COMPLETE) {
        s_disc_active = false;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

bool ble_tracker_hal_start_scan(void) {
    SemaphoreHandle_t lock = tracker_table_lock();
    if(lock) xSemaphoreTake(lock, portMAX_DELAY);
    s_device_count = 0;
    memset(s_devices, 0, sizeof(s_devices));
    if(lock) xSemaphoreGive(lock);

    /* The tracker owns no stack lifecycle of its own: the scenes bring the
     * radio up through ble_walk_hal_start() (which now uses furi_ble_stack)
     * or a previous scan session. Make sure the NimBLE host is up either way
     * (furi_ble_stack_start is idempotent). */
    if(!furi_ble_stack_start(&tracker_stack_hooks, NULL)) {
        ESP_LOGE(TAG, "BLE stack start failed");
        return false;
    }

    /* Passive, all devices, 50 ms interval / 30 ms window — same as the old
     * Bluedroid scan params. BLE_HS_FOREVER keeps it running until
     * ble_tracker_hal_stop_scan(). */
    struct ble_gap_disc_params disc_params = {
        .itvl = 0x50,              // 50 ms
        .window = 0x30,            // 30 ms
        .filter_policy = 0,        // BLE_HCI_SCAN_FILT_NO_WL
        .limited = 0,
        .passive = 1,              // BLE_SCAN_TYPE_PASSIVE
        .filter_duplicates = 0,
    };

    /* Another scene (walk) can leave its own discovery running; ble_gap_disc()
     * would then return BLE_HS_EALREADY and tracker_disc_event would never
     * fire, so the tracker list would stay empty with no error. Take the
     * procedure over instead. */
    if(ble_gap_disc_active()) ble_gap_disc_cancel();

    int rc = ble_gap_disc(BLE_OWN_ADDR_PUBLIC, BLE_HS_FOREVER, &disc_params,
                          tracker_disc_event, NULL);
    if(rc != 0) {
        ESP_LOGE(TAG, "ble_gap_disc: %d", rc);
        return false;
    }
    s_disc_active = true;
    s_scanning = true;
    dolphin_deed(DolphinDeedBleScan);
    return true;
}

void ble_tracker_hal_stop_scan(void) {
    if(s_disc_active || ble_gap_disc_active()) {
        /* ble_gap_disc_cancel() clears the host state synchronously but does
         * not emit BLE_GAP_EVENT_DISC_COMPLETE, so the shadow flag has to be
         * cleared here; the old poll always burned its full 100 ms. */
        ble_gap_disc_cancel();
    }
    s_disc_active = false;
    s_scanning = false;
}

TrackerDevice* ble_tracker_hal_get_devices(uint16_t* count) {
    SemaphoreHandle_t lock = tracker_table_lock();
    if(!lock) {
        *count = 0;
        return s_snapshot;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    memcpy(s_snapshot, s_devices, sizeof(TrackerDevice) * s_device_count);
    *count = s_device_count;
    xSemaphoreGive(lock);
    return s_snapshot;
}

const char* ble_tracker_kind_label(TrackerKind k) {
    switch(k) {
    case TrackerKindAirTag: return "AirTag";
    case TrackerKindSmartTag: return "SmartTag";
    case TrackerKindTile: return "Tile";
    case TrackerKindApplePP: return "Apple";
    case TrackerKindAppleNearby: return "iPhone/Watch";
    default: return "?";
    }
}
