/**
 * @file furi_hal_display_qemu.h
 * QEMU-only display sink.
 *
 * QEMU (Espressif fork) emulates the CPU, RAM, flash and UART, but not the
 * ST7789V2 panel, its SPI2 bus or its DMA. When CONFIG_FLIPPER_QEMU_DISPLAY is
 * set, the display commit loop feeds this sink instead of calling
 * esp_lcd_panel_draw_bitmap(): rects are composited into an internal RGB565
 * framebuffer and each complete frame is flattened to a P6 PPM file that the
 * host capture tool can read.
 *
 * This translation unit is not compiled on real hardware. There, the three
 * entry points below do not exist and the commit path keeps pushing pixels to
 * the panel through esp_lcd.
 *
 * Threading: init() must complete before the GUI thread starts committing;
 * draw() and frame_end() are both called from the single display commit thread
 * and take no locks. Init is CPU-side only (heap + one partition lookup).
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Create the framebuffer and the capture target.
 *
 * Allocates panel_w * panel_h RGB565 words in internal RAM, a P6 PPM image
 * buffer (sequence word + ASCII header + panel_w * panel_h * 3 pixels), binds a
 * filesystem path when one is writable, and falls back to a raw flash window
 * (which lives in the QEMU -drive flash image) when no filesystem is mounted. Idempotent for the same dimensions.
 *
 * Bounded: dimensions above QEMU_PANEL_MAX_W/H are refused. Fail-closed: a
 * failed allocation leaves the sink disabled instead of half-alive.
 *
 * @param      panel_w  panel width in pixels (240 on the Cardputer-ADV)
 * @param      panel_h  panel height in pixels (135 on the Cardputer-ADV)
 */
void furi_hal_display_qemu_init(size_t panel_w, size_t panel_h);

/**
 * Composite one panel rect of RGB565 into the framebuffer.
 *
 * The incoming words are byte-swapped for the ESP32-S3 SPI path, so each is
 * un-swapped before it is stored. The rect is clipped to the panel: a rect that
 * starts outside is dropped, one that overruns is truncated, and nothing is ever
 * written past the framebuffer. Marks the frame dirty; a rect that reaches the
 * bottom panel row also closes the frame, so the capture works even if the
 * caller never sends frame_end().
 *
 * Cheap and allocation-free: one bounds check plus a row copy per call.
 *
 * @param      x              left panel column of the rect
 * @param      y              top panel row of the rect
 * @param      w              rect width in pixels
 * @param      h              rect height in pixels
 * @param      rgb565_swapped rect pixels, row-major, w words per row
 */
void furi_hal_display_qemu_draw(
    size_t x,
    size_t y,
    size_t w,
    size_t h,
    const uint16_t* rgb565_swapped);

/**
 * Flatten and write the frame if anything was drawn since the last write.
 *
 * At most one capture write per frame, and none when the frame is not dirty.
 * This is optional: draw() closes a frame on the bottom panel row by itself.
 * A failed write never blocks or retries the GUI thread; the next commit
 * produces a fresh frame.
 */
void furi_hal_display_qemu_frame_end(void);

#ifdef __cplusplus
}
#endif
