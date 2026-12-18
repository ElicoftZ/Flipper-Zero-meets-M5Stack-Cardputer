#pragma once
#include "../types.h"

#include <stdbool.h>
#include <stdint.h>

#define SUBGHZ_DEVICE_SX1262_INT_NAME "sx1262_int"

extern const SubGhzDevice subghz_device_sx1262_int;

/* PA output for the GFSK plans this interconnect builds, in dBm (clamped to
 * the SX1262's -9..+22 window). Persists until changed; sx126x_configure_lora()
 * callers (the LoRa app) pass their own power and are unaffected. */
void subghz_device_sx1262_int_set_tx_power(int8_t dbm);

/* ------------------------------------------------------------------------- */
/* LoRa mode                                                                  */
/* ------------------------------------------------------------------------- */

/* The CC1101 plan path above is OOK/FSK, which is not what this chip is for:
 * the SX1262 is a LoRa modem that also speaks GFSK. This raw LoRa surface
 * drives the same static `sx1262` instance as the Sub-GHz presets, so the chip
 * has one owner (the HAL SPI lock) and the app only has to call begin() once.
 *
 * Everything here returns false when the chip did not answer or the requested
 * value is outside what the part can do -- there is no fallback that pretends
 * the packet went out. */

#define SUBGHZ_SX1262_LORA_SF_MIN   7
#define SUBGHZ_SX1262_LORA_SF_MAX   12
#define SUBGHZ_SX1262_LORA_CR_MIN   1 /* 4/5 */
#define SUBGHZ_SX1262_LORA_CR_MAX   4 /* 4/8 */
#define SUBGHZ_SX1262_LORA_PREAMBLE_DEFAULT 8

/* On-air sync word bytes, not the 0x0740 register pair: the driver spreads
 * them itself (0x12 -> 0x1424 private, 0x34 -> 0x3444 public). */
#define SUBGHZ_SX1262_LORA_SYNC_PRIVATE 0x12
#define SUBGHZ_SX1262_LORA_SYNC_PUBLIC  0x34

typedef struct {
    uint32_t frequency;
    uint8_t spreading_factor; /**< 7..12 */
    uint8_t bandwidth; /**< Sx126xLoraBandwidth */
    uint8_t coding_rate; /**< 1..4 -> 4/5..4/8 */
    uint16_t preamble_length;
    uint16_t sync_word; /**< 0x12 private / 0x34 public */
    bool crc;
    int8_t power_dbm; /**< clamped to -9..+22 */
} SubGhzSx1262LoraConfig;

/** Program the LoRa modem. Implies standby + packet type + frequency + PA. */
bool subghz_device_sx1262_lora_configure(const SubGhzSx1262LoraConfig* config);

/** Send one packet (1..255 bytes), blocking up to SX126X_TX_TIMEOUT_MS. Leaves
 * the chip in standby: the caller re-arms receive when it wants to listen. */
bool subghz_device_sx1262_lora_transmit(const uint8_t* data, uint8_t size);

/** Arm continuous receive for the configured LoRa parameters. */
bool subghz_device_sx1262_lora_receive(void);

/** True once a packet (or a CRC/header error) is waiting. */
bool subghz_device_sx1262_lora_packet_ready(void);

/** True when the waiting packet passed CRC (always true when CRC is off). */
bool subghz_device_sx1262_lora_packet_crc_ok(void);

/** Copy the waiting packet out and re-arm receive. rssi/snr belong to that
 * packet (SNR is 0 on a non-LoRa packet type). Size is clamped to 255. */
bool subghz_device_sx1262_lora_read_packet(
    uint8_t* data,
    uint8_t* size,
    float* rssi,
    float* snr);

/** Channel activity detection: true when a LoRa preamble is on the air. */
bool subghz_device_sx1262_lora_channel_active(void);

/** Park the radio in standby, no carrier and no receive armed. */
void subghz_device_sx1262_lora_idle(void);
