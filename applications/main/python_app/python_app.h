#pragma once

#include <furi.h>
#include <gui/gui.h>
#include <input/input.h>

#include "python_runtime.h"

#define PYTHON_APP_DIR        "/ext/python"
#define PYTHON_APP_MAX_FILES  24
#define PYTHON_APP_NAME_MAX   64
#define PYTHON_APP_QUEUE      16
#define PYTHON_APP_LOOP_MS     50

/* The colour UI is 240x135; these constants keep the layout honest. */
#define PYTHON_UI_W        240
#define PYTHON_UI_H        135
#define PYTHON_UI_HEADER_H 18
#define PYTHON_UI_FOOTER_Y 123
#define PYTHON_UI_ROW_H    18

typedef enum {
    PythonScreenList = 0,
    PythonScreenRun,
} PythonScreen;

typedef struct PythonUi PythonUi;

typedef struct PythonApp {
    Gui* gui;
    FuriPubSub* input;
    FuriPubSubSubscription* input_sub;
    FuriMessageQueue* events;

    PythonUi* ui;
    PythonRuntime* runtime;

    PythonScreen screen;
    char files[PYTHON_APP_MAX_FILES][PYTHON_APP_NAME_MAX];
    uint8_t file_count;
    uint8_t selected;
    uint8_t scroll;

    /* Run screen: lines scrolled back from the newest output line. */
    uint16_t output_scroll;
    volatile bool dirty;
    volatile bool quit;

    uint32_t anim_frame;
    PythonRunState last_state;
} PythonApp;

void python_app_refresh_files(PythonApp* app);
void python_app_run_selected(PythonApp* app);
