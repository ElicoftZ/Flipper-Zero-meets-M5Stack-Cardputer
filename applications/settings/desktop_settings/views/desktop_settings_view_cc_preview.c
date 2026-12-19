#include <furi.h>
#include <gui/canvas.h>
#include <gui/elements.h>
#include <assets_icons.h>

#include <string.h>

#include "desktop_settings_view_cc_preview.h"

#define CC_PREVIEW_COLS 3
#define CC_PREVIEW_ROWS 2
#define CC_PREVIEW_TILE_W 34
#define CC_PREVIEW_TILE_H 18
#define CC_PREVIEW_STEP_X 39
#define CC_PREVIEW_STEP_Y 20
#define CC_PREVIEW_X 6
#define CC_PREVIEW_Y 13

typedef struct {
    uint8_t layout[DESKTOP_CONTROL_CENTER_TILE_COUNT];
    uint8_t selected;
} DesktopSettingsViewCcPreviewModel;

struct DesktopSettingsViewCcPreview {
    View* view;
    DesktopSettingsViewCcPreviewChangeCallback callback;
    void* context;
};

static const Icon* cc_preview_icon(uint8_t id) {
    switch(id) {
    case DesktopControlCenterQflipper:
        return &I_CC_Qflipper_16x16;
    case DesktopControlCenterUsbStorage:
        return &I_CC_UsbStorage_16x16;
    case DesktopControlCenterBluetooth:
        return &I_CC_Bluetooth_16x16;
    case DesktopControlCenterMeshClients:
        return &I_CC_Mesh_16x16;
    case DesktopControlCenterBigFap:
        return &I_CC_Momentum_16x16;
    case DesktopControlCenterDarkMode:
        return &I_CC_DarkMode_16x16;
    case DesktopControlCenterLock:
        return &I_CC_Lock_16x16;
    default:
        return NULL;
    }
}

static void desktop_settings_view_cc_preview_draw(Canvas* canvas, void* model) {
    DesktopSettingsViewCcPreviewModel* m = model;
    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontSecondary);

    canvas_draw_str(canvas, 2, 9, "Preview");
    const uint8_t selected = m->selected < DESKTOP_CONTROL_CENTER_TILE_COUNT ?
                                 m->selected :
                                 0;
    canvas_draw_str_aligned(
        canvas,
        126,
        9,
        AlignRight,
        AlignBottom,
        desktop_control_center_tile_name(m->layout[selected]));
    canvas_draw_line(canvas, 0, 11, 127, 11);

    for(uint8_t i = 0; i < DESKTOP_CONTROL_CENTER_TILE_COUNT; i++) {
        const uint8_t col = i % CC_PREVIEW_COLS;
        const uint8_t row = i / CC_PREVIEW_COLS;
        const int32_t x = CC_PREVIEW_X + col * CC_PREVIEW_STEP_X;
        const int32_t y = CC_PREVIEW_Y + row * CC_PREVIEW_STEP_Y;

        if(i == selected) {
            elements_bold_rounded_frame(
                canvas, x - 1, y - 1, CC_PREVIEW_TILE_W + 2, CC_PREVIEW_TILE_H + 2);
        } else {
            canvas_draw_rframe(canvas, x, y, CC_PREVIEW_TILE_W, CC_PREVIEW_TILE_H, 4);
        }

        const uint8_t id = m->layout[i];
        const Icon* icon = cc_preview_icon(id);
        if(icon) {
            canvas_draw_icon(
                canvas,
                x + (CC_PREVIEW_TILE_W - (int32_t)icon_get_width(icon)) / 2,
                y + (CC_PREVIEW_TILE_H - (int32_t)icon_get_height(icon)) / 2,
                icon);
        } else {
            const char* text = id == DesktopControlCenterStatusLed ? "LED" : "None";
            canvas_draw_str_aligned(
                canvas,
                x + CC_PREVIEW_TILE_W / 2,
                y + CC_PREVIEW_TILE_H / 2,
                AlignCenter,
                AlignCenter,
                text);
        }
    }

    canvas_draw_str_aligned(canvas, 64, 62, AlignCenter, AlignBottom, "OK: switch  BACK: edit");
}

static bool desktop_settings_view_cc_preview_input(InputEvent* event, void* context) {
    furi_assert(event);
    furi_assert(context);

    DesktopSettingsViewCcPreview* instance = context;
    bool consumed = false;
    uint8_t updated[DESKTOP_CONTROL_CENTER_TILE_COUNT];
    bool layout_changed = false;

    with_view_model(
        instance->view,
        DesktopSettingsViewCcPreviewModel * model,
        {
            const uint8_t selected = model->selected < DESKTOP_CONTROL_CENTER_TILE_COUNT ?
                                         model->selected :
                                         0;
            uint8_t col = selected % CC_PREVIEW_COLS;
            uint8_t row = selected / CC_PREVIEW_COLS;

            if(event->type == InputTypeShort || event->type == InputTypeRepeat) {
                if(event->key == InputKeyLeft) {
                    col = (uint8_t)((col + CC_PREVIEW_COLS - 1) % CC_PREVIEW_COLS);
                    model->selected = (uint8_t)(row * CC_PREVIEW_COLS + col);
                    consumed = true;
                } else if(event->key == InputKeyRight) {
                    col = (uint8_t)((col + 1U) % CC_PREVIEW_COLS);
                    model->selected = (uint8_t)(row * CC_PREVIEW_COLS + col);
                    consumed = true;
                } else if(event->key == InputKeyUp || event->key == InputKeyDown) {
                    if(row == 0) {
                        row = 1;
                    } else {
                        row = 0;
                    }
                    model->selected = (uint8_t)(row * CC_PREVIEW_COLS + col);
                    consumed = true;
                }
            }

            if(event->type == InputTypeShort && event->key == InputKeyOk) {
                const uint8_t tile = model->selected < DESKTOP_CONTROL_CENTER_TILE_COUNT ?
                                         model->selected :
                                         0;
                const uint8_t old = model->layout[tile];
                const uint8_t chosen =
                    (uint8_t)((old + 1U) % DesktopControlCenterChoiceCount);
                if(chosen != old && chosen != 0) {
                    for(uint8_t i = 0; i < DESKTOP_CONTROL_CENTER_TILE_COUNT; i++) {
                        if(i != tile && model->layout[i] == chosen) {
                            model->layout[i] = old;
                            break;
                        }
                    }
                }
                model->layout[tile] = chosen;
                memcpy(updated, model->layout, sizeof(updated));
                layout_changed = true;
                consumed = true;
            }
        },
        consumed || layout_changed);

    if(layout_changed && instance->callback) {
        instance->callback(instance->context, updated);
    }

    return consumed;
}

void desktop_settings_view_cc_preview_set_layout(
    DesktopSettingsViewCcPreview* instance,
    const uint8_t layout[DESKTOP_CONTROL_CENTER_TILE_COUNT],
    uint8_t selected) {
    furi_assert(instance);
    if(!layout) return;

    with_view_model(
        instance->view,
        DesktopSettingsViewCcPreviewModel * model,
        {
            memcpy(model->layout, layout, sizeof(model->layout));
            model->selected = selected < DESKTOP_CONTROL_CENTER_TILE_COUNT ? selected : 0;
        },
        true);
}

void desktop_settings_view_cc_preview_set_change_callback(
    DesktopSettingsViewCcPreview* instance,
    DesktopSettingsViewCcPreviewChangeCallback callback,
    void* context) {
    furi_assert(instance);
    instance->callback = callback;
    instance->context = context;
}

DesktopSettingsViewCcPreview* desktop_settings_view_cc_preview_alloc(void) {
    DesktopSettingsViewCcPreview* instance = malloc(sizeof(DesktopSettingsViewCcPreview));
    memset(instance, 0, sizeof(DesktopSettingsViewCcPreview));

    instance->view = view_alloc();
    view_allocate_model(
        instance->view,
        ViewModelTypeLocking,
        sizeof(DesktopSettingsViewCcPreviewModel));
    view_set_context(instance->view, instance);
    view_set_draw_callback(
        instance->view, (ViewDrawCallback)desktop_settings_view_cc_preview_draw);
    view_set_input_callback(instance->view, desktop_settings_view_cc_preview_input);

    return instance;
}

void desktop_settings_view_cc_preview_free(DesktopSettingsViewCcPreview* instance) {
    furi_assert(instance);
    view_free(instance->view);
    free(instance);
}

View* desktop_settings_view_cc_preview_get_view(DesktopSettingsViewCcPreview* instance) {
    furi_assert(instance);
    return instance->view;
}
