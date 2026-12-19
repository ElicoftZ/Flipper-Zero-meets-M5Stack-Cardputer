#include "python_ui.h"
#include "python_gfx.h"

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_display.h>
#include <furi_hal_spi_bus.h>

#include <esp_lcd_panel_ops.h>
#include <esp_heap_caps.h>

#include <stdio.h>
#include <string.h>

#define TAG "PythonApp"

#define PYTHON_UI_CONSOLE_TOP    22
#define PYTHON_UI_CONSOLE_BOTTOM 119
#define PYTHON_UI_CONSOLE_LINES  10
#define PYTHON_UI_CONSOLE_CHARS  38
#define PYTHON_UI_LIST_ROWS      5

struct PythonUi {
    esp_lcd_panel_handle_t panel;
    uint16_t width;
    uint16_t height;
    uint16_t* stripe;
    PythonGfx gfx;
    char output[PYTHON_OUTPUT_SIZE + 1];
};

static uint16_t python_ui_state_color(PythonRunState state) {
    switch(state) {
    case PythonRunRunning:
        return PYTHON_COLOR_ACCENT;
    case PythonRunDone:
        return PYTHON_COLOR_GREEN;
    case PythonRunError:
        return PYTHON_COLOR_ERROR;
    case PythonRunStopped:
        return PYTHON_COLOR_WARN;
    default:
        return PYTHON_COLOR_MUTED;
    }
}

static const char* python_ui_state_name(PythonRunState state) {
    switch(state) {
    case PythonRunRunning:
        return "running";
    case PythonRunDone:
        return "done";
    case PythonRunError:
        return "error";
    case PythonRunStopped:
        return "stopped";
    default:
        return "idle";
    }
}

void python_ui_alloc(PythonApp* app) {
    furi_check(app);

    PythonUi* ui = malloc(sizeof(PythonUi));
    furi_check(ui);
    memset(ui, 0, sizeof(PythonUi));
    app->ui = ui;

    ui->panel = furi_hal_display_get_panel_handle();
    ui->width = furi_hal_display_get_h_res();
    ui->height = furi_hal_display_get_v_res();

    gui_direct_draw_acquire(app->gui);

    if(ui->panel && ui->width && ui->height) {
        const size_t bytes = (size_t)ui->width * PYTHON_GFX_STRIPE * sizeof(uint16_t);
        ui->stripe = heap_caps_malloc(bytes, MALLOC_CAP_DMA);
        if(!ui->stripe) {
            FURI_LOG_E(TAG, "stripe alloc failed (%u bytes)", (unsigned)bytes);
        }
    } else {
        FURI_LOG_E(TAG, "no display panel for direct draw");
    }

    FURI_LOG_I(
        TAG,
        "colour UI %ux%u, %u-row DMA stripe",
        (unsigned)ui->width,
        (unsigned)ui->height,
        (unsigned)PYTHON_GFX_STRIPE);
}

void python_ui_free(PythonApp* app) {
    if(!app) return;
    PythonUi* ui = app->ui;
    if(!ui) return;

    if(ui->stripe) free(ui->stripe);
    app->ui = NULL;
    gui_direct_draw_release(app->gui);
    free(ui);
}

/* ------------------------------------------------------------------------- */
/* Chrome and loading indicators                                             */
/* ------------------------------------------------------------------------- */

static void python_ui_header(PythonApp* app, PythonGfx* gfx) {
    python_gfx_fill(gfx, 0, 0, PYTHON_UI_W, PYTHON_UI_HEADER_H, PYTHON_COLOR_CARD);

    const PythonRunState state =
        app->runtime ? python_runtime_state(app->runtime) : PythonRunIdle;
    const uint16_t color = python_ui_state_color(state);
    const char* status = app->screen == PythonScreenRun ? python_ui_state_name(state) : "scripts";
    const int status_w = python_gfx_text_width(status, 1);

    const char* title = "Python";
    uint16_t title_color = PYTHON_COLOR_ACCENT;
    if(app->screen == PythonScreenRun && app->selected < app->file_count) {
        title = app->files[app->selected];
        title_color = PYTHON_COLOR_TEXT;
    }

    python_gfx_text_fit(gfx, 6, 5, PYTHON_UI_W - status_w - 12, title, title_color, 1);
    python_gfx_text(gfx, PYTHON_UI_W - status_w - 6, 5, status, color, 1);
}

/* The top sweep and the left-edge pip are the liveness display: they move
 * while the script runs, stop on done/error/stopped, and freeze in place if
 * the app thread itself hangs. */
static void python_ui_loading(PythonApp* app, PythonGfx* gfx) {
    const PythonRunState state =
        app->runtime ? python_runtime_state(app->runtime) : PythonRunIdle;
    const bool running = state == PythonRunRunning;
    const uint16_t color = python_ui_state_color(state);

    /* Top sweep: a 2 px rail under the header with a moving segment. */
    python_gfx_fill(gfx, 0, PYTHON_UI_HEADER_H - 2, PYTHON_UI_W, 2, PYTHON_COLOR_LINE);
    if(running) {
        const int seg_w = 46;
        const int span = PYTHON_UI_W + seg_w;
        const int x = ((int)(app->anim_frame * 9)) % span - seg_w;
        python_gfx_fill(gfx, x, PYTHON_UI_HEADER_H - 2, seg_w, 2, color);
    } else {
        python_gfx_fill(gfx, 0, PYTHON_UI_HEADER_H - 2, PYTHON_UI_W, 1, color);
    }

    /* Left edge: a 3 px vertical rail with a moving pip. */
    const int rail_top = PYTHON_UI_HEADER_H;
    const int rail_h = PYTHON_UI_FOOTER_Y - rail_top;
    python_gfx_fill(gfx, 0, rail_top, 3, rail_h, PYTHON_COLOR_LINE);
    if(running) {
        const int seg_h = 22;
        const int span = rail_h + seg_h;
        const int y = rail_top + ((int)(app->anim_frame * 6)) % span - seg_h;
        python_gfx_fill(gfx, 0, y, 3, seg_h, color);
    } else {
        python_gfx_fill(gfx, 0, rail_top, 2, rail_h, color);
    }
}

/* ------------------------------------------------------------------------- */
/* File list                                                                 */
/* ------------------------------------------------------------------------- */

static void python_ui_draw_list(PythonApp* app, PythonGfx* gfx) {
    if(app->file_count == 0) {
        python_gfx_text_center(gfx, 48, "No .py files", PYTHON_COLOR_TEXT, 1);
        python_gfx_text_center(gfx, 64, "put scripts in /ext/python", PYTHON_COLOR_MUTED, 1);
    } else {
        const uint8_t visible = PYTHON_UI_LIST_ROWS;
        const uint8_t start = app->scroll;
        for(uint8_t row = 0; row < visible; row++) {
            const uint8_t index = (uint8_t)(start + row);
            if(index >= app->file_count) break;

            const int y = 22 + row * PYTHON_UI_ROW_H;
            const bool selected = index == app->selected;
            if(selected) {
                python_gfx_bubble(gfx, 5, y, PYTHON_UI_W - 10, 16, PYTHON_COLOR_CARD);
                python_gfx_fill(gfx, 5, y + 2, 3, 12, PYTHON_COLOR_ACCENT);
            }

            char label[PYTHON_APP_NAME_MAX + 4];
            snprintf(label, sizeof(label), "%s%s", selected ? "> " : "  ", app->files[index]);
            python_gfx_text_fit(
                gfx,
                12,
                y + 5,
                PYTHON_UI_W - 12,
                label,
                selected ? PYTHON_COLOR_TEXT : PYTHON_COLOR_MUTED,
                1);
        }

    }

    python_gfx_fill(gfx, 0, PYTHON_UI_FOOTER_Y, PYTHON_UI_W, PYTHON_UI_H - PYTHON_UI_FOOTER_Y, PYTHON_COLOR_CARD);
    char count[24];
    snprintf(count, sizeof(count), "%u file%s", (unsigned)app->file_count, app->file_count == 1 ? "" : "s");
    python_gfx_text(gfx, 6, PYTHON_UI_FOOTER_Y + 4, count, PYTHON_COLOR_MUTED, 1);
    const char* back = "OK run  BACK exit";
    const int back_w = python_gfx_text_width(back, 1);
    python_gfx_text(gfx, PYTHON_UI_W - back_w - 6, PYTHON_UI_FOOTER_Y + 4, back, PYTHON_COLOR_MUTED, 1);
}

/* ------------------------------------------------------------------------- */
/* Console wrapping                                                          */
/* ------------------------------------------------------------------------- */

typedef struct {
    const char* text;
    size_t len;
    size_t pos;
    size_t line_len;
    int lines;
} PythonWrap;

static void python_wrap_reset(PythonWrap* wrap, const char* text, size_t len) {
    wrap->text = text;
    wrap->len = len;
    wrap->pos = 0;
    wrap->line_len = 0;
    wrap->lines = 0;
}

/* Advance one wrapped line into out (if non-NULL). Returns false at the end.
 * CR is dropped; LF starts a new line; long lines hard-wrap at
 * PYTHON_UI_CONSOLE_CHARS. */
static bool python_wrap_next(PythonWrap* wrap, char* out, size_t out_size) {
    size_t n = 0;
    bool saw_any = false;

    while(wrap->pos < wrap->len) {
        const char ch = wrap->text[wrap->pos++];
        saw_any = true;

        if(ch == '\r') continue;
        if(ch == '\n') break;

        const char put = (ch == '\t') ? ' ' : ch;
        if(out && n + 1 < out_size) {
            out[n] = (put >= 0x20 && put <= 0x7E) ? put : '?';
        }
        n++;
        wrap->line_len++;

        if(wrap->line_len >= PYTHON_UI_CONSOLE_CHARS) break;
    }

    if(!saw_any) return false;
    if(out && out_size) out[(n < out_size) ? n : out_size - 1] = '\0';
    wrap->lines++;
    wrap->line_len = 0;
    return true;
}

static int python_ui_line_count(const char* text, size_t len) {
    PythonWrap wrap;
    python_wrap_reset(&wrap, text, len);
    while(python_wrap_next(&wrap, NULL, 0)) {
    }
    return wrap.lines;
}

static void python_ui_draw_console(PythonApp* app, PythonGfx* gfx) {
    PythonUi* ui = app->ui;
    const PythonRunState state =
        app->runtime ? python_runtime_state(app->runtime) : PythonRunIdle;

    const size_t len = app->runtime ? python_runtime_output(app->runtime, ui->output, sizeof(ui->output) - 1) : 0;
    ui->output[len] = '\0';

    const int total = python_ui_line_count(ui->output, len);
    const int visible = PYTHON_UI_CONSOLE_LINES;
    const int max_scroll = total > visible ? total - visible : 0;
    if(app->output_scroll > (uint16_t)max_scroll) app->output_scroll = (uint16_t)max_scroll;
    const int start = total - visible - (int)app->output_scroll;

    if(total == 0) {
        const char* empty = state == PythonRunRunning ? "running..." : "(no output)";
        python_gfx_text_center(gfx, 58, empty, PYTHON_COLOR_MUTED, 1);
        return;
    }

    PythonWrap wrap;
    python_wrap_reset(&wrap, ui->output, len);
    int index = 0;
    char line[PYTHON_UI_CONSOLE_CHARS + 1];
    while(python_wrap_next(&wrap, line, sizeof(line))) {
        if(index >= start && index < start + visible) {
            const int y = PYTHON_UI_CONSOLE_TOP + (index - start) * 10;
            const bool is_trace = strncmp(line, "Traceback", 9) == 0 ||
                                  strncmp(line, "  File ", 7) == 0;
            const uint16_t color =
                (state == PythonRunError && is_trace) ? PYTHON_COLOR_ERROR : PYTHON_COLOR_TEXT;
            python_gfx_text(gfx, 8, y, line, color, 1);
        }
        index++;
    }

    if(total > visible) {
        const int bar_h = PYTHON_UI_CONSOLE_BOTTOM - PYTHON_UI_CONSOLE_TOP;
        const int thumb_h = (visible * bar_h) / total;
        const int thumb_y = PYTHON_UI_CONSOLE_TOP +
                            ((PYTHON_UI_CONSOLE_BOTTOM - thumb_h - PYTHON_UI_CONSOLE_TOP) *
                             (int)(app->output_scroll + start)) /
                                (total + 1);
        python_gfx_fill(gfx, PYTHON_UI_W - 4, PYTHON_UI_CONSOLE_TOP, 2, bar_h, PYTHON_COLOR_LINE);
        python_gfx_fill(gfx, PYTHON_UI_W - 4, thumb_y, 2, thumb_h < 4 ? 4 : thumb_h, PYTHON_COLOR_ACCENT);
    }
}

static void python_ui_draw_run(PythonApp* app, PythonGfx* gfx) {
    const PythonRunState state =
        app->runtime ? python_runtime_state(app->runtime) : PythonRunIdle;
    const bool running = state == PythonRunRunning;

    python_ui_loading(app, gfx);
    python_ui_draw_console(app, gfx);

    python_gfx_fill(gfx, 0, PYTHON_UI_FOOTER_Y, PYTHON_UI_W, PYTHON_UI_H - PYTHON_UI_FOOTER_Y, PYTHON_COLOR_CARD);
    python_gfx_text(gfx, 6, PYTHON_UI_FOOTER_Y + 4, running ? "BACK stop" : "BACK list", PYTHON_COLOR_MUTED, 1);
    const char* hint = "UP/DOWN scroll";
    const int hint_w = python_gfx_text_width(hint, 1);
    python_gfx_text(gfx, PYTHON_UI_W - hint_w - 6, PYTHON_UI_FOOTER_Y + 4, hint, PYTHON_COLOR_MUTED, 1);
}

static void python_ui_draw_screen(PythonApp* app, PythonGfx* gfx) {
    if(!app || !app->ui) return;

    python_ui_header(app, gfx);
    if(app->screen == PythonScreenList) {
        python_ui_draw_list(app, gfx);
    } else {
        python_ui_draw_run(app, gfx);
    }
}

void python_ui_draw(PythonApp* app) {
    if(!app || !app->ui) return;
    PythonUi* ui = app->ui;
    if(!ui->panel || !ui->stripe || ui->width == 0 || ui->height == 0) return;

    for(uint16_t y0 = 0; y0 < ui->height; y0 += PYTHON_GFX_STRIPE) {
        uint16_t rows = (uint16_t)(ui->height - y0);
        if(rows > PYTHON_GFX_STRIPE) rows = PYTHON_GFX_STRIPE;

        python_gfx_begin(
            &ui->gfx,
            ui->stripe,
            (int16_t)ui->width,
            (int16_t)ui->height,
            (int16_t)y0,
            (int16_t)rows);
        python_gfx_clear(&ui->gfx, PYTHON_COLOR_BG);
        python_ui_draw_screen(app, &ui->gfx);

        furi_hal_spi_bus_lock();
        esp_lcd_panel_draw_bitmap(
            ui->panel, 0, (int)y0, (int)ui->width, (int)(y0 + rows), ui->stripe);
        furi_hal_spi_bus_unlock();
    }
}

/* ------------------------------------------------------------------------- */
/* Input                                                                     */
/* ------------------------------------------------------------------------- */

static bool python_ui_back(const InputEvent* event) {
    return event->key == InputKeyBack &&
           (event->type == InputTypeShort || event->type == InputTypeLong);
}

static bool python_ui_nav(const InputEvent* event) {
    return event->type == InputTypeShort || event->type == InputTypeRepeat;
}

static bool python_ui_input_list(PythonApp* app, const InputEvent* event) {
    if(python_ui_back(event)) return false;
    if(!python_ui_nav(event)) return true;

    if(app->file_count == 0) return true;

    if(event->key == InputKeyUp && event->type == InputTypeShort) {
        app->selected = (uint8_t)((app->selected + app->file_count - 1) % app->file_count);
        if(app->selected < app->scroll) app->scroll = app->selected;
        if(app->selected >= app->scroll + PYTHON_UI_LIST_ROWS) {
            app->scroll = (uint8_t)(app->selected - PYTHON_UI_LIST_ROWS + 1);
        }
        app->dirty = true;
    } else if(event->key == InputKeyDown && event->type == InputTypeShort) {
        app->selected = (uint8_t)((app->selected + 1) % app->file_count);
        if(app->selected < app->scroll) app->scroll = app->selected;
        if(app->selected >= app->scroll + PYTHON_UI_LIST_ROWS) {
            app->scroll = (uint8_t)(app->selected - PYTHON_UI_LIST_ROWS + 1);
        }
        app->dirty = true;
    } else if(event->key == InputKeyOk && event->type == InputTypeShort) {
        python_app_run_selected(app);
        app->dirty = true;
    }
    return true;
}

static bool python_ui_input_run(PythonApp* app, const InputEvent* event) {
    const PythonRunState state =
        app->runtime ? python_runtime_state(app->runtime) : PythonRunIdle;
    const bool running = state == PythonRunRunning;

    if(python_ui_back(event)) {
        if(running) {
            python_runtime_stop(app->runtime);
            app->dirty = true;
            return true;
        }
        app->screen = PythonScreenList;
        app->output_scroll = 0;
        if(app->runtime) {
            python_runtime_free(app->runtime);
            app->runtime = NULL;
        }
        app->dirty = true;
        return true;
    }

    if(python_ui_nav(event)) {
        if(event->key == InputKeyUp && event->type == InputTypeShort) {
            app->output_scroll++;
            app->dirty = true;
        } else if(event->key == InputKeyDown && event->type == InputTypeShort) {
            if(app->output_scroll) app->output_scroll--;
            app->dirty = true;
        }
    }
    return true;
}

bool python_ui_input(PythonApp* app, const InputEvent* event) {
    if(!app || !event) return true;
    if(app->screen == PythonScreenList) return python_ui_input_list(app, event);
    return python_ui_input_run(app, event);
}
