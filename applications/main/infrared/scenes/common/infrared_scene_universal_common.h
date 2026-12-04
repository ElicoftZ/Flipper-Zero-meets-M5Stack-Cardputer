#pragma once

#include <gui/scene_manager.h>
#include <gui/icon.h>
#include <gui/modules/button_panel.h>

void infrared_scene_universal_grid_slot(
    uint32_t index,
    uint32_t total,
    const Icon* icon,
    uint8_t* x,
    uint8_t* y);

void infrared_scene_universal_grid_label(
    ButtonPanel* button_panel,
    uint32_t index,
    uint32_t total,
    const char* name);

void infrared_scene_universal_grid_title(ButtonPanel* button_panel, const char* title);

void infrared_scene_universal_common_on_enter(void* context);
bool infrared_scene_universal_common_on_event(void* context, SceneManagerEvent event);
void infrared_scene_universal_common_on_exit(void* context);
void infrared_scene_universal_common_item_callback(void* context, uint32_t index, InputType type);
