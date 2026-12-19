#pragma once

#include "lora_app.h"

/* Meshtasic colour UI: owns the 240x135 ST7789 through gui_direct_draw and
 * paints it in RGB565 stripes, driven by the Cardputer keyboard. */

void lora_ui_alloc(LoraApp* app);
void lora_ui_free(LoraApp* app);

/* Handle one input event. Returns false when the user asks to leave the app
 * (Back on the main menu). */
bool lora_ui_input(LoraApp* app, const InputEvent* event);

/* Rebuild the current screen in stripes and push it to the panel. */
void lora_ui_draw(LoraApp* app);
