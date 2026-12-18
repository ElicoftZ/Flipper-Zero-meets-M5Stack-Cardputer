#pragma once

#include <gui/view.h>
#include <stdbool.h>
#include <stdint.h>

#include "helpers/subghz_custom_event.h"

/* Sub-GHz LoRa mode (SX1262 / M5Stack Cap LoRa).
 *
 * The Cap LoRa is a LoRa modem that also speaks GFSK. It has no OOK modulator,
 * no constant carrier and no asynchronous bit stream, so the Sub-GHz app's OOK
 * presets, its raw .sub replay and the CW jammer cannot work through it. This
 * mode is where the radio does what its data sheet says it can do:
 *
 *   TX  a raw LoRa packet, built in this file, not a Flipper protocol frame;
 *   RX  a raw LoRa packet, with the packet RSSI/SNR and a hex head of the
 *       payload on screen.
 *
 * The radio is configured for the LoRaWAN PHY surface: SF7..SF12, BW 125/250/500
 * kHz, CR 4/5..4/8, preamble 8/12/16, explicit header, CRC on or off and the
 * two LoRa sync words (0x12 private, 0x34 public). The low data rate optimiser
 * is the radio's, not a field: the driver turns it on when a symbol lasts more
 * than 16 ms, which is exactly SF11/BW125 and SF12/BW125 here, and the
 * frequency row prints `LDRO` when it is on.
 *
 * The SX1262 also has SF5/SF6 and BW 7.8..62.5 kHz; this mode deliberately
 * offers the LoRaWAN set and refuses the rest on screen instead of wrapping or
 * rounding silently:
 *
 *   `SF5-6 not offered`        below SF7 on the spreading factor field
 *   `narrow BW not offered`    below 125 kHz on the bandwidth field
 *   `BW max 500`               above 500 kHz on the bandwidth field
 *   `TX not allowed here`      a frequency the HAL refuses to transmit on
 *   `max 255 bytes`            a payload over the 255-byte LoRa ceiling
 *   `raw PHY, no LoRaWAN`      startup: no MAC, no join, no encryption
 *   `explicit header only`     startup: the length rides in the frame, so an
 *                              implicit-header peer cannot be served
 *
 * The payload length is fixed at SUBGHZ_LORA_TX_PAYLOAD bytes and the 255-byte
 * ceiling is checked before the buffer is written.
 *
 * The RANGE field is a link-budget preset, not a separate register: each preset
 * sets spacing factor, bandwidth and PA output together, and the engine prints
 * the distance that budget supports on the log-distance model documented in
 * subghz_lora.c:
 *
 *   Short   SF7  BW500 +5 dBm   LDRO off
 *   Medium  SF9  BW250 +14 dBm  LDRO off
 *   Long    SF11 BW125 +14 dBm  LDRO on
 *   Max     SF12 BW125 +22 dBm  LDRO on
 *
 * The distance is an estimate for a clear line of sight over open ground, marked
 * `est` on screen; it is not a measurement.
 *
 * Every transmit goes through furi_hal_subghz_is_tx_allowed(), every receive
 * runs inside a bounded window, and the engine leaves the radio in standby when
 * the scene closes. */

#define SUBGHZ_LORA_PAYLOAD_MAX  255
#define SUBGHZ_LORA_TX_PAYLOAD   16
#define SUBGHZ_LORA_RX_WINDOW_MS 5000

typedef enum {
    SubGhzLoraFieldFrequency = 0,
    SubGhzLoraFieldRange,
    SubGhzLoraFieldSpreading,
    SubGhzLoraFieldBandwidth,
    SubGhzLoraFieldCodingRate,
    SubGhzLoraFieldPreamble,
    SubGhzLoraFieldCrc,
    SubGhzLoraFieldPower,
    SubGhzLoraFieldSyncWord,
    SubGhzLoraFieldCount,
} SubGhzLoraField;

typedef struct SubGhzLora SubGhzLora;

typedef void (*SubGhzLoraCallback)(SubGhzCustomEvent event, void* context);

SubGhzLora* subghz_lora_alloc(void);
void subghz_lora_free(SubGhzLora* instance);

View* subghz_lora_get_view(SubGhzLora* instance);

void subghz_lora_set_callback(
    SubGhzLora* instance,
    SubGhzLoraCallback callback,
    void* context);

/* Called on scene enter / exit. start() spawns the radio thread, which probes
 * the chip and publishes the refusal instead of blocking when it is absent;
 * stop() joins the thread and parks the radio in standby. */
void subghz_lora_start(SubGhzLora* instance);
void subghz_lora_stop(SubGhzLora* instance);

/* Live controls (view input); safe in any radio state. */
void subghz_lora_next_field(SubGhzLora* instance, int8_t direction);
void subghz_lora_change_value(SubGhzLora* instance, int8_t direction);
void subghz_lora_request_tx(SubGhzLora* instance);
void subghz_lora_toggle_rx(SubGhzLora* instance);
void subghz_lora_back(SubGhzLora* instance);
