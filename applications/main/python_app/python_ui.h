#pragma once

#include "python_app.h"

/* Python app colour UI: owns the 240x135 ST7789 through gui_direct_draw and
 * paints RGB565 stripes, driven by the Cardputer keyboard. */

void python_ui_alloc(PythonApp* app);
void python_ui_free(PythonApp* app);

/* Handle one input event. Returns false when the user asks to leave the app. */
bool python_ui_input(PythonApp* app, const InputEvent* event);

/* Rebuild the current screen in stripes and push it to the panel. */
void python_ui_draw(PythonApp* app);
