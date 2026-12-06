#include "../lora_app.h"

#include <gui/canvas.h>
#include <gui/view.h>

#include <stdio.h>
#include <string.h>

typedef struct {
    LoraApp* app;
} LoraChatModel;

static size_t lora_chat_chars_per_line(Canvas* canvas) {
    const size_t glyph = canvas_glyph_width(canvas, 'M');
    if(glyph == 0) return 30;
    return (canvas_width(canvas) - 4) / glyph;
}

static void lora_chat_copy(char* out, size_t out_size, const char* src, size_t length) {
    if(out_size == 0) return;
    if(length > out_size - 1) length = out_size - 1;
    memcpy(out, src, length);
    out[length] = '\0';
}

static void lora_chat_draw(Canvas* canvas, void* model) {
    LoraChatModel* m = model;
    LoraApp* app = m->app;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontSecondary);

    char header[48];
    char freq[16];
    lora_settings_frequency_label(app->settings.frequency, freq, sizeof(freq));
    snprintf(
        header,
        sizeof(header),
        "%s SF%u %s",
        freq,
        app->settings.sf,
        app->settings.callsign);
    canvas_draw_str(canvas, 2, 9, header);

    const int width = (int)canvas_width(canvas);
    canvas_draw_line(canvas, 0, 12, width - 1, 12);

    const size_t max_chars = lora_chat_chars_per_line(canvas);
    if(max_chars < 8) return;

    LoraLogEntry entries[LORA_CHAT_VISIBLE];
    const uint8_t count = lora_app_log_snapshot(
        app, entries, LORA_CHAT_VISIBLE, app->scroll);

    if(count == 0) {
        canvas_draw_str(canvas, 2, 30, "No messages yet.");
        canvas_draw_str(canvas, 2, 44, "OK: type  UP: older");
        if(app->radio_error) {
            canvas_draw_str(canvas, 2, 62, "SX1262 not detected.");
        }
        return;
    }

    char line[LORA_LOG_TEXT + LORA_CALLSIGN_MAX + 8];
    char first[LORA_LOG_TEXT + LORA_CALLSIGN_MAX + 8];
    int y = 24;

    for(uint8_t i = 0; i < count; i++) {
        const LoraLogEntry* entry = &entries[i];
        const char* name = entry->own ? "you" : entry->callsign;

        if(entry->own) {
            snprintf(first, sizeof(first), "> %s", entry->text);
        } else if(entry->beacon) {
            snprintf(first, sizeof(first), "# %s beacon", name);
        } else {
            snprintf(first, sizeof(first), "%s: %s", name, entry->text);
        }

        const size_t length = strlen(first);
        if(length <= max_chars) {
            canvas_draw_str(canvas, 2, y, first);
            if(entry->own) {
                canvas_draw_str(canvas, 2, y + 9, "sent");
            } else {
                snprintf(
                    line,
                    sizeof(line),
                    "%d dBm  SNR %d",
                    (int)entry->rssi,
                    (int)entry->snr);
                canvas_draw_str(canvas, 2, y + 9, line);
            }
        } else {
            lora_chat_copy(line, sizeof(line), first, max_chars);
            if(strlen(first) > max_chars && max_chars >= 3) {
                const size_t len = strlen(line);
                line[len - 2] = '.';
                line[len - 1] = '.';
            }
            canvas_draw_str(canvas, 2, y, line);

            const size_t used = strlen(line);
            size_t consumed = max_chars;
            if(used >= 3 && line[used - 1] == '.' && line[used - 2] == '.') consumed -= 2;
            lora_chat_copy(line, sizeof(line), first + consumed, max_chars);
            canvas_draw_str(canvas, 2, y + 9, line);
        }

        y += 20;
    }

    const int footer_y = (int)canvas_height(canvas) - 2;
    if(app->scroll) {
        canvas_draw_str_aligned(canvas, width - 2, footer_y, AlignRight, AlignBottom, "older");
    }
}

static bool lora_chat_input(InputEvent* event, void* context) {
    LoraApp* app = context;
    if(event->type != InputTypeShort) return false;

    if(event->key == InputKeyUp) {
        furi_mutex_acquire(app->lock, FuriWaitForever);
        uint32_t max_scroll = app->log_count > LORA_CHAT_VISIBLE ?
                                  app->log_count - LORA_CHAT_VISIBLE :
                                  0;
        if(app->scroll < max_scroll) app->scroll++;
        furi_mutex_release(app->lock);
        view_commit_model(app->chat_view, true);
        return true;
    }
    if(event->key == InputKeyDown) {
        furi_mutex_acquire(app->lock, FuriWaitForever);
        if(app->scroll) app->scroll--;
        furi_mutex_release(app->lock);
        view_commit_model(app->chat_view, true);
        return true;
    }
    if(event->key == InputKeyOk) {
        lora_app_open_input(app, false);
        return true;
    }

    return false;
}

View* lora_chat_view_alloc(LoraApp* app) {
    View* view = view_alloc();
    view_set_context(view, app);
    view_allocate_model(view, ViewModelTypeLockFree, sizeof(LoraChatModel));
    LoraChatModel* model = view_get_model(view);
    model->app = app;
    view_commit_model(view, false);

    view_set_draw_callback(view, lora_chat_draw);
    view_set_input_callback(view, lora_chat_input);
    view_set_previous_callback(view, lora_app_previous_callback);
    return view;
}
