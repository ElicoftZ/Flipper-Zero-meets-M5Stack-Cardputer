/**
 * GPS app icon -- 14x14 monochrome, single frame.
 *
 * A map pin: rounded head with an empty centre and a point below. Reads as a
 * position marker at tile size instead of borrowing A_GPIO_14 or the IR glyph.
 *
 * Frame data is one 0x00 (uncompressed) header byte followed by 14 rows of two
 * XBM bytes, LSB-first -- the same layout as the other hand-written firmware
 * icons in this tree.
 */
#include <assets_icons.h>
#include <icon_i.h>

static const uint8_t gps_icon_data[] = {
    0x00, /* uncompressed */
    0xE0, 0x01,
    0xF0, 0x03,
    0xB8, 0x03,
    0x18, 0x03,
    0x18, 0x03,
    0xB8, 0x03,
    0xF0, 0x03,
    0xE0, 0x01,
    0x60, 0x00,
    0x40, 0x00,
    0x00, 0x00,
    0x00, 0x00,
    0x00, 0x00,
    0x00, 0x00,
};

static const uint8_t* const gps_icon_frames[] = {gps_icon_data};

const Icon A_Gps_14 = {
    .width = 14,
    .height = 14,
    .frame_count = 1,
    .frame_rate = 0,
    .frames = gps_icon_frames,
};
