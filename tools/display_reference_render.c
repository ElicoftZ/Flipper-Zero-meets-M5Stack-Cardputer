/* Host renderer for the display-reference diff.
 *
 * Drives the firmware's own u8g2 engine (components/u8g2) with the real font
 * tables and the real icon assets (components/assets/assets_icons.c, decoded by
 * components/toolbox/compress.c) to produce genuine 128x64 Flipper frames.
 *
 * The canvas shim below copies the bodies of components/gui/canvas.c, including
 * the frame offset and the font-polarity reset in canvas_set_font, so the frame
 * content is what the device draws, not an approximation of it.
 *
 * Output, all in the directory given as argv[1]:
 *   frame_NN.bin  8 pages x 128 bytes, bit n of page p = pixel (x, p*8+n)
 *   frames.txt    "index|name|note" per line
 *   probe.bin     concatenated 1024-byte single-glyph frames
 *   probe.txt     "font|charcode|ch|ink_px|bbox" per glyph, bbox = x0,y0,x1,y1
 *
 * The per-glyph frames exist because a glyph's ink extents cannot be measured
 * from a composite frame: a locked submenu row draws a glyph as cleared pixels
 * inside a filled box, so "ink" is not one colour. One glyph per frame with one
 * colour removes the ambiguity. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "u8g2.h"
#include "icon_i.h"
#include "assets_icons.h"
#include "heatshrink_decoder.h"

#define FB_WIDTH  128
#define FB_HEIGHT 64
#define FB_SIZE   (FB_WIDTH * (FB_HEIGHT / 8))

/* The real GUI allocates this exact size (components/gui/canvas_i.h). */
#define ICON_DECOMPRESSOR_BUFFER_SIZE (128u * 64 / 8)

#define ColorWhite 0x00
#define ColorBlack 0x01

typedef enum {
    AlignLeft,
    AlignRight,
    AlignCenter,
} Align;

typedef enum {
    AlignTop,
    AlignBottom,
    AlignCenterV,
} AlignV;

typedef enum {
    FontPrimary = 0,
    FontSecondary,
    FontKeyboard,
    FontBigNumbers,
    FontBatteryPercent,
    FontTotalNumber,
} Font;

static const char* const font_names[FontTotalNumber] = {
    "FontPrimary",
    "FontSecondary",
    "FontKeyboard",
    "FontBigNumbers",
    "FontBatteryPercent",
};

static uint8_t fb[FB_SIZE];
static uint8_t scratch[FB_SIZE];
static u8g2_t u8g;
static u8g2_t probe_g;
static u8x8_display_info_t info;

/* Icon frames are stored heatshrink-compressed behind components/toolbox/
 * compress.c, which is not host-portable: it declares its header with
 * __attribute__((packed)), which MSVC rejects. The wire format and the poll
 * loop below are that file's, reproduced here verbatim so the same bytes are
 * decoded to the same XBM data the device draws. */
#define ICON_DECOMPRESSOR_BUFFER_SIZE (128u * 64 / 8)
#define ICON_COMPRESS_INPUT_CHUNK     256u
#define ICON_COMPRESS_WINDOW_BITS     8u
#define ICON_COMPRESS_LOOKAHEAD_BITS  4u

static heatshrink_decoder* hs_decoder;
static uint8_t icon_decoded[ICON_DECOMPRESSOR_BUFFER_SIZE + 4];

/* CompressHeader: uint8 is_compressed, uint8 reserved, uint16 compressed_size
 * (little-endian), then the payload. Byte-wise rather than a packed struct. */
static const uint8_t* icon_frame_decode(const uint8_t* data) {
    if(!data) abort();
    if(data[0] == 0) return data + 1;

    const size_t in_size = (size_t)data[2] | ((size_t)data[3] << 8);
    const uint8_t* in = data + 4;
    size_t out_size = 0;

    heatshrink_decoder_reset(hs_decoder);
    size_t sunk = 0;
    while(sunk < in_size) {
        size_t sink_size = 0;
        if(heatshrink_decoder_sink(hs_decoder, (uint8_t*)&in[sunk], in_size - sunk, &sink_size) <
           0)
            abort();
        sunk += sink_size;
        for(;;) {
            size_t produced = 0;
            HSD_poll_res res = heatshrink_decoder_poll(
                hs_decoder,
                &icon_decoded[out_size],
                sizeof(icon_decoded) - out_size,
                &produced);
            out_size += produced;
            if(res != HSDR_POLL_MORE) break;
            if(out_size >= sizeof(icon_decoded)) abort();
        }
    }
    for(;;) {
        HSD_finish_res res = heatshrink_decoder_finish(hs_decoder);
        size_t produced = 0;
        HSD_poll_res pres = heatshrink_decoder_poll(
            hs_decoder, &icon_decoded[out_size], sizeof(icon_decoded) - out_size, &produced);
        out_size += produced;
        if(res == HSDR_FINISH_DONE && pres != HSDR_POLL_MORE) break;
        if(res < 0 || pres < 0) abort();
    }
    return icon_decoded;
}

typedef struct {
    u8g2_t fb;
    int32_t offset_x;
    int32_t offset_y;
    size_t width;
    size_t height;
} Canvas;

static Canvas cv;

/* ------------------------------------------------------------------ icons */

uint16_t icon_get_width(const Icon* instance) {
    return instance->width;
}

uint16_t icon_get_height(const Icon* instance) {
    return instance->height;
}

uint32_t icon_get_frame_count(const Icon* instance) {
    return instance->frame_count;
}

const uint8_t* icon_get_frame_data(const Icon* instance, uint32_t frame) {
    if(frame >= instance->frame_count) abort();
    return instance->frames[frame];
}

/* --------------------------------------------------------- canvas shim */

/* u8g2's coordinate and size API is u8g2_uint_t (16-bit unsigned) while the
 * canvas API is int32_t / size_t, and the firmware relies on the implicit
 * conversion at every call. The casts below make that conversion explicit so
 * the /W4 build stays clean without changing a single pixel. */
static inline u8g2_uint_t U(int32_t v) {
    return (u8g2_uint_t)v;
}

static void canvas_clear(Canvas* c) {
    u8g2_ClearBuffer(&c->fb);
}

static void canvas_set_color(Canvas* c, int color) {
    u8g2_SetDrawColor(&c->fb, (uint8_t)color);
}

static void canvas_set_font(Canvas* c, Font font) {
    u8g2_SetFontMode(&c->fb, 1);
    switch(font) {
    case FontPrimary:
        u8g2_SetFont(&c->fb, u8g2_font_helvB08_tr);
        break;
    case FontSecondary:
        u8g2_SetFont(&c->fb, u8g2_font_haxrcorp4089_tr);
        break;
    case FontKeyboard:
        u8g2_SetFont(&c->fb, u8g2_font_profont11_mr);
        break;
    case FontBigNumbers:
        u8g2_SetFont(&c->fb, u8g2_font_profont22_tn);
        break;
    case FontBatteryPercent:
        u8g2_SetFont(&c->fb, u8g2_font_5x7_tr);
        break;
    default:
        abort();
    }
}

static size_t canvas_current_font_height(Canvas* c) {
    size_t font_height = u8g2_GetMaxCharHeight(&c->fb);
    if(c->fb.font == u8g2_font_haxrcorp4089_tr) font_height += 1;
    return font_height;
}

static uint16_t canvas_string_width(Canvas* c, const char* str) {
    if(!str) return 0;
    return u8g2_GetUTF8Width(&c->fb, str);
}

static void canvas_draw_str(Canvas* c, int32_t x, int32_t y, const char* str) {
    if(!str) return;
    u8g2_DrawUTF8(&c->fb, U(x + c->offset_x), U(y + c->offset_y), str);
}

static void canvas_draw_str_aligned(
    Canvas* c,
    int32_t x,
    int32_t y,
    Align horizontal,
    AlignV vertical,
    const char* str) {
    if(!str) return;
    x += c->offset_x;
    y += c->offset_y;
    switch(horizontal) {
    case AlignLeft:
        break;
    case AlignRight:
        x -= u8g2_GetUTF8Width(&c->fb, str);
        break;
    case AlignCenter:
        x -= (u8g2_GetUTF8Width(&c->fb, str) / 2);
        break;
    }
    switch(vertical) {
    case AlignTop:
        y += u8g2_GetAscent(&c->fb);
        break;
    case AlignBottom:
        break;
    case AlignCenterV:
        y += (u8g2_GetAscent(&c->fb) / 2);
        break;
    }
    u8g2_DrawUTF8(&c->fb, U(x), U(y), str);
}

static void canvas_draw_glyph(Canvas* c, int32_t x, int32_t y, uint16_t ch) {
    u8g2_DrawGlyph(&c->fb, U(x + c->offset_x), U(y + c->offset_y), ch);
}

static void canvas_draw_dot(Canvas* c, int32_t x, int32_t y) {
    u8g2_DrawPixel(&c->fb, U(x + c->offset_x), U(y + c->offset_y));
}

static void canvas_draw_box(Canvas* c, int32_t x, int32_t y, size_t w, size_t h) {
    u8g2_DrawBox(&c->fb, U(x + c->offset_x), U(y + c->offset_y), U((int32_t)w), U((int32_t)h));
}

static void canvas_draw_rbox(
    Canvas* c,
    int32_t x,
    int32_t y,
    size_t w,
    size_t h,
    size_t r) {
    u8g2_DrawRBox(
        &c->fb,
        U(x + c->offset_x),
        U(y + c->offset_y),
        U((int32_t)w),
        U((int32_t)h),
        U((int32_t)r));
}

static void canvas_draw_frame(Canvas* c, int32_t x, int32_t y, size_t w, size_t h) {
    u8g2_DrawFrame(&c->fb, U(x + c->offset_x), U(y + c->offset_y), U((int32_t)w), U((int32_t)h));
}

static void canvas_draw_rframe(
    Canvas* c,
    int32_t x,
    int32_t y,
    size_t w,
    size_t h,
    size_t r) {
    u8g2_DrawRFrame(
        &c->fb,
        U(x + c->offset_x),
        U(y + c->offset_y),
        U((int32_t)w),
        U((int32_t)h),
        U((int32_t)r));
}

static void canvas_draw_line(Canvas* c, int32_t x1, int32_t y1, int32_t x2, int32_t y2) {
    u8g2_DrawLine(
        &c->fb,
        U(x1 + c->offset_x),
        U(y1 + c->offset_y),
        U(x2 + c->offset_x),
        U(y2 + c->offset_y));
}

static void canvas_draw_circle(Canvas* c, int32_t x, int32_t y, size_t r) {
    u8g2_DrawCircle(&c->fb, U(x + c->offset_x), U(y + c->offset_y), U((int32_t)r), U8G2_DRAW_ALL);
}

static void canvas_draw_disc(Canvas* c, int32_t x, int32_t y, size_t r) {
    u8g2_DrawDisc(&c->fb, U(x + c->offset_x), U(y + c->offset_y), U((int32_t)r), U8G2_DRAW_ALL);
}

static void canvas_draw_icon_bitmap_frame(Canvas* c, int32_t x, int32_t y, const Icon* icon, uint32_t frame) {
    const uint8_t* data = icon_frame_decode(icon_get_frame_data(icon, frame));
    u8g2_DrawXBM(
        &c->fb,
        U(x + c->offset_x),
        U(y + c->offset_y),
        (u8g2_uint_t)icon_get_width(icon),
        (u8g2_uint_t)icon_get_height(icon),
        data);
}

static void canvas_draw_icon(Canvas* c, int32_t x, int32_t y, const Icon* icon) {
    canvas_draw_icon_bitmap_frame(c, x, y, icon, 0);
}

static void canvas_frame_set(Canvas* c, int32_t ox, int32_t oy, size_t w, size_t h) {
    c->offset_x = ox;
    c->offset_y = oy;
    c->width = w;
    c->height = h;
}

/* ------------------------------------------------------------ elements */

static void elements_slightly_rounded_frame(Canvas* c, int32_t x, int32_t y, size_t w, size_t h) {
    canvas_draw_rframe(c, x, y, w, h, 1);
}

static void elements_slightly_rounded_box(Canvas* c, int32_t x, int32_t y, size_t w, size_t h) {
    canvas_draw_rbox(c, x, y, w, h, 1);
}

static void elements_scrollbar(Canvas* c, size_t pos, size_t total) {
    const int32_t width = (int32_t)c->width;
    const int32_t height = (int32_t)c->height;

    canvas_set_color(c, ColorWhite);
    canvas_draw_box(c, width - 3, 0, 3, (size_t)height);

    canvas_set_color(c, ColorBlack);
    for(int32_t i = 0; i < height; i += 2) {
        canvas_draw_dot(c, width - 2, i);
    }

    if(total) {
        float block_h = ((float)height) / (float)total;
        canvas_draw_box(
            c,
            width - 3,
            (int32_t)(block_h * (float)pos),
            3,
            (size_t)((block_h > 1.0f) ? block_h : 1.0f));
    }
}

static void elements_scrollbar_pos(
    Canvas* c,
    int32_t x,
    int32_t y,
    size_t height_arg,
    size_t pos,
    size_t total) {
    const int32_t height = (int32_t)height_arg;

    canvas_set_color(c, ColorWhite);
    canvas_draw_box(c, x - 3, y, 3, height_arg);

    canvas_set_color(c, ColorBlack);
    for(int32_t i = y; i < height + y; i += 2) {
        canvas_draw_dot(c, x - 2, i);
    }

    if(total) {
        float block_h = ((float)height) / (float)total;
        canvas_draw_box(
            c,
            x - 3,
            y + (int32_t)(block_h * (float)pos),
            3,
            (size_t)((block_h > 1.0f) ? block_h : 1.0f));
    }
}

static void elements_scrollbar_horizontal(
    Canvas* c,
    int32_t x,
    int32_t y,
    size_t width_arg,
    size_t pos,
    size_t total) {
    const int32_t width = (int32_t)width_arg;

    canvas_set_color(c, ColorWhite);
    canvas_draw_box(c, x, y - 3, width_arg, 3);

    canvas_set_color(c, ColorBlack);
    for(int32_t i = x; i < width + x; i += 2) {
        canvas_draw_dot(c, i, y - 2);
    }

    if(total) {
        float block_w = ((float)width) / (float)total;
        canvas_draw_box(
            c,
            x + (int32_t)(block_w * (float)pos),
            y - 3,
            (size_t)((block_w > 1.0f) ? block_w : 1.0f),
            3);
    }
}

static void elements_frame(Canvas* c, int32_t x, int32_t y, size_t width_arg, size_t height_arg) {
    const int32_t width = (int32_t)width_arg;
    const int32_t height = (int32_t)height_arg;

    canvas_draw_line(c, x + 2, y, x + width - 2, y);
    canvas_draw_line(c, x + 1, y + height - 1, x + width, y + height - 1);
    canvas_draw_line(c, x + 2, y + height, x + width - 1, y + height);

    canvas_draw_line(c, x, y + 2, x, y + height - 2);
    canvas_draw_line(c, x + width - 1, y + 1, x + width - 1, y + height - 2);
    canvas_draw_line(c, x + width, y + 2, x + width, y + height - 2);

    canvas_draw_dot(c, x + 1, y + 1);
}

static void elements_multiline_text(Canvas* c, int32_t x, int32_t y, const char* text) {
    size_t font_height = canvas_current_font_height(c);
    char line[128];
    const char* start = text;
    const char* end;
    do {
        end = strchr(start, '\n');
        size_t n = end ? (size_t)(end - start) : strlen(start);
        if(n >= sizeof(line)) n = sizeof(line) - 1;
        memcpy(line, start, n);
        line[n] = 0;
        canvas_draw_str(c, x, y, line);
        y += (int32_t)font_height;
        if(end) start = end + 1;
    } while(end && y < (int32_t)c->height);
}

/* elements_get_max_chars_to_fit() from components/gui/elements.c, verbatim. */
static size_t elements_get_max_chars_to_fit(
    Canvas* c,
    Align horizontal,
    const char* text,
    int32_t x) {
    size_t result = 0;
    size_t chars_width = 0;
    size_t canvas_width = c->width;
    const char* str = text;
    while(*str) {
        if((*str == '\n') || (*str == 0)) {
            break;
        }
        chars_width += u8g2_GetGlyphWidth(&c->fb, (uint8_t)*str);
        if(horizontal == AlignLeft) {
            if((chars_width <= canvas_width) || (chars_width + x <= canvas_width)) {
                result++;
            } else {
                break;
            }
        } else if(horizontal == AlignRight) {
            if((chars_width <= canvas_width) || (x - (int32_t)chars_width >= 0)) {
                result++;
            } else {
                break;
            }
        } else if(horizontal == AlignCenter) {
            if(chars_width <= canvas_width) {
                result++;
            } else {
                break;
            }
        } else {
            break;
        }
        str++;
    }
    return result;
}

static void elements_multiline_text_aligned(
    Canvas* c,
    int32_t x,
    int32_t y,
    Align horizontal,
    AlignV vertical,
    const char* text) {
    size_t lines_count = 0;
    size_t font_height = canvas_current_font_height(c);
    char line[128];

    for(const char* start = text; start[0];) {
        size_t chars_fit = elements_get_max_chars_to_fit(c, horizontal, start, x);
        ++lines_count;
        start += chars_fit;
        start += start[0] == '\n' ? 1 : 0;
    }

    if(vertical == AlignBottom) {
        y -= (int32_t)font_height * (int32_t)(lines_count - 1);
    } else if(vertical == AlignCenterV) {
        y -= ((int32_t)font_height * (int32_t)(lines_count - 1)) / 2;
    }

    for(const char* start = text; start[0];) {
        size_t chars_fit = elements_get_max_chars_to_fit(c, horizontal, start, x);
        size_t n = chars_fit;
        line[0] = 0;
        if(n >= sizeof(line) - 5) n = sizeof(line) - 5;
        memcpy(line, start, n);
        line[n] = 0;
        if((start[chars_fit] == '\n') || (start[chars_fit] == 0)) {
            /* the line already ends */
        } else if((y + (int32_t)font_height) > (int32_t)c->height) {
            strcat(line, "...\n");
        } else {
            if(n) n -= 1;
            line[n] = 0;
            strcat(line, "-\n");
        }
        canvas_draw_str_aligned(c, x, y, horizontal, vertical, line);
        y += (int32_t)font_height;
        if(y > (int32_t)c->height) break;
        start += chars_fit;
        start += start[0] == '\n' ? 1 : 0;
    }
}

/* elements_scrollable_text_line(): scroll/truncate using the real glyph widths. */
static void elements_scrollable_text_line(
    Canvas* c,
    int32_t x,
    int32_t y,
    size_t width,
    const char* string,
    size_t scroll,
    bool ellipsis) {
    char line[160];
    strncpy(line, string, sizeof(line) - 1);
    line[sizeof(line) - 1] = 0;

    size_t len_px = canvas_string_width(c, line);
    if(len_px > width) {
        if(ellipsis) width -= canvas_string_width(c, "...");

        size_t scroll_size = strlen(line);
        size_t right_width = 0;
        for(size_t i = scroll_size; i > 0; i--) {
            right_width += u8g2_GetGlyphWidth(&c->fb, (uint8_t)line[i - 1]);
            if(right_width > width) break;
            scroll_size--;
            if(!scroll_size) break;
        }
        if(scroll_size) {
            scroll_size += 3;
            scroll = scroll % scroll_size;
            memmove(line, line + scroll, strlen(line + scroll) + 1);
        }

        len_px = canvas_string_width(c, line);
        while(len_px > width) {
            line[strlen(line) - 1] = 0;
            len_px = canvas_string_width(c, line);
        }
        if(ellipsis) strcat(line, "...");
    }
    canvas_draw_str(c, x, y, line);
}

/* ---------------------------------------------------------------- frames */

static int g_frame_index = 0;
static FILE* g_manifest;
static char g_out_dir[512];

/* All artefacts land in the directory the driver passes, so the tool can be
 * run from the repo root without scattering .bin files there. */
static FILE* out_open(const char* name, const char* mode) {
    char path[600];
    snprintf(path, sizeof(path), "%s/%s", g_out_dir, name);
    FILE* f = fopen(path, mode);
    if(!f) {
        fprintf(stderr, "display_reference_render: cannot open %s\n", path);
        abort();
    }
    return f;
}

static void frame_begin(Font font) {
    canvas_frame_set(&cv, 0, 0, FB_WIDTH, FB_HEIGHT);
    canvas_clear(&cv);
    canvas_set_color(&cv, ColorBlack);
    canvas_set_font(&cv, font);
}

static void frame_end(const char* name, const char* note) {
    char file[64];
    snprintf(file, sizeof(file), "frame_%02d.bin", g_frame_index);
    FILE* f = out_open(file, "wb");
    if(fwrite(fb, 1, FB_SIZE, f) != FB_SIZE) abort();
    fclose(f);
    fprintf(g_manifest, "%d|%s|%s\n", g_frame_index, name, note);
    g_frame_index++;
}

/* 1. Submenu — components/gui/modules/submenu.c draw callback, 16-row items,
 * header at (4,11), selected row 1 inverted, locked row 2 with I_Lock_7x8 on
 * the right, stock vertical scrollbar. */
static void frame_submenu(void) {
    const uint8_t item_height = 16;
    const uint8_t item_width = FB_WIDTH - 5;
    const uint8_t y_offset = item_height;
    static const char* const labels[] = {"Read", "Read RAW", "Saved", "Add Manually"};

    frame_begin(FontPrimary);
    canvas_draw_str(&cv, 4, 11, "Sub-GHz");

    canvas_set_font(&cv, FontSecondary);
    for(uint8_t i = 0; i < 4; i++) {
        uint8_t y = y_offset + (i * item_height) + item_height - 4;
        if(i == 1) {
            canvas_set_color(&cv, ColorBlack);
            elements_slightly_rounded_box(&cv, 0, y_offset + (i * item_height) + 1, item_width, item_height - 2);
            canvas_set_color(&cv, ColorWhite);
        } else {
            canvas_set_color(&cv, ColorBlack);
        }
        if(i == 2) {
            canvas_draw_icon(&cv, item_width - 10, y_offset + (i * item_height) + item_height - 12, &I_Lock_7x8);
        }
        canvas_draw_str(&cv, 6, y, labels[i]);
    }

    canvas_set_color(&cv, ColorBlack);
    elements_scrollbar(&cv, 1, 8);
    frame_end("submenu", "Sub-GHz submenu, selected row 1, locked row 2, scrollbar");
}

/* 2. Popup — components/gui/modules/popup.c draw callback: icon blitted at
 * (0,0), header in FontPrimary centred at x=64, body in FontSecondary. */
static void frame_popup(void) {
    frame_begin(FontPrimary);
    canvas_draw_icon(&cv, 0, 0, &I_WarningDolphin_45x42);

    canvas_set_font(&cv, FontPrimary);
    elements_multiline_text_aligned(&cv, 64, 3, AlignCenter, AlignTop, "Error");

    canvas_set_font(&cv, FontSecondary);
    elements_multiline_text_aligned(&cv, 64, 15, AlignCenter, AlignTop, "File not\nfound");
    frame_end("popup", "Error popup: 45x42 icon, FontPrimary header, two FontSecondary lines");
}

/* 3. Text input — components/gui/modules/text_input.c draw callback with the
 * real key tables: header at (2,8), input frame (1,12,126,15), text at (4,22),
 * keyboard origin (1,29), rows at y 8/20/32, selected key inverted. */
typedef struct {
    uint16_t text;
    uint8_t x, y;
} TextInputKey;

static const TextInputKey keyboard_keys_row_1[] = {
    {'q', 1, 8}, {'w', 10, 8}, {'e', 19, 8}, {'r', 28, 8}, {'t', 37, 8},
    {'y', 46, 8}, {'u', 55, 8}, {'i', 64, 8}, {'o', 73, 8}, {'p', 82, 8},
    {'0', 91, 8}, {'1', 100, 8}, {'2', 110, 8}, {'3', 120, 8},
};

static const TextInputKey keyboard_keys_row_2[] = {
    {'a', 1, 20}, {'s', 10, 20}, {'d', 19, 20}, {'f', 28, 20}, {'g', 37, 20},
    {'h', 46, 20}, {'j', 55, 20}, {'k', 64, 20}, {'l', 73, 20},
    {'\b', 82, 12}, {'4', 100, 20}, {'5', 110, 20}, {'6', 120, 20},
};

static const TextInputKey keyboard_keys_row_3[] = {
    {'\t', 0, 23}, {'z', 11, 32}, {'x', 19, 32}, {'c', 27, 32}, {'v', 35, 32},
    {'b', 43, 32}, {'n', 51, 32}, {'m', 59, 32}, {'_', 67, 32},
    {'\r', 74, 23}, {'7', 100, 32}, {'8', 110, 32}, {'9', 120, 32},
};

#define ENTER_KEY           '\r'
#define BACKSPACE_KEY       '\b'
#define SWITCH_KEYBOARD_KEY '\t'

static void frame_text_input(void) {
    const uint8_t keyboard_origin_x = 1;
    const uint8_t keyboard_origin_y = 29;
    const TextInputKey* rows[3] = {
        keyboard_keys_row_1, keyboard_keys_row_2, keyboard_keys_row_3};
    const uint8_t row_sizes[3] = {14, 13, 13};

    frame_begin(FontSecondary);
    canvas_draw_str(&cv, 2, 8, "Send:");
    elements_slightly_rounded_frame(&cv, 1, 12, 126, 15);
    canvas_draw_str(&cv, 4, 22, "433.92|");

    canvas_set_font(&cv, FontKeyboard);
    for(uint8_t row = 0; row < 3; row++) {
        for(size_t column = 0; column < row_sizes[row]; column++) {
            const TextInputKey* key = &rows[row][column];
            bool selected = (row == 1 && column == 3);

            if(key->text == ENTER_KEY) {
                canvas_set_color(&cv, ColorBlack);
                canvas_draw_icon(
                    &cv,
                    keyboard_origin_x + key->x,
                    keyboard_origin_y + key->y,
                    selected ? &I_KeySaveSelected_24x11 : &I_KeySave_24x11);
            } else if(key->text == BACKSPACE_KEY) {
                canvas_set_color(&cv, ColorBlack);
                canvas_draw_icon(
                    &cv,
                    keyboard_origin_x + key->x,
                    keyboard_origin_y + key->y,
                    selected ? &I_KeyBackspaceSelected_16x9 : &I_KeyBackspace_16x9);
            } else if(key->text == SWITCH_KEYBOARD_KEY) {
                canvas_set_color(&cv, ColorBlack);
                canvas_draw_icon(
                    &cv,
                    keyboard_origin_x + key->x,
                    keyboard_origin_y + key->y,
                    selected ? &I_KeyKeyboardSelected_10x11 : &I_KeyKeyboard_10x11);
            } else {
                if(selected) {
                    canvas_set_color(&cv, ColorBlack);
                    canvas_draw_box(
                        &cv,
                        keyboard_origin_x + key->x - 1,
                        keyboard_origin_y + key->y - 8,
                        7,
                        10);
                    canvas_set_color(&cv, ColorWhite);
                } else {
                    canvas_set_color(&cv, ColorBlack);
                }
                canvas_draw_glyph(
                    &cv, keyboard_origin_x + key->x, keyboard_origin_y + key->y, key->text);
            }
        }
    }
    frame_end("text_input", "Text input with the real key table and selected key 'f' inverted");
}

/* 4. File browser — components/gui/modules/file_browser.c with the list path
 * header, five 12-row rows, inverted selection, 10x10 dir/file icons and the
 * positioned scrollbar at x=126. */
static void frame_file_browser(void) {
    static const struct {
        const char* name;
        bool is_dir;
    } items[] = {
        {"..", true},
        {"Princeton_24bit.sub", false},
        {"CAME_12bit.sub", false},
        {"Nice_Flo_12bit.sub", false},
        {"Keeloq_66bit.sub", false},
    };
    const uint8_t y_top = 3;
    const uint8_t frame_height = 12;

    /* Row widths with the scrollbar present: highlight box 122 wide, corner
     * dots at x=121, text limited to 104 px (MAX_LEN_PX - 6). */
    frame_begin(FontSecondary);
    canvas_set_color(&cv, ColorBlack);
    elements_scrollable_text_line(&cv, 2, 10, 110, "/ext/subghz", 0, false);

    for(uint8_t i = 0; i < 5; i++) {
        if(i == 1) {
            canvas_set_color(&cv, ColorBlack);
            canvas_draw_box(&cv, 0, y_top + i * frame_height, 122, frame_height);
            canvas_set_color(&cv, ColorWhite);
            canvas_draw_dot(&cv, 0, y_top + i * frame_height);
            canvas_draw_dot(&cv, 1, y_top + i * frame_height);
            canvas_draw_dot(&cv, 0, (y_top + i * frame_height) + 1);
            canvas_draw_dot(&cv, 0, (y_top + i * frame_height) + (frame_height - 1));
            canvas_draw_dot(&cv, 121, y_top + i * frame_height);
            canvas_draw_dot(&cv, 121, (y_top + i * frame_height) + (frame_height - 1));
        } else {
            canvas_set_color(&cv, ColorBlack);
        }

        canvas_draw_icon(
            &cv,
            2,
            y_top + 1 + i * frame_height,
            items[i].is_dir ? &I_dir_10px : &I_file_10px);
        elements_scrollable_text_line(
            &cv, 15, y_top + 9 + i * frame_height, 104, items[i].name, 0, (i != 1));
    }

    elements_scrollbar_pos(&cv, 126, y_top, FB_HEIGHT - y_top, 1, 12);
    frame_end("file_browser", "File browser: path header, 5 rows, inverted selection, positioned scrollbar");
}

/* 5. Text box with scrollbar — components/gui/modules/text_box.c: frame
 * (0,0,124,64), stock scrollbar, text at (3,11) in FontSecondary with 11-px
 * leading (the driver's FontSecondary leading_default). */
static void frame_text_box(void) {
    frame_begin(FontSecondary);
    elements_slightly_rounded_frame(&cv, 0, 0, 124, 64);
    elements_scrollbar(&cv, 2, 12);
    elements_multiline_text(
        &cv,
        3,
        11,
        "Protocol: Princeton\nKey: 00 00 00 01\nTe: 350 us\n"
        "Frequency: 433.92\nPreset: AM650\nCount: 24");
    frame_end("text_box", "Text box: 1-px rounded frame, stock scrollbar, six dense body lines");
}

/* 6. Loading — components/gui/modules/loading.c: cleared box over the whole
 * canvas, then the A_Loading_24 frame at (52,20). */
static void frame_loading(void) {
    frame_begin(FontSecondary);
    canvas_set_color(&cv, ColorWhite);
    canvas_draw_box(&cv, 0, 0, FB_WIDTH, FB_HEIGHT);
    canvas_set_color(&cv, ColorBlack);
    canvas_draw_icon(&cv, FB_WIDTH / 2 - 24 / 2, FB_HEIGHT / 2 - 24 / 2, &A_Loading_24);
    frame_end("loading", "Loading: white field plus A_Loading_24 frame 0 at (52,20)");
}

/* 7. Status bar plus list-style menu body — gui.c status-bar frame and the
 * left BLE viewport (btshim.c draws I_Bluetooth_Connected_16x8 at 0,0), then
 * menu.c MenuStyleList: 14x14 icon at (4, 3+22i), label at (22, 14+22i),
 * selection frame (0,21,123,21) and the horizontal scrollbar at y=64. */
static void frame_status_bar(void) {
    static const char* const names[] = {"Sub-GHz", "125 kHz RFID", "NFC"};
    const Icon* icons[] = {&I_sub1_10px, &I_Apps_10px, &I_settings_10px};

    frame_begin(FontSecondary);
    canvas_set_color(&cv, ColorBlack);

    canvas_draw_str_aligned(&cv, 22, 14, AlignLeft, AlignBottom, names[0]);
    canvas_draw_str_aligned(&cv, 22, 14 + 22, AlignLeft, AlignBottom, names[1]);
    canvas_draw_str_aligned(&cv, 22, 14 + 44, AlignLeft, AlignBottom, names[2]);

    for(uint8_t i = 0; i < 3; i++) {
        const uint8_t ix = (uint8_t)(4 + (14 - icon_get_width(icons[i])) / 2);
        const uint8_t iy = (uint8_t)(3 + 22 * i + (14 - icon_get_height(icons[i])) / 2);
        canvas_draw_icon(&cv, ix, iy, icons[i]);
    }

    elements_frame(&cv, 0, 21, 128 - 5, 21);
    elements_scrollbar_horizontal(&cv, 0, 64, 128, 1, 6);

    /* status bar: its own canvas window, exactly as gui.c sets it up */
    canvas_frame_set(&cv, 0, 0, 128, 13);
    canvas_set_color(&cv, ColorBlack);
    canvas_draw_icon(&cv, 2, 2, &I_Bluetooth_Connected_16x8);
    canvas_draw_icon(&cv, 118, 3, &I_Hidden_window_9x8);
    canvas_draw_rframe(&cv, 0, 0, 3 + 2 + 16 + 3, 13, 1);
    canvas_draw_line(&cv, 3 + 2 + 16 + 3 - 2, 1, 3 + 2 + 16 + 3 - 2, 11);
    canvas_draw_line(&cv, 1, 11, 3 + 2 + 16 + 3 - 2, 11);

    canvas_frame_set(&cv, 0, 0, 128, 64);
    frame_end("status_bar", "Status-bar chrome plus the list-style menu body");
}

/* 8. Widget — components/gui/modules/widget_elements: filled disc, ring,
 * 10x10 icon, FontSecondary/FontPrimary strings, 1-px frame around the view. */
static void frame_widget(void) {
    frame_begin(FontSecondary);
    canvas_draw_disc(&cv, 28, 30, 20);
    canvas_draw_circle(&cv, 100, 30, 20);
    canvas_draw_icon(&cv, 2, 2, &I_sub1_10px);
    canvas_set_font(&cv, FontSecondary);
    canvas_draw_str(&cv, 15, 55, "Sub-GHz");
    canvas_set_font(&cv, FontPrimary);
    canvas_draw_str(&cv, 55, 34, "433.92");
    canvas_set_font(&cv, FontBatteryPercent);
    canvas_draw_str(&cv, 84, 60, "-61dBm");
    canvas_draw_frame(&cv, 0, 0, 128, 64);
    frame_end("widget", "Widget: filled disc, ring, icon and three font sizes inside a 1-px frame");
}

/* --------------------------------------------------------- glyph probes */

/* Per font, a spread of shapes: wide, narrow, stem, bowl, descender, digit,
 * underscore, dot, and two dense capitals. Each is rendered alone so the ink
 * extents and the ink mass belong to that glyph only. The two 5x7-class fonts
 * are subsetted on this build (profont22_tn is 345 bytes - digits and a few
 * marks), so they get the set they actually carry; a glyph the font does not
 * have produces no ink and is skipped rather than counted as a 0x0 shape. */
static const char probe_chars_text[] = "WilMong18#_.ASe0@jT";
static const char probe_chars_numeric[] = "0123456789.-%";

static void ink_bbox(const uint8_t* buf, int* x0, int* y0, int* x1, int* y1, int* ink) {
    *x0 = FB_WIDTH;
    *y0 = FB_HEIGHT;
    *x1 = -1;
    *y1 = -1;
    *ink = 0;
    for(int y = 0; y < FB_HEIGHT; y++) {
        for(int x = 0; x < FB_WIDTH; x++) {
            if(buf[(y >> 3) * FB_WIDTH + x] & (1u << (y & 7))) {
                if(x < *x0) *x0 = x;
                if(x > *x1) *x1 = x;
                if(y < *y0) *y0 = y;
                if(y > *y1) *y1 = y;
                (*ink)++;
            }
        }
    }
}

static void run_probes(FILE* bin, FILE* txt) {
    /* The probe canvas is a second u8g2 instance over its own buffer so the
     * frame buffers above stay untouched. */
    memset(scratch, 0, sizeof(scratch));
    u8g2_ClearBuffer(&probe_g);

    for(int f = 0; f < FontTotalNumber; f++) {
        const char* charset =
            (f == FontBigNumbers || f == FontBatteryPercent) ? probe_chars_numeric : probe_chars_text;
        for(size_t i = 0; i < strlen(charset); i++) {
            char ch = charset[i];
            u8g2_ClearBuffer(&probe_g);
            u8g2_SetFontMode(&probe_g, 1);
            u8g2_SetDrawColor(&probe_g, ColorBlack);
            switch(f) {
            case FontPrimary:
                u8g2_SetFont(&probe_g, u8g2_font_helvB08_tr);
                break;
            case FontSecondary:
                u8g2_SetFont(&probe_g, u8g2_font_haxrcorp4089_tr);
                break;
            case FontKeyboard:
                u8g2_SetFont(&probe_g, u8g2_font_profont11_mr);
                break;
            case FontBigNumbers:
                u8g2_SetFont(&probe_g, u8g2_font_profont22_tn);
                break;
            case FontBatteryPercent:
                u8g2_SetFont(&probe_g, u8g2_font_5x7_tr);
                break;
            }
            /* (8,40): inside the canvas for every font, including the 22-px
             * profont so a full-height glyph never touches an edge. */
            u8g2_DrawGlyph(&probe_g, 8, 40, (uint16_t)ch);

            int x0, y0, x1, y1, ink;
            ink_bbox(scratch, &x0, &y0, &x1, &y1, &ink);
            if(ink == 0) continue; /* font has no glyph for this char */
            if(fwrite(scratch, 1, FB_SIZE, bin) != FB_SIZE) abort();
            fprintf(txt, "%s|%d|%c|%d|%d,%d,%d,%d\n", font_names[f], (int)ch, ch, ink, x0, y0, x1, y1);
            fflush(txt);
            fflush(bin);
        }
    }
}

/* ------------------------------------------------------- status strips */

/* The strip geometry and drawing order are components/gui/status_strip.h and
 * status_strip.c: one 128-px u8g2 page of 8 rows per slot, font 5x7_tr,
 * baseline at row 7 (top) / row 8 (bottom), a 3x3 link dot at (1,2), the link
 * label at x=6, clock right-aligned, battery right-anchored to its left, and a
 * 1-px rule plus a hint line and "LOCK" in the bottom slot. */
#define STRIP_W         128
#define STRIP_PAGE_BYTES (128) /* tile_width(16) * tile_height(1) * 8 */
#define STRIP_ADVANCE   6
#define STRIP_GAP       6
#define STRIP_BASELINE  7
#define STRIP_RULE_ROW  0
#define STRIP_LINK_DOT_X 1
#define STRIP_LINK_DOT_Y 2
#define STRIP_LINK_DOT_W 3
#define STRIP_TEXT_X    1
#define STRIP_LINK_TEXT_X 6
#define STRIP_BOTTOM_H  8

static uint8_t strip_page[STRIP_PAGE_BYTES];
static u8g2_t strip_g;

static void strip_setup(void) {
    strip_g.u8x8.display_info = &info;
    u8g2_SetupBuffer(&strip_g, strip_page, 1, u8g2_ll_hvline_vertical_top_lsb, U8G2_R0);
    u8g2_SetFontMode(&strip_g, 1);
    u8g2_SetFont(&strip_g, u8g2_font_5x7_tr);
    u8g2_SetDrawColor(&strip_g, 1);
}

static int strip_text_width(const char* str) {
    if(!str[0]) return 0;
    const u8g2_long_t width = u8g2_GetStrWidth(&strip_g, str);
    if(width <= 0) return 0;
    if(width > STRIP_W) return STRIP_W;
    return (int)width;
}

static void strip_draw_text(int x, int baseline, const char* str) {
    if(!str[0]) return;
    if(x < 0 || x >= STRIP_W) return;
    if(x + strip_text_width(str) > STRIP_W) return;
    u8g2_DrawStr(&strip_g, (u8g2_uint_t)x, (u8g2_uint_t)baseline, str);
}

static void strip_draw_top(const char* link, bool linked, int battery, bool charging, const char* clock) {
    int left = STRIP_TEXT_X;

    if(link[0]) {
        if(linked) {
            u8g2_DrawBox(&strip_g, STRIP_LINK_DOT_X, STRIP_LINK_DOT_Y, STRIP_LINK_DOT_W, STRIP_LINK_DOT_W);
        } else {
            u8g2_DrawFrame(&strip_g, STRIP_LINK_DOT_X, STRIP_LINK_DOT_Y, STRIP_LINK_DOT_W, STRIP_LINK_DOT_W);
        }
        strip_draw_text(STRIP_LINK_TEXT_X, STRIP_BASELINE, link);
        left = STRIP_LINK_TEXT_X + strip_text_width(link) + STRIP_GAP;
    }

    int right = STRIP_W;
    if(clock[0]) {
        const int x = STRIP_W - strip_text_width(clock);
        if(x >= left) {
            strip_draw_text(x, STRIP_BASELINE, clock);
            right = x - STRIP_GAP;
        }
    }
    if(battery >= 0 && battery <= 100) {
        char text[8];
        snprintf(text, sizeof(text), "%d%%%s", battery, charging ? "+" : "");
        const int x = right - strip_text_width(text);
        if(x >= left) strip_draw_text(x, STRIP_BASELINE, text);
    }
}

static void strip_draw_bottom(const char* hint, bool locked) {
    u8g2_DrawHLine(&strip_g, 0, STRIP_RULE_ROW, STRIP_W);

    int left = STRIP_TEXT_X;
    if(hint[0]) {
        strip_draw_text(left, STRIP_BOTTOM_H, hint);
        left += strip_text_width(hint) + STRIP_GAP;
    }
    if(locked) {
        const int x = STRIP_W - strip_text_width("LOCK");
        if(x >= left) strip_draw_text(x, STRIP_BOTTOM_H, "LOCK");
    }
}

static void dump_strip(const char* name) {
    FILE* f = out_open(name, "wb");
    if(fwrite(strip_page, 1, STRIP_W, f) != STRIP_W) abort();
    fclose(f);
}

/* One commit's chrome: top = BT linked, 80% charging, 12:34; bottom = the
 * current screen name plus LOCK, exactly the fields desktop.c fills. */
static void run_strips(void) {
    memset(strip_page, 0, STRIP_PAGE_BYTES);
    strip_draw_top("BT", true, 80, true, "12:34");
    dump_strip("strip_top.bin");

    memset(strip_page, 0, STRIP_PAGE_BYTES);
    strip_draw_bottom("Sub-GHz", true);
    dump_strip("strip_bottom.bin");
}

/* ------------------------------------------------------------------ main */

static void setup(u8g2_t* g, uint8_t* buffer) {
    g->u8x8.display_info = &info;
    u8g2_SetupBuffer(
        g,
        buffer,
        8, /* whole 128x64 buffer resident, no page loop */
        u8g2_ll_hvline_vertical_top_lsb,
        U8G2_R0);
    u8g2_ClearBuffer(g);
    u8g2_SetFontMode(g, 1);
    u8g2_SetDrawColor(g, ColorBlack);
    u8g2_SetFont(g, u8g2_font_haxrcorp4089_tr);
}

int main(int argc, char** argv) {
    const char* dir = (argc > 1) ? argv[1] : ".";
    snprintf(g_out_dir, sizeof(g_out_dir), "%s", dir);

    /* u8g2_SetupBuffer() fills only the u8g2 half; ClearBuffer and every
     * buffer helper read tile_width out of u8x8.display_info, which a real
     * panel driver installs. Same record the bakeoff host render supplies. */
    info.tile_width = FB_WIDTH / 8;
    info.tile_height = FB_HEIGHT / 8;
    info.pixel_width = FB_WIDTH;
    info.pixel_height = FB_HEIGHT;

    hs_decoder = heatshrink_decoder_alloc(
        ICON_COMPRESS_INPUT_CHUNK, ICON_COMPRESS_WINDOW_BITS, ICON_COMPRESS_LOOKAHEAD_BITS);
    if(!hs_decoder) abort();
    heatshrink_decoder_reset(hs_decoder);

    setup(&u8g, fb);
    setup(&probe_g, scratch);
    strip_setup();

    cv.fb = u8g;
    cv.offset_x = 0;
    cv.offset_y = 0;
    cv.width = FB_WIDTH;
    cv.height = FB_HEIGHT;

    g_manifest = out_open("frames.txt", "wb");

    /* Every frame writes cv.fb, which is a copy of u8g; the frames read the
     * shared tile buffer through u8g. Keep the two in sync by pointing the
     * frame's u8g2 at the same buffer. */
    frame_submenu();
    frame_popup();
    frame_text_input();
    frame_file_browser();
    frame_text_box();
    frame_loading();
    frame_status_bar();
    frame_widget();
    fclose(g_manifest);

    run_strips();

    FILE* pbin = out_open("probe.bin", "wb");
    FILE* ptxt = out_open("probe.txt", "wb");
    run_probes(pbin, ptxt);
    fclose(pbin);
    fclose(ptxt);

    heatshrink_decoder_free(hs_decoder);
    printf("display_reference_render: %d frames, probes written\n", g_frame_index);
    return 0;
}
