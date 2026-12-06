#include "../lora_app.h"

#include <gui/canvas.h>
#include <gui/view.h>

#include <stdio.h>
#include <string.h>

typedef struct {
    LoraApp* app;
} LoraMonitorModel;

static void lora_monitor_hex(char* out, size_t out_size, const uint8_t* data, uint8_t length) {
    size_t position = 0;
    for(uint8_t i = 0; i < length && position + 3 < out_size; i++) {
        position += (size_t)snprintf(out + position, out_size - position, "%02X", data[i]);
    }
    out[position] = '\0';
}

static void lora_monitor_draw(Canvas* canvas, void* model) {
    LoraMonitorModel* m = model;
    LoraApp* app = m->app;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontSecondary);

    LoraRadioStatus status;
    memset(&status, 0, sizeof(status));
    status.rssi = -127;
    lora_radio_get_status(app->radio, &status);

    const int width = (int)canvas_width(canvas);
    char line[64];

    snprintf(line, sizeof(line), "LoRa Monitor %s", status.active ? "RX" : "off");
    canvas_draw_str(canvas, 2, 9, line);
    canvas_draw_line(canvas, 0, 12, width - 1, 12);

    if(!status.active) {
        canvas_draw_str(canvas, 2, 30, "Radio is not running.");
        canvas_draw_str(canvas, 2, 42, "Open Chat or Beacon first.");
        return;
    }

    snprintf(line, sizeof(line), "RSSI %d dBm   SNR %d dB", (int)status.rssi, (int)status.snr);
    canvas_draw_str(canvas, 2, 23, line);

    /* -120..-20 dBm across the full width; clamp so a bogus value cannot
     * paint outside the frame. */
    int level = status.rssi;
    if(level < -120) level = -120;
    if(level > -20) level = -20;
    const int bar_width = width - 4;
    const int filled = ((level + 120) * bar_width) / 100;
    canvas_draw_frame(canvas, 2, 26, (size_t)bar_width, 7);
    if(filled > 1) canvas_draw_box(canvas, 3, 27, (size_t)(filled - 1), 5);

    snprintf(
        line,
        sizeof(line),
        "RX %lu  TX %lu  RLY %lu",
        (unsigned long)status.rx_count,
        (unsigned long)status.tx_count,
        (unsigned long)status.relay_count);
    canvas_draw_str(canvas, 2, 45, line);

    snprintf(
        line,
        sizeof(line),
        "FRN %lu  CRC %lu  F%lu",
        (unsigned long)status.foreign_count,
        (unsigned long)status.crc_errors,
        (unsigned long)status.tx_fail);
    canvas_draw_str(canvas, 2, 56, line);

    if(status.last_rx_tick) {
        const uint32_t age = (furi_get_tick() - status.last_rx_tick) / 1000u;
        if(status.last_type) {
            snprintf(
                line,
                sizeof(line),
                "LAST %08lX id %lX",
                (unsigned long)status.last_src,
                (unsigned long)status.last_id);
        } else {
            snprintf(
                line,
                sizeof(line),
                "FOREIGN %u B  %us ago",
                status.last_len,
                (unsigned)age);
        }
        canvas_draw_str(canvas, 2, 69, line);
    } else {
        canvas_draw_str(canvas, 2, 69, "WAITING FOR PACKETS");
    }

    if(status.last_type) {
        snprintf(
            line,
            sizeof(line),
            "TYPE %s  %u B",
            status.last_type == LoraProtoTypeChat ? "CHAT" :
            status.last_type == LoraProtoTypeBeacon ? "BEACON" :
                                                       "OTHER",
            status.last_len);
        canvas_draw_str(canvas, 2, 80, line);
    } else if(status.last_len) {
        char hex[32];
        lora_monitor_hex(hex, sizeof(hex), status.last_raw, status.last_len);
        snprintf(line, sizeof(line), "RAW %s", hex);
        canvas_draw_str(canvas, 2, 80, line);
    }

    char freq[16];
    lora_settings_frequency_label(app->settings.frequency, freq, sizeof(freq));
    snprintf(
        line,
        sizeof(line),
        "%s SF%u BW%s CR4/%u",
        freq,
        app->settings.sf,
        lora_settings_bw_label(app->settings.bw),
        app->settings.cr + 4);
    canvas_draw_str(canvas, 2, 96, line);

    snprintf(
        line,
        sizeof(line),
        "MESH %s  PWR %d dBm",
        app->settings.mesh_relay ? "relay" : "off",
        (int)app->settings.power);
    canvas_draw_str(canvas, 2, 107, line);

    snprintf(line, sizeof(line), "PEERS %u  %s", app->peer_count, app->settings.callsign);
    canvas_draw_str(canvas, 2, 118, line);
}

static bool lora_monitor_input(InputEvent* event, void* context) {
    (void)context;
    (void)event;
    return false;
}

View* lora_monitor_view_alloc(LoraApp* app) {
    View* view = view_alloc();
    view_set_context(view, app);
    view_allocate_model(view, ViewModelTypeLockFree, sizeof(LoraMonitorModel));
    LoraMonitorModel* model = view_get_model(view);
    model->app = app;
    view_commit_model(view, false);

    view_set_draw_callback(view, lora_monitor_draw);
    view_set_input_callback(view, lora_monitor_input);
    view_set_previous_callback(view, lora_app_previous_callback);
    return view;
}
