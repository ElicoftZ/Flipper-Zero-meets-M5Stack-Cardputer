#include <furi.h>
#include <furi_hal.h>
#include <flipper.h>
#include <applications.h>
#include <loader/loader.h>
#include <momentum/momentum.h>
#include <btshim.h>
#include <crashlog.h>
#include "firmware_update_boot.h"

#include <esp_log.h>
#include <esp_rom_uart.h>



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
