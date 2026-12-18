/**
 * @file furi_hal_display_qemu.c
 * QEMU-only display sink: internal RGB565 framebuffer -> P6 PPM capture.
 *
 * Compiled only when CONFIG_FLIPPER_QEMU_DISPLAY is set (sdkconfig.qemu, and
 * the CMake gate in components/furi_hal/CMakeLists.txt). The real-hardware
 * build does not see this file at all.
 *
 * Capture targets, in order:
 *   1. a writable filesystem path (SD card first, then the internal mounts);
 *   2. a raw flash window — a "spiffs" data partition when the layout has one,
 *      otherwise the free tail of the chip above every partition. Either way
 *      it lands in the -drive flash image the host already has on disk, so the
 *      frame can be carved out with a byte copy even though QEMU models neither
 *      the SD card nor anything that could mount it.
 *
 * Exactly one of the two is written per frame.
 */

#include "furi_hal_display_qemu.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_partition.h>
#include <esp_flash.h>

static const char* TAG = "DisplayQemu";

/* Bounds so a corrupt caller cannot ask for an absurd allocation. The
 * Cardputer-ADV ST7789V2 is 240x135, well inside these. */
#define QEMU_PANEL_MAX_W 512
#define QEMU_PANEL_MAX_H 512

/* "P6\n<w> <h>\n255\n" is under 16 bytes for a bounded panel. */
#define QEMU_PPM_HEADER_MAX 24

/* Magic + frame counter in front of the PPM image. The counter changes every
 * frame so a host tool can tell a torn frame from a complete one. */
#define QEMU_SEQ_LEN 8
#define QEMU_SEQ_MAGIC 0x514D504DU /* "QMPM", little-endian */

/* Erase window in flash, rounded up to 4 KB sectors at init (0x18000 for a
 * 240x135 frame). Every frame is rewritten from scratch, so the window is
 * erased each time: NOR flash can only be programmed after an erase. This is a
 * QEMU-only path; the region is never touched on real hardware because this
 * file is not compiled there. */
#define QEMU_FLASH_SECTOR 0x1000U

/* Re-probe the filesystem this often after every candidate failed, so an SD
 * card that mounts after boot starts the capture without a reboot. */
#define QEMU_REPROBE_FRAMES 64

typedef enum {
    QemuPathUnknown = 0, /* probe on the next frame */
    QemuPathReady, /* qemu.path is writable */
    QemuPathDisabled, /* no path; the flash mirror carries the frame */
} QemuPathState;

static struct {
    size_t w;
    size_t h;
    uint16_t* fb; /* w * h RGB565, native word order */
    uint8_t* image; /* QEMU_SEQ_LEN + header + w * h * 3 */
    char ppm_header[QEMU_PPM_HEADER_MAX];
    size_t ppm_len; /* ASCII header + pixel bytes, without the seq word */
    size_t erase_len; /* flash window, rounded up to QEMU_FLASH_SECTOR */
    const char* path;
    QemuPathState path_state;
    uint32_t flash_addr; /* raw capture window in flash, 0 = disabled */
    uint32_t probe_ticks;
    uint32_t seq;
    bool dirty;
    bool write_warned;
} qemu = {
    .path_state = QemuPathUnknown,
};

/* First entry that opens for writing wins. A mount that is absent or read-only
 * fails the probe and is skipped. FURI_HAL_DISPLAY_QEMU_PATH is a string
 * literal override the QEMU build can set for a bespoke mount point. */
static const char* const qemu_candidates[] = {
#ifdef FURI_HAL_DISPLAY_QEMU_PATH
    FURI_HAL_DISPLAY_QEMU_PATH,
#endif
    "/sdcard/qemu_frame.ppm",
    "/sd/qemu_frame.ppm",
    "/qemu_frame.ppm",
    "/spiffs/qemu_frame.ppm",
    "/littlefs/qemu_frame.ppm",
};

static const char* qemu_pick_path(void) {
    const size_t count = sizeof(qemu_candidates) / sizeof(qemu_candidates[0]);
    for(size_t i = 0; i < count; i++) {
        FILE* f = fopen(qemu_candidates[i], "wb");
        if(!f) continue;
        /* A probe that cannot be closed is not writable either. */
        if(fclose(f) == 0) return qemu_candidates[i];
    }
    return NULL;
}

/* Expand 5/6/5 to 8/8/8 by replicating the top bits into the low ones:
 * v << 3 | v >> 2 for 5 bits, v << 2 | v >> 4 for 6 bits. */
static inline void qemu_expand565(uint16_t v, uint8_t* out) {
    const uint8_t r5 = (uint8_t)((v >> 11) & 0x1FU);
    const uint8_t g6 = (uint8_t)((v >> 5) & 0x3FU);
    const uint8_t b5 = (uint8_t)(v & 0x1FU);
    out[0] = (uint8_t)((r5 << 3) | (r5 >> 2));
    out[1] = (uint8_t)((g6 << 2) | (g6 >> 4));
    out[2] = (uint8_t)((b5 << 3) | (b5 >> 2));
}

/* Raw flash address of the capture window, or 0 when the layout leaves no safe
 * room. The window sits at the top of the chip, above every partition, which is
 * the only flash region the running image never maps, and below the diagnostic
 * pages so a frame can never erase the ring that records what happened. */
/* The top of the image is reserved: the capture window must never overlap
 * anything else that writes flash while the emulator runs. furi_hal_diag.c keeps
 * its ring at 0x7FF000 and its control page at 0x7FE000, so the free tail ends
 * below them. Without this the erase window swallowed the diag pages and every
 * frame erased the ring it uses to prove what happened. */
#define QEMU_FLASH_RESERVED_TOP (0x800000U - 0x2000U)

static uint32_t qemu_flash_window(size_t len) {
    /* No partition branch: the capture only ever writes the free tail above every
     * partition. A live spiffs (dualboot_8mb) would have its first 96 KB erased
     * on the first frame, and the capture does not need it. */

    uint32_t size = 0;
    if(esp_flash_get_size(NULL, &size) != ESP_OK || size < len) return 0;

    uint32_t top = 0;
    esp_partition_iterator_t it =
        esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, NULL);
    while(it) {
        const esp_partition_t* p = esp_partition_get(it);
        if(p && (uint32_t)p->address + p->size > top) top = (uint32_t)p->address + p->size;
        it = esp_partition_next(it); /* frees the old node, NULL at the end */
    }

    const uint32_t start = (size - (uint32_t)len) & ~(uint32_t)(QEMU_FLASH_SECTOR - 1);
    /* Clamp instead of refusing: the free tail always ends at the top of the
     * chip, so a window that crosses the reserved diag pages only has to move
     * down, never be abandoned. Refusing here left every capture disabled. */
    uint32_t window = start;
    if(window + (uint32_t)len > QEMU_FLASH_RESERVED_TOP) {
        window = (QEMU_FLASH_RESERVED_TOP - (uint32_t)len) & ~(uint32_t)(QEMU_FLASH_SECTOR - 1);
    }
    if(window < top) return 0;
    return window;
}

/* True when the frame reached the capture target. Fail-closed: a short or failed
 * write is reported once and never retried for the same frame. */
static bool qemu_write_flash(void) {
    if(qemu.flash_addr == 0) return false;

    const size_t total = QEMU_SEQ_LEN + qemu.ppm_len;
    esp_err_t err =
        esp_flash_erase_region(NULL, qemu.flash_addr, (uint32_t)qemu.erase_len);
    if(err == ESP_OK) {
        err = esp_flash_write(NULL, qemu.image, qemu.flash_addr, (uint32_t)total);
    }
    if(err != ESP_OK && !qemu.write_warned) {
        qemu.write_warned = true;
        ESP_LOGW(TAG, "flash capture failed: %s", esp_err_to_name(err));
    }
    return err == ESP_OK;
}

static bool qemu_write_path(void) {
    if(qemu.path_state != QemuPathReady) return false;

    FILE* f = fopen(qemu.path, "wb");
    if(!f) {
        /* The mount went away (card pulled, VFS unmounted): re-probe. */
        qemu.path_state = QemuPathUnknown;
        return false;
    }

    const uint8_t* data = qemu.image + QEMU_SEQ_LEN;
    const size_t wrote = fwrite(data, 1, qemu.ppm_len, f);
    const bool closed = fclose(f) == 0;
    if(wrote != qemu.ppm_len || !closed) {
        if(!qemu.write_warned) {
            qemu.write_warned = true;
            ESP_LOGW(
                TAG,
                "short capture write (%u/%u bytes)",
                (unsigned)wrote,
                (unsigned)qemu.ppm_len);
        }
        return false;
    }
    return true;
}

static bool qemu_alloc_image(void);

/* One flatten + one sink write per call. Sequence: flatten, bump the counter,
 * clear dirty, then write. Clearing first means a filesystem that fails hard
 * cannot make the GUI thread retry the same frame forever. */
static void qemu_flush_frame(void) {
    if(!qemu.fb) return;
    /* The PPM image is allocated on the first committed frame, not at init:
     * 240x135 needs 97 KB and this board has no PSRAM, so taking it before
     * Furi starts left the GUI with ~380 B and desktop_alloc() died in
     * popup_alloc(). */
    if(!qemu.image && !qemu_alloc_image()) return;

    if(qemu.path_state != QemuPathReady) {
        const uint32_t tick = ++qemu.probe_ticks;
        const bool due = (qemu.path_state == QemuPathUnknown) ||
                         ((tick % QEMU_REPROBE_FRAMES) == 0);
        if(due) {
            qemu.path = qemu_pick_path();
            qemu.path_state = qemu.path ? QemuPathReady : QemuPathDisabled;
            if(qemu.path) ESP_LOGI(TAG, "capture -> %s", qemu.path);
        }
    }

    uint8_t* pixels = qemu.image + QEMU_SEQ_LEN + qemu.ppm_header_len;
    const size_t count = qemu.w * qemu.h;
    for(size_t i = 0; i < count; i++) qemu_expand565(qemu.fb[i], pixels + i * 3);

    qemu.seq++;
    memcpy(qemu.image + 4, &qemu.seq, sizeof(qemu.seq));

    qemu.dirty = false;

    if(qemu_write_path()) return;
    /* One sink per frame: the flash mirror is the fallback, not an addition. */
    qemu_write_flash();
}

void furi_hal_display_qemu_init(size_t panel_w, size_t panel_h) {
    if(panel_w == 0 || panel_h == 0 || panel_w > QEMU_PANEL_MAX_W ||
       panel_h > QEMU_PANEL_MAX_H) {
        ESP_LOGE(TAG, "refusing panel %u x %u", (unsigned)panel_w, (unsigned)panel_h);
        return;
    }
    if(qemu.fb && qemu.w == panel_w && qemu.h == panel_h) return;

    if(qemu.fb) heap_caps_free(qemu.fb);
    if(qemu.image) heap_caps_free(qemu.image);
    memset(&qemu, 0, sizeof(qemu));

    qemu.w = panel_w;
    qemu.h = panel_h;

    char header[QEMU_PPM_HEADER_MAX];
    const int header_len = snprintf(
        header, sizeof(header), "P6\n%u %u\n255\n", (unsigned)panel_w, (unsigned)panel_h);
    if(header_len <= 0 || (size_t)header_len >= sizeof(header)) {
        ESP_LOGE(TAG, "PPM header does not fit");
        return;
    }
    qemu.ppm_header_len = (size_t)header_len;
    /* Keep the envelope: the image itself is allocated on the first frame. */
    memcpy(qemu.ppm_header, header, (size_t)header_len);

    const size_t pixels = panel_w * panel_h;
    qemu.ppm_len = qemu.ppm_header_len + pixels * 3;

    /* The framebuffer is read by the commit path on every stripe, so it must be
     * internal RAM; it is the only allocation on the hot path. */
    qemu.fb = heap_caps_malloc(pixels * sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if(!qemu.fb) {
        ESP_LOGE(TAG, "no framebuffer for %u x %u", (unsigned)panel_w, (unsigned)panel_h);
        return;
    }
    /* Dark grey (not black), so a dropped first frame is visibly different from
     * a real black UI background. Native RGB565 word: the framebuffer is not
     * byte-swapped. */
    for(size_t i = 0; i < pixels; i++) qemu.fb[i] = 0x4208;

    const size_t image_len = QEMU_SEQ_LEN + qemu.ppm_len;

    /* Capture window: the free tail of the flash above every partition, clamped
     * below the diagnostic pages. Both land in the QEMU -drive image the host
     * already has on disk. Used only when no filesystem path is writable. */
    qemu.erase_len = (image_len + QEMU_FLASH_SECTOR - 1) & ~(size_t)(QEMU_FLASH_SECTOR - 1);
    qemu.flash_addr = qemu_flash_window(qemu.erase_len);
    if(qemu.flash_addr == 0) {
        ESP_LOGW(TAG, "no free flash window for the capture, filesystem only");
    }

    /* p6 image is allocated on the first committed frame, see qemu_flush_frame */
    ESP_LOGI(
        TAG,
        "sink %u x %u ready (fb %u B, image %u B, flash 0x%08x)",
        (unsigned)panel_w,
        (unsigned)panel_h,
        (unsigned)(pixels * sizeof(uint16_t)),
        (unsigned)image_len,
        (unsigned)qemu.flash_addr);
}

/* Allocate and pre-fill the PPM envelope once, at the first frame that needs
 * it. Internal RAM first: esp_partition_write needs a DRAM source. PSRAM is only
 * a last resort for boards that have it (the ADV does not). */
static bool qemu_alloc_image(void) {
    const size_t image_len = QEMU_SEQ_LEN + qemu.ppm_len;
    qemu.image = heap_caps_malloc(image_len, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if(!qemu.image) {
        qemu.image = heap_caps_malloc(image_len, MALLOC_CAP_8BIT);
        if(qemu.image) ESP_LOGW(TAG, "PPM image landed outside internal RAM");
    }
    if(!qemu.image) {
        ESP_LOGW(TAG, "no %u-byte PPM image, capture disabled", (unsigned)image_len);
        return false;
    }

    const uint32_t magic = QEMU_SEQ_MAGIC;
    memcpy(qemu.image, &magic, sizeof(magic));
    memcpy(qemu.image + QEMU_SEQ_LEN, qemu.ppm_header, qemu.ppm_header_len);
    return true;
}

void furi_hal_display_qemu_draw(
    size_t x,
    size_t y,
    size_t w,
    size_t h,
    const uint16_t* rgb565_swapped) {
    if(!qemu.fb || !rgb565_swapped) return;
    if(x >= qemu.w || y >= qemu.h) return;

    /* Source stride is the rect width as passed: clipping below only shortens
     * the copy, it never re-packs the incoming rows. */
    const size_t stride = w;
    if(w > qemu.w - x) w = qemu.w - x;
    if(h > qemu.h - y) h = qemu.h - y;
    if(w == 0 || h == 0) return;

    for(size_t row = 0; row < h; row++) {
        uint16_t* dst = qemu.fb + (y + row) * qemu.w + x;
        const uint16_t* src = rgb565_swapped + row * stride;
        for(size_t col = 0; col < w; col++) {
            /* Un-swap the S3 SPI byte order once, here: the framebuffer holds
             * native RGB565 words, the flatten below only expands bits. */
            const uint16_t s = src[col];
            dst[col] = (uint16_t)((s << 8) | (s >> 8));
        }
    }

    qemu.dirty = true;

    /* The commit loop pushes its last stripe at the bottom edge, so the frame is
     * complete here even when the caller never sends frame_end(). */
    if(y + h >= qemu.h) qemu_flush_frame();
}

void furi_hal_display_qemu_frame_end(void) {
    if(!qemu.dirty) return;
    qemu_flush_frame();
}
