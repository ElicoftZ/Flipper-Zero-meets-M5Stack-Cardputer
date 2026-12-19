#include "python_app.h"
#include "python_ui.h"

#include <furi.h>
#include <furi_hal.h>
#include <dialogs/dialogs.h>
#include <btshim/btshim.h>
#include "wlan_app/wlan_hal.h"

#include <esp_heap_caps.h>
#include <storage/storage.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "PythonApp"

/* The app owns ~90 KB while a script runs: 48 KB MicroPython heap, up to
 * 16 KB source, 12 KB worker stack, 7.7 KB DMA stripe, output ring and the
 * two structs. Stop WiFi and BLE first and refuse before allocating if the
 * free internal heap cannot cover that with headroom. */
#define PYTHON_APP_MIN_FREE_INTERNAL    (96 * 1024)
#define PYTHON_APP_MIN_LARGEST_INTERNAL (56 * 1024)

static void python_app_input_callback(const void* value, void* context) {
    PythonApp* app = context;
    if(!app || !value) return;
    furi_message_queue_put(app->events, value, 0);
}

static void python_app_suspend_radios(void) {
    if(wlan_hal_is_started()) {
        wlan_hal_disconnect();
        wlan_hal_stop();
        wlan_hal_worker_release();
    }

    /* wlan_hal_stop() restores the BT stack asynchronously when WiFi had
     * taken the radio over. Let that request land before suspending, or the
     * stack would come back up behind Python app. */
    for(int i = 0; i < 200 && bt_start_async_pending(); i++) {
        furi_delay_ms(10);
    }

    bt_suspend_for_heavy_app();
}

static bool python_app_have_ram(void) {
    const size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if(free_internal >= PYTHON_APP_MIN_FREE_INTERNAL &&
       largest_internal >= PYTHON_APP_MIN_LARGEST_INTERNAL) {
        return true;
    }
    FURI_LOG_W(
        TAG,
        "app gate: %u B free, %u B largest; need %u B free, %u B largest",
        (unsigned)free_internal,
        (unsigned)largest_internal,
        (unsigned)PYTHON_APP_MIN_FREE_INTERNAL,
        (unsigned)PYTHON_APP_MIN_LARGEST_INTERNAL);
    return false;
}

static void python_app_show_low_ram(void) {
    DialogsApp* dialogs = furi_record_open(RECORD_DIALOGS);
    DialogMessage* message = dialog_message_alloc();
    dialog_message_set_header(message, "Python Unavailable", 64, 8, AlignCenter, AlignTop);
    dialog_message_set_text(
        message,
        "Not enough free RAM to\nstart MicroPython on\nthis board (no PSRAM).",
        64,
        34,
        AlignCenter,
        AlignCenter);
    dialog_message_set_buttons(message, NULL, NULL, "OK");
    dialog_message_show(dialogs, message);
    dialog_message_free(message);
    furi_record_close(RECORD_DIALOGS);
}

static bool python_app_ends_with_py(const char* name) {
    const size_t length = strlen(name);
    if(length < 4) return false;
    const char* tail = name + length - 3;
    return tail[0] == '.' &&
           (tail[1] == 'p' || tail[1] == 'P') &&
           (tail[2] == 'y' || tail[2] == 'Y');
}

void python_app_refresh_files(PythonApp* app) {
    if(!app) return;
    app->file_count = 0;
    app->selected = 0;
    app->scroll = 0;

    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_simply_mkdir(storage, PYTHON_APP_DIR);

    File* dir = storage_file_alloc(storage);
    if(storage_dir_open(dir, PYTHON_APP_DIR)) {
        char name[PYTHON_APP_NAME_MAX];
        FileInfo info;
        while(app->file_count < PYTHON_APP_MAX_FILES &&
              storage_dir_read(dir, &info, name, sizeof(name))) {
            if(info.flags & FSF_DIRECTORY) continue;
            if(name[0] == '.') continue;
            if(!python_app_ends_with_py(name)) continue;
            snprintf(
                app->files[app->file_count],
                PYTHON_APP_NAME_MAX,
                "%s",
                name);
            app->file_count++;
        }
        storage_dir_close(dir);
    } else {
        FURI_LOG_W(TAG, "cannot open %s", PYTHON_APP_DIR);
    }
    storage_file_free(dir);
    furi_record_close(RECORD_STORAGE);

    FURI_LOG_I(TAG, "found %u .py files in %s", (unsigned)app->file_count, PYTHON_APP_DIR);
}

void python_app_run_selected(PythonApp* app) {
    if(!app || app->file_count == 0) return;
    if(app->selected >= app->file_count) app->selected = 0;

    if(app->runtime) {
        python_runtime_free(app->runtime);
        app->runtime = NULL;
    }

    char path[PYTHON_PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", PYTHON_APP_DIR, app->files[app->selected]);

    app->runtime = python_runtime_alloc();
    app->output_scroll = 0;
    app->screen = PythonScreenRun;
    app->last_state = PythonRunRunning;
    if(!python_runtime_start(app->runtime, path)) {
        app->last_state = PythonRunError;
    }
    app->dirty = true;
}

int32_t python_app(void* p) {
    UNUSED(p);

    /* Stop BLE/WiFi first so their RAM is in the freed pool the gate reads,
     * and nothing of either stack runs while the script worker is up. */
    python_app_suspend_radios();

    if(!python_app_have_ram()) {
        python_app_show_low_ram();
        bt_resume_after_heavy_app();
        return 0;
    }

    PythonApp* app = malloc(sizeof(PythonApp));
    furi_check(app);
    memset(app, 0, sizeof(PythonApp));

    app->gui = furi_record_open(RECORD_GUI);
    app->events = furi_message_queue_alloc(PYTHON_APP_QUEUE, sizeof(InputEvent));
    app->input = furi_record_open(RECORD_INPUT_EVENTS);
    app->input_sub = furi_pubsub_subscribe(app->input, python_app_input_callback, app);
    app->screen = PythonScreenList;
    app->last_state = PythonRunIdle;

    python_app_refresh_files(app);
    python_ui_alloc(app);
    python_ui_draw(app);

    uint32_t last_anim = furi_get_tick();
    bool running = true;

    while(running && !app->quit) {
        InputEvent event;
        if(furi_message_queue_get(
               app->events, &event, furi_ms_to_ticks(PYTHON_APP_LOOP_MS)) == FuriStatusOk) {
            do {
                if(!python_ui_input(app, &event)) {
                    running = false;
                    break;
                }
            } while(furi_message_queue_get(app->events, &event, 0) == FuriStatusOk);
        }
        if(!running || app->quit) break;

        if(app->runtime) {
            const PythonRunState state = python_runtime_state(app->runtime);
            if(state != app->last_state) {
                app->last_state = state;
                app->dirty = true;
            }
            if(state == PythonRunRunning) {
                const uint32_t now = furi_get_tick();
                if(now - last_anim >= furi_ms_to_ticks(100)) {
                    last_anim = now;
                    app->anim_frame++;
                    app->dirty = true;
                }
            }
        }

        if(app->dirty) {
            app->dirty = false;
            python_ui_draw(app);
        }
    }

    if(app->runtime) {
        python_runtime_free(app->runtime);
        app->runtime = NULL;
    }
    python_ui_free(app);

    furi_pubsub_unsubscribe(app->input, app->input_sub);
    furi_message_queue_free(app->events);
    furi_record_close(RECORD_INPUT_EVENTS);
    furi_record_close(RECORD_GUI);
    free(app);

    bt_resume_after_heavy_app();
    return 0;
}
