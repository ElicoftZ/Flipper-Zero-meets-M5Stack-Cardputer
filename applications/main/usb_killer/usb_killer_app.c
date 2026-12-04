#include "usb_killer_engine.h"
#include "usb_killer_script.h"

#include <assets_icons.h>
#include <dialogs/dialogs.h>
#include <furi.h>
#include <furi_hal_usb.h>
#include <furi_hal_usb_hid.h>
#include <furi_hal_usb_tinyusb_composite.h>
#include <gui/canvas.h>
#include <gui/elements.h>
#include <gui/gui.h>
#include <gui/view_port.h>
#include <input/input.h>
#include <storage/storage.h>

#include <stdio.h>
#include <string.h>

#define TAG "UsbKillerApp"

#define USB_KILLER_SCRIPT_EXTENSION ".usk"
#define USB_KILLER_SCRIPT_FOLDER    EXT_PATH("apps_data/usb_killer")
#define USB_KILLER_INPUT_QUEUE_SIZE 8

typedef struct {
    Gui* gui;
    ViewPort* view_port;
    FuriMessageQueue* input_queue;
    DialogsApp* dialogs;
    Storage* storage;
    FuriMutex* mutex;
    UsbKillerEngine* engine;
    UsbKillerConfig config;
    FuriString* script_path;
    uint8_t profile_index;
    bool script_loaded;
    bool exit_requested;
    char notice[40];
} UsbKillerApp;

static const UsbKillerConfig profiles[] = {
    {"Windows cmd", UsbKillerModeCommand, 0, 1, 0, 1, 0, false},
    {"Windows", UsbKillerModeCombo, 120, 512, 2, 0, 0, false},
    {"macOS", UsbKillerModeCombo, 120, 512, 2, 0, 1, false},
    {"ChromeOS", UsbKillerModeStorm, 90, 512, 2, 0, 0, false},
    {"Linux", UsbKillerModeCombo, 120, 512, 2, 0, 4, true},
    {"Universal", UsbKillerModeFuzz, 180, 256, 5, 0, 0, false},
    {"Descriptor sweep", UsbKillerModeFuzz, 180, 256, 5, 0, 0, false},
    {"HID storm", UsbKillerModeStorm, 120, 1024, 0, 0, 0, false},
};

#define PROFILE_COUNT       (sizeof(profiles) / sizeof(profiles[0]))
#define PROFILE_LOAD_SCRIPT PROFILE_COUNT

static void usb_killer_draw(Canvas* canvas, void* context) {
    UsbKillerApp* app = context;
    UsbKillerStatus status;
    FuriString* text = furi_string_alloc();

    furi_mutex_acquire(app->mutex, FuriWaitForever);
    usb_killer_engine_get_status(app->engine, &status);

    canvas_clear(canvas);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 2, 8, "USB KILLER");
    canvas_draw_line(canvas, 0, 11, 127, 11);

    const bool load_entry = !app->script_loaded && app->profile_index == PROFILE_LOAD_SCRIPT;

    canvas_set_font(canvas, FontPrimary);
    furi_string_set_str(text, load_entry ? "Load script..." : app->config.name);
    elements_string_fit_width(canvas, text, 124);
    canvas_draw_str(canvas, 2, 23, furi_string_get_cstr(text));

    canvas_set_font(canvas, FontSecondary);
    if(load_entry) {
        furi_string_set_str(text, "OK to browse");
    } else {
        furi_string_printf(
            text, "%s  b%u", usb_killer_mode_name(app->config.mode), app->config.burst);
    }
    elements_string_fit_width(canvas, text, 124);
    canvas_draw_str(canvas, 2, 33, furi_string_get_cstr(text));

    furi_string_set_str(text, app->notice[0] ? app->notice : status.status);
    elements_string_fit_width(canvas, text, 124);
    canvas_draw_str(canvas, 2, 43, furi_string_get_cstr(text));

    furi_string_printf(
        text,
        "R%lu D%lu C%lu",
        (unsigned long)status.reports,
        (unsigned long)status.descriptors,
        (unsigned long)status.cycles);
    elements_string_fit_width(canvas, text, 124);
    canvas_draw_str(canvas, 2, 53, furi_string_get_cstr(text));

    canvas_draw_str_aligned(
        canvas, 126, 8, AlignRight, AlignBottom, status.usb_connected ? "USB" : "----");

    if(status.active) {
        canvas_draw_str_aligned(canvas, 126, 62, AlignRight, AlignBottom, "OK stop");
    } else {
        canvas_draw_str_aligned(canvas, 126, 62, AlignRight, AlignBottom, "OK run");
    }

    furi_string_free(text);
    furi_mutex_release(app->mutex);
}

static void usb_killer_input(InputEvent* event, void* context) {
    UsbKillerApp* app = context;
    furi_message_queue_put(app->input_queue, event, FuriWaitForever);
}

static void usb_killer_notice(UsbKillerApp* app, const char* text) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    snprintf(app->notice, sizeof(app->notice), "%s", text);
    furi_mutex_release(app->mutex);
}

static void usb_killer_clear_notice(UsbKillerApp* app) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->notice[0] = '\0';
    furi_mutex_release(app->mutex);
}

static void usb_killer_select_profile(UsbKillerApp* app, int8_t delta) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    uint8_t count = (uint8_t)PROFILE_COUNT + 1;

    if(app->script_loaded) {
        app->script_loaded = false;
        app->profile_index = 0;
    } else if(delta > 0) {
        app->profile_index = (uint8_t)((app->profile_index + 1) % count);
    } else if(delta < 0) {
        app->profile_index = (uint8_t)((app->profile_index + count - 1) % count);
    }

    if(app->profile_index < PROFILE_COUNT) {
        app->config = profiles[app->profile_index];
    }
    app->notice[0] = '\0';
    furi_mutex_release(app->mutex);
}

static bool usb_killer_pick_script(UsbKillerApp* app) {
    DialogsFileBrowserOptions options;
    dialog_file_browser_set_basic_options(
        &options, USB_KILLER_SCRIPT_EXTENSION, &I_badusb_10px);
    options.base_path = USB_KILLER_SCRIPT_FOLDER;
    options.skip_assets = true;

    storage_common_mkdir(app->storage, USB_KILLER_SCRIPT_FOLDER);

    FuriString* path = furi_string_alloc_set(USB_KILLER_SCRIPT_FOLDER);
    bool selected = dialog_file_browser_show(app->dialogs, app->script_path, path, &options);
    furi_string_free(path);
    return selected;
}

static void usb_killer_load_script(UsbKillerApp* app) {
    if(!usb_killer_pick_script(app)) {
        usb_killer_notice(app, "no script");
        return;
    }

    UsbKillerConfig loaded;
    char error[48] = {0};
    if(!usb_killer_script_load(
           furi_string_get_cstr(app->script_path), &loaded, error, sizeof(error))) {
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        snprintf(
            app->notice,
            sizeof(app->notice),
            "%.*s",
            (int)sizeof(app->notice) - 1,
            error[0] ? error : "bad script");
        furi_mutex_release(app->mutex);
        return;
    }

    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->config = loaded;
    app->script_loaded = true;
    snprintf(app->notice, sizeof(app->notice), "script loaded");
    furi_mutex_release(app->mutex);
}

static void usb_killer_toggle(UsbKillerApp* app) {
    UsbKillerStatus status;
    usb_killer_engine_get_status(app->engine, &status);

    if(status.active) {
        usb_killer_engine_stop(app->engine);
        usb_killer_notice(app, "stopped");
        return;
    }

    furi_mutex_acquire(app->mutex, FuriWaitForever);
    bool load_entry = !app->script_loaded && (app->profile_index == PROFILE_LOAD_SCRIPT);
    UsbKillerConfig config = app->config;
    furi_mutex_release(app->mutex);

    if(load_entry) {
        usb_killer_load_script(app);
        return;
    }

    if(furi_hal_usb_is_locked()) {
        usb_killer_notice(app, "USB locked");
        return;
    }
    if(furi_hal_usb_composite_is_installed()) {
        usb_killer_notice(app, "USB busy");
        return;
    }

    usb_killer_clear_notice(app);
    if(!usb_killer_engine_start(app->engine, &config)) {
        UsbKillerStatus failed;
        usb_killer_engine_get_status(app->engine, &failed);
        usb_killer_notice(app, failed.status);
    }
}

int32_t usb_killer_app(void* p) {
    UNUSED(p);

    UsbKillerApp* app = calloc(1, sizeof(UsbKillerApp));
    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->engine = usb_killer_engine_alloc();
    app->input_queue =
        furi_message_queue_alloc(USB_KILLER_INPUT_QUEUE_SIZE, sizeof(InputEvent));
    app->script_path = furi_string_alloc_set(USB_KILLER_SCRIPT_FOLDER);
    app->config = profiles[0];

    app->gui = furi_record_open(RECORD_GUI);
    app->dialogs = furi_record_open(RECORD_DIALOGS);
    app->storage = furi_record_open(RECORD_STORAGE);

    app->view_port = view_port_alloc();
    view_port_draw_callback_set(app->view_port, usb_killer_draw, app);
    view_port_input_callback_set(app->view_port, usb_killer_input, app);
    gui_add_view_port(app->gui, app->view_port, GuiLayerFullscreen);

    while(!app->exit_requested) {
        InputEvent event;
        if(furi_message_queue_get(app->input_queue, &event, 100) == FuriStatusOk) {
            UsbKillerStatus status;
            usb_killer_engine_get_status(app->engine, &status);

            if(event.type == InputTypeShort) {
                if(event.key == InputKeyBack) {
                    if(status.active) {
                        usb_killer_engine_stop(app->engine);
                        usb_killer_notice(app, "stopped");
                    } else {
                        app->exit_requested = true;
                    }
                } else if(event.key == InputKeyUp) {
                    if(!status.active) usb_killer_select_profile(app, -1);
                } else if(event.key == InputKeyDown) {
                    if(!status.active) usb_killer_select_profile(app, 1);
                } else if(event.key == InputKeyOk) {
                    usb_killer_toggle(app);
                }
            } else if(event.type == InputTypeRepeat) {
                if(event.key == InputKeyUp && !status.active) {
                    usb_killer_select_profile(app, -1);
                } else if(event.key == InputKeyDown && !status.active) {
                    usb_killer_select_profile(app, 1);
                }
            } else if(event.type == InputTypeLong) {
                if(event.key == InputKeyOk && !status.active) {
                    usb_killer_load_script(app);
                } else if(event.key == InputKeyBack) {
                    usb_killer_engine_stop(app->engine);
                    app->exit_requested = true;
                }
            }
        }

        view_port_update(app->view_port);
    }

    usb_killer_engine_stop(app->engine);

    gui_remove_view_port(app->gui, app->view_port);
    view_port_free(app->view_port);

    furi_record_close(RECORD_STORAGE);
    furi_record_close(RECORD_DIALOGS);
    furi_record_close(RECORD_GUI);

    furi_string_free(app->script_path);
    furi_message_queue_free(app->input_queue);
    furi_mutex_free(app->mutex);
    usb_killer_engine_free(app->engine);
    free(app);

    return 0;
}
