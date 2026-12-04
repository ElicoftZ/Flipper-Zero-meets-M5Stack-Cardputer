// Hotspot Arcade — dashboard view implementation.
// Reads its display data straight from the ha_bridge snapshot API in the draw
// callback: the engine mutex is short-held and the snapshot is tiny (12 players
// + an 8-line event ring), so no extra model-copy machinery is needed.
// The app reselects this view on the dispatcher's existing 500 ms tick so live
// data (status, heap, clients) repaints without a keypress and without any new
// timer or task.
#include "ha_dash_view.h"
#include "ha_bridge.h"

#include <furi.h>
#include <gui/elements.h>
#include <gui/canvas.h>
#include <string.h>
#include <esp_heap_caps.h>

struct HaDashView {
    View* view;
    HaDashActionCb on_menu;
    HaDashActionCb on_toggle;
    void* cb_ctx;
};

// Failure statuses ("no heap: ...", "<stage> failed") get an inverted bar so
// they cannot be mistaken for a normal status, and the heap readout is
// suppressed while one is showing (it already carries the same numbers).
static bool ha_status_is_error(const char* status) {
    return strstr(status, "no heap") != NULL || strstr(status, "failed") != NULL;
}

static void ha_dash_draw(Canvas* canvas, void* _model) {
    (void)_model;
    canvas_clear(canvas);

    HaUiPlayer roster[HA_UI_MAX_PLAYERS];
    int players = ha_ui_snapshot(roster, HA_UI_MAX_PLAYERS);
    uint8_t game_id = ha_ui_active_game();
    const char* game = ha_ui_game_name(game_id);
    int state = ha_ui_session_state();
    bool live = (state == 2);
    bool starting = (state == 1);

    // header
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 9, "Hotspot Arcade");
    canvas_draw_line(canvas, 0, 11, 128, 11);

    canvas_set_font(canvas, FontSecondary);

    // status + heap. ha_net keeps the status text until the next Start, so a
    // failure reason stays readable instead of flashing by.
    char status[24];
    ha_net_status_text(status, sizeof(status));
    bool status_error = ha_status_is_error(status);
    if(status_error) {
        uint16_t w = canvas_string_width(canvas, status);
        canvas_draw_box(canvas, 0, 13, w + 4, 10);
        canvas_set_color(canvas, ColorWhite);
        canvas_draw_str(canvas, 2, 21, status);
        canvas_set_color(canvas, ColorBlack);
    } else {
        canvas_draw_str(canvas, 2, 21, status);
    }
    // Heap readout in every state: free / largest contiguous internal block,
    // refreshed only on this draw (2 Hz at most via the dispatcher tick).
    if(!status_error) {
        // Clamp to 3 digits (heap here is <200 KB): format-truncation is
        // -Werror in this build, and the width stays readable on the screen.
        unsigned fk = (unsigned)(ha_ui_free_heap() / 1024);
        unsigned lk = (unsigned)(heap_caps_get_largest_free_block(
                                     MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) /
                                 1024);
        if(fk > 999) fk = 999;
        if(lk > 999) lk = 999;
        char hb[16];
        snprintf(hb, sizeof(hb), "h:%u/%u", fk, lk);
        uint16_t w = canvas_string_width(canvas, hb);
        canvas_draw_str(canvas, 128 - 3 - w, 21, hb);
    }

    // session truth: state, AP name, players and connected phones while live
    char line[48];
    if(live) {
        FuriString* ap = furi_string_alloc_set("AP: Hotspot Arcade");
        elements_string_fit_width(canvas, ap, 74);
        canvas_draw_str(canvas, 2, 31, furi_string_get_cstr(ap));
        furi_string_free(ap);
        snprintf(
            line,
            sizeof(line),
            "P:%u ph:%u",
            (unsigned)players,
            (unsigned)ha_ui_client_count());
        uint16_t w = canvas_string_width(canvas, line);
        canvas_draw_str(canvas, 128 - 3 - w, 31, line);
    } else if(starting) {
        snprintf(line, sizeof(line), "Starting...");
        canvas_draw_str(canvas, 2, 31, line);
    } else {
        snprintf(line, sizeof(line), "Session stopped");
        canvas_draw_str(canvas, 2, 31, line);
    }
    canvas_draw_line(canvas, 0, 34, 128, 34);

    // host events; while a game is running the game name takes the first row
    HaUiEvent evts[2];
    int n = ha_ui_events(evts, 2);
    int row = 0;
    if(live && game_id != 0 && strcmp(game, "none") != 0) {
        char gbuf[48];
        snprintf(gbuf, sizeof(gbuf), "Game: %s", game);
        FuriString* gs = furi_string_alloc_set(gbuf);
        elements_string_fit_width(canvas, gs, 124);
        canvas_draw_str(canvas, 2, 43, furi_string_get_cstr(gs));
        furi_string_free(gs);
        row = 1;
    }
    for(int i = row; i < 2; i++) {
        int e = n - (2 - i); // latest event on the last row
        if(e >= 0) {
            FuriString* s = furi_string_alloc_set(evts[e].text);
            elements_string_fit_width(canvas, s, 124);
            canvas_draw_str(canvas, 2, 43 + i * 9, furi_string_get_cstr(s));
            furi_string_free(s);
        }
    }

    // soft buttons: right = Start/Stop, center = game menu
    elements_button_right(canvas, live ? "Stop" : "Start");
    elements_button_center(canvas, "Games");
}

static bool ha_dash_input(InputEvent* event, void* context) {
    HaDashView* v = context;
    if(event->type != InputTypeShort) return false;
    if(event->key == InputKeyOk) {
        if(v->on_menu) v->on_menu(v->cb_ctx);
        return true;
    }
    // Down AND Right both toggle: the screen draws "Start/Stop" as the right
    // soft button, so Right must do what the button says (Down is the legacy
    // path and stays).
    if(event->key == InputKeyDown || event->key == InputKeyRight) {
        if(v->on_toggle) v->on_toggle(v->cb_ctx);
        return true;
    }
    return false;
}

HaDashView* ha_dash_view_alloc(void) {
    HaDashView* v = malloc(sizeof(HaDashView));
    v->view = view_alloc();
    v->on_menu = NULL;
    v->on_toggle = NULL;
    v->cb_ctx = NULL;
    view_set_context(v->view, v);
    view_set_draw_callback(v->view, ha_dash_draw);
    view_set_input_callback(v->view, ha_dash_input);
    return v;
}

void ha_dash_view_free(HaDashView* v) {
    furi_assert(v);
    view_free(v->view);
    free(v);
}

View* ha_dash_view_get_view(HaDashView* v) {
    return v->view;
}

void ha_dash_view_set_callbacks(
    HaDashView* v,
    HaDashActionCb on_menu,
    HaDashActionCb on_toggle,
    void* ctx) {
    v->on_menu = on_menu;
    v->on_toggle = on_toggle;
    v->cb_ctx = ctx;
}
