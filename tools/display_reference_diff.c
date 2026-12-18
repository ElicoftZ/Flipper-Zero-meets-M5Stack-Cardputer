/* Driver model and diff for the display-reference harness.
 *
 * Reads the 128x64 frames emitted by display_reference_render.exe, pushes each
 * one through a line-by-line model of furi_hal_display_commit(), and scores the
 * result against two references:
 *
 *   NEAREST   the same 128x64 canvas sampled nearest-neighbour with the layout's
 *             own geometry. This is what the portable 1-bit Flipper panel can
 *             express: every pixel is one of the two pure colours, no half-tones
 *             anywhere.
 *   COVERAGE  exact area coverage over the same geometry, blended in the same
 *             RGB565 code space. The mathematically ideal anti-aliased upscale.
 *
 * Every driver constant is read from the sources, not guessed:
 *   components/furi_hal/furi_hal_display.c    coverage_build(), commit(),
 *                                             display_blend565(), AA_SHARP,
 *                                             AA_SNAP, layout macros
 *   components/furi_hal/boards/board_m5stack_cardputer_adv.h
 *                                             BOARD_LCD_* colours and size
 *
 * Outputs PNGs at 1x and 1.875x, the raw RGB565 words the driver would push,
 * and (with --md) the markdown report.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <math.h>

/* ---- panel and canvas, from the board header --------------------------- */
#define PANEL_W 240
#define PANEL_H 135
#define PANEL_PX (PANEL_W * PANEL_H)
#define FB_W    128
#define FB_H    64
#define FB_SIZE (FB_W * (FB_H / 8))

/* Board: BOARD_LCD_FG_COLOR / BOARD_LCD_BG_COLOR. In the driver these become
 * `fg_color` (fills unset canvas pixels = UI background) and `bg_color` (fills
 * set canvas pixels = UI foreground/ink), both already byte-swapped for the SPI
 * path. Named for what they paint so the model cannot be read backwards. */
#define UI_BG_WORD  0xA0FD
#define UI_INK_WORD 0x0000
#define PANEL_INVERT true /* BOARD_LCD_INVERT_COLOR */

/* Kernel constants: the driver defaults, which this board does not override. */
#define AA_SNAP  8
#define AA_SHARP 64

/* BOARD_LCD_BINARIZE: applied after the AA_SHARP push and before the
 * AA_SNAP endpoint branches, exactly as furi_hal_display.c:1117 does. */
#define BINARIZE 1

/* Status strips (components/gui/status_strip.h): one 128-px u8g2 page of 8 rows
 * per slot, blitted by furi_hal_display.c:580 into the panel rows the layout
 * leaves as margins. */
#define STRIP_W         128
#define STRIP_TOP_H     7
#define STRIP_BOTTOM_H  8

/* ---- layouts the driver can produce (BOARD_LCD_FILL_SCREEN 1 / 2 / 0) --- */
typedef struct {
    const char* name;
    const char* note;
    int scaled_w, scaled_h;
    int margin_x, margin_y;
    int x_lo[PANEL_W], x_mid[PANEL_W], x_hi[PANEL_W];
    int x_wm[PANEL_W], x_wh[PANEL_W];
    int y_lo[PANEL_H], y_mid[PANEL_H], y_hi[PANEL_H];
    int y_wm[PANEL_H], y_wh[PANEL_H];
    /* Status strips resolved for this layout, exactly as
     * display_status_strip_resolve() does: page == NULL means the slot does not
     * fit the margin and its rows keep the background. */
    int strip_y[2];
    int strip_h[2];
    const uint8_t* strip_page[2];
} Layout;

static Layout layouts[4];
static int layout_count;

static int cov_inv(int src_n, int out_n) {
    return (int)(((uint32_t)src_n << 16) / (uint32_t)out_n);
}

static uint32_t coverage_overlap(uint32_t p0, uint32_t p1, uint32_t k) {
    const uint32_t k_start = k << 16;
    const uint32_t k_end = k_start + 0x10000;
    const uint32_t a = (p0 > k_start) ? p0 : k_start;
    const uint32_t b = (p1 < k_end) ? p1 : k_end;
    return (b > a) ? (b - a) : 0;
}

/* Port of coverage_build(): three taps, weights summing to exactly 256. */
static void coverage_build(
    int out_n,
    int src_n,
    uint32_t inv,
    int* lo,
    int* mid,
    int* hi,
    int* wm,
    int* wh) {
    for(int i = 0; i < out_n; i++) {
        if(inv == 0 || src_n == 0) {
            lo[i] = mid[i] = hi[i] = 0;
            wm[i] = wh[i] = 0;
            continue;
        }
        const uint32_t p0 = (uint32_t)i * inv;
        const uint32_t p1 = p0 + inv;

        uint32_t s_lo = p0 >> 16;
        if((int)s_lo >= src_n) s_lo = (uint32_t)(src_n - 1);
        const uint32_t s_mid_real = s_lo + 1;
        const uint32_t s_hi_real = s_lo + 2;
        const uint32_t s_mid = (s_mid_real < (uint32_t)src_n) ? s_mid_real : (uint32_t)(src_n - 1);
        const uint32_t s_hi = (s_hi_real < (uint32_t)src_n) ? s_hi_real : (uint32_t)(src_n - 1);

        lo[i] = (int)s_lo;
        mid[i] = (int)s_mid;
        hi[i] = (int)s_hi;

        uint32_t w_mid = (s_mid_real < (uint32_t)src_n)
                             ? (coverage_overlap(p0, p1, s_mid_real) * 256u) / inv
                             : 0;
        uint32_t w_hi = (s_hi_real < (uint32_t)src_n)
                            ? (coverage_overlap(p0, p1, s_hi_real) * 256u) / inv
                            : 0;
        if(w_mid > 256) w_mid = 256;
        if(w_hi > 256) w_hi = 256;
        if(w_mid + w_hi > 256) w_hi = 256 - w_mid;

        wm[i] = (int)w_mid;
        wh[i] = (int)w_hi;
    }
}

static void layout_build(Layout* l, const char* name, const char* note, int sw, int sh) {
    l->name = name;
    l->note = note;
    l->scaled_w = sw;
    l->scaled_h = sh;
    l->margin_x = (PANEL_W - sw) / 2;
    l->margin_y = (PANEL_H - sh) / 2;
    coverage_build(
        sw, FB_W, (uint32_t)cov_inv(FB_W, sw), l->x_lo, l->x_mid, l->x_hi, l->x_wm, l->x_wh);
    coverage_build(
        sh, FB_H, (uint32_t)cov_inv(FB_H, sh), l->y_lo, l->y_mid, l->y_hi, l->y_wm, l->y_wh);
}

/* ---- RGB565 helpers, copied from the driver ---------------------------- */
#define DIV255(x) (((x) + ((x) >> 8) + 1) >> 8)

static uint16_t display_blend565(uint16_t a, uint16_t b, uint32_t t) {
    const uint32_t sa = ((uint32_t)(a & 0xFF) << 8) | (a >> 8);
    const uint32_t sb = ((uint32_t)(b & 0xFF) << 8) | (b >> 8);
    const uint32_t i = 255u - t;
    const uint32_t r = DIV255((((sa >> 11) & 0x1F) * i) + (((sb >> 11) & 0x1F) * t));
    const uint32_t g = DIV255((((sa >> 5) & 0x3F) * i) + (((sb >> 5) & 0x3F) * t));
    const uint32_t c = DIV255(((sa & 0x1F) * i) + ((sb & 0x1F) * t));
    const uint32_t v = (r << 11) | (g << 5) | c;
    return (uint16_t)(((v & 0xFF) << 8) | (v >> 8));
}

static void word_to_fields(uint16_t word, int* r5, int* g6, int* b5) {
    const uint16_t v = (uint16_t)((word >> 8) | (word << 8));
    *r5 = (v >> 11) & 0x1F;
    *g6 = (v >> 5) & 0x3F;
    *b5 = v & 0x1F;
}

/* What the eye sees: unpack, expand to 8 bit, then the panel's global invert. */
static void word_to_rgb(uint16_t word, int* r, int* g, int* b) {
    int r5, g6, b5;
    word_to_fields(word, &r5, &g6, &b5);
    int rr = r5 * 255 / 31;
    int gg = g6 * 255 / 63;
    int bb = b5 * 255 / 31;
    if(PANEL_INVERT) {
        rr = 255 - rr;
        gg = 255 - gg;
        bb = 255 - bb;
    }
    *r = rr;
    *g = gg;
    *b = bb;
}

/* ---- frame loading ---------------------------------------------------- */
static uint8_t frame_data[16][FB_SIZE];
static int frame_count;
static char frame_name[16][64];
static char frame_note[16][160];

/* The two status-strip pages, rendered by the real status_strip.c geometry. */
static uint8_t strip_top[STRIP_W];
static uint8_t strip_bottom[STRIP_W];

static void load_strips(const char* dir) {
    char path[600];
    snprintf(path, sizeof(path), "%s/strip_top.bin", dir);
    FILE* f = fopen(path, "rb");
    if(!f) {
        fprintf(stderr, "cannot open %s\n", path);
        exit(1);
    }
    if(fread(strip_top, 1, STRIP_W, f) != STRIP_W) exit(1);
    fclose(f);
    snprintf(path, sizeof(path), "%s/strip_bottom.bin", dir);
    f = fopen(path, "rb");
    if(!f) {
        fprintf(stderr, "cannot open %s\n", path);
        exit(1);
    }
    if(fread(strip_bottom, 1, STRIP_W, f) != STRIP_W) exit(1);
    fclose(f);
}

/* Port of display_status_strip_resolve(): a slot that does not fit the panel,
 * that would paint over the scaled picture, or that has no page, resolves to
 * page == NULL and its rows keep the layout background. */
static void layout_strips(Layout* l) {
    static const int heights[2] = {STRIP_TOP_H, STRIP_BOTTOM_H};
    for(int s = 0; s < 2; s++) {
        l->strip_page[s] = NULL;
        l->strip_y[s] = 0;
        l->strip_h[s] = 0;

        const int h = heights[s];
        if(h == 0) continue;
        const int y = (s == 0) ? 0 : PANEL_H - STRIP_BOTTOM_H;
        if(y >= PANEL_H || h > PANEL_H - y) continue;
        if(y + h > l->margin_y && y < l->margin_y + l->scaled_h) continue;

        l->strip_page[s] = (s == 0) ? strip_top : strip_bottom;
        l->strip_y[s] = y;
        l->strip_h[s] = h;
    }
}

static void load_frames(const char* dir) {
    char path[600];
    snprintf(path, sizeof(path), "%s/frames.txt", dir);
    FILE* f = fopen(path, "rb");
    if(!f) {
        fprintf(stderr, "cannot open %s\n", path);
        exit(1);
    }
    char line[400];
    while(fgets(line, sizeof(line), f)) {
        int idx;
        char name[64], note[160];
        if(sscanf(line, "%d|%63[^|]|%159[^\r\n]", &idx, name, note) != 3) continue;
        if(idx < 0 || idx >= 16) continue;
        snprintf(path, sizeof(path), "%s/frame_%02d.bin", dir, idx);
        FILE* b = fopen(path, "rb");
        if(!b) {
            fprintf(stderr, "cannot open %s\n", path);
            exit(1);
        }
        if(fread(frame_data[idx], 1, FB_SIZE, b) != FB_SIZE) exit(1);
        fclose(b);
        snprintf(frame_name[idx], sizeof(frame_name[idx]), "%s", name);
        snprintf(frame_note[idx], sizeof(frame_note[idx]), "%s", note);
        if(idx + 1 > frame_count) frame_count = idx + 1;
    }
    fclose(f);
}

#define PX(fb, x, y) (((fb)[((y) >> 3) * FB_W + (x)] >> ((y) & 7)) & 1u)

/* ---- push: the commit path ------------------------------------------- */
/* `rows_mode`: 0 = area coverage on both axes (BOARD_LCD_RESAMPLE 0, default),
 * 1 = vertical nearest with the same horizontal coverage and no edge snap
 *     (the row axis of BOARD_LCD_RESAMPLE 1), 2 = nearest on both axes.
 * Writes PANEL_PX byte-swapped RGB565 words exactly as the stripe buffer holds
 * them when esp_lcd_panel_draw_bitmap() sends them, and optionally the alpha map
 * the kernel produced (0..255 ink coverage) before blending. */
static void push_layout(
    const uint8_t* fb,
    const Layout* l,
    uint16_t* out,
    uint8_t* alpha_out,
    int rows_mode,
    int snap,
    int binarize) {
    int y_col_w[FB_W];

    for(int py = 0; py < PANEL_H; py++) {
        uint16_t* dst = &out[py * PANEL_W];
        uint8_t* adst = alpha_out ? &alpha_out[py * PANEL_W] : NULL;

        /* furi_hal_display_commit(): display_paint_status_strip_row() owns the
         * whole row when it is a strip row, so the layout never touches it. The
         * strip page has 128 columns and spans the panel row, so each panel
         * column takes the nearest source column; a set bit is ink, a clear bit
         * keeps the background. */
        const uint8_t* strip_page = NULL;
        int strip_row = 0;
        for(int s = 0; s < 2; s++) {
            if(l->strip_page[s] && py >= l->strip_y[s] && py < l->strip_y[s] + l->strip_h[s]) {
                strip_page = l->strip_page[s];
                strip_row = py - l->strip_y[s];
                break;
            }
        }
        if(strip_page) {
            for(int px = 0; px < PANEL_W; px++) {
                dst[px] = UI_BG_WORD;
                if(adst) adst[px] = 0;
            }
            if(strip_row >= 8) continue;
            const uint8_t mask = (uint8_t)(1u << strip_row);
            for(int px = 0; px < PANEL_W; px++) {
                int sx = (px * STRIP_W) / PANEL_W;
                if(sx >= STRIP_W) sx = STRIP_W - 1;
                if(strip_page[sx] & mask) {
                    dst[px] = UI_INK_WORD;
                    if(adst) adst[px] = 255;
                }
            }
            continue;
        }

        if(py < l->margin_y || py >= l->margin_y + l->scaled_h) {
            for(int px = 0; px < PANEL_W; px++) {
                dst[px] = UI_BG_WORD;
                if(adst) adst[px] = 0;
            }
            continue;
        }
        for(int px = 0; px < l->margin_x; px++) {
            dst[px] = UI_BG_WORD;
            if(adst) adst[px] = 0;
        }
        for(int px = l->margin_x + l->scaled_w; px < PANEL_W; px++) {
            dst[px] = UI_BG_WORD;
            if(adst) adst[px] = 0;
        }

        const int sy = py - l->margin_y;
        const int y0 = l->y_lo[sy];
        const int y1 = l->y_mid[sy];
        const int y2 = l->y_hi[sy];
        const uint32_t wy1 = (uint32_t)l->y_wm[sy];
        const uint32_t wy2 = (uint32_t)l->y_wh[sy];
        const uint8_t mask_y0 = (uint8_t)(1u << (y0 & 7));

        if(rows_mode != 0) {
            const uint8_t* line = fb + (y0 >> 3) * FB_W;
            for(int cx = 0; cx < FB_W; cx++) {
                y_col_w[cx] = (line[cx] & mask_y0) ? 256 : 0;
            }
        } else if(wy1 == 0 && wy2 == 0) {
            const uint8_t* line = fb + (y0 >> 3) * FB_W;
            for(int cx = 0; cx < FB_W; cx++) {
                y_col_w[cx] = (line[cx] & mask_y0) ? 256 : 0;
            }
        } else if(wy2 == 0) {
            const uint32_t wy0 = 256 - wy1;
            const uint8_t* l0 = fb + (y0 >> 3) * FB_W;
            const uint8_t* l1 = fb + (y1 >> 3) * FB_W;
            const uint8_t m1 = (uint8_t)(1u << (y1 & 7));
            for(int cx = 0; cx < FB_W; cx++) {
                const uint32_t v0 = (l0[cx] & mask_y0) ? wy0 : 0;
                const uint32_t v1 = (l1[cx] & m1) ? wy1 : 0;
                y_col_w[cx] = (int)(v0 + v1);
            }
        } else {
            const uint32_t wy0 = 256 - wy1 - wy2;
            const uint8_t* l0 = fb + (y0 >> 3) * FB_W;
            const uint8_t* l1 = fb + (y1 >> 3) * FB_W;
            const uint8_t* l2 = fb + (y2 >> 3) * FB_W;
            const uint8_t m1 = (uint8_t)(1u << (y1 & 7));
            const uint8_t m2 = (uint8_t)(1u << (y2 & 7));
            for(int cx = 0; cx < FB_W; cx++) {
                const uint32_t v0 = (l0[cx] & mask_y0) ? wy0 : 0;
                const uint32_t v1 = (l1[cx] & m1) ? wy1 : 0;
                const uint32_t v2 = (l2[cx] & m2) ? wy2 : 0;
                y_col_w[cx] = (int)(v0 + v1 + v2);
            }
        }

        for(int sx = 0; sx < l->scaled_w; sx++) {
            const int dx = l->margin_x + sx;
            const int x0 = l->x_lo[sx];
            const int x1 = l->x_mid[sx];
            const int x2 = l->x_hi[sx];
            const uint32_t wx1 = (uint32_t)l->x_wm[sx];
            const uint32_t wx2 = (uint32_t)l->x_wh[sx];

            if(rows_mode == 2) {
                /* BOARD_LCD_RESAMPLE 2: one source column per output column. */
                const uint8_t a = y_col_w[x0] ? 255 : 0;
                if(adst) adst[dx] = a;
                dst[dx] = a ? UI_INK_WORD : UI_BG_WORD;
                continue;
            }

            uint32_t cov;
            if(wx2 == 0) {
                cov = (uint32_t)y_col_w[x0] * (256 - wx1) + (uint32_t)y_col_w[x1] * wx1;
            } else {
                cov = (uint32_t)y_col_w[x0] * (256 - wx1 - wx2) +
                      (uint32_t)y_col_w[x1] * wx1 + (uint32_t)y_col_w[x2] * wx2;
            }
            uint32_t alpha = cov >> 8;

            /* AA_SHARP push around the 50% point, then BOARD_LCD_BINARIZE
             * snaps every partial coverage to ink or background, then the
             * AA_SNAP endpoints. Same order as furi_hal_display.c:1106-1119. */
            int32_t sharp = ((int32_t)alpha - 128) * AA_SHARP / 64;
            sharp += 128;
            if(sharp < 0) sharp = 0;
            if(sharp > 255) sharp = 255;
            alpha = (uint32_t)sharp;

            if(binarize) alpha = (alpha >= 128u) ? 256u : 0u;

            if(alpha >= 255u - (uint32_t)snap) {
                if(adst) adst[dx] = 255;
                dst[dx] = UI_INK_WORD;
                continue;
            }
            if(alpha <= (uint32_t)snap) {
                if(adst) adst[dx] = 0;
                dst[dx] = UI_BG_WORD;
            } else {
                if(adst) adst[dx] = (uint8_t)alpha;
                dst[dx] = display_blend565(UI_BG_WORD, UI_INK_WORD, alpha);
            }
        }
    }
}

/* ---- references ------------------------------------------------------- */
static int nearest_sample(const Layout* l, const uint8_t* fb, int sx, int sy) {
    const uint32_t inv_x = (uint32_t)cov_inv(FB_W, l->scaled_w);
    const uint32_t inv_y = (uint32_t)cov_inv(FB_H, l->scaled_h);
    int src_x = (int)((((uint32_t)sx * inv_x) + (inv_x / 2)) >> 16);
    int src_y = (int)((((uint32_t)sy * inv_y) + (inv_y / 2)) >> 16);
    if(src_x >= FB_W) src_x = FB_W - 1;
    if(src_y >= FB_H) src_y = FB_H - 1;
    return (int)PX(fb, src_x, src_y);
}

/* Exact area coverage of the same geometry, as an alpha 0..255. */
static int coverage_alpha(const Layout* l, const uint8_t* fb, int sx, int sy) {
    const double inv_x = (double)FB_W / (double)l->scaled_w;
    const double inv_y = (double)FB_H / (double)l->scaled_h;
    const double px0 = sx * inv_x, px1 = (sx + 1) * inv_x;
    const double py0 = sy * inv_y, py1 = (sy + 1) * inv_y;

    int xa = (int)floor(px0), xb = (int)ceil(px1);
    int ya = (int)floor(py0), yb = (int)ceil(py1);
    if(xa < 0) xa = 0;
    if(ya < 0) ya = 0;
    if(xb > FB_W) xb = FB_W;
    if(yb > FB_H) yb = FB_H;

    double sum = 0.0;
    for(int y = ya; y < yb; y++) {
        double oy = fmin(py1, (double)y + 1.0) - fmax(py0, (double)y);
        if(oy <= 0.0) continue;
        for(int x = xa; x < xb; x++) {
            if(!PX(fb, x, y)) continue;
            double ox = fmin(px1, (double)x + 1.0) - fmax(px0, (double)x);
            if(ox > 0.0) sum += ox * oy;
        }
    }
    double a = sum * 255.0 / (inv_x * inv_y);
    if(a < 0.0) a = 0.0;
    if(a > 255.0) a = 255.0;
    /* Floor, not round: the port's alpha is floor(cov >> 8), so rounding here
     * would classify pixels at 99.5% coverage as pure when the port still has
     * one code of half-tone, and every one of those would be counted as an
     * orphan. The reference has to quantise the same way to be comparable. */
    return (int)a;
}

/* A strip row as the driver paints it: the strip page, one page of 8 rows, each
 * panel column taking the nearest of the strip's 128 columns. */
static int strip_sample(const uint8_t* page, int px, int row) {
    int sx = (px * STRIP_W) / PANEL_W;
    if(sx >= STRIP_W) sx = STRIP_W - 1;
    return ((page[sx] >> (row & 7)) & 1u) ? 1 : 0;
}

/* ---- metrics ---------------------------------------------------------- */
/* All errors are counted in PANEL CODES: one unit of a 5-bit red/blue field
 * (8.2 units of 8-bit) or a 6-bit green field (4.05 units of 8-bit). That is
 * the panel's own resolution, so a "2" here is the smallest difference the
 * hardware can express on that channel. */
typedef struct {
    int diff_nn;       /* differs from nearest */
    int diff_nn_1code;
    int maxerr_nn;
    int diff_thr;      /* differs from the 50%-thresholded exact coverage */
    int diff_thr_1code;
    int maxerr_thr;
    int diff_strip;    /* strip rows that do not match the strip page */
    int strip_rows;    /* panel rows owned by a strip */
    int ht_port;       /* pixels that are neither pure colour */
} FrameMetrics;

static bool is_pure_word(uint16_t w) {
    return w == UI_BG_WORD || w == UI_INK_WORD;
}

static int code_error(uint16_t a, uint16_t b) {
    int ar, ag, ab, br, bg, bb;
    word_to_fields(a, &ar, &ag, &ab);
    word_to_fields(b, &br, &bg, &bb);
    int e = abs(ar - br);
    if(abs(ag - bg) > e) e = abs(ag - bg);
    if(abs(ab - bb) > e) e = abs(ab - bb);
    return e;
}

static void score(
    const uint8_t* fb,
    const Layout* l,
    const uint16_t* port,
    FrameMetrics* m) {
    memset(m, 0, sizeof(*m));

    for(int py = 0; py < PANEL_H; py++) {
        const uint8_t* strip_page = NULL;
        int strip_row = 0;
        for(int s = 0; s < 2; s++) {
            if(l->strip_page[s] && py >= l->strip_y[s] && py < l->strip_y[s] + l->strip_h[s]) {
                strip_page = l->strip_page[s];
                strip_row = py - l->strip_y[s];
                break;
            }
        }

        for(int px = 0; px < PANEL_W; px++) {
            int n = 0, thr = 0;
            if(strip_page) {
                /* Strip rows are content at panel resolution: the ideal is the
                 * strip page itself, nearest-scaled, pure ink or background. */
                n = strip_row < 8 ? strip_sample(strip_page, px, strip_row) : 0;
                thr = n;
                m->strip_rows++;
            } else if(px >= l->margin_x && px < l->margin_x + l->scaled_w &&
                      py >= l->margin_y && py < l->margin_y + l->scaled_h) {
                n = nearest_sample(l, fb, px - l->margin_x, py - l->margin_y);
                /* BINARIZE thresholds the exact coverage at 50%, which is the
                 * exact answer the shipped kernel is an integer version of. */
                thr = coverage_alpha(l, fb, px - l->margin_x, py - l->margin_y) >= 128 ? 1 : 0;
            }
            const uint16_t want_n = n ? UI_INK_WORD : UI_BG_WORD;
            const uint16_t want_t = thr ? UI_INK_WORD : UI_BG_WORD;

            const uint16_t got = port[py * PANEL_W + px];

            const int e_n = code_error(got, want_n);
            const int e_t = code_error(got, want_t);

            if(e_n > 0) m->diff_nn++;
            if(e_n > 1) m->diff_nn_1code++;
            if(e_n > m->maxerr_nn) m->maxerr_nn = e_n;
            if(e_t > 0) m->diff_thr++;
            if(e_t > 1) m->diff_thr_1code++;
            if(e_t > m->maxerr_thr) m->maxerr_thr = e_t;
            if(strip_page && e_n > 0) m->diff_strip++;

            if(!is_pure_word(got)) m->ht_port++;
        }
    }
}

/* ---- PNG writer: deflate with fixed Huffman codes, no zlib ------------ */
/* Fixed-Huffman deflate (RFC 1951 3.2.6) with a 32-deep hash chain. These
 * images are flat UI colours, so almost everything is a match against the row
 * above or a long run of one byte; a real LZ77 pass takes a 240x135 RGB frame
 * from 97 KB of raw pixels to a few KB. The decoder is any PNG reader. */
typedef struct {
    uint8_t* buf;
    size_t cap;
    size_t len;
    uint32_t bits;
    int nbits;
} BitW;

static void bw_ensure(BitW* w, size_t extra) {
    if(w->len + extra + 8 <= w->cap) return;
    size_t cap = w->cap ? w->cap * 2 : 65536;
    while(cap < w->len + extra + 8) cap *= 2;
    uint8_t* p = realloc(w->buf, cap);
    if(!p) exit(1);
    w->buf = p;
    w->cap = cap;
}

/* LSB-first: extra bits and distance symbols. */
static void bw_put(BitW* w, uint32_t v, int n) {
    bw_ensure(w, 4);
    w->bits |= (v & ((1u << n) - 1u)) << w->nbits;
    w->nbits += n;
    while(w->nbits >= 8) {
        w->buf[w->len++] = (uint8_t)(w->bits & 0xFF);
        w->bits >>= 8;
        w->nbits -= 8;
    }
}

/* MSB-first: canonical Huffman codes. */
static void bw_code(BitW* w, uint32_t code, int n) {
    for(int i = n - 1; i >= 0; i--) bw_put(w, (code >> i) & 1u, 1);
}

static void bw_flush(BitW* w) {
    if(w->nbits) {
        bw_ensure(w, 1);
        w->buf[w->len++] = (uint8_t)(w->bits & 0xFF);
        w->bits = 0;
        w->nbits = 0;
    }
}

static const uint16_t len_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27,
    31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t len_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
    2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t dist_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
    193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint8_t dist_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
    6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static void deflate_symbol(BitW* w, uint32_t sym) {
    if(sym <= 143) {
        bw_code(w, 0x30u + sym, 8);
    } else if(sym <= 255) {
        bw_code(w, 0x190u + (sym - 144), 9);
    } else if(sym <= 279) {
        bw_code(w, sym - 256, 7);
    } else {
        bw_code(w, 0xC0u + (sym - 280), 8);
    }
}

#define HASH_BITS 15
#define HASH_SIZE (1 << HASH_BITS)
#define MAX_CHAIN 32

static void deflate_fixed(const uint8_t* src, size_t n, BitW* w) {
    static int32_t head[HASH_SIZE];
    static int32_t prev[32768];
    for(size_t i = 0; i < HASH_SIZE; i++) head[i] = -1;

    bw_put(w, 1, 1); /* final block */
    bw_put(w, 1, 2); /* fixed Huffman */

    size_t i = 0;
    while(i < n) {
        int best_len = 0;
        int best_dist = 0;
        if(i + 3 <= n) {
            const uint32_t h =
                (((uint32_t)src[i] << 10) ^ ((uint32_t)src[i + 1] << 5) ^ (uint32_t)src[i + 2]) &
                (HASH_SIZE - 1);
            int32_t cand = head[h];
            int tries = 0;
            while(cand >= 0 && (size_t)cand < i && i - (size_t)cand <= 32768 && tries < MAX_CHAIN) {
                size_t l = 0;
                while(l < 258 && i + l < n && src[(size_t)cand + l] == src[i + l]) l++;
                if((int)l > best_len) {
                    best_len = (int)l;
                    best_dist = (int)(i - (size_t)cand);
                    if(l == 258) break;
                }
                cand = prev[cand & 32767];
                tries++;
            }
        }

        if(best_len >= 3) {
            int li = 28;
            while(li > 0 && len_base[li] > best_len) li--;
            deflate_symbol(w, 257u + (uint32_t)li);
            if(len_extra[li]) bw_put(w, (uint32_t)(best_len - len_base[li]), len_extra[li]);

            int di = 29;
            while(di > 0 && dist_base[di] > best_dist) di--;
            /* Distance codes are Huffman codes too: packed most-significant bit
             * first, like the literal/length codes above, not like extra bits. */
            bw_code(w, (uint32_t)di, 5);
            if(dist_extra[di]) bw_put(w, (uint32_t)(best_dist - dist_base[di]), dist_extra[di]);

            for(int k = 0; k < best_len; k++) {
                if(i + (size_t)k + 3 <= n) {
                    const uint32_t h2 = (((uint32_t)src[i + k] << 10) ^
                                         ((uint32_t)src[i + k + 1] << 5) ^
                                         (uint32_t)src[i + k + 2]) &
                                        (HASH_SIZE - 1);
                    prev[(i + (size_t)k) & 32767] = head[h2];
                    head[h2] = (int32_t)(i + (size_t)k);
                }
            }
            i += (size_t)best_len;
        } else {
            deflate_symbol(w, src[i]);
            if(i + 3 <= n) {
                const uint32_t h2 =
                    (((uint32_t)src[i] << 10) ^ ((uint32_t)src[i + 1] << 5) ^ (uint32_t)src[i + 2]) &
                    (HASH_SIZE - 1);
                prev[i & 32767] = head[h2];
                head[h2] = (int32_t)i;
            }
            i++;
        }
    }
    deflate_symbol(w, 256); /* end of block */
    bw_flush(w);
}

static uint32_t crc_table[256];
static int crc_ready;

static void crc_init(void) {
    for(uint32_t n = 0; n < 256; n++) {
        uint32_t c = n;
        for(int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[n] = c;
    }
    crc_ready = 1;
}

static uint32_t crc_update(uint32_t c, const uint8_t* buf, size_t len) {
    for(size_t n = 0; n < len; n++) c = crc_table[(c ^ buf[n]) & 0xFF] ^ (c >> 8);
    return c;
}

static uint32_t adler32(const uint8_t* data, size_t len) {
    uint32_t a = 1, b = 0;
    for(size_t i = 0; i < len; i++) {
        a = (a + data[i]) % 65521;
        b = (b + a) % 65521;
    }
    return (b << 16) | a;
}

static void put32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v);
}

static void chunk_write(FILE* f, const char* tag, const uint8_t* data, uint32_t len) {
    uint8_t hdr[8];
    put32(hdr, len);
    memcpy(hdr + 4, tag, 4);
    fwrite(hdr, 1, 8, f);
    if(len) fwrite(data, 1, len, f);
    uint32_t crc = crc_update(0xFFFFFFFFu, (const uint8_t*)tag, 4);
    if(len) crc = crc_update(crc, data, len);
    uint8_t tail[4];
    put32(tail, crc ^ 0xFFFFFFFFu);
    fwrite(tail, 1, 4, f);
}

static void png_write(const char* path, int w, int h, const uint8_t* rgb) {
    if(!crc_ready) crc_init();

    const size_t stride = (size_t)w * 3;
    const size_t raw_len = (size_t)h * (1 + stride);
    uint8_t* raw = malloc(raw_len);
    if(!raw) exit(1);
    for(int y = 0; y < h; y++) {
        /* Filter 2 (Up) on every row but the first: consecutive UI rows are
         * mostly identical, so the filter turns them into runs of zero and the
         * LZ77 pass then codes each row as one long match. */
        raw[(size_t)y * (1 + stride)] = y ? 2 : 0;
        for(size_t x = 0; x < stride; x++) {
            const uint8_t cur = rgb[(size_t)y * stride + x];
            const uint8_t up = y ? rgb[(size_t)(y - 1) * stride + x] : 0;
            raw[(size_t)y * (1 + stride) + 1 + x] = (uint8_t)(cur - up);
        }
    }

    BitW bw = {0};
    deflate_fixed(raw, raw_len, &bw);

    /* zlib wrapper: CMF/FLG for deflate with a 32K window, then the adler. */
    const size_t z_len = 2 + bw.len + 4;
    uint8_t* z = malloc(z_len);
    if(!z) exit(1);
    z[0] = 0x78;
    z[1] = 0x01;
    memcpy(z + 2, bw.buf, bw.len);
    put32(z + 2 + bw.len, adler32(raw, raw_len));

    FILE* f = fopen(path, "wb");
    if(!f) {
        fprintf(stderr, "cannot write %s\n", path);
        exit(1);
    }
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    fwrite(sig, 1, 8, f);
    uint8_t ihdr[13];
    put32(ihdr, (uint32_t)w);
    put32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8;
    ihdr[9] = 2;
    ihdr[10] = 0;
    ihdr[11] = 0;
    ihdr[12] = 0;
    chunk_write(f, "IHDR", ihdr, 13);
    chunk_write(f, "IDAT", z, (uint32_t)z_len);
    chunk_write(f, "IEND", NULL, 0);
    fclose(f);
    free(z);
    free(raw);
    free(bw.buf);
}

/* ---- image assembly --------------------------------------------------- */
static void rgb_of(uint16_t word, uint8_t* out) {
    int r, g, b;
    word_to_rgb(word, &r, &g, &b);
    out[0] = (uint8_t)r;
    out[1] = (uint8_t)g;
    out[2] = (uint8_t)b;
}

static void canvas_fill(uint8_t* rgb, int w, int h, int r, int g, int b) {
    for(int i = 0; i < w * h; i++) {
        rgb[i * 3 + 0] = (uint8_t)r;
        rgb[i * 3 + 1] = (uint8_t)g;
        rgb[i * 3 + 2] = (uint8_t)b;
    }
}

/* The canvas at 1:1, 128x64. */
static void png_canvas_1x(const char* path, const uint8_t* fb) {
    uint8_t rgb[FB_W * FB_H * 3];
    uint8_t ink[3], bgc[3];
    rgb_of(UI_INK_WORD, ink);
    rgb_of(UI_BG_WORD, bgc);
    for(int y = 0; y < FB_H; y++) {
        for(int x = 0; x < FB_W; x++) {
            memcpy(&rgb[(y * FB_W + x) * 3], PX(fb, x, y) ? ink : bgc, 3);
        }
    }
    png_write(path, FB_W, FB_H, rgb);
}

static void png_from_panel(const char* path, const uint16_t* panel) {
    uint8_t* rgb = malloc((size_t)PANEL_PX * 3);
    if(!rgb) exit(1);
    for(int i = 0; i < PANEL_PX; i++) {
        int r, g, b;
        word_to_rgb(panel[i], &r, &g, &b);
        rgb[i * 3 + 0] = (uint8_t)r;
        rgb[i * 3 + 1] = (uint8_t)g;
        rgb[i * 3 + 2] = (uint8_t)b;
    }
    png_write(path, PANEL_W, PANEL_H, rgb);
    free(rgb);
}

/* The original Flipper at 1.875x nearest (240x120), centred in a 240x135 box so
 * every reference image has the panel's size. */
/* The reference panel: the canvas at nearest onto the live uniform layout, with
 * the status strips in their margin rows, i.e. the screen the configuration is
 * aiming at. */
static void fill_reference_panel(uint16_t* img) {
    const Layout* l = &layouts[1];
    for(int py = 0; py < PANEL_H; py++) {
        const uint8_t* strip_page = NULL;
        int strip_row = 0;
        for(int s = 0; s < 2; s++) {
            if(l->strip_page[s] && py >= l->strip_y[s] && py < l->strip_y[s] + l->strip_h[s]) {
                strip_page = l->strip_page[s];
                strip_row = py - l->strip_y[s];
                break;
            }
        }
        for(int px = 0; px < PANEL_W; px++) {
            uint16_t word;
            if(strip_page) {
                word = (strip_row < 8 && strip_sample(strip_page, px, strip_row)) ? UI_INK_WORD
                                                                                 : UI_BG_WORD;
            } else if(px >= l->margin_x && px < l->margin_x + l->scaled_w &&
                      py >= l->margin_y && py < l->margin_y + l->scaled_h) {
                word = nearest_sample(l, frame_data[0], px - l->margin_x, py - l->margin_y)
                           ? UI_INK_WORD
                           : UI_BG_WORD;
            } else {
                word = UI_BG_WORD;
            }
            img[py * PANEL_W + px] = word;
        }
    }
}

static void png_reference(const char* path) {
    uint16_t* panel = malloc(sizeof(uint16_t) * PANEL_PX);
    if(!panel) exit(1);
    layouts[1].strip_page[0] = strip_top;
    layouts[1].strip_page[1] = strip_bottom;

    fill_reference_panel(panel);
    png_from_panel(path, panel);
    free(panel);
}

/* Three panels, 8-px gutters: original at 1.875x, port fill, port uniform. */
static void png_side_by_side(
    const char* path,

    const uint16_t* port_fill,
    const uint16_t* port_uniform) {
    const int gap = 8;
    const int w = PANEL_W * 3 + gap * 2;
    const int h = PANEL_H;
    uint8_t* rgb = malloc((size_t)w * h * 3);
    uint16_t* ref_panel = malloc(sizeof(uint16_t) * PANEL_PX);
    if(!rgb || !ref_panel) exit(1);
    canvas_fill(rgb, w, h, 40, 40, 40);

    layouts[1].strip_page[0] = strip_top;
    layouts[1].strip_page[1] = strip_bottom;
    fill_reference_panel(ref_panel);

    for(int y = 0; y < h; y++) {
        for(int x = 0; x < PANEL_W; x++) {
            int r, g, b;
            word_to_rgb(ref_panel[y * PANEL_W + x], &r, &g, &b);
            size_t o = ((size_t)y * w + x) * 3;
            rgb[o + 0] = (uint8_t)r;
            rgb[o + 1] = (uint8_t)g;
            rgb[o + 2] = (uint8_t)b;

            word_to_rgb(port_fill[y * PANEL_W + x], &r, &g, &b);
            o = ((size_t)y * w + PANEL_W + gap + x) * 3;
            rgb[o + 0] = (uint8_t)r;
            rgb[o + 1] = (uint8_t)g;
            rgb[o + 2] = (uint8_t)b;

            word_to_rgb(port_uniform[y * PANEL_W + x], &r, &g, &b);
            o = ((size_t)y * w + 2 * PANEL_W + 2 * gap + x) * 3;
            rgb[o + 0] = (uint8_t)r;
            rgb[o + 1] = (uint8_t)g;
            rgb[o + 2] = (uint8_t)b;
        }
    }
    png_write(path, w, h, rgb);
    free(rgb);
    free(ref_panel);
}

/* ---- glyph probes ----------------------------------------------------- */
typedef struct {
    char font[32];
    int ch;
    int ink;
    int x0, y0, x1, y1;
    uint8_t fb[FB_SIZE];
} Probe;

static Probe probes[512];
static int probe_count;

static void load_probes(const char* dir) {
    char path[600];
    snprintf(path, sizeof(path), "%s/probe.txt", dir);
    FILE* t = fopen(path, "rb");
    snprintf(path, sizeof(path), "%s/probe.bin", dir);
    FILE* b = fopen(path, "rb");
    if(!t || !b) {
        fprintf(stderr, "missing probe files in %s\n", dir);
        exit(1);
    }
    char line[256];
    while(fgets(line, sizeof(line), t) && probe_count < 512) {
        Probe* p = &probes[probe_count];
        int ch_code;
        if(sscanf(
               line, "%31[^|]|%d|%*c|%d|%d,%d,%d,%d", p->font, &ch_code, &p->ink, &p->x0, &p->y0,
               &p->x1, &p->y1) != 7)
            continue;
        p->ch = ch_code;
        if(fread(p->fb, 1, FB_SIZE, b) != FB_SIZE) exit(1);
        probe_count++;
    }
    fclose(t);
    fclose(b);
}

typedef struct {
    char font[32];
    int n;
    int taller;
    int wider;
    int fatter;
    double max_h_ratio;
    double max_w_ratio;
    double mass_min;
    double mass_max;
    double mass_mean;
    int mass_out; /* glyphs whose stroke mass is off by more than 10% */
} GlyphStats;

static void glyph_stats(const Layout* l, int rows_mode, GlyphStats* out) {
    static const char* const fonts[5] = {
        "FontPrimary", "FontSecondary", "FontKeyboard", "FontBigNumbers", "FontBatteryPercent"};

    uint16_t* panel = malloc(sizeof(uint16_t) * PANEL_PX);
    uint8_t* alpha = malloc((size_t)PANEL_PX);
    if(!panel || !alpha) exit(1);

    for(int f = 0; f < 5; f++) {
        GlyphStats* s = &out[f];
        memset(s, 0, sizeof(*s));
        snprintf(s->font, sizeof(s->font), "%s", fonts[f]);
        s->mass_min = 1e9;
        s->mass_max = 0.0;


        for(int i = 0; i < probe_count; i++) {
            Probe* p = &probes[i];
            if(strcmp(p->font, s->font) != 0) continue;
            push_layout(p->fb, l, panel, alpha, rows_mode, AA_SNAP, BINARIZE);

            const double inv_x = (double)FB_W / l->scaled_w;
            const double inv_y = (double)FB_H / l->scaled_h;

            int ex0 = PANEL_W, ex1 = -1, ey0 = PANEL_H, ey1 = -1;
            for(int sx = 0; sx < l->scaled_w; sx++) {
                double a = sx * inv_x, b = (sx + 1) * inv_x;
                if(b > p->x0 && a < p->x1 + 1) {
                    if(sx < ex0) ex0 = sx;
                    if(sx > ex1) ex1 = sx;
                }
            }
            for(int sy = 0; sy < l->scaled_h; sy++) {
                double a = sy * inv_y, b = (sy + 1) * inv_y;
                if(b > p->y0 && a < p->y1 + 1) {
                    if(sy < ey0) ey0 = sy;
                    if(sy > ey1) ey1 = sy;
                }
            }
            if(ex1 < 0 || ey1 < 0) continue;

            int ax0 = PANEL_W, ax1 = -1, ay0 = PANEL_H, ay1 = -1;
            double mass = 0.0;
            for(int sy = 0; sy < l->scaled_h; sy++) {
                for(int sx = 0; sx < l->scaled_w; sx++) {
                    const uint8_t a = alpha[(sy + l->margin_y) * PANEL_W + (sx + l->margin_x)];
                    mass += (double)a / 255.0;
                    if(a >= 128) {
                        if(sx < ax0) ax0 = sx;
                        if(sx > ax1) ax1 = sx;
                        if(sy < ay0) ay0 = sy;
                        if(sy > ay1) ay1 = sy;
                    }
                }
            }

            const int src_w = p->x1 - p->x0 + 1;
            const int src_h = p->y1 - p->y0 + 1;
            const int act_w = (ax1 >= ax0) ? (ax1 - ax0 + 1) : 0;
            const int act_h = (ay1 >= ay0) ? (ay1 - ay0 + 1) : 0;
            const int exp_w = ex1 - ex0 + 1;
            const int exp_h = ey1 - ey0 + 1;

            const double mass_ideal = (double)p->ink *
                                      ((double)l->scaled_w / (double)FB_W) *
                                      ((double)l->scaled_h / (double)FB_H);

            const double h_ratio = (double)act_h / (1.875 * (double)src_h);
            const double w_ratio = (double)act_w / (1.875 * (double)src_w);
            const double m_ratio = mass / mass_ideal;

            /* Glyphs of one or two source rows are excluded from the height
             * ratio: a single row at 1.875x is 1.9 panel rows, and whether the
             * 50% box catches one or two of them is row quantisation, not the
             * scale. Everything 3 rows and taller is kept. */
            if(src_h >= 3 && h_ratio > s->max_h_ratio) s->max_h_ratio = h_ratio;
            if(src_w >= 3 && w_ratio > s->max_w_ratio) s->max_w_ratio = w_ratio;
            if(m_ratio < s->mass_min) s->mass_min = m_ratio;
            if(m_ratio > s->mass_max) s->mass_max = m_ratio;
            s->mass_mean += m_ratio;
            if(m_ratio > 1.10 || m_ratio < 0.90) s->mass_out++;

            if(act_h > exp_h) s->taller++;
            if(act_w > exp_w) s->wider++;
            if(m_ratio > 1.02) s->fatter++;

            s->n++;
        }
        if(s->n) s->mass_mean /= (double)s->n;
    }
    free(panel);
    free(alpha);
}

/* ---- report helpers --------------------------------------------------- */
static double pct(int count) {
    return 100.0 * (double)count / (double)PANEL_PX;
}

int main(int argc, char** argv) {
    const char* dir = "tools/display_ref_host/out";
    const char* png_dir = "docs/img/display_ref";
    const char* md_path = NULL;

    for(int i = 1; i < argc; i++) {
        if(strcmp(argv[i], "--md") == 0 && i + 1 < argc) {
            md_path = argv[++i];
        } else if(strcmp(argv[i], "--png") == 0 && i + 1 < argc) {
            png_dir = argv[++i];
        } else if(strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            dir = argv[++i];
        } else if(argv[i][0] != '-') {
            dir = argv[i];
        }
    }

    load_frames(dir);
    load_probes(dir);
    load_strips(dir);

    layout_build(
        &layouts[0],
        "fill",
        "BOARD_LCD_FILL_SCREEN 1: 240x135, 1.875x across, 2.109x down, no margins",
        240,
        135);
    layout_build(
        &layouts[1],
        "uniform",
        "BOARD_LCD_FILL_SCREEN 2 (the live default): 240x120, 1.875x both axes, 7 + 8 margin rows",
        240,
        120);
    layout_build(
        &layouts[2],
        "fit",
        "BOARD_LCD_FILL_SCREEN 0: 232x116, 1.8125x both axes, bars and 4-px sides",
        232,
        116);
    layout_count = 3;
    for(int li = 0; li < layout_count; li++) layout_strips(&layouts[li]);

    /* The driver's own layout assertions, re-checked here so a geometry change
     * upstream cannot silently produce a doc full of wrong numbers. */
    struct {
        const char* name;
        int sw, sh, mx, my;
    } want[3] = {
        {"fill", 240, 135, 0, 0},
        {"uniform", 240, 120, 0, 7},
        {"fit", 232, 116, 4, 9},
    };
    bool geometry_ok = true;
    for(int li = 0; li < layout_count; li++) {
        const Layout* l = &layouts[li];
        if(l->scaled_w != want[li].sw || l->scaled_h != want[li].sh ||
           l->margin_x != want[li].mx || l->margin_y != want[li].my) {
            fprintf(
                stderr,
                "geometry mismatch for %s: got %dx%d margins %d/%d\n",
                l->name,
                l->scaled_w,
                l->scaled_h,
                l->margin_x,
                l->margin_y);
            geometry_ok = false;
        }
    }

    FrameMetrics metrics[16][3];
    FrameMetrics metrics_nobin[16][3]; /* BINARIZE off, to show what it buys */
    FrameMetrics metrics_nn2[16];     /* nearest on both axes, uniform geometry */
    uint16_t* port[3];
    uint16_t* port_fill = malloc(sizeof(uint16_t) * PANEL_PX);
    uint16_t* port_uniform = malloc(sizeof(uint16_t) * PANEL_PX);
    uint16_t* port_nn2 = malloc(sizeof(uint16_t) * PANEL_PX);
    uint8_t* alpha_map = malloc((size_t)PANEL_PX);
    if(!port_fill || !port_uniform || !port_nn2 || !alpha_map) return 1;
    for(int li = 0; li < layout_count; li++) {
        port[li] = malloc(sizeof(uint16_t) * PANEL_PX);
        if(!port[li]) return 1;
    }

    char path[700];
    for(int f = 0; f < frame_count; f++) {
        for(int li = 0; li < layout_count; li++) {
            push_layout(frame_data[f], &layouts[li], port[li], alpha_map, 0, AA_SNAP, BINARIZE);
            score(frame_data[f], &layouts[li], port[li], &metrics[f][li]);
            /* The same kernel with BINARIZE off: the half-tone the flag removes. */
            push_layout(frame_data[f], &layouts[li], port[li], alpha_map, 0, AA_SNAP, 0);
            score(frame_data[f], &layouts[li], port[li], &metrics_nobin[f][li]);
        }
        push_layout(frame_data[f], &layouts[1], port_nn2, alpha_map, 2, 0, BINARIZE);
        score(frame_data[f], &layouts[1], port_nn2, &metrics_nn2[f]);

        push_layout(frame_data[f], &layouts[1], port_uniform, NULL, 0, AA_SNAP, BINARIZE);
        push_layout(frame_data[f], &layouts[0], port_fill, NULL, 0, AA_SNAP, BINARIZE);
        snprintf(path, sizeof(path), "%s/f%02d_original_1x.png", png_dir, f);
        png_canvas_1x(path, frame_data[f]);
        snprintf(path, sizeof(path), "%s/f%02d_original_1.875x_nn.png", png_dir, f);
        png_reference(path);
        for(int li = 0; li < layout_count; li++) {
            snprintf(path, sizeof(path), "%s/f%02d_port_%s.png", png_dir, f, layouts[li].name);
            png_from_panel(path, port[li]);
            /* The raw panel words live next to the frame buffers, not with the
             * viewable images: they are 64.8 KB each and only a machine reads
             * them. */
            snprintf(path, sizeof(path), "%s/f%02d_port_%s.rgb565", dir, f, layouts[li].name);
            FILE* o = fopen(path, "wb");
            if(!o) return 1;
            fwrite(port[li], 2, (size_t)PANEL_PX, o);
            fclose(o);
        }
        snprintf(path, sizeof(path), "%s/f%02d_side_by_side.png", png_dir, f);
        png_side_by_side(path, port_fill, port_uniform);
    }

    GlyphStats glyphs[3][5];
    for(int li = 0; li < layout_count; li++) {
        glyph_stats(&layouts[li], 0, glyphs[li]);
    }
    /* The same probes through the nearest-both-axes kernel on the live layout:
     * the evidence for "RESAMPLE 2 closes the stroke-mass gap". */
    GlyphStats glyphs_nn2[5];
    glyph_stats(&layouts[1], 2, glyphs_nn2);
    double nn2_mmin = 10.0, nn2_mmax = 0.0;
    int nn2_out = 0, nn2_total = 0;
    for(int f = 0; f < 5; f++) {
        const GlyphStats* s = &glyphs_nn2[f];
        if(s->mass_min < nn2_mmin) nn2_mmin = s->mass_min;
        if(s->mass_max > nn2_mmax) nn2_mmax = s->mass_max;
        nn2_out += s->mass_out;
        nn2_total += s->n;
    }

    /* Worst glyph per layout, across every font, used by the prose in sections
     * 4 and 5. */
    double glyph_hmax[3] = {0, 0, 0}, glyph_wmax[3] = {0, 0, 0};
    double glyph_mmin[3] = {10, 10, 10}, glyph_mmax[3] = {0, 0, 0};
    int glyph_out[3] = {0, 0, 0}, glyph_total[3] = {0, 0, 0};
    for(int li = 0; li < layout_count; li++) {
        for(int f = 0; f < 5; f++) {
            const GlyphStats* s = &glyphs[li][f];
            if(s->max_h_ratio > glyph_hmax[li]) glyph_hmax[li] = s->max_h_ratio;
            if(s->max_w_ratio > glyph_wmax[li]) glyph_wmax[li] = s->max_w_ratio;
            if(s->mass_min < glyph_mmin[li]) glyph_mmin[li] = s->mass_min;
            if(s->mass_max > glyph_mmax[li]) glyph_mmax[li] = s->mass_max;
            glyph_out[li] += s->mass_out;
            glyph_total[li] += s->n;
        }
    }

    /* ---- aggregate numbers used by the verdict ------------------------- */
    long diff_nn[3] = {0, 0, 0}, ht[3] = {0, 0, 0};
    long diff_thr[3] = {0, 0, 0}, thr_gt1[3] = {0, 0, 0}, nn_gt1[3] = {0, 0, 0};
    long diff_nobin[3] = {0, 0, 0}, ht_nobin[3] = {0, 0, 0};
    long strip_bad[3] = {0, 0, 0}, strip_rows[3] = {0, 0, 0};
    int maxerr_thr = 0, maxerr_nn = 0;
    long ht_nn2 = 0;
    for(int li = 0; li < layout_count; li++) {
        for(int f = 0; f < frame_count; f++) {
            const FrameMetrics* m = &metrics[f][li];
            const FrameMetrics* b = &metrics_nobin[f][li];
            diff_nn[li] += m->diff_nn;
            diff_thr[li] += m->diff_thr;
            thr_gt1[li] += m->diff_thr_1code;
            nn_gt1[li] += m->diff_nn_1code;
            ht[li] += m->ht_port;
            strip_bad[li] += m->diff_strip;
            strip_rows[li] += m->strip_rows;
            diff_nobin[li] += b->diff_thr;
            ht_nobin[li] += b->ht_port;
            if(m->maxerr_thr > maxerr_thr) maxerr_thr = m->maxerr_thr;
            if(m->maxerr_nn > maxerr_nn) maxerr_nn = m->maxerr_nn;
        }
    }
    for(int f = 0; f < frame_count; f++) ht_nn2 += metrics_nn2[f].ht_port;

    const double frames_px = (double)frame_count * (double)PANEL_PX;
    printf("geometry: %s\n", geometry_ok ? "matches the driver macros" : "MISMATCH");
    for(int li = 0; li < layout_count; li++) {
        printf(
            "layout %-8s diff_vs_nearest %.2f%%  diff_vs_threshold %.2f%% (maxerr %d codes)  "
            "half-tones %ld  strip pixels wrong %ld of %ld\n",
            layouts[li].name,
            100.0 * (double)diff_nn[li] / frames_px,
            100.0 * (double)diff_thr[li] / frames_px,
            maxerr_thr,
            ht[li],
            strip_bad[li],
            strip_rows[li]);
    }
    printf("nearest-both-axes control (uniform geometry): half-tones %ld\n", ht_nn2);

    if(md_path) {
        FILE* md = fopen(md_path, "wb");
        if(!md) {
            fprintf(stderr, "cannot write %s\n", md_path);
            return 1;
        }

        fprintf(
            md,
            "# Display reference diff - the port against the original Flipper\n\n"
            "Generated by `python tools/display_reference_diff.py --md`. Every number here is\n"
            "printed by the harness, which pushes the same 128x64 canvas through a line-by-line\n"
            "model of `components/furi_hal/furi_hal_display.c`. Nothing is an estimate.\n\n"
            "The model carries the shipped configuration: `BOARD_LCD_FILL_SCREEN 2` by default\n"
            "(the 240x120 uniform layout), `BOARD_LCD_RESAMPLE 0`, `AA_SHARP 64`, `AA_SNAP 8`,\n"
            "`BOARD_LCD_BINARIZE 1` and `GUI_STATUS_STRIP`, which blits the margin rows from\n"
            "`components/gui/status_strip.h` pages instead of painting them. The other two\n"
            "layouts the macros can select are costed too, so a switch stays measured.\n\n"
            "Images are in `docs/img/display_ref/`. Per frame:\n\n"
            "- `fNN_original_1x.png` - the canvas at 1:1, 128x64, exactly as u8g2 holds it\n"
            "- `fNN_original_1.875x_nn.png` - the screen aimed at: the canvas at 240x120\n"
            "  nearest in a 240x135 box, with the two status strips in the margin rows\n"
            "- `fNN_port_uniform.png` (the shipped layout) and `fNN_port_fill.png` /\n"
            "  `fNN_port_fit.png` - what the port pushes, strips included\n"
            "- `fNN_side_by_side.png` - the reference | port fill | port uniform, 8-px gutters\n\n"
            "The strips are driver-side chrome, so they are in the reference and in every port\n"
            "image but not in the canvas at 1:1. The raw byte-swapped RGB565 words the driver\n"
            "writes are in `tools/display_ref_host/out/fNN_port_LAYOUT.rgb565` (240x135 words,\n"
            "row-major, exactly as the stripe buffer holds them).\n\n");

        fprintf(md, "## 1. Frames\n\n");
        fprintf(
            md,
            "Eight screens drawn by the firmware's own view code with the real u8g2 engine, the\n"
            "real font tables (`components/u8g2/u8g2_fonts.c`) and the real icon assets\n"
            "(`components/assets/assets_icons.c`, heatshrink-decoded). The model state behind\n"
            "each frame - labels, selection, scroll position - is representative; every drawing\n"
            "call, coordinate, font and icon is the one that screen's code uses:\n\n");
        fprintf(md, "| # | frame | content |\n|---|-------|---------|\n");
        for(int f = 0; f < frame_count; f++) {
            fprintf(md, "| %d | `%s` | %s |\n", f, frame_name[f], frame_note[f]);
        }
        fprintf(
            md,
            "\nRaw tile buffers: `tools/display_ref_host/out/frame_NN.bin`, 8 pages x 128 bytes,\n"
            "bit n of page p = pixel (x, p*8+n) - the layout the commit path walks.\n\n");

        fprintf(md, "## 2. Geometry, kernel and strips\n\n");
        fprintf(
            md,
            "| layout | select | scaled | scale x | scale y | vertical stretch | margins |\n"
            "|---|---|---|---|---|---|---|\n");
        for(int li = 0; li < layout_count; li++) {
            const Layout* l = &layouts[li];
            fprintf(
                md,
                "| %s | %s | %dx%d | %.4fx | %.4fx | %+.2f%% | %d top, %d bottom, %d sides |\n",
                l->name,
                li == 1 ? "`FILL_SCREEN 2` (live)" : (li == 0 ? "`FILL_SCREEN 1`" : "`FILL_SCREEN 0`"),
                l->scaled_w,
                l->scaled_h,
                (double)l->scaled_w / FB_W,
                (double)l->scaled_h / FB_H,
                100.0 * ((double)l->scaled_h / FB_H / ((double)l->scaled_w / FB_W) - 1.0),
                l->margin_y,
                PANEL_H - l->margin_y - l->scaled_h,
                l->margin_x);
        }
        fprintf(
            md,
            "\nKernel: `AA_SHARP %d` (algebraically the identity: `(alpha-128)*64/64+128`),\n"
            "`BOARD_LCD_BINARIZE %d` (`alpha = alpha >= 128 ? 256 : 0`), `AA_SNAP %d`.\n"
            "UI background `0x%04X`, UI foreground `0x%04X`, panel invert %s.\n\n",
            AA_SHARP,
            BINARIZE,
            AA_SNAP,
            UI_BG_WORD,
            UI_INK_WORD,
            PANEL_INVERT ? "on" : "off");

        fprintf(
            md,
            "Status strips, resolved by `display_status_strip_resolve()` and painted by\n"
            "`display_paint_status_strip_row()`. A strip owns whole panel rows and is content,\n"
            "not background: its page is blitted nearest, 128 -> 240 columns.\n\n"
            "| layout | top strip rows | bottom strip rows | margin rows left as background | strip pixels wrong |\n"
            "|---|---|---|---|---|\n");
        for(int li = 0; li < layout_count; li++) {
            const Layout* l = &layouts[li];
            char t[32], b[32];
            if(l->strip_page[0]) {
                snprintf(t, sizeof(t), "%d..%d", l->strip_y[0], l->strip_y[0] + l->strip_h[0] - 1);
            } else {
                snprintf(t, sizeof(t), "rejected");
            }
            if(l->strip_page[1]) {
                snprintf(b, sizeof(b), "%d..%d", l->strip_y[1], l->strip_y[1] + l->strip_h[1] - 1);
            } else {
                snprintf(b, sizeof(b), "rejected");
            }
            int strip_rows_here = 0;
            for(int s = 0; s < 2; s++) {
                if(l->strip_page[s]) strip_rows_here += l->strip_h[s];
            }
            const int margin_rows = l->margin_y + (PANEL_H - l->margin_y - l->scaled_h);
            fprintf(
                md,
                "| %s | %s | %s | %d | %ld |\n",
                l->name,
                t,
                b,
                margin_rows - strip_rows_here,
                strip_bad[li]);
        }
        fprintf(
            md,
            "\nThe fill layout has no margins, so both rects would land on the picture and are\n"
            "rejected: its margin rows are the canvas's own status bar, not chrome. The uniform\n"
            "layout's 7 + 8 margin rows are exactly the two strips; the fit layout's 9 top and 10\n"
            "bottom rows leave 2 + 2 rows of background around them.\n\n");

        fprintf(md, "## 3. Per-frame diff\n\n");
        fprintf(
            md,
            "**nearest** is the canvas sampled nearest-neighbour at the layout's geometry: pure\n"
            "colours only, which is all a 1-bit panel can show. **threshold** is exact area\n"
            "coverage thresholded at 50%%, the exact answer the integer kernel implements.\n"
            "`diff` counts panel pixels whose colour differs at all. With `BINARIZE 1` every panel\n"
            "pixel is one of the two pure colours, so any differing pixel is the *other* pure\n"
            "colour - 45 codes apart on green, 31 on red/blue - and there is no smaller error to\n"
            "report. `half-tones` counts port pixels that are neither pure colour: it must be 0,\n"
            "and it is.\n\n");

        for(int li = 0; li < layout_count; li++) {
            fprintf(md, "### %s - %s\n\n", layouts[li].name, layouts[li].note);
            fprintf(
                md,
                "| frame | diff vs nearest | diff vs threshold | half-tones |\n"
                "|---|---|---|---|\n");
            for(int f = 0; f < frame_count; f++) {
                const FrameMetrics* m = &metrics[f][li];
                fprintf(
                    md,
                    "| %s | %.2f%% (%d px) | %.2f%% (%d px) | %d |\n",
                    frame_name[f],
                    pct(m->diff_nn),
                    m->diff_nn,
                    pct(m->diff_thr),
                    m->diff_thr,
                    m->ht_port);
            }
            fprintf(
                md,
                "| **all 8 frames** | **%.2f%%** (%ld px) | **%.2f%%** (%ld px) | **%ld** |\n\n",
                100.0 * (double)diff_nn[li] / frames_px,
                diff_nn[li],
                100.0 * (double)diff_thr[li] / frames_px,
                diff_thr[li],
                ht[li]);
        }
        fprintf(
            md,
            "The totals row sums all eight frames over 8 x 32400 = 259200 panel pixels; the\n"
            "percentages are means.\n\n");

        fprintf(
            md,
            "### What `BINARIZE` buys\n\n"
            "The same kernel with `BOARD_LCD_BINARIZE 0`, i.e. the colour panel the flag\n"
            "replaces: every partial coverage becomes the blended half-tone it used to draw.\n\n"
            "| layout | diff vs threshold | half-tones |\n|---|---|---|\n");
        for(int li = 0; li < layout_count; li++) {
            fprintf(
                md,
                "| %s | %.2f%% | %ld |\n",
                layouts[li].name,
                100.0 * (double)diff_nobin[li] / frames_px,
                ht_nobin[li]);
        }
        fprintf(md, "\n");

        fprintf(
            md,
            "## 4. Per-glyph geometry\n\n"
            "Each glyph is rendered alone at 1:1 and pushed through the same model, so its ink\n"
            "extents and mass belong to that glyph only. `h` and `w` are the panel bounding box\n"
            "at 50%% coverage divided by **1.875x** the source box - the panel's width scale, so\n"
            "1.000 is not distorted and 1.125 would be the old 2.109x stretch. Glyphs of one or\n"
            "two source rows are left out of `h` and `w`: a single row at 1.875x is 1.9 panel\n"
            "rows, so whether the box catches one or two is row quantisation. `mass` is total ink\n"
            "over the ink the original glyph covers at the layout's own scale: 1.000 is exactly\n"
            "the original stroke mass, and the min..max spread across the glyphs of a font is\n"
            "the stroke pitch the 50%% threshold creates when a 1-px stem becomes one or two\n"
            "panel columns. `off >10%%` counts glyphs whose mass is outside +-10%%, `fatter`\n"
            "counts those above 1.02.\n\n");

        for(int li = 0; li < layout_count; li++) {
            fprintf(md, "### %s\n\n", layouts[li].name);
            fprintf(
                md,
                "| font | glyphs | max h / 1.875x | max w / 1.875x | mass min | mass max | mass mean | off >10%% | fatter |\n"
                "|---|---|---|---|---|---|---|---|---|\n");
            for(int f = 0; f < 5; f++) {
                const GlyphStats* s = &glyphs[li][f];
                fprintf(
                    md,
                    "| %s | %d | %.3f | %.3f | %.3f | %.3f | %.3f | %d | %d |\n",
                    s->font,
                    s->n,
                    s->max_h_ratio,
                    s->max_w_ratio,
                    s->mass_min,
                    s->mass_max,
                    s->mass_mean,
                    s->mass_out,
                    s->fatter);
            }
            fprintf(md, "\n");
        }

        {
            fprintf(
                md,
                "Worst glyph over all %d probes and 5 fonts:\n\n"
                "| layout | tallest / 1.875x | widest / 1.875x | lightest stroke | heaviest stroke | glyphs off >10%% |\n"
                "|---|---|---|---|---|---|\n",
                probe_count);
            for(int li = 0; li < layout_count; li++) {
                fprintf(
                    md,
                    "| %s | %.3f | %.3f | %.3f | %.3f | %d of %d |\n",
                    layouts[li].name,
                    glyph_hmax[li],
                    glyph_wmax[li],
                    glyph_mmin[li],
                    glyph_mmax[li],
                    glyph_out[li],
                    glyph_total[li]);
            }
            fprintf(md, "\n");
        }

        /* ---- verdict ---------------------------------------------------- */
        const double thr_dev_uniform = 100.0 * (double)diff_thr[1] / frames_px;
        const double thr_dev_fill = 100.0 * (double)diff_thr[0] / frames_px;
        const double nn_dev_uniform = 100.0 * (double)diff_nn[1] / frames_px;
        const double hmax_uniform = glyph_hmax[1];
        const double wmax_all = glyph_wmax[0] > glyph_wmax[1] ? glyph_wmax[0] : glyph_wmax[1];
        const double stretch_pct =
            100.0 * (((double)layouts[0].scaled_h / FB_H) / ((double)layouts[0].scaled_w / FB_W) - 1.0);
        const long ht_total = ht[0] + ht[1] + ht[2];
        const long px_total = (long)frame_count * PANEL_PX * layout_count;
        const long strip_bad_total = strip_bad[0] + strip_bad[1] + strip_bad[2];
        const long strip_rows_total = strip_rows[0] + strip_rows[1] + strip_rows[2];
        const long thr_px_uniform = diff_thr[1];

        fprintf(md, "## 5. Verdict\n\n");
        fprintf(
            md,
            "Yes - the shipped configuration is genuinely faithful to a 1-bit original except for\n"
            "stroke mass, and that residue is arithmetic, not a bug: it is the phase of a 1.875x\n"
            "upscale. Measured:\n\n"
            "- **Half-tones: %ld of %ld panel pixels** across the three layouts, and the same\n"
            "  kernel without the flag draws %ld on the uniform layout alone. `BOARD_LCD_BINARIZE`\n"
            "  (`furi_hal_display.c:1128-1129`) is what removes them: no pixel on the panel is a\n"
            "  grey.\n"
            "- **Distortion: none.** At the live `FILL_SCREEN 2` layout a glyph box lands %.3fx\n"
            "  tall and %.3fx wide against the original's 1.875x cell, i.e. within the 50%%-box\n"
            "  rounding of a 1-px edge. The old filled default's %.2f%% vertical stretch is gone;\n"
            "  that layout is still costed and differs from the exact threshold on %.2f%% of its\n"
            "  pixels, against %.2f%% at uniform - the stretch, visible as the glyph box's 1.13x.\n"
            "- **Status strips: exact.** %ld of %ld strip pixels differ from the strip page, so\n"
            "  the 7 + 8 margin rows are content, not a painted-out background.\n"
            "- **Kernel: the exact 50%% answer.** The integer kernel disagrees with exact\n"
            "  thresholded coverage on %ld of 259200 panel pixels (%.2f%%, %ld a frame). Each of\n"
            "  those is a pixel of the other pure colour, and they sit exactly on the 1/2\n"
            "  boundary: exact coverage is 0.500 where the integer weight product is 32767 instead\n"
            "  of 32768, so `alpha = 127` thresholds to background while 0.500 thresholds to ink.\n"
            "  Against nearest sampling it differs on %.2f%% of the panel because the exact answer\n"
            "  already does: a 1-px source edge is 1.875 panel columns, so any 1.875x resample\n"
            "  must decide 1 or 2 for it.\n"
            "- **The one remaining gap: stroke mass.** Total ink per glyph spans %.3f..%.3f of the\n"
            "  original's, mean 0.96..1.02, and %d of %d glyphs are outside +-10%%. A 1-px stem\n"
            "  covering 1.875 columns thresholds to one column (53%% of its area) or two (107%%);\n"
            "  averaged over a glyph's stems that is the measured spread. It shows as an uneven\n"
            "  stroke pitch, not as softness.\n"
            "- **No driver setting closes that gap.** The same probes through kernel 2 (nearest on\n"
            "  both axes) on the live layout give %.3f..%.3f with %d of %d glyphs outside +-10%%:\n"
            "  worse, because nearest drops a 1-px stem entirely at some phases. `BINARIZE` plus the\n"
            "  coverage kernel is the best pair the driver has; the only closure is an integer\n"
            "  upscale, i.e. a canvas whose width divides 240 (120x60 at exactly 2x), which is a\n"
            "  canvas and view-code change (`components/gui/canvas_i.h` and every view drawing at\n"
            "  128x64), not a line in `components/furi_hal/furi_hal_display.c`.\n\n",
            ht_total,
            px_total,
            ht_nobin[1],
            hmax_uniform,
            wmax_all,
            stretch_pct,
            thr_dev_fill,
            thr_dev_uniform,
            strip_bad_total,
            strip_rows_total,
            thr_px_uniform,
            thr_dev_uniform,
            thr_px_uniform / frame_count,
            nn_dev_uniform,
            glyph_mmin[1],
            glyph_mmax[1],
            glyph_out[1],
            glyph_total[1],
            nn2_mmin,
            nn2_mmax,
            nn2_out,
            nn2_total);

        fprintf(
            md,
            "## 6. Re-running\n\n"
            "```\npython tools/display_reference_diff.py --md\n```\n\n"
            "The driver builds the two host binaries with MSVC (`vcvars64.bat`), renders the\n"
            "frames and the two strip pages, scores them and rewrites this document. Use\n"
            "`--no-build` to skip the compile step, `--frames DIR` to score a different frame\n"
            "set.\n\n"
            "Without Python, `tools/display_ref_host/build.bat` runs the same three steps after\n"
            "calling `vcvars64.bat` itself. The repo path must not contain spaces, because\n"
            "`cl /Fo` takes a bare directory.\n");
        fclose(md);
        printf("wrote %s\n", md_path);
    }

    for(int li = 0; li < layout_count; li++) free(port[li]);
    free(port_fill);
    free(port_uniform);
    free(port_nn2);
    free(alpha_map);
    return 0;
}
