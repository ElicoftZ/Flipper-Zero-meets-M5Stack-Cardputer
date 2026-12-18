#include "subghz_jammer.h"

#include "../subghz_jammer.h"

#include <gui/canvas.h>
#include <gui/elements.h>
#include <input/input.h>
#include <stdio.h>

/* Plan track: one tick per step, a full-height marker on the current one. The
 * track shows the plan being walked, so it never implies a wider bandwidth. */
static void subghz_jammer_draw_plan(Canvas* canvas, const SubGhzJammerModel* model) {
    const int sx = 2;
    const int sy = 32;
    const int sw = 124;
    const int sh = 8;

    canvas_draw_frame(canvas, sx, sy, sw, sh);
    if(model->steps == 0) return;

    const int inner = sx + 1;
    const int span = sw - 2;
    int last_x = -1;
    for(uint16_t i = 0; i < model->steps; i++) {
        const int x = inner + ((int)i * span) / (int)model->steps;
        if(x == last_x) continue;
        last_x = x;
        canvas_draw_line(canvas, x, sy + sh - 2, x, sy + sh - 3);
    }

    if(model->running && model->step < model->steps) {
        const int x = inner + ((int)model->step * span) / (int)model->steps;
        canvas_draw_line(canvas, x, sy + 1, x, sy + sh - 2);
    }
}

static void subghz_jammer_draw_callback(Canvas* canvas, void* _model) {
    SubGhzJammerModel* model = _model;
    char line[40];

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);

    if(!model->radio_ok) {
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str_aligned(canvas, 64, 20, AlignCenter, AlignCenter, "No radio");
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(
            canvas,
            64,
            34,
            AlignCenter,
            AlignCenter,
            model->notice[0] ? model->notice : "Sub-GHz module absent");
        canvas_draw_str_aligned(canvas, 64, 48, AlignCenter, AlignCenter, "Back: exit");
        return;
    }

    /* Row 0: band left, strategy badge right (filled while transmitting). */
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 0, 1, AlignLeft, AlignTop, model->band_label);

    const int bw = canvas_string_width(canvas, model->strategy_label) + 7;
    const int bx = 127 - bw;
    if(model->running) {
        canvas_draw_box(canvas, bx, 0, bw, 11);
        canvas_set_color(canvas, ColorWhite);
        canvas_draw_str_aligned(
            canvas, bx + bw / 2, 1, AlignCenter, AlignTop, model->strategy_label);
        canvas_set_color(canvas, ColorBlack);
    } else {
        canvas_draw_rframe(canvas, bx, 0, bw, 11, 2);
        canvas_draw_str_aligned(
            canvas, bx + bw / 2, 1, AlignCenter, AlignTop, model->strategy_label);
    }

    /* Row 12: live frequency (the channel actually driven) and plan position. */
    canvas_set_font(canvas, FontPrimary);
    snprintf(
        line,
        sizeof(line),
        "%lu.%03lu",
        (unsigned long)(model->frequency / 1000000),
        (unsigned long)((model->frequency % 1000000) / 1000));
    canvas_draw_str_aligned(canvas, 0, 12, AlignLeft, AlignTop, line);

    canvas_set_font(canvas, FontSecondary);
    snprintf(line, sizeof(line), "%u/%u", model->step + 1u, model->steps);
    canvas_draw_str_aligned(canvas, 127, 12, AlignRight, AlignTop, line);

    /* Row 24: selected power (left) and the reach that power buys (right), or
     * the refusal text when the radio cannot run the selected config. */
    if(model->notice[0] && !model->running) {
        canvas_draw_str_aligned(canvas, 64, 24, AlignCenter, AlignTop, model->notice);
    } else {
        canvas_draw_str_aligned(canvas, 0, 24, AlignLeft, AlignTop, model->power_label);
        canvas_draw_str_aligned(canvas, 127, 24, AlignRight, AlignTop, model->reach_label);
    }

    subghz_jammer_draw_plan(canvas, model);

    /* Row 42: runtime counters and the measured hop rate, or the control hint
     * while idle. The plan track owns rows 32..40, so the counters sit below. */
    if(model->running) {
        const unsigned long secs = model->elapsed_ms / 1000UL;
        snprintf(
            line,
            sizeof(line),
            "%02lu:%02lu %u/s %luswp",
            secs / 60UL,
            secs % 60UL,
            model->hops_per_sec,
            (unsigned long)model->sweeps);
        canvas_draw_str_aligned(canvas, 64, 42, AlignCenter, AlignTop, line);
    } else {
        canvas_draw_str_aligned(canvas, 64, 42, AlignCenter, AlignTop, "Up/Down: strategy");
    }

    elements_button_left(canvas, "Band");
    elements_button_right(canvas, "Pwr");
    elements_button_center(canvas, model->running ? "Stop" : "Start");
}

static bool subghz_jammer_input_callback(InputEvent* event, void* context) {
    SubGhzJammer* instance = context;
    furi_assert(instance);

    if(event->type != InputTypeShort) return false;

    switch(event->key) {
    case InputKeyBack:
        subghz_jammer_back(instance);
        return true;
    case InputKeyOk:
        subghz_jammer_toggle(instance);
        return true;
    case InputKeyLeft:
        subghz_jammer_next_band(instance);
        return true;
    case InputKeyRight:
        subghz_jammer_next_power(instance);
        return true;
    case InputKeyUp:
    case InputKeyDown:
        subghz_jammer_next_strategy(instance);
        return true;
    default:
        return false;
    }
}

View* subghz_jammer_view_alloc(void) {
    View* view = view_alloc();
    view_allocate_model(view, ViewModelTypeLocking, sizeof(SubGhzJammerModel));
    view_set_draw_callback(view, subghz_jammer_draw_callback);
    view_set_input_callback(view, subghz_jammer_input_callback);
    return view;
}

void subghz_jammer_view_free(View* view) {
    furi_assert(view);
    view_free(view);
}
