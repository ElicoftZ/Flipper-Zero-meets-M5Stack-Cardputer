#pragma once

#include <gui/view.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "helpers/subghz_custom_event.h"

/* Sub-GHz jammer engine.
 *
 * One radio, one channel at a time. The plan is a list of frequencies over the
 * ISM ranges the fitted radio can transmit on (300-348 / 387-464 / 779-928 MHz
 * for the CC1101, 300-348 / 387-464 / 779-928 for the SX1262 GFSK path); the
 * strategies differ in what the radio does while parked on a channel:
 *
 *   CW    - continuous unmodulated carrier (OOK radios only; the SX1262 has no
 *           OOK modulator and no async-TX waveform engine, so this refuses);
 *   Flood - burst noise on the channel (OOK level noise on the CC1101, one
 *           maximum-random GFSK packet per channel on the SX1262);
 *   Sweep - the same burst with the shortest dwell, stepping every channel of
 *           the plan - still one channel at a time, never simultaneous.
 *
 * The engine runs its own thread, never allocates per channel, and always
 * leaves the radio idle on stop (no carrier left on).
 *
 * PWR is this mode's own power field, one step per press of Right:
 *
 *   MIN  -9 dBm on the SX1262 / -15 dBm on the CC1101 PATABLE
 *   LOW  +5 dBm on the SX1262 /   0 dBm on the CC1101 PATABLE
 *   HIGH +14 dBm on the SX1262 /  7 dBm on the CC1101 PATABLE
 *   MAX  +22 dBm on the SX1262 / 12 dBm on the CC1101 PATABLE
 *
 * The value is written to the radio on change and again before every start:
 * the LoRa scene drives the same SX1262 PA setter, so a preset is never trusted
 * to still hold the power the field shows. The BAND / STRATEGY changes keep the
 * field: nothing here resets it.
 *
 * The reach row is a `est`: the log-distance estimate documented in
 * subghz_jammer.c (n = 3.0, PL(1 m) per band, TX power and the receiver
 * sensitivity of the modulation the strategy emits). Transmit is gated by
 * furi_hal_subghz_is_tx_allowed() on every channel, and a channel the HAL
 * blocks stops the run with `TX not allowed here`. */

#define SUBGHZ_JAMMER_PLAN_MAX     512
#define SUBGHZ_JAMMER_PAYLOAD_MAX  255
#define SUBGHZ_JAMMER_SWEEP_BYTES  16
#define SUBGHZ_JAMMER_FLOOD_BYTES  64

/* Nominal time parked on each channel, in milliseconds. The radio, not this
 * table, decides the real airtime: a packet costs its bits at the preset rate
 * and an OOK carrier burst costs exactly its duration. The view prints the
 * measured hop rate, so the plan is never mistaken for bandwidth coverage. */
#define SUBGHZ_JAMMER_DWELL_CW_MS    150
#define SUBGHZ_JAMMER_DWELL_FLOOD_MS 40
#define SUBGHZ_JAMMER_DWELL_SWEEP_MS 3

typedef enum {
    SubGhzJammerBand300 = 0, /* 300-348 MHz, 500 kHz step, 97 channels  */
    SubGhzJammerBand433, /* 387-464 MHz, 500 kHz step, 155 channels */
    SubGhzJammerBand868, /* 779-928 MHz, 1 MHz step,   150 channels */
    SubGhzJammerBandAll, /* the three bands concatenated, 402 steps  */
    SubGhzJammerBandCount,
} SubGhzJammerBand;

typedef enum {
    SubGhzJammerStrategyCw = 0, /* constant carrier (needs OOK TX)   */
    SubGhzJammerStrategyFlood, /* burst noise on each channel      */
    SubGhzJammerStrategySweep, /* shortest dwell, step every channel */
    SubGhzJammerStrategyCount,
} SubGhzJammerStrategy;

typedef enum {
    SubGhzJammerPowerMin = 0, /* SX1262 -9 dBm / CC1101 PATABLE -15 dBm */
    SubGhzJammerPowerLow, /* SX1262 +5 dBm / CC1101 PATABLE 0 dBm  */
    SubGhzJammerPowerHigh, /* SX1262 +14 dBm / CC1101 PATABLE 7 dBm */
    SubGhzJammerPowerMax, /* SX1262 +22 dBm / CC1101 PATABLE 12 dBm */
    SubGhzJammerPowerCount,
} SubGhzJammerPower;

typedef struct SubGhzJammer SubGhzJammer;

typedef void (*SubGhzJammerCallback)(SubGhzCustomEvent event, void* context);

SubGhzJammer* subghz_jammer_alloc(void);
void subghz_jammer_free(SubGhzJammer* instance);

View* subghz_jammer_get_view(SubGhzJammer* instance);

void subghz_jammer_set_callback(
    SubGhzJammer* instance,
    SubGhzJammerCallback callback,
    void* context);

/* Called on scene enter / exit. start() probes the radio in the worker thread
 * and publishes the refusal instead of blocking when nothing answers; stop()
 * joins the worker and returns the radio to idle. */
void subghz_jammer_start(SubGhzJammer* instance);
void subghz_jammer_stop(SubGhzJammer* instance);

/* Live controls (view input); safe to call in any radio state. */
void subghz_jammer_toggle(SubGhzJammer* instance);
void subghz_jammer_next_band(SubGhzJammer* instance);
void subghz_jammer_next_strategy(SubGhzJammer* instance);
void subghz_jammer_next_power(SubGhzJammer* instance);
void subghz_jammer_back(SubGhzJammer* instance);

/* Fill out[] with the plan for band and return its length (capped at cap).
 * The ALL band concatenates the three ISM ranges in ascending order. */
size_t subghz_jammer_plan_fill(uint8_t band, uint32_t* out, size_t cap);

/* Number of steps the plan for band holds, without building it. */
size_t subghz_jammer_plan_length(uint8_t band);
