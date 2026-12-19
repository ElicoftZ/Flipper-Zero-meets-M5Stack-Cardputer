#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "lora_proto.h"

#define LORA_REGION_COUNT 2
#define LORA_REGION_US    0
#define LORA_REGION_EU    1

/* Radio identity and channel. The LongFast PHY is fixed (SF11/BW250/CR4/5,
 * preamble 16, sync 0x2B); the region picks the public slot frequency
 * (US 906.875 MHz / EU 869.525 MHz). This struct is what the app persists
 * to /ext/apps_data/meshtasic/config.txt. */
typedef struct {
    uint32_t frequency;
    uint8_t region; /**< 0 US, 1 EU */
    bool mesh_relay;
    bool ble; /**< expose the Meshtastic Phone API over BLE while the app is open */
    uint32_t node_id;
    char long_name[LORA_NAME_MAX];
    char short_name[LORA_SHORT_MAX];
    char channel[LORA_CHANNEL_MAX];
} LoraSettings;

void lora_settings_defaults(LoraSettings* settings);
bool lora_settings_load(LoraSettings* settings);
bool lora_settings_save(const LoraSettings* settings);

uint32_t lora_settings_frequency_at(uint8_t region_index);
const char* lora_settings_region_name(uint8_t region_index);
void lora_settings_frequency_label(uint32_t frequency, char* out, size_t out_size);
