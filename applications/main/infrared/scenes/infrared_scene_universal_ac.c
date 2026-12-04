#include "../infrared_app_i.h" // IWYU pragma: keep

#include "common/infrared_scene_universal_common.h"

void infrared_scene_universal_ac_on_enter(void* context) {
    InfraredApp* infrared = context;
    ButtonPanel* button_panel = infrared->button_panel;
    InfraredBruteForce* brute_force = infrared->brute_force;
    uint8_t slot_x, slot_y;

    infrared_brute_force_set_db_filename(brute_force, EXT_PATH("infrared/assets/ac.ir"));

    button_panel_reserve(button_panel, 4, 2);
    uint32_t i = 0;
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
    infrared_scene_universal_grid_label(button_panel, i, 8, "Off");
infrared_brute_force_add_record(brute_force, i++, "Off");
    infrared_scene_universal_grid_slot(i, 8, &I_dry_19x20, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_dry_19x20,
        &I_dry_hover_19x20,
        infrared_scene_universal_common_item_callback,
        context);
    infrared_scene_universal_grid_label(button_panel, i, 8, "Dh");
infrared_brute_force_add_record(brute_force, i++, "Dh");
    infrared_scene_universal_grid_slot(i, 8, &I_max_24x23, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_max_24x23,
        &I_max_hover_24x23,
        infrared_scene_universal_common_item_callback,
        context);
    infrared_scene_universal_grid_label(button_panel, i, 8, "Cool_hi");
infrared_brute_force_add_record(brute_force, i++, "Cool_hi");
    infrared_scene_universal_grid_slot(i, 8, &I_max_24x23, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_max_24x23,
        &I_max_hover_24x23,
        infrared_scene_universal_common_item_callback,
        context);
    infrared_scene_universal_grid_label(button_panel, i, 8, "Heat_hi");
infrared_brute_force_add_record(brute_force, i++, "Heat_hi");
    if(furi_hal_rtc_get_locale_units() == FuriHalRtcLocaleUnitsMetric) {
        infrared_scene_universal_grid_slot(i, 8, &I_celsius_24x23, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_celsius_24x23,
            &I_celsius_hover_24x23,
            infrared_scene_universal_common_item_callback,
            context);
    } else {
        infrared_scene_universal_grid_slot(i, 8, &I_fahren_24x23, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_fahren_24x23,
            &I_fahren_hover_24x23,
            infrared_scene_universal_common_item_callback,
            context);
    }
    infrared_scene_universal_grid_label(button_panel, i, 8, "Cool_lo");
infrared_brute_force_add_record(brute_force, i++, "Cool_lo");

    if(furi_hal_rtc_get_locale_units() == FuriHalRtcLocaleUnitsMetric) {
        infrared_scene_universal_grid_slot(i, 8, &I_celsius_24x23, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_celsius_24x23,
            &I_celsius_hover_24x23,
            infrared_scene_universal_common_item_callback,
            context);
    } else {
        infrared_scene_universal_grid_slot(i, 8, &I_fahren_24x23, &slot_x, &slot_y);
    button_panel_add_item(
        button_panel,
        i,
        (uint16_t)(i % 4),
        (uint16_t)(i / 4),
        slot_x,
        slot_y,
        &I_fahren_24x23,
            &I_fahren_hover_24x23,
            infrared_scene_universal_common_item_callback,
            context);
    }
    infrared_scene_universal_grid_label(button_panel, i, 8, "Heat_lo");
infrared_brute_force_add_record(brute_force, i++, "Heat_lo");

    infrared_scene_universal_grid_title(button_panel, "AC");
    infrared_scene_universal_common_on_enter(context);
}

bool infrared_scene_universal_ac_on_event(void* context, SceneManagerEvent event) {
    return infrared_scene_universal_common_on_event(context, event);
}

void infrared_scene_universal_ac_on_exit(void* context) {
    infrared_scene_universal_common_on_exit(context);
}
