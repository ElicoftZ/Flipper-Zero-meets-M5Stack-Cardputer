#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define LORA_CALLSIGN_MAX 10
#define LORA_PRESET_COUNT 5
#define LORA_FREQ_COUNT   9
#define LORA_SF_MIN       5
#define LORA_SF_MAX       12
#define LORA_CR_MAX       4
#define LORA_BW_COUNT     10

/* Radio identity and PHY parameters. The SX126x driver owns the chip; this
 * struct is what the app persists and hands to it on every start. */
typedef struct {
    uint32_t frequency;
    uint8_t sf; /**< 5..12 */
    uint8_t bw; /**< Sx126xLoraBandwidth register value */
    uint8_t cr; /**< 1..4 -> 4/5..4/8 */
    int8_t power; /**< dBm */
    uint16_t preamble;
    uint16_t sync_word;
    bool crc;
    bool mesh_relay;
    char callsign[LORA_CALLSIGN_MAX];
    uint32_t node_id;
} LoraSettings;

void lora_settings_defaults(LoraSettings* settings);
bool lora_settings_load(LoraSettings* settings);
bool lora_settings_save(const LoraSettings* settings);

/* Copies the PHY half of a preset; callsign and node id stay. */
void lora_settings_apply_preset(LoraSettings* settings, uint8_t preset_index);

const char* lora_settings_preset_name(uint8_t preset_index);

/** Index of the preset the PHY matches, or LORA_PRESET_COUNT when it matches
 * none of them (the menu shows "Custom"). */
uint8_t lora_settings_match_preset(const LoraSettings* settings);
uint32_t lora_settings_frequency_at(uint8_t index);
void lora_settings_frequency_label(uint32_t frequency, char* out, size_t out_size);
const char* lora_settings_bw_label(uint8_t bw);
uint32_t lora_settings_bw_hz(uint8_t bw);
uint8_t lora_settings_bw_index(uint8_t bw);
uint8_t lora_settings_bw_from_index(uint8_t index);
uint8_t lora_settings_freq_index(uint32_t frequency);
