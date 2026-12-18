/**
 * @file ble_jam.h
 * BLE interference source ("jammer") on the board's own BT controller.
 *
 * NimBLE broadcaster only: no GATT services, no connections accepted, no
 * allocation per packet. The engine borrows the radio from the BT service
 * (bt_app_radio_acquire), advertises non-connectable undirected PDUs, and hands
 * the radio back on stop.
 *
 * What this can and cannot do, stated up front: a BLE advertising flood
 * pollutes the three advertising channels (2402 / 2426 / 2480 MHz) so scanners
 * and passive observers see a saturated, always-changing advertising space. It
 * does NOT drop an established connection, does NOT encrypt-jam, and a phone
 * already connected to something else keeps its connection. BLE never exposes
 * raw PDU transmission to the host on this controller, so the leaky-bucket
 * "just keep advertising" approach is the whole attack surface here.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Heap gate for the controller + NimBLE host bring-up. 48 KB is the measured
 * floor BLE Spam needs on the Cardputer-ADV: ~36 KB goes to the controller and
 * host, the rest is the floor for the running app/GUI. Below this,
 * nimble_port_init() runs out of internal RAM and aborts inside ESP-IDF
 * instead of returning an error, so every start path checks first. */
#define BLE_JAM_MIN_FREE_INTERNAL (48 * 1024)

/* Advertising interval, in milliseconds. 20 ms is the fastest non-connectable
 * interval this controller accepts (HCI min for ADV_NONCONN_IND is 100 ms; the
 * ESP controller takes 20 ms, and the engine falls back to 100 ms and reports
 * it if a given controller refuses). */
#define BLE_JAM_INTERVAL_FAST_MS   20
#define BLE_JAM_INTERVAL_NORMAL_MS 40
#define BLE_JAM_INTERVAL_SLOW_MS   100

#define BLE_JAM_PAYLOAD_LEN 31

typedef enum {
    /* One advertising instance, started once and never stopped: the controller
     * repeats ADV_NONCONN_IND itself forever, all three advertising channels
     * per event. Maximum duty cycle, zero host involvement per packet. */
    BleJamStrategyCw = 0,
    /* Start/stop churn: every cycle is a fresh random static address and a
     * fresh payload, so scanners re-resolve the peer and re-read the data
     * instead of caching it. Collisions come from the controller's re-armed
     * schedule, not from overlapping instances (BLE_MULTI_ADV is off). */
    BleJamStrategyFlood,
    /* Same churn, but each instance advertises on ONE channel (37 / 38 / 39 in
     * turn) instead of all three: the whole interval's energy lands on one
     * channel per instance, which concentrates it at the cost of needing three
     * instances to cover the band. */
    BleJamStrategyAllBand,
    BleJamStrategyCount,
} BleJamStrategy;

typedef enum {
    BleJamStatusIdle = 0,
    BleJamStatusStarting,
    BleJamStatusRunning,
    BleJamStatusError,
} BleJamStatus;

/* Refusal reasons reported in BleJamState.error. */
#define BLE_JAM_ERR_NONE          0
#define BLE_JAM_ERR_NO_RAM        1 /* heap gate failed before bring-up */
#define BLE_JAM_ERR_MEM_RELEASED  2 /* WiFi released the controller's RAM */
#define BLE_JAM_ERR_STACK         3 /* NimBLE host/controller bring-up failed */
#define BLE_JAM_ERR_ADV           4 /* advertising was refused */
#define BLE_JAM_ERR_THREAD        5 /* worker thread could not be created */

typedef struct {
    uint8_t  strategy; /* BleJamStrategy */
    uint16_t interval_ms; /* BLE_JAM_INTERVAL_*_MS */
} BleJamConfig;

typedef struct {
    uint8_t  status; /* BleJamStatus */
    uint8_t  strategy; /* strategy actually running */
    uint8_t  error; /* BLE_JAM_ERR_* */
    uint8_t  channel_map; /* advertising channel bitmask (bit0=37, 1=38, 2=39) */
    uint16_t interval_ms; /* interval the controller accepted */
    int8_t   tx_power_dbm; /* what esp_ble_tx_power_get reports */
    uint32_t instances; /* advertising instances started (payload churn) */
    size_t   free_internal; /* free internal heap, sampled while running */
} BleJamState;

/* Start the jammer. Returns immediately: the radio hand-over and the NimBLE
 * bring-up take ~1-2 s on this no-PSRAM board, so they run on the engine
 * thread and the caller polls ble_jam_get_state().status. cfg may be NULL for
 * defaults (CW, fast interval). */
bool ble_jam_start(const BleJamConfig* cfg);

/* Allocates the engine lock and fills the defaults. Called implicitly by
 * ble_jam_start(); call it from the app's init if the state is read before a
 * start (e.g. to show "idle" with sane defaults). Idempotent. */
void ble_jam_init(void);

/* Stop and join the engine thread, stop advertising, hand the radio back to the
 * BT service. Safe when not running, safe to call twice. */
void ble_jam_stop(void);

bool ble_jam_is_running(void);

/* Change strategy/interval while running: the engine re-reads the config each
 * iteration and restarts advertising with the new parameters. No reboot, no
 * stack teardown. */
void ble_jam_set_config(const BleJamConfig* cfg);

BleJamState ble_jam_get_state(void);

/* "CW" / "FLOOD" / "ALL". */
const char* ble_jam_strategy_label(uint8_t strategy);

/* "NO RAM" / "BT RAM TAKEN" / "STACK" / "ADV" / "" for an error code. */
const char* ble_jam_error_label(uint8_t error);

#ifdef __cplusplus
}
#endif
