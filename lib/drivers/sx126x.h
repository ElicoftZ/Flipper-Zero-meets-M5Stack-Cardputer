/**
 * @file sx126x.h
 * Semtech SX1261/SX1262/SX1268 driver (SPI, blocking, bounded waits).
 *
 * The SX126x has no asynchronous/direct-mode bit stream like the CC1101: it
 * transmits and receives framed packets only. Every wait in this driver is
 * bounded and returns false instead of spinning forever.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include <furi_hal_gpio.h>
#include <furi_hal_spi_types.h>

#define SX126X_MAX_PAYLOAD 255
#define SX126X_BUSY_TIMEOUT_MS 50
#define SX126X_TX_TIMEOUT_MS 4000
#define SX126X_RX_TIMEOUT_MS 4000

typedef enum {
    Sx126xPacketTypeGfsk = 0x00,
    Sx126xPacketTypeLora = 0x01,
} Sx126xPacketType;

/** LoRa bandwidth register values. */
typedef enum {
    Sx126xLoraBw7_8 = 0x00,
    Sx126xLoraBw10_4 = 0x08,
    Sx126xLoraBw15_6 = 0x01,
    Sx126xLoraBw20_8 = 0x09,
    Sx126xLoraBw31_25 = 0x02,
    Sx126xLoraBw41_7 = 0x0A,
    Sx126xLoraBw62_5 = 0x03,
    Sx126xLoraBw125 = 0x04,
    Sx126xLoraBw250 = 0x05,
    Sx126xLoraBw500 = 0x06,
} Sx126xLoraBandwidth;

/** GFSK receive bandwidth register values (bw_dsb). */
typedef enum {
    Sx126xGfskBw4_8 = 0x1F,
    Sx126xGfskBw5_8 = 0x17,
    Sx126xGfskBw7_3 = 0x0F,
    Sx126xGfskBw9_7 = 0x1E,
    Sx126xGfskBw11_7 = 0x16,
    Sx126xGfskBw14_6 = 0x0E,
    Sx126xGfskBw19_5 = 0x1D,
    Sx126xGfskBw23_4 = 0x15,
    Sx126xGfskBw29_3 = 0x0D,
    Sx126xGfskBw39_0 = 0x1C,
    Sx126xGfskBw46_9 = 0x14,
    Sx126xGfskBw58_6 = 0x0C,
    Sx126xGfskBw78_2 = 0x1B,
    Sx126xGfskBw93_8 = 0x13,
    Sx126xGfskBw117_3 = 0x0B,
    Sx126xGfskBw156_2 = 0x1A,
    Sx126xGfskBw187_2 = 0x12,
    Sx126xGfskBw234_3 = 0x0A,
    Sx126xGfskBw312_0 = 0x19,
    Sx126xGfskBw373_6 = 0x11,
    Sx126xGfskBw467_0 = 0x09,
} Sx126xGfskBandwidth;

typedef struct {
    uint32_t frequency;
    uint8_t spreading_factor; /**< 5..12 */
    uint8_t bandwidth; /**< Sx126xLoraBandwidth */
    uint8_t coding_rate; /**< 1..4 -> 4/5..4/8 */
    uint16_t preamble_length;
    uint16_t sync_word; /**< 0x12 private, 0x34 public */
    bool crc;
    bool invert_iq;
    int8_t power_dbm;
} Sx126xLoraConfig;

typedef struct {
    uint32_t frequency;
    uint32_t bitrate; /**< bits per second, 600..300000 */
    uint32_t deviation; /**< Hz */
    uint8_t rx_bandwidth; /**< Sx126xGfskBandwidth */
    uint16_t preamble_length;
    uint8_t sync_word_len; /**< 1..8 bytes */
    uint64_t sync_word;
    bool crc;
    bool whitening;
    int8_t power_dbm;
} Sx126xGfskConfig;

typedef struct {
    const FuriHalSpiBusHandle* handle;
    const GpioPin* reset;
    const GpioPin* busy;
    const GpioPin* dio1;

    uint32_t frequency;
    Sx126xPacketType packet_type;
    uint16_t preamble_length;
    uint8_t lora_bandwidth; /**< Sx126xLoraBandwidth of the last LoRa config */
    bool crc;
    /** Inverted IQ from the last LoRa configuration: transmit() rebuilds the
     * LoRa packet parameters for every packet and has to restore this bit. */
    bool lora_invert_iq;
    uint8_t tcxo_voltage; /**< 0 = no TCXO, else SX126x TCXO code */
    bool initialized;
    bool receive_active;
} Sx126x;

/** Bind pins and bring the chip up. Returns false when no SX126x answers. */
bool sx126x_init(
    Sx126x* dev,
    const FuriHalSpiBusHandle* handle,
    const GpioPin* reset,
    const GpioPin* busy,
    const GpioPin* dio1);

/** Release pins (does not power the module down). */
void sx126x_deinit(Sx126x* dev);

/** Hard reset and re-latch the TCXO configuration. */
bool sx126x_reset(Sx126x* dev);

/** True when BUSY went low inside the timeout. */
bool sx126x_wait_busy(Sx126x* dev, uint32_t timeout_ms);

bool sx126x_set_standby(Sx126x* dev, bool xosc);
bool sx126x_set_sleep(Sx126x* dev, bool warm_start);
bool sx126x_set_fs(Sx126x* dev);

/** Chip mode from GetStatus: 2=STDBY_RC 3=STDBY_XOSC 4=FS 5=RX 6=TX. */
uint8_t sx126x_get_chip_mode(Sx126x* dev);
uint8_t sx126x_get_status_raw(Sx126x* dev);
uint16_t sx126x_get_device_errors(Sx126x* dev);
void sx126x_clear_device_errors(Sx126x* dev);

/** Last radio error code (0 = none), set by the public API on failure. */
int16_t sx126x_get_last_error(Sx126x* dev);

bool sx126x_set_frequency(Sx126x* dev, uint32_t frequency);
uint32_t sx126x_get_frequency(Sx126x* dev);

bool sx126x_configure_lora(Sx126x* dev, const Sx126xLoraConfig* config);
bool sx126x_configure_gfsk(Sx126x* dev, const Sx126xGfskConfig* config);

/** Transmit one packet. Blocks up to SX126X_TX_TIMEOUT_MS. */
bool sx126x_transmit(Sx126x* dev, const uint8_t* data, uint8_t size);

/** Put the radio in continuous RX for the configured packet type. */
bool sx126x_start_receive(Sx126x* dev);

/** True once a packet (or CRC error) is waiting. Clears nothing. */
bool sx126x_packet_ready(Sx126x* dev);

/** True when the ready packet passed CRC (always true when CRC is off). */
bool sx126x_packet_crc_ok(Sx126x* dev);

/** Copy the waiting packet out, clear the IRQ latch, re-arm RX. */
bool sx126x_read_packet(Sx126x* dev, uint8_t* data, uint8_t* size);

/** Instantaneous RSSI in dBm. */
float sx126x_get_rssi(Sx126x* dev);

/** RSSI of the packet that just arrived, in dBm. Valid until the next packet;
 * reads GetPacketStatus, which the SX126x latches on CRC completion. */
float sx126x_get_packet_rssi(Sx126x* dev);

/** Packet SNR in dB (LoRa only, 0 for GFSK). */
float sx126x_get_snr(Sx126x* dev);

/** Enter RX and sample RSSI for a short window, then return to standby. */
float sx126x_measure_rssi(Sx126x* dev, uint32_t window_ms);

/** Channel activity detection (LoRa), true when a preamble is present. */
bool sx126x_channel_active(Sx126x* dev);
