#include <furi.h>
#include <locale/locale.h>
#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>

extern const uint8_t u8g2_font_wqy12_t_gb2312[];

typedef struct {
    uint8_t selected;
} LanguageModel;

typedef struct {
    Gui* gui;
    View* view;
    ViewDispatcher* view_dispatcher;
} LanguageApp;

static void language_store(bool zh) {
    locale_language_set(zh ? LocaleLanguageChinese : LocaleLanguageEnglish);
}

static void language_draw_callback(Canvas* canvas, void* _model) {
    LanguageModel* model = _model;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 1, AlignCenter, AlignTop, "Language");
    canvas_draw_line(canvas, 0, 13, 127, 13);

    const char* const labels[] = {"English", "\xE4\xB8\xAD\xE6\x96\x87"};
    for(uint8_t i = 0; i < 2; i++) {
        int32_t top = 17 + (int32_t)i * 17;
        if(model->selected == i) {
            canvas_set_color(canvas, ColorBlack);
            canvas_draw_box(canvas, 2, top, 124, 15);
            canvas_set_color(canvas, ColorWhite);
        } else {
            canvas_set_color(canvas, ColorBlack);
        }
        canvas_set_custom_u8g2_font(canvas, u8g2_font_wqy12_t_gb2312);
        canvas_draw_str(canvas, 10, top + 12, labels[i]);
        canvas_set_font(canvas, FontSecondary);
    }

    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 62, AlignCenter, AlignBottom, "ok select  back save");
}

static bool language_input_callback(InputEvent* event, void* context) {
    LanguageApp* app = context;
    if(event->type != InputTypePress && event->type != InputTypeRepeat) return false;

    if(event->key == InputKeyUp || event->key == InputKeyDown) {
        with_view_model(
            app->view,
            LanguageModel * model,
            {
                model->selected = (event->key == InputKeyUp) ? 0 : 1;
            },
            true);
        return true;
    }

    if(event->key == InputKeyOk || event->key == InputKeyBack) {
        bool zh = false;
        with_view_model(
            app->view,
            LanguageModel * model,
            {
                zh = (model->selected == 1);
            },
            false);
        language_store(zh);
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
            model->selected = (locale_language_get() == LocaleLanguageChinese) ? 1 : 0;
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
