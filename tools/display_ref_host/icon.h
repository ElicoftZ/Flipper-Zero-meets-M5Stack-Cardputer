/* Host stub of <icon.h> for the display-reference harness.
 *
 * The real header pulls <core/common_defines.h>, which pulls FreeRTOS. The icon
 * type and the accessors are all the harness and components/assets use, so only
 * those are declared here. components/assets/assets_icons.c includes
 * <icon_i.h> for the struct, which this directory also provides. */

#pragma once

#include <stdint.h>

typedef struct Icon Icon;

uint16_t icon_get_width(const Icon* instance);
uint16_t icon_get_height(const Icon* instance);
uint32_t icon_get_frame_count(const Icon* instance);
const uint8_t* icon_get_frame_data(const Icon* instance, uint32_t frame);
