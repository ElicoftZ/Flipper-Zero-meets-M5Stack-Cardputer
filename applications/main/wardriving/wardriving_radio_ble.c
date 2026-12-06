#include "wardriving_i.h"

#include <btshim.h>
#include <esp_bt.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>

#include <ble_stack.h>
#include <host/ble_gap.h>
#include <host/ble_hs.h>

#include <stdio.h>
#include <string.h>

#define TAG "WardrivingBLE"

/* Same memory policy as the BLE detector: the NimBLE controller + host need
 * ~36 KB, and bring-up allocations accumulate, so refuse instead of aborting
 * inside ESP-IDF when the internal heap cannot afford the scan. */
#define WD_BLE_MIN_FREE_INTERNAL (48 * 1024)
#define WD_BLE_MIN_LARGEST_INTERNAL (24 * 1024)
/* GAP discovery allocates its report state and per-report buffers on top of
 * the stack footprint. After a Wi-Fi session the heap can clear the stack
 * gate above and still be too small for the scan, so the scan has its own
 * floor; below it the controller aborts instead of failing the call. */
#define WD_BLE_MIN_SCAN_FREE_INTERNAL (24 * 1024)
#define WD_BLE_RETRY_MS 10000

static portMUX_TYPE s_ble_lock = portMUX_INITIALIZER_UNLOCKED;
static const FuriBleStackHooks wd_ble_hooks = {0};

bool wd_radio_ble_present(void) {
    /* bt_is_mem_released() is one-way for the boot: once released, a BLE
     * scan cannot be brought back without a reboot. */
    return !bt_is_mem_released();
}

static void wd_ble_restore_bt(void) {
    if(bt_is_mem_released()) return;
    Bt* bt = furi_record_open(RECORD_BT);
    bt_start_stack_async(bt);
    furi_record_close(RECORD_BT);
}

static int wd_ble_gap_cb(struct ble_gap_event* event, void* context) {
    WardrivingApp* app = context;
    if(event->type != BLE_GAP_EVENT_DISC) return 0;

    const struct ble_gap_disc_desc* d = &event->disc;
    uint8_t mac[6];
    for(int i = 0; i < 6; i++) mac[i] = d->addr.val[5 - i];

    taskENTER_CRITICAL(&s_ble_lock);
    bool known = false;
    for(uint32_t i = 0; i < app->ble_n; i++) {
        if(memcmp(app->ble_mac[i], mac, 6) == 0) {
            known = true;
            break;
        }
    }
    if(!known && app->ble_n < WD_BLE_MAX && (app->ble_head - app->ble_tail) < WD_BLE_RING) {
        memcpy(app->ble_mac[app->ble_n], mac, 6);
        app->ble_n++;
        uint32_t slot = app->ble_head % WD_BLE_RING;
        memcpy(app->ble_ring[slot].mac, mac, 6);
        app->ble_ring[slot].rssi = d->rssi;
        app->ble_head++;
    }
    taskEXIT_CRITICAL(&s_ble_lock);
    return 0;
}

static bool wd_ble_scan_arm(WardrivingApp* app) {
    if(ble_gap_disc_active()) {
        app->ble_scanning = true;
        return true;
    }

    struct ble_gap_disc_params params = {
        .itvl = 0x50,
        .window = 0x30,
        .filter_policy = 0,
        .limited = 0,
        .passive = 0,
        .filter_duplicates = 0,
    };
    int rc = ble_gap_disc(BLE_OWN_ADDR_PUBLIC, BLE_HS_FOREVER, &params, wd_ble_gap_cb, app);
    if(rc == BLE_HS_EALREADY || rc == BLE_HS_EBUSY || rc == BLE_HS_EPREEMPTED) {
        app->ble_scanning = true;
        return true;
    }
    if(rc != 0) {
        FURI_LOG_W(TAG, "ble_gap_disc rc=%d", rc);
        app->ble_scanning = false;
        return false;
    }
    app->ble_scanning = true;
    return true;
}

static void wd_ble_drain(WardrivingApp* app) {
    for(;;) {
        WardrivingBleHit hit;
        bool have = false;
        taskENTER_CRITICAL(&s_ble_lock);
        if(app->ble_tail != app->ble_head) {
            hit = app->ble_ring[app->ble_tail % WD_BLE_RING];
            app->ble_tail++;
            have = true;
        }
        taskEXIT_CRITICAL(&s_ble_lock);
        if(!have) break;

        char ts[24];
        wd_time(ts, sizeof(ts));
        char mac[18];
        wd_mac_str(mac, hit.mac);
        char line[128];
        snprintf(line, sizeof(line), "%s,,,%s,0,%d,,,0,0,BT\n", mac, ts, (int)hit.rssi);
        wd_csv_wifi(app, line);
        app->ble_count++;
    }
}

bool wd_radio_ble_start(WardrivingApp* app) {
    if(app->ble_up) return true;
    if(bt_is_mem_released()) {
        wd_set_error(app, "BLE released at boot");
        return false;
    }

    /* Hand the shared radio over from the BT service. */
    Bt* bt = furi_record_open(RECORD_BT);
    bt_stop_stack(bt);
    furi_record_close(RECORD_BT);

    bool idle = false;
    for(uint32_t waited = 0; waited < 1000; waited += 20) {
        if(esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_IDLE &&
           !furi_ble_stack_is_up()) {
            idle = true;
            break;
        }
        furi_delay_ms(20);
    }
    if(!idle) {
        wd_set_error(app, "BLE radio busy");
        wd_ble_restore_bt();
        return false;
    }

    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if(free_internal < WD_BLE_MIN_FREE_INTERNAL ||
       largest_internal < WD_BLE_MIN_LARGEST_INTERNAL) {
        wd_set_error(
            app,
            "BLE RAM %lu/%lu KB",
            (unsigned long)(free_internal / 1024),
            (unsigned long)(largest_internal / 1024));
        wd_ble_restore_bt();
        return false;
    }

    if(!furi_ble_stack_start(&wd_ble_hooks, NULL)) {
        wd_set_error(app, "BLE stack failed");
        wd_ble_restore_bt();
        return false;
    }

    app->ble_up = true;
    app->ble_scan_tick = 0;

    /* Mirror image of the Wi-Fi gate: a scan right after a Wi-Fi session is
     * where the controller OOMs, so refuse before arming it. */
    size_t scan_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if(scan_free < WD_BLE_MIN_SCAN_FREE_INTERNAL) {
        wd_set_error(app, "BLE RAM %lu KB", (unsigned long)(scan_free / 1024));
        wd_radio_ble_stop(app);
        return false;
    }

    if(!wd_ble_scan_arm(app)) {
        wd_radio_ble_stop(app);
        wd_set_error(app, "BLE scan failed");
        return false;
    }
    return true;
}

void wd_radio_ble_stop(WardrivingApp* app) {
    if(!app->ble_up) return;

    if(ble_gap_disc_active()) ble_gap_disc_cancel();
    app->ble_scanning = false;
    /* Canonical teardown: stop the NimBLE host + controller and wait until
     * the radio is actually idle before the next app borrows it. */
    bt_radio_teardown(1000);
    app->ble_up = false;

    /* Give the radio back to the system BT service unless Wi-Fi owns it
     * now (starting the manager while Wi-Fi is up would break both). */
    if(!app->wifi_up) wd_ble_restore_bt();
}

void wd_radio_ble_tick(WardrivingApp* app, uint32_t now) {
    if(!app->ble_up) return;
    wd_ble_drain(app);

    if(!ble_gap_disc_active()) app->ble_scanning = false;
    if(app->ble_scanning) return;
    if(app->ble_scan_tick != 0 && (now - app->ble_scan_tick) < WD_BLE_RETRY_MS) return;
    app->ble_scan_tick = now ? now : 1;
    wd_ble_scan_arm(app);
}
