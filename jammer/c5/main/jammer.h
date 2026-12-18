#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define JAMMER_BAND_2G 0
#define JAMMER_BAND_5G 1

#define JAMMER_MODE_BEACON 0
#define JAMMER_MODE_DEAUTH 1
#define JAMMER_MODE_MIXED  2
/* 2.4 GHz only: three DSSS-wide carriers parked (1 / 6 / 11) so the whole
 * 2401-2473 span is covered without hopping back and forth. */
#define JAMMER_MODE_WIDE   3
/* BLE: the three advertising channels parked, then the 2 MHz data grid. */
#define JAMMER_MODE_BLE    4
/* All channels of the band, visited by frame count instead of a dwell timer:
 * the fastest full-band revisit the radio can do. */
#define JAMMER_MODE_ALLBAND 5
#define JAMMER_MODE_MAX    JAMMER_MODE_ALLBAND

typedef struct {
    uint8_t  band;      /* JAMMER_BAND_2G / JAMMER_BAND_5G */
    uint8_t  mode;      /* JAMMER_MODE_* */
    uint8_t  channel;   /* 0 = hop the whole band, else fixed channel */
    uint16_t hop_ms;    /* dwell per channel while hopping */
} jammer_cfg_t;

typedef struct {
    uint32_t frames;
    uint16_t deauths;
    uint8_t  channel;
    uint8_t  band;
    uint8_t  running;
    uint8_t  last_err;
} jammer_stats_t;

/* Brings up NVS, netif, event loop and the Wi-Fi driver in STA mode, idle. */
esp_err_t jammer_init(void);

/* Starts the transmit loop. Replaces any running configuration. */
esp_err_t jammer_start(const jammer_cfg_t *cfg);

/* Stops and joins the transmit loop. Safe when already stopped. */
esp_err_t jammer_stop(void);

bool jammer_is_running(void);
jammer_stats_t jammer_get_stats(void);
