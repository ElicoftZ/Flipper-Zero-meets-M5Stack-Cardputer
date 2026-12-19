#include "wlan_hal.h"
#include <momentum/settings.h>

#include <esp_timer.h>

#include <esp_wifi.h>
#include <esp_private/wifi.h>
#include <esp_netif.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_bt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <furi.h>
#include <btshim.h>
#include <gui/gui.h>
#include <gui/view_port.h>
#include <gui/canvas.h>
#include <dolphin/dolphin.h>
#include <furi_hal_rtc.h>
#include <apps/esp_sntp.h>
#include <sys/time.h>
#include <string.h>
#include <stdlib.h>

#define TAG "WlanHal"
// Worker macht esp_wifi/lwIP-Calls; 4096 Words (16 KB) statt 8192 (32 KB),
// um internes RAM für esp_wifi_init zu sparen. Bei Stack-Overflow erhöhen.
#define WLAN_HAL_WORKER_STACK 4096
#define WLAN_HAL_MIN_FREE_INTERNAL (48 * 1024)
#define WLAN_HAL_MIN_LARGEST_INTERNAL (24 * 1024)

/* ---- Handover timing, surfaced ON SCREEN ----
 *
 * The device has no usable serial console (USB-Serial-JTAG is contested by
 * TinyUSB after boot), so the BT<->WiFi handover costs are shown as a small
 * two-line banner via a temporary ViewPort. It is created once, kept for reuse
 * and auto-removed a few seconds after each handover. All measurement uses
 * esp_timer_get_time() and only ever runs around a handover -- never per-frame.
 *
 * Written by whoever posts the banner (app thread) and by the furi timer tick;
 * read by the GUI draw callback. Single small strings, benign tearing is
 * impossible in practice because we always fully rewrite before requesting a
 * redraw. */
#define WLAN_TIMING_TICK_MS (200)
#define WLAN_TIMING_HOLD_TICKS (20) /* ~4 s once the final text is shown */
#define WLAN_TIMING_MAX_TICKS (100) /* ~20 s hard cap while BT restore runs */

static ViewPort* s_timing_vp = NULL;
static FuriTimer* s_timing_timer = NULL;
static char s_timing_line1[32];
static char s_timing_line2[48];
static volatile uint8_t s_timing_ticks_left = 0;
static volatile uint16_t s_timing_ticks_total = 0;
static volatile bool s_timing_wait_bt = false;
static volatile uint32_t s_timing_wifi_ms = 0;

/* Per-phase timings of the most recent handover (ms, single writers). */
static volatile uint32_t s_t_bt_release_ms = 0; /* BT stack + controller teardown */
static volatile uint32_t s_t_netif_ms = 0; /* esp_netif + event loop + handlers */
static volatile uint32_t s_t_wifi_init_ms = 0; /* esp_wifi_init */
static volatile uint32_t s_t_wifi_start_ms = 0; /* esp_wifi_start */
static volatile uint32_t s_t_wifi_stop_ms = 0; /* disconnect+stop+deinit */
static volatile uint32_t s_t_netif_stop_ms = 0; /* netif + event loop teardown */

typedef enum {
    WCMD_INIT_START,
    WCMD_STOP_DEINIT,
    WCMD_SCAN,
    WCMD_CONNECT,
    WCMD_DISCONNECT,
    WCMD_SEND_ETH_RAW,
    WCMD_SET_CHANNEL,
    WCMD_SET_PROMISC,
    WCMD_SEND_RAW,
    WCMD_RUN_FN,
    WCMD_QUIT,
} WlanCmdType;

typedef struct {
    WlanCmdType type;
    union {
        struct {
            wifi_scan_config_t* config;
            wifi_ap_record_t** out_records;
            uint16_t* out_count;
            uint16_t max_count;
        } scan;
        struct {
            char ssid[33];
            char password[65];
            uint8_t bssid[6];
            uint8_t channel;
            bool bssid_set;
        } connect;
        struct {
            uint8_t* buf;   // heap-alloziert vom Sender, free durch Consumer
            uint16_t len;
        } send_eth;
        struct {
            uint8_t channel;
        } set_channel;
        struct {
            bool enable;
            wifi_promiscuous_cb_t cb;
        } set_promisc;
        struct {
            uint8_t buf[64];
            uint16_t len;
        } send_raw;
        struct {
            WlanHalWorkerFn fn;
            void* arg;
        } run_fn;
    };
    volatile bool* done;
    volatile bool* result;
} WlanCmd;

static bool s_started = false;
static bool s_bt_was_on = false;
/* true once the BLE controller's reserved RAM has been handed back to the heap.
 * That release is one-way (ESP-IDF has no re-reserve API), so this latches
 * Bluetooth off until the device restarts. Declared up here because the WiFi
 * worker's init path reads it. */
static bool s_bt_mem_released = false;
static bool s_netif_inited = false;
/* Ownership guards so the WiFi app only tears down what it created itself. */
static bool s_event_loop_ours = false;
static bool s_netif_ours = false;
static esp_netif_t* s_netif_sta = NULL;
static volatile bool s_wifi_connected = false;
static volatile bool s_wifi_auto_reconnect = false;
static bool s_event_handlers_registered = false;
static volatile uint32_t s_own_ip = 0;
static volatile uint32_t s_own_netmask = 0;

/* ---- Wall clock over NTP ------------------------------------------------
 *
 * lwIP's SNTP client ships in this image but nothing ever started it, so the
 * clock stayed wherever boot left it. It starts on the first DHCP lease and is
 * stopped as soon as a server answers: this board has no PSRAM, and the SNTP
 * task's stack is worth more to whatever runs after WiFi. The offset that
 * furi_hal_rtc keeps is what holds the time once the client is gone, so there
 * is nothing to restart until the next cold boot.
 * ---------------------------------------------------------------------- */
static bool s_ntp_started = false;
static bool s_ntp_synced = false;
static esp_timer_handle_t s_ntp_stop_timer = NULL;

static void wlan_ntp_stop_cb(void* arg) {
    UNUSED(arg);
    if(s_ntp_started) {
        esp_sntp_stop();
        s_ntp_started = false;
        ESP_LOGI(TAG, "NTP: clock set, client stopped");
    }
}

static void wlan_ntp_sync_cb(struct timeval* tv) {
    if(!tv) return;
    /* Same setter the GNSS worker calls: one clock, three sources. */
    furi_hal_rtc_set_timestamp((uint32_t)tv->tv_sec);
    s_ntp_synced = true;
    /* Not from inside the callback: this thread is the one being deleted. */
    if(s_ntp_stop_timer) esp_timer_start_once(s_ntp_stop_timer, 2 * 1000 * 1000ULL);
}

static void wlan_ntp_kick(void) {
    if(s_ntp_started || s_ntp_synced) return;

    if(!s_ntp_stop_timer) {
        const esp_timer_create_args_t args = {
            .callback = wlan_ntp_stop_cb,
            .name = "ntp_stop",
        };
        if(esp_timer_create(&args, &s_ntp_stop_timer) != ESP_OK) s_ntp_stop_timer = NULL;
    }

    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    uint8_t sntp_idx = 0;
    if(momentum_settings.ntp_server[0] != '\0' && sntp_idx < SNTP_MAX_SERVERS) {
        esp_sntp_setservername(sntp_idx++, momentum_settings.ntp_server);
    }
    if(sntp_idx < SNTP_MAX_SERVERS) {
        esp_sntp_setservername(sntp_idx++, "pool.ntp.org");
    }
    if(sntp_idx < SNTP_MAX_SERVERS) {
        esp_sntp_setservername(sntp_idx++, "ntp.aliyun.com");
    }
    esp_sntp_set_time_sync_notification_cb(wlan_ntp_sync_cb);
    esp_sntp_init();
    s_ntp_started = true;
    ESP_LOGI(TAG, "NTP: client started");
}

static QueueHandle_t s_cmd_queue = NULL;
static TaskHandle_t s_worker_task = NULL;
static StackType_t* s_worker_stack = NULL;
static StaticTask_t s_worker_buf;

static void wlan_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    UNUSED(arg);
    if(event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        s_wifi_connected = false;
        s_own_ip = 0;
        s_own_netmask = 0;
        if(s_wifi_auto_reconnect) {
            esp_wifi_connect();
        }
    } else if(event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*)event_data;
        s_own_ip = event->ip_info.ip.addr;
        s_own_netmask = event->ip_info.netmask.addr;
        s_wifi_connected = true;
        /* Route is up, so a time server is reachable now. */
        wlan_ntp_kick();
    }
}

static void wlan_worker_fn(void* arg) {
    UNUSED(arg);
    ESP_LOGI(TAG, "Worker started");

    WlanCmd cmd;
    while(1) {
        if(xQueueReceive(s_cmd_queue, &cmd, portMAX_DELAY) != pdTRUE) continue;

        bool ok = true;
        esp_err_t err;

        switch(cmd.type) {
        case WCMD_INIT_START: {
            furi_hal_rtc_boot_sync_abort();
            const int64_t t_netif0 = esp_timer_get_time();
            if(!s_netif_inited) {
                esp_netif_init();
                // Only remember the loop as ours if we are the ones creating it;
                // mesh_service/esp_now may have brought it up already.
                if(esp_event_loop_create_default() == ESP_OK) s_event_loop_ours = true;
                s_netif_sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
                if(!s_netif_sta) {
                    s_netif_sta = esp_netif_create_default_wifi_sta();
                    // We created it, so we are the ones allowed to destroy it.
                    s_netif_ours = s_netif_sta != NULL;
                }
                s_netif_inited = true;
            }
            if(!s_event_handlers_registered) {
                esp_event_handler_register(
                    WIFI_EVENT, ESP_EVENT_ANY_ID, &wlan_event_handler, NULL);
                esp_event_handler_register(
                    IP_EVENT, IP_EVENT_STA_GOT_IP, &wlan_event_handler, NULL);
                s_event_handlers_registered = true;
            }
            s_t_netif_ms = (uint32_t)((esp_timer_get_time() - t_netif0) / 1000);

            const int64_t t_init0 = esp_timer_get_time();
            wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
            cfg.static_rx_buf_num = 2;
            cfg.dynamic_rx_buf_num = 4;
            cfg.dynamic_tx_buf_num = 8;

            /* TEMP DIAGNOSTIC: esp_wifi_init has been failing ESP_ERR_NO_MEM.
             * Log free + largest-contiguous internal RAM to see whether it's a
             * total-free shortfall or fragmentation (needs a big contiguous block). */
            ESP_LOGW(TAG, "before wifi_init: free_internal=%u largest=%u",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

            err = esp_wifi_init(&cfg);
            if(err == ESP_ERR_NO_MEM && !s_bt_mem_released) {
                /* Fallback: the reversible BLE teardown reclaimed the heap, but
                 * WiFi still does not fit because the controller's *reserved*
                 * region is in the way. Hand that back too — this costs
                 * Bluetooth for the rest of the boot, which is why it is only
                 * done when WiFi would otherwise be impossible. */
                ESP_LOGW(TAG, "wifi_init NO_MEM — releasing BLE reserved RAM and retrying");
                wlan_hal_release_bt_memory();
                err = esp_wifi_init(&cfg);
            }
            if(err != ESP_OK) {
                ESP_LOGE(TAG, "wifi_init: %s", esp_err_to_name(err));
                ok = false;
                break;
            }
            s_t_wifi_init_ms = (uint32_t)((esp_timer_get_time() - t_init0) / 1000);
            const int64_t t_start0 = esp_timer_get_time();
            esp_wifi_set_storage(WIFI_STORAGE_RAM);
            esp_wifi_set_mode(WIFI_MODE_STA);
            err = esp_wifi_start();
            s_t_wifi_start_ms = (uint32_t)((esp_timer_get_time() - t_start0) / 1000);
            if(err != ESP_OK) {
                ESP_LOGE(TAG, "wifi_start: %s", esp_err_to_name(err));
                esp_wifi_deinit();
                ok = false;
            } else {
                /* TEMP DIAGNOSTIC: confirm init/start actually succeeded and with
                 * what buffer config (empty-scan investigation). */
                ESP_LOGW(TAG, "wifi init+start OK (static_rx=%d dyn_rx=%d dyn_tx=%d)",
                         cfg.static_rx_buf_num, cfg.dynamic_rx_buf_num, cfg.dynamic_tx_buf_num);
            }
            break;
        }

        case WCMD_STOP_DEINIT: {
            const int64_t t_stop0 = esp_timer_get_time();
            /* Stop the time client before lwIP goes away, and leave the flag
             * clear so the next association retries if this one never synced. */
            if(s_ntp_started) {
                esp_sntp_stop();
                s_ntp_started = false;
            }
            s_wifi_auto_reconnect = false;
            esp_wifi_disconnect();
            s_wifi_connected = false;
            s_own_ip = 0;
            s_own_netmask = 0;
            esp_wifi_set_promiscuous(false);
            esp_wifi_stop();
            esp_wifi_deinit();
            s_t_wifi_stop_ms = (uint32_t)((esp_timer_get_time() - t_stop0) / 1000);
            const int64_t t_netstop0 = esp_timer_get_time();
            /* Tear down what the first WCMD_INIT_START created. Without this the
             * default event loop, its task, lwIP and the STA netif (plus its DHCP
             * client) stayed resident for the rest of the boot. That footprint is
             * what made BLE Detector / BLE Spam refuse to start after a WiFi
             * session — both gate at 54 KB free and 24 KB largest block, and
             * Bluedroid's init needs one big contiguous chunk. Everything below
             * is ownership-guarded so a WiFi app can never destroy a loop or
             * netif that mesh_service / esp_now created. */
            if(s_event_handlers_registered) {
                esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &wlan_event_handler);
                esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &wlan_event_handler);
                s_event_handlers_registered = false;
            }
            if(s_netif_inited) {
                if(s_netif_ours && s_netif_sta) {
                    esp_netif_destroy_default_wifi(s_netif_sta);
                    s_netif_ours = false;
                }
                s_netif_sta = NULL;
                if(s_event_loop_ours) {
                    esp_event_loop_delete_default();
                    s_event_loop_ours = false;
                }
                s_netif_inited = false;
                ESP_LOGI(
                    TAG,
                    "WiFi torn down: free=%u largest=%u",
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
            }
            s_t_netif_stop_ms = (uint32_t)((esp_timer_get_time() - t_netstop0) / 1000);
            break;
        }

        case WCMD_CONNECT: {
            s_wifi_auto_reconnect = false;
            esp_wifi_disconnect();
            s_wifi_connected = false;
            s_own_ip = 0;
            s_own_netmask = 0;
            vTaskDelay(pdMS_TO_TICKS(100));

            wifi_config_t wcfg = {0};
            strncpy((char*)wcfg.sta.ssid, cmd.connect.ssid, 32);
            if(cmd.connect.password[0]) {
                strncpy((char*)wcfg.sta.password, cmd.connect.password, 64);
                wcfg.sta.threshold.authmode = WIFI_AUTH_WPA_WPA2_PSK;
            } else {
                wcfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
            }
            if(cmd.connect.bssid_set) {
                wcfg.sta.bssid_set = true;
                memcpy(wcfg.sta.bssid, cmd.connect.bssid, 6);
            }
            if(cmd.connect.channel) {
                wcfg.sta.channel = cmd.connect.channel;
            }
            wcfg.sta.pmf_cfg.capable = false;
            wcfg.sta.pmf_cfg.required = false;
            s_wifi_auto_reconnect = true;
            esp_wifi_set_config(WIFI_IF_STA, &wcfg);
            err = esp_wifi_connect();
            if(err != ESP_OK) {
                ESP_LOGE(TAG, "connect: %s", esp_err_to_name(err));
                ok = false;
            }
            break;
        }

        case WCMD_DISCONNECT:
            s_wifi_auto_reconnect = false;
            esp_wifi_disconnect();
            s_wifi_connected = false;
            s_own_ip = 0;
            s_own_netmask = 0;
            break;

        case WCMD_SEND_ETH_RAW: {
            int eth_err = esp_wifi_internal_tx(WIFI_IF_STA, cmd.send_eth.buf, cmd.send_eth.len);
            if(eth_err != 0) {
                static uint32_t eth_err_count = 0;
                static uint32_t eth_err_last_log = 0;
                eth_err_count++;
                if(eth_err_count - eth_err_last_log >= 20) {
                    eth_err_last_log = eth_err_count;
                    ESP_LOGW(TAG, "internal_tx err=%d (count=%lu)",
                        eth_err, (unsigned long)eth_err_count);
                }
            }
            free(cmd.send_eth.buf);
            break;
        }

        case WCMD_SET_CHANNEL:
            esp_wifi_set_channel(cmd.set_channel.channel, WIFI_SECOND_CHAN_NONE);
            break;

        case WCMD_SET_PROMISC:
            // CB immer setzen (auch auf NULL), sonst bleibt ein zuvor
            // installierter RX-Callback aus einem anderen Subsystem aktiv.
            esp_wifi_set_promiscuous_rx_cb(cmd.set_promisc.enable ? cmd.set_promisc.cb : NULL);
            esp_wifi_set_promiscuous(cmd.set_promisc.enable);
            break;

        case WCMD_SEND_RAW: {
            // en_sys_seq=true: System füllt die Sequence-Number selbst → keine
            // duplizierten Frames mit fixem Seq aus dem Template.
            esp_err_t tx_err = esp_wifi_80211_tx(
                WIFI_IF_STA, cmd.send_raw.buf, cmd.send_raw.len, true);
            if(tx_err != ESP_OK) {
                ESP_LOGD(TAG, "80211_tx: %s", esp_err_to_name(tx_err));
            }
            break;
        }

        case WCMD_SCAN: {
            err = esp_wifi_scan_start(cmd.scan.config, true);
            if(err != ESP_OK) {
                ESP_LOGE(TAG, "scan: %s", esp_err_to_name(err));
                *cmd.scan.out_count = 0;
                *cmd.scan.out_records = NULL;
                ok = false;
                break;
            }
            uint16_t count = 0;
            esp_wifi_scan_get_ap_num(&count);
            /* TEMP DIAGNOSTIC: how many APs did the radio actually see? */
            ESP_LOGW(TAG, "scan done: ap_num=%u", count);
            if(count > cmd.scan.max_count) count = cmd.scan.max_count;
            if(count > 0) {
                *cmd.scan.out_records = malloc(count * sizeof(wifi_ap_record_t));
                if(*cmd.scan.out_records) {
                    esp_wifi_scan_get_ap_records(&count, *cmd.scan.out_records);
                } else {
                    count = 0;
                }
            } else {
                *cmd.scan.out_records = NULL;
            }
            *cmd.scan.out_count = count;
            break;
        }

        case WCMD_RUN_FN:
            if(cmd.run_fn.fn) cmd.run_fn.fn(cmd.run_fn.arg);
            break;

        case WCMD_QUIT:
            ESP_LOGI(TAG, "Worker quitting");
            if(cmd.done) *cmd.done = true;
            vTaskDelete(NULL);
            return;
        }

        if(cmd.result) *cmd.result = ok;
        if(cmd.done) *cmd.done = true;
    }
}

static bool wlan_ensure_worker(void) {
    if(s_worker_task) return true;

    s_cmd_queue = xQueueCreate(4, sizeof(WlanCmd));
    if(!s_cmd_queue) return false;

    s_worker_stack = heap_caps_malloc(
        WLAN_HAL_WORKER_STACK * sizeof(StackType_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if(!s_worker_stack) {
        vQueueDelete(s_cmd_queue);
        s_cmd_queue = NULL;
        ESP_LOGE(TAG, "Cannot alloc worker stack");
        return false;
    }

    s_worker_task = xTaskCreateStaticPinnedToCore(
        wlan_worker_fn, "WlanWorker", WLAN_HAL_WORKER_STACK,
        NULL, 5, s_worker_stack, &s_worker_buf, 0);
    return s_worker_task != NULL;
}

bool wlan_hal_ensure_worker(void) {
    return wlan_ensure_worker();
}

void wlan_hal_worker_release(void) {
    if(!s_worker_task || !s_cmd_queue) return;

    volatile bool done = false;
    WlanCmd cmd = {.type = WCMD_QUIT, .done = &done};
    xQueueSend(s_cmd_queue, &cmd, portMAX_DELAY);
    while(!done) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    /* The worker deletes itself right after setting done; give the idle task
     * a tick to finish the deletion before handing its stack back. */
    vTaskDelay(pdMS_TO_TICKS(50));

    heap_caps_free(s_worker_stack);
    s_worker_stack = NULL;
    vQueueDelete(s_cmd_queue);
    s_cmd_queue = NULL;
    s_worker_task = NULL;
    ESP_LOGI(TAG, "Worker released");
}

static void wlan_send_cmd_sync(WlanCmd* cmd) {
    volatile bool done = false;
    cmd->done = &done;
    xQueueSend(s_cmd_queue, cmd, portMAX_DELAY);
    while(!done) {
        furi_delay_ms(10);
    }
}

/* ---- On-screen handover banner ---- */

static void wlan_timing_draw_cb(Canvas* canvas, void* context) {
    UNUSED(context);
    if(!s_timing_line1[0]) return;
    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 4, 12, s_timing_line1);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 4, 26, s_timing_line2);
}

static void wlan_timing_hide(void) {
    furi_timer_stop(s_timing_timer);
    Gui* gui = furi_record_open(RECORD_GUI);
    gui_remove_view_port(gui, s_timing_vp);
    furi_record_close(RECORD_GUI);
    s_timing_line1[0] = '\0';
    s_timing_wait_bt = false;
}

static void wlan_timing_timer_cb(void* context) {
    UNUSED(context);

    if(s_timing_wait_bt && bt_start_async_pending()) {
        /* BT restore still running on the service thread; keep the banner up
         * (hard-capped by s_timing_ticks_total). */
        if(s_timing_ticks_total) s_timing_ticks_total--;
        if(s_timing_ticks_total == 0) {
            snprintf(
                s_timing_line2,
                sizeof(s_timing_line2),
                "wifi %lums  BT still busy",
                (unsigned long)s_timing_wifi_ms);
            wlan_timing_hide();
            return;
        }
    } else if(s_timing_wait_bt) {
        /* Restore just completed: show the outcome. */
        s_timing_wait_bt = false;
        s_timing_ticks_left = WLAN_TIMING_HOLD_TICKS;
        Bt* bt = furi_record_open(RECORD_BT);
        BtStatus st = bt_get_status(bt);
        furi_record_close(RECORD_BT);
        if(st == BtStatusAdvertising || st == BtStatusConnected) {
            snprintf(
                s_timing_line2,
                sizeof(s_timing_line2),
                "wifi %lums  BT %lums",
                (unsigned long)s_timing_wifi_ms,
                (unsigned long)bt_get_last_start_ms());
        } else {
            /* Refused by the heap gate / settings -- never a silent failure. */
            snprintf(
                s_timing_line2,
                sizeof(s_timing_line2),
                "wifi %lums  BT NOT restored",
                (unsigned long)s_timing_wifi_ms);
        }
    }

    if(s_timing_ticks_left == 0) {
        wlan_timing_hide();
        return;
    }
    s_timing_ticks_left--;
    view_port_update(s_timing_vp);
}

/* Show the banner. wait_bt=true keeps it alive until the async BT restore
 * posted by the caller has completed (then shows the final time). */
static void wlan_timing_show(bool wait_bt) {
    if(!s_timing_vp) {
        s_timing_vp = view_port_alloc();
        view_port_draw_callback_set(s_timing_vp, wlan_timing_draw_cb, NULL);
        Gui* gui = furi_record_open(RECORD_GUI);
        gui_add_view_port(gui, s_timing_vp, GuiLayerWindow);
        furi_record_close(RECORD_GUI);
        s_timing_timer =
            furi_timer_alloc(wlan_timing_timer_cb, FuriTimerTypePeriodic, NULL);
    }
    s_timing_wait_bt = wait_bt;
    s_timing_ticks_left = wait_bt ? WLAN_TIMING_MAX_TICKS : WLAN_TIMING_HOLD_TICKS;
    s_timing_ticks_total = WLAN_TIMING_MAX_TICKS;
    view_port_update(s_timing_vp);
    furi_timer_start(s_timing_timer, WLAN_TIMING_TICK_MS);
}

/* Teardown of the BLE controller for WiFi is reversible by default: we stop the
 * stack and deinit the controller, which returns every dynamic allocation to the
 * heap, but we do NOT throw away the controller's reserved RAM. That reserved
 * region is the only part ESP-IDF cannot get back — there is no
 * esp_bt_controller_mem_reserve(), so esp_bt_controller_mem_release() is one-way
 * and latches BLE off until the next boot. Keeping it means Bluetooth can be
 * enabled again after leaving WiFi, with no soft reset.
 *
 * The reserved RAM is released automatically, as a fallback, only if WiFi cannot
 * start without it (see WCMD_INIT_START below); in that case Bluetooth is dead
 * for this boot and wlan_hal_bt_mem_released() reports it. */
bool wlan_hal_bt_mem_released(void) {
    return s_bt_mem_released;
}

/* One-way: hand the BLE controller's reserved RAM back to the heap. Only valid
 * while the controller is not initialized. After this BLE cannot be re-inited
 * until the device restarts (ESP-IDF has no re-reserve API). */
void wlan_hal_release_bt_memory(void) {
    if(s_bt_mem_released) return;
    /* Bounded polling instead of the old fixed furi_delay_ms(20) pair. The
     * result is advisory: what matters is the authoritative status check below,
     * because esp_bt_controller_mem_release() only succeeds from IDLE. */
    bt_radio_teardown(1000);
    if(esp_bt_controller_get_status() != ESP_BT_CONTROLLER_STATUS_IDLE) {
        // Do NOT latch: the RAM was not released, so BLE must stay usable.
        ESP_LOGW(TAG, "BT controller not idle; skipping one-way RAM release");
        return;
    }
    esp_err_t rel_err = esp_bt_controller_mem_release(ESP_BT_MODE_BLE);
    if(rel_err != ESP_OK) {
        // Same reasoning: nothing was released, so do not mark BLE dead.
        ESP_LOGW(TAG, "mem_release failed: %s", esp_err_to_name(rel_err));
        return;
    }
    s_bt_mem_released = true;
    // Latch it: esp_bt_controller_init() now faults, so BLE apps must refuse to
    // start (not crash) until the next reboot.
    bt_mark_mem_released();
    ESP_LOGW(TAG, "BLE controller RAM released (one-way until reboot)");
}

void wlan_hal_release_bt(void) {
    const int64_t t0 = esp_timer_get_time();
    /* Capture whether the serial stack currently holds the radio so a later
     * wlan_hal_stop() restores it. wlan_hal_start() already did this, but the
     * WiFi app tears BT down at ENTRY (before any wlan_hal_start): without
     * capturing here, opening the WiFi app and backing out without scanning
     * would leave Bluetooth down with nothing to restore it. */
    if(!s_bt_was_on && !s_bt_mem_released) {
        Bt* bt = furi_record_open(RECORD_BT);
        const BtStatus st = bt_get_status(bt);
        s_bt_was_on = (st == BtStatusAdvertising || st == BtStatusConnected);
        furi_record_close(RECORD_BT);
    }
    Bt* bt = furi_record_open(RECORD_BT);
    bt_stop_stack(bt); // idempotent: no-op if the serial stack was never up
    furi_record_close(RECORD_BT);

    /* Also covers a BLE app (Spam/Walk) that borrowed the controller directly.
     * bt_radio_teardown() is a no-op from a fully-down state and polls the real
     * statuses instead of the old blind furi_delay_ms(50/20/20) chain. */
    bt_radio_teardown(1000);
    s_t_bt_release_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
}

bool wlan_hal_start(void) {
    if(s_started) return true;

    const int64_t t_all = esp_timer_get_time();

    /* Remember whether the serial stack was actually holding the radio, so
     * wlan_hal_stop() can hand it back on exit. This is what the old
     * s_bt_was_on flag always meant to be. Guarded like the capture in
     * wlan_hal_release_bt(): the WiFi app already tore BT down at entry, so an
     * unguarded re-read here would overwrite the correct "was on" answer with
     * false and Bluetooth would never be restored. */
    if(!s_bt_was_on && !s_bt_mem_released) {
        Bt* bt = furi_record_open(RECORD_BT);
        const BtStatus st = bt_get_status(bt);
        s_bt_was_on = (st == BtStatusAdvertising || st == BtStatusConnected);
        furi_record_close(RECORD_BT);
    }

    wlan_hal_release_bt();

    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if(free_internal < WLAN_HAL_MIN_FREE_INTERNAL ||
       largest_internal < WLAN_HAL_MIN_LARGEST_INTERNAL) {
        ESP_LOGW(
            TAG,
            "WiFi start refused: %u B free, %u B largest",
            (unsigned)free_internal,
            (unsigned)largest_internal);
        return false;
    }

    if(!wlan_ensure_worker()) return false;

    volatile bool result = false;
    WlanCmd cmd = {.type = WCMD_INIT_START, .result = &result};
    wlan_send_cmd_sync(&cmd);

    if(result) {
        s_started = true;
        ESP_LOGI(TAG, "WiFi started");
        /* Surface the handover cost on screen: total BT->WiFi switch time and
         * the split between BT teardown and WiFi bring-up. */
        const uint32_t total_ms = (uint32_t)((esp_timer_get_time() - t_all) / 1000);
        snprintf(
            s_timing_line1,
            sizeof(s_timing_line1),
            "BT->WiFi %lu.%02lus",
            (unsigned long)(total_ms / 1000),
            (unsigned long)((total_ms % 1000) / 10));
        snprintf(
            s_timing_line2,
            sizeof(s_timing_line2),
            "BT %lums  wifi %lums",
            (unsigned long)s_t_bt_release_ms,
            (unsigned long)(s_t_netif_ms + s_t_wifi_init_ms + s_t_wifi_start_ms));
        wlan_timing_show(false);
    }
    return result;
}

void wlan_hal_stop(void) {
    const int64_t t_all = esp_timer_get_time();
    if(s_started) {
        WlanCmd cmd = {.type = WCMD_STOP_DEINIT};
        wlan_send_cmd_sync(&cmd);
        s_started = false;
        ESP_LOGI(TAG, "WiFi stopped");
    }
    const uint32_t wifi_ms = (uint32_t)((esp_timer_get_time() - t_all) / 1000);
    const bool was_started = (wifi_ms > 0 || s_started);

    /* Restore BT ASYNCHRONOUSLY: the caller (loader/app-exit path) returns
     * immediately; the BT service thread brings Bluedroid back up and the
     * on-screen banner shows the result. The FIFO message queue guarantees
     * that any later synchronous bt_start_stack()/bt_stop_stack() (e.g. a BLE
     * app that needs the radio right now) is processed strictly after this
     * request and blocks until the stack is fully up -- no race on a
     * half-initialised stack. */
    bool restoring = false;
    if(s_bt_was_on && !s_bt_mem_released) {
        Bt* bt = furi_record_open(RECORD_BT);
        bt_start_stack_async(bt);
        furi_record_close(RECORD_BT);
        restoring = true;
    }
    s_bt_was_on = false;

    s_timing_wifi_ms = wifi_ms;
    if(was_started || restoring) {
        snprintf(s_timing_line1, sizeof(s_timing_line1), "WiFi->BT");
        snprintf(
            s_timing_line2,
            sizeof(s_timing_line2),
            "wifi %lums  BT %s",
            (unsigned long)wifi_ms,
            restoring ? "restoring..." : "(off)");
        wlan_timing_show(restoring);
    }
}

bool wlan_hal_is_started(void) {
    return s_started;
}

bool wlan_hal_connect(const char* ssid, const char* password, const uint8_t* bssid, uint8_t channel) {
    if(!s_started || !ssid) return false;

    WlanCmd cmd = {.type = WCMD_CONNECT};
    memset(&cmd.connect, 0, sizeof(cmd.connect));
    strncpy(cmd.connect.ssid, ssid, 32);
    if(password && password[0]) {
        strncpy(cmd.connect.password, password, 64);
    }
    if(bssid) {
        memcpy(cmd.connect.bssid, bssid, 6);
        cmd.connect.bssid_set = true;
    }
    cmd.connect.channel = channel;

    volatile bool result = false;
    cmd.result = &result;
    wlan_send_cmd_sync(&cmd);
    return result;
}

void wlan_hal_disconnect(void) {
    if(!s_started) return;
    WlanCmd cmd = {.type = WCMD_DISCONNECT};
    wlan_send_cmd_sync(&cmd);
}

bool wlan_hal_is_connected(void) {
    return s_wifi_connected;
}

uint32_t wlan_hal_get_own_ip(void) {
    return s_own_ip;
}

uint32_t wlan_hal_get_netmask(void) {
    return s_own_netmask;
}

bool wlan_hal_get_own_mac(uint8_t out[6]) {
    if(!s_started) return false;
    return esp_wifi_get_mac(WIFI_IF_STA, out) == ESP_OK;
}

uint32_t wlan_hal_get_gw_ip(void) {
    if(!s_netif_sta) return 0;
    esp_netif_ip_info_t info;
    if(esp_netif_get_ip_info(s_netif_sta, &info) != ESP_OK) return 0;
    return info.gw.addr;
}

bool wlan_hal_send_eth_raw(const uint8_t* data, uint16_t len) {
    if(!s_started || !s_cmd_queue) {
        ESP_LOGW(TAG, "send_eth_raw: not started (s=%d q=%p)", s_started, s_cmd_queue);
        return false;
    }
    if(!data || len < 14 || len > 1600) return false;
    uint8_t* buf = malloc(len);
    if(!buf) {
        ESP_LOGE(TAG, "send_eth_raw: malloc(%u) failed", (unsigned)len);
        return false;
    }
    memcpy(buf, data, len);
    WlanCmd cmd = {.type = WCMD_SEND_ETH_RAW, .done = NULL, .result = NULL};
    cmd.send_eth.buf = buf;
    cmd.send_eth.len = len;
    if(xQueueSend(s_cmd_queue, &cmd, 0) != pdTRUE) {
        static uint32_t qfull_count = 0;
        static uint32_t qfull_last_log = 0;
        qfull_count++;
        if(qfull_count - qfull_last_log >= 20) {
            qfull_last_log = qfull_count;
            ESP_LOGW(TAG, "send_eth_raw: cmd queue full (count=%lu)",
                (unsigned long)qfull_count);
        }
        free(buf);
        return false;
    }
    return true;
}

void wlan_hal_set_channel(uint8_t channel) {
    if(!s_started || channel < 1 || channel > 14) return;
    WlanCmd cmd = {.type = WCMD_SET_CHANNEL, .set_channel = {.channel = channel}};
    wlan_send_cmd_sync(&cmd);
}

void wlan_hal_set_promiscuous(bool enable, wifi_promiscuous_cb_t cb) {
    if(!s_started) return;
    WlanCmd cmd = {.type = WCMD_SET_PROMISC, .set_promisc = {.enable = enable, .cb = cb}};
    wlan_send_cmd_sync(&cmd);
}

bool wlan_hal_send_raw(const uint8_t* data, uint16_t len) {
    if(!s_started || !s_cmd_queue || len > 64) return false;
    WlanCmd cmd = {.type = WCMD_SEND_RAW, .done = NULL, .result = NULL};
    memcpy(cmd.send_raw.buf, data, len);
    cmd.send_raw.len = len;
    return xQueueSend(s_cmd_queue, &cmd, 0) == pdTRUE;
}

bool wlan_hal_run_in_worker(WlanHalWorkerFn fn, void* arg) {
    if(!fn) return false;
    // Lazy-init the worker queue + task. Evil Portal is entered directly from
    // the menu without going through wlan_hal_start (no STA scan), so the
    // worker may not exist yet. Safe to call repeatedly; no-ops if already up.
    if(!wlan_ensure_worker()) return false;
    WlanCmd cmd = {.type = WCMD_RUN_FN, .run_fn = {.fn = fn, .arg = arg}};
    wlan_send_cmd_sync(&cmd);
    return true;
}

void wlan_hal_scan(wifi_ap_record_t** out_records, uint16_t* out_count, uint16_t max_count) {
    if(!s_started) {
        if(out_records) *out_records = NULL;
        *out_count = 0;
        return;
    }
    wifi_scan_config_t scan_config = {
        .ssid = NULL, .bssid = NULL, .channel = 0,
        .show_hidden = true, .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };
    WlanCmd cmd = {
        .type = WCMD_SCAN,
        .scan = {
            .config = &scan_config,
            .out_records = out_records,
            .out_count = out_count,
            .max_count = max_count,
        },
    };
    wlan_send_cmd_sync(&cmd);
    if(*out_count > 0) {
        dolphin_deed(DolphinDeedWifiScan);
    }
}

// ---------------------------------------------------------------------------
// Beacon-Spam: dedizierter xTaskCreate-Task (parallel zum Worker), nutzt
// esp_wifi_80211_tx() direkt. Frame-Counter + Stop-Flag sind volatile.
// ---------------------------------------------------------------------------

static const uint8_t beacon_packet_template[] = {
    0x80, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x83, 0x51, 0xf7, 0x8f, 0x0f, 0x00,
    0x00, 0x00, 0xe8, 0x03, 0x31, 0x00, 0x00, 0x20, 0x20, 0x20,
    0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20,
    0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20,
    0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x01, 0x08,
    0x82, 0x84, 0x8b, 0x96, 0x24, 0x30, 0x48, 0x6c, 0x03, 0x01,
    0x01, 0x30, 0x18, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x02, 0x02,
    0x00, 0x00, 0x0f, 0xac, 0x04, 0x00, 0x0f, 0xac, 0x04, 0x01,
    0x00, 0x00, 0x0f, 0xac, 0x02, 0x00, 0x00,
};

static const char* beacon_funny_ssids[] = {
    "Mom Use This One", "Abraham Linksys", "Benjamin FrankLAN",
    "Martin Router King", "John Wilkes Bluetooth", "Pretty Fly for a Wi-Fi",
    "Bill Wi the Science Fi", "I Believe Wi Can Fi", "Tell My Wi-Fi Love Her",
    "No More Mister Wi-Fi", "LAN Solo", "The LAN Before Time",
    "Silence of the LANs", "House LANister", "Winternet Is Coming",
    "FBI Surveillance Van 4", "Area 51 Test Site", "Never Gonna Give You Up",
    "Loading...", "VIRUS.EXE", "Free Public Wi-Fi", "404 Wi-Fi Unavailable",
    NULL,
};

static const char* beacon_rickroll_ssids[] = {
    "01 Never gonna give you up",
    "02 Never gonna let you down",
    "03 Never gonna run around",
    "04 And desert you",
    "05 Never gonna make you cry",
    "06 Never gonna say goodbye",
    "07 Never gonna tell a lie",
    "08 And hurt you",
    NULL,
};

static volatile bool s_beacon_active = false;
static volatile uint32_t s_beacon_frames = 0;
static TaskHandle_t s_beacon_task = NULL;
static WlanHalBeaconMode s_beacon_mode = WlanHalBeaconModeFunny;
static char s_beacon_base_ssid[33] = {0};

static void prepare_beacon_packet(uint8_t* packet, const uint8_t* mac,
                                  const char* ssid, uint8_t channel) {
    memcpy(packet, beacon_packet_template, sizeof(beacon_packet_template));
    memcpy(&packet[10], mac, 6);
    memcpy(&packet[16], mac, 6);
    uint8_t ssid_len = (uint8_t)strlen(ssid);
    if(ssid_len > 32) ssid_len = 32;
    packet[37] = ssid_len;
    memcpy(&packet[38], ssid, ssid_len);
    packet[82] = channel;
}

static void beacon_spam_task(void* param) {
    (void)param;
    const char** ssid_list = NULL;
    char gen_ssid[64];
    uint8_t mac[6];
    uint8_t packet[sizeof(beacon_packet_template)];
    int ssid_index = 0;
    int counter = 1;
    uint8_t channel = 1;

    srand((unsigned)esp_log_timestamp());

    // Promiscuous (cb=NULL) erlaubt 80211_tx auf STA-Interface.
    esp_wifi_set_promiscuous(true);

    while(s_beacon_active) {
        const char* current_ssid = NULL;
        switch(s_beacon_mode) {
        case WlanHalBeaconModeFunny:
            ssid_list = beacon_funny_ssids;
            current_ssid = ssid_list[ssid_index++];
            if(ssid_list[ssid_index] == NULL) ssid_index = 0;
            break;
        case WlanHalBeaconModeRickroll:
            ssid_list = beacon_rickroll_ssids;
            current_ssid = ssid_list[ssid_index++];
            if(ssid_list[ssid_index] == NULL) ssid_index = 0;
            break;
        case WlanHalBeaconModeRandom:
            snprintf(gen_ssid, sizeof(gen_ssid), "SSID_%d", rand() % 9999);
            current_ssid = gen_ssid;
            break;
        case WlanHalBeaconModeCustom:
            if(s_beacon_base_ssid[0]) {
                snprintf(gen_ssid, sizeof(gen_ssid), "%s%d",
                    s_beacon_base_ssid, counter++);
                if(counter > 9999) counter = 1;
            } else {
                snprintf(gen_ssid, sizeof(gen_ssid), "SSID_%d", rand() % 9999);
            }
            current_ssid = gen_ssid;
            break;
        }
        if(!current_ssid) current_ssid = "Flipper";

        // Random Locally-Administered Unicast MAC.
        for(int i = 0; i < 6; i++) mac[i] = rand() & 0xFF;
        mac[0] = (mac[0] & 0xFE) | 0x02;

        prepare_beacon_packet(packet, mac, current_ssid, channel);
        if(esp_wifi_80211_tx(WIFI_IF_STA, packet,
               sizeof(beacon_packet_template), false) == ESP_OK) {
            s_beacon_frames++;
        }

        if((s_beacon_frames % 5) == 0) {
            channel++;
            if(channel > 11) channel = 1;
            esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
        }

        vTaskDelay(pdMS_TO_TICKS(10));
    }

    esp_wifi_set_promiscuous(false);
    s_beacon_task = NULL;
    vTaskDelete(NULL);
}

void wlan_hal_beacon_spam_start(WlanHalBeaconMode mode, const char* base_ssid) {
    if(s_beacon_active || s_beacon_task) return;
    if(!s_started) {
        if(!wlan_hal_start()) return;
    }
    if(s_wifi_connected) wlan_hal_disconnect();

    s_beacon_mode = mode;
    memset(s_beacon_base_ssid, 0, sizeof(s_beacon_base_ssid));
    if(mode == WlanHalBeaconModeCustom && base_ssid) {
        strncpy(s_beacon_base_ssid, base_ssid, sizeof(s_beacon_base_ssid) - 1);
    }
    s_beacon_frames = 0;
    s_beacon_active = true;
    BaseType_t rc = xTaskCreate(beacon_spam_task, "BeaconSpam",
        4096, NULL, 5, &s_beacon_task);
    if(rc != pdPASS) {
        s_beacon_active = false;
        s_beacon_task = NULL;
        ESP_LOGE(TAG, "beacon_spam: xTaskCreate failed");
    }
}

void wlan_hal_beacon_spam_stop(void) {
    if(!s_beacon_active && !s_beacon_task) return;
    s_beacon_active = false;
    // Task beendet sich selbst (vTaskDelete im Task). Auf Beendigung warten.
    while(s_beacon_task) vTaskDelay(pdMS_TO_TICKS(10));
}

bool wlan_hal_beacon_spam_is_running(void) {
    return s_beacon_active;
}

uint32_t wlan_hal_beacon_spam_get_frame_count(void) {
    return s_beacon_frames;
}
