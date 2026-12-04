#include "nrf24_sentinel_view.h"

#include <gui/canvas.h>
#include <gui/elements.h>
#include <gui/view_dispatcher.h>
#include <input/input.h>
#include <assets_icons.h>
#include <stdio.h>

#define SENT_BAR_TOP    32
#define SENT_BAR_BOTTOM 51
#define SENT_HOT_LEVEL  230 /* matches the scene's "hot channel" threshold */
#define SENT_BAR_X(ch)  (2 + (int)(ch))

static const char* nrf24_sentinel_verdict_label(uint8_t verdict) {
    switch(verdict) {
    case Nrf24SentinelVerdictClear:
        return "CLEAR";
    case Nrf24SentinelVerdictCongestion:
        return "CONGEST";
    case Nrf24SentinelVerdictCarrier:
        return "CARRIER";
    case Nrf24SentinelVerdictHopping:
        return "HOPPING";
    case Nrf24SentinelVerdictWideband:
        return "WIDEBAND";
    case Nrf24SentinelVerdictNoSignal:
        return "NO SIG";
    case Nrf24SentinelVerdictBleCarrier:
        return "BLE CW";
    case Nrf24SentinelVerdictBleFlood:
        return "BLE FLOOD";
    default:
        return "?";
    }
}

/* A = anomaly (inverted badge), clear/no-signal = plain outline. */
static bool nrf24_sentinel_verdict_is_anomaly(uint8_t verdict) {
    return verdict == Nrf24SentinelVerdictCarrier || verdict == Nrf24SentinelVerdictHopping ||
           verdict == Nrf24SentinelVerdictWideband ||
           verdict == Nrf24SentinelVerdictBleCarrier ||
           verdict == Nrf24SentinelVerdictBleFlood;
}

/* One BLE advertising channel chip: plain = quiet, frame = busy, filled = stuck
 * at full occupancy. Same visual language as the verdict badge. */
static void nrf24_sentinel_draw_ble_chip(Canvas* canvas, int x, const char* label, uint8_t state) {
    if(state >= 2) {
        canvas_draw_box(canvas, x, 0, 14, 11);
        canvas_set_color(canvas, ColorWhite);
    } else if(state == 1) {
        canvas_draw_rframe(canvas, x, 0, 14, 11, 2);
    }
    canvas_draw_str_aligned(canvas, x + 7, 1, AlignCenter, AlignTop, label);
    canvas_set_color(canvas, ColorBlack);
}

static void nrf24_sentinel_draw_bars(Canvas* canvas, const Nrf24SentinelModel* model) {
    const int height = SENT_BAR_BOTTOM - SENT_BAR_TOP;

    canvas_draw_frame(canvas, 0, SENT_BAR_TOP - 1, 128, height + 2);
    canvas_draw_line(canvas, 0, SENT_BAR_BOTTOM, 127, SENT_BAR_BOTTOM);

    /* Dotted guide at the "hot" (>= 90%) level: anything reaching it is a
     * channel that is busy essentially all the time. */
    int hot_y = SENT_BAR_BOTTOM - (SENT_HOT_LEVEL * height) / 255;
    for(int x = 1; x < 127; x += 4) canvas_draw_dot(canvas, x, hot_y);

    for(int c = 0; c < NRF24_SENTINEL_CHANNELS; c++) {
        int x = SENT_BAR_X(c);
        if(x > 127) break;

        /* Baseline tick first, so a bar taller than the baseline hides it and
         * the tick stays visible exactly where the channel is at/below it. */
        if(model->baseline_valid) {
            int base_h = (model->baseline[c] * height) / 255;
            canvas_draw_dot(canvas, x, SENT_BAR_BOTTOM - base_h);
        }

        int h = (model->occupancy[c] * height) / 255;
        if(h > 0) canvas_draw_line(canvas, x, SENT_BAR_BOTTOM - h, x, SENT_BAR_BOTTOM - 1);
    }

    /* Mark the BLE advertising channels over the bars (dashed column + solid
     * head) so 2402/2426/2480 MHz can be found at a glance. */
    for(uint8_t i = 0; i < NRF24_SENTINEL_BLE_ADV; i++) {
        int x = SENT_BAR_X(nrf24_sentinel_ble_ch[i]);
        canvas_set_color(canvas, ColorWhite);
        canvas_draw_box(canvas, x, SENT_BAR_TOP, 1, 3);
        canvas_set_color(canvas, ColorBlack);
        for(int y = SENT_BAR_TOP + 4 + 2 * i; y < SENT_BAR_BOTTOM; y += 4)
            canvas_draw_dot(canvas, x, y);
    }
}

static void nrf24_sentinel_draw_log(Canvas* canvas, const Nrf24SentinelModel* model, int y) {
    if(model->log_count == 0) {
        canvas_draw_str_aligned(canvas, 127, y, AlignRight, AlignTop, "no events");
        return;
    }
    /* Newest event, right-aligned: kind, channel and how long it lasted (a
     * trailing '+' means it is still running). */
    const Nrf24SentinelEvent* e = &model->log[0];
    char line[32];
    snprintf(
        line,
        sizeof(line),
        "%s c%u %lus%s",
        nrf24_sentinel_verdict_label(e->kind),
        e->peak_ch,
        e->dur_ms / 1000UL,
        model->event_active ? "+" : "");
    canvas_draw_str_aligned(canvas, 127, y, AlignRight, AlignTop, line);
}

static void nrf24_sentinel_draw_callback(Canvas* canvas, void* _model) {
    Nrf24SentinelModel* model = _model;
    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontSecondary);

    if(!model->hardware_ok) {
        canvas_draw_icon(canvas, 60, 18, &I_Quest_7x8);
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str_aligned(canvas, 64, 34, AlignCenter, AlignCenter, "No NRF24 module");
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(canvas, 64, 48, AlignCenter, AlignCenter, "Check the module");
        return;
    }

    /* ── Row 0: verdict badge ── */
    const char* verdict = model->calibrating ? "CALIB" :
                          nrf24_sentinel_verdict_label(model->verdict);
    int bw = canvas_string_width(canvas, verdict) + 7;
    int bx = 127 - bw;
    if(model->calibrating || nrf24_sentinel_verdict_is_anomaly(model->verdict)) {
        canvas_draw_box(canvas, bx, 0, bw, 11);
        canvas_set_color(canvas, ColorWhite);
        canvas_draw_str_aligned(canvas, bx + bw / 2, 1, AlignCenter, AlignTop, verdict);
        canvas_set_color(canvas, ColorBlack);
    } else {
        canvas_draw_rframe(canvas, bx, 0, bw, 11, 2);
        canvas_draw_str_aligned(canvas, bx + bw / 2, 1, AlignCenter, AlignTop, verdict);
    }
    canvas_draw_str_aligned(canvas, 0, 1, AlignLeft, AlignTop, "BLE");
    for(uint8_t i = 0; i < NRF24_SENTINEL_BLE_ADV; i++) {
        char chip[3];
        snprintf(chip, sizeof(chip), "%u", 37u + i);
        nrf24_sentinel_draw_ble_chip(canvas, 17 + 14 * (int)i, chip, model->ble_state[i]);
    }

    /* ── Row 1: peak / hot count / delta vs baseline, then either how long the
     * current anomaly has lasted or the last sweep time ── */
    char line[40];
    if(model->baseline_valid) {
        if(model->event_active) {
            snprintf(
                line,
                sizeof(line),
                "pk%u%% h%u d+%u %us",
                (unsigned)((model->peak_occ * 100u) / 255u),
                model->hot_count,
                (unsigned)((model->raise * 100u) / 255u),
                (unsigned)model->event_s);
        } else {
            snprintf(
                line,
                sizeof(line),
                "pk%u%% h%u d+%u %ums",
                (unsigned)((model->peak_occ * 100u) / 255u),
                model->hot_count,
                (unsigned)((model->raise * 100u) / 255u),
                model->sweep_ms);
        }
    } else {
        snprintf(
            line,
            sizeof(line),
            "pk%u%% h%u base? %ums",
            (unsigned)((model->peak_occ * 100u) / 255u),
            model->hot_count,
            model->sweep_ms);
    }
    canvas_draw_str_aligned(canvas, 0, 11, AlignLeft, AlignTop, line);

    /* ── Row 2: peak channel + newest logged event ── */
    if(model->verdict == Nrf24SentinelVerdictNoSignal) {
        canvas_draw_str_aligned(canvas, 0, 20, AlignLeft, AlignTop, "nothing on 2.4G");
    } else {
        snprintf(line, sizeof(line), "c%u %uMHz", model->peak_ch, 2400u + model->peak_ch);
        canvas_draw_str_aligned(canvas, 0, 20, AlignLeft, AlignTop, line);
    }
    nrf24_sentinel_draw_log(canvas, model, 20);

    /* ── Heat map: one bar per nRF24 channel, 2400..2525 MHz ── */
    nrf24_sentinel_draw_bars(canvas, model);

    elements_button_left(canvas, "Base");
    elements_button_center(canvas, model->running ? "Stop" : "Run");
}

static bool nrf24_sentinel_input_callback(InputEvent* event, void* context) {
    ViewDispatcher* vd = context;

    switch(event->key) {
    case InputKeyOk:
        if(event->type == InputTypeShort) {
            view_dispatcher_send_custom_event(vd, Nrf24SentinelEventToggle);
            return true;
        }
        return false;
    case InputKeyLeft:
        if(event->type != InputTypeShort) return false;
        view_dispatcher_send_custom_event(vd, Nrf24SentinelEventCalibrate);
        return true;
    default:
        return false;
    }
}

View* nrf24_sentinel_view_alloc(void) {
    View* view = view_alloc();
    view_allocate_model(view, ViewModelTypeLocking, sizeof(Nrf24SentinelModel));
    view_set_draw_callback(view, nrf24_sentinel_draw_callback);
    view_set_input_callback(view, nrf24_sentinel_input_callback);
    return view;
}

void nrf24_sentinel_view_free(View* view) {
    view_free(view);
}
