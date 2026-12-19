#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/** Bring up the ST7789V2 panel and the 240x135 framebuffer. */
void updater_screen_init(void);

/** Paint the orange updater screen with the pixel title and art. */
void updater_screen_show(const char* title);

/** Paint the updater screen with live stage text and a 0-100% flash bar. */
void updater_screen_show_progress(const char* stage, uint8_t percent);

/** Same as show_progress but with a custom title (e.g. `Rolling back`). */
void updater_screen_show_progress_title(const char* title, const char* stage, uint8_t percent);

/** Paint the failure screen with the reason and the BOOT retry prompt. */
void updater_screen_show_error(const char* reason);

#ifdef __cplusplus
}
#endif
