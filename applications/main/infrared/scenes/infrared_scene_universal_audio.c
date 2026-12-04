#include "../infrared_app_i.h"

#include "common/infrared_scene_universal_common.h"

void infrared_scene_universal_audio_on_enter(void* context) {
    InfraredApp* infrared = context;
    ButtonPanel* button_panel = infrared->button_panel;
    InfraredBruteForce* brute_force = infrared->brute_force;
    uint8_t slot_x, slot_y;

    infrared_brute_force_set_db_filename(brute_force, EXT_PATH("infrared/assets/audio.ir"));

    button_panel_reserve(button_panel, 4, 2);
    uint32_t i = 0;
    infrared_scene_universal_grid_slot(i, 8, &I_power_19x20, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_power_19x20,
        &I_power_hover_19x20,
        infrared_scene_universal_common_item_callback,
        context);
    infrared_scene_universal_grid_label(button_panel, i, 8, "Power");
infrared_brute_force_add_record(brute_force, i++, "Power");
    infrared_scene_universal_grid_slot(i, 8, &I_mute_19x20, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_mute_19x20,
        &I_mute_hover_19x20,
        infrared_scene_universal_common_item_callback,
        context);
    infrared_scene_universal_grid_label(button_panel, i, 8, "Mute");
infrared_brute_force_add_record(brute_force, i++, "Mute");
    infrared_scene_universal_grid_slot(i, 8, &I_play_19x20, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_play_19x20,
        &I_play_hover_19x20,
        infrared_scene_universal_common_item_callback,
        context);
    infrared_scene_universal_grid_label(button_panel, i, 8, "Play");
infrared_brute_force_add_record(brute_force, i++, "Play");
    infrared_scene_universal_grid_slot(i, 8, &I_pause_19x20, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_pause_19x20,
        &I_pause_hover_19x20,
        infrared_scene_universal_common_item_callback,
        context);
    infrared_scene_universal_grid_label(button_panel, i, 8, "Pause");
infrared_brute_force_add_record(brute_force, i++, "Pause");
    infrared_scene_universal_grid_slot(i, 8, &I_prev_19x20, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_prev_19x20,
        &I_prev_hover_19x20,
        infrared_scene_universal_common_item_callback,
        context);
    infrared_scene_universal_grid_label(button_panel, i, 8, "Prev");
infrared_brute_force_add_record(brute_force, i++, "Prev");
    infrared_scene_universal_grid_slot(i, 8, &I_next_19x20, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_next_19x20,
        &I_next_hover_19x20,
        infrared_scene_universal_common_item_callback,
        context);
    infrared_scene_universal_grid_label(button_panel, i, 8, "Next");
infrared_brute_force_add_record(brute_force, i++, "Next");
    infrared_scene_universal_grid_slot(i, 8, &I_voldown_24x21, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_voldown_24x21,
        &I_voldown_hover_24x21,
        infrared_scene_universal_common_item_callback,
        context);
    infrared_scene_universal_grid_label(button_panel, i, 8, "Vol_dn");
infrared_brute_force_add_record(brute_force, i++, "Vol_dn");
    infrared_scene_universal_grid_slot(i, 8, &I_volup_24x21, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_volup_24x21,
        &I_volup_hover_24x21,
        infrared_scene_universal_common_item_callback,
        context);
    infrared_scene_universal_grid_label(button_panel, i, 8, "Vol_up");
infrared_brute_force_add_record(brute_force, i++, "Vol_up");

    infrared_scene_universal_grid_title(button_panel, "Audio");
    infrared_scene_universal_common_on_enter(context);
}

bool infrared_scene_universal_audio_on_event(void* context, SceneManagerEvent event) {
    return infrared_scene_universal_common_on_event(context, event);
}

void infrared_scene_universal_audio_on_exit(void* context) {
    infrared_scene_universal_common_on_exit(context);
}
