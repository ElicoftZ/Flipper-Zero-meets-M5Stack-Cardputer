#include "wlan_wardrive_view.h"
#include "wlan_view_events.h"

#include <gui/canvas.h>
#include <gui/view_dispatcher.h>
#include <input/input.h>
#include <string.h>

static void wlan_wardrive_view_draw_callback(Canvas* canvas, void* _model) {
    WlanWardriveViewModel* m = _model;
    canvas_clear(canvas);

    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 1, 9, AlignLeft, AlignBottom, "WARDRIVING");
    canvas_draw_str_aligned(canvas, 127, 9, AlignRight, AlignBottom, m->state);
    canvas_draw_line(canvas, 0, 11, 127, 11);

    canvas_draw_str_aligned(canvas, 1, 22, AlignLeft, AlignBottom, m->aps);
    canvas_draw_str_aligned(canvas, 1, 33, AlignLeft, AlignBottom, m->file);

    if(m->error[0]) {
        /* A write failure ends the session: the reason takes the two rows that
         * would otherwise carry the position. */
        canvas_draw_str_aligned(canvas, 1, 44, AlignLeft, AlignBottom, m->error);
    } else {
        canvas_draw_str_aligned(canvas, 1, 44, AlignLeft, AlignBottom, m->gps);
        canvas_draw_str_aligned(canvas, 127, 44, AlignRight, AlignBottom, m->coords);
    }

    canvas_draw_str_aligned(canvas, 1, 57, AlignLeft, AlignBottom, "OK stop  BACK exit");
}

static bool wlan_wardrive_view_input_callback(InputEvent* event, void* context) {
    ViewDispatcher* vd = context;
    if(event->type != InputTypeShort) return false;
    if(event->key == InputKeyOk) {
        view_dispatcher_send_custom_event(vd, WlanAppCustomEventWardriveStop);
        return true;
    }
    return false;
}

View* wlan_wardrive_view_alloc(void) {
    View* view = view_alloc();
    view_allocate_model(view, ViewModelTypeLocking, sizeof(WlanWardriveViewModel));
    view_set_draw_callback(view, wlan_wardrive_view_draw_callback);
    view_set_input_callback(view, wlan_wardrive_view_input_callback);
    return view;
}

void wlan_wardrive_view_free(View* view) {
    view_free(view);
}

static void wlan_wardrive_view_copy(char* dst, size_t cap, const char* src) {
    if(!src) {
        dst[0] = '\0';
        return;
    }
    strncpy(dst, src, cap - 1);
    dst[cap - 1] = '\0';
}

void wlan_wardrive_view_update(
    View* view,
    const char* state,
    const char* aps,
    const char* file,
    const char* gps,
    const char* coords,
    const char* error) {
    WlanWardriveViewModel* m = view_get_model(view);
    wlan_wardrive_view_copy(m->state, sizeof(m->state), state);
    wlan_wardrive_view_copy(m->aps, sizeof(m->aps), aps);
    wlan_wardrive_view_copy(m->file, sizeof(m->file), file);
    wlan_wardrive_view_copy(m->gps, sizeof(m->gps), gps);
    wlan_wardrive_view_copy(m->coords, sizeof(m->coords), coords);
    wlan_wardrive_view_copy(m->error, sizeof(m->error), error);
    view_commit_model(view, true);
}
