#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char* name;
    const uint8_t* data;
    uint16_t length;
} UsbKillerDescriptor;

/** Number of report descriptors in the built-in fuzz set. */
uint16_t usb_killer_descriptor_count(void);

/** Descriptor at index, wrapping the set. */
const UsbKillerDescriptor* usb_killer_descriptor_at(uint16_t index);

#ifdef __cplusplus
}
#endif
