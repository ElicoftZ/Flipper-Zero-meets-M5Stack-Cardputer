/**
 * LoRa app icon -- 14x14 monochrome, single frame.
 *
 * The Meshtastic-style mark: a detached left stroke and a peaked chevron,
 * solid black on transparent. Drawn on the 14x14 menu grid, so it reads at
 * tile size instead of borrowing the Sub-GHz remote glyph.
 *
 * Frame data is one 0x00 (uncompressed) header byte followed by 14 rows of
 * two XBM bytes, LSB-first -- the same layout as the other hand-written
 * firmware icons in this tree.
 */
#include <assets_icons.h>
#include <icon_i.h>

static const uint8_t lora_icon_data[] = {
    0x00, /* uncompressed */
    0x00, 0x00,
    0x00, 0x00,
    0x00, 0x00,
    0x60, 0x06,
    0x60, 0x06,
    0x30, 0x0E,
    0x30, 0x0F,
    0x30, 0x0F,
    0x18, 0x1B,
    0x18, 0x1B,
    0x98, 0x19,
    0x8C, 0x31,
    0x8C, 0x31,
    0x00, 0x00,
};

static const uint8_t* const lora_icon_frames[] = {lora_icon_data};

const Icon A_Lora_14 = {
    .width = 14,
    .height = 14,
    .frame_count = 1,
    .frame_rate = 0,
    .frames = lora_icon_frames,
};
