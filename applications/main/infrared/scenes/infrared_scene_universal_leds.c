#include "../infrared_app_i.h"

#include "common/infrared_scene_universal_common.h"

void infrared_scene_universal_leds_on_enter(void* context) {
    InfraredApp* infrared = context;
    ButtonPanel* button_panel = infrared->button_panel;
    InfraredBruteForce* brute_force = infrared->brute_force;
    uint8_t slot_x, slot_y;

    // Button codes
    // Power_off, Power_on, Brightness_up, Brightness_dn, Red, Blue, Green, White

    infrared_brute_force_set_db_filename(brute_force, EXT_PATH("infrared/assets/leds.ir"));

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
    infrared_scene_universal_grid_label(button_panel, i, 8, "Power_on");
infrared_brute_force_add_record(brute_force, i++, "Power_on");

    infrared_scene_universal_grid_slot(i, 8, &I_off_19x20, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_off_19x20,
        &I_off_hover_19x20,
        infrared_scene_universal_common_item_callback,
        context);
    infrared_scene_universal_grid_label(button_panel, i, 8, "Power_off");
infrared_brute_force_add_record(brute_force, i++, "Power_off");

    infrared_scene_universal_grid_slot(i, 8, &I_plus_19x20, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_plus_19x20,
        &I_plus_hover_19x20,
        infrared_scene_universal_common_item_callback,
        context);
    infrared_scene_universal_grid_label(button_panel, i, 8, "Brightness_up");
infrared_brute_force_add_record(brute_force, i++, "Brightness_up");

    infrared_scene_universal_grid_slot(i, 8, &I_minus_19x20, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_minus_19x20,
        &I_minus_hover_19x20,
        infrared_scene_universal_common_item_callback,
        context);
    infrared_scene_universal_grid_label(button_panel, i, 8, "Brightness_dn");
infrared_brute_force_add_record(brute_force, i++, "Brightness_dn");

    infrared_scene_universal_grid_slot(i, 8, &I_red_19x20, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_red_19x20,
        &I_red_hover_19x20,
        infrared_scene_universal_common_item_callback,
        context);
    infrared_scene_universal_grid_label(button_panel, i, 8, "Red");
infrared_brute_force_add_record(brute_force, i++, "Red");
    infrared_scene_universal_grid_slot(i, 8, &I_green_19x20, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_green_19x20,
        &I_green_hover_19x20,
        infrared_scene_universal_common_item_callback,
        context);
    infrared_scene_universal_grid_label(button_panel, i, 8, "Green");
infrared_brute_force_add_record(brute_force, i++, "Green");
    infrared_scene_universal_grid_slot(i, 8, &I_blue_19x20, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_blue_19x20,
        &I_blue_hover_19x20,
        infrared_scene_universal_common_item_callback,
        context);
    infrared_scene_universal_grid_label(button_panel, i, 8, "Blue");
infrared_brute_force_add_record(brute_force, i++, "Blue");
    infrared_scene_universal_grid_slot(i, 8, &I_white_19x20, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_white_19x20,
        &I_white_hover_19x20,
        infrared_scene_universal_common_item_callback,
        context);
    infrared_scene_universal_grid_label(button_panel, i, 8, "White");
infrared_brute_force_add_record(brute_force, i++, "White");

    infrared_scene_universal_grid_title(button_panel, "LEDs");
    infrared_scene_universal_common_on_enter(context);
}

bool infrared_scene_universal_leds_on_event(void* context, SceneManagerEvent event) {
    return infrared_scene_universal_common_on_event(context, event);
}

void infrared_scene_universal_leds_on_exit(void* context) {
    infrared_scene_universal_common_on_exit(context);
}
