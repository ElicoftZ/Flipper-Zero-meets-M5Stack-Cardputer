/**
 * @file display_test.c
 * Display scaler measurement patterns for the Cardputer-ADV ST7789V2 panel.
 *
 * The Flipper UI canvas is 128x64 mono; the panel is 240x135. Everything in
 * this app is drawn in the 128x64 canvas and the display HAL resamples it, so
 * every pattern here measures the resampler, not the app.
 *
 * The first four patterns are measuring instruments for the anisotropic fill
 * layout, which is the one that looks wrong on hardware:
 *
 *   240/128 = 1.875 = 15/8 exactly, so 8 source px is exactly 15 panel px
 *   across and every stroke lands on the same sub-pixel phase.
 *   135/64  = 2.109375 = 135/64 exactly, so 8 source px is 16.875 panel px
 *   down: the vertical phase walks and a 1-px rule only lands on the same
 *   panel rows once every 135 rows. That is the axis to distrust and the one
 *   the `rules` pattern is built to expose.
 *
 * The app cannot read the driver: no pattern here claims to have measured a
 * pixel. Geometry is labelled in SOURCE canvas pixels (what this file draws)
 * and the expected panel scale is stated as a manual expectation only.
 *
 * Any key advances one step (nav keys arrive as InputTypePress, physical
 * keyboard characters as InputTypeText). Hold Back (Del/Esc) to exit. Nothing
 * here touches the file system: no assets, no storage calls, so the app can be
 * dropped on the SD card and run without preparing anything.
 *
 * Pattern order and what each one diagnoses lives in README.md.
 */

#include <furi.h>
#include <gui/gui.h>
#include <input/input.h>

/* Canvas dimensions of the Flipper UI framebuffer. The scaler's geometry is
 * defined against these, so the patterns are laid out on the full 128x64. */
#define CANVAS_W 128
#define CANVAS_H 64

/* Source pitch of every measuring pattern, in canvas pixels. 8 is chosen so it
 * is exactly 15 panel px across (1.875 * 8) and 16.875 panel px down, which is
 * the only pitch that makes the horizontal axis exact and the vertical axis
 * countable. */
#define PITCH 8

typedef enum {
    PatternMode = 0, // expected layout, in text (manual label)
    PatternRules, // labelled 8-px rule + stem grid, the vertical phase test
    PatternStems, // 5x7 stroke-only glyph table, the stroke-weight test
    PatternAxes, // full-height vs full-width vs 64-px lines + 32x32 square
    PatternRuler, // dots every 8 source px on both axes, the scale counter
    PatternFrame, // 1-px border, corner blocks, 16-px edge ticks
    PatternCircle, // centred circle + full-width/height crosshair
    PatternGrid, // 1-px lines on an 8-px pitch
    PatternChecker, // 1-px checkerboard patch
    PatternText, // 5x7 alphabet/digits + FontBigNumbers digits
    PatternFillInk, // second screen: every canvas pixel set
    PatternFillBackground, // second screen: no canvas pixel set
    PatternFillLeft, // second screen: left half set
    PatternFillTop, // second screen: top half set
    PatternCount,
} Pattern;

typedef struct {
    FuriMessageQueue* events;
    FuriMutex* state_lock;
    Pattern pattern;
} DisplayTestApp;

/* The expectations screen. It reads nothing from the driver, so every line is a
 * manual label: what this app draws, and what the filled layout is supposed to
 * make of it. Deliberately says MANUAL so a photo of this screen cannot be
 * mistaken for a measurement. */
static const char* const mode_lines[] = {
    "EXPECT LAYOUT",
    "FILL 240X135",
    "X 15/8 = 1.875",
    "Y 135/64=2.109",
    "SRC 128X64",
    "APP READS NO",
    "DRIVER STATE",
    "LABEL MANUAL",
};

static void draw_mode_pattern(Canvas* canvas) {
    for(size_t i = 0; i < COUNT_OF(mode_lines); i++) {
        canvas_draw_str(canvas, 2, 7 + (int)i * PITCH, mode_lines[i]);
    }
}

/* Rules every 8 source px horizontally and stems every 8 source px vertically,
 * with a numbered label in the left column of each band.
 *
 * This is the vertical phase test. At 135/64 a 1-px source rule covers 2.109
 * panel rows, so every rule MUST render identically: 2 solid rows plus the same
 * faint remainder, and every gap must be the same 14-or-15 rows. A rule that
 * reads 2 panel rows next to one that reads 3 is the vertical phase problem,
 * and the label tells you which rule pair to count.
 *
 * The stems are exact: 1.875 * 8 = 15 panel px between stems, so the column
 * spacing is a reference for the horizontal axis, which has no phase problem. */
static void draw_rules_pattern(Canvas* canvas) {
    canvas_draw_frame(canvas, 0, 0, CANVAS_W, CANVAS_H);

    for(int y = 0; y < CANVAS_H; y += PITCH) {
        canvas_draw_line(canvas, 0, y, CANVAS_W - 1, y);
    }
    for(int x = PITCH; x < CANVAS_W - 1; x += PITCH) {
        canvas_draw_line(canvas, x, 0, x, CANVAS_H - 1);
    }

    /* Labels sit in the 7 rows under each rule, at x=1..5, left of the first
     * stem at x=8, so they never cross the measured grid. */
    for(int band = 0; band < (CANVAS_H / PITCH) - 1; band++) {
        const char label[2] = {(char)('1' + band), '\0'};
        canvas_draw_str(canvas, 1, (band + 1) * PITCH, label);
    }
}

/* 5x7 glyphs built from 1-px straight strokes only: no curves anywhere, so
 * every lit pixel is a stem or a bar and stroke weight can be counted by eye
 * instead of judged. Each band is 8 rows, the glyph takes 7, and the clearance
 * row keeps neighbouring glyph rows from touching. The glyph set rotates per
 * band so a photo carries its own row index. */
static const uint8_t stroke_glyphs[][7] = {
    /* E */ {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F},
    /* F */ {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10},
    /* H */ {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
    /* I */ {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x1F},
    /* L */ {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},
    /* T */ {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},
    /* N */ {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11},
    /* X */ {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},
    /* Z */ {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F},
    /* A */ {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
    /* V */ {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04},
    /* W */ {0x11, 0x11, 0x11, 0x11, 0x15, 0x1B, 0x11},
    /* M */ {0x11, 0x1B, 0x15, 0x11, 0x11, 0x11, 0x11},
    /* K */ {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11},
    /* Y */ {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04},
    /* 1 */ {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    /* 4 */ {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},
    /* 7 */ {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    /* 0 */ {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
    /* 2 */ {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F},
    /* 5 */ {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
};

static void draw_stroke_glyph(Canvas* canvas, int x, int y, const uint8_t* rows) {
    for(int row = 0; row < 7; row++) {
        for(int col = 0; col < 5; col++) {
            if(rows[row] & (uint8_t)(1u << (4 - col))) {
                canvas_draw_dot(canvas, x + col, y + row);
            }
        }
    }
}

static void draw_stems_pattern(Canvas* canvas) {
    const int glyph_count = (int)COUNT_OF(stroke_glyphs);

    for(int band = 0; band < CANVAS_H / PITCH; band++) {
        const int y = band * PITCH;
        for(int i = 0; i < glyph_count; i++) {
            const int x = 1 + i * 6;
            /* Bounded by the canvas: 21 cells at 6 px fit 1..125, but the
             * guard keeps a wider glyph table from running off the edge. */
            if(x + 5 > CANVAS_W) break;
            const int idx = (band * 3 + i) % glyph_count;
            draw_stroke_glyph(canvas, x, y, stroke_glyphs[idx]);
        }
    }
}

/* Two 1-px lines of known source length plus a square.
 *
 * The full-height vertical is 64 source px, the short horizontal is 64 source
 * px. In an aspect-true layout those two are equal on the panel (both 120 px).
 * In the filled layout the vertical is 135 px and the horizontal 120 px, i.e.
 * the vertical is 12.5% longer, which is the stretch itself and nothing else.
 *
 * The 32x32 source box is the same reading as one shape: 60x67.5 panel px, so
 * a correct fill makes it a rectangle taller than it is wide. Anything else
 * (square, or wide) means the layout is not the filled one. */
static void draw_axes_pattern(Canvas* canvas) {
    /* Full-width horizontal: 128 source px, the widest known length. */
    canvas_draw_line(canvas, 0, 8, CANVAS_W - 1, 8);
    canvas_draw_str(canvas, 2, 7, "H128 SRC");

    /* Half-width horizontal: 64 source px, the direct comparator. */
    canvas_draw_line(canvas, 0, 24, CANVAS_W / 2 - 1, 24);
    canvas_draw_str(canvas, 2, 22, "H64 SRC");

    /* Full-height vertical: 64 source px, same length as the line above. */
    canvas_draw_line(canvas, CANVAS_W - 16, 0, CANVAS_W - 16, CANVAS_H - 1);
    canvas_draw_str(canvas, 2, 38, "V64 SRC");

    /* 32x32 source square: 60x67.5 panel px in the filled layout. */
    canvas_draw_frame(canvas, 68, 30, 32, 32);
    canvas_draw_str(canvas, 2, 54, "SQ32 SRC");
}

/* One dot every 8 source px on both axes: 16 columns, 7 rows.
 *
 * Counting panel pixels between dot centres gives the scale per axis directly:
 * 15 across (exact) and 16.875 down. The dot counts are printed as source
 * counts, so the label stays honest about what it knows. */
static void draw_ruler_pattern(Canvas* canvas) {
    for(int y = 0; y <= 48; y += PITCH) {
        for(int x = 0; x < CANVAS_W; x += PITCH) {
            canvas_draw_dot(canvas, x, y);
        }
    }
    canvas_draw_str(canvas, 2, 62, "16X 7Y PITCH 8");
}

/* The frame is the coverage proof: if any panel row is not painted from this
 * frame, the bars survive and are immediately visible above/below the border.
 * The corner blocks sit flush with the canvas corners, so a half-pixel margin
 * error in the scaling shows as a clipped block on one side only. The ticks
 * sit every 16 canvas pixels; uneven spacing means non-uniform horizontal
 * scaling, a tick missing at one end means the scaled width is short. */
static void draw_frame_pattern(Canvas* canvas) {
    canvas_draw_frame(canvas, 0, 0, CANVAS_W, CANVAS_H);

    for(int x = 16; x < CANVAS_W; x += 16) {
        canvas_draw_line(canvas, x, 0, x, 3);
        canvas_draw_line(canvas, x, CANVAS_H - 4, x, CANVAS_H - 1);
    }
    for(int y = 16; y < CANVAS_H; y += 16) {
        canvas_draw_line(canvas, 0, y, 3, y);
        canvas_draw_line(canvas, CANVAS_W - 4, y, CANVAS_W - 1, y);
    }

    const int corner = 9;
    canvas_draw_box(canvas, 0, 0, corner, corner);
    canvas_draw_box(canvas, CANVAS_W - corner, 0, corner, corner);
    canvas_draw_box(canvas, 0, CANVAS_H - corner, corner, corner);
    canvas_draw_box(canvas, CANVAS_W - corner, CANVAS_H - corner, corner, corner);
}

/* A circle is the aspect tell. With the horizontal and vertical scales equal
 * the ring is round; any vertical/horizontal scale mismatch turns it into an
 * ellipse. The full-width and full-height crosshair also shows stroke weight
 * on both axes at the same time. */
static void draw_circle_pattern(Canvas* canvas) {
    const int cx = CANVAS_W / 2;
    const int cy = CANVAS_H / 2;

    canvas_draw_circle(canvas, cx, cy, 28);
    canvas_draw_line(canvas, 0, cy, CANVAS_W - 1, cy);
    canvas_draw_line(canvas, cx, 0, cx, CANVAS_H - 1);
    canvas_draw_disc(canvas, cx, cy, 3);
}

/* Evenly spaced 1-px lines are the stroke-weight and phase test. At 15/8 a
 * 1-px source stroke must land as the same weight everywhere; alternating fat
 * and thin lines, or lines that break into dashes, mean the coverage tables
 * disagree with the panel row phase. */
static void draw_grid_pattern(Canvas* canvas) {
    canvas_draw_frame(canvas, 0, 0, CANVAS_W, CANVAS_H);

    for(int x = 8; x < CANVAS_W - 1; x += 8) {
        canvas_draw_line(canvas, x, 1, x, CANVAS_H - 2);
    }
    for(int y = 8; y < CANVAS_H - 1; y += 8) {
        canvas_draw_line(canvas, 1, y, CANVAS_W - 2, y);
    }
}

/* A 1-px checkerboard has no correct resampled answer, only a stable one.
 * An area-correct resampler turns it into a uniform grey field with a fixed
 * pattern tied to the panel; a nearest-neighbour or badly weighted filter lets
 * large diagonal waves crawl across it. The frame around the patch gives the
 * eye a fixed reference so movement is unmistakable. */
static void draw_checker_pattern(Canvas* canvas) {
    canvas_draw_frame(canvas, 0, 0, CANVAS_W, CANVAS_H);

    const int px = 32;
    const int py = 16;
    const int pw = 64;
    const int ph = 32;

    canvas_draw_frame(canvas, px - 1, py - 1, pw + 2, ph + 2);

    for(int y = 0; y < ph; y++) {
        for(int x = (y & 1); x < pw; x += 2) {
            canvas_draw_dot(canvas, px + x, py + y);
        }
    }
}

/* Text is the orientation and colour proof. Mirrored glyphs mean the panel is
 * driving a flipped coordinate space (MADCTL mirror bit); letters bleeding into
 * tinted edges mean the blend is happening against the wrong background. The
 * 5x7 face carries the full alphabet and digits; FontBigNumbers is a
 * digits-only face in this firmware, so it gets the digits in two rows. */
static void draw_text_pattern(Canvas* canvas) {
    /* Three 9-row 5x7 lines (ascent 7 + descender 2) end at row 28; the two
     * 16-row FontBigNumbers lines then need 16 px of baseline spacing to stay
     * clear of each other inside the remaining 35 rows. */
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 2, 8, "ABCDEFGHIJKLM");
    canvas_draw_str(canvas, 2, 17, "NOPQRSTUVWXYZ");
    canvas_draw_str(canvas, 2, 26, "0123456789");

    canvas_set_font(canvas, FontBigNumbers);
    canvas_draw_str(canvas, 2, 45, "01234");
    canvas_draw_str(canvas, 2, 61, "56789");
}

/* Full-frame fills make stale pixels obvious. Switching ink -> background is
 * the case a partial flush loses: any rectangle the commit does not cover keeps
 * the previous frame's colour, so the bar/band shows exactly where the write
 * stopped. In dark mode the canvas inverts ink and background, so "ink" is
 * whatever the theme draws in and "background" is whatever it clears to. */
static void draw_fill_pattern(Canvas* canvas, Pattern pattern) {
    switch(pattern) {
    case PatternFillInk:
        canvas_draw_box(canvas, 0, 0, CANVAS_W, CANVAS_H);
        break;
    case PatternFillBackground:
        break;
    case PatternFillLeft:
        canvas_draw_box(canvas, 0, 0, CANVAS_W / 2, CANVAS_H);
        break;
    case PatternFillTop:
        canvas_draw_box(canvas, 0, 0, CANVAS_W, CANVAS_H / 2);
        break;
    default:
        break;
    }
}

static void display_test_draw(Canvas* canvas, void* context) {
    furi_assert(context);
    DisplayTestApp* app = context;

    furi_mutex_acquire(app->state_lock, FuriWaitForever);
    const Pattern pattern = app->pattern;
    furi_mutex_release(app->state_lock);

    /* Clear and restore the default ink/font by hand: canvas_reset() does the
     * same, but it is not in the firmware's exported API table, so using it
     * would make the .fap fail to resolve its symbols at load time. */
    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontSecondary);

    switch(pattern) {
    case PatternMode:
        draw_mode_pattern(canvas);
        break;
    case PatternRules:
        draw_rules_pattern(canvas);
        break;
    case PatternStems:
        draw_stems_pattern(canvas);
        break;
    case PatternAxes:
        draw_axes_pattern(canvas);
        break;
    case PatternRuler:
        draw_ruler_pattern(canvas);
        break;
    case PatternFrame:
        draw_frame_pattern(canvas);
        break;
    case PatternCircle:
        draw_circle_pattern(canvas);
        break;
    case PatternGrid:
        draw_grid_pattern(canvas);
        break;
    case PatternChecker:
        draw_checker_pattern(canvas);
        break;
    case PatternText:
        draw_text_pattern(canvas);
        break;
    default:
        draw_fill_pattern(canvas, pattern);
        break;
    }
}

static void display_test_input(InputEvent* event, void* context) {
    furi_assert(context);
    DisplayTestApp* app = context;

    const bool advance = (event->type == InputTypePress) || (event->type == InputTypeText);
    const bool quit = (event->type == InputTypeLong) && (event->key == InputKeyBack);
    if(!advance && !quit) {
        return;
    }

    /* Never block the input thread: a full queue means the GUI is already busy
     * and dropping one repeat costs nothing, while waiting could stall input. */
    furi_message_queue_put(app->events, event, 0);
}

int32_t display_test_app(void* p) {
    UNUSED(p);

    DisplayTestApp* app = malloc(sizeof(DisplayTestApp));
    furi_check(app);
    app->events = furi_message_queue_alloc(8, sizeof(InputEvent));
    furi_check(app->events);
    app->state_lock = furi_mutex_alloc(FuriMutexTypeNormal);
    furi_check(app->state_lock);
    app->pattern = PatternMode;

    ViewPort* view_port = view_port_alloc();
    furi_check(view_port);
    view_port_draw_callback_set(view_port, display_test_draw, app);
    view_port_input_callback_set(view_port, display_test_input, app);

    Gui* gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(gui, view_port, GuiLayerFullscreen);
    view_port_update(view_port);

    bool running = true;
    InputEvent event;
    while(running) {
        if(furi_message_queue_get(app->events, &event, FuriWaitForever) != FuriStatusOk) {
            break;
        }

        if(event.type == InputTypeLong && event.key == InputKeyBack) {
            /* Holding Back is the only exit: every short press, including a
             * short Back press, is a "next pattern" step so the walk through
             * the full set never needs a second key. */
            running = false;
            continue;
        }

        furi_mutex_acquire(app->state_lock, FuriWaitForever);
        app->pattern = (Pattern)((app->pattern + 1) % PatternCount);
        furi_mutex_release(app->state_lock);
        view_port_update(view_port);
    }

    view_port_enabled_set(view_port, false);
    gui_remove_view_port(gui, view_port);
    view_port_free(view_port);
    furi_record_close(RECORD_GUI);

    furi_mutex_free(app->state_lock);
    furi_message_queue_free(app->events);
    free(app);

    return 0;
}
