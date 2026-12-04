#include <furi.h>
#include <furi_hal.h>
#include <gui/elements.h>
#include <assets_icons.h>
#include <boards/board.h>

#include "desktop_view_slideshow.h"
#include "../helpers/slideshow.h"

#define DESKTOP_SLIDESHOW_POWEROFF_SHORT 5000
#define DESKTOP_SLIDESHOW_POWEROFF_LONG  (60 * 60 * 1000)

struct DesktopSlideshowView {
    View* view;
    DesktopSlideshowViewCallback callback;
    void* context;
    FuriTimer* timer;
    const char* override_path;
    bool allow_poweroff;
};

typedef struct {
    Slideshow* slideshow;
    bool builtin;
    bool controls;
} DesktopSlideshowViewModel;

static void desktop_view_slideshow_draw_controls(Canvas* canvas) {
    canvas_draw_icon(canvas, 2, 0, &A_Momentum_14);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 21, 11, "Desktop controls");
    canvas_draw_line(canvas, 2, 16, 125, 16);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 3, 25, "Enter: open apps");
    canvas_draw_str(canvas, 3, 33, "Up: Control Center");
#ifdef KB_PIN_INT
    canvas_draw_str(canvas, 3, 41, "BOOT: lock the desktop");
#endif
    canvas_draw_str(canvas, 3, 49, "Momentum: customize the UI");
    elements_button_center(canvas, "Done");
}

static void desktop_view_slideshow_draw(Canvas* canvas, void* model) {
    DesktopSlideshowViewModel* m = model;

    canvas_clear(canvas);
    if(m->controls) {
        desktop_view_slideshow_draw_controls(canvas);
    } else if(slideshow_is_loaded(m->slideshow)) {
        slideshow_draw(m->slideshow, canvas, 0, 0);
    }
}

static bool desktop_view_slideshow_input(InputEvent* event, void* context) {
    furi_assert(event);
    DesktopSlideshowView* instance = context;

    DesktopSlideshowViewModel* model = view_get_model(instance->view);
    bool update_view = false;
    if(event->type == InputTypeShort) {
        bool end_slideshow = false;
        switch(event->key) {
        case InputKeyLeft:
            if(model->controls && slideshow_is_loaded(model->slideshow)) {
                model->controls = false;
            } else {
                slideshow_goback(model->slideshow);
            }
            break;
        case InputKeyRight:
        case InputKeyOk:
            if(model->controls) {
                end_slideshow = true;
            } else if(!slideshow_advance(model->slideshow)) {
                model->controls = model->builtin;
                end_slideshow = !model->controls;
            }
            break;
        case InputKeyBack:
            end_slideshow = true;
        default:
            break;
        }
        if(end_slideshow) {
            instance->callback(DesktopSlideshowCompleted, instance->context);
        }
        update_view = true;
    } else if(event->key == InputKeyOk && instance->timer) {
        if(event->type == InputTypePress) {
            furi_timer_start(instance->timer, DESKTOP_SLIDESHOW_POWEROFF_SHORT);
        } else if(event->type == InputTypeRelease) {
            furi_timer_stop(instance->timer);
        }
    }
    view_commit_model(instance->view, update_view);

    return true;
}

static void desktop_first_start_timer_callback(void* context) {
    DesktopSlideshowView* instance = context;
    instance->callback(DesktopSlideshowPoweroff, instance->context);
}

static void desktop_view_slideshow_enter(void* context) {
    DesktopSlideshowView* instance = context;

    furi_assert(instance->timer == NULL);
    if(instance->allow_poweroff) {
        instance->timer =
            furi_timer_alloc(desktop_first_start_timer_callback, FuriTimerTypeOnce, instance);
    }

    DesktopSlideshowViewModel* model = view_get_model(instance->view);
    model->slideshow = slideshow_alloc();
    model->builtin = !model->slideshow || !instance->override_path ||
                     !slideshow_load(model->slideshow, instance->override_path);
    model->controls = model->builtin &&
                      (!model->slideshow || !slideshow_load_builtin(model->slideshow));
    if(instance->timer && !slideshow_is_one_page(model->slideshow)) {
        furi_timer_start(instance->timer, DESKTOP_SLIDESHOW_POWEROFF_LONG);
    }
    view_commit_model(instance->view, false);
}

static void desktop_view_slideshow_exit(void* context) {
    DesktopSlideshowView* instance = context;

    if(instance->timer) {
        furi_timer_stop(instance->timer);
        furi_timer_free(instance->timer);
        instance->timer = NULL;
    }

    DesktopSlideshowViewModel* model = view_get_model(instance->view);
    slideshow_free(model->slideshow);
    model->slideshow = NULL;
    view_commit_model(instance->view, false);
}

DesktopSlideshowView* desktop_view_slideshow_alloc(void) {
    DesktopSlideshowView* instance = calloc(1, sizeof(DesktopSlideshowView));
    instance->view = view_alloc();
    view_allocate_model(instance->view, ViewModelTypeLocking, sizeof(DesktopSlideshowViewModel));
    view_set_context(instance->view, instance);
    view_set_draw_callback(instance->view, (ViewDrawCallback)desktop_view_slideshow_draw);
    view_set_input_callback(instance->view, desktop_view_slideshow_input);
    view_set_enter_callback(instance->view, desktop_view_slideshow_enter);
    view_set_exit_callback(instance->view, desktop_view_slideshow_exit);

    return instance;
}

void desktop_view_slideshow_free(DesktopSlideshowView* instance) {
    furi_assert(instance);

    view_free(instance->view);
    free(instance);
}

View* desktop_view_slideshow_get_view(DesktopSlideshowView* instance) {
    furi_assert(instance);
    return instance->view;
}

void desktop_view_slideshow_configure(
    DesktopSlideshowView* instance,
    const char* override_path,
    bool allow_poweroff) {
    instance->override_path = override_path;
    instance->allow_poweroff = allow_poweroff;
}

void desktop_view_slideshow_set_callback(
    DesktopSlideshowView* instance,
    DesktopSlideshowViewCallback callback,
    void* context) {
    furi_assert(instance);
    furi_assert(callback);
    instance->callback = callback;
    instance->context = context;
}
