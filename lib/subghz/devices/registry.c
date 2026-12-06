#include "registry.h"

#include <boards/board.h>

#include "cc1101_int/cc1101_int_interconnect.h"
#ifdef BOARD_PIN_LORA_NSS
#include "sx1262_int/sx1262_int_interconnect.h"
#endif

#define TAG "SubGhzDeviceRegistry"

struct SubGhzDeviceRegistry {
    const SubGhzDevice** items;
    size_t size;
};

static SubGhzDeviceRegistry* subghz_device_registry = NULL;
extern const SubGhzDevice subghz_device_cc1101_ext;

/* Single source of truth for what gets registered; size is derived from it. */
static const SubGhzDevice* const subghz_device_registry_items[] = {
    &subghz_device_cc1101_int,
    &subghz_device_cc1101_ext,
#ifdef BOARD_PIN_LORA_NSS
    &subghz_device_sx1262_int,
#endif
};

void subghz_device_registry_init(void) {
    SubGhzDeviceRegistry* subghz_device =
        (SubGhzDeviceRegistry*)malloc(sizeof(SubGhzDeviceRegistry));
    const size_t count = COUNT_OF(subghz_device_registry_items);
    subghz_device->size = count;
    subghz_device->items = (const SubGhzDevice**)malloc(sizeof(SubGhzDevice*) * count);
    memcpy(subghz_device->items, subghz_device_registry_items, sizeof(SubGhzDevice*) * count);

    /* nano-format newlib prints %zu verbatim */
    FURI_LOG_I(TAG, "Loaded %u radio device", (unsigned)count);
    subghz_device_registry = subghz_device;
}

void subghz_device_registry_deinit(void) {
    free(subghz_device_registry->items);
    free(subghz_device_registry);
    subghz_device_registry = NULL;
}

bool subghz_device_registry_is_valid(void) {
    return subghz_device_registry != NULL;
}

const SubGhzDevice* subghz_device_registry_get_by_name(const char* name) {
    furi_assert(subghz_device_registry);

    if(name != NULL) {
        for(size_t i = 0; i < subghz_device_registry->size; i++) {
            if(strcmp(name, subghz_device_registry->items[i]->name) == 0) {
                return subghz_device_registry->items[i];
            }
        }
    }
    return NULL;
}

const SubGhzDevice* subghz_device_registry_get_by_index(size_t index) {
    furi_assert(subghz_device_registry);
    if(index < subghz_device_registry->size) {
        return subghz_device_registry->items[index];
    } else {
        return NULL;
    }
}
