#include "../infrared_app_i.h"

#include "common/infrared_scene_universal_common.h"

/* Volume and channel are columns, so the thumb can repeat-press without
 * crossing the screen: Power/Mute on the left, volume + and - stacked in the
 * middle, channel up and down stacked on the right. */
#define TV_GRID_COLUMNS 3

static void infrared_scene_universal_tv_add_button(
    InfraredApp* infrared,
    uint32_t record_index,
    uint32_t slot,
    const Icon* icon,
    const Icon* icon_hover,
    const char* name) {
    uint8_t x, y;
    infrared_scene_universal_grid_slot(slot, 6, icon, &x, &y);
    button_panel_add_item(
        infrared->button_panel,
        record_index,
        (uint16_t)(slot % TV_GRID_COLUMNS),
        (uint16_t)(slot / TV_GRID_COLUMNS),
        x,
        y,
        icon,
        icon_hover,
        infrared_scene_universal_common_item_callback,
        infrared);
    infrared_scene_universal_grid_label(infrared->button_panel, slot, 6, name);
    infrared_brute_force_add_record(infrared->brute_force, record_index, name);
}

void infrared_scene_universal_tv_on_enter(void* context) {
    InfraredApp* infrared = context;

    infrared_brute_force_set_db_filename(
        infrared->brute_force, EXT_PATH("infrared/assets/tv.ir"));

    button_panel_reserve(infrared->button_panel, TV_GRID_COLUMNS, 2);

    infrared_scene_universal_tv_add_button(
        infrared, 0, 0, &I_power_19x20, &I_power_hover_19x20, "Power");
    infrared_scene_universal_tv_add_button(
        infrared, 1, 3, &I_mute_19x20, &I_mute_hover_19x20, "Mute");
    infrared_scene_universal_tv_add_button(
        infrared, 2, 1, &I_volup_24x21, &I_volup_hover_24x21, "Vol_up");
    infrared_scene_universal_tv_add_button(
        infrared, 3, 2, &I_ch_up_24x21, &I_ch_up_hover_24x21, "Ch_next");
    infrared_scene_universal_tv_add_button(
        infrared, 4, 4, &I_voldown_24x21, &I_voldown_hover_24x21, "Vol_dn");
    infrared_scene_universal_tv_add_button(
        infrared, 5, 5, &I_ch_down_24x21, &I_ch_down_hover_24x21, "Ch_prev");

    infrared_scene_universal_grid_title(infrared->button_panel, "TV");
    infrared_scene_universal_common_on_enter(context);
}

bool infrared_scene_universal_tv_on_event(void* context, SceneManagerEvent event) {
    return infrared_scene_universal_common_on_event(context, event);
}

void infrared_scene_universal_tv_on_exit(void* context) {
    infrared_scene_universal_common_on_exit(context);
}
