#include <boards/board.h>

#include "subghz_jammer.h"

#include <furi.h>
#include <furi_hal.h>
#include <stdio.h>
#include <string.h>

#include <lib/subghz/devices/devices.h>
#include <lib/subghz/devices/cc1101_configs.h>
#include <lib/subghz/devices/cc1101_int/cc1101_int_interconnect.h>
#include <lib/subghz/devices/sx1262_int/sx1262_int_interconnect.h>

#include "views/subghz_jammer.h"
#include "helpers/subghz_txrx.h"

#define TAG "SubGhzJammer"

/* ISM ranges this radio can transmit on. furi_hal_subghz_is_tx_allowed() gates
 * them to 299 999 755..350 000 335 / 386 999 938..467 750 000 /
 * 778 999 847..928 000 000 Hz, so every planned step is inside the TX window. */
typedef struct {
    const char* label;
    uint32_t start;
    uint32_t end;
    uint32_t step;
} SubGhzJammerBandSpec;

static const SubGhzJammerBandSpec jam_bands[] = {
    {"300-348", 300000000u, 348000000u, 500000u},
    {"387-464", 387000000u, 464000000u, 500000u},
    {"779-928", 779000000u, 928000000u, 1000000u},
};

#define JAM_BAND_COUNT ((uint8_t)COUNT_OF(jam_bands))

/* Local register copy max size: the biggest preset blob plus the PA table. */
#define JAM_PRESET_MAX 128

typedef struct {
    uint32_t frequency;
    uint32_t step;
    uint32_t steps;
    uint32_t hops;
    uint32_t sweeps;
    uint32_t elapsed_ms;
    uint16_t hops_per_sec;
    bool running;
    bool radio_ok;
    bool strategy_ok;
    const char* notice;
} SubGhzJammerStatus;

struct SubGhzJammer {
    View* view;
    SubGhzJammerCallback callback;
    void* context;

    FuriThread* worker;
    volatile bool stop;

    const SubGhzDevice* device;
    bool lora; /* SX1262 backend: no OOK, no async-TX waveform engine */
    bool async_capable; /* start_async_tx() worked on this radio */
    volatile bool tx_active; /* read from the async-TX yield callback */
    bool cw; /* carrier vs noise pattern for the running async TX */
    bool level;
    uint32_t rng; /* xorshift state, ISR-safe (no rand()) */

    uint32_t plan[SUBGHZ_JAMMER_PLAN_MAX];
    size_t plan_len;
    uint8_t plan_band; /* band the plan was built for, 0xFF = stale */
};

/* ------------------------------------------------------------------------- */
/* Band plan                                                                  */
/* ------------------------------------------------------------------------- */

static size_t jam_band_length(uint8_t band) {
    return (size_t)((jam_bands[band].end - jam_bands[band].start) / jam_bands[band].step) + 1;
}

size_t subghz_jammer_plan_length(uint8_t band) {
    if(band == SubGhzJammerBandAll) {
        size_t total = 0;
        for(uint8_t i = 0; i < JAM_BAND_COUNT; i++) total += jam_band_length(i);
        return total;
    }
    if(band >= JAM_BAND_COUNT) return 0;
    return jam_band_length(band);
}

size_t subghz_jammer_plan_fill(uint8_t band, uint32_t* out, size_t cap) {
    if(!out || cap == 0) return 0;

    const uint8_t first = (band == SubGhzJammerBandAll) ? 0 : band;
    const uint8_t last = (band == SubGhzJammerBandAll) ? (JAM_BAND_COUNT - 1) : band;
    if(first >= JAM_BAND_COUNT || last >= JAM_BAND_COUNT || first > last) return 0;

    size_t count = 0;
    for(uint8_t b = first; b <= last; b++) {
        for(uint32_t f = jam_bands[b].start; f <= jam_bands[b].end; f += jam_bands[b].step) {
            if(count == cap) return count;
            out[count++] = f;
        }
    }
    return count;
}

static const char* jam_band_label(uint8_t band) {
    if(band == SubGhzJammerBandAll) return "300-928";
    if(band >= JAM_BAND_COUNT) return "?";
    return jam_bands[band].label;
}

static const char* jam_strategy_label(uint8_t strategy) {
    switch(strategy) {
    case SubGhzJammerStrategyCw:
        return "CW";
    case SubGhzJammerStrategyFlood:
        return "FLOOD";
    case SubGhzJammerStrategySweep:
        return "SWEEP";
    default:
        return "?";
    }
}

/* Output power per step, in the unit the fitted radio takes:
 * - CC1101: PATABLE index for subghz_txrx_set_tx_power() (12/7/0/-15 dBm AM);
 * - SX1262: SET_TX_PARAMS dBm, clamped to the chip's -9..+22 window. */
static int8_t jam_power_dbm(uint8_t power) {
    switch(power) {
    case SubGhzJammerPowerMax:
        return 22;
    case SubGhzJammerPowerHigh:
        return 14;
    case SubGhzJammerPowerLow:
        return 5;
    default:
        return -9;
    }
}

static uint8_t jam_power_pa_index(uint8_t power) {
    switch(power) {
    case SubGhzJammerPowerMax:
        return 0; /* preset maximum, 12 dBm AM */
    case SubGhzJammerPowerHigh:
        return 2; /* 0xCD, 7 dBm */
    case SubGhzJammerPowerLow:
        return 4; /* 0x50, 0 dBm */
    default:
        return 6; /* 0x1D, -15 dBm */
    }
}

static const char* jam_power_label(uint8_t power, bool lora) {
    switch(power) {
    case SubGhzJammerPowerMax:
        return lora ? "+22dBm" : "12dBm";
    case SubGhzJammerPowerHigh:
        return lora ? "+14dBm" : "7dBm";
    case SubGhzJammerPowerLow:
        return lora ? "+5dBm" : "0dBm";
    default:
        return lora ? "-9dBm" : "-15dBm";
    }
}

/* Actual PA output of the selected step, dBm. jam_power_dbm() above is the
 * SX1262 SET_TX_PARAMS value; the CC1101 PATABLE bytes this engine patches are
 * AM powers (12 / 7 / 0 / -15 dBm), so the reach model must not reuse the
 * SX1262 window for the OOK path. */
static int8_t jam_power_tx_dbm(uint8_t power, bool lora) {
    if(lora) return jam_power_dbm(power);

    switch(power) {
    case SubGhzJammerPowerMax:
        return 12;
    case SubGhzJammerPowerHigh:
        return 7;
    case SubGhzJammerPowerLow:
        return 0;
    default:
        return -15;
    }
}

/* ------------------------------------------------------------------------- */
/* Estimated reach                                                            */
/* ------------------------------------------------------------------------- */

/* What a victim receiver needs to hear for the strategy to bite: the modulation
 * this engine puts on the air, and the level at which that modulation is usable.
 *
 *   OOK, -108 dBm. The CC1101 datasheet (SWRS061, RF performance) prints
 *   -116 dBm at 0.6 kBaud, 433 MHz, 1 % PER. The OOK650 preset loaded here
 *   runs 3.79 kBaud (lib/subghz/devices/cc1101_configs.c, MDMCFG3 = 0x32), and
 *   6.3x the rate costs 10*log10(3.79/0.6) = 8 dB, so -108 dBm.
 *
 *   GFSK, -114 dBm. The SX1261/2 datasheet (DS.SX1261-2, FSK receive
 *   specifications) prints -123 dBm at 1.2 kb/s, 5 kHz deviation, 20 kHz filter,
 *   split RF paths. The SX1262 path here runs 9.6 kb/s -- sx1262_int_interconnect.c
 *   maps OOK650 to a 9600 Bd GFSK link -- and 8x the rate costs
 *   10*log10(9.6/1.2) = 9 dB, so -114 dBm. The 117 kHz filter that mapping
 *   selects is wider than the rate needs, and a wider victim filter collects
 *   more of the jammer, so this stays the pessimistic number for that path.
 *
 * Both are levels at the victim's antenna, not levels where a packet decodes:
 * jamming only needs the interference above that threshold. */
#define JAM_REACH_SENS_OOK_DBM  (-108)
#define JAM_REACH_SENS_GFSK_DBM (-114)

/* Path loss at 1 m, dB, free space: 20*log10(4*pi/lam), sampled at the TOP
 * edge of each band (348 / 464 / 928 MHz). A channel lower in the band loses
 * less and reaches at least this far, so the screen never overstates a channel.
 * ALL walks up to 928 MHz, so it takes that value: the shortest of the three
 * and the worst case over the plan. */
static uint8_t jam_reach_pl1m_dbm(uint8_t band) {
    switch(band) {
    case SubGhzJammerBand300:
        return 23; /* 348 MHz */
    case SubGhzJammerBand433:
        return 26; /* 464 MHz */
    default:
        return 32; /* 928 MHz, and every channel of ALL */
    }
}

/* Estimated reach for the log-distance model
 *
 *   PL(d) = PL(1 m) + 10 * n * log10(d / 1 m)
 *   d    = 10 ^ ((tx_dbm - sens_dbm - PL(1 m)) / (10 * n))
 *
 * with n = 3.0, the exponent the LoRa scene already documents in
 * subghz_lora.c: free space is 2.0, a shadowed urban channel is 3.0..5.0
 * (Rappaport, path-loss exponent table), and the outdoor planning tables split
 * it as rural/open 2.7..3.0, suburban 3.0..3.5, dense urban/forest 3.5..4.0
 * (d-central Meshtastic range planner). 3.0 is the low, optimistic end of
 * those outdoor fits, so this is the most generous honest number.
 *
 * The estimate assumes a clear line of sight over open ground: no ridge, no
 * building, no foliage, no Fresnel obstruction, both antennas up. Two handhelds
 * at 1.5 m over street or garden behave closer to n = 4, about a third of
 * these numbers, which is why the row says `est`.
 *
 * Generated offline as floor(10^(e/30)) for e = 40..130 dB, one entry per dB
 * of the exponent, so the worker only indexes this table: no float, no log. */
#define JAM_REACH_E_MIN 40
#define JAM_REACH_E_MAX 130
static const uint32_t jam_reach_m[JAM_REACH_E_MAX - JAM_REACH_E_MIN + 1] = {
    21,    23,    25,    27,    29,    31,    34,    36,    39,    42,    46,    50,
    54,    58,    63,    68,    73,    79,    85,    92,    100,   107,   116,   125,
    135,   146,   158,   171,   184,   199,   215,   232,   251,   271,   292,   316,
    341,   368,   398,   429,   464,   501,   541,   584,   630,   681,   735,   794,
    857,   926,   1000,  1079,  1165,  1258,  1359,  1467,  1584,  1711,  1847,  1995,
    2154,  2326,  2511,  2712,  2928,  3162,  3414,  3686,  3981,  4298,  4641,  5011,
    5411,  5843,  6309,  6812,  7356,  7943,  8576,  9261,  10000, 10797, 11659, 12589,
    13593, 14677, 15848, 17113, 18478, 19952, 21544,
};

static uint32_t jam_reach_metres(uint8_t power, uint8_t band, bool lora) {
    const int16_t sens = lora ? JAM_REACH_SENS_GFSK_DBM : JAM_REACH_SENS_OOK_DBM;
    int16_t exponent = (int16_t)jam_power_tx_dbm(power, lora) - sens -
                       (int16_t)jam_reach_pl1m_dbm(band);
    if(exponent < JAM_REACH_E_MIN) exponent = JAM_REACH_E_MIN;
    if(exponent > JAM_REACH_E_MAX) exponent = JAM_REACH_E_MAX;
    return jam_reach_m[exponent - JAM_REACH_E_MIN];
}

/* Kilometres keep one decimal and round down, so the row never claims more
 * reach than the model does (2928 m prints 2.9 km, not 3.0). Metres below a
 * kilometre print whole. `est` rides on the same string. */
static void jam_fill_reach(
    char* out,
    size_t cap,
    uint8_t power,
    uint8_t band,
    bool lora) {
    const uint32_t metres = jam_reach_metres(power, band, lora);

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

    /* ` est` is appended by hand, not through a second %s, so the truncation the
     * compiler cannot rule out never happens: the suffix is dropped instead of
     * the number. */
    const size_t used = strlen(out);
    if((used + 4u) < cap) {
        memcpy(out + used, " est", 4);
        out[used + 4] = '\0';
    }
}

/* ------------------------------------------------------------------------- */
/* Radio setup                                                                */
/* ------------------------------------------------------------------------- */

/* Length of the CC1101 register blob: pairs up to the 0x00/0x00 terminator
 * plus the 8-byte PATABLE that follows it. The extern array is incomplete in
 * the header, so the terminator is the only portable size source. */
static size_t jam_preset_length(const uint8_t* regs) {
    size_t i = 0;
    while(i + 1 < JAM_PRESET_MAX && !(regs[i] == 0 && regs[i + 1] == 0)) {
        i += 2;
    }
    if(i + 2 + 8 > JAM_PRESET_MAX) return 0;
    return i + 2 + 8;
}

/* Bring the radio up (SX1262 only has a begin()) and check it answers. */
static bool jam_radio_open(SubGhzJammer* instance) {
    const bool lora = furi_hal_subghz_is_lora();
    const char* name = lora ? SUBGHZ_DEVICE_SX1262_INT_NAME : SUBGHZ_DEVICE_CC1101_INT_NAME;

    const SubGhzDevice* device = subghz_devices_get_by_name(name);
    if(!device) return false;

    /* The internal CC1101 has no begin(); it is configured by furi_hal. The
     * SX1262 begin() is idempotent and reports the chip answering or not. */
    if(lora && !subghz_devices_begin(device)) return false;
    if(!subghz_devices_is_connect(device)) return false;

    instance->device = device;
    instance->lora = lora;
    instance->async_capable = true; /* decided by the first async attempt */
    instance->plan_band = 0xFF;

    subghz_devices_idle(device);
    return true;
}

/* Load the modulation plan for this strategy + power. Runs once per config
 * change, never per channel. */
static void jam_load_preset(SubGhzJammer* instance, uint8_t power) {
    const SubGhzDevice* device = instance->device;
    if(!device) return;

    if(instance->lora) {
#ifdef BOARD_PIN_LORA_NSS
        /* The interconnect builds the GFSK plan itself; the PA dBm is its. */
        subghz_device_sx1262_int_set_tx_power(jam_power_dbm(power));
#endif
        subghz_devices_load_preset(device, FuriHalSubGhzPresetOok650Async, NULL);
    } else {
        /* OOK650 register blob with the PATABLE byte patched for this step. */
        uint8_t regs[JAM_PRESET_MAX];
        const size_t len = jam_preset_length(subghz_device_cc1101_preset_ook_650khz_async_regs);
        if(len == 0 || len > sizeof(regs)) return;
        memcpy(regs, subghz_device_cc1101_preset_ook_650khz_async_regs, len);
        subghz_txrx_set_tx_power(regs, len, jam_power_pa_index(power));
        subghz_devices_load_preset(device, FuriHalSubGhzPresetCustom, regs);
    }
}

static void jam_tx_stop(SubGhzJammer* instance) {
    if(!instance->device) return;
    if(instance->tx_active) {
        instance->tx_active = false;
        subghz_devices_stop_async_tx(instance->device);
    }
    subghz_devices_idle(instance->device);
}

/* Continuous async-TX yield. Runs in the RMT/timer context: no logging, no
 * malloc, no locks. The middleware only emits a sample on a level transition,
 * so the callback must alternate. CW keeps a high-duty carrier (long highs,
 * short lows); flood alternates random noise. */
static LevelDuration jam_async_tx_yield(void* context) {
    SubGhzJammer* instance = context;
    if(!instance->tx_active) return level_duration_reset();

    uint32_t x = instance->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    instance->rng = x;

    instance->level = !instance->level;
    uint32_t duration;
    if(instance->cw) {
        duration = instance->level ? (9000u + (x % 3000u)) : (80u + (x % 120u));
    } else {
        duration = instance->level ? (150u + (x % 650u)) : (100u + (x % 400u));
    }
    return level_duration_make(instance->level, duration);
}

/* Drive one channel.
 * Returns 1 when the channel was driven, -1 when the radio refused: either the
 * strategy needs an OOK carrier this radio cannot make, or the radio stopped
 * answering. Returns -2 when the HAL does not allow TX on that frequency (a
 * region window narrower than the plan). Never blocks past one packet / one
 * dwell window. */
static int jam_step(
    SubGhzJammer* instance,
    uint32_t frequency,
    uint8_t strategy,
    uint32_t* reported_frequency) {
    const SubGhzDevice* device = instance->device;
    if(!device) return -1;

    /* The band plan is built inside the ISM ranges, but the legal TX windows
     * come from the region and from the fitted radio (furi_hal_subghz_is_tx_allowed),
     * and they are not the same list. Refuse instead of keying the PA on a
     * channel the firmware forbids. */
    if(!furi_hal_subghz_is_tx_allowed(frequency)) return -2;

    const uint32_t real = subghz_devices_set_frequency(device, frequency);
    if(real == 0) return -1; /* radio did not answer */
    if(reported_frequency) *reported_frequency = real;

    if(strategy == SubGhzJammerStrategyCw) {
        instance->cw = true;
        instance->level = false;
        instance->rng = (frequency ^ furi_get_tick()) | 1u; /* xorshift seed, never 0 */
        instance->tx_active = true;
        if(!subghz_devices_start_async_tx(device, jam_async_tx_yield, instance)) {
            instance->tx_active = false;
            return -1; /* no unmodulated carrier on this radio (SX1262) */
        }
        furi_delay_ms(SUBGHZ_JAMMER_DWELL_CW_MS);
        instance->tx_active = false;
        subghz_devices_stop_async_tx(device);
        subghz_devices_idle(device);
        return 1;
    }

    if(instance->async_capable) {
        instance->cw = false;
        instance->level = false;
        instance->rng = (frequency ^ furi_get_tick()) | 1u;
        instance->tx_active = true;
        if(subghz_devices_start_async_tx(device, jam_async_tx_yield, instance)) {
            furi_delay_ms(
                strategy == SubGhzJammerStrategySweep ? SUBGHZ_JAMMER_DWELL_SWEEP_MS :
                                                        SUBGHZ_JAMMER_DWELL_FLOOD_MS);
            instance->tx_active = false;
            subghz_devices_stop_async_tx(device);
            subghz_devices_idle(device);
            return 1;
        }
        instance->tx_active = false;
        /* This radio has no async waveform engine: use its packet engine. */
        instance->async_capable = false;
    }

    /* The SX1262 transmits a buffered packet, not a live bit stream. A CC1101
     * that refused async TX has no sane packet fallback (its presets are
     * async OOK), so it refuses instead of writing an unframed FIFO. */
    if(!instance->lora) return -1;

    uint8_t payload[SUBGHZ_JAMMER_PAYLOAD_MAX];
    const uint8_t size = (strategy == SubGhzJammerStrategySweep) ? SUBGHZ_JAMMER_SWEEP_BYTES :
                                                                  SUBGHZ_JAMMER_FLOOD_BYTES;
    for(uint8_t i = 0; i < size; i++) {
        payload[i] = (uint8_t)((i * 31u) + (frequency >> 8) + (frequency >> 16));
    }

    subghz_devices_write_packet(device, payload, size);
    subghz_devices_idle(device);
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Worker                                                                     */
/* ------------------------------------------------------------------------- */

static void jam_publish(SubGhzJammer* instance, const SubGhzJammerStatus* status) {
    with_view_model(
        instance->view,
        SubGhzJammerModel * model,
        {
            model->frequency = status->frequency;
            model->step = (uint16_t)status->step;
            model->steps = (uint16_t)status->steps;
            model->hops = status->hops;
            model->sweeps = status->sweeps;
            model->elapsed_ms = status->elapsed_ms;
            model->hops_per_sec = status->hops_per_sec;
            model->running = status->running;
            model->radio_ok = status->radio_ok;
            model->strategy_ok = status->strategy_ok;
            /* The reach follows the PWR field and the band, so it is filled
             * here from the config the worker is about to drive. */
            jam_fill_reach(
                model->reach_label,
                sizeof(model->reach_label),
                model->power,
                model->band,
                instance->lora);
            if(status->notice) {
                strncpy(model->notice, status->notice, sizeof(model->notice) - 1);
                model->notice[sizeof(model->notice) - 1] = '\0';
            } else {
                model->notice[0] = '\0';
            }
        },
        true);
}

/* Labels and plan length follow the requested config immediately, so the UI
 * reacts on the key press instead of waiting for the worker. */
static void jam_publish_config(SubGhzJammer* instance) {
    with_view_model(
        instance->view,
        SubGhzJammerModel * model,
        {
            strncpy(model->band_label, jam_band_label(model->band), sizeof(model->band_label) - 1);
            model->band_label[sizeof(model->band_label) - 1] = '\0';
            strncpy(
                model->strategy_label,
                jam_strategy_label(model->strategy),
                sizeof(model->strategy_label) - 1);
            model->strategy_label[sizeof(model->strategy_label) - 1] = '\0';
            strncpy(
                model->power_label,
                jam_power_label(model->power, instance->lora),
                sizeof(model->power_label) - 1);
            model->power_label[sizeof(model->power_label) - 1] = '\0';
            jam_fill_reach(
                model->reach_label,
                sizeof(model->reach_label),
                model->power,
                model->band,
                instance->lora);
            model->steps = (uint16_t)subghz_jammer_plan_length(model->band);
            if(model->step >= model->steps) model->step = 0;
        },
        true);
}

static int32_t subghz_jammer_worker(void* context) {
    SubGhzJammer* instance = context;
    const uint32_t tick_hz = furi_kernel_get_tick_frequency();

    uint32_t step = 0;
    uint32_t hops = 0;
    uint32_t sweeps = 0;
    uint32_t start_tick = 0;
    uint32_t frequency = 0;
    uint32_t last_publish = 0;
    uint32_t last_open_try = 0;

    uint8_t active_band = 0xFF;
    uint8_t active_strategy = 0xFF;
    uint8_t active_power = 0xFF;
    /* Re-apply the PA before the first start. The LoRa scene drives the same
     * SX1262 setter and can leave the chip at its own TX power between two
     * jammer runs, so the preset the last run loaded is not trusted. */
    bool force_preset = true;
    bool was_want = false;

    bool running = false;
    bool radio_ok = true;
    bool strategy_ok = true;
    const char* notice = NULL;

    while(!instance->stop) {
        uint8_t band;
        uint8_t strategy;
        uint8_t power;
        bool want;

        with_view_model(
            instance->view,
            SubGhzJammerModel * model,
            {
                band = model->band;
                strategy = model->strategy;
                power = model->power;
                want = model->request_running;
                model->dirty = false;
            },
            false);

        /* Every fresh start re-applies the PWR field, even when no knob moved:
         * the LoRa scene shares the setter and can have changed the PA. */
        if(want && !was_want) force_preset = true;
        was_want = want;

        /* -- radio presence: probe without blocking the UI ------------------ */
        if(!instance->device) {
            const uint32_t now = furi_get_tick();
            if(last_open_try == 0 || (now - last_open_try) >= furi_ms_to_ticks(1000)) {
                last_open_try = now;
                if(jam_radio_open(instance)) {
                    radio_ok = true;
                    notice = NULL;
                    active_band = 0xFF; /* force plan + preset rebuild */
                } else {
                    radio_ok = false;
                    strategy_ok = true;
                    notice = "no Sub-GHz radio";
                    want = false;
                    running = false;
                    with_view_model(
                        instance->view,
                        SubGhzJammerModel * model,
                        { model->request_running = false; },
                        true);
                }
            }

            if(!instance->device) {
                const SubGhzJammerStatus idle_status = {
                    .frequency = 0,
                    .step = 0,
                    .steps = subghz_jammer_plan_length(band),
                    .hops = 0,
                    .sweeps = 0,
                    .elapsed_ms = 0,
                    .hops_per_sec = 0,
                    .running = false,
                    .radio_ok = false,
                    .strategy_ok = true,
                    .notice = notice,
                };
                jam_publish(instance, &idle_status);
                furi_delay_ms(100);
                continue;
            }
        }

        const bool config_changed =
            (band != active_band) || (strategy != active_strategy) || (power != active_power);

        if(config_changed && instance->tx_active) jam_tx_stop(instance);

        /* Applied on change and again before every start: the field is the
         * radio's only power source, so the preset carries it even while the
         * engine is stopped. */
        if(config_changed || force_preset) {
            jam_load_preset(instance, power);
            active_band = band;
            active_strategy = strategy;
            active_power = power;
            force_preset = false;
        }

        if(want) {
            if(instance->plan_band != band) {
                instance->plan_len =
                    subghz_jammer_plan_fill(band, instance->plan, COUNT_OF(instance->plan));
                instance->plan_band = band;
                step = 0;
                hops = 0;
                sweeps = 0;
                start_tick = furi_get_tick();
            }

            if(instance->plan_len == 0) {
                strategy_ok = true;
                notice = "empty band plan";
                running = false;
                want = false;
                with_view_model(
                    instance->view, SubGhzJammerModel * model, { model->request_running = false; }, true);
            } else {
                const int result = jam_step(instance, instance->plan[step], strategy, &frequency);
                if(result == -2) {
                    /* The HAL forbids TX on this channel: refuse instead of
                     * driving the PA on a frequency the region blocks. */
                    jam_tx_stop(instance);
                    running = false;
                    strategy_ok = true;
                    radio_ok = true;
                    notice = "TX not allowed here";
                    want = false;
                    with_view_model(
                        instance->view,
                        SubGhzJammerModel * model,
                        { model->request_running = false; },
                        true);
                } else if(result < 0) {
                    jam_tx_stop(instance);
                    running = false;
                    if(strategy == SubGhzJammerStrategyCw) {
                        strategy_ok = false;
                        notice = "no OOK on Cap LoRa";
                    } else {
                        strategy_ok = true;
                        radio_ok = false;
                        notice = "radio not answering";
                        instance->device = NULL; /* re-probe on the next pass */
                        instance->plan_band = 0xFF;
                    }
                    with_view_model(
                        instance->view,
                        SubGhzJammerModel * model,
                        { model->request_running = false; },
                        true);
                } else {
                    running = true;
                    strategy_ok = true;
                    notice = NULL;
                    hops++;
                    step++;
                    if(step >= instance->plan_len) {
                        step = 0;
                        sweeps++;
                    }
                }
            }
        } else {
            jam_tx_stop(instance);
            running = false;
        }

        const uint32_t now = furi_get_tick();
        if(last_publish == 0 || (now - last_publish) >= furi_ms_to_ticks(120) || !want) {
            last_publish = now;

            uint32_t elapsed_ms = 0;
            uint32_t hops_per_sec = 0;
            if(start_tick != 0) {
                elapsed_ms =
                    (uint32_t)(((uint64_t)(now - start_tick) * 1000u) / (uint64_t)tick_hz);
                if(elapsed_ms > 300) {
                    hops_per_sec = (uint32_t)(((uint64_t)hops * 1000u) / elapsed_ms);
                }
            }

            const SubGhzJammerStatus status = {
                .frequency = frequency,
                .step = step,
                .steps = instance->plan_len ? instance->plan_len :
                                              subghz_jammer_plan_length(band),
                .hops = hops,
                .sweeps = sweeps,
                .elapsed_ms = elapsed_ms,
                .hops_per_sec = (uint16_t)MIN(hops_per_sec, 65535u),
                .running = running,
                .radio_ok = radio_ok,
                .strategy_ok = strategy_ok,
                .notice = notice,
            };
            jam_publish(instance, &status);
        }

        furi_delay_ms(want && running ? 1 : 20);
    }

    jam_tx_stop(instance);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Controls                                                                   */
/* ------------------------------------------------------------------------- */

void subghz_jammer_toggle(SubGhzJammer* instance) {
    furi_assert(instance);

    with_view_model(
        instance->view,
        SubGhzJammerModel * model,
        {
            if(model->radio_ok && model->strategy_ok) {
                model->request_running = !model->request_running;
                model->dirty = true;
            }
        },
        true);
}

void subghz_jammer_next_band(SubGhzJammer* instance) {
    furi_assert(instance);

    with_view_model(
        instance->view,
        SubGhzJammerModel * model,
        {
            model->band = (uint8_t)((model->band + 1) % SubGhzJammerBandCount);
            model->dirty = true;
            model->strategy_ok = true;
            model->notice[0] = '\0';
        },
        true);
    jam_publish_config(instance);
}

void subghz_jammer_next_strategy(SubGhzJammer* instance) {
    furi_assert(instance);

    with_view_model(
        instance->view,
        SubGhzJammerModel * model,
        {
            model->strategy = (uint8_t)((model->strategy + 1) % SubGhzJammerStrategyCount);
            model->dirty = true;
            /* A new strategy may be supported even if the last one was not. */
            model->strategy_ok = true;
            model->notice[0] = '\0';
        },
        true);
    jam_publish_config(instance);
}

void subghz_jammer_next_power(SubGhzJammer* instance) {
    furi_assert(instance);

    with_view_model(
        instance->view,
        SubGhzJammerModel * model,
        {
            model->power = (uint8_t)((model->power + 1) % SubGhzJammerPowerCount);
            model->dirty = true;
        },
        true);
    jam_publish_config(instance);
}

void subghz_jammer_back(SubGhzJammer* instance) {
    furi_assert(instance);
    if(instance->callback) {
        instance->callback(SubGhzCustomEventViewJammerBack, instance->context);
    }
}

/* ------------------------------------------------------------------------- */
/* Lifecycle                                                                  */
/* ------------------------------------------------------------------------- */

SubGhzJammer* subghz_jammer_alloc(void) {
    SubGhzJammer* instance = malloc(sizeof(SubGhzJammer));
    memset(instance, 0, sizeof(SubGhzJammer));

    instance->lora = furi_hal_subghz_is_lora();
    instance->view = subghz_jammer_view_alloc();
    view_set_context(instance->view, instance);
    instance->plan_band = 0xFF;

    with_view_model(
        instance->view,
        SubGhzJammerModel * model,
        {
            model->band = SubGhzJammerBand433;
            model->strategy = SubGhzJammerStrategyFlood;
            model->power = SubGhzJammerPowerHigh;
            model->request_running = false;
            model->running = false;
            model->radio_ok = true; /* optimistic until the first probe */
            model->strategy_ok = true;
            model->dirty = true;
            model->frequency = 0;
            model->notice[0] = '\0';
        },
        true);
    jam_publish_config(instance);

    return instance;
}

void subghz_jammer_start(SubGhzJammer* instance) {
    furi_assert(instance);
    if(instance->worker) return;

    with_view_model(
        instance->view,
        SubGhzJammerModel * model,
        {
            model->request_running = false;
            model->running = false;
            model->dirty = true;
            model->step = 0;
            model->hops = 0;
            model->sweeps = 0;
            model->elapsed_ms = 0;
            model->hops_per_sec = 0;
            model->strategy_ok = true;
            model->notice[0] = '\0';
        },
        true);
    jam_publish_config(instance);

    instance->stop = false;
    instance->worker =
        furi_thread_alloc_ex("SubGhzJammer", 6144, subghz_jammer_worker, instance);
    furi_thread_start(instance->worker);
}

void subghz_jammer_stop(SubGhzJammer* instance) {
    furi_assert(instance);

    if(instance->worker) {
        instance->stop = true;
        furi_thread_join(instance->worker);
        furi_thread_free(instance->worker);
        instance->worker = NULL;
    }

    /* No carrier left running: stop the async TX and park the radio in idle. */
    jam_tx_stop(instance);
    if(instance->device) {
        subghz_devices_idle(instance->device);
        instance->device = NULL;
    }
    instance->plan_band = 0xFF;
    instance->plan_len = 0;

    with_view_model(
        instance->view,
        SubGhzJammerModel * model,
        {
            model->request_running = false;
            model->running = false;
        },
        true);
}

void subghz_jammer_free(SubGhzJammer* instance) {
    furi_assert(instance);

    subghz_jammer_stop(instance);
    subghz_jammer_view_free(instance->view);
    free(instance);
}

View* subghz_jammer_get_view(SubGhzJammer* instance) {
    furi_assert(instance);
    return instance->view;
}

void subghz_jammer_set_callback(
    SubGhzJammer* instance,
    SubGhzJammerCallback callback,
    void* context) {
    furi_assert(instance);
    instance->callback = callback;
    instance->context = context;
}
