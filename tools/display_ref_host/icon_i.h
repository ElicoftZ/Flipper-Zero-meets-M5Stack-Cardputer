/* Host stub of <icon_i.h>: the icon record layout, copied from
 * components/gui/icon_i.h so components/assets/assets_icons.c compiles on the
 * host with the same field order it has on the target. */

#pragma once

#include "icon.h"

struct Icon {
    const uint16_t width;
    const uint16_t height;
    const uint8_t frame_count;
    const uint8_t frame_rate;
    const uint8_t* const* frames;
};
