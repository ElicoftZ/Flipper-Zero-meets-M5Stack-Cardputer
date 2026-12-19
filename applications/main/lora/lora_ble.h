#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lora_proto.h"

typedef struct LoraApp LoraApp;
typedef struct LoraBle LoraBle;

/* One text message the phone wrote to ToRadio, waiting for the app thread to
 * put it on the mesh (the NimBLE host task must not drive the SX1262). */
typedef struct {
    uint32_t to; /**< 0 / LORA_MT_BROADCAST = primary channel broadcast */
    uint8_t length;
    uint8_t text[LORA_TEXT_MAX];
} LoraBleTx;

/* Start the Meshtastic Phone API (advertise the Meshtastic service and expose
 * ToRadio/FromRadio/FromNum over BLE) when the Phone BLE setting is on.
 * Refuses with an on-screen notice when Bluetooth's RAM was taken by Wi-Fi or
 * the heap is below the BLE gate. Returns false when not started. */
bool lora_ble_start(LoraApp* app);

/* Tear the BLE transport down and free it (idempotent). */
void lora_ble_stop(LoraApp* app);

bool lora_ble_is_active(LoraApp* app);

/* Hand a received mesh frame to the phone as a FromRadio MeshPacket.
 * Thread-safe: called from the radio worker. */
void lora_ble_rx_packet(LoraApp* app, const LoraPacket* packet, int16_t rssi, int8_t snr);

/* Hand a learned node to the phone as a FromRadio NodeInfo. Thread-safe:
 * called from the radio worker. */
void lora_ble_node_info(
    LoraApp* app,
    uint32_t src,
    const char* long_name,
    const char* short_name,
    uint8_t hw_model,
    uint8_t hops,
    int8_t snr);

/* Take the text message the phone wrote over ToRadio, if any. The app thread
 * sends it with lora_radio_send_text_to(). */
bool lora_ble_take_text(LoraApp* app, LoraBleTx* out);
