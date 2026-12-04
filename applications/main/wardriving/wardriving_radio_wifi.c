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
#include <stdlib.h>
#include <string.h>

#define TAG "WardrivingWiFi"

/* BLE and Wi-Fi cannot coexist on this board (~64-68 KB held by the BLE
 * stack). Same reversible handover the WLAN app uses: stop the serial
 * stack, tear the controller down, gate on internal heap BEFORE
 * esp_wifi_init (a missing gate aborts inside ESP-IDF on OOM). Never call
 * esp_bt_controller_mem_release(): that latches BLE off until reboot. */
#define WD_MIN_FREE_INTERNAL (48 * 1024)
#define WD_MIN_LARGEST_INTERNAL (24 * 1024)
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
    wifi_scan_config_t scan = {0};
    scan.show_hidden = true;
    scan.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    if(esp_wifi_scan_start(&scan, true) != ESP_OK) return;

    uint16_t num = 0;
    esp_wifi_scan_get_ap_num(&num);
    if(num == 0) return;
    if(num > WD_WIFI_MAX) num = WD_WIFI_MAX;

    wifi_ap_record_t* records = malloc(sizeof(wifi_ap_record_t) * num);
    if(!records) return;
    uint16_t got = num;
    if(esp_wifi_scan_get_ap_records(&got, records) != ESP_OK) {
        free(records);
        return;
    }

    char ts[24];
    wd_time(ts, sizeof(ts));
    for(uint16_t i = 0; i < got; i++) {
        wifi_ap_record_t* r = &records[i];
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
            "%s,%s,%s,%s,%u,%d,,,0,0,WIFI\n",
            mac,
            ssid,
            wd_auth_str(r->authmode),
            ts,
            (unsigned)r->primary,
            (int)r->rssi);
        wd_csv_wifi(app, line);
        app->wifi_count++;
    }
    free(records);
}

/* Hands back the netif/event loop this session created. Task context only. */
static void wd_wifi_hw_down(WardrivingApp* app) {
    app->wifi_up = false;
    if(app->netif_inited) {
        if(app->netif_ours && app->netif_sta) {
            esp_netif_destroy(app->netif_sta);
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
        return false;
    }

    if(!app->netif_inited) {
        /* Remember ownership so teardown hands the loop/netif back instead of
         * leaking them for the rest of the boot (mirrors wlan_hal). */
        if(esp_event_loop_create_default() == ESP_OK) app->loop_ours = true;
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
        wd_wifi_hw_down(app);
        return false;
    }
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_wifi_set_mode(WIFI_MODE_STA);
    err = esp_wifi_start();
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_start: %s", esp_err_to_name(err));
        esp_wifi_deinit();
        wd_wifi_hw_down(app);
        return false;
    }

    app->wifi_up = true;
    return true;
}

static void wd_wifi_task(void* arg) {
    WardrivingApp* app = arg;
    bool announced = false;

    if(!wd_wifi_hw_up(app)) goto out;

    s_start_ok = true;
    announced = true;
    xSemaphoreGive(s_started);

    while(!s_stop) {
        wd_wifi_scan(app);
        for(uint32_t waited = 0; waited < WD_WIFI_INTERVAL_MS && !s_stop; waited += 100) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }

out:
    if(app->wifi_up) {
        /* Stop the driver before taking the netif away from under it. */
        app->wifi_up = false;
        esp_wifi_stop();
        esp_wifi_deinit();
    }
    wd_wifi_hw_down(app);
    if(!announced) {
        s_start_ok = false;
        xSemaphoreGive(s_started);
    }
    xSemaphoreGive(s_done);
    vTaskDelete(NULL);
}

bool wd_radio_wifi_start(WardrivingApp* app) {
    if(app->wifi_up) return true;

    bool bt_was_on = wd_bt_was_on_now();

    Bt* bt = furi_record_open(RECORD_BT);
    bt_stop_stack(bt); /* idempotent: no-op if the stack was never up */
    furi_record_close(RECORD_BT);
    bt_radio_teardown(1000); /* no-op from a fully-down state */

    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if(free_internal < WD_MIN_FREE_INTERNAL ||
       largest_internal < WD_MIN_LARGEST_INTERNAL) {
        wd_set_error(
            app,
            "RAM %lu/%lu KB low",
            (unsigned long)(free_internal / 1024),
            (unsigned long)(largest_internal / 1024));
        wd_bt_restore(bt_was_on);
        return false;
    }

    s_stop = false;
    s_start_ok = false;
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
        wd_bt_restore(bt_was_on);
        return false;
    }

    if(xSemaphoreTake(s_started, pdMS_TO_TICKS(WD_WIFI_START_TIMEOUT_MS)) != pdTRUE ||
       !s_start_ok) {
        /* The task may still be unwinding; stop() collects it. */
        wd_set_error(app, "WiFi start failed");
        app->bt_was_on = bt_was_on;
        wd_radio_wifi_stop(app);
        return false;
    }

    app->bt_was_on = bt_was_on;
    app->wifi_scan_tick = 0;
    return true;
}

void wd_radio_wifi_stop(WardrivingApp* app) {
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
             * give() cannot touch freed memory. Bounded leak for this boot. */
            ESP_LOGE(TAG, "wifi task did not stop");
            s_task = NULL;
            s_started = NULL;
            s_done = NULL;
        }
    }

    bool was_on = app->bt_was_on;
    app->bt_was_on = false;
    wd_bt_restore(was_on);
}

void wd_radio_wifi_tick(WardrivingApp* app, uint32_t now) {
    /* Scans are driven by the Wi-Fi task; nothing to do from the UI worker. */
    (void)app;
    (void)now;
}
