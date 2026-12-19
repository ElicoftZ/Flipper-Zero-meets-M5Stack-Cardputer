#include "sx126x.h"

#include <string.h>

#include <furi.h>
#include <furi_hal_spi.h>

#define TAG "Sx126x"

/* Opcodes */
#define SX126X_SET_SLEEP                 0x84
#define SX126X_SET_STANDBY               0x80
#define SX126X_SET_FS                    0xC1
#define SX126X_SET_TX                    0x83
#define SX126X_SET_RX                    0x82
#define SX126X_SET_CAD                   0xC5
#define SX126X_SET_REGULATOR_MODE        0x96
#define SX126X_CALIBRATE                 0x89
#define SX126X_CALIBRATE_IMAGE           0x98
#define SX126X_SET_PA_CONFIG             0x95
#define SX126X_SET_RX_TX_FALLBACK_MODE   0x93
#define SX126X_WRITE_REG                 0x0D
#define SX126X_WRITE_BUFFER              0x0E
#define SX126X_READ_BUFFER               0x1E
#define SX126X_SET_DIO_IRQ_PARAMS        0x08
#define SX126X_GET_IRQ_STATUS            0x12
#define SX126X_CLEAR_IRQ_STATUS          0x02
#define SX126X_SET_DIO2_AS_RF_SWITCH     0x9D
#define SX126X_SET_DIO3_AS_TCXO_CTRL     0x97
#define SX126X_SET_RF_FREQUENCY          0x86
#define SX126X_SET_PACKET_TYPE           0x8A
#define SX126X_SET_TX_PARAMS             0x8E
#define SX126X_SET_MODULATION_PARAMS     0x8B
#define SX126X_SET_PACKET_PARAMS         0x8C
#define SX126X_SET_BUFFER_BASE_ADDRESS   0x8F
#define SX126X_SET_LORA_SYMB_NUM_TIMEOUT 0xA0
#define SX126X_GET_STATUS                0xC0
#define SX126X_GET_RSSI_INST             0x15
#define SX126X_GET_RX_BUFFER_STATUS      0x13
#define SX126X_GET_PACKET_STATUS         0x14
#define SX126X_GET_DEVICE_ERRORS         0x17
#define SX126X_CLEAR_DEVICE_ERRORS       0x07

/* IRQ bits */
#define SX126X_IRQ_TX_DONE      0x0001
#define SX126X_IRQ_RX_DONE      0x0002
#define SX126X_IRQ_HEADER_ERR   0x0020
#define SX126X_IRQ_CRC_ERR      0x0040
#define SX126X_IRQ_CAD_DONE     0x0080
#define SX126X_IRQ_CAD_DETECTED 0x0100
#define SX126X_IRQ_TIMEOUT      0x0200
#define SX126X_IRQ_ALL          0x03FF

#define SX126X_IRQ_RX_EVENT (SX126X_IRQ_RX_DONE | SX126X_IRQ_CRC_ERR | SX126X_IRQ_HEADER_ERR)

/* Device error bits */
#define SX126X_ERR_XOSC_START 0x0020
#define SX126X_ERR_PLL_LOCK   0x0040

#define SX126X_TCXO_DELAY_5MS 0x000140u /* 15.625 us units */

/* Offset of the DIO3 TCXO voltage code for 1.7 / 2.4 / 3.3 V. */
#define SX126X_TCXO_1_7 0x01
#define SX126X_TCXO_2_4 0x04
#define SX126X_TCXO_3_3 0x07

#define SX126X_SPI_BUF (SX126X_MAX_PAYLOAD + 8)

static uint32_t sx126x_bandwidth_hz(uint8_t code) {
    switch(code) {
    case Sx126xLoraBw7_8:
        return 7800;
    case Sx126xLoraBw10_4:
        return 10400;
    case Sx126xLoraBw15_6:
        return 15600;
    case Sx126xLoraBw20_8:
        return 20800;
    case Sx126xLoraBw31_25:
        return 31250;
    case Sx126xLoraBw41_7:
        return 41700;
    case Sx126xLoraBw62_5:
        return 62500;
    case Sx126xLoraBw125:
        return 125000;
    case Sx126xLoraBw250:
        return 250000;
    case Sx126xLoraBw500:
        return 500000;
    default:
        return 125000;
    }
}

/* Single SPI transaction: command bytes, optional payload, optional response.
 * The SX126x requires NSS to stay low for the whole opcode+data+response
 * sequence, so everything goes out in one transfer. */
static bool sx126x_transfer(
    Sx126x* dev,
    const uint8_t* cmd,
    size_t cmd_len,
    const uint8_t* payload,
    size_t payload_len,
    uint8_t* response,
    size_t response_len) {
    uint8_t tx[SX126X_SPI_BUF];
    uint8_t rx[SX126X_SPI_BUF];
    const size_t total = cmd_len + payload_len + response_len;
    if(total > sizeof(tx)) {
        return false;
    }

    memcpy(tx, cmd, cmd_len);
    if(payload_len) {
        memcpy(tx + cmd_len, payload, payload_len);
    }
    if(response_len) {
        memset(tx + cmd_len + payload_len, 0x00, response_len);
    }

    furi_hal_spi_acquire(dev->handle);
    const bool ok = furi_hal_spi_bus_trx(dev->handle, tx, rx, total, SX126X_BUSY_TIMEOUT_MS);
    furi_hal_spi_release(dev->handle);

    if(!ok) {
        return false;
    }
    if(response && response_len) {
        memcpy(response, rx + cmd_len + payload_len, response_len);
    }
    return true;
}

static bool sx126x_cmd(Sx126x* dev, const uint8_t* cmd, size_t cmd_len, const uint8_t* payload, size_t payload_len) {
    return sx126x_transfer(dev, cmd, cmd_len, payload, payload_len, NULL, 0);
}

/* Every SX126x response starts with the status byte on the first clock after
 * the opcode (DS.SX1261-2 Table 10-1: MISO byte 0 is RFU, byte 1 is status,
 * the command data follows). The one extra NOP here is that status byte; the
 * previous version copied it into response[0], shifting every read by one and
 * making the IRQ/status/packet queries answer garbage. */
static bool sx126x_query(Sx126x* dev, uint8_t opcode, uint8_t* response, size_t response_len) {
    const uint8_t cmd[2] = {opcode, 0x00 /* NOP: clocks the status byte */};
    return sx126x_transfer(dev, cmd, sizeof(cmd), NULL, 0, response, response_len);
}

/* GetStatus has no data phase, so the status is the byte the NOP clocks back
 * (Table 13-77), not the byte after it. */
static uint8_t sx126x_read_status(Sx126x* dev) {
    uint8_t tx[2] = {SX126X_GET_STATUS, 0x00};
    uint8_t rx[2] = {0};
    furi_hal_spi_acquire(dev->handle);
    const bool ok =
        furi_hal_spi_bus_trx(dev->handle, tx, rx, sizeof(tx), SX126X_BUSY_TIMEOUT_MS);
    furi_hal_spi_release(dev->handle);
    return ok ? rx[1] : 0;
}

bool sx126x_wait_busy(Sx126x* dev, uint32_t timeout_ms) {
    if(!dev || !dev->busy) return false;
    const uint32_t start = furi_get_tick();
    while(furi_hal_gpio_read(dev->busy)) {
        if((furi_get_tick() - start) >= timeout_ms) {
            return false;
        }
        furi_delay_us(200);
    }
    return true;
}

static void sx126x_hw_reset(Sx126x* dev) {
    furi_hal_gpio_write(dev->reset, false);
    furi_delay_ms(2);
    furi_hal_gpio_write(dev->reset, true);
    furi_delay_ms(2);
    sx126x_wait_busy(dev, SX126X_BUSY_TIMEOUT_MS);
}

static bool sx126x_set_tcxo(Sx126x* dev, uint8_t voltage_code) {
    if(voltage_code == 0) return true;
    const uint8_t param[4] = {
        voltage_code,
        (uint8_t)((SX126X_TCXO_DELAY_5MS >> 16) & 0xFF),
        (uint8_t)((SX126X_TCXO_DELAY_5MS >> 8) & 0xFF),
        (uint8_t)(SX126X_TCXO_DELAY_5MS & 0xFF),
    };
    const uint8_t cmd = SX126X_SET_DIO3_AS_TCXO_CTRL;
    return sx126x_cmd(dev, &cmd, 1, param, sizeof(param));
}

static bool sx126x_set_regulator_dcdc(Sx126x* dev) {
    const uint8_t cmd[2] = {SX126X_SET_REGULATOR_MODE, 0x01};
    return sx126x_cmd(dev, cmd, sizeof(cmd), NULL, 0);
}

static bool sx126x_set_packet_type(Sx126x* dev, Sx126xPacketType type) {
    const uint8_t cmd[2] = {SX126X_SET_PACKET_TYPE, (uint8_t)type};
    if(!sx126x_cmd(dev, cmd, sizeof(cmd), NULL, 0)) return false;
    dev->packet_type = type;
    return true;
}

static bool sx126x_set_irq_params(Sx126x* dev) {
    const uint8_t param[8] = {
        (uint8_t)(SX126X_IRQ_ALL >> 8),
        (uint8_t)(SX126X_IRQ_ALL & 0xFF),
        (uint8_t)(SX126X_IRQ_ALL >> 8),
        (uint8_t)(SX126X_IRQ_ALL & 0xFF),
        0x00,
        0x00,
        0x00,
        0x00,
    };
    const uint8_t cmd = SX126X_SET_DIO_IRQ_PARAMS;
    return sx126x_cmd(dev, &cmd, 1, param, sizeof(param));
}

static bool sx126x_set_rf_switch(Sx126x* dev) {
    const uint8_t cmd[2] = {SX126X_SET_DIO2_AS_RF_SWITCH, 0x01};
    return sx126x_cmd(dev, cmd, sizeof(cmd), NULL, 0);
}

static bool sx126x_set_pa(Sx126x* dev, int8_t power_dbm) {
    /* SX1262 +22 dBm PA: 0x04 duty cycle, 0x07 hp max, device 0x00, LUT 0x01. */
    const uint8_t pa[4] = {0x04, 0x07, 0x00, 0x01};
    const uint8_t pa_cmd = SX126X_SET_PA_CONFIG;
    if(!sx126x_cmd(dev, &pa_cmd, 1, pa, sizeof(pa))) return false;

    /* OCP 140 mA covers the 22 dBm PA. The register is 0x08E7; 0x08AC is
     * RxGain, and writing 0x38 there set an illegal gain value that cost the
     * receiver most of its sensitivity. */
    const uint8_t ocp[4] = {SX126X_WRITE_REG, 0x08, 0xE7, 0x38};
    if(!sx126x_cmd(dev, ocp, sizeof(ocp), NULL, 0)) return false;

    /* The datasheet sensitivity table is the Rx boosted gain figure; the
     * register comes out of reset at 0x94 (power saving). */
    const uint8_t rx_gain[4] = {SX126X_WRITE_REG, 0x08, 0xAC, 0x96};
    if(!sx126x_cmd(dev, rx_gain, sizeof(rx_gain), NULL, 0)) return false;

    if(power_dbm > 22) power_dbm = 22;
    if(power_dbm < -9) power_dbm = -9;
    const uint8_t tx_param[2] = {(uint8_t)power_dbm, 0x04 /* 200 us ramp */};
    const uint8_t tx_cmd = SX126X_SET_TX_PARAMS;
    return sx126x_cmd(dev, &tx_cmd, 1, tx_param, sizeof(tx_param));
}

static bool sx126x_calibrate_image(Sx126x* dev, uint32_t frequency) {
    uint8_t band[2];
    if(frequency >= 902000000) {
        band[0] = 0xE1;
        band[1] = 0xE9;
    } else if(frequency >= 863000000) {
        band[0] = 0xD7;
        band[1] = 0xDB;
    } else if(frequency >= 779000000) {
        band[0] = 0xC1;
        band[1] = 0xC5;
    } else if(frequency >= 470000000) {
        band[0] = 0x75;
        band[1] = 0x81;
    } else {
        band[0] = 0x6B;
        band[1] = 0x6F;
    }
    const uint8_t cmd = SX126X_CALIBRATE_IMAGE;
    return sx126x_cmd(dev, &cmd, 1, band, sizeof(band));
}

static bool sx126x_set_buffer_base(Sx126x* dev) {
    const uint8_t cmd[3] = {SX126X_SET_BUFFER_BASE_ADDRESS, 0x00, 0x00};
    return sx126x_cmd(dev, cmd, sizeof(cmd), NULL, 0);
}

bool sx126x_set_standby(Sx126x* dev, bool xosc) {
    if(!sx126x_wait_busy(dev, SX126X_BUSY_TIMEOUT_MS)) return false;
    const uint8_t cmd[2] = {SX126X_SET_STANDBY, (uint8_t)(xosc ? 0x01 : 0x00)};
    return sx126x_cmd(dev, cmd, sizeof(cmd), NULL, 0);
}

bool sx126x_set_sleep(Sx126x* dev, bool warm_start) {
    if(!sx126x_wait_busy(dev, SX126X_BUSY_TIMEOUT_MS)) return false;
    /* bit 2 = warm start (retain config), bit 1 = HSE32 (module TCXO). */
    uint8_t config = warm_start ? 0x04 : 0x00;
    const uint8_t cmd[2] = {SX126X_SET_SLEEP, config};
    dev->receive_active = false;
    return sx126x_cmd(dev, cmd, sizeof(cmd), NULL, 0);
}

bool sx126x_set_fs(Sx126x* dev) {
    if(!sx126x_wait_busy(dev, SX126X_BUSY_TIMEOUT_MS)) return false;
    const uint8_t cmd = SX126X_SET_FS;
    return sx126x_cmd(dev, &cmd, 1, NULL, 0);
}

uint8_t sx126x_get_status_raw(Sx126x* dev) {
    if(!dev) return 0;
    return sx126x_read_status(dev);
}

uint8_t sx126x_get_chip_mode(Sx126x* dev) {
    return (uint8_t)((sx126x_get_status_raw(dev) >> 4) & 0x07);
}

uint16_t sx126x_get_device_errors(Sx126x* dev) {
    uint8_t errors[2] = {0};
    if(!sx126x_query(dev, SX126X_GET_DEVICE_ERRORS, errors, sizeof(errors))) return 0xFFFF;
    return (uint16_t)((errors[0] << 8) | errors[1]);
}

void sx126x_clear_device_errors(Sx126x* dev) {
    const uint8_t cmd = SX126X_CLEAR_DEVICE_ERRORS;
    sx126x_cmd(dev, &cmd, 1, NULL, 0);
}

/* POR clears every register, so the TCXO has to be programmed after the reset.
 * Resetting again after SetDio3AsTcxoCtrl dropped the TCXO configuration and
 * left modules without a crystal unable to start the oscillator. The full
 * calibration is required after the TCXO is enabled (DS.SX1261-2 9.2.1). */
static bool sx126x_calibrate_all(Sx126x* dev) {
    const uint8_t cmd[2] = {SX126X_CALIBRATE, 0x7F};
    if(!sx126x_cmd(dev, cmd, sizeof(cmd), NULL, 0)) return false;
    return sx126x_wait_busy(dev, SX126X_BUSY_TIMEOUT_MS);
}

static bool sx126x_apply_tcxo_and_reset(Sx126x* dev, uint8_t code) {
    sx126x_hw_reset(dev);
    if(!sx126x_set_standby(dev, false)) return false;
    if(code) {
        if(!sx126x_set_tcxo(dev, code)) return false;
        /* The command's own delay field is 5 ms: let the oscillator start. */
        furi_delay_ms(5);
    }
    return sx126x_calibrate_all(dev);
}

bool sx126x_reset(Sx126x* dev) {
    if(!dev || !dev->initialized) return false;
    sx126x_hw_reset(dev);
    if(!sx126x_set_standby(dev, false)) return false;
    sx126x_set_regulator_dcdc(dev);
    sx126x_set_rf_switch(dev);
    sx126x_set_irq_params(dev);
    if(!sx126x_set_buffer_base(dev)) return false;
    if(dev->tcxo_voltage) {
        if(!sx126x_set_tcxo(dev, dev->tcxo_voltage)) return false;
        furi_delay_ms(5);
    }
    if(!sx126x_calibrate_all(dev)) return false;
    sx126x_clear_device_errors(dev);
    return true;
}

static uint8_t sx126x_pick_tcxo(Sx126x* dev) {
    /* XOSC_START_ERR says the crystal never started: that is exactly what a
     * module with an unpowered TCXO looks like. Try the common rail voltages,
     * then fall back to the crystal/internal oscillator (candidate 0x00 means
     * "no DIO3 TCXO control" -- this is the normal, successful path for a
     * module like the M5Stack Cap LoRa-1262 that has no TCXO fitted at all).
     *
     * Bug fixed here: this used to return the winning `candidates[i]` value
     * directly, and the no-TCXO candidate is 0x00 -- identical to the sentinel
     * this function returned on total failure. A module with no TCXO (the
     * common case) would succeed on that last candidate, return 0, and the
     * caller's `if(!sx126x_pick_tcxo(dev))` read that as "nothing worked" and
     * aborted init on a live, correctly-answering chip. Success/failure now
     * has its own channel; dev->tcxo_voltage still carries the winning code. */
    static const uint8_t candidates[] = {
        SX126X_TCXO_1_7,
        SX126X_TCXO_2_4,
        SX126X_TCXO_3_3,
        0x00,
    };

    for(size_t i = 0; i < sizeof(candidates); i++) {
        dev->tcxo_voltage = candidates[i];
        if(!sx126x_apply_tcxo_and_reset(dev, candidates[i])) {
            continue;
        }
        sx126x_clear_device_errors(dev);
        if(!sx126x_set_fs(dev)) {
            continue;
        }
        furi_delay_ms(2);
        const uint16_t errors = sx126x_get_device_errors(dev);
        const uint8_t mode = sx126x_get_chip_mode(dev);
        if(!(errors & (SX126X_ERR_XOSC_START | SX126X_ERR_PLL_LOCK)) && mode == 0x04) {
            sx126x_set_standby(dev, false);
            return true;
        }
        sx126x_set_standby(dev, false);
    }

    dev->tcxo_voltage = 0;
    return false;
}

bool sx126x_init(
    Sx126x* dev,
    const FuriHalSpiBusHandle* handle,
    const GpioPin* reset,
    const GpioPin* busy,
    const GpioPin* dio1) {
    if(!dev || !handle || !reset || !busy) return false;
    memset(dev, 0, sizeof(*dev));
    dev->handle = handle;
    dev->reset = reset;
    dev->busy = busy;
    dev->dio1 = dio1;

    furi_hal_gpio_init(reset, GpioModeOutputPushPull, GpioPullNo, GpioSpeedLow);
    furi_hal_gpio_write(reset, true);
    furi_hal_gpio_init(busy, GpioModeInput, GpioPullNo, GpioSpeedLow);
    if(dio1) {
        furi_hal_gpio_init(dio1, GpioModeInput, GpioPullNo, GpioSpeedLow);
    }

    dev->initialized = true;
    sx126x_hw_reset(dev);

    /* Bit 7 of GetStatus is reserved, so it proves nothing. A live chip sits
     * in STBY_RC after reset (mode 0x02); mode 0 or 7 means MISO floated
     * high (0xFF) or low (0x00) and no radio answered. */
    const uint8_t status = sx126x_get_status_raw(dev);
    const uint8_t chip_mode = (uint8_t)((status >> 4) & 0x07);
    if(chip_mode == 0x00 || chip_mode == 0x07) {
        dev->initialized = false;
        return false;
    }

    if(!sx126x_pick_tcxo(dev)) {
        dev->initialized = false;
        return false;
    }

    if(!sx126x_reset(dev)) {
        dev->initialized = false;
        return false;
    }

    const uint8_t mode = sx126x_get_chip_mode(dev);
    if(mode < 0x02 || mode > 0x03) {
        dev->initialized = false;
        return false;
    }

    dev->frequency = 868000000;
    sx126x_calibrate_image(dev, dev->frequency);
    return true;
}

void sx126x_deinit(Sx126x* dev) {
    if(!dev) return;
    dev->initialized = false;
    dev->receive_active = false;
}

bool sx126x_set_frequency(Sx126x* dev, uint32_t frequency) {
    if(!dev || !dev->initialized) return false;
    const uint32_t frf = (uint32_t)(((uint64_t)frequency << 25) / 32000000u);
    const uint8_t param[4] = {
        (uint8_t)((frf >> 24) & 0xFF),
        (uint8_t)((frf >> 16) & 0xFF),
        (uint8_t)((frf >> 8) & 0xFF),
        (uint8_t)(frf & 0xFF),
    };
    const uint8_t cmd = SX126X_SET_RF_FREQUENCY;
    if(!sx126x_cmd(dev, &cmd, 1, param, sizeof(param))) return false;
    dev->frequency = frequency;
    sx126x_calibrate_image(dev, frequency);
    return true;
}

uint32_t sx126x_get_frequency(Sx126x* dev) {
    return dev ? dev->frequency : 0;
}

/* The on-air LoRa sync word is one byte (0x12 private, 0x34 public) but
 * register 0x0740 holds it with a 0 marker nibble between the halves:
 * 0xYZ -> 0xY4Z4, so 0x12 -> 0x1424 and 0x34 -> 0x3444. Writing the bare
 * byte makes the chip correlate against 0x0009 and no other LoRa stack hears
 * it. A caller that already passes the 16-bit register form is let through. */
static uint16_t sx126x_lora_sync_reg(uint16_t sync_word) {
    if(sync_word > 0xFF) return sync_word;
    return (uint16_t)(0x0404u | ((sync_word & 0xF0u) << 8) | ((sync_word & 0x0Fu) << 4));
}

/* Every value the chip can take, listed so a caller reaches a refusal instead
 * of a silent clamp that would put a different SF/BW on air than on screen. */
static bool sx126x_lora_bandwidth_legal(uint8_t code) {
    switch(code) {
    case Sx126xLoraBw7_8:
    case Sx126xLoraBw10_4:
    case Sx126xLoraBw15_6:
    case Sx126xLoraBw20_8:
    case Sx126xLoraBw31_25:
    case Sx126xLoraBw41_7:
    case Sx126xLoraBw62_5:
    case Sx126xLoraBw125:
    case Sx126xLoraBw250:
    case Sx126xLoraBw500:
        return true;
    default:
        return false;
    }
}

/* DS.SX1261-2 section 15.1: bit 2 of TxModulation (0x0889) must be 0 for
 * BW500 and 1 for every other bandwidth, before each packet transmission.
 * The reset value is 0x01; the only other bit we touch is bit 2. */
static bool sx126x_lora_fix_bw500(Sx126x* dev, uint8_t bandwidth) {
    const uint8_t reg[4] = {
        SX126X_WRITE_REG,
        0x08,
        0x89,
        (uint8_t)(bandwidth == Sx126xLoraBw500 ? 0x01 : 0x05),
    };
    return sx126x_cmd(dev, reg, sizeof(reg), NULL, 0);
}

/* Explicit header, CRC and IQ polarity are per-packet fields: transmit() narrows
 * payloadLength to the frame it sends, so the receive path has to put the 255
 * ceiling back before re-arming, or the next window truncates every packet
 * longer than the last transmit. */
static bool sx126x_lora_apply_packet_params(
    Sx126x* dev,
    uint16_t preamble_length,
    bool crc,
    bool invert_iq,
    uint8_t payload_len) {
    const uint16_t preamble = preamble_length ? preamble_length : 8;
    const uint8_t packet[6] = {
        (uint8_t)(preamble >> 8),
        (uint8_t)(preamble & 0xFF),
        0x00 /* explicit header */,
        payload_len,
        (uint8_t)(crc ? 0x01 : 0x00),
        (uint8_t)(invert_iq ? 0x01 : 0x00),
    };
    const uint8_t pkt_cmd = SX126X_SET_PACKET_PARAMS;
    return sx126x_cmd(dev, &pkt_cmd, 1, packet, sizeof(packet));
}

bool sx126x_configure_lora(Sx126x* dev, const Sx126xLoraConfig* config) {
    if(!dev || !dev->initialized || !config) return false;
    const uint8_t sf = config->spreading_factor;
    const uint8_t cr = config->coding_rate;
    if(sf < 5 || sf > 12) return false;
    if(cr < 1 || cr > 4) return false;
    if(!sx126x_lora_bandwidth_legal(config->bandwidth)) return false;

    if(!sx126x_set_standby(dev, false)) return false;
    if(!sx126x_set_packet_type(dev, Sx126xPacketTypeLora)) return false;
    if(!sx126x_set_frequency(dev, config->frequency)) return false;
    if(!sx126x_set_pa(dev, config->power_dbm)) return false;

    /* Low data rate optimiser: on above 16 ms per symbol. */
    const uint32_t symbol_us = (uint32_t)(((uint64_t)1 << sf) * 1000000u /
                                          sx126x_bandwidth_hz(config->bandwidth));
    const uint8_t ldro = symbol_us > 16000u ? 1 : 0;

    const uint8_t modulation[4] = {sf, config->bandwidth, cr, ldro};
    const uint8_t mod_cmd = SX126X_SET_MODULATION_PARAMS;
    if(!sx126x_cmd(dev, &mod_cmd, 1, modulation, sizeof(modulation))) return false;
    if(!sx126x_lora_fix_bw500(dev, config->bandwidth)) return false;

    if(!sx126x_lora_apply_packet_params(
           dev,
           config->preamble_length,
           config->crc,
           config->invert_iq,
           SX126X_MAX_PAYLOAD))
        return false;

    const uint16_t sync_reg = sx126x_lora_sync_reg(config->sync_word);
    const uint8_t sync_cmd = 0x0D; /* WRITE_REG */
    const uint8_t sync_reg_msb[4] = {sync_cmd, 0x07, 0x40, (uint8_t)(sync_reg >> 8)};
    if(!sx126x_cmd(dev, sync_reg_msb, sizeof(sync_reg_msb), NULL, 0)) return false;
    const uint8_t sync_reg_lsb[4] = {sync_cmd, 0x07, 0x41, (uint8_t)(sync_reg & 0xFF)};
    if(!sx126x_cmd(dev, sync_reg_lsb, sizeof(sync_reg_lsb), NULL, 0)) return false;

    const uint8_t symb_timeout[2] = {SX126X_SET_LORA_SYMB_NUM_TIMEOUT, 0x00};
    sx126x_cmd(dev, symb_timeout, sizeof(symb_timeout), NULL, 0);

    if(!sx126x_set_buffer_base(dev)) return false;
    if(!sx126x_set_irq_params(dev)) return false;
    if(!sx126x_set_rf_switch(dev)) return false;

    dev->frequency = config->frequency;
    dev->packet_type = Sx126xPacketTypeLora;
    dev->preamble_length = config->preamble_length;
    dev->lora_bandwidth = config->bandwidth;
    dev->crc = config->crc;
    dev->lora_invert_iq = config->invert_iq;
    return true;
}

static uint32_t sx126x_bitrate_reg(uint32_t bitrate) {
    if(bitrate < 600) bitrate = 600;
    if(bitrate > 300000) bitrate = 300000;
    return (uint32_t)((32ull * 32000000ull) / bitrate);
}

static uint32_t sx126x_deviation_reg(uint32_t deviation) {
    return (uint32_t)(((uint64_t)deviation << 25) / 32000000u);
}

bool sx126x_configure_gfsk(Sx126x* dev, const Sx126xGfskConfig* config) {
    if(!dev || !dev->initialized || !config) return false;

    if(!sx126x_set_standby(dev, false)) return false;
    if(!sx126x_set_packet_type(dev, Sx126xPacketTypeGfsk)) return false;
    if(!sx126x_set_frequency(dev, config->frequency)) return false;
    if(!sx126x_set_pa(dev, config->power_dbm)) return false;

    const uint32_t br = sx126x_bitrate_reg(config->bitrate);
    const uint32_t fdev = sx126x_deviation_reg(config->deviation);
    const uint8_t modulation[8] = {
        (uint8_t)((br >> 16) & 0xFF),
        (uint8_t)((br >> 8) & 0xFF),
        (uint8_t)(br & 0xFF),
        0x00 /* no Gaussian shaping */,
        config->rx_bandwidth,
        (uint8_t)((fdev >> 16) & 0xFF),
        (uint8_t)((fdev >> 8) & 0xFF),
        (uint8_t)(fdev & 0xFF),
    };
    const uint8_t mod_cmd = SX126X_SET_MODULATION_PARAMS;
    if(!sx126x_cmd(dev, &mod_cmd, 1, modulation, sizeof(modulation))) return false;

    uint8_t sync_len = config->sync_word_len;
    if(sync_len < 1) sync_len = 1;
    if(sync_len > 8) sync_len = 8;

    const uint8_t packet[8] = {
        (uint8_t)(config->preamble_length >> 8),
        (uint8_t)(config->preamble_length & 0xFF),
        (uint8_t)(sync_len * 8),
        0x00 /* no address filtering */,
        0x00 /* variable length: payload[0] is the size */,
        SX126X_MAX_PAYLOAD,
        (uint8_t)(config->crc ? 0x01 : 0x00),
        (uint8_t)(config->whitening ? 0x01 : 0x00),
    };
    const uint8_t pkt_cmd = SX126X_SET_PACKET_PARAMS;
    if(!sx126x_cmd(dev, &pkt_cmd, 1, packet, sizeof(packet))) return false;

    /* Sync word lives in registers 0x06C0..0x06C7, MSB first. */
    for(uint8_t i = 0; i < sync_len; i++) {
        const uint8_t shift = (uint8_t)((sync_len - 1 - i) * 8);
        const uint8_t byte = (uint8_t)((config->sync_word >> shift) & 0xFF);
        const uint8_t reg[4] = {SX126X_WRITE_REG, 0x06, (uint8_t)(0xC0 + i), byte};
        if(!sx126x_cmd(dev, reg, sizeof(reg), NULL, 0)) return false;
    }

    if(!sx126x_set_buffer_base(dev)) return false;
    if(!sx126x_set_irq_params(dev)) return false;
    if(!sx126x_set_rf_switch(dev)) return false;

    dev->frequency = config->frequency;
    dev->packet_type = Sx126xPacketTypeGfsk;
    dev->preamble_length = config->preamble_length;
    dev->crc = config->crc;
    return true;
}

static bool sx126x_clear_irq(Sx126x* dev) {
    const uint8_t cmd[3] = {SX126X_CLEAR_IRQ_STATUS, (uint8_t)(SX126X_IRQ_ALL >> 8), (uint8_t)(SX126X_IRQ_ALL & 0xFF)};
    return sx126x_cmd(dev, cmd, sizeof(cmd), NULL, 0);
}

static uint16_t sx126x_get_irq(Sx126x* dev) {
    uint8_t irq[2] = {0};
    if(!sx126x_query(dev, SX126X_GET_IRQ_STATUS, irq, sizeof(irq))) return 0;
    return (uint16_t)((irq[0] << 8) | irq[1]);
}

bool sx126x_transmit(Sx126x* dev, const uint8_t* data, uint8_t size) {
    if(!dev || !dev->initialized || !data || size == 0) return false;

    uint8_t payload[SX126X_MAX_PAYLOAD];
    uint8_t payload_len = size;

    if(dev->packet_type == Sx126xPacketTypeGfsk) {
        /* Variable-length mode: the first byte on air is the payload size, so
         * the payload has to fit beside that byte instead of overrunning the
         * buffer by one when the caller passes 255. */
        if(size > SX126X_MAX_PAYLOAD - 1) size = SX126X_MAX_PAYLOAD - 1;
        payload[0] = size;
        memcpy(payload + 1, data, size);
        payload_len = (uint8_t)(size + 1);
    } else {
        memcpy(payload, data, size);
    }

    if(!sx126x_wait_busy(dev, SX126X_BUSY_TIMEOUT_MS)) return false;
    /* SET_TX is only valid from standby. The app may push a packet while its
     * receive window is armed, so park the radio before the frame goes out and
     * let the caller re-arm receive afterwards. */
    if(!sx126x_set_standby(dev, false)) return false;
    if(!sx126x_clear_irq(dev)) return false;

    const uint16_t preamble = dev->preamble_length ? dev->preamble_length : 8;
    if(dev->packet_type == Sx126xPacketTypeLora) {
        if(!sx126x_lora_apply_packet_params(
               dev, preamble, dev->crc, dev->lora_invert_iq, payload_len))
            return false;
        if(!sx126x_lora_fix_bw500(dev, dev->lora_bandwidth)) return false;
    } else {
        const uint8_t fsk_packet[8] = {
            (uint8_t)(preamble >> 8),
            (uint8_t)(preamble & 0xFF),
            0x40 /* 8 byte sync */,
            0x00,
            0x00,
            payload_len,
            (uint8_t)(dev->crc ? 0x01 : 0x00),
            0x00,
        };
        const uint8_t pkt_cmd = SX126X_SET_PACKET_PARAMS;
        if(!sx126x_cmd(dev, &pkt_cmd, 1, fsk_packet, sizeof(fsk_packet))) return false;
    }

    const uint8_t write[2] = {SX126X_WRITE_BUFFER, 0x00};
    if(!sx126x_transfer(dev, write, sizeof(write), payload, payload_len, NULL, 0)) return false;

    const uint8_t tx[4] = {SX126X_SET_TX, 0x00, 0x00, 0x00 /* no timeout */};
    if(!sx126x_cmd(dev, tx, sizeof(tx), NULL, 0)) return false;

    const uint32_t start = furi_get_tick();
    while((furi_get_tick() - start) < SX126X_TX_TIMEOUT_MS) {
        if(!sx126x_wait_busy(dev, SX126X_BUSY_TIMEOUT_MS)) return false;
        const uint16_t irq = sx126x_get_irq(dev);
        if(irq & SX126X_IRQ_TX_DONE) {
            sx126x_clear_irq(dev);
            sx126x_set_standby(dev, false);
            dev->receive_active = false;
            return true;
        }
        furi_delay_us(500);
    }

    sx126x_set_standby(dev, false);
    return false;
}

bool sx126x_start_receive(Sx126x* dev) {
    if(!dev || !dev->initialized) return false;
    if(!sx126x_wait_busy(dev, SX126X_BUSY_TIMEOUT_MS)) return false;
    /* transmit() left the payload length at the sent frame; the receive window
     * needs the 255 ceiling back or it truncates longer packets. */
    if(dev->packet_type == Sx126xPacketTypeLora) {
        if(!sx126x_lora_apply_packet_params(
               dev, dev->preamble_length, dev->crc, dev->lora_invert_iq, SX126X_MAX_PAYLOAD))
            return false;
    }
    if(!sx126x_clear_irq(dev)) return false;

    const uint8_t rx[4] = {SX126X_SET_RX, 0xFF, 0xFF, 0xFF /* continuous */};
    if(!sx126x_cmd(dev, rx, sizeof(rx), NULL, 0)) return false;
    dev->receive_active = true;
    return true;
}

bool sx126x_packet_ready(Sx126x* dev) {
    if(!dev) return false;
    return (sx126x_get_irq(dev) & SX126X_IRQ_RX_EVENT) != 0;
}

bool sx126x_packet_crc_ok(Sx126x* dev) {
    if(!dev) return false;
    const uint16_t irq = sx126x_get_irq(dev);
    return (irq & (SX126X_IRQ_CRC_ERR | SX126X_IRQ_HEADER_ERR)) == 0;
}

bool sx126x_read_packet(Sx126x* dev, uint8_t* data, uint8_t* size) {
    if(!dev || !data || !size) return false;

    /* GetRxBufferStatus returns exactly two bytes: payloadLengthRx then
     * rxStartBufferPointer. Reading a third byte took the offset for the
     * length and a dead byte for the offset, so RX never assembled a frame. */
    uint8_t status[2] = {0};
    if(!sx126x_query(dev, SX126X_GET_RX_BUFFER_STATUS, status, sizeof(status))) return false;
    uint8_t length = status[0];
    const uint8_t offset = status[1];

    bool ok = true;
    if(length) {
        /* ReadBuffer: opcode, offset, then the status byte, then data
         * (DS.SX1261-2 Table 13-24). The extra NOP is the status slot. */
        const uint8_t cmd[3] = {SX126X_READ_BUFFER, offset, 0x00};
        if(!sx126x_transfer(dev, cmd, sizeof(cmd), NULL, 0, data, length)) {
            ok = false;
            length = 0;
        }
    }

    if(ok && dev->packet_type == Sx126xPacketTypeGfsk && length) {
        /* Strip the length byte that variable-length mode adds on air. */
        memmove(data, data + 1, (size_t)(length - 1));
        length = (uint8_t)(length - 1);
    }

    *size = length;
    sx126x_clear_irq(dev);
    sx126x_start_receive(dev);
    return ok;
}

float sx126x_get_rssi(Sx126x* dev) {
    if(!dev || !dev->initialized) return -127.0f;
    uint8_t raw = 0;
    if(!sx126x_query(dev, SX126X_GET_RSSI_INST, &raw, 1)) return -127.0f;
    return -(float)raw / 2.0f;
}

float sx126x_get_packet_rssi(Sx126x* dev) {
    if(!dev || dev->packet_type != Sx126xPacketTypeLora) return -127.0f;
    uint8_t status[3] = {0};
    if(!sx126x_query(dev, SX126X_GET_PACKET_STATUS, status, sizeof(status))) return -127.0f;
    /* rssiPkt is a signed value in -0.5 dBm steps. */
    return -(float)(int8_t)status[0] / 2.0f;
}

float sx126x_get_snr(Sx126x* dev) {
    if(!dev || dev->packet_type != Sx126xPacketTypeLora) return 0.0f;
    uint8_t status[3] = {0};
    if(!sx126x_query(dev, SX126X_GET_PACKET_STATUS, status, sizeof(status))) return 0.0f;
    return (float)(int8_t)status[1] / 4.0f;
}

float sx126x_measure_rssi(Sx126x* dev, uint32_t window_ms) {
    if(!dev || !dev->initialized) return -127.0f;
    if(!sx126x_start_receive(dev)) return -127.0f;

    float peak = -127.0f;
    const uint32_t start = furi_get_tick();
    while((furi_get_tick() - start) < window_ms) {
        const float sample = sx126x_get_rssi(dev);
        if(sample > peak) peak = sample;
        furi_delay_ms(2);
    }
    sx126x_set_standby(dev, false);
    dev->receive_active = false;
    return peak;
}

bool sx126x_channel_active(Sx126x* dev) {
    if(!dev || !dev->initialized || dev->packet_type != Sx126xPacketTypeLora) return false;

    if(!sx126x_clear_irq(dev)) return false;
    const uint8_t cmd[2] = {SX126X_SET_CAD, 0x04 /* 4 symbols */};
    if(!sx126x_cmd(dev, cmd, sizeof(cmd), NULL, 0)) return false;

    const uint32_t start = furi_get_tick();
    while((furi_get_tick() - start) < 200) {
        if(!sx126x_wait_busy(dev, SX126X_BUSY_TIMEOUT_MS)) return false;
        const uint16_t irq = sx126x_get_irq(dev);
        if(irq & SX126X_IRQ_CAD_DONE) {
            const bool detected = (irq & SX126X_IRQ_CAD_DETECTED) != 0;
            sx126x_clear_irq(dev);
            sx126x_set_standby(dev, false);
            return detected;
        }
        furi_delay_us(500);
    }
    return false;
}

int16_t sx126x_get_last_error(Sx126x* dev) {
    if(!dev) return -1;
    return (int16_t)sx126x_get_device_errors(dev);
}
