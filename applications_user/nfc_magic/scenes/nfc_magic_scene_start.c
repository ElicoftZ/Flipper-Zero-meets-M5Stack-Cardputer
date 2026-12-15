#include "../nfc_magic_app_i.h"

enum SubmenuIndex {
    SubmenuIndexCheck,
    SubmenuIndexWriteCuidStd,
    SubmenuIndexGen4ActionsMenu,
};

void nfc_magic_scene_start_submenu_callback(void* context, uint32_t index) {
    NfcMagicApp* instance = context;
    view_dispatcher_send_custom_event(instance->view_dispatcher, index);
}

void nfc_magic_scene_start_on_enter(void* context) {
    NfcMagicApp* instance = context;
    instance->cuid_std_mode = false;

    Submenu* submenu = instance->submenu;
    submenu_add_item(
        submenu,
        "Check Magic Tag",
        SubmenuIndexCheck,
        nfc_magic_scene_start_submenu_callback,
        instance);
    submenu_add_item(
        submenu,
        "Write Gen2 (CUID)",
        SubmenuIndexWriteCuidStd,
        nfc_magic_scene_start_submenu_callback,
        instance);
    submenu_add_item(
        submenu,
        "Gen 4 Actions",
        SubmenuIndexGen4ActionsMenu,
        nfc_magic_scene_start_submenu_callback,
        instance);

    gen4_password_reset(&instance->gen4_password);

    submenu_set_selected_item(
        submenu, scene_manager_get_scene_state(instance->scene_manager, NfcMagicSceneStart));
    view_dispatcher_switch_to_view(instance->view_dispatcher, NfcMagicAppViewMenu);
}

bool nfc_magic_scene_start_on_event(void* context, SceneManagerEvent event) {
    NfcMagicApp* instance = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeCustom) {
        if(event.event == SubmenuIndexCheck) {
            scene_manager_set_scene_state(
                instance->scene_manager, NfcMagicSceneStart, SubmenuIndexCheck);
            scene_manager_next_scene(instance->scene_manager, NfcMagicSceneCheck);
            consumed = true;
        } else if(event.event == SubmenuIndexWriteCuidStd) {
            scene_manager_set_scene_state(
                instance->scene_manager, NfcMagicSceneStart, SubmenuIndexWriteCuidStd);
            instance->cuid_std_mode = true;
            instance->gen2_poller_is_wipe_mode = false;
            instance->protocol = NfcMagicProtocolClassic;
            scene_manager_next_scene(instance->scene_manager, NfcMagicSceneFileSelect);
            consumed = true;
        } else if(event.event == SubmenuIndexGen4ActionsMenu) {
            scene_manager_next_scene(instance->scene_manager, NfcMagicSceneGen4ActionsMenu);
        }
    }

    return consumed;
}

void nfc_magic_scene_start_on_exit(void* context) {
    NfcMagicApp* instance = context;

    submenu_reset(instance->submenu);
}
