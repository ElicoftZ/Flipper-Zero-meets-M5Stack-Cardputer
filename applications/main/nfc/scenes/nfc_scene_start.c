#include "../nfc_app_i.h"
#include <dolphin/dolphin.h>
#include <furi_hal_diag.h>

enum SubmenuIndex {
    SubmenuIndexRead,
    SubmenuIndexClone,
    SubmenuIndexDetectReader,
    SubmenuIndexSaved,
    SubmenuIndexExtraAction,
    SubmenuIndexAddManually,
    SubmenuIndexDebug,
};

void nfc_scene_start_submenu_callback(void* context, uint32_t index);

/* NFC lives on a hot-pluggable Grove module, so "not attached" is a normal
 * state, not an error: the app used to show a dialog and return straight to the
 * main menu, which made it unusable whenever the module was missing — and when
 * the probe stalled, unusable even with the module plugged in. Now the start
 * scene shows what is missing, keeps the app open, and polls until the module
 * appears, then unlocks itself with no user action.
 *
 * Single app instance, so file-scope state is safe here. The popup does not copy
 * the strings it is given, hence the static body buffer. */
static FuriTimer* nfc_start_module_timer = NULL;
static char nfc_start_module_text[96];

static bool nfc_start_module_attached(void) {
    FuriHalNfcError err = furi_hal_nfc_is_hal_ready();
    static int last_err = -1;
    if((int)err != last_err) {
        last_err = (int)err;
        fw_diag_log("NFC halReady err=%d backend=%s", (int)err, furi_hal_nfc_get_backend_name());
    }
    return err == FuriHalNfcErrorNone;
}

static void nfc_start_module_timer_cb(void* context) {
    NfcApp* nfc = context;
    view_dispatcher_send_custom_event(nfc->view_dispatcher, NfcCustomEventModuleCheck);
}

static void nfc_start_build_menu(NfcApp* nfc) {
    Submenu* submenu = nfc->submenu;

    submenu_reset(submenu);
    submenu_add_item(submenu, "Read", SubmenuIndexRead, nfc_scene_start_submenu_callback, nfc);
    submenu_add_item(submenu, "Clone", SubmenuIndexClone, nfc_scene_start_submenu_callback, nfc);
    submenu_add_item(
        submenu,
        "Extract MFC Keys",
        SubmenuIndexDetectReader,
        nfc_scene_start_submenu_callback,
        nfc);
    submenu_add_item(submenu, "Saved", SubmenuIndexSaved, nfc_scene_start_submenu_callback, nfc);
    submenu_add_item(
        submenu,
        "Extra Actions",
        SubmenuIndexExtraAction,
        nfc_scene_start_submenu_callback,
        nfc);
    submenu_add_item(
        submenu,
        "Add Manually",
        SubmenuIndexAddManually,
        nfc_scene_start_submenu_callback,
        nfc);

    if(furi_hal_rtc_is_flag_set(FuriHalRtcFlagDebug)) {
        submenu_add_item(
            submenu, "Debug", SubmenuIndexDebug, nfc_scene_start_submenu_callback, nfc);
    }

    submenu_set_selected_item(
        submenu, scene_manager_get_scene_state(nfc->scene_manager, NfcSceneStart));
}

static void nfc_start_stop_timer(void) {
    if(nfc_start_module_timer) {
        furi_timer_stop(nfc_start_module_timer);
    }
}

static void nfc_start_show_lock(NfcApp* nfc) {
    /* The trailing backend name is the on-screen diagnostic: it tells the user
     * (and whoever they report to) whether nothing answered on the Grove bus at
     * all, or a front-end was found and then lost. FURI_LOG is unreadable on
     * this board, so this line is the only probe output that exists. */
    snprintf(
        nfc_start_module_text,
        sizeof(nfc_start_module_text),
        "Plug the NFC/RFID unit\ninto the Grove port.\nUnlocks automatically.\n[%s]",
        furi_hal_nfc_get_backend_name());

    Popup* popup = nfc->popup;
    popup_reset(popup);
    popup_set_header(popup, "NFC not attached", 64, 2, AlignCenter, AlignTop);
    popup_set_text(popup, nfc_start_module_text, 64, 18, AlignCenter, AlignTop);
    view_dispatcher_switch_to_view(nfc->view_dispatcher, NfcViewPopup);

    if(!nfc_start_module_timer) {
        nfc_start_module_timer =
            furi_timer_alloc(nfc_start_module_timer_cb, FuriTimerTypePeriodic, nfc);
    }
    if(nfc_start_module_timer) {
        furi_timer_start(nfc_start_module_timer, 500);
    }
}

void nfc_scene_start_submenu_callback(void* context, uint32_t index) {
    NfcApp* nfc = context;

    view_dispatcher_send_custom_event(nfc->view_dispatcher, index);
}

void nfc_scene_start_on_enter(void* context) {
    NfcApp* nfc = context;

    // Clear file name and device contents
    furi_string_reset(nfc->file_name);
    nfc_device_clear(nfc->nfc_device);
    iso14443_3a_reset(nfc->iso14443_3a_edit_data);
    // Reset detected protocols list
    nfc_detected_protocols_reset(nfc->detected_protocols);
    // Returning to the main menu always leaves the Clone flow
    nfc->clone_mode = false;

    if(!nfc_start_module_attached() || !nfc_acquire(nfc->nfc)) {
        nfc_start_show_lock(nfc);
        return;
    }
    nfc_start_build_menu(nfc);
    view_dispatcher_switch_to_view(nfc->view_dispatcher, NfcViewMenu);
}

bool nfc_scene_start_on_event(void* context, SceneManagerEvent event) {
    NfcApp* nfc = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeCustom) {
        consumed = true;

        if(event.event == NfcCustomEventModuleCheck) {
            if(nfc_start_module_attached() && nfc_acquire(nfc->nfc)) {
                nfc_start_stop_timer();
                nfc_start_build_menu(nfc);
                view_dispatcher_switch_to_view(nfc->view_dispatcher, NfcViewMenu);
            }
            return true;
        }

        /* A menu action with the module gone would run straight into a failing
         * session, so re-lock instead and let the poll unlock it again. */
        if(!nfc_start_module_attached()) {
            nfc_start_show_lock(nfc);
            return true;
        }

        if(event.event == SubmenuIndexRead) {
            nfc->clone_mode = false;
            scene_manager_next_scene(nfc->scene_manager, NfcSceneDetect);
            dolphin_deed(DolphinDeedNfcRead);
        } else if(event.event == SubmenuIndexClone) {
            nfc->clone_mode = true;
            scene_manager_next_scene(nfc->scene_manager, NfcSceneDetect);
            dolphin_deed(DolphinDeedNfcRead);
        } else if(event.event == SubmenuIndexDetectReader) {
            scene_manager_next_scene(nfc->scene_manager, NfcSceneMfClassicDetectReader);
        } else if(event.event == SubmenuIndexSaved) {
            scene_manager_next_scene(nfc->scene_manager, NfcSceneFileSelect);
        } else if(event.event == SubmenuIndexExtraAction) {
            scene_manager_next_scene(nfc->scene_manager, NfcSceneExtraActions);
        } else if(event.event == SubmenuIndexAddManually) {
            scene_manager_next_scene(nfc->scene_manager, NfcSceneSetType);
        } else if(event.event == SubmenuIndexDebug) {
            scene_manager_next_scene(nfc->scene_manager, NfcSceneDebug);
        } else {
            consumed = false;
        }
        if(consumed) {
            scene_manager_set_scene_state(nfc->scene_manager, NfcSceneStart, event.event);
        }
    }
    return consumed;
}

void nfc_scene_start_on_exit(void* context) {
    NfcApp* nfc = context;

    nfc_start_stop_timer();
    if(nfc_start_module_timer) {
        furi_timer_free(nfc_start_module_timer);
        nfc_start_module_timer = NULL;
    }
    submenu_reset(nfc->submenu);
}
