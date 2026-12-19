#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 240x135 RGB565 canvas for the Python app.
 *
 * No full-frame buffer: each frame is painted in PYTHON_GFX_STRIPE-row
 * stripes and one DMA stripe is pushed to the ST7789 at a time. That keeps
 * the colour UI affordable on the no-PSRAM Cardputer. */

#define PYTHON_GFX_WIDTH  240
#define PYTHON_GFX_HEIGHT 135
#define PYTHON_GFX_STRIPE 16

#define PYTHON_GFX_PACK(r, g, b)                                                    \
    ((uint16_t)((((uint16_t)(r) & 0xF8u) << 8) | (((uint16_t)(g) & 0xFCu) << 3) | \
                ((uint16_t)(b) >> 3)))
#define PYTHON_GFX_SWAP(c) ((uint16_t)((((uint16_t)(c) >> 8) | ((uint16_t)(c) << 8))))

/* Dark blue/slate surface with a Python-yellow accent. */
#define PYTHON_COLOR_BG     PYTHON_GFX_SWAP(PYTHON_GFX_PACK(0x0B, 0x12, 0x1C))
#define PYTHON_COLOR_CARD   PYTHON_GFX_SWAP(PYTHON_GFX_PACK(0x15, 0x23, 0x33))
#define PYTHON_COLOR_LINE   PYTHON_GFX_SWAP(PYTHON_GFX_PACK(0x2A, 0x3C, 0x50))
#define PYTHON_COLOR_ACCENT PYTHON_GFX_SWAP(PYTHON_GFX_PACK(0xFF, 0xD1, 0x3B))
#define PYTHON_COLOR_BLUE   PYTHON_GFX_SWAP(PYTHON_GFX_PACK(0x5B, 0xA8, 0xFF))
#define PYTHON_COLOR_TEXT   PYTHON_GFX_SWAP(PYTHON_GFX_PACK(0xE8, 0xF1, 0xF8))
#define PYTHON_COLOR_MUTED  PYTHON_GFX_SWAP(PYTHON_GFX_PACK(0x8F, 0xA6, 0xB8))
#define PYTHON_COLOR_WARN   PYTHON_GFX_SWAP(PYTHON_GFX_PACK(0xFF, 0xB4, 0x54))
#define PYTHON_COLOR_ERROR  PYTHON_GFX_SWAP(PYTHON_GFX_PACK(0xFF, 0x6B, 0x6B))
#define PYTHON_COLOR_GREEN  PYTHON_GFX_SWAP(PYTHON_GFX_PACK(0x5E, 0xE8, 0x8B))
#define PYTHON_COLOR_DARK   PYTHON_COLOR_BG

#define PYTHON_GFX_FONT_ADVANCE 6
#define PYTHON_GFX_FONT_HEIGHT  7

typedef struct {
    uint16_t* buf; /* width * (y1 - y0) pixels; row 0 is y0 */
    int16_t width;
    int16_t height;
    int16_t y0;
    int16_t y1;
} PythonGfx;

void python_gfx_begin(
    PythonGfx* gfx,
    uint16_t* buf,
    int16_t width,
    int16_t height,
    int16_t y0,
    int16_t rows);

void python_gfx_clear(PythonGfx* gfx, uint16_t color);
void python_gfx_fill(PythonGfx* gfx, int x, int y, int w, int h, uint16_t color);
void python_gfx_frame(PythonGfx* gfx, int x, int y, int w, int h, uint16_t color);
void python_gfx_bubble(PythonGfx* gfx, int x, int y, int w, int h, uint16_t color);

int python_gfx_text_width(const char* str, uint8_t scale);

void python_gfx_text_n(
    PythonGfx* gfx,
    int x,
    int y,
    const char* str,
    size_t chars,
    uint16_t color,
    uint8_t scale);

void python_gfx_text(
    PythonGfx* gfx,
    int x,
    int y,
    const char* str,
    uint16_t color,
    uint8_t scale);

void python_gfx_text_center(
    PythonGfx* gfx,
    int y,
    const char* str,
    uint16_t color,
    uint8_t scale);

void python_gfx_text_fit(
    PythonGfx* gfx,
    int x,
    int y,
    int max_x,
    const char* str,
    uint16_t color,
    uint8_t scale);
