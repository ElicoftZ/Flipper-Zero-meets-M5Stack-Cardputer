#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Install the HID, CDC and MSC interfaces for an active USB session. */
bool furi_hal_usb_composite_install(
    uint16_t vid,
    uint16_t pid,
    const char* manuf,
    const char* product);

bool furi_hal_usb_composite_is_installed(void);

/* Stop the installed OTG driver and restore the S3 serial/JTAG port. */
bool furi_hal_usb_driver_stop(void);

bool furi_hal_usb_composite_uninstall(void);

#ifdef __cplusplus
}
#endif
