#include <furi.h>
#include <locale/locale.h>
#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>

extern const uint8_t u8g2_font_wqy12_t_gb2312[];

#define LANGUAGE_COUNT 4

typedef struct {
    uint8_t selected;
} LanguageModel;

typedef struct {
    Gui* gui;
    View* view;
    ViewDispatcher* view_dispatcher;
} LanguageApp;

static void language_store(uint8_t selected) {
    LocaleLanguage language = LocaleLanguageEnglish;
    if(selected == 1) {
        language = LocaleLanguageChinese;
    } else if(selected == 2) {
        language = LocaleLanguageRussian;
    } else if(selected == 3) {
        language = LocaleLanguageGerman;
    }
    locale_language_set(language);
}

static void language_draw_callback(Canvas* canvas, void* _model) {
    LanguageModel* model = _model;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 1, AlignCenter, AlignTop, "Language");
    canvas_draw_line(canvas, 0, 13, 127, 13);

    const char* const labels[LANGUAGE_COUNT] = {
        "English",
        "\xE4\xB8\xAD\xE6\x96\x87",
        "\xD0\xA0\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9",
        "Deutsch",
    };
    for(uint8_t i = 0; i < LANGUAGE_COUNT; i++) {
        int32_t top = 15 + (int32_t)i * 10;
        if(model->selected == i) {
            canvas_set_color(canvas, ColorBlack);
            canvas_draw_box(canvas, 2, top, 124, 10);
            canvas_set_color(canvas, ColorWhite);
        } else {
            canvas_set_color(canvas, ColorBlack);
        }
        if(i == 1) {
            // Chinese glyphs need the CJK font
            canvas_set_custom_u8g2_font(canvas, u8g2_font_wqy12_t_gb2312);
        }
        canvas_draw_str(canvas, 10, top + 8, labels[i]);
        canvas_set_font(canvas, FontSecondary);
    }

    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 63, AlignCenter, AlignBottom, "ok select  back save");
}

static bool language_input_callback(InputEvent* event, void* context) {
    LanguageApp* app = context;
    if(event->type != InputTypePress && event->type != InputTypeRepeat) return false;

    if(event->key == InputKeyUp || event->key == InputKeyDown) {
        with_view_model(
            app->view,
            LanguageModel * model,
            {
                if(event->key == InputKeyUp) {
                    model->selected = (model->selected + LANGUAGE_COUNT - 1) % LANGUAGE_COUNT;
                } else {
                    model->selected = (model->selected + 1) % LANGUAGE_COUNT;
                }
            },
            true);
        return true;
    }

    if(event->key == InputKeyOk || event->key == InputKeyBack) {
        uint8_t selected = 0;
        with_view_model(
            app->view,
            LanguageModel * model,
            {
                selected = model->selected;
            },
            false);
        language_store(selected);
        view_dispatcher_stop(app->view_dispatcher);
        return true;
    }

    return false;
}

int32_t language_app(void* p) {
    UNUSED(p);
    LanguageApp* app = malloc(sizeof(LanguageApp));

    app->gui = furi_record_open(RECORD_GUI);
    app->view = view_alloc();
    view_set_context(app->view, app);
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(LanguageModel));
    with_view_model(
        app->view,
        LanguageModel * model,
        {
            model->selected = 0;
            LocaleLanguage language = locale_language_get();
            if(language == LocaleLanguageChinese) {
                model->selected = 1;
            } else if(language == LocaleLanguageRussian) {
                model->selected = 2;
            } else if(language == LocaleLanguageGerman) {
                model->selected = 3;
            }
        },
        false);
    view_set_draw_callback(app->view, language_draw_callback);
    view_set_input_callback(app->view, language_input_callback);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);
    view_dispatcher_add_view(app->view_dispatcher, 0, app->view);
    view_dispatcher_switch_to_view(app->view_dispatcher, 0);
    view_dispatcher_run(app->view_dispatcher);

    view_dispatcher_remove_view(app->view_dispatcher, 0);
    view_dispatcher_free(app->view_dispatcher);
    view_free(app->view);
    furi_record_close(RECORD_GUI);
    free(app);

    return 0;
}
