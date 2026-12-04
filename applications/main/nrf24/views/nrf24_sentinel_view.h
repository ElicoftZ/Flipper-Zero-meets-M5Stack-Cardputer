#pragma once

#include <gui/view.h>
#include <stdbool.h>
#include <stdint.h>

/* Passive 2.4 GHz interference / jammer sentinel.
 * Everything here is receive-only: the channel occupancy is measured with the
 * nRF24L01+ Received Power Detector while the chip sits in RX on each channel.
 * Nothing is ever transmitted. */

#define NRF24_SENTINEL_CHANNELS 126 /* nRF24 channels 0..125 = 2400..2525 MHz */
#define NRF24_SENTINEL_LOG      3

/* Bluetooth LE is the reason this exists, so its advertising channels are
 * first-class: 37/38/39 = 2402/2426/2480 MHz = nRF24 channels 2/26/80. The BLE
 * band ends at 2483.5 MHz (channel 83); anything above that is not BLE. */
#define NRF24_SENTINEL_BLE_ADV   3
#define NRF24_SENTINEL_BLE_MAX_CH 83
static const uint8_t nrf24_sentinel_ble_ch[NRF24_SENTINEL_BLE_ADV] = {2, 26, 80};

typedef enum {
    Nrf24SentinelVerdictClear = 0, /* nothing above the learned baseline */
    Nrf24SentinelVerdictCongestion, /* raised, but bursty / clustered -> traffic */
    Nrf24SentinelVerdictCarrier, /* one narrow channel pinned ~100% -> jammer */
    Nrf24SentinelVerdictHopping, /* several isolated hot channels -> hopper */
    Nrf24SentinelVerdictWideband, /* one wide plateau -> WiFi-like occupancy */
    Nrf24SentinelVerdictNoSignal, /* nothing anywhere: dead module or empty band */
    Nrf24SentinelVerdictBleCarrier, /* sustained carrier parked on a BLE channel */
    Nrf24SentinelVerdictBleFlood, /* all three BLE advertising channels raised */
} Nrf24SentinelVerdict;

typedef struct {
    uint32_t start_ms; /* seconds since the sentinel started */
    uint32_t dur_ms; /* duration; 0 while the anomaly is still running */
    uint8_t peak_ch;
    uint8_t kind; /* Nrf24SentinelVerdict the event was raised as */
} Nrf24SentinelEvent;

typedef struct {
    uint8_t occupancy[NRF24_SENTINEL_CHANNELS]; /* 0..255 hit rate over the window */
    uint8_t baseline[NRF24_SENTINEL_CHANNELS]; /* learned baseline occupancy */
    uint8_t ble_state[NRF24_SENTINEL_BLE_ADV]; /* per adv channel: 0 quiet, 1 busy, 2 saturated */
    uint8_t verdict;
    uint8_t peak_ch;
    uint8_t peak_occ;
    uint8_t raise; /* max(occupancy - baseline), 0 when not calibrated */
    uint8_t hot_count; /* channels at >= 90% occupancy */
    uint16_t sweep_ms; /* duration of the last full 126-channel sweep */
    uint32_t windows; /* completed measurement windows */
    uint32_t event_s; /* seconds the newest logged anomaly has been running */
    bool baseline_valid;
    bool calibrating;
    bool running;
    bool hardware_ok;
    bool event_active; /* log[0] is still running */
    Nrf24SentinelEvent log[NRF24_SENTINEL_LOG]; /* [0] = newest */
    uint8_t log_count;
} Nrf24SentinelModel;

typedef enum {
    Nrf24SentinelEventToggle = 1, /* OK: start/stop sweeping */
    Nrf24SentinelEventCalibrate, /* Left: learn the current band as baseline */
} Nrf24SentinelEventId;

View* nrf24_sentinel_view_alloc(void);
void nrf24_sentinel_view_free(View* view);
