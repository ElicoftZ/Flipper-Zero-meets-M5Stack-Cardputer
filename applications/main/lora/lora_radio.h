#pragma once

#include <furi.h>

#include "lora_proto.h"
#include "lora_settings.h"

typedef struct LoraRadio LoraRadio;

/* One received frame, handed to the app from the radio worker.
 *
 * For a valid packet the payload pointer aliases the worker's RX buffer and is
 * only valid for the duration of the callback: copy anything you keep. */
typedef struct {
    bool valid;
    LoraPacket packet;
    int16_t rssi;
    int8_t snr;
    uint8_t raw_len;
    uint8_t raw[12];
} LoraRxEvent;

typedef void (*LoraRadioRxCallback)(const LoraRxEvent* event, void* context);

typedef struct {
    bool active;
    uint32_t rx_count;
    uint32_t tx_count;
    uint32_t tx_fail;
    uint32_t relay_count;
    uint32_t foreign_count;
    uint32_t crc_errors;
    int16_t rssi;
    int8_t snr;
    uint32_t last_rx_tick;
    uint32_t last_src;
    uint32_t last_id;
    uint8_t last_type;
    uint8_t last_len;
    uint8_t last_raw[8];
    LoraSettings settings;
} LoraRadioStatus;

LoraRadio* lora_radio_alloc(
    const LoraSettings* settings,
    LoraRadioRxCallback callback,
    void* context);
void lora_radio_free(LoraRadio* radio);

/** Bring the SX1262 up with the stored PHY settings and start the worker. */
bool lora_radio_start(LoraRadio* radio);
void lora_radio_stop(LoraRadio* radio);
bool lora_radio_is_active(LoraRadio* radio);

/** Queue one framed packet. Fails when no radio is running or the queue is full. */
bool lora_radio_send(
    LoraRadio* radio,
    uint8_t type,
    uint32_t dst,
    const uint8_t* payload,
    uint8_t len);

void lora_radio_get_status(LoraRadio* radio, LoraRadioStatus* status);
