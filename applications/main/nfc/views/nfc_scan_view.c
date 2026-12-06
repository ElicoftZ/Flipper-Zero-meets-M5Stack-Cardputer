#include "nfc_scan_view.h"

#include <assets_icons.h>
#include <furi.h>
#include <gui/canvas.h>
#include <gui/elements.h>
#include <gui/icon_animation.h>

#include <stdio.h>
#include <string.h>

#define NFC_SCAN_TEXT_MAX 24

typedef struct {
    char header[NFC_SCAN_TEXT_MAX];
    char detail[NFC_SCAN_TEXT_MAX];
    char footer[NFC_SCAN_TEXT_MAX];
    NfcScanMode mode;
    uint8_t phase;
    bool has_footer;
} NfcScanViewModel;

struct NfcScanView {
    View* view;
    IconAnimation* icon;
    NfcScanViewCenterCallback center_callback;
    void* center_context;
};

/* One radiating wave: a short vertical bar at x, taller the further out.
 * Stacking three of these against the dolphin's nose reads as ((( ))) without
 * needing an arc primitive or another bitmap. */
static void nfc_scan_view_draw_wave(
    Canvas* canvas,
    int32_t x,
    int32_t cy,
    int32_t half,
    bool bright) {
    canvas_set_color(canvas, ColorBlack);
    if(bright) {
        canvas_draw_line(canvas, x, cy - half, x, cy + half);
        canvas_draw_line(canvas, x + 1, cy - half / 2, x + 1, cy + half / 2);
    } else {
        /* Dim wave: a dotted column, so three rings stay distinguishable even
         * though the panel is monochrome. */
        for(int32_t y = cy - half; y <= cy + half; y += 3) {
            canvas_draw_dot(canvas, x, y);
        }
    }
}

static void nfc_scan_view_draw(Canvas* canvas, void* model) {
    NfcScanViewModel* m = model;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontSecondary);

    /* Mascot on the left; I_DolphinWait is 59x54 and fits the 128x64 panel. */
    canvas_draw_icon(canvas, 0, 4, &I_DolphinWait_59x54);

    /* Waves leave the snout, so the origin sits just right of the dolphin. */
    const int32_t origin_x = 60;
    const int32_t cy = 26;
    const uint8_t phase = m->mode == NfcScanModeScanning ? m->phase : (uint8_t)(m->phase >> 1);

    for(uint8_t ring = 0; ring < 3; ring++) {
        const int32_t x = origin_x + (int32_t)ring * 6;
        const int32_t half = 5 + (int32_t)ring * 4;
        /* The bright wave walks outward as phase advances, which is what makes
         * it read as an emission rather than three static bars. */
        nfc_scan_view_draw_wave(canvas, x, cy, half, (uint8_t)(phase % 3) == ring);
    }

    if(m->mode == NfcScanModeScanning) {
        const int32_t dot_y = cy + 12 - (int32_t)(phase % 3) * 6;
        canvas_set_color(canvas, ColorBlack);
        canvas_draw_disc(canvas, origin_x + 20, dot_y, 1);
    }

    /* Text column starts right of the dolphin (x=64) so the mascot is never
     * covered. Newlines in the detail string are honoured by the multiline
     * helper; canvas_draw_str_aligned would print a literal box glyph. */
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 124, 3, AlignRight, AlignTop, m->header);

    canvas_set_font(canvas, FontSecondary);
    elements_multiline_text_aligned(
        canvas, 124, 18, AlignRight, AlignTop, m->detail);

    if(m->has_footer) {
        canvas_draw_str_aligned(canvas, 124, 62, AlignRight, AlignBottom, m->footer);
    }
}

static bool nfc_scan_view_input(InputEvent* event, void* context) {
    NfcScanView* instance = context;
    if(event->type == InputTypeShort && event->key == InputKeyOk) {
        if(instance->center_callback) {
            instance->center_callback(instance->center_context);
            return true;
        }
    }
    return false;
}

void nfc_scan_view_set_text(
    NfcScanView* instance,
    const char* header,
    const char* detail,
    const char* footer) {
    if(!instance) return;
    NfcScanViewModel* model = view_get_model(instance->view);
    snprintf(model->header, sizeof(model->header), "%s", header ? header : "");
    snprintf(model->detail, sizeof(model->detail), "%s", detail ? detail : "");
    snprintf(model->footer, sizeof(model->footer), "%s", footer ? footer : "");
    model->has_footer = footer && footer[0] != '\0';
    view_commit_model(instance->view, true);
}

void nfc_scan_view_set_mode(NfcScanView* instance, NfcScanMode mode) {
    if(!instance) return;
    NfcScanViewModel* model = view_get_model(instance->view);
    const bool changed = model->mode != mode;
    model->mode = mode;
    view_commit_model(instance->view, changed);
}

void nfc_scan_view_set_center_callback(
    NfcScanView* instance,
    NfcScanViewCenterCallback callback,
    void* context) {
    if(!instance) return;
    instance->center_callback = callback;
    instance->center_context = context;
}

static void nfc_scan_view_animation_callback(IconAnimation* icon, void* context) {
    (void)icon;
    NfcScanView* instance = context;
    NfcScanViewModel* model = view_get_model(instance->view);
    model->phase = (uint8_t)((model->phase + 1) & 0x07);
    view_commit_model(instance->view, true);
}

static void nfc_scan_view_enter(void* context) {
    NfcScanView* instance = context;
    icon_animation_start(instance->icon);
}

static void nfc_scan_view_exit(void* context) {
    NfcScanView* instance = context;
    icon_animation_stop(instance->icon);
}

NfcScanView* nfc_scan_view_alloc(void) {
    NfcScanView* instance = malloc(sizeof(NfcScanView));
    furi_check(instance);
    memset(instance, 0, sizeof(*instance));

    instance->view = view_alloc();
    view_allocate_model(instance->view, ViewModelTypeLocking, sizeof(NfcScanViewModel));
    view_set_context(instance->view, instance);
    view_set_draw_callback(instance->view, nfc_scan_view_draw);
    view_set_input_callback(instance->view, nfc_scan_view_input);
    view_set_enter_callback(instance->view, nfc_scan_view_enter);
    view_set_exit_callback(instance->view, nfc_scan_view_exit);

    NfcScanViewModel* model = view_get_model(instance->view);
    snprintf(model->header, sizeof(model->header), "NFC");
    model->mode = NfcScanModeIdle;
    view_commit_model(instance->view, false);

    /* A_Loading_24 already carries 7 frames at 5 fps, which is exactly the
     * cadence the arcs want. A dedicated single-frame icon would need its own
     * frame_rate (0 is illegal in icon_animation_start). */
    instance->icon = icon_animation_alloc(&A_Loading_24);
    icon_animation_set_update_callback(instance->icon, nfc_scan_view_animation_callback, instance);

    return instance;
}

void nfc_scan_view_free(NfcScanView* instance) {
    furi_check(instance);
    icon_animation_free(instance->icon);
    view_free(instance->view);
    free(instance);
}

View* nfc_scan_view_get_view(NfcScanView* instance) {
    furi_check(instance);
    return instance->view;
}
