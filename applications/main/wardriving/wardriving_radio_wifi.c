#include "wardriving_i.h"

#include <esp_wifi.h>
#include <esp_netif.h>
#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <btshim.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <stdio.h>
#include <string.h>

#define TAG "WardrivingWiFi"

/* BLE and Wi-Fi cannot coexist on this board (~64-68 KB held by the BLE
 * stack). Same reversible handover the WLAN app uses: stop the serial
 * stack, tear the controller down, gate on internal heap BEFORE
 * esp_wifi_init (a missing gate aborts inside ESP-IDF on OOM). Never call
 * esp_bt_controller_mem_release(): that latches BLE off until reboot.
 *
 * bt_radio_teardown() only waits for the controller to reach IDLE; the
 * DMA-capable internal blocks it owned are freed by the BT driver task
 * afterwards. A single heap sample right after teardown still sees the
 * pre-free heap, which is why the gate below polls instead. 56 KB / 28 KB are
 * the measured floors of this board's proven bring-up (wlan_evil_portal.c,
 * ha_net.c): WIFI_INIT_CONFIG_DEFAULT with static_rx=2 / dynamic_rx=4 /
 * dynamic_tx=4 plus the scan-time AP list needs ~45 KB contiguous. */
#define WD_WIFI_MIN_FREE_INTERNAL (56 * 1024)
#define WD_WIFI_MIN_LARGEST_INTERNAL (28 * 1024)
#define WD_WIFI_HEAP_WAIT_MS 2000
#define WD_WIFI_HEAP_POLL_MS 50
/* Post-init floor: init() has already taken its share of the 56 KB gate
 * (~20-30 KB here: the RX/TX buffer pools plus the driver tasks), and start()
 * still needs its task stack (~4 KB) and every scan its AP list (WD_WIFI_MAX
 * records) plus scan IEs. 16/8 KB is what must be left for those with margin;
 * below it the next call aborts inside the driver instead of returning
 * ESP_ERR_NO_MEM. */
#define WD_WIFI_POST_INIT_FREE_INTERNAL (16 * 1024)
#define WD_WIFI_POST_INIT_LARGEST_INTERNAL (8 * 1024)
/* Per-scan floor: the driver allocates the AP list on scan start. */
#define WD_WIFI_SCAN_MIN_FREE_INTERNAL (10 * 1024)
#define WD_WIFI_INTERVAL_MS 3000
#define WD_WIFI_TASK_STACK (6 * 1024)
#define WD_WIFI_TASK_PRIO 5
#define WD_WIFI_START_TIMEOUT_MS 15000
#define WD_WIFI_STOP_TIMEOUT_MS 12000

/* esp_netif/esp_event/esp_wifi call into lwIP, which needs the pthread TLS
 * that only real xTaskCreate tasks provide; FuriThreads crash inside
 * pthread_getspecific (see wlan_mitm_server.c). So the whole Wi-Fi session —
 * init, scan loop, teardown — lives on this dedicated FreeRTOS task, the same
 * pattern as nrf24_wifi_scan.c and wlan_hal. */
static TaskHandle_t s_task;
static SemaphoreHandle_t s_started; /* given once, s_start_ok valid after */
static SemaphoreHandle_t s_done; /* given right before the task deletes itself */
static volatile bool s_stop;
static bool s_start_ok;
/* Bumped on every start and on an abandoned stop. The task exits as soon as
 * the generation it captured no longer matches, so a task that was given up
 * on can never resume scanning or give the next session's semaphores. */
static volatile uint32_t s_gen;
/* Why hw_up() failed: written by the task before it gives s_started, read by
 * start() so the task never has to touch the view model directly. Static
 * literals only. */
static const char* s_fail_msg;
/* Set when start() parked the Sub-GHz radio for the handover; stop() reads it
 * to decide whether the radio comes back. */
static bool s_sg_parked;
/* Scan results live in .bss for the whole session: a malloc/free every 3 s
 * fragmented the internal heap the next esp_wifi_init() needs. Only
 * wd_wifi_task touches this array. */
static wifi_ap_record_t s_scan_records[WD_WIFI_MAX];

bool wd_radio_wifi_present(void) {
    /* Every board this firmware targets has a Wi-Fi radio; start() still
     * returns false without aborting when the controller cannot come up. */
    return true;
}

static bool wd_bt_was_on_now(void) {
    if(bt_is_mem_released()) return false; /* BLE is dead for this boot */
    Bt* bt = furi_record_open(RECORD_BT);
    BtStatus st = bt_get_status(bt);
    furi_record_close(RECORD_BT);
    return st == BtStatusAdvertising || st == BtStatusConnected;
}

static void wd_bt_restore(bool was_on) {
    if(!was_on || bt_is_mem_released()) return;
    Bt* bt = furi_record_open(RECORD_BT);
    bt_start_stack_async(bt); /* non-blocking, BT service thread brings it up */
    furi_record_close(RECORD_BT);
}

static const char* wd_auth_str(wifi_auth_mode_t mode) {
    switch(mode) {
    case WIFI_AUTH_OPEN:
        return "[ESS]";
    case WIFI_AUTH_WEP:
        return "[WEP][ESS]";
    case WIFI_AUTH_WPA_PSK:
        return "[WPA-PSK-TKIP][ESS]";
    case WIFI_AUTH_WPA2_PSK:
        return "[WPA2-PSK-CCMP][ESS]";
    case WIFI_AUTH_WPA_WPA2_PSK:
        return "[WPA-PSK-CCMP][WPA2-PSK-CCMP][ESS]";
    case WIFI_AUTH_WPA2_ENTERPRISE:
        return "[WPA2-EAP][ESS]";
    case WIFI_AUTH_WPA3_PSK:
        return "[WPA3-SAE][ESS]";
    case WIFI_AUTH_WPA2_WPA3_PSK:
        return "[WPA2-PSK-CCMP][WPA3-SAE][ESS]";
    default:
        return "[ESS]";
    }
}

static bool wd_wifi_seen(WardrivingApp* app, const uint8_t* mac) {
    for(uint32_t i = 0; i < app->wifi_n; i++) {
        if(memcmp(app->wifi_mac[i], mac, 6) == 0) return true;
    }
    return false;
}

/* Wi-Fi task context only. */
static void wd_wifi_scan(WardrivingApp* app) {
    /* The driver allocates the scan result list before the radio sweeps.
     * Below this floor that allocation aborts inside ESP-IDF; skip the round
     * and let the next tick retry once the heap has recovered. */
    if(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < WD_WIFI_SCAN_MIN_FREE_INTERNAL) {
        wd_set_error(app, "WiFi RAM low");
        return;
    }

    wifi_scan_config_t scan = {0};
    scan.show_hidden = true;
    scan.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    esp_err_t err = esp_wifi_scan_start(&scan, true);
    if(err != ESP_OK) {
        if(err == ESP_ERR_NO_MEM) {
            /* Do not retry into the same wall: end the scan loop so the task
             * unwinds the driver (stop/deinit/netif) on its way out. */
            wd_set_error(app, "WiFi OOM");
            s_stop = true;
        } else {
            ESP_LOGW(TAG, "scan_start: %s", esp_err_to_name(err));
        }
        return;
    }

    uint16_t num = 0;
    err = esp_wifi_scan_get_ap_num(&num);
    if(err != ESP_OK) {
        if(err == ESP_ERR_NO_MEM) {
            wd_set_error(app, "WiFi OOM");
            s_stop = true;
        } else {
            ESP_LOGW(TAG, "scan_num: %s", esp_err_to_name(err));
        }
        esp_wifi_clear_ap_list(); /* get_ap_records() never ran: free it here */
        return;
    }
    if(num == 0) return;
    if(num > WD_WIFI_MAX) num = WD_WIFI_MAX;

    /* File-scope buffer: no malloc/free in the scan path, so a scan every 3 s
     * cannot fragment the heap the next esp_wifi_init() needs. */
    uint16_t got = num;
    err = esp_wifi_scan_get_ap_records(&got, s_scan_records);
    if(err != ESP_OK) {
        if(err == ESP_ERR_NO_MEM) {
            wd_set_error(app, "WiFi OOM");
            s_stop = true;
        } else {
            ESP_LOGW(TAG, "scan_records: %s", esp_err_to_name(err));
        }
        return; /* get_ap_records() releases the driver list itself */
    }

    char ts[24];
    wd_time(ts, sizeof(ts));
    /* One position per sweep: every AP is logged where the antenna was when
     * the sweep ended. Without a fix the three fields stay empty, which is
     * what keeps the row a valid Wigle record. */
    char pos[56]; /* ",lat,lon,alt" — three 15-byte fields plus separators */
    FuriHalGpsFix fix;
    if(wd_gps_fix(&fix)) {
        char lat[16], lon[16], alt[16];
        wd_fmt_coord(lat, sizeof(lat), fix.latitude);
        wd_fmt_coord(lon, sizeof(lon), fix.longitude);
        wd_fmt_alt(alt, sizeof(alt), fix.altitude_m);
        snprintf(pos, sizeof(pos), ",%s,%s,%s", lat, lon, alt);
    } else {
        strcpy(pos, ",,,");
    }
    for(uint16_t i = 0; i < got; i++) {
        wifi_ap_record_t* r = &s_scan_records[i];
        if(wd_wifi_seen(app, r->bssid)) continue;
        if(app->wifi_n >= WD_WIFI_MAX) break;
        memcpy(app->wifi_mac[app->wifi_n], r->bssid, 6);
        app->wifi_n++;

        char ssid[33];
        size_t n = 0;
        for(size_t k = 0; k < sizeof(r->ssid) && r->ssid[k] && n < 32; k++) {
            char c = (char)r->ssid[k];
            if(c == ',' || c == '"' || c == '\n' || c == '\r') c = '_';
            ssid[n++] = c;
        }
        ssid[n] = 0;

        char mac[18];
        wd_mac_str(mac, r->bssid);
        char line[192];
        snprintf(
            line,
            sizeof(line),
            "%s,%s,%s,%s,%u,%d%s,0,0,WIFI\n",
            mac,
            ssid,
            wd_auth_str(r->authmode),
            ts,
            (unsigned)r->primary,
            (int)r->rssi,
            pos);
        wd_csv_wifi(app, line);
        app->wifi_count++;
    }
}

/* Hands back the netif/event loop this session created. Task context only. */
static void wd_wifi_hw_down(WardrivingApp* app) {
    app->wifi_up = false;
    if(app->netif_inited) {
        if(app->netif_ours && app->netif_sta) {
            // Match the create_default_wifi_sta() allocator: plain
            // esp_netif_destroy() leaves esp_wifi_default.c's STA slot and
            // handler flag stale, breaking later default AP netif creation.
            esp_netif_destroy_default_wifi(app->netif_sta);
            app->netif_ours = false;
        }
        app->netif_sta = NULL;
        if(app->loop_ours) {
            esp_event_loop_delete_default();
            app->loop_ours = false;
        }
        app->netif_inited = false;
    }
}

static bool wd_wifi_hw_up(WardrivingApp* app) {
    esp_err_t err = esp_netif_init();
    if(err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init: %s", esp_err_to_name(err));
        s_fail_msg = (err == ESP_ERR_NO_MEM) ? "WiFi OOM" : "WiFi netif";
        return false;
    }

    if(!app->netif_inited) {
        furi_hal_rtc_boot_sync_abort();
        /* Remember ownership so teardown hands the loop/netif back instead of
         * leaking them for the rest of the boot (mirrors wlan_hal). */
        esp_err_t loop_err = esp_event_loop_create_default();
        if(loop_err == ESP_OK) {
            app->loop_ours = true;
        } else if(loop_err != ESP_ERR_INVALID_STATE) {
            ESP_LOGE(TAG, "event loop: %s", esp_err_to_name(loop_err));
            s_fail_msg = (loop_err == ESP_ERR_NO_MEM) ? "WiFi OOM" : "WiFi netif";
            return false;
        }
        app->netif_sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if(!app->netif_sta) {
            app->netif_sta = esp_netif_create_default_wifi_sta();
            app->netif_ours = app->netif_sta != NULL;
        }
        if(!app->netif_sta) {
            if(app->loop_ours) {
                esp_event_loop_delete_default();
                app->loop_ours = false;
            }
            ESP_LOGE(TAG, "netif create failed");
            s_fail_msg = "WiFi netif";
            return false;
        }
        app->netif_inited = true;
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    cfg.static_rx_buf_num = 2;
    cfg.dynamic_rx_buf_num = 4;
    cfg.dynamic_tx_buf_num = 4;

    err = esp_wifi_init(&cfg);
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_init: %s", esp_err_to_name(err));
        s_fail_msg = (err == ESP_ERR_NO_MEM) ? "WiFi OOM" : "WiFi init";
        wd_wifi_hw_down(app);
        return false;
    }

    /* init() can succeed and still leave too little for start() plus the scan
     * list, and an OOM inside the driver aborts instead of returning. Check
     * now, back out cleanly, and let the caller report it. */
    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if(free_internal < WD_WIFI_POST_INIT_FREE_INTERNAL ||
       largest_internal < WD_WIFI_POST_INIT_LARGEST_INTERNAL) {
        ESP_LOGE(
            TAG,
            "wifi_init left %u/%u B (need %u/%u)",
            (unsigned)free_internal,
            (unsigned)largest_internal,
            (unsigned)WD_WIFI_POST_INIT_FREE_INTERNAL,
            (unsigned)WD_WIFI_POST_INIT_LARGEST_INTERNAL);
        esp_wifi_deinit();
        wd_wifi_hw_down(app);
        s_fail_msg = "WiFi OOM";
        return false;
    }

    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if(err == ESP_OK) err = esp_wifi_set_mode(WIFI_MODE_STA);
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "wifi config: %s", esp_err_to_name(err));
        s_fail_msg = (err == ESP_ERR_NO_MEM) ? "WiFi OOM" : "WiFi init";
        esp_wifi_deinit();
        wd_wifi_hw_down(app);
        return false;
    }

    err = esp_wifi_start();
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_start: %s", esp_err_to_name(err));
        s_fail_msg = (err == ESP_ERR_NO_MEM) ? "WiFi OOM" : "WiFi start";
        esp_wifi_deinit();
        wd_wifi_hw_down(app);
        return false;
    }

    app->wifi_up = true;
    return true;
}

static void wd_wifi_task(void* arg) {
    WardrivingApp* app = arg;
    const uint32_t gen = s_gen;
    bool announced = false;

    if(!wd_wifi_hw_up(app)) goto out;

    s_start_ok = true;
    announced = true;
    if(s_gen == gen) xSemaphoreGive(s_started);

    while(!s_stop && s_gen == gen) {
        wd_wifi_scan(app);
        for(uint32_t waited = 0; waited < WD_WIFI_INTERVAL_MS && !s_stop && s_gen == gen;
            waited += 100) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }

out:
    if(app->wifi_up) {
        /* Stop the driver before taking the netif away from under it. */
        app->wifi_up = false;
        esp_err_t err = esp_wifi_stop();
        if(err != ESP_OK) ESP_LOGW(TAG, "wifi_stop: %s", esp_err_to_name(err));
        err = esp_wifi_deinit();
        if(err != ESP_OK) ESP_LOGW(TAG, "wifi_deinit: %s", esp_err_to_name(err));
    }
    wd_wifi_hw_down(app);
    if(!announced && s_gen == gen) {
        s_start_ok = false;
        xSemaphoreGive(s_started);
    }
    /* An abandoned task (a stop() that timed out) must not give a semaphore
     * that already belongs to the next session. */
    if(s_gen == gen) xSemaphoreGive(s_done);
    vTaskDelete(NULL);
}

/* Bounded wait for the BT driver to hand its internal blocks back. Writes the
 * last sample even on timeout so the error line can show real numbers. */
static bool wd_wifi_heap_wait(
    size_t free_need,
    size_t largest_need,
    uint32_t timeout_ms,
    size_t* out_free,
    size_t* out_largest) {
    uint32_t waited = 0;
    for(;;) {
        size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        if(out_free) *out_free = free_internal;
        if(out_largest) *out_largest = largest_internal;
        if(free_internal >= free_need && largest_internal >= largest_need) return true;
        if(waited >= timeout_ms) return false;
        furi_delay_ms(WD_WIFI_HEAP_POLL_MS);
        waited += WD_WIFI_HEAP_POLL_MS;
    }
}

/* Re-arm the Sub-GHz radio parked by start(). Only a dedicated Sub-GHz mode
 * re-arms here: in All mode the slice loop brings SG up on its own slice, and
 * the WIFI/BLE modes never had it enabled. */
static void wd_wifi_sg_restore(WardrivingApp* app) {
    if(!s_sg_parked) return;
    s_sg_parked = false;
    if(app->mode != WdModeSubGhz) return;
    if(!(app->avail_mask & WD_RADIO_SG)) return;
    if(!wd_radio_sg_present()) return;
    wd_radio_sg_start(app);
}

bool wd_radio_wifi_start(WardrivingApp* app) {
    if(app->wifi_up) return true;

    /* The CC1101 keeps its SPI device and GPIO ISR resident once started.
     * Park it (idle, registry released) before the handover so Wi-Fi always
     * meets the same memory map; stop() re-arms it when the mode still wants
     * it. */
    s_sg_parked = app->sg_up;
    if(s_sg_parked) wd_radio_sg_stop(app);

    bool bt_was_on = wd_bt_was_on_now();

    Bt* bt = furi_record_open(RECORD_BT);
    bt_stop_stack(bt); /* idempotent: no-op if the stack was never up */
    furi_record_close(RECORD_BT);
    bt_radio_teardown(1000); /* no-op from a fully-down state */

    /* teardown() returns when the controller is IDLE, not when its DMA-capable
     * internal blocks are back on the heap. Poll until the gate is actually
     * satisfied instead of sampling once and racing the BT driver task. */
    size_t free_internal = 0;
    size_t largest_internal = 0;
    if(!wd_wifi_heap_wait(
           WD_WIFI_MIN_FREE_INTERNAL,
           WD_WIFI_MIN_LARGEST_INTERNAL,
           WD_WIFI_HEAP_WAIT_MS,
           &free_internal,
           &largest_internal)) {
        wd_set_error(
            app,
            "RAM %lu/%lu KB low",
            (unsigned long)(free_internal / 1024),
            (unsigned long)(largest_internal / 1024));
        wd_wifi_sg_restore(app);
        wd_bt_restore(bt_was_on);
        return false;
    }

    s_stop = false;
    s_start_ok = false;
    s_fail_msg = NULL;
    s_gen++;
    s_started = xSemaphoreCreateBinary();
    s_done = xSemaphoreCreateBinary();
    if(!s_started || !s_done) {
        if(s_started) {
            vSemaphoreDelete(s_started);
            s_started = NULL;
        }
        if(s_done) {
            vSemaphoreDelete(s_done);
            s_done = NULL;
        }
        wd_set_error(app, "WiFi sem alloc");
        wd_wifi_sg_restore(app);
        wd_bt_restore(bt_was_on);
        return false;
    }

    if(xTaskCreatePinnedToCore(
           wd_wifi_task, "WdWifi", WD_WIFI_TASK_STACK, app, WD_WIFI_TASK_PRIO, &s_task, 0) !=
       pdPASS) {
        s_task = NULL;
        vSemaphoreDelete(s_started);
        vSemaphoreDelete(s_done);
        s_started = NULL;
        s_done = NULL;
        wd_set_error(app, "WiFi task start");
        wd_wifi_sg_restore(app);
        wd_bt_restore(bt_was_on);
        return false;
    }

    if(xSemaphoreTake(s_started, pdMS_TO_TICKS(WD_WIFI_START_TIMEOUT_MS)) != pdTRUE ||
       !s_start_ok) {
        /* The task may still be unwinding; stop() collects it. hw_up() left
         * its reason in s_fail_msg before giving s_started. */
        wd_set_error(app, "%s", s_fail_msg ? s_fail_msg : "WiFi start failed");
        app->bt_was_on = bt_was_on;
        wd_radio_wifi_stop(app);
        return false;
    }

    app->bt_was_on = bt_was_on;
    app->wifi_scan_tick = 0;
    return true;
}

void wd_radio_wifi_stop(WardrivingApp* app) {
    /* A start that bailed after allocating the semaphores but before the task
     * existed leaves nothing to collect; free them here so no path leaks. */
    if(!s_task && (s_started || s_done)) {
        if(s_started) vSemaphoreDelete(s_started);
        if(s_done) vSemaphoreDelete(s_done);
        s_started = NULL;
        s_done = NULL;
    }

    if(s_task) {
        s_stop = true;
        if(s_done && xSemaphoreTake(s_done, pdMS_TO_TICKS(WD_WIFI_STOP_TIMEOUT_MS)) == pdTRUE) {
            s_task = NULL;
            vSemaphoreDelete(s_started);
            vSemaphoreDelete(s_done);
            s_started = NULL;
            s_done = NULL;
        } else {
            /* Task wedged: drop the handles instead of freeing them so a late
             * give() cannot touch freed memory. Bounded leak for this boot.
             * The generation bump makes the task leave its scan loop the
             * moment it regains control. */
            ESP_LOGE(TAG, "wifi task did not stop");
            s_gen++;
            s_task = NULL;
            s_started = NULL;
            s_done = NULL;
            /* The task never reported the driver down, so a later start must
             * not short-circuit on wifi_up. If the driver is still inited the
             * next esp_wifi_init() fails cleanly instead of aborting. */
            app->wifi_up = false;
        }
        /* Never leave the next start pre-stopped, whether the task exited or
         * was abandoned. */
        s_stop = false;
    }

    wd_wifi_sg_restore(app);

    bool was_on = app->bt_was_on;
    app->bt_was_on = false;
    wd_bt_restore(was_on);
}

void wd_radio_wifi_tick(WardrivingApp* app, uint32_t now) {
    /* Scans are driven by the Wi-Fi task; nothing to do from the UI worker. */
    (void)app;
    (void)now;
}
