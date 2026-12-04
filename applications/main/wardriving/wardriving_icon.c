/**
 * Wardriving app icon — 14x14 monochrome, single frame.
 *
 * Deliberately distinct from A_Wifi_14 (the WLAN app icon): Wardriving used
 * to share that glyph in the main menu, so two entries rendered identically.
 * Bitmap is LSB-first, matching the assets pipeline (leading 0x00 header).
 */
#include <assets_icons.h>
#include <icon_i.h>

static const uint8_t wardriving_icon_data[] = {
    0x00,0x10,0x02,0x10,0x05,0x90,0x08,0x10,0x05,0x10,0x02,0xfc,0x0f,0xfe,
    0x1f,0xe6,0x19,0xe6,0x19,0xfe,0x1f,0xfe,0x1f,0x0c,0x0c,0x1e,0x1e,0x00,
    0x00,
};

static const uint8_t* const wardriving_icon_frames[] = {wardriving_icon_data};

const Icon A_Wardriving_14 = {
    .width = 14,
    .height = 14,
    .frame_count = 1,
    .frame_rate = 0,
    .frames = wardriving_icon_frames,
};
