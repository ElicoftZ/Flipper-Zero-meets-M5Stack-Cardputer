#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 240x135 RGB565 helper canvas for the colour Meshtasic UI.
 *
 * There is no full-frame buffer: a screen is painted in LORA_GFX_STRIPE-row
 * stripes and each stripe is pushed to the ST7789 as soon as it is composed.
 * Every primitive clips to the stripe being rendered, so the screen drawing
 * function simply runs once per stripe. The only extra RAM is the DMA stripe
 * (~7.7 KB) plus the 5x7 font table in flash, which matters on the no-PSRAM
 * Cardputer-ADV. */

#define LORA_GFX_WIDTH  240
#define LORA_GFX_HEIGHT 135
#define LORA_GFX_STRIPE 16

/* RGB565, byte-swapped for the ST7789 SPI byte order (mirrors
 * display_pack_swap() in furi_hal_display.c). */
#define LORA_GFX_PACK(r, g, b)                                                    \
    ((uint16_t)((((uint16_t)(r) & 0xF8u) << 8) | (((uint16_t)(g) & 0xFCu) << 3) | \
                ((uint16_t)(b) >> 3)))
#define LORA_GFX_SWAP(c) ((uint16_t)((((uint16_t)(c) >> 8) | ((uint16_t)(c) << 8))))

/* Meshtasic palette: dark teal surface, Meshtastic green accent. */
#define LORA_COLOR_BG     LORA_GFX_SWAP(LORA_GFX_PACK(0x0E, 0x1B, 0x20))
#define LORA_COLOR_CARD   LORA_GFX_SWAP(LORA_GFX_PACK(0x16, 0x30, 0x3A))
#define LORA_COLOR_LINE   LORA_GFX_SWAP(LORA_GFX_PACK(0x2A, 0x4A, 0x50))
#define LORA_COLOR_ACCENT LORA_GFX_SWAP(LORA_GFX_PACK(0x67, 0xEA, 0x94))
#define LORA_COLOR_TEXT   LORA_GFX_SWAP(LORA_GFX_PACK(0xE6, 0xF2, 0xEE))
#define LORA_COLOR_MUTED  LORA_GFX_SWAP(LORA_GFX_PACK(0x7F, 0xA3, 0x9A))
#define LORA_COLOR_WARN   LORA_GFX_SWAP(LORA_GFX_PACK(0xFF, 0xB4, 0x54))
#define LORA_COLOR_ERROR  LORA_GFX_SWAP(LORA_GFX_PACK(0xFF, 0x6B, 0x6B))
#define LORA_COLOR_DARK   LORA_COLOR_BG /* ink on the accent fill */

/* 5x7 fixed-width pixel font: 5 columns + 1 gap, 7 rows. */
#define LORA_GFX_FONT_ADVANCE 6
#define LORA_GFX_FONT_HEIGHT  7

typedef struct {
    uint16_t* buf; /* width * (y1 - y0) pixels; row 0 is y0 */
    int16_t width;
    int16_t height;
    int16_t y0;
    int16_t y1;
} LoraGfx;

/* Point the canvas at one stripe: rows [y0, y0 + rows) of the screen. */
void lora_gfx_begin(
    LoraGfx* gfx,
    uint16_t* buf,
    int16_t width,
    int16_t height,
    int16_t y0,
    int16_t rows);

void lora_gfx_clear(LoraGfx* gfx, uint16_t color);

void lora_gfx_fill(LoraGfx* gfx, int x, int y, int w, int h, uint16_t color);
void lora_gfx_frame(LoraGfx* gfx, int x, int y, int w, int h, uint16_t color);
/* Filled rectangle with 2 px stepped corners: chat bubble / list highlight. */
void lora_gfx_bubble(LoraGfx* gfx, int x, int y, int w, int h, uint16_t color);

int lora_gfx_text_width(const char* str, uint8_t scale);

/* Draw at most chars characters of str with x, y at the top-left of the first
 * glyph. scale 1 is 5x7, scale 2 is 10x14. Unprintable bytes become '?'. */
void lora_gfx_text_n(
    LoraGfx* gfx,
    int x,
    int y,
    const char* str,
    size_t chars,
    uint16_t color,
    uint8_t scale);

void lora_gfx_text(
    LoraGfx* gfx,
    int x,
    int y,
    const char* str,
    uint16_t color,
    uint8_t scale);

void lora_gfx_text_right(
    LoraGfx* gfx,
    int x_right,
    int y,
    const char* str,
    uint16_t color,
    uint8_t scale);

void lora_gfx_text_center(
    LoraGfx* gfx,
    int y,
    const char* str,
    uint16_t color,
    uint8_t scale);

/* Left-aligned at x; truncates with ".." so it never passes max_x. */
void lora_gfx_text_fit(
    LoraGfx* gfx,
    int x,
    int y,
    int max_x,
    const char* str,
    uint16_t color,
    uint8_t scale);
