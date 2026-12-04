#pragma once

#include "furi_hal_usb_hid.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Internal HID backend interface.
 * Two implementations ship: a TinyUSB-based one for SoCs with USB-OTG
 * (furi_hal_usb_hid_tinyusb.c) and a no-op stub for others
 * (furi_hal_usb_hid_stub.c). furi_hal_usb.c dispatches here when the
 * usb_hid interface is selected via furi_hal_usb_set_config(). */
bool furi_hal_usb_hid_backend_start(const FuriHalUsbHidConfig* cfg);
bool furi_hal_usb_hid_backend_stop(void);

/* U2F/FIDO CTAPHID HID device backend (installs a U2F HID descriptor instead of
 * the keyboard/mouse one). Reinstalls TinyUSB with the U2F config. */
bool furi_hal_usb_hid_u2f_backend_start(void);
bool furi_hal_usb_hid_u2f_backend_stop(void);

/* HID fuzz backend: installs a caller-supplied report descriptor and exposes
 * raw report transmission. Used by the USB Killer app to test host HID stacks.
 * The descriptor is registered with furi_hal_usb_hid_fuzz_descriptor_set()
 * before the interface is selected. */
bool furi_hal_usb_hid_fuzz_backend_start(const FuriHalUsbHidConfig* cfg);
bool furi_hal_usb_hid_fuzz_backend_stop(void);

#ifdef __cplusplus
}
#endif
