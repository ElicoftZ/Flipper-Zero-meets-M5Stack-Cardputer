#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "usb_killer_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Parse a .usk script into a config.
 *
 * Line commands: name, mode, duration, burst, delay, cycles, descstart.
 * '#' starts a comment. Unknown commands and out-of-range values fail with a
 * message in error.
 */
bool usb_killer_script_load(
    const char* path,
    UsbKillerConfig* config,
    char* error,
    size_t error_size);

/** Fill config with a built-in profile. */
void usb_killer_script_defaults(UsbKillerConfig* config);

#ifdef __cplusplus
}
#endif
