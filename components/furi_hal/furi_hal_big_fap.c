#include "furi_hal_big_fap.h"

#include <furi.h>
#include <esp_attr.h>
#include <esp_system.h>

#define TAG "FuriHalBigFap"
#define BIG_FAP_MAGIC 0xB16FA9ADu

/* RTC memory: retained across esp_restart(), uninitialised on power-on. */
static RTC_NOINIT_ATTR uint32_t s_magic;

static bool s_checked = false;
static bool s_active = false;

static void big_fap_check_once(void) {
    if(s_checked) return;
    s_checked = true;
    /* Only a controlled software reset keeps the mode alive. Any other reset
     * cause (power-on, brownout, external reset button, panic, watchdog) means
     * the user wants out — clear the flag and boot normally. */
    if(esp_reset_reason() == ESP_RST_SW && s_magic == BIG_FAP_MAGIC) {
        s_active = true;
    } else {
        s_magic = 0;
        s_active = false;
    }
}

bool furi_hal_big_fap_is_active(void) {
    big_fap_check_once();
    return s_active;
}

/* The mode itself is retired: a heavy external FAP now borrows the BLE stack's
 * RAM at launch and gives it back on exit (bt_suspend_for_heavy_app /
 * bt_resume_after_heavy_app in btshim), so nothing needs to reboot and no radio
 * endpoint has to refuse to start.
 *
 * These two entry points remain only because the control-centre tile still
 * calls them. They are inert on purpose: they neither reboot nor arm a flag, so
 * the device can never be left stuck in a radio-less boot. */

void furi_hal_big_fap_enter(void) {
    FURI_LOG_W(TAG, "Big FAP Mode is retired; radios are released on demand per app");
    s_magic = 0;
    s_active = false;
    s_checked = true;
}

void furi_hal_big_fap_exit(void) {
    FURI_LOG_W(TAG, "Big FAP Mode is retired; nothing to exit");
    s_magic = 0;
    s_active = false;
    s_checked = true;
}
