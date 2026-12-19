#include <furi.h>
#include <furi_hal.h>
#include <flipper.h>
#include <applications.h>
#include <loader/loader.h>
#include <storage/storage.h>
#include <momentum/momentum.h>
#include <btshim.h>
#include <crashlog.h>
#include "firmware_update_boot.h"

#include <esp_log.h>
#include <esp_rom_uart.h>
#include <esp_event.h>
#include <esp_netif.h>
#include <esp_wifi.h>
#include <apps/esp_sntp.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>



static const char* TAG = "Main";

static void log_internal_registry(
    const char* label,
    const FlipperInternalApplication* apps,
    size_t count) {
    if(count == 0) {
        ESP_LOGI(TAG, "%s: none", label);
        return;
    }

    for(size_t i = 0; i < count; ++i) {
        ESP_LOGI(
            TAG,
            "%s[%u]: appid=%s name=%s stack=%lu",
            label,
            (unsigned)i,
            apps[i].appid ? apps[i].appid : "(null)",
            apps[i].name ? apps[i].name : "(null)",
            (unsigned long)apps[i].stack_size);
    }
}

static void log_external_registry(
    const char* label,
    const FlipperExternalApplication* apps,
    size_t count) {
    if(count == 0) {
        ESP_LOGI(TAG, "%s: none", label);
        return;
    }

    for(size_t i = 0; i < count; ++i) {
        ESP_LOGI(
            TAG,
            "%s[%u]: name=%s launch=%s",
            label,
            (unsigned)i,
            apps[i].name ? apps[i].name : "(null)",
            apps[i].path ? apps[i].path : "(null)");
    }
}

static bool registry_contains_appid(
    const FlipperInternalApplication* apps,
    size_t count,
    const char* appid) {
    for(size_t i = 0; i < count; ++i) {
        if(apps[i].appid && strcmp(apps[i].appid, appid) == 0) {
            return true;
        }
    }

    return false;
}

static bool registry_contains_launch(
    const FlipperExternalApplication* apps,
    size_t count,
    const char* launch) {
    for(size_t i = 0; i < count; ++i) {
        if(apps[i].path && strcmp(apps[i].path, launch) == 0) {
            return true;
        }
    }

    return false;
}

static void log_registry_snapshot(void) {
    ESP_LOGI(
        TAG,
        "Registry counts: services=%u startup=%u apps=%u settings=%u extsettings=%u external=%u internal_external=%u system=%u debug=%u",
        (unsigned)FLIPPER_SERVICES_COUNT,
        (unsigned)FLIPPER_ON_SYSTEM_START_COUNT,
        (unsigned)FLIPPER_APPS_COUNT,
        (unsigned)FLIPPER_SETTINGS_APPS_COUNT,
        (unsigned)FLIPPER_EXTSETTINGS_APPS_COUNT,
        (unsigned)FLIPPER_EXTERNAL_APPS_COUNT,
        (unsigned)FLIPPER_INTERNAL_EXTERNAL_APPS_COUNT,
        (unsigned)FLIPPER_SYSTEM_APPS_COUNT,
        (unsigned)FLIPPER_DEBUG_APPS_COUNT);

    log_internal_registry("service", FLIPPER_SERVICES, FLIPPER_SERVICES_COUNT);
    log_internal_registry("settings", FLIPPER_SETTINGS_APPS, FLIPPER_SETTINGS_APPS_COUNT);
    log_external_registry("extsettings", FLIPPER_EXTSETTINGS_APPS, FLIPPER_EXTSETTINGS_APPS_COUNT);

    if(!registry_contains_appid(FLIPPER_SERVICES, FLIPPER_SERVICES_COUNT, "bt")) {
        ESP_LOGW(TAG, "Bluetooth service appid 'bt' is not present in FLIPPER_SERVICES");
    }

    if(!registry_contains_appid(FLIPPER_SETTINGS_APPS, FLIPPER_SETTINGS_APPS_COUNT, "bt_settings") &&
       !registry_contains_launch(
           FLIPPER_EXTSETTINGS_APPS, FLIPPER_EXTSETTINGS_APPS_COUNT, "bt_settings")) {
        ESP_LOGW(
            TAG,
            "Bluetooth settings app 'bt_settings' is not present in settings or extsettings registry");
    }
}

static void furi_log_esp_callback(const uint8_t* data, size_t size, void* context) {
    (void)context;
    for(size_t i = 0; i < size; ++i) {
        esp_rom_output_putc((char)data[i]);
    }
}

#define BOOT_SYNC_GOT_IP_BIT (1U << 0)
#define BOOT_SYNC_NTP_OK_BIT (1U << 1)

static EventGroupHandle_t s_boot_sync_eg = NULL;

static EventBits_t boot_sync_wait_bit(EventBits_t bit, uint32_t timeout_ms) {
    uint32_t elapsed = 0;
    while(elapsed < timeout_ms) {
        if(furi_hal_rtc_boot_sync_is_cancelled()) return 0;
        uint32_t slice = (timeout_ms - elapsed > 250) ? 250 : (timeout_ms - elapsed);
        if(bit != 0) {
            EventBits_t bits = xEventGroupWaitBits(
                s_boot_sync_eg, bit, pdFALSE, pdTRUE, pdMS_TO_TICKS(slice));
            if(bits & bit) return bits;
        } else {
            vTaskDelay(pdMS_TO_TICKS(slice));
        }
        elapsed += slice;
    }
    return 0;
}

static void boot_sync_ip_handler(
    void* arg,
    esp_event_base_t event_base,
    int32_t event_id,
    void* event_data) {
    UNUSED(arg);
    UNUSED(event_data);
    if(event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP && s_boot_sync_eg) {
        xEventGroupSetBits(s_boot_sync_eg, BOOT_SYNC_GOT_IP_BIT);
    }
}

static void boot_sync_ntp_cb(struct timeval* tv) {
    if(tv) {
        furi_hal_rtc_set_timestamp((uint32_t)tv->tv_sec);
    }
    if(s_boot_sync_eg) {
        xEventGroupSetBits(s_boot_sync_eg, BOOT_SYNC_NTP_OK_BIT);
    }
}

static bool read_sd_single_line(const char* path, char* out, size_t out_len) {
    if(!path || !out || out_len == 0) return false;
    out[0] = '\0';
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    bool ok = false;
    if(storage_file_open(file, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        uint16_t n = storage_file_read(file, out, out_len - 1);
        out[n] = '\0';
        char* nl = strpbrk(out, "\r\n");
        if(nl) *nl = '\0';
        size_t len = strlen(out);
        while(len > 0 && out[len - 1] == ' ') out[--len] = '\0';
        ok = (out[0] != '\0');
        storage_file_close(file);
    }
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    return ok;
}

static void sanitize_ssid_for_filename(const char* ssid, char* out, size_t out_len) {
    size_t j = 0;
    for(size_t i = 0; ssid[i] && j < out_len - 1; i++) {
        char c = ssid[i];
        if(c == '/' || c == '\\' || c == ':' || c == '*' ||
           c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            c = '_';
        }
        out[j++] = c;
    }
    out[j] = '\0';
}

static bool read_saved_wifi_password(const char* ssid, char* out_pass, size_t out_len) {
    if(!ssid || !ssid[0]) return false;
    char safe_ssid[34];
    sanitize_ssid_for_filename(ssid, safe_ssid, sizeof(safe_ssid));
    char path[80];
    snprintf(path, sizeof(path), "/ext/wifi/%s.txt", safe_ssid);
    return read_sd_single_line(path, out_pass, out_len);
}

static bool has_any_boot_wifi_creds(void) {
    bool found = false;
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* dir = storage_file_alloc(storage);
    if(storage_dir_open(dir, "/ext/wifi")) {
        FileInfo fi;
        char name[64];
        while(storage_dir_read(dir, &fi, name, sizeof(name))) {
            if(file_info_is_dir(&fi)) continue;
            size_t nlen = strlen(name);
            if(nlen > 4 && strcasecmp(name + nlen - 4, ".txt") == 0) {
                found = true;
                break;
            }
        }
        storage_dir_close(dir);
    }
    storage_file_free(dir);
    furi_record_close(RECORD_STORAGE);
    if(found) return true;

    char nvs_ssid[33] = {0};
    return furi_hal_rtc_get_uiflow_wifi(nvs_ssid, sizeof(nvs_ssid), NULL, 0);
}

static bool boot_sync_connect_ap(const char* ssid, const char* pswd) {
    if(furi_hal_rtc_boot_sync_is_cancelled()) return false;
    wifi_config_t wcfg = {0};
    strncpy((char*)wcfg.sta.ssid, ssid, sizeof(wcfg.sta.ssid) - 1);
    if(pswd) {
        strncpy((char*)wcfg.sta.password, pswd, sizeof(wcfg.sta.password) - 1);
    }
    xEventGroupClearBits(s_boot_sync_eg, BOOT_SYNC_GOT_IP_BIT);
    esp_wifi_set_config(WIFI_IF_STA, &wcfg);
    esp_wifi_connect();
    EventBits_t bits = boot_sync_wait_bit(BOOT_SYNC_GOT_IP_BIT, 6000);
    if(bits & BOOT_SYNC_GOT_IP_BIT) {
        return true;
    }
    esp_wifi_disconnect();
    return false;
}

static void boot_time_sync_task(void* arg) {
    UNUSED(arg);
    if(!has_any_boot_wifi_creds()) {
        ESP_LOGI(TAG, "BootTimeSync: no WiFi creds in /ext/wifi or NVS, skipping");
        vTaskDelete(NULL);
        return;
    }

    s_boot_sync_eg = xEventGroupCreate();
    if(!s_boot_sync_eg) {
        vTaskDelete(NULL);
        return;
    }
    furi_hal_rtc_boot_sync_set_active(true);

    boot_sync_wait_bit(0, 2000);
    if(furi_hal_rtc_boot_sync_is_cancelled()) {
        goto cleanup_eg;
    }

    bool event_loop_ours = false;
    bool netif_ours = false;
    esp_netif_t* netif_sta = NULL;
    bool wifi_inited = false;
    bool wifi_started = false;
    esp_event_handler_instance_t ip_inst = NULL;

    esp_err_t err = esp_netif_init();
    if(err != ESP_OK && err != ESP_ERR_INVALID_STATE) goto cleanup_eg;

    err = esp_event_loop_create_default();
    if(err == ESP_OK) {
        event_loop_ours = true;
    } else if(err != ESP_ERR_INVALID_STATE) {
        goto cleanup_eg;
    }

    netif_sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if(!netif_sta) {
        netif_sta = esp_netif_create_default_wifi_sta();
        netif_ours = (netif_sta != NULL);
    }

    if(furi_hal_rtc_boot_sync_is_cancelled()) goto cleanup_netif;
    if(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < 40 * 1024) {
        ESP_LOGW(TAG, "BootTimeSync: low internal DRAM, skipping");
        goto cleanup_netif;
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    cfg.static_rx_buf_num = 2;
    cfg.dynamic_rx_buf_num = 4;
    cfg.dynamic_tx_buf_num = 4;
    err = esp_wifi_init(&cfg);
    if(err != ESP_OK) {
        ESP_LOGW(TAG, "BootTimeSync: wifi_init skipped (%s)", esp_err_to_name(err));
        goto cleanup_netif;
    }
    wifi_inited = true;

    esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, boot_sync_ip_handler, NULL, &ip_inst);

    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_wifi_set_mode(WIFI_MODE_STA);
    if(esp_wifi_start() == ESP_OK) {
        wifi_started = true;
        bool got_ip = false;

        if(!furi_hal_rtc_boot_sync_is_cancelled()) {
            if(esp_wifi_scan_start(NULL, true) == ESP_OK) {
                uint16_t ap_num = 8;
                wifi_ap_record_t* aps = calloc(ap_num, sizeof(wifi_ap_record_t));
                if(aps && esp_wifi_scan_get_ap_records(&ap_num, aps) == ESP_OK) {
                    for(uint16_t i = 0; i < ap_num && !got_ip; i++) {
                        if(furi_hal_rtc_boot_sync_is_cancelled()) break;
                        const char* ssid = (const char*)aps[i].ssid;
                        if(!ssid[0]) continue;
                        bool dup = false;
                        for(uint16_t j = 0; j < i; j++) {
                            if(strcmp((const char*)aps[j].ssid, ssid) == 0) {
                                dup = true;
                                break;
                            }
                        }
                        if(dup) continue;
                        char pswd[65] = {0};
                        if(read_saved_wifi_password(ssid, pswd, sizeof(pswd))) {
                            got_ip = boot_sync_connect_ap(ssid, pswd);
                        }
                    }
                }
                free(aps);
            }
        }

        if(!got_ip && !furi_hal_rtc_boot_sync_is_cancelled()) {
            char nvs_ssid[33] = {0};
            char nvs_pswd[65] = {0};
            if(furi_hal_rtc_get_uiflow_wifi(
                   nvs_ssid, sizeof(nvs_ssid), nvs_pswd, sizeof(nvs_pswd))) {
                got_ip = boot_sync_connect_ap(nvs_ssid, nvs_pswd);
            }
        }

        if(got_ip && !furi_hal_rtc_boot_sync_is_cancelled()) {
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
            esp_sntp_set_time_sync_notification_cb(boot_sync_ntp_cb);
            esp_sntp_init();
            EventBits_t sbits = boot_sync_wait_bit(BOOT_SYNC_NTP_OK_BIT, 8000);
            esp_sntp_stop();

            if(!(sbits & BOOT_SYNC_NTP_OK_BIT) && !furi_hal_rtc_boot_sync_is_cancelled()) {
                char nvs_ntp[64] = {0};
                if(furi_hal_rtc_get_uiflow_ntp(nvs_ntp, sizeof(nvs_ntp))) {
                    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
                    esp_sntp_setservername(0, nvs_ntp);
                    esp_sntp_set_time_sync_notification_cb(boot_sync_ntp_cb);
                    esp_sntp_init();
                    sbits = boot_sync_wait_bit(BOOT_SYNC_NTP_OK_BIT, 8000);
                    esp_sntp_stop();
                }
            }
            ESP_LOGI(
                TAG,
                "BootTimeSync: %s",
                (sbits & BOOT_SYNC_NTP_OK_BIT) ? "synced" : "NTP skipped/timeout");
        } else if(!furi_hal_rtc_boot_sync_is_cancelled()) {
            ESP_LOGW(TAG, "BootTimeSync: WiFi connect timeout");
        }
    }

    if(wifi_started) {
        esp_wifi_disconnect();
        esp_wifi_stop();
    }
    if(wifi_inited) {
        esp_wifi_deinit();
    }
    if(ip_inst) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_inst);
    }

cleanup_netif:
    if(netif_ours && netif_sta) {
        // Must be the default-wifi destructor: plain esp_netif_destroy() leaves
        // the STA slot (s_wifi_netifs[STA]) and wifi_default_handlers_set stale
        // in esp_wifi_default.c, so a later esp_netif_create_default_wifi_ap()
        // skips registering its AP_START handler on a newly created event loop
        // and the SoftAP netif never comes up (DHCPS stays in INIT).
        esp_netif_destroy_default_wifi(netif_sta);
    }
    if(event_loop_ours) {
        esp_event_loop_delete_default();
    }

cleanup_eg:
    furi_hal_rtc_boot_sync_set_active(false);
    vEventGroupDelete(s_boot_sync_eg);
    s_boot_sync_eg = NULL;
    vTaskDelete(NULL);
}

void app_main(void) {
    ESP_LOGI(TAG, "Starting Furi Core on ESP32...");

    /* First thing: if an installed update has not confirmed a healthy boot
     * yet, point the next boot at the updater so a panic anywhere from here
     * on rolls back to the previous firmware. */
    firmware_update_boot_arm();

    /* Arm the persistent crash record before anything else can panic: from here
     * on a fault leaves its reason + backtrace in the `crashlog` partition
     * instead of vanishing with the reset. The boot screen for it is raised at
     * the end of this function (crashlog_boot_check). */
    crashlog_init();

#ifdef FLIPPER_QEMU
    /* No ST7789, TCA8418, SD, I2S, LEDC/RMT, ADC, NFC or radio in the machine:
     * furi_hal_init() skips their init and every accessor returns a neutral
     * value. Key events come from the replay script compiled in next to
     * targets/m5stack_cardputer_adv/target_input.c. */
    ESP_LOGW(TAG, "QEMU build: peripherals fail-soft, input replayed from qemu_input.txt");
#endif

    // ESP-IDF: Scheduler is already running!
    furi_init();

    // Register ESP32 log handler
    FuriLogHandler log_handler = {
        .callback = furi_log_esp_callback,
        .context = NULL,
    };
    furi_log_add_handler(log_handler);

    momentum_settings_set_defaults(&momentum_settings);

    furi_hal_init_early();
    furi_hal_init();
    flipper_init();
    log_registry_snapshot();

    for(size_t i = 0; i < FLIPPER_SERVICES_COUNT; i++) {
        FuriThread* thread = furi_thread_alloc_service(
            FLIPPER_SERVICES[i].name,
            FLIPPER_SERVICES[i].stack_size,
            FLIPPER_SERVICES[i].app,
            NULL);
        furi_thread_set_appid(thread, FLIPPER_SERVICES[i].appid);
        furi_thread_start(thread);

        if(FLIPPER_SERVICES[i].appid &&
           strcmp(FLIPPER_SERVICES[i].appid, RECORD_STORAGE) == 0) {
            momentum_settings_load();
            furi_hal_rtc_set_dst(momentum_settings.dst);
            if(momentum_settings.timezone[0] != '\0') {
                furi_hal_rtc_apply_timezone_str(momentum_settings.timezone);
            } else if(momentum_settings.dst) {
                furi_hal_rtc_apply_uiflow_timezone();
            }
        }

        /* Stagger service starts so each one can install its record before
         * the next opens it. 5 ms is enough for the queue/timer setup and
         * halves the boot cost of the 11 services (was 10 ms each). */
        furi_delay_ms(5);
    }

    for(size_t i = 0; i < FLIPPER_ON_SYSTEM_START_COUNT; i++) {
        FLIPPER_ON_SYSTEM_START[i]();
    }

    ESP_LOGI(TAG, "All services started, entering background...");

    if(momentum_settings.wifi_auto_sync) {
        xTaskCreatePinnedToCore(boot_time_sync_task, "BootTimeSync", 4096, NULL, 3, NULL, 0);
    }

    /* GUI and storage are up: if the previous boot panicked, mirror the record
     * to /ext/crashlog.txt, put one line in the diag ring and show the boot
     * screen (OK clears, ESC keeps). Runs in its own thread. */
    crashlog_boot_check();

    /* Once the desktop is up: confirm a pending update (clears the flag so
     * the updater is no longer the rollback target) and, if the updater just
     * rewrote the factory slot, show the Dolphin popup. Runs in its own
     * thread. */
    firmware_update_boot_check();

    /* No BtOff thread any more: btshim already forces bt_settings.enabled off
     * at boot on no-PSRAM boards, so a 4 KB thread that slept 6 s only to write
     * the same value back was pure cost. */
    // This blocks forever (thread scrubber)
    furi_background();
}
