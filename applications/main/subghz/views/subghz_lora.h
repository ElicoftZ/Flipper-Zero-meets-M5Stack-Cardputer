#pragma once

#include <gui/view.h>
#include <stdbool.h>
#include <stdint.h>

/* LoRa scene view model. The engine thread owns the radio and publishes the
 * runtime fields; the input callback only changes the configuration fields
 * through the engine API, never the runtime ones directly. */
#define SUBGHZ_LORA_HEX_SHOWN 6

typedef struct {
    /* Formatted by the engine so the draw callback only prints. */
    char freq_label[16]; /* "915.000" */
    char param_a[24]; /* "SF10 BW125 [CR4/5]" */
    char param_b[24]; /* "PRE8 CRC1 PWR14 [SW12]" */
    char range_label[32]; /* "RNG Long 7.5km est" */
    char stat_label[64]; /* "tx12 rx3 -87dB+2 l16" */
    char notice[32]; /* last radio answer, empty when nothing to say */
    char hex_label[24]; /* "A1 B2 C3 D4 E5 F6" of the last payload */

    uint32_t tx_count;
    uint32_t rx_count;
    int16_t rssi; /* dBm of the last packet */
    int8_t snr; /* dB of the last packet, 0 when there was none */
    uint8_t last_len; /* bytes in the last payload */

    /* Runtime configuration, kept as indexes into the engine tables. */
    uint8_t field; /* SubGhzLoraField being edited */
    uint8_t range_index; /* SubGhzLoraRangePreset, or custom after an edit */
    uint8_t freq_index;
    uint8_t sf_index;
    uint8_t bw_index;
    uint8_t cr_index;
    uint8_t pre_index;
    uint8_t crc_index;
    uint8_t power_index;
    uint8_t sync_index;

    bool busy; /* a packet is going out right now */
    bool rx_active; /* the receive window was requested */
    bool rx_listening; /* the receive window is armed in the radio */
    bool radio_ok; /* the SX1262 answered and took the configuration */
    bool notice_is_error; /* the notice is a refusal, not a status */
    bool ldro; /* low data rate optimiser is on for the programmed SF/BW */

    bool tx_requested; /* set by the input callback, cleared by the engine */
    bool dirty; /* configuration changed, the engine must reprogram */
} SubGhzLoraModel;

View* subghz_lora_view_alloc(void);
void subghz_lora_view_free(View* view);
