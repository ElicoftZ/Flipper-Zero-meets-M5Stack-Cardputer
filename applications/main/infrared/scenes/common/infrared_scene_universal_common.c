#include "../../infrared_app_i.h"

#include "infrared_scene_universal_common.h"

#include <dolphin/dolphin.h>

void infrared_scene_universal_grid_slot(
    uint32_t index,
    uint32_t total,
    const Icon* icon,
    uint8_t* x,
    uint8_t* y) {
    /* Landscape handheld: 128x64 with the keyboard underneath. The portrait
     * panels these remotes were authored for put most buttons off screen, so
     * draw a control centre: an 8 px band for the remote name, then two rows
     * of columns, each cell holding a button name and its icon. */
    const uint8_t columns = (total <= 6) ? 3 : 4;
    const uint8_t cell_w = 128 / columns;
    const uint8_t title_h = 8;
    const uint8_t cell_h = (64 - title_h) / 2;
    const uint8_t label_h = 8;
    const uint32_t column = index % columns;
    const uint32_t row = index / columns;
    const int16_t icon_h = icon_get_height(icon);
    const int16_t area = cell_h - label_h;
    int16_t icon_y = title_h + row * cell_h + label_h;

    /* Taller icons are centred on the cell, not just on the free area, so the
     * few pixels they cannot fit above their name are split top and bottom
     * instead of running into the next row. */
    if(icon_h > area) {
        icon_y -= (icon_h - area + 1) / 2;
    } else {
        icon_y += (area - icon_h) / 2;
    }

    *x = (uint8_t)(column * cell_w + (cell_w - icon_get_width(icon)) / 2);
    *y = (uint8_t)icon_y;
}
void infrared_scene_universal_grid_title(ButtonPanel* button_panel, const char* title) {
    /* Remote name, centred across the top band, so a glance at the screen
     * says whether this is the TV, the AC or the LED remote. */
    const uint8_t width = (uint8_t)(strlen(title) * 5);
    button_panel_add_label(button_panel, (uint8_t)((128 - width) / 2), 7, FontSecondary, title);
}

static const char* infrared_scene_universal_grid_alias(const char* name) {
    static const struct {
        const char* name;
        const char* label;
    } aliases[] = {
        {"Power", "Power"},
        {"Power_on", "On"},
        {"Power_off", "Off"},
        {"Mute", "Mute"},
        {"Mode", "Mode"},
        {"Rotate", "Swing"},
        {"Timer", "Timer"},
        {"Speed_up", "Spd+"},
        {"Speed_dn", "Spd-"},
        {"Vol_up", "Vol+"},
        {"Vol_dn", "Vol-"},
        {"Ch_next", "Ch+"},
        {"Ch_prev", "Ch-"},
        {"Play", "Play"},
        {"Pause", "Pause"},
        {"Prev", "Prev"},
        {"Next", "Next"},
        {"Brightness_up", "Br+"},
        {"Brightness_dn", "Br-"},
        {"Red", "Red"},
        {"Green", "Green"},
        {"Blue", "Blue"},
        {"White", "White"},
        {"Off", "Off"},
        {"Dh", "Dry"},
        {"Cool_hi", "Cool+"},
        {"Cool_lo", "Cool-"},
        {"Heat_hi", "Heat+"},
        {"Heat_lo", "Heat-"},
    };

    for(size_t i = 0; i < COUNT_OF(aliases); ++i) {
        if(strcmp(name, aliases[i].name) == 0) return aliases[i].label;
    }
    return name;
}

void infrared_scene_universal_grid_label(
    ButtonPanel* button_panel,
    uint32_t index,
    uint32_t total,
    const char* name) {
    const uint8_t columns = (total <= 6) ? 3 : 4;
    const uint8_t cell_w = 128 / columns;
    const uint8_t cell_h = (64 - 8) / 2;
    const uint8_t row = (uint8_t)(index / columns);
    const char* label = infrared_scene_universal_grid_alias(name);

    /* FontSecondary is proportional and there is no canvas to measure with
     * here, so centre with a five pixel average advance and clamp into the
     * cell: a one pixel overshoot is invisible, a lost character is not. */
    const uint8_t width = (uint8_t)(strlen(label) * 5);
    const uint8_t column_x = (uint8_t)((index % columns) * cell_w);
    const uint8_t x = (width + 2 < cell_w) ? (uint8_t)(column_x + (cell_w - width) / 2) :
                                            (uint8_t)(column_x + 1);
    const uint8_t y = (uint8_t)(8 + row * cell_h + 7);

    button_panel_add_label(button_panel, x, y, FontSecondary, label);
}

#pragma pack(push, 1)
typedef union {
    uint32_t packed_value;
    struct {
        bool is_paused;
        uint8_t padding;
        uint16_t signal_index;
    };
} InfraredSceneState;
#pragma pack(pop)

void infrared_scene_universal_common_item_callback(void* context, uint32_t index, InputType type) {
    InfraredApp* infrared = context;
    if(type == InputTypeShort) {
        uint32_t event = infrared_custom_event_pack(InfraredCustomEventTypeButtonSelected, index);
        view_dispatcher_send_custom_event(infrared->view_dispatcher, event);
    }
}

static void infrared_scene_universal_common_progress_input_callback(
    void* context,
    InfraredProgressViewInput input) {
    InfraredApp* infrared = context;
    uint32_t event = infrared_custom_event_pack(InfraredCustomEventTypePopupInput, input);
    view_dispatcher_send_custom_event(infrared->view_dispatcher, event);
}

static void
    infrared_scene_universal_common_show_popup(InfraredApp* infrared, uint32_t record_count) {
    ViewStack* view_stack = infrared->view_stack;
    InfraredProgressView* progress = infrared->progress;
    infrared_progress_view_set_progress_total(progress, record_count);
    infrared_progress_view_set_input_callback(
        progress, infrared_scene_universal_common_progress_input_callback, infrared);
    view_stack_add_view(view_stack, infrared_progress_view_get_view(progress));
    infrared_play_notification_message(infrared, InfraredNotificationMessageBlinkStartSend);
}

static void infrared_scene_universal_common_hide_popup(InfraredApp* infrared) {
    ViewStack* view_stack = infrared->view_stack;
    InfraredProgressView* progress = infrared->progress;
    view_stack_remove_view(view_stack, infrared_progress_view_get_view(progress));
    infrared_play_notification_message(infrared, InfraredNotificationMessageBlinkStop);
}

static int32_t infrared_scene_universal_common_task_callback(void* context) {
    InfraredApp* infrared = context;
    const InfraredErrorCode error = infrared_brute_force_calculate_messages(infrared->brute_force);
    view_dispatcher_send_custom_event(
        infrared->view_dispatcher,
        infrared_custom_event_pack(InfraredCustomEventTypeTaskFinished, 0));

    return error;
}

void infrared_scene_universal_common_on_enter(void* context) {
    InfraredApp* infrared = context;
    view_set_orientation(view_stack_get_view(infrared->view_stack), ViewOrientationHorizontal);
    view_stack_add_view(infrared->view_stack, button_panel_get_view(infrared->button_panel));

    // Load universal remote data in background
    infrared_blocking_task_start(infrared, infrared_scene_universal_common_task_callback);
}

static void infrared_scene_universal_common_handle_popup_input(
    InfraredApp* infrared,
    InfraredProgressViewInput input) {
    InfraredBruteForce* brute_force = infrared->brute_force;
    SceneManager* scene_manager = infrared->scene_manager;
    uint32_t scene_id = scene_manager_get_current_scene(infrared->scene_manager);
    switch(input) {
    case InfraredProgressViewInputStop: {
        infrared_brute_force_stop(brute_force);
        infrared_scene_universal_common_hide_popup(infrared);
        break;
    }

    case InfraredProgressViewInputPause: {
        infrared_play_notification_message(infrared, InfraredNotificationMessageBlinkStop);
        infrared_progress_view_set_paused(infrared->progress, true);
        InfraredSceneState scene_state = {
            .packed_value = scene_manager_get_scene_state(scene_manager, scene_id)};
        scene_state.is_paused = true;
        if(scene_state.signal_index)
            scene_state.signal_index--; // when running, the state stores the next index
        scene_manager_set_scene_state(scene_manager, scene_id, scene_state.packed_value);
        break;
    }

    case InfraredProgressViewInputResume: {
        infrared_play_notification_message(infrared, InfraredNotificationMessageBlinkStartSend);
        infrared_progress_view_set_paused(infrared->progress, false);
        InfraredSceneState scene_state = {
            .packed_value = scene_manager_get_scene_state(scene_manager, scene_id)};
        scene_state.is_paused = false;
        scene_manager_set_scene_state(scene_manager, scene_id, scene_state.packed_value);
        break;
    }

    case InfraredProgressViewInputNextSignal: {
        InfraredSceneState scene_state = {
            .packed_value = scene_manager_get_scene_state(scene_manager, scene_id)};
        scene_state.signal_index++;
        if(infrared_progress_view_set_progress(infrared->progress, scene_state.signal_index + 1))
            scene_manager_set_scene_state(scene_manager, scene_id, scene_state.packed_value);
        break;
    }

    case InfraredProgressViewInputPreviousSignal: {
        InfraredSceneState scene_state = {
            .packed_value = scene_manager_get_scene_state(scene_manager, scene_id)};
        if(scene_state.signal_index) {
            scene_state.signal_index--;
            if(infrared_progress_view_set_progress(
                   infrared->progress, scene_state.signal_index + 1))
                scene_manager_set_scene_state(scene_manager, scene_id, scene_state.packed_value);
        }
        break;
    }

    case InfraredProgressViewInputSendSingle: {
        InfraredSceneState scene_state = {
            .packed_value = scene_manager_get_scene_state(scene_manager, scene_id)};
        infrared_play_notification_message(infrared, InfraredNotificationMessageBlinkStartSend);
        infrared_brute_force_send(infrared->brute_force, scene_state.signal_index);
        infrared_play_notification_message(infrared, InfraredNotificationMessageBlinkStop);
        break;
    }

    default:
        furi_crash();
    }
}

bool infrared_scene_universal_common_on_event(void* context, SceneManagerEvent event) {
    InfraredApp* infrared = context;
    SceneManager* scene_manager = infrared->scene_manager;
    InfraredBruteForce* brute_force = infrared->brute_force;
    uint32_t scene_id = scene_manager_get_current_scene(infrared->scene_manager);
    bool consumed = false;

    if(infrared_brute_force_is_started(brute_force)) {
        if(event.type == SceneManagerEventTypeTick) {
            InfraredSceneState scene_state = {
                .packed_value = scene_manager_get_scene_state(scene_manager, scene_id)};

            if(!scene_state.is_paused) {
                bool success = infrared_brute_force_send(brute_force, scene_state.signal_index);
                if(success) {
                    success = infrared_progress_view_set_progress(
                        infrared->progress, scene_state.signal_index + 1);
                    scene_state.signal_index++;
                    scene_manager_set_scene_state(
                        scene_manager, scene_id, scene_state.packed_value);
                }
                if(!success) {
                    infrared_brute_force_stop(brute_force);
                    infrared_scene_universal_common_hide_popup(infrared);
                }
                consumed = true;
            }
        } else if(event.type == SceneManagerEventTypeCustom) {
            uint16_t event_type;
            int16_t event_value;
            infrared_custom_event_unpack(event.event, &event_type, &event_value);
            if(event_type == InfraredCustomEventTypePopupInput) {
                infrared_scene_universal_common_handle_popup_input(infrared, event_value);
                consumed = true;
            }
        }
    } else {
        if(event.type == SceneManagerEventTypeBack) {
            scene_manager_previous_scene(scene_manager);
            consumed = true;
        } else if(event.type == SceneManagerEventTypeCustom) {
            uint16_t event_type;
            int16_t event_value;
            infrared_custom_event_unpack(event.event, &event_type, &event_value);

            if(event_type == InfraredCustomEventTypeButtonSelected) {
                uint32_t record_count;
                if(infrared_brute_force_start(brute_force, event_value, &record_count)) {
                    scene_manager_set_scene_state(infrared->scene_manager, scene_id, 0);
                    dolphin_deed(
                        furi_hal_infrared_get_tx_output() != FuriHalInfraredTxPinInternal ?
                            DolphinDeedIrSendExt :
                            DolphinDeedIrSend);
                    infrared_scene_universal_common_show_popup(infrared, record_count);
                } else {
                    scene_manager_next_scene(scene_manager, InfraredSceneErrorDatabases);
                }
            } else if(event_type == InfraredCustomEventTypeTaskFinished) {
                const InfraredErrorCode task_error = infrared_blocking_task_finalize(infrared);

                if(INFRARED_ERROR_PRESENT(task_error)) {
                    scene_manager_next_scene(infrared->scene_manager, InfraredSceneErrorDatabases);
                } else {
                    view_dispatcher_switch_to_view(infrared->view_dispatcher, InfraredViewStack);
                }
            }
            consumed = true;
        }
    }

    return consumed;
}

void infrared_scene_universal_common_on_exit(void* context) {
    InfraredApp* infrared = context;
    ButtonPanel* button_panel = infrared->button_panel;
    view_stack_remove_view(infrared->view_stack, button_panel_get_view(button_panel));
    infrared_brute_force_reset(infrared->brute_force);
    button_panel_reset(button_panel);
}
