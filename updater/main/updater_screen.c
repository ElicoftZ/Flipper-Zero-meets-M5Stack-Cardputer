#include "updater_screen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_err.h"

#define TAG "UpdaterScreen"

#define SCR_W 240
#define SCR_H 135
#define STRIPE_H 16

#define PIN_LCD_MOSI 35
#define PIN_LCD_SCLK 36
#define PIN_LCD_CS   37
#define PIN_LCD_DC   34
#define PIN_LCD_RST  33
#define PIN_LCD_BL   38

/* Flipper orange / black in the SPI byte order the panel expects. */
#define COLOR_ORANGE 0xA0FD
#define COLOR_BLACK  0x0000

static esp_lcd_panel_handle_t s_panel = NULL;
static uint16_t* s_fb = NULL;
static bool s_ready = false;

static void fb_fill(uint16_t color) {
    const size_t count = (size_t)SCR_W * SCR_H;
    for(size_t i = 0; i < count; i++) {
        s_fb[i] = color;
    }
}

static void fb_rect(int x, int y, int w, int h, uint16_t color) {
    if(x < 0) {
        w += x;
        x = 0;
    }
    if(y < 0) {
        h += y;
        y = 0;
    }
    if(x + w > SCR_W) w = SCR_W - x;
    if(y + h > SCR_H) h = SCR_H - y;
    if(w <= 0 || h <= 0) return;

    for(int row = 0; row < h; row++) {
        uint16_t* dst = &s_fb[(y + row) * SCR_W + x];
        for(int col = 0; col < w; col++) {
            dst[col] = color;
        }
    }
}

static void fb_flush(void) {
    if(!s_panel || !s_fb) return;
    for(int y = 0; y < SCR_H; y += STRIPE_H) {
        int h = STRIPE_H;
        if(y + h > SCR_H) h = SCR_H - y;
        esp_lcd_panel_draw_bitmap(
            s_panel, 0, y, SCR_W, y + h, &s_fb[y * SCR_W]);
    }
}

#define G(a, b, c, d, e, f, g) a b c d e f g

static const char* glyph(char c) {
    switch(c) {
    case ' ': return G("00000", "00000", "00000", "00000", "00000", "00000", "00000");
    case '.': return G("00000", "00000", "00000", "00000", "00000", "00100", "00100");
    case ':': return G("00000", "00100", "00100", "00000", "00100", "00100", "00000");
    case '-': return G("00000", "00000", "00000", "11111", "00000", "00000", "00000");
    case '%': return G("11001", "11010", "00100", "01000", "10110", "10011", "00000");
    case '!': return G("00100", "00100", "00100", "00100", "00100", "00000", "00100");
    case '?': return G("01110", "10001", "00001", "00010", "00100", "00000", "00100");

    case 'A': return G("01110", "10001", "10001", "11111", "10001", "10001", "10001");
    case 'B': return G("11110", "10001", "10001", "11110", "10001", "10001", "11110");
    case 'C': return G("01110", "10001", "10000", "10000", "10000", "10001", "01110");
    case 'D': return G("11110", "10001", "10001", "10001", "10001", "10001", "11110");
    case 'E': return G("11111", "10000", "10000", "11110", "10000", "10000", "11111");
    case 'F': return G("11111", "10000", "10000", "11110", "10000", "10000", "10000");
    case 'G': return G("01110", "10001", "10000", "10111", "10001", "10001", "01111");
    case 'H': return G("10001", "10001", "10001", "11111", "10001", "10001", "10001");
    case 'I': return G("11111", "00100", "00100", "00100", "00100", "00100", "11111");
    case 'J': return G("00111", "00010", "00010", "00010", "10010", "10010", "01100");
    case 'K': return G("10001", "10010", "10100", "11000", "10100", "10010", "10001");
    case 'L': return G("10000", "10000", "10000", "10000", "10000", "10000", "11111");
    case 'M': return G("10001", "11011", "10101", "10101", "10001", "10001", "10001");
    case 'N': return G("10001", "11001", "10101", "10011", "10001", "10001", "10001");
    case 'O': return G("01110", "10001", "10001", "10001", "10001", "10001", "01110");
    case 'P': return G("11110", "10001", "10001", "11110", "10000", "10000", "10000");
    case 'Q': return G("01110", "10001", "10001", "10001", "10101", "10010", "01101");
    case 'R': return G("11110", "10001", "10001", "11110", "10100", "10010", "10001");
    case 'S': return G("01111", "10000", "10000", "01110", "00001", "00001", "11110");
    case 'T': return G("11111", "00100", "00100", "00100", "00100", "00100", "00100");
    case 'U': return G("10001", "10001", "10001", "10001", "10001", "10001", "01110");
    case 'V': return G("10001", "10001", "10001", "10001", "10001", "01010", "00100");
    case 'W': return G("10001", "10001", "10001", "10101", "10101", "11011", "10001");
    case 'X': return G("10001", "10001", "01010", "00100", "01010", "10001", "10001");
    case 'Y': return G("10001", "10001", "01010", "00100", "00100", "00100", "00100");
    case 'Z': return G("11111", "00001", "00010", "00100", "01000", "10000", "11111");

    case 'a': return G("00000", "00000", "01110", "00001", "01111", "10001", "01111");
    case 'b': return G("10000", "10000", "11110", "10001", "10001", "10001", "11110");
    case 'c': return G("00000", "00000", "01111", "10000", "10000", "10000", "01111");
    case 'd': return G("00001", "00001", "01111", "10001", "10001", "10001", "01111");
    case 'e': return G("00000", "00000", "01110", "10001", "11111", "10000", "01110");
    case 'f': return G("00110", "01001", "01000", "11100", "01000", "01000", "01000");
    case 'g': return G("00000", "00000", "01111", "10001", "01111", "00001", "01110");
    case 'h': return G("10000", "10000", "10110", "11001", "10001", "10001", "10001");
    case 'i': return G("00100", "00000", "01100", "00100", "00100", "00100", "01110");
    case 'j': return G("00010", "00000", "00110", "00010", "00010", "10010", "01100");
    case 'k': return G("10000", "10000", "10011", "10100", "11000", "10100", "10011");
    case 'l': return G("01100", "00100", "00100", "00100", "00100", "00100", "01110");
    case 'm': return G("00000", "00000", "11010", "10101", "10101", "10001", "10001");
    case 'n': return G("00000", "00000", "10110", "11001", "10001", "10001", "10001");
    case 'o': return G("00000", "00000", "01110", "10001", "10001", "10001", "01110");
    case 'p': return G("00000", "00000", "11110", "10001", "11110", "10000", "10000");
    case 'q': return G("00000", "00000", "01111", "10001", "01111", "00001", "00001");
    case 'r': return G("00000", "00000", "10110", "11001", "10000", "10000", "10000");
    case 's': return G("00000", "00000", "01111", "10000", "01110", "00001", "11110");
    case 't': return G("01000", "01000", "11100", "01000", "01000", "01001", "00110");
    case 'u': return G("00000", "00000", "10001", "10001", "10001", "10011", "01101");
    case 'v': return G("00000", "00000", "10001", "10001", "10001", "01010", "00100");
    case 'w': return G("00000", "00000", "10001", "10001", "10101", "10101", "01010");
    case 'x': return G("00000", "00000", "10001", "01010", "00100", "01010", "10001");
    case 'y': return G("00000", "00000", "10001", "10001", "01111", "00001", "01110");
    case 'z': return G("00000", "00000", "11111", "00010", "00100", "01000", "11111");

    case '0': return G("01110", "10001", "10011", "10101", "11001", "10001", "01110");
    case '1': return G("00100", "01100", "00100", "00100", "00100", "00100", "01110");
    case '2': return G("01110", "10001", "00001", "00010", "00100", "01000", "11111");
    case '3': return G("11110", "00001", "00001", "01110", "00001", "00001", "11110");
    case '4': return G("00010", "00110", "01010", "10010", "11111", "00010", "00010");
    case '5': return G("11111", "10000", "11110", "00001", "00001", "10001", "01110");
    case '6': return G("00110", "01000", "10000", "11110", "10001", "10001", "01110");
    case '7': return G("11111", "00001", "00010", "00100", "01000", "01000", "01000");
    case '8': return G("01110", "10001", "10001", "01110", "10001", "10001", "01110");
    case '9': return G("01110", "10001", "10001", "01111", "00001", "00010", "01100");

    default: return G("01110", "10001", "00001", "00010", "00100", "00000", "00100");
    }
}

static int text_width(const char* text, int scale) {
    size_t len = strlen(text);
    if(len == 0) return 0;
    return (int)(len * 6 * scale - scale);
}

static void draw_text(int x, int y, const char* text, int scale, uint16_t color) {
    for(size_t i = 0; text[i]; i++) {
        const char* g = glyph(text[i]);
        int gx = x + (int)i * 6 * scale;
        for(int row = 0; row < 7; row++) {
            for(int col = 0; col < 5; col++) {
                if(g[row * 5 + col] == '1') {
                    fb_rect(gx + col * scale, y + row * scale, scale, scale, color);
                }
            }
        }
    }
}

static void draw_text_centered(int y, const char* text, int scale, uint16_t color) {
    int width = text_width(text, scale);
    int x = (SCR_W - width) / 2;
    if(x < 0) x = 0;
    draw_text(x, y, text, scale, color);
}

static void draw_progress_bar(int x, int y, int w, int h, uint8_t percent) {
    const int border = 2;

    fb_rect(x, y, w, border, COLOR_BLACK);
    fb_rect(x, y + h - border, w, border, COLOR_BLACK);
    fb_rect(x, y, border, h, COLOR_BLACK);
    fb_rect(x + w - border, y, border, h, COLOR_BLACK);

    const int inner_w = w - border * 2;
    const int inner_h = h - border * 2;
    if(inner_w <= 0 || inner_h <= 0) return;

    int fill = inner_w * (int)percent / 100;
    if(fill > inner_w) fill = inner_w;
    if(fill > 0) {
        fb_rect(x + border, y + border, fill, inner_h, COLOR_BLACK);
    }
}

/* Pixel-art dolphin: body ellipse, beak, dorsal fin and tail fluke on a 2 px
 * block grid, with an orange eye. */
static void draw_dolphin(int x0, int y0) {
    const int bs = 2;
    for(int by = 0; by < 28; by++) {
        for(int bx = 0; bx < 40; bx++) {
            bool on = false;

            float dx = (float)(bx - 18) / 12.0f;
            float dy = (float)(by - 14) / 7.0f;
            if(dx * dx + dy * dy <= 1.0f) on = true;

            if(bx >= 2 && bx <= 9 && abs(by - 14) <= (bx - 1) / 3) on = true;
            if(by >= 2 && by <= 8 && bx >= 10 && bx <= 22 && abs(bx - 16) <= (by - 2)) on = true;

            if(bx >= 30 && bx <= 39) {
                int h = (bx < 35) ? 2 : 2 + (bx - 35) * 2;
                if(abs(by - 14) <= h) on = true;
            }

            if(on) {
                fb_rect(x0 + bx * bs, y0 + by * bs, bs, bs, COLOR_BLACK);
            }
        }
    }

    fb_rect(x0 + 9 * bs, y0 + 11 * bs, bs * 2, bs * 2, COLOR_ORANGE);
    fb_rect(x0 + 6 * bs, y0 + 16 * bs, bs * 2, bs, COLOR_ORANGE);
}

/* Pixel-art floppy disk with a label and code lines. */
static void draw_floppy(int x0, int y0) {
    const int bs = 2;
    for(int by = 0; by < 32; by++) {
        for(int bx = 0; bx < 32; bx++) {
            if((bx < 2 && by < 2) || (bx > 29 && by < 2) ||
               (bx < 2 && by > 29) || (bx > 29 && by > 29)) {
                continue;
            }
            fb_rect(x0 + bx * bs, y0 + by * bs, bs, bs, COLOR_BLACK);
        }
    }

    fb_rect(x0 + 10 * bs, y0 + 1 * bs, 16 * bs, 4 * bs, COLOR_ORANGE);
    fb_rect(x0 + 5 * bs, y0 + 9 * bs, 22 * bs, 20 * bs, COLOR_ORANGE);

    fb_rect(x0 + 7 * bs, y0 + 12 * bs, 8 * bs, bs, COLOR_BLACK);
    fb_rect(x0 + 7 * bs, y0 + 16 * bs, 16 * bs, bs, COLOR_BLACK);
    fb_rect(x0 + 7 * bs, y0 + 20 * bs, 12 * bs, bs, COLOR_BLACK);
    fb_rect(x0 + 7 * bs, y0 + 24 * bs, 18 * bs, bs, COLOR_BLACK);
}

void updater_screen_init(void) {
    gpio_config_t bl_cfg = {
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = 1ULL << PIN_LCD_BL,
    };
    gpio_config(&bl_cfg);
    gpio_set_level(PIN_LCD_BL, 1);

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = PIN_LCD_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = PIN_LCD_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = SCR_W * STRIPE_H * sizeof(uint16_t) + 64,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus_cfg, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_io_spi_config_t io_cfg = {
        .dc_gpio_num = PIN_LCD_DC,
        .cs_gpio_num = PIN_LCD_CS,
        .pclk_hz = 40 * 1000 * 1000,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        /* One in-flight transfer: progress redraws reuse the same
         * framebuffer, so the next fill must not race a queued stripe. */
        .trans_queue_depth = 1,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_cfg, &io));

    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = PIN_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io, &panel_cfg, &s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(s_panel, true));
    ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(s_panel, true));
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(s_panel, true, false));
    ESP_ERROR_CHECK(esp_lcd_panel_set_gap(s_panel, 40, 53));

    const uint8_t colmod = 0x55;
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io, 0x3A, &colmod, 1));
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io, 0x13, NULL, 0));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));

    s_fb = heap_caps_malloc(
        SCR_W * SCR_H * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if(!s_fb) {
        ESP_LOGE(TAG, "framebuffer alloc failed");
        return;
    }

    s_ready = true;
}

void updater_screen_show(const char* title) {
    if(!s_ready || !s_fb) return;
    if(!title) title = "";

    fb_fill(COLOR_ORANGE);

    int scale = 3;
    if(text_width(title, scale) > SCR_W - 20) {
        scale = 2;
    }
    draw_text(10, 8, title, scale, COLOR_BLACK);
    draw_dolphin(12, 50);
    draw_floppy(158, 46);

    fb_flush();
}

void updater_screen_show_progress_title(
    const char* title,
    const char* stage,
    uint8_t percent) {
    if(!s_ready || !s_fb) return;
    if(!title) title = "";
    if(!stage) stage = "";
    if(percent > 100) percent = 100;

    fb_fill(COLOR_ORANGE);

    int scale = 3;
    if(text_width(title, scale) > SCR_W - 20) {
        scale = 2;
    }
    draw_text(12, 8, title, scale, COLOR_BLACK);

    /* Stage line left, percentage right, both above the pixel art. */
    draw_text(12, 32, stage, 2, COLOR_BLACK);
    char pct[8];
    snprintf(pct, sizeof(pct), "%u%%", (unsigned)percent);
    int pct_w = text_width(pct, 2);
    draw_text(SCR_W - 12 - pct_w, 32, pct, 2, COLOR_BLACK);

    draw_dolphin(12, 50);
    draw_floppy(158, 46);
    draw_progress_bar(12, 116, 216, 10, percent);

    fb_flush();
}

void updater_screen_show_progress(const char* stage, uint8_t percent) {
    updater_screen_show_progress_title("Updating...", stage, percent);
}

void updater_screen_show_error(const char* reason) {
    if(!s_ready || !s_fb) return;

    fb_fill(COLOR_ORANGE);

    draw_text_centered(14, "Update failed", 2, COLOR_BLACK);

    if(reason && reason[0]) {
        int scale = 2;
        if(text_width(reason, scale) > SCR_W - 16) {
            scale = 1;
        }
        draw_text_centered(46, reason, scale, COLOR_BLACK);
    }

    draw_text_centered(96, "BOOT: retry", 2, COLOR_BLACK);

    fb_flush();
}
