#pragma once

#include <gui/view.h>
#include <stdbool.h>
#include <stdint.h>

/* Jammer view model. The engine thread owns the runtime fields and publishes
 * them every ~120 ms; the view input callback only changes the config through
 * the engine API, never the model directly. */
typedef struct {
    char band_label[12]; /* "300-348" / "387-464" / "779-928" / "300-928" */
    char strategy_label[8]; /* "CW" / "FLOOD" / "SWEEP" */
    char power_label[8]; /* actual PA: "+14dBm" / "7dBm" */
    char reach_label[12]; /* estimate: "1.5km est" / "185m est" */
    char notice[24]; /* refusal text, empty when fine */

    uint32_t frequency; /* current channel, Hz */
    uint32_t hops; /* channels driven since the plan was built */
    uint32_t sweeps; /* completed passes over the plan */
    uint32_t elapsed_ms;
    uint16_t hops_per_sec;
    uint16_t step; /* 0-based index into the plan */
    uint16_t steps; /* plan length */

    uint8_t band; /* SubGhzJammerBand */
    uint8_t strategy; /* SubGhzJammerStrategy */
    uint8_t power; /* SubGhzJammerPower */

    bool running; /* the worker is actually transmitting */
    bool radio_ok; /* a radio answered and accepted the plan */
    bool strategy_ok; /* the selected strategy works on this radio */
    bool request_running; /* the user asked to run (ok button) */
    bool dirty; /* config changed: worker rebuilds plan/preset */
} SubGhzJammerModel;

View* subghz_jammer_view_alloc(void);
void subghz_jammer_view_free(View* view);
