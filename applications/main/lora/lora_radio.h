#pragma once

#include <furi.h>

#include "lora_proto.h"
#include "lora_settings.h"

typedef struct LoraRadio LoraRadio;

/* One received frame, handed to the app from the radio worker. */
typedef struct {
    bool valid;
    LoraPacket packet;
    int16_t rssi;
    int8_t snr;
    uint8_t raw_len;
    uint8_t raw[12];
    /* Set when a routing ACK/NAK (or a relayed copy of one of our frames)
     * matched an outstanding packet of ours. */
    bool ack;
    uint32_t ack_id;
    uint8_t ack_error;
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
    uint32_t last_portnum;
    uint8_t last_len;
    uint8_t last_raw[8];
    LoraSettings settings;
} LoraRadioStatus;

LoraRadio* lora_radio_alloc(
    const LoraSettings* settings,
    LoraRadioRxCallback callback,
    void* context);
void lora_radio_free(LoraRadio* radio);

/** Bring the SX1262 up with the LongFast PHY (SF11/BW250/CR4/5, preamble 16,
 * sync 0x2B) and start the worker. */
bool lora_radio_start(LoraRadio* radio);
void lora_radio_stop(LoraRadio* radio);
bool lora_radio_is_active(LoraRadio* radio);

/** Queue one broadcast text message. Fails when no radio is running or the
 * queue is full. Stores the packet id in *out_id when non-NULL so the caller
 * can match the ACK or routing error against it. */
bool lora_radio_send_text(
    LoraRadio* radio,
    const char* text,
    uint8_t len,
    uint32_t* out_id);

/** Queue one text message to a destination (LORA_MT_BROADCAST for broadcast).
 * Unicast messages ask for an ACK. Stores the packet id in *out_id when
 * non-NULL. */
bool lora_radio_send_text_to(
    LoraRadio* radio,
    uint32_t to,
    const char* text,
    uint8_t len,
    uint32_t* out_id);

/** Queue one broadcast NodeInfo. Fails when no radio is running or the queue
 * is full. Stores the packet id in *out_id when non-NULL. */
bool lora_radio_send_nodeinfo(
    LoraRadio* radio,
    const LoraNodeInfo* info,
    uint32_t* out_id);

void lora_radio_get_status(LoraRadio* radio, LoraRadioStatus* status);
