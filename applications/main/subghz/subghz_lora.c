#include <boards/board.h>

#include "subghz_lora.h"
#include "views/subghz_lora.h"

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_subghz.h>
#include <sx126x.h>
#include <stdio.h>
#include <string.h>

#include <lib/subghz/devices/devices.h>
#include <lib/subghz/devices/sx1262_int/sx1262_int_interconnect.h>

#define TAG "SubGhzLora"

#define SUBGHZ_LORA_THREAD_STACK 6144
#define SUBGHZ_LORA_POLL_MS      2
/* A chip that vanished is re-probed, never hammered. */
#define SUBGHZ_LORA_REPROBE_MS   1000

/* ------------------------------------------------------------------------- */
/* Preset table                                                               */
/* ------------------------------------------------------------------------- */

/* 915.000 is the US ISM centre the Cap LoRa is sold for; 868.000 and 433.920
 * stay selectable because furi_hal_subghz_is_tx_allowed() gates every
 * transmit anyway. RX is allowed on the same three. */
static const uint32_t lora_frequency[] = {915000000u, 868000000u, 433920000u};
static const uint8_t lora_spreading[] = {7, 8, 9, 10, 11, 12};
static const uint8_t lora_bandwidth[] = {
    Sx126xLoraBw125,
    Sx126xLoraBw250,
    Sx126xLoraBw500,
};
static const uint16_t lora_bandwidth_khz[] = {125, 250, 500};
/* Register coding rate 1..4 -> 4/5 .. 4/8. */
static const uint8_t lora_coding_rate[] = {1, 2, 3, 4};
static const uint16_t lora_preamble[] = {8, 12, 16};
static const uint8_t lora_crc[] = {0, 1};
static const int8_t lora_power_dbm[] = {-9, 5, 14, 22};
static const uint16_t lora_sync_word[] = {
    SUBGHZ_SX1262_LORA_SYNC_PRIVATE,
    SUBGHZ_SX1262_LORA_SYNC_PUBLIC,
};

/* ------------------------------------------------------------------------- */
/* Link budget and estimated reach                                           */
/* ------------------------------------------------------------------------- */

/* Sensitivity, dBm, SX1262 datasheet DS.SX1261-2.W.APP Rev 2.2 (Dec 2024),
 * Table 3-8, RXS_LB: Rx boosted gain, split RF paths, RF switch insertion
 * loss excluded, 1 % PER, 64-byte packet, preamble 8, CR 4/5, CRC on, explicit
 * header. The datasheet prints the SF7 and SF12 corners per bandwidth:
 *
 *   BW 125 kHz: SF7 -124, SF12 -137
 *   BW 250 kHz: SF7 -121, SF12 -134
 *   BW 500 kHz: SF7 -117, SF12 -129
 *
 * That corner row is transcribed in two places that were read on 2026-12-10:
 * the wiki.marcluerssen.de "LoRa" page (SX1261/62 sensitivity, 125/250/500
 * kHz) and an NXP community attachment reproducing the datasheet table (BW_L
 * 125/250/500 kHz against SF7/SF12). Both agree with the six numbers above.
 * The SX127x family sits about 1 dB worse at the same SF and BW (PMC "A Study
 * of LoRa", Table 4: -123/-120/-116 at SF7 for 125/250/500 kHz), so this
 * table must not be reused for an SX1276.
 *
 * SF8..SF11 are the straight-line interpolation between those two printed
 * corners (2.6 dB per step at 125 and 250 kHz, 2.4 dB at 500 kHz); the
 * datasheet does not print them, so they are interpolated rather than quoted.
 * Columns are the lora_bandwidth order: 125, 250, 500 kHz.
 *
 * int16_t, not int8_t: -137 dBm is below INT8_MIN. A signed-char table
 * wrapped it to +119 and the whole link budget for Max came out negative. */
static const int16_t lora_sensitivity_dbm[6][3] = {
    /* SF7 */ {-124, -121, -117},
    /* SF8 */ {-127, -124, -119},
    /* SF9 */ {-129, -126, -122},
    /* SF10 */ {-132, -129, -124},
    /* SF11 */ {-134, -132, -127},
    /* SF12 */ {-137, -134, -129},
};

/* Estimated reach, metres, for the log-distance model
 *
 *   PL(d) = PL(1 m) + 10 * n * log10(d / 1 m)
 *   d     = 10 ^ ((link_budget - PL(1 m)) / (10 * n))
 *
 * with PL(1 m) = 31.7 dB, free space at 915 MHz (20*log10(4*pi / 0.3278 m)),
 * the frequency the presets start on, and n = 3.0.
 *
 * Where n = 3.0 comes from: the classic log-distance table puts free space at
 * 2.0, an urban-area cellular channel at 2.7..3.5 and a shadowed urban one at
 * 3.0..5.0 (Rappaport, Wireless Communications, path-loss exponent table);
 * the outdoor planning tables in circulation split it as rural/open 2.7..3.0,
 * suburban 3.0..3.5, dense urban/forest 3.5..4.0 (d-central Meshtastic range
 * planner, read 2026-12-10). 3.0 is the low, optimistic end of those outdoor
 * fits, so this is the most generous honest number, not the pessimistic one.
 *
 * The estimate assumes a clear line of sight over open ground: no ridge, no
 * building, no foliage, no Fresnel obstruction between the two antennas, and
 * both antennas off the ground. Two handhelds at 1.5 m over street or garden
 * behave closer to n = 4, which is about a third of these numbers, and one
 * ridge in the way is less again. The screen says `est` for that reason: the
 * model is a plan, not a measurement.
 *
 * Generated offline as round(10^((dB - 31.7) / 30.0)); one entry per dB of
 * link budget, 100..160 dB. Integer in the worker: the lookup index is the
 * budget, nothing floats. */
#define SUBGHZ_LORA_LB_MIN 100
#define SUBGHZ_LORA_LB_MAX 160
static const uint32_t lora_reach_m[SUBGHZ_LORA_LB_MAX - SUBGHZ_LORA_LB_MIN + 1] = {
    189,   204,   220,   238,   257,   278,   300,   324,   349,   377,   407,   440,   475,   513,
    554,   598,   646,   697,   753,   813,   878,   948,   1023,  1105,  1193,  1288,  1391,  1502,
    1622,  1751,  1891,  2042,  2205,  2380,  2570,  2775,  2997,  3236,  3494,  3773,  4074,  4399,
    4750,  5129,  5538,  5980,  6457,  6972,  7528,  8128,  8777,  9477,  10233, 11049, 11931, 12882,
    13910, 15020, 16218, 17512, 18909,
};

/* A range preset is three settings at once: spacing factor, bandwidth and PA
 * output. LDRO is not stored here; the driver derives it from the symbol time
 * (lib/drivers/sx126x.c: on above 16 ms per symbol), and these presets land
 * at 0.26 ms (Short, off), 2.05 ms (Medium, off), 16.4 ms (Long, on) and
 * 32.8 ms (Max, on). lora_ldro() below repeats that integer so the screen can
 * print `LDRO` on the presets that get it. */
#define SUBGHZ_LORA_RANGE_COUNT  4
#define SUBGHZ_LORA_RANGE_CUSTOM 4

typedef struct {
    const char* name;
    uint8_t sf_index;
    uint8_t bw_index;
    uint8_t power_index;
} SubGhzLoraRangePreset;

static const SubGhzLoraRangePreset lora_range[] = {
    {"Short", 0, 2, 1}, /* SF7  BW500 +5  LDRO off */
    {"Medium", 2, 1, 2}, /* SF9  BW250 +14 LDRO off */
    {"Long", 4, 0, 2}, /* SF11 BW125 +14 LDRO on  */
    {"Max", 5, 0, 3}, /* SF12 BW125 +22 LDRO on  */
};

/* Symbol time in microseconds, the same integer lib/drivers/sx126x.c uses to
 * decide the low data rate optimiser: 2^SF chips per symbol at BW kHz takes
 * 2^SF / BW microseconds. Keep this identical to the driver, or the screen
 * will claim an LDRO the radio is not using. */
static bool lora_ldro(uint8_t sf_index, uint8_t bw_index) {
    const uint32_t symbol_us =
        ((uint32_t)1u << lora_spreading[sf_index]) * 1000u / lora_bandwidth_khz[bw_index];
    return symbol_us > 16000u;
}

static uint32_t lora_reach_metres(uint8_t sf_index, uint8_t bw_index, int8_t pwr_dbm) {
    int16_t budget =
        (int16_t)((int16_t)pwr_dbm - lora_sensitivity_dbm[sf_index][bw_index]);
    if(budget < SUBGHZ_LORA_LB_MIN) budget = SUBGHZ_LORA_LB_MIN;
    if(budget > SUBGHZ_LORA_LB_MAX) budget = SUBGHZ_LORA_LB_MAX;
    return lora_reach_m[budget - SUBGHZ_LORA_LB_MIN];
}

/* The kilometres keep one decimal and are rounded down, so the number on screen
 * never claims more reach than the model does (4074 m prints as 4.0 km, not
 * 4.1). Metres below a kilometre print whole. */
static void lora_format_reach(uint32_t metres, char* out, size_t cap) {
    if(metres < 1000u) {
        snprintf(out, cap, "%lum", (unsigned long)metres);
    } else {
        snprintf(
            out,
            cap,
            "%lu.%lukm",
            (unsigned long)(metres / 1000u),
            (unsigned long)((metres % 1000u) / 100u));
    }
}

/* ------------------------------------------------------------------------- */
/* Status published to the view                                               */
/* ------------------------------------------------------------------------- */

typedef struct {
    bool radio_ok;
    bool busy;
    bool rx_listening;
    bool notice_is_error;
    uint32_t tx_count;
    uint32_t rx_count;
    int16_t rssi;
    int8_t snr;
    uint8_t last_len;
    uint8_t raw[SUBGHZ_LORA_PAYLOAD_MAX];
    const char* notice;
} SubGhzLoraStatus;

struct SubGhzLora {
    View* view;
    SubGhzLoraCallback callback;
    void* context;

    FuriThread* thread;
    volatile bool stop;

    const SubGhzDevice* device;
    uint32_t tx_sequence;
};

/* ------------------------------------------------------------------------- */
/* Formatting                                                                 */
/* ------------------------------------------------------------------------- */

static void lora_append_param(char* out, size_t cap, bool selected, const char* token) {
    const size_t used = strlen(out);
    const size_t need = strlen(token) + (selected ? 2 : 0) + (used ? 1 : 0) + 1;
    if((used + need) > cap) return;

    if(used) {
        out[used] = ' ';
        out[used + 1] = '\0';
    }
    if(selected) {
        snprintf(out + strlen(out), cap - strlen(out), "[%s]", token);
    } else {
        snprintf(out + strlen(out), cap - strlen(out), "%s", token);
    }
}

/* The RANGE row is the reach, not a register: it is computed from the settings
 * that are currently programmed, so editing SF/BW/PWR directly renames the row
 * to `custom` instead of leaving a preset name over different numbers. The
 * estimate is printed with `est` because it is a path-loss model, not a
 * measurement (see the table above).
 *
 * `RANGE` is abbreviated to `RNG` on the row, and the longest line it can
 * produce is `RNG [Medium] 4.0km est`, 22 characters: the same width the
 * frame row (`PRE8 CRC1 PWR14 [SW12]`) already draws on the 128 px canvas,
 * and this one is all lowercase with two narrow brackets. */
static void lora_format_range(SubGhzLoraModel* model) {
    const bool selected = model->field == SubGhzLoraFieldRange;
    const char* name = model->range_index < SUBGHZ_LORA_RANGE_COUNT ?
                           lora_range[model->range_index].name :
                           "custom";
    char reach[12];
    lora_format_reach(
        lora_reach_metres(
            model->sf_index, model->bw_index, lora_power_dbm[model->power_index]),
        reach,
        sizeof(reach));

    snprintf(
        model->range_label,
        sizeof(model->range_label),
        selected ? "RNG [%s] %s est" : "RNG %s %s est",
        name,
        reach);
}

static void lora_format_config(SubGhzLoraModel* model) {
    char token[12];

    snprintf(
        model->freq_label,
        sizeof(model->freq_label),
        "%lu.%03lu",
        (unsigned long)(lora_frequency[model->freq_index] / 1000000u),
        (unsigned long)((lora_frequency[model->freq_index] % 1000000u) / 1000u));

    model->param_a[0] = '\0';
    model->param_b[0] = '\0';

    snprintf(token, sizeof(token), "SF%u", lora_spreading[model->sf_index]);
    lora_append_param(
        model->param_a,
        sizeof(model->param_a),
        model->field == SubGhzLoraFieldSpreading,
        token);

    snprintf(token, sizeof(token), "BW%u", lora_bandwidth_khz[model->bw_index]);
    lora_append_param(
        model->param_a,
        sizeof(model->param_a),
        model->field == SubGhzLoraFieldBandwidth,
        token);

    snprintf(token, sizeof(token), "CR4/%u", lora_coding_rate[model->cr_index] + 4u);
    lora_append_param(
        model->param_a,
        sizeof(model->param_a),
        model->field == SubGhzLoraFieldCodingRate,
        token);

    /* LDRO is the radio's, not a knob: it is on for the presets whose symbol
     * lasts more than 16 ms (Long and Max here), the same integer the driver
     * applies. It is drawn on the frequency row instead of the modulation row,
     * where the extra word would push `SF10 BW125 [CR4/5]` past 128 px. */
    model->ldro = lora_ldro(model->sf_index, model->bw_index);

    snprintf(token, sizeof(token), "PRE%u", lora_preamble[model->pre_index]);
    lora_append_param(
        model->param_b,
        sizeof(model->param_b),
        model->field == SubGhzLoraFieldPreamble,
        token);

    snprintf(token, sizeof(token), "CRC%u", lora_crc[model->crc_index]);
    lora_append_param(
        model->param_b,
        sizeof(model->param_b),
        model->field == SubGhzLoraFieldCrc,
        token);

    snprintf(token, sizeof(token), "PWR%d", (int)lora_power_dbm[model->power_index]);
    lora_append_param(
        model->param_b,
        sizeof(model->param_b),
        model->field == SubGhzLoraFieldPower,
        token);

    snprintf(token, sizeof(token), "SW%02X", lora_sync_word[model->sync_index]);
    lora_append_param(
        model->param_b,
        sizeof(model->param_b),
        model->field == SubGhzLoraFieldSyncWord,
        token);

    lora_format_range(model);
}

static void lora_format_stat(SubGhzLoraModel* model) {
    if(model->rx_count) {
        snprintf(
            model->stat_label,
            sizeof(model->stat_label),
            "tx%lu rx%lu %ddB%+d l%u",
            (unsigned long)model->tx_count,
            (unsigned long)model->rx_count,
            (int)model->rssi,
            (int)model->snr,
            model->last_len);
    } else {
        snprintf(
            model->stat_label,
            sizeof(model->stat_label),
            "tx%lu rx0 no packet",
            (unsigned long)model->tx_count);
    }
}

static void lora_format_hex(char* out, size_t cap, const uint8_t* data, uint8_t size) {
    out[0] = '\0';
    if(!data || size == 0) return;

    const uint8_t shown = size > SUBGHZ_LORA_HEX_SHOWN ? SUBGHZ_LORA_HEX_SHOWN : size;
    size_t used = 0;
    for(uint8_t i = 0; i < shown; i++) {
        const int written = snprintf(out + used, cap - used, "%s%02X", i ? " " : "", data[i]);
        if(written <= 0 || (size_t)written >= (cap - used)) break;
        used += (size_t)written;
    }
}

/* ------------------------------------------------------------------------- */
/* Radio                                                                      */
/* ------------------------------------------------------------------------- */

#ifdef BOARD_PIN_LORA_NSS
static bool lora_hw_configure(const SubGhzSx1262LoraConfig* config) {
    /* The PA is the interconnect's; the scene and the GFSK presets share it. */
    subghz_device_sx1262_int_set_tx_power(config->power_dbm);
    return subghz_device_sx1262_lora_configure(config);
}

static bool lora_hw_transmit(const uint8_t* data, uint8_t size) {
    return subghz_device_sx1262_lora_transmit(data, size);
}

static bool lora_hw_receive(void) {
    return subghz_device_sx1262_lora_receive();
}

static bool lora_hw_packet_ready(void) {
    return subghz_device_sx1262_lora_packet_ready();
}

static bool lora_hw_packet_crc_ok(void) {
    return subghz_device_sx1262_lora_packet_crc_ok();
}

static bool lora_hw_read_packet(uint8_t* data, uint8_t* size, float* rssi, float* snr) {
    return subghz_device_sx1262_lora_read_packet(data, size, rssi, snr);
}

static void lora_hw_idle(void) {
    subghz_device_sx1262_lora_idle();
}
#else
/* A board without the LoRa cap keeps compiling; every path refuses. */
static bool lora_hw_configure(const SubGhzSx1262LoraConfig* config) {
    UNUSED(config);
    return false;
}

static bool lora_hw_transmit(const uint8_t* data, uint8_t size) {
    UNUSED(data);
    UNUSED(size);
    return false;
}

static bool lora_hw_receive(void) {
    return false;
}

static bool lora_hw_packet_ready(void) {
    return false;
}

static bool lora_hw_packet_crc_ok(void) {
    return false;
}

static bool lora_hw_read_packet(uint8_t* data, uint8_t* size, float* rssi, float* snr) {
    UNUSED(data);
    UNUSED(rssi);
    UNUSED(snr);
    if(size) *size = 0;
    return false;
}

static void lora_hw_idle(void) {
}
#endif

static bool lora_radio_open(SubGhzLora* instance) {
    if(!furi_hal_subghz_is_lora()) return false;

    const SubGhzDevice* device = subghz_devices_get_by_name(SUBGHZ_DEVICE_SX1262_INT_NAME);
    if(!device) return false;

    /* begin() is idempotent: it resets and configures the chip, and the Sub-GHz
     * presets may already have it up. No begin() means no radio to talk to. */
    if(!subghz_devices_begin(device)) return false;
    if(!subghz_devices_is_connect(device)) return false;

    subghz_devices_idle(device);
    instance->device = device;
    return true;
}

static void lora_config_from_model(const SubGhzLoraModel* model, SubGhzSx1262LoraConfig* config) {
    config->frequency = lora_frequency[model->freq_index];
    config->spreading_factor = lora_spreading[model->sf_index];
    config->bandwidth = lora_bandwidth[model->bw_index];
    config->coding_rate = lora_coding_rate[model->cr_index];
    config->preamble_length = lora_preamble[model->pre_index];
    config->sync_word = lora_sync_word[model->sync_index];
    config->crc = lora_crc[model->crc_index] != 0;
    config->power_dbm = lora_power_dbm[model->power_index];
}


/* A raw LoRa frame, not a Flipper protocol packet: any peer with the same
 * frequency / SF / BW / CR / sync word hears it, and the hex head on screen is
 * what that peer receives. Byte 0 is the sequence, so a receiver can tell a
 * retransmission from a new frame. */
static uint8_t lora_build_payload(uint8_t* out, uint32_t sequence, uint32_t frequency) {
    static const char tag[] = "FLIPPER-LORA";
    _Static_assert(
        SUBGHZ_LORA_TX_PAYLOAD == (1 + sizeof(tag) - 1 + 3),
        "LoRa payload length must match the frame bytes below");

    out[0] = (uint8_t)sequence;
    memcpy(out + 1, tag, sizeof(tag) - 1);
    out[13] = (uint8_t)(frequency >> 16);
    out[14] = 0xAA;
    out[15] = 0x55;
    return SUBGHZ_LORA_TX_PAYLOAD;
}

/* ------------------------------------------------------------------------- */
/* Publishing                                                                 */
/* ------------------------------------------------------------------------- */

static void lora_publish(SubGhzLora* instance, const SubGhzLoraStatus* status) {
    with_view_model(
        instance->view,
        SubGhzLoraModel * model,
        {
            model->radio_ok = status->radio_ok;
            model->busy = status->busy;
            model->rx_listening = status->rx_listening;
            model->notice_is_error = status->notice_is_error;
            model->tx_count = status->tx_count;
            model->rx_count = status->rx_count;
            model->rssi = status->rssi;
            model->snr = status->snr;
            model->last_len = status->last_len;

            lora_format_stat(model);
            lora_format_hex(model->hex_label, sizeof(model->hex_label), status->raw, status->last_len);

            if(status->notice) {
                strncpy(model->notice, status->notice, sizeof(model->notice) - 1);
                model->notice[sizeof(model->notice) - 1] = '\0';
            } else {
                model->notice[0] = '\0';
            }
        },
        true);
}

/* Two limits of the mode, not of a transaction, and the screen has a single row
 * for both. When the radio answers, the first line says the PHY is raw (no
 * LoRaWAN MAC, no join, no encryption), the second that the header is explicit
 * (the length rides in the frame, so an implicit-header peer cannot be served).
 * They are shown in turn for two seconds each, then the row goes back to the
 * hex head of the last payload. Any transmit or receive attempt ends the banner,
 * so it never overwrites the answer to what was just pressed. */
#define SUBGHZ_LORA_BANNER_MS 2000

typedef enum {
    SubGhzLoraBannerLoRaWan = 0,
    SubGhzLoraBannerExplicit,
    SubGhzLoraBannerDone,
} SubGhzLoraBanner;

static const char* const lora_banner_notice[] = {
    [SubGhzLoraBannerLoRaWan] = "raw PHY, no LoRaWAN",
    [SubGhzLoraBannerExplicit] = "explicit header only",
};

/* ------------------------------------------------------------------------- */
/* Worker                                                                     */
/* ------------------------------------------------------------------------- */

static int32_t subghz_lora_worker(void* context) {
    SubGhzLora* instance = context;

    SubGhzLoraStatus status = {
        .radio_ok = false,
        .rssi = -127,
        .notice = "Cap LoRa did not answer",
        .notice_is_error = true,
    };

    bool configured = false;
    bool rx_window = false;
    uint32_t rx_deadline = 0;
    uint32_t last_probe = 0;
    SubGhzLoraBanner banner = SubGhzLoraBannerDone;
    uint32_t banner_deadline = 0;

    while(!instance->stop) {
        SubGhzSx1262LoraConfig config;
        bool dirty, want_tx, want_rx;

        with_view_model(
            instance->view,
            SubGhzLoraModel * model,
            {
                lora_config_from_model(model, &config);
                dirty = model->dirty;
                want_tx = model->tx_requested;
                want_rx = model->rx_active;
                model->dirty = false;
                model->tx_requested = false;
            },
            false);

        if(!instance->device) {
            const uint32_t now = furi_get_tick();
            if(last_probe != 0 && (now - last_probe) < furi_ms_to_ticks(SUBGHZ_LORA_REPROBE_MS)) {
                furi_delay_ms(20);
                continue;
            }
            last_probe = now;

            if(!lora_radio_open(instance)) {
                status.radio_ok = false;
                status.busy = false;
                status.rx_listening = false;
                status.notice = "Cap LoRa did not answer";
                status.notice_is_error = true;
                lora_publish(instance, &status);
                furi_delay_ms(100);
                continue;
            }

            configured = false;
            status.radio_ok = true;
            /* The fixed limits of this mode, shown as the radio answers and
             * then handed back to the payload row. */
            banner = SubGhzLoraBannerLoRaWan;
            banner_deadline =
                furi_get_tick() + furi_ms_to_ticks(SUBGHZ_LORA_BANNER_MS);
            status.notice = lora_banner_notice[banner];
            status.notice_is_error = true;
            lora_publish(instance, &status);
        }

        if(dirty || !configured) {
            if(rx_window) {
                lora_hw_idle();
                rx_window = false;
                status.rx_listening = false;
            }

            if(!lora_hw_configure(&config)) {
                status.radio_ok = false;
                status.busy = false;
                status.notice = "LoRa setup failed";
                status.notice_is_error = true;
                lora_publish(instance, &status);
                /* Drop the handle so the next pass re-probes the chip instead
                 * of writing LoRa commands into a radio that stopped answering. */
                instance->device = NULL;
                configured = false;
                furi_delay_ms(200);
                continue;
            }

            configured = true;
            status.radio_ok = true;
        }

        /* Advance the limits banner: two lines, two seconds each, then the row
         * belongs to the payload head again. A press ends it at once, so the
         * banner never sits on top of the answer to that press. */
        if(banner != SubGhzLoraBannerDone) {
            if(want_tx || want_rx) {
                /* The press owns the row from here: drop the banner text and
                 * let the transaction publish its own answer. */
                banner = SubGhzLoraBannerDone;
                status.notice = NULL;
                status.notice_is_error = false;
            } else if((int32_t)(furi_get_tick() - banner_deadline) >= 0) {
                if(banner == SubGhzLoraBannerLoRaWan) {
                    banner = SubGhzLoraBannerExplicit;
                    banner_deadline =
                        furi_get_tick() + furi_ms_to_ticks(SUBGHZ_LORA_BANNER_MS);
                    status.notice = lora_banner_notice[banner];
                    status.notice_is_error = true;
                } else {
                    banner = SubGhzLoraBannerDone;
                    status.notice = NULL;
                    status.notice_is_error = false;
                }
                lora_publish(instance, &status);
            }
        }

        if(want_tx) {
            uint8_t payload[SUBGHZ_LORA_TX_PAYLOAD];
            /* uint16_t so the 255-byte ceiling is a real test, not a widened
             * byte that can never exceed it. */
            const uint16_t size =
                lora_build_payload(payload, instance->tx_sequence + 1u, config.frequency);

            if(size > SUBGHZ_LORA_PAYLOAD_MAX) {
                status.notice = "max 255 bytes";
                status.notice_is_error = true;
                lora_publish(instance, &status);
            } else if(!furi_hal_subghz_is_tx_allowed(config.frequency)) {
                status.notice = "TX not allowed here";
                status.notice_is_error = true;
                lora_publish(instance, &status);
            } else {
                status.busy = true;
                lora_publish(instance, &status);

                const bool sent = lora_hw_transmit(payload, (uint8_t)size);
                status.busy = false;

                if(sent) {
                    instance->tx_sequence++;
                    status.tx_count++;
                    status.last_len = (uint8_t)size;
                    memcpy(status.raw, payload, size);
                    status.notice = NULL;
                    status.notice_is_error = false;
                } else {
                    status.notice = "TX failed";
                    status.notice_is_error = true;
                }
                lora_publish(instance, &status);
            }

            /* transmit() parks the chip in standby; the window re-arms here. */
            if(rx_window && !lora_hw_receive()) {
                rx_window = false;
                status.rx_listening = false;
                lora_publish(instance, &status);
            }
        }

        if(want_rx && !rx_window) {
            if(lora_hw_receive()) {
                rx_window = true;
                rx_deadline = furi_get_tick() + furi_ms_to_ticks(SUBGHZ_LORA_RX_WINDOW_MS);
                status.rx_listening = true;
                status.notice = NULL;
                status.notice_is_error = false;
                lora_publish(instance, &status);
            } else {
                status.rx_listening = false;
                status.notice = "RX arm failed";
                status.notice_is_error = true;
                lora_publish(instance, &status);
                with_view_model(
                    instance->view,
                    SubGhzLoraModel * model,
                    { model->rx_active = false; },
                    true);
            }
        } else if(!want_rx && rx_window) {
            lora_hw_idle();
            rx_window = false;
            status.rx_listening = false;
            lora_publish(instance, &status);
        }

        if(rx_window) {
            if(lora_hw_packet_ready()) {
                uint8_t data[SUBGHZ_LORA_PAYLOAD_MAX];
                uint8_t size = 0;
                float rssi = -127.0f;
                float snr = 0.0f;
                const bool crc_ok = lora_hw_packet_crc_ok();

                if(lora_hw_read_packet(data, &size, &rssi, &snr)) {
                    if(!crc_ok) {
                        status.notice = "packet failed CRC";
                        status.notice_is_error = true;
                    } else {
                        status.rx_count++;
                        status.rssi = (int16_t)(rssi >= 0.0f ? rssi + 0.5f : rssi - 0.5f);
                        status.snr = (int8_t)(snr >= 0.0f ? snr + 0.5f : snr - 0.5f);
                        status.last_len = size;
                        memcpy(status.raw, data, size);
                        status.notice = NULL;
                        status.notice_is_error = false;
                    }
                    lora_publish(instance, &status);
                }
            } else if((int32_t)(furi_get_tick() - rx_deadline) >= 0) {
                /* One bounded window: 5 s of listening, then the radio parks
                 * itself even when nothing ever arrives. */
                lora_hw_idle();
                rx_window = false;
                status.rx_listening = false;
                status.notice = "rx window ended";
                status.notice_is_error = false;
                lora_publish(instance, &status);
                with_view_model(
                    instance->view,
                    SubGhzLoraModel * model,
                    { model->rx_active = false; },
                    true);
            }
        }

        furi_delay_ms(SUBGHZ_LORA_POLL_MS);
    }

    lora_hw_idle();
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Controls                                                                   */
/* ------------------------------------------------------------------------- */

void subghz_lora_next_field(SubGhzLora* instance, int8_t direction) {
    furi_assert(instance);

    with_view_model(
        instance->view,
        SubGhzLoraModel * model,
        {
            int field = (int)model->field + direction;
            if(field < 0) field = SubGhzLoraFieldCount - 1;
            if(field >= SubGhzLoraFieldCount) field = 0;
            model->field = (uint8_t)field;
            lora_format_config(model);
        },
        true);
}

/* Refusals that belong to the field, not to a failed radio transaction: the
 * previous pass covered the OOK presets and the jammer, this covers the LoRa
 * surface. They are written into the model's notice row, which the worker leaves
 * alone until the next radio event, so the `!` line is visible while Olivia
 * keeps turning the knob. */
static void lora_set_notice(SubGhzLoraModel* model, const char* text, bool is_error) {
    strncpy(model->notice, text, sizeof(model->notice) - 1);
    model->notice[sizeof(model->notice) - 1] = '\0';
    model->notice_is_error = is_error;
}

void subghz_lora_change_value(SubGhzLora* instance, int8_t direction) {
    furi_assert(instance);

    with_view_model(
        instance->view,
        SubGhzLoraModel * model,
        {
            uint8_t* index = NULL;
            size_t count = 0;
            bool edited = false;

            switch(model->field) {
            case SubGhzLoraFieldFrequency:
                index = &model->freq_index;
                count = COUNT_OF(lora_frequency);
                break;
            case SubGhzLoraFieldSpreading:
                /* The chip runs SF5..SF12; this mode offers the LoRaWAN
                 * SF7..SF12 and says why it stopped instead of wrapping. */
                if((int)model->sf_index + direction < 0) {
                    lora_set_notice(model, "SF5-6 not offered", true);
                    break;
                }
                if((int)model->sf_index + direction >= (int)COUNT_OF(lora_spreading)) {
                    lora_set_notice(model, "SF max 12", true);
                    break;
                }
                index = &model->sf_index;
                count = COUNT_OF(lora_spreading);
                edited = true;
                break;
            case SubGhzLoraFieldBandwidth:
                /* Narrow BW 7.8..62.5 kHz is chip-legal but not part of this
                 * LoRaWAN surface; never quietly round it to 125 kHz. */
                if((int)model->bw_index + direction < 0) {
                    lora_set_notice(model, "narrow BW not offered", true);
                    break;
                }
                if((int)model->bw_index + direction >= (int)COUNT_OF(lora_bandwidth)) {
                    lora_set_notice(model, "BW max 500", true);
                    break;
                }
                index = &model->bw_index;
                count = COUNT_OF(lora_bandwidth);
                edited = true;
                break;
            case SubGhzLoraFieldCodingRate:
                index = &model->cr_index;
                count = COUNT_OF(lora_coding_rate);
                break;
            case SubGhzLoraFieldPreamble:
                index = &model->pre_index;
                count = COUNT_OF(lora_preamble);
                break;
            case SubGhzLoraFieldCrc:
                index = &model->crc_index;
                count = COUNT_OF(lora_crc);
                break;
            case SubGhzLoraFieldPower:
                index = &model->power_index;
                count = COUNT_OF(lora_power_dbm);
                edited = true;
                break;
            case SubGhzLoraFieldSyncWord:
                index = &model->sync_index;
                count = COUNT_OF(lora_sync_word);
                break;
            case SubGhzLoraFieldRange: {
                /* One pick sets SF, BW and PWR together. `custom` is the state
                 * left behind by editing one of the three by hand, and stepping
                 * out of it resumes at Short (+) or Max (-). */
                int value = model->range_index < SUBGHZ_LORA_RANGE_COUNT ?
                                (int)model->range_index :
                                (direction > 0 ? -1 : SUBGHZ_LORA_RANGE_COUNT);
                value += direction;
                if(value < 0) value = SUBGHZ_LORA_RANGE_COUNT - 1;
                if(value >= SUBGHZ_LORA_RANGE_COUNT) value = 0;
                model->range_index = (uint8_t)value;
                model->sf_index = lora_range[value].sf_index;
                model->bw_index = lora_range[value].bw_index;
                model->power_index = lora_range[value].power_index;
                model->dirty = true;
                lora_format_config(model);
                break;
            }
            default:
                break;
            }

            if(index && count) {
                int value = (int)*index + direction;
                if(value < 0) value = (int)count - 1;
                if(value >= (int)count) value = 0;
                *index = (uint8_t)value;
                if(edited) model->range_index = SUBGHZ_LORA_RANGE_CUSTOM;
                model->dirty = true;
                lora_format_config(model);
            }
        },
        true);
}

void subghz_lora_request_tx(SubGhzLora* instance) {
    furi_assert(instance);

    with_view_model(
        instance->view,
        SubGhzLoraModel * model,
        {
            if(model->radio_ok) model->tx_requested = true;
        },
        true);
}

void subghz_lora_toggle_rx(SubGhzLora* instance) {
    furi_assert(instance);

    with_view_model(
        instance->view,
        SubGhzLoraModel * model,
        {
            if(model->radio_ok) model->rx_active = !model->rx_active;
        },
        true);
}

void subghz_lora_back(SubGhzLora* instance) {
    furi_assert(instance);
    if(instance->callback) {
        instance->callback(SubGhzCustomEventViewLoraBack, instance->context);
    }
}

/* ------------------------------------------------------------------------- */
/* Lifecycle                                                                  */
/* ------------------------------------------------------------------------- */

SubGhzLora* subghz_lora_alloc(void) {
    SubGhzLora* instance = malloc(sizeof(SubGhzLora));
    memset(instance, 0, sizeof(SubGhzLora));

    instance->view = subghz_lora_view_alloc();
    view_set_context(instance->view, instance);

    with_view_model(
        instance->view,
        SubGhzLoraModel * model,
        {
            model->freq_index = 0; /* 915.000 MHz */
            model->range_index = 2; /* Long: SF11 BW125 +14 */
            model->sf_index = 4; /* SF11 */
            model->bw_index = 0; /* 125 kHz */
            model->cr_index = 0; /* 4/5 */
            model->pre_index = 0; /* 8 */
            model->crc_index = 1; /* on */
            model->power_index = 2; /* +14 dBm */
            model->sync_index = 0; /* 0x12 private */
            model->field = SubGhzLoraFieldFrequency;
            model->rssi = -127;
            model->notice_is_error = true;
            strncpy(model->notice, "Cap LoRa did not answer", sizeof(model->notice) - 1);
            lora_format_config(model);
            lora_format_stat(model);
        },
        true);

    return instance;
}

void subghz_lora_start(SubGhzLora* instance) {
    furi_assert(instance);
    if(instance->thread) return;

    with_view_model(
        instance->view,
        SubGhzLoraModel * model,
        {
            model->tx_requested = false;
            model->rx_active = false;
            model->rx_listening = false;
            model->busy = false;
            model->dirty = true;
        },
        true);

    instance->stop = false;
    instance->thread =
        furi_thread_alloc_ex("SubGhzLora", SUBGHZ_LORA_THREAD_STACK, subghz_lora_worker, instance);
    furi_thread_start(instance->thread);
}

void subghz_lora_stop(SubGhzLora* instance) {
    furi_assert(instance);

    if(instance->thread) {
        instance->stop = true;
        furi_thread_join(instance->thread);
        furi_thread_free(instance->thread);
        instance->thread = NULL;
    }

    /* The worker parks the radio before it returns; forget the handle so the
     * next start() re-probes instead of trusting a stale pointer. */
    instance->device = NULL;

    with_view_model(
        instance->view,
        SubGhzLoraModel * model,
        {
            model->busy = false;
            model->rx_listening = false;
            model->rx_active = false;
        },
        true);
}

void subghz_lora_free(SubGhzLora* instance) {
    furi_assert(instance);

    subghz_lora_stop(instance);
    subghz_lora_view_free(instance->view);
    free(instance);
}

View* subghz_lora_get_view(SubGhzLora* instance) {
    furi_assert(instance);
    return instance->view;
}

void subghz_lora_set_callback(
    SubGhzLora* instance,
    SubGhzLoraCallback callback,
    void* context) {
    furi_assert(instance);
    instance->callback = callback;
    instance->context = context;
}
