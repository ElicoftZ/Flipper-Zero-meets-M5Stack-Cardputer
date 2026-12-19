#include "firmware_update_boot.h"
#include "../applications/settings/firmware_update/firmware_update_app.h"

#include <furi.h>
#include <gui/canvas.h>
#include <gui/gui.h>
#include <gui/view_holder.h>
#include <gui/modules/popup.h>
#include <assets_icons.h>

#include <nvs.h>
#include <nvs_flash.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <desktop/desktop.h>

#define FW_UPDATE_NVS_NS       "firmware_update"
#define FW_UPDATE_NVS_UPDATED  "updated"
#define FW_UPDATE_NVS_PENDING  "pending"
#define FW_UPDATE_POPUP_MS     2500
#define FW_UPDATE_CONFIRM_MS   1000
#define FW_UPDATE_THREAD_STACK 6144

static FuriEventFlag* s_flag = NULL;
static FuriThread* s_thread = NULL;

static void firmware_update_popup_cb(void* context) {
    UNUSED(context);
    if(s_flag) {
        furi_event_flag_set(s_flag, 1);
    }
}

/* The new firmware is healthy: point the next boot back at factory, then drop
 * the pending flag so the updater is no longer the rollback target. If the
 * switch fails, keep the flag so the next boot tries again. */
static void firmware_update_confirm_boot(void) {
    const esp_partition_t* factory = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    if(!factory || esp_ota_set_boot_partition(factory) != ESP_OK) {
        return;
    }

    nvs_handle_t nvs;
    if(nvs_open(FW_UPDATE_NVS_NS, NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, FW_UPDATE_NVS_PENDING, 0);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

static int32_t firmware_update_boot_thread(void* context) {
    UNUSED(context);

    nvs_handle_t nvs;
    uint8_t updated = 0;
    uint8_t pending = 0;
    if(nvs_open(FW_UPDATE_NVS_NS, NVS_READONLY, &nvs) == ESP_OK) {
        nvs_get_u8(nvs, FW_UPDATE_NVS_UPDATED, &updated);
        nvs_get_u8(nvs, FW_UPDATE_NVS_PENDING, &pending);
        nvs_close(nvs);
    }

    /* An installed update confirms itself once the desktop is up: the boot is
     * healthy, so the updater stops being the next boot target. */
    if(pending == 1) {
        furi_record_open(RECORD_DESKTOP);
        furi_record_close(RECORD_DESKTOP);
        furi_delay_ms(FW_UPDATE_CONFIRM_MS);
        firmware_update_confirm_boot();
    }

    if(updated == 1) {
        /* Clear before drawing so a panic in the UI cannot replay the popup
         * on every boot. */
        if(nvs_open(FW_UPDATE_NVS_NS, NVS_READWRITE, &nvs) == ESP_OK) {
            nvs_set_u8(nvs, FW_UPDATE_NVS_UPDATED, 0);
            nvs_commit(nvs);
            nvs_close(nvs);
        }

        s_flag = furi_event_flag_alloc();
        if(s_flag) {
            Gui* gui = furi_record_open(RECORD_GUI);
            ViewHolder* holder = view_holder_alloc();
            view_holder_attach_to_gui(holder, gui);

            Popup* popup = popup_alloc();
            popup_set_icon(popup, 48, 6, &I_DolphinDone_80x58);
            popup_set_header(popup, "Update complete", 14, 15, AlignLeft, AlignTop);
            popup_set_timeout(popup, FW_UPDATE_POPUP_MS);
            popup_set_callback(popup, firmware_update_popup_cb);
            popup_set_context(popup, NULL);
            popup_enable_timeout(popup);
            view_holder_set_view(holder, popup_get_view(popup));

            furi_event_flag_wait(
                s_flag, 1, FuriFlagWaitAny, FW_UPDATE_POPUP_MS + 2000);

            view_holder_set_view(holder, NULL);
            popup_free(popup);
            view_holder_free(holder);
            furi_record_close(RECORD_GUI);
            furi_event_flag_free(s_flag);
            s_flag = NULL;
        }
    }

    /* Background release check (Check on boot): reads the tag only and
     * marks the Firmware Update row when a newer version exists. Runs after
     * the popup so the handover banner stays off it. */
    firmware_update_boot_probe();

    return 0;
}

static void firmware_update_thread_state_callback(
    FuriThread* thread,
    FuriThreadState state,
    void* context) {
    UNUSED(context);
    if(state == FuriThreadStateStopped && s_thread == thread) {
        furi_thread_free(thread);
        s_thread = NULL;
    }
}

void firmware_update_boot_check(void) {
    if(s_thread) return;

    s_thread =
        furi_thread_alloc_ex("FwUpdate", FW_UPDATE_THREAD_STACK, firmware_update_boot_thread, NULL);
    if(!s_thread) {
        FURI_LOG_E("FwUpdate", "cannot allocate the boot thread");
        return;
    }

    furi_thread_set_state_callback(s_thread, firmware_update_thread_state_callback);
    furi_thread_start(s_thread);
}

void firmware_update_boot_arm(void) {
    esp_err_t err = nvs_flash_init();
    if(err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    nvs_handle_t nvs;
    if(nvs_open(FW_UPDATE_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) {
        return;
    }
    uint8_t pending = 0;
    esp_err_t pending_err = nvs_get_u8(nvs, FW_UPDATE_NVS_PENDING, &pending);
    nvs_close(nvs);
    if(pending_err != ESP_OK || pending != 1) {
        return;
    }

    /* Until the new firmware confirms a healthy boot, every reboot lands in
     * the updater so it can restore previous.bin. */
    const esp_partition_t* updater = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, "updater");
    if(!updater) {
        return;
    }
    esp_ota_set_boot_partition(updater);
}
