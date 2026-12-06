#include "../lora_app.h"

#include <gui/canvas.h>
#include <gui/view.h>

#include <stdio.h>
#include <string.h>

typedef struct {
    LoraApp* app;
} LoraBeaconModel;

static void lora_beacon_draw(Canvas* canvas, void* model) {
    LoraBeaconModel* m = model;
    LoraApp* app = m->app;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontSecondary);

    LoraRadioStatus status;
    memset(&status, 0, sizeof(status));
    lora_radio_get_status(app->radio, &status);

    const int width = (int)canvas_width(canvas);
    char line[48];

    canvas_draw_str(canvas, 2, 9, "LoRa Beacon");
    canvas_draw_line(canvas, 0, 12, width - 1, 12);

    snprintf(line, sizeof(line), "CALL %s", app->settings.callsign);
    canvas_draw_str(canvas, 2, 28, line);

    snprintf(
        line,
        sizeof(line),
        "TX %lu  RX %lu",
        (unsigned long)app->beacons_sent,
        (unsigned long)status.rx_count);
    canvas_draw_str(canvas, 2, 42, line);

    snprintf(line, sizeof(line), "every %u s", LORA_BEACON_MS / 1000u);
    canvas_draw_str(canvas, 2, 56, line);

    if(status.active) {
        const uint32_t now = furi_get_tick();
        const uint32_t elapsed = app->last_beacon_tick ? now - app->last_beacon_tick : LORA_BEACON_MS;
        const uint32_t remaining = elapsed >= LORA_BEACON_MS ? 0 : (LORA_BEACON_MS - elapsed) / 1000u;
        snprintf(line, sizeof(line), "next in %lu s", (unsigned long)remaining);
        canvas_draw_str(canvas, 2, 74, line);
    } else {
        canvas_draw_str(canvas, 2, 74, "radio not running");
    }

    char freq[16];
    lora_settings_frequency_label(app->settings.frequency, freq, sizeof(freq));
    snprintf(
        line,
        sizeof(line),
        "%s SF%u BW%s",
        freq,
        app->settings.sf,
        lora_settings_bw_label(app->settings.bw));
    canvas_draw_str(canvas, 2, 92, line);

    snprintf(
        line,
        sizeof(line),
        "PEERS %u  MESH %s",
        app->peer_count,
        app->settings.mesh_relay ? "on" : "off");
    canvas_draw_str(canvas, 2, 106, line);

    canvas_draw_str(canvas, 2, 124, "OK: send now   DEL: stop");
}

static bool lora_beacon_input(InputEvent* event, void* context) {
    LoraApp* app = context;
    if(event->type == InputTypeShort && event->key == InputKeyOk) {
        lora_app_send_beacon(app);
        return true;
    }
    return false;
}

View* lora_beacon_view_alloc(LoraApp* app) {
    View* view = view_alloc();
    view_set_context(view, app);
    view_allocate_model(view, ViewModelTypeLockFree, sizeof(LoraBeaconModel));
    LoraBeaconModel* model = view_get_model(view);
    model->app = app;
    view_commit_model(view, false);

    view_set_draw_callback(view, lora_beacon_draw);
    view_set_input_callback(view, lora_beacon_input);
    view_set_previous_callback(view, lora_app_previous_callback);
    return view;
}
