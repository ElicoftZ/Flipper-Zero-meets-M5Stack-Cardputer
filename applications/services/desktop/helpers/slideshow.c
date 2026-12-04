#include "slideshow.h"

#include <compress.h>
#include <furi.h>
#include <storage/storage.h>

#define SLIDESHOW_MAGIC           0x72676468
#define SLIDESHOW_MAX_WIDTH       128
#define SLIDESHOW_MAX_HEIGHT      64
#define SLIDESHOW_MAX_BITMAP_SIZE ((SLIDESHOW_MAX_WIDTH / 8) * SLIDESHOW_MAX_HEIGHT)

extern const uint8_t firstboot_bin_start[] asm("_binary_firstboot_bin_start");
extern const uint8_t firstboot_bin_end[] asm("_binary_firstboot_bin_end");

struct Slideshow {
    uint8_t width;
    uint8_t height;
    uint8_t count;
    uint8_t current_frame;
    const uint8_t** frames;
    uint8_t* file_data;
};

typedef struct {
    uint32_t magic;
    uint8_t version;
    uint8_t width;
    uint8_t height;
    uint8_t frame_count;
} SlideshowFileHeader;

_Static_assert(sizeof(SlideshowFileHeader) == 8, "Incorrect slideshow header size");

Slideshow* slideshow_alloc(void) {
    return calloc(1, sizeof(Slideshow));
}

static void slideshow_reset(Slideshow* slideshow) {
    free(slideshow->frames);
    free(slideshow->file_data);
    *slideshow = (Slideshow){0};
}

void slideshow_free(Slideshow* slideshow) {
    if(!slideshow) return;
    slideshow_reset(slideshow);
    free(slideshow);
}

static bool slideshow_parse(
    Slideshow* slideshow,
    const uint8_t* data,
    size_t size,
    bool validate_frames) {
    SlideshowFileHeader header;
    if(size < sizeof(header)) return false;
    memcpy(&header, data, sizeof(header));
    if(header.magic != SLIDESHOW_MAGIC || header.version != 1 || !header.frame_count ||
       !header.width || header.width > SLIDESHOW_MAX_WIDTH || !header.height ||
       header.height > SLIDESHOW_MAX_HEIGHT) return false;

    const uint8_t** frames = calloc(header.frame_count, sizeof(*frames));
    if(!frames) return false;

    size_t offset = sizeof(header);
    const size_t bitmap_size = ((header.width + 7U) / 8U) * header.height;
    Compress* decoder = validate_frames ?
                            compress_alloc(CompressTypeHeatshrink, &compress_config_heatshrink_default) :
                            NULL;
    uint8_t* bitmap = validate_frames ? malloc(SLIDESHOW_MAX_BITMAP_SIZE + 4) : NULL;
    bool valid = !validate_frames || (decoder && bitmap);
    for(uint8_t i = 0; valid && i < header.frame_count; i++) {
        if(size - offset < 2) {
            valid = false;
            break;
        }
        const size_t frame_size = data[offset] | ((size_t)data[offset + 1] << 8);
        offset += 2;
        if(!frame_size || frame_size > size - offset) {
            valid = false;
            break;
        }
        const uint8_t* frame = data + offset;
        if(frame[0] == 0) {
            valid = frame_size == bitmap_size + 1;
        } else if(frame[0] == 1 && frame_size >= 4) {
            const size_t compressed_size = frame[2] | ((size_t)frame[3] << 8);
            valid = compressed_size && compressed_size == frame_size - 4;
            if(valid && validate_frames) {
                size_t decoded_size = 0;
                valid = compress_decode(
                            decoder, (uint8_t*)frame, frame_size, bitmap,
                            SLIDESHOW_MAX_BITMAP_SIZE + 4, &decoded_size) &&
                        decoded_size == bitmap_size;
            }
        } else {
            valid = false;
        }
        frames[i] = frame;
        offset += frame_size;
    }
    if(decoder) compress_free(decoder);
    free(bitmap);
    if(!valid) {
        free(frames);
        return false;
    }

    slideshow->width = header.width;
    slideshow->height = header.height;
    slideshow->count = header.frame_count;
    slideshow->frames = frames;
    return true;
}

bool slideshow_load(Slideshow* slideshow, const char* path) {
    slideshow_reset(slideshow);
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    bool loaded = false;
    if(storage_file_open(file, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        const uint64_t size = storage_file_size(file);
        if(size >= sizeof(SlideshowFileHeader) && size <= UINT16_MAX) {
            slideshow->file_data = malloc(size);
            if(slideshow->file_data && storage_file_read(file, slideshow->file_data, size) == size) {
                loaded = slideshow_parse(slideshow, slideshow->file_data, size, true);
            }
        }
    }
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    if(!loaded) slideshow_reset(slideshow);
    return loaded;
}

bool slideshow_load_builtin(Slideshow* slideshow) {
    slideshow_reset(slideshow);
    return slideshow_parse(
        slideshow,
        firstboot_bin_start,
        (size_t)(firstboot_bin_end - firstboot_bin_start),
        false);
}

bool slideshow_is_loaded(Slideshow* slideshow) {
    return slideshow && slideshow->count;
}

bool slideshow_is_one_page(Slideshow* slideshow) {
    return slideshow && slideshow->count == 1;
}

bool slideshow_advance(Slideshow* slideshow) {
    if(!slideshow || slideshow->current_frame + 1 >= slideshow->count) return false;
    slideshow->current_frame++;
    return true;
}

void slideshow_goback(Slideshow* slideshow) {
    if(slideshow && slideshow->current_frame) slideshow->current_frame--;
}

void slideshow_draw(Slideshow* slideshow, Canvas* canvas, uint8_t x, uint8_t y) {
    furi_assert(slideshow && slideshow->current_frame < slideshow->count);
    canvas_draw_bitmap(
        canvas, x, y, slideshow->width, slideshow->height,
        slideshow->frames[slideshow->current_frame]);
}
