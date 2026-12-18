#include "subghz_lora.h"

#include "../subghz_lora.h"

#include <gui/canvas.h>
#include <gui/elements.h>
#include <input/input.h>

/* Row budget on a 128x64 canvas: one primary line for the frequency (with the
 * derived LDRO marker), five secondary lines (modulation, frame format, range
 * estimate, counters, then the notice or the hex head of the last packet) and
 * the button row the Sub-GHz views share. */
static void subghz_lora_draw_callback(Canvas* canvas, void* _model) {
    SubGhzLoraModel* model = _model;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);

    if(!model->radio_ok) {
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str_aligned(canvas, 64, 16, AlignCenter, AlignCenter, "No LoRa radio");
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(
            canvas,
            64,
            30,
            AlignCenter,
            AlignCenter,
            model->notice[0] ? model->notice : "Cap LoRa did not answer");
        canvas_draw_str_aligned(canvas, 64, 44, AlignCenter, AlignCenter, "unsupported on this radio");
        elements_button_left(canvas, "Back");
        return;
    }

    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 0, 0, AlignLeft, AlignTop, model->freq_label);

    /* LDRO sits beside the frequency, in the small font, because the mode
     * derives it instead of offering it as a field: it is on exactly when a
     * symbol lasts more than 16 ms (SF11/BW125 and SF12/BW125 here). The
     * width is measured before the font changes, then the label is drawn in
     * FontSecondary at that edge. */
    if(model->ldro) {
        const int freq_w = canvas_string_width(canvas, model->freq_label);
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(canvas, freq_w + 4, 2, AlignLeft, AlignTop, "LDRO");
    }

    /* State badge: filled while the radio is on the air in either direction. */
    canvas_set_font(canvas, FontSecondary);
    const char* state = model->busy ? "TX" : (model->rx_active ? "RX" : "IDLE");
    const int badge_w = canvas_string_width(canvas, state) + 7;
    const int badge_x = 127 - badge_w;
    if(model->busy || model->rx_active) {
        canvas_draw_box(canvas, badge_x, 0, badge_w, 11);
        canvas_set_color(canvas, ColorWhite);
        canvas_draw_str_aligned(
            canvas, badge_x + badge_w / 2, 1, AlignCenter, AlignTop, state);
        canvas_set_color(canvas, ColorBlack);
    } else {
        canvas_draw_rframe(canvas, badge_x, 0, badge_w, 11, 2);
        canvas_draw_str_aligned(
            canvas, badge_x + badge_w / 2, 1, AlignCenter, AlignTop, state);
    }

    /* Five secondary rows at 8 px: the glyph cap is 7 px, so the extra row for
     * the range estimate still clears the button bar at y=52. */
    canvas_draw_str_aligned(canvas, 0, 12, AlignLeft, AlignTop, model->param_a);
    canvas_draw_str_aligned(canvas, 0, 20, AlignLeft, AlignTop, model->param_b);
    canvas_draw_str_aligned(canvas, 0, 28, AlignLeft, AlignTop, model->range_label);
    canvas_draw_str_aligned(canvas, 0, 36, AlignLeft, AlignTop, model->stat_label);

    /* The notice replaces the hex head: a refusal outranks a stale payload.
     * `!` marks a refusal, a status line (rx window ended) has no mark. */
    if(model->notice[0]) {
        if(model->notice_is_error) {
            canvas_draw_str_aligned(canvas, 0, 44, AlignLeft, AlignTop, "!");
            canvas_draw_str_aligned(canvas, 7, 44, AlignLeft, AlignTop, model->notice);
        } else {
            canvas_draw_str_aligned(canvas, 0, 44, AlignLeft, AlignTop, model->notice);
        }
    } else {
        canvas_draw_str_aligned(canvas, 0, 44, AlignLeft, AlignTop, model->hex_label);
    }

    elements_button_left(canvas, "Chg");
    elements_button_center(canvas, model->tx_requested ? "..." : "TX");
    elements_button_right(canvas, model->rx_active ? "Stop" : "RX");
}

static bool subghz_lora_input_callback(InputEvent* event, void* context) {
    SubGhzLora* instance = context;
    furi_assert(instance);

    switch(event->key) {
    case InputKeyBack:
        subghz_lora_back(instance);
        return true;
    case InputKeyOk:
        if(event->type == InputTypeLong) {
            subghz_lora_toggle_rx(instance);
            return true;
        }
        if(event->type == InputTypeShort) {
            subghz_lora_request_tx(instance);
            return true;
        }
        return false;
    case InputKeyUp:
        if(event->type == InputTypeShort || event->type == InputTypeRepeat) {
            subghz_lora_next_field(instance, -1);
            return true;
        }
        return false;
    case InputKeyDown:
        if(event->type == InputTypeShort || event->type == InputTypeRepeat) {
            subghz_lora_next_field(instance, 1);
            return true;
        }
        return false;
    case InputKeyLeft:
        if(event->type == InputTypeShort || event->type == InputTypeRepeat) {
            subghz_lora_change_value(instance, -1);
            return true;
        }
        return false;
    case InputKeyRight:
        if(event->type == InputTypeShort || event->type == InputTypeRepeat) {
            subghz_lora_change_value(instance, 1);
            return true;
        }
        return false;
    default:
        return false;
    }
}

View* subghz_lora_view_alloc(void) {
    View* view = view_alloc();
    view_allocate_model(view, ViewModelTypeLocking, sizeof(SubGhzLoraModel));
    view_set_draw_callback(view, subghz_lora_draw_callback);
    view_set_input_callback(view, subghz_lora_input_callback);
    return view;
}

void subghz_lora_view_free(View* view) {
    furi_assert(view);
    view_free(view);
}
