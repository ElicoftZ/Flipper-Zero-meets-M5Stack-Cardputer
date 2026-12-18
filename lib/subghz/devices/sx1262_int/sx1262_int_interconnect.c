/* Board before anything else: BOARD_PIN_LORA_NSS is what makes the gpio_lora_*
 * and the LoRa SPI handle visible. The local header pulls in subghz types,
 * which include furi_hal.h, so even a single include above this one locks the
 * declarations out. */
#include <boards/board.h>

#include "sx1262_int_interconnect.h"

#include <string.h>

#include <esp_log.h>
#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_spi.h>
#include <furi_hal_subghz.h>
#include <sx126x.h>

/* Compiled only for boards that wire an SX1262: gpio_lora_* and the LoRa SPI
 * handle exist solely under this macro, and the registry entry is gated on it
 * too. On every other board this translation unit is empty. */
#ifdef BOARD_PIN_LORA_NSS

#define TAG "SubGhzDeviceSx1262"

#define SX1262_DEFAULT_FREQ  433920000u
#define SX1262_SYNC_WORD     0xD391u

/* One radio, one owner: the HAL serialises access and the app is the only
 * caller, so a file-scope instance is correct here. */
static Sx126x sx1262;
static bool sx1262_ready = false;
static uint32_t sx1262_frequency = SX1262_DEFAULT_FREQ;
/* PA output used by every GFSK plan built here; the LoRa app configures its
 * own power through sx126x_configure_lora() and never reads this. */
static int8_t sx1262_tx_power_dbm = 14;

void subghz_device_sx1262_int_set_tx_power(int8_t dbm) {
    if(dbm > 22) dbm = 22;
    if(dbm < -9) dbm = -9;
    sx1262_tx_power_dbm = dbm;
}

/* ------------------------------------------------------------------------- */
/* CC1101 preset blob -> SX1262 GFSK parameters                               */
/* ------------------------------------------------------------------------- */

typedef struct {
    uint32_t frequency;
    uint32_t bitrate;
    uint32_t deviation;
    uint8_t rx_bandwidth;
    uint16_t sync_word;
    uint8_t sync_word_len;
    bool crc;
    bool whitening;
} Sx1262GfskPlan;

/* Closest SX126x receive bandwidth at or above the CC1101 channel filter. */
static uint8_t sx1262_bandwidth_from_cc1101(uint8_t mdmcfg4) {
    const uint8_t code = (uint8_t)(mdmcfg4 >> 6);
    static const uint8_t table[4] = {
        Sx126xGfskBw58_6,
        Sx126xGfskBw117_3,
        Sx126xGfskBw234_3,
        Sx126xGfskBw467_0,
    };
    return table[code & 0x03];
}

static void sx1262_plan_from_regs(const uint8_t* regs, Sx1262GfskPlan* plan) {
    uint8_t freq2 = 0, freq1 = 0, freq0 = 0;
    uint8_t mdmcfg4 = 0, mdmcfg3 = 0, mdmcfg2 = 0, deviatn = 0;
    uint8_t sync1 = 0, sync0 = 0, pktctrl0 = 0;
    size_t i = 0;

    while(regs[i]) {
        const uint8_t reg = regs[i];
        const uint8_t value = regs[i + 1];
        switch(reg) {
        case 0x0D:
            freq2 = value;
            break;
        case 0x0E:
            freq1 = value;
            break;
        case 0x0F:
            freq0 = value;
            break;
        case 0x10:
            mdmcfg4 = value;
            break;
        case 0x11:
            mdmcfg3 = value;
            break;
        case 0x12:
            mdmcfg2 = value;
            break;
        case 0x15:
            deviatn = value;
            break;
        case 0x04:
            sync1 = value;
            break;
        case 0x05:
            sync0 = value;
            break;
        case 0x08:
            pktctrl0 = value;
            break;
        default:
            break;
        }
        i += 2;
    }

    if(freq2 || freq1 || freq0) {
        const uint32_t freg = ((uint32_t)freq2 << 16) | ((uint32_t)freq1 << 8) | freq0;
        plan->frequency = (uint32_t)(((uint64_t)freg * 26000000ull) >> 16);
    }

    /* DRATE_E = MDMCFG4[3:0], DRATE_M = MDMCFG3:
     * bitrate = (256 + M) * 2^E * f_xosc / 2^28 */
    const uint8_t drate_e = (uint8_t)(mdmcfg4 & 0x0F);
    const uint32_t drate_m = mdmcfg3;
    const uint64_t br = ((256ull + drate_m) * (1ull << drate_e) * 26000000ull) >> 28;
    if(br >= 600 && br <= 300000) {
        plan->bitrate = (uint32_t)br;
    }

    /* DEV_E = DEVIATN[6:4], DEV_M = DEVIATN[2:0]:
     * deviation = f_xosc / 2^17 * (8 + M) * 2^E */
    const uint8_t dev_e = (uint8_t)((deviatn >> 4) & 0x07);
    const uint8_t dev_m = (uint8_t)(deviatn & 0x07);
    const uint64_t dev = ((uint64_t)26000000ull * (8ull + dev_m) * (1ull << dev_e)) >> 17;
    if(dev > 0 && dev < 320000) {
        plan->deviation = (uint32_t)dev;
    }

    plan->rx_bandwidth = sx1262_bandwidth_from_cc1101(mdmcfg4);

    if(sync1 || sync0) {
        plan->sync_word = (uint16_t)(((uint16_t)sync1 << 8) | sync0);
        plan->sync_word_len = 2;
    }

    /* MDMCFG2[2:0]: 1 = no preamble/sync, 2 = 16/16, 3 = 30/32, ... */
    const uint8_t sync_mode = (uint8_t)(mdmcfg2 & 0x07);
    if(sync_mode == 0x01) {
        plan->sync_word = 0;
        plan->sync_word_len = 1;
    }

    plan->crc = (pktctrl0 & 0x04) != 0;
    plan->whitening = (pktctrl0 & 0x40) != 0;
}

static void sx1262_plan_builtin(FuriHalSubGhzPreset preset, Sx1262GfskPlan* plan) {
    /* The SX1262 has no OOK modulator, so the OOK presets fall back to a
     * narrow FSK link at the same channel spacing. Raw .sub replay cannot work
     * on this radio either way; packet-mode links can. */
    switch(preset) {
    case FuriHalSubGhzPresetOok270Async:
        plan->bitrate = 4800;
        plan->deviation = 5000;
        plan->rx_bandwidth = Sx126xGfskBw58_6;
        break;
    case FuriHalSubGhzPresetOok650Async:
        plan->bitrate = 9600;
        plan->deviation = 9000;
        plan->rx_bandwidth = Sx126xGfskBw117_3;
        break;
    case FuriHalSubGhzPreset2FSKDev238Async:
        plan->bitrate = 4800;
        plan->deviation = 2380;
        plan->rx_bandwidth = Sx126xGfskBw58_6;
        break;
    case FuriHalSubGhzPreset2FSKDev12KAsync:
        plan->bitrate = 9600;
        plan->deviation = 12695;
        plan->rx_bandwidth = Sx126xGfskBw117_3;
        break;
    case FuriHalSubGhzPreset2FSKDev476Async:
        plan->bitrate = 100000;
        plan->deviation = 47607;
        plan->rx_bandwidth = Sx126xGfskBw234_3;
        break;
    case FuriHalSubGhzPresetMSK99_97KbAsync:
        plan->bitrate = 99970;
        plan->deviation = 47607;
        plan->rx_bandwidth = Sx126xGfskBw234_3;
        break;
    case FuriHalSubGhzPresetGFSK9_99KbAsync:
        plan->bitrate = 9997;
        plan->deviation = 19043;
        plan->rx_bandwidth = Sx126xGfskBw117_3;
        break;
    default:
        plan->bitrate = 4800;
        plan->deviation = 5000;
        plan->rx_bandwidth = Sx126xGfskBw117_3;
        break;
    }
}

/* ------------------------------------------------------------------------- */
/* Interconnect                                                               */
/* ------------------------------------------------------------------------- */

static bool sx1262_int_begin(SubGhzDeviceConf* conf) {
    (void)conf;
    if(sx1262_ready) return true;

    if(!sx126x_init(
           &sx1262,
           &furi_hal_spi_bus_handle_lora,
           &gpio_lora_rst,
           &gpio_lora_busy,
           &gpio_lora_dio1)) {
        ESP_LOGE(TAG, "SX1262 did not answer");
        return false;
    }

    Sx1262GfskPlan plan = {
        .frequency = SX1262_DEFAULT_FREQ,
        .bitrate = 4800,
        .deviation = 5000,
        .rx_bandwidth = Sx126xGfskBw117_3,
        .sync_word = SX1262_SYNC_WORD,
        .sync_word_len = 2,
        .crc = false,
        .whitening = false,
    };

    Sx126xGfskConfig config = {
        .frequency = plan.frequency,
        .bitrate = plan.bitrate,
        .deviation = plan.deviation,
        .rx_bandwidth = plan.rx_bandwidth,
        .preamble_length = 8,
        .sync_word_len = plan.sync_word_len,
        .sync_word = plan.sync_word,
        .crc = plan.crc,
        .whitening = plan.whitening,
        .power_dbm = sx1262_tx_power_dbm,
    };

    if(!sx126x_configure_gfsk(&sx1262, &config)) {
        ESP_LOGE(TAG, "SX1262 GFSK setup failed");
        return false;
    }

    sx1262_frequency = plan.frequency;
    sx1262_ready = true;
    ESP_LOGI(
        TAG,
        "SX1262 ready, tcxo code %u, %lu Hz",
        sx1262.tcxo_voltage,
        (unsigned long)sx1262_frequency);
    return true;
}

static void sx1262_int_end(void) {
    if(!sx1262_ready) return;
    sx126x_set_sleep(&sx1262, true);
    sx1262_ready = false;
}

static bool sx1262_int_is_connect(void) {
    return sx1262_ready && sx126x_get_chip_mode(&sx1262) <= 0x06;
}

static void sx1262_int_reset(void) {
    if(!sx1262_ready) return;
    sx126x_reset(&sx1262);
}

static void sx1262_int_sleep(void) {
    if(!sx1262_ready) return;
    sx126x_set_sleep(&sx1262, true);
}

static void sx1262_int_idle(void) {
    if(!sx1262_ready) return;
    sx126x_set_standby(&sx1262, false);
}

static void sx1262_int_load_preset(FuriHalSubGhzPreset preset, uint8_t* preset_data) {
    if(!sx1262_ready) return;

    Sx1262GfskPlan plan = {
        .frequency = sx1262_frequency,
        .bitrate = 4800,
        .deviation = 5000,
        .rx_bandwidth = Sx126xGfskBw117_3,
        .sync_word = SX1262_SYNC_WORD,
        .sync_word_len = 2,
        .crc = false,
        .whitening = false,
    };

    if(preset == FuriHalSubGhzPresetCustom && preset_data) {
        sx1262_plan_from_regs(preset_data, &plan);
        if(!plan.frequency) plan.frequency = sx1262_frequency;
    } else {
        sx1262_plan_builtin(preset, &plan);
        plan.frequency = sx1262_frequency;
    }

    if(plan.bitrate < 600) plan.bitrate = 4800;
    if(plan.deviation == 0) plan.deviation = plan.bitrate / 4;

    const Sx126xGfskConfig config = {
        .frequency = plan.frequency,
        .bitrate = plan.bitrate,
        .deviation = plan.deviation,
        .rx_bandwidth = plan.rx_bandwidth,
        .preamble_length = 8,
        .sync_word_len = plan.sync_word_len,
        .sync_word = plan.sync_word,
        .crc = plan.crc,
        .whitening = plan.whitening,
        .power_dbm = sx1262_tx_power_dbm,
    };

    if(!sx126x_configure_gfsk(&sx1262, &config)) {
        ESP_LOGW(TAG, "preset load failed (br=%lu dev=%lu)", (unsigned long)plan.bitrate, (unsigned long)plan.deviation);
    }
}

static uint32_t sx1262_int_set_frequency(uint32_t frequency) {
    if(!sx1262_ready) return 0;
    if(!sx126x_set_frequency(&sx1262, frequency)) return sx1262_frequency;
    sx1262_frequency = frequency;
    return frequency;
}

static bool sx1262_int_is_frequency_valid(uint32_t frequency) {
    return frequency >= 150000000 && frequency <= 960000000;
}

static void sx1262_int_set_async_mirror_pin(const GpioPin* gpio) {
    (void)gpio;
}

static const GpioPin* sx1262_int_get_data_gpio(void) {
    return &gpio_lora_dio1;
}

static bool sx1262_int_set_tx(void) {
    /* The SX1262 transmits a buffered packet, not a live bit stream; the
     * packet is written by write_packet() and pushed by start_async_tx(). */
    return sx1262_ready;
}

static void sx1262_int_flush_tx(void) {
    if(!sx1262_ready) return;
    sx126x_set_standby(&sx1262, false);
}

static bool sx1262_int_start_async_tx(void* callback, void* context) {
    (void)callback;
    (void)context;
    /* Flipper's async TX feeds LevelDuration edges; the SX126x cannot emit an
     * arbitrary waveform. Report the limitation instead of emitting garbage. */
    return false;
}

static bool sx1262_int_is_async_complete_tx(void) {
    return true;
}

static void sx1262_int_stop_async_tx(void) {
}

static void sx1262_int_set_rx(void) {
    if(!sx1262_ready) return;
    sx126x_start_receive(&sx1262);
}

static void sx1262_int_flush_rx(void) {
    if(!sx1262_ready) return;
    sx126x_set_standby(&sx1262, false);
}

static void sx1262_int_start_async_rx(void* callback, void* context) {
    (void)callback;
    (void)context;
    /* No edge stream from this radio; packet RX goes through set_rx +
     * rx_pipe_not_empty + read_packet. */
}

static void sx1262_int_stop_async_rx(void) {
    if(sx1262_ready) sx126x_set_standby(&sx1262, false);
}

static float sx1262_int_get_rssi(void) {
    if(!sx1262_ready) return -127.0f;
    return sx126x_measure_rssi(&sx1262, 3);
}

static uint8_t sx1262_int_get_lqi(void) {
    if(!sx1262_ready) return 0;
    const float snr = sx126x_get_snr(&sx1262);
    if(snr < -20.0f) return 0;
    if(snr > 10.0f) return 255;
    return (uint8_t)((snr + 20.0f) * 8.5f);
}

static bool sx1262_int_rx_pipe_not_empty(void) {
    if(!sx1262_ready) return false;
    return sx126x_packet_ready(&sx1262);
}

static bool sx1262_int_is_rx_data_crc_valid(void) {
    if(!sx1262_ready) return false;
    return sx126x_packet_crc_ok(&sx1262);
}

static void sx1262_int_read_packet(uint8_t* data, uint8_t* size) {
    if(!sx1262_ready || !data || !size) {
        if(size) *size = 0;
        return;
    }
    if(!sx126x_read_packet(&sx1262, data, size)) {
        *size = 0;
    }
}

static void sx1262_int_write_packet(const uint8_t* data, uint8_t size) {
    if(!sx1262_ready || !data || !size) return;
    if(!sx126x_transmit(&sx1262, data, size)) {
        ESP_LOGW(TAG, "packet TX failed");
    }
}

/* ------------------------------------------------------------------------- */
/* LoRa                                                                      */
/* ------------------------------------------------------------------------- */

/* The Sub-GHz preset path builds GFSK plans; this drives the same radio as the
 * LoRa modem it is. Nothing here touches the GFSK helpers above, and the next
 * load_preset() call simply reprograms the modem, so the OOK/FSK app keeps
 * working after the LoRa scene closes. */

bool subghz_device_sx1262_lora_configure(const SubGhzSx1262LoraConfig* config) {
    if(!sx1262_ready || !config) return false;

    int8_t power = config->power_dbm;
    if(power > 22) power = 22;
    if(power < -9) power = -9;

    const Sx126xLoraConfig lora = {
        .frequency = config->frequency,
        .spreading_factor = config->spreading_factor,
        .bandwidth = config->bandwidth,
        .coding_rate = config->coding_rate,
        .preamble_length = config->preamble_length ? config->preamble_length :
                                                     SUBGHZ_SX1262_LORA_PREAMBLE_DEFAULT,
        .sync_word = config->sync_word,
        .crc = config->crc,
        .invert_iq = false,
        .power_dbm = power,
    };

    /* Keep the GFSK PA variable in step so a later load_preset() does not undo
     * the power this scene asked for. */
    sx1262_tx_power_dbm = power;
    if(!sx126x_configure_lora(&sx1262, &lora)) {
        ESP_LOGW(TAG, "LoRa setup failed (err %d)", sx126x_get_last_error(&sx1262));
        return false;
    }

    sx1262_frequency = config->frequency;
    return true;
}

bool subghz_device_sx1262_lora_transmit(const uint8_t* data, uint8_t size) {
    if(!sx1262_ready || !data || size == 0) return false;
    return sx126x_transmit(&sx1262, data, size);
}

bool subghz_device_sx1262_lora_receive(void) {
    if(!sx1262_ready) return false;
    return sx126x_start_receive(&sx1262);
}

bool subghz_device_sx1262_lora_packet_ready(void) {
    if(!sx1262_ready) return false;
    return sx126x_packet_ready(&sx1262);
}

bool subghz_device_sx1262_lora_packet_crc_ok(void) {
    if(!sx1262_ready) return false;
    return sx126x_packet_crc_ok(&sx1262);
}

bool subghz_device_sx1262_lora_read_packet(
    uint8_t* data,
    uint8_t* size,
    float* rssi,
    float* snr) {
    if(!sx1262_ready || !data || !size) {
        if(size) *size = 0;
        return false;
    }

    /* Packet status is latched when the packet completes; read_packet() clears
     * the IRQ latch and re-arms receive, so sample it first. */
    const float packet_rssi = sx126x_get_packet_rssi(&sx1262);
    const float packet_snr = sx126x_get_snr(&sx1262);

    if(!sx126x_read_packet(&sx1262, data, size)) {
        *size = 0;
        return false;
    }

    if(rssi) *rssi = packet_rssi;
    if(snr) *snr = packet_snr;
    return true;
}

bool subghz_device_sx1262_lora_channel_active(void) {
    if(!sx1262_ready) return false;
    return sx126x_channel_active(&sx1262);
}

void subghz_device_sx1262_lora_idle(void) {
    if(!sx1262_ready) return;
    sx126x_set_standby(&sx1262, false);
}

const SubGhzDeviceInterconnect subghz_device_sx1262_int_interconnect = {
    .begin = sx1262_int_begin,
    .end = sx1262_int_end,
    .is_connect = sx1262_int_is_connect,
    .reset = sx1262_int_reset,
    .sleep = sx1262_int_sleep,
    .idle = sx1262_int_idle,
    .load_preset = sx1262_int_load_preset,
    .set_frequency = sx1262_int_set_frequency,
    .is_frequency_valid = sx1262_int_is_frequency_valid,
    .set_async_mirror_pin = sx1262_int_set_async_mirror_pin,
    .get_data_gpio = sx1262_int_get_data_gpio,
    .set_tx = sx1262_int_set_tx,
    .flush_tx = sx1262_int_flush_tx,
    .start_async_tx = sx1262_int_start_async_tx,
    .is_async_complete_tx = sx1262_int_is_async_complete_tx,
    .stop_async_tx = sx1262_int_stop_async_tx,
    .set_rx = sx1262_int_set_rx,
    .flush_rx = sx1262_int_flush_rx,
    .start_async_rx = sx1262_int_start_async_rx,
    .stop_async_rx = sx1262_int_stop_async_rx,
    .get_rssi = sx1262_int_get_rssi,
    .get_lqi = sx1262_int_get_lqi,
    .rx_pipe_not_empty = sx1262_int_rx_pipe_not_empty,
    .is_rx_data_crc_valid = sx1262_int_is_rx_data_crc_valid,
    .read_packet = sx1262_int_read_packet,
    .write_packet = sx1262_int_write_packet,
};

const SubGhzDevice subghz_device_sx1262_int = {
    .name = SUBGHZ_DEVICE_SX1262_INT_NAME,
    .interconnect = &subghz_device_sx1262_int_interconnect,
};

#endif /* BOARD_PIN_LORA_NSS */
