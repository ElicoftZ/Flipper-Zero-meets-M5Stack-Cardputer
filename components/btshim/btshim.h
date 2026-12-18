/**
 * @file btshim.h
 * BT service public API — ESP32 implementation
 *
 * Mirrors the STM32 bt.h API surface for compatibility.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <furi.h>
#include "../furi_ble/profile_interface.h"
#include "bt_settings.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RECORD_BT "bt"

/* Minimum free internal RAM / largest free block required before bringing up
 * the BLE stack. Memory budget (cardputer_adv, serial capture 2026-07-02, see
 * ble_spam_hal.c): the controller + Bluedroid consume ~36 KB from the moment
 * the radio starts and bring-up allocations accumulate monotonically, so the
 * gates must guarantee free >= ~36 KB consumption + a floor for whatever runs
 * afterwards, and largest >= the biggest single init allocation (BTU task
 * stack 4096 B, controller task stack 3584 B, BTC task stack 3072 B -- a
 * 12 KB largest-block guard is ~2-3x that). 56 KB free keeps ~20 KB of
 * post-start headroom while still passing after a BLE session (~54-66 KB
 * left: the first Bluedroid init leaks ~13 KB of one-time persistent globals
 * on this no-PSRAM IDF build, plus ~7 KB per further init/deinit cycle), so
 * Settings -> Bluetooth keeps working after BLE Spam / BLE Detector ran. The
 * old 72 KB / 24 KB gates were calibrated before the BLE footprint was
 * shrunk; at 72 KB they silently refused to start after any BLE app session.
 * Every enable path checks this and refuses gracefully instead. Starting
 * below the free threshold OOM-aborts *inside* ESP-IDF and reboots the
 * firmware. Tune on hardware. */
#define BT_MIN_FREE_INTERNAL (56 * 1024)
#define BT_MIN_LARGEST_INTERNAL (12 * 1024)

typedef struct Bt Bt;

typedef enum {
    BtStatusUnavailable,
    BtStatusOff,
    BtStatusAdvertising,
    BtStatusConnected,
} BtStatus;

typedef void (*BtStatusChangedCallback)(BtStatus status, void* context);

/** Change BLE Profile
 *
 * @param bt                 Bt instance
 * @param profile_template   Profile template to change to
 * @param params             Profile parameters. Can be NULL
 *
 * @return          profile instance, NULL on failure
 */
FuriHalBleProfileBase* bt_profile_start(
    Bt* bt,
    const FuriHalBleProfileTemplate* profile_template,
    FuriHalBleProfileParams params);

/** Stop current BLE Profile and restore default profile
 *
 * @param bt        Bt instance
 *
 * @return          true on success
 */
bool bt_profile_restore_default(Bt* bt);

/** Disconnect from Central
 *
 * @param bt        Bt instance
 */
void bt_disconnect(Bt* bt);

/** Set callback for Bluetooth status change notification
 *
 * @param bt        Bt instance
 * @param callback  BtStatusChangedCallback instance
 * @param context   pointer to context
 */
void bt_set_status_changed_callback(Bt* bt, BtStatusChangedCallback callback, void* context);

/** Forget bonded devices
 *
 * @param bt        Bt instance
 */
void bt_forget_bonded_devices(Bt* bt);

/** Set keys storage file path
 *
 * @param bt                    Bt instance
 * @param keys_storage_path     Path to file with saved keys
 */
void bt_keys_storage_set_storage_path(Bt* bt, const char* keys_storage_path);

/** Set default keys storage file path
 *
 * @param bt                    Bt instance
 */
void bt_keys_storage_set_default_path(Bt* bt);

/** Get current BT settings (thread-safe via message queue)
 *
 * @param bt        Bt instance
 * @param settings  Output settings
 */
void bt_get_settings(Bt* bt, BtSettings* settings);

/** Check if BT is enabled
 *
 * @param bt        Bt instance
 * @return          true if enabled
 */
bool bt_is_enabled(Bt* bt);

/** Get current BT status (Unavailable/Off/Advertising/Connected). Lightweight
 * direct read intended for status indicators (e.g. the status LED). */
BtStatus bt_get_status(Bt* bt);

/** Set BT settings (thread-safe via message queue)
 *
 * @param bt        Bt instance
 * @param settings  New settings
 */
void bt_set_settings(Bt* bt, const BtSettings* settings);

/** Stop BLE stack completely (blocking). Frees ~60KB internal RAM for WiFi. */
void bt_stop_stack(Bt* bt);

/** Restart BLE stack (blocking). Only starts if BT is enabled in settings.
 *  Blocks the CALLING thread until Bluedroid has fully re-initialised -- this
 *  is the expensive (~1-2 s) path. Prefer bt_start_stack_async() where the
 *  caller does not need BT immediately. */
void bt_start_stack(Bt* bt);

/** Asynchronous variant of bt_start_stack(): posts the start request and
 *  returns immediately, so the loader/UI thread never blocks while Bluedroid
 *  is brought back up (~1-2 s on this no-PSRAM board).
 *
 *  RACE GUARANTEE: every BT stack state transition is serialized through the
 *  single BT service message queue (FIFO). Any later synchronous
 *  bt_start_stack()/bt_stop_stack() posted from another thread is queued
 *  strictly BEHIND this request and its caller blocks on the api_lock until
 *  the service has fully processed it -- so a caller that truly needs BT
 *  right now can never observe a half-initialised stack; it just waits.
 *  Callers that drive the controller directly (BLE Spam/Walk/Detector) always
 *  call the blocking bt_stop_stack() first, which serializes them the same
 *  way. Poll bt_start_async_pending() to know when the restore finished. */
void bt_start_stack_async(Bt* bt);

/** true while an async start posted via bt_start_stack_async() has not yet
 *  been fully processed by the BT service thread. Cheap volatile read. */
bool bt_start_async_pending(void);

/** Wall time in ms of the most recent bt_handle_stop_stack() / start_stack()
 *  service-side execution (includes Bluedroid + controller transitions).
 *  Refused/short-circuited runs report their (small) real duration. */
uint32_t bt_get_last_stop_ms(void);
uint32_t bt_get_last_start_ms(void);

/** Bounded wait (5 ms steps) until the BT controller is IDLE and Bluedroid is
 *  UNINITIALIZED, i.e. the radio is fully quiet and its RAM reclaimed.
 *  Returns true if reached within timeout_ms, false if still busy. Replaces
 *  the old blind furi_delay_ms(100) "just in case" waits in radio borrowers. */
bool bt_wait_radio_idle(uint32_t timeout_ms);

/** Fully tear down Bluedroid + the BT controller from any state using bounded
 *  status polling (no blind delays): disable/deinit Bluedroid if initialized,
 *  disable/deinit the controller if not IDLE. Returns true if the radio ended
 *  up fully quiet within the per-step poll caps. Safe to call when already
 *  down. Use after bt_stop_stack() only for stacks that bypass the BT service
 *  (e.g. a partial BLE app start that left the controller INITED). */
bool bt_radio_teardown(uint32_t timeout_ms);

/** Reclaim the ~64 KB the BLE stack holds so a heavy external FAP can start.
 *  Reversible: it only stops the stack, it does not release the controller's
 *  reserved RAM, so bt_resume_after_heavy_app() can bring Bluetooth back with
 *  no reboot. No-op if the stack is already down. Idempotent. */
void bt_suspend_for_heavy_app(void);

/** Undo bt_suspend_for_heavy_app(): restart the stack if we were the ones who
 *  stopped it. No-op if nothing was suspended. Never reboots. */
void bt_resume_after_heavy_app(void);

/** Latch set by the WiFi app after it esp_bt_controller_mem_release()'s the BLE
 * controller to reclaim RAM. Once set, esp_bt_controller_init() would fault
 * (the controller's memory is gone), so every BLE start path MUST check
 * bt_is_mem_released() and refuse gracefully until the next reboot. */
void bt_mark_mem_released(void);
bool bt_is_mem_released(void);

/** Free internal heap, the pool the BT controller allocates from. Cheap enough
 * to poll from a UI thread (it reads the heap caps counters, no lock on the
 * allocator's free lists). */
size_t bt_get_free_internal(void);

/** Hand the radio to a caller that drives NimBLE itself (BLE Spam, BLE Jam,
 * BLE Detector).
 *
 * Stops the service's own stack (which may hold ~36-64 KB), waits for the
 * controller to reach IDLE, tears down a controller left INITED/ENABLED by a
 * partial start, then checks the heap gate. min_free_internal must cover the
 * controller + host bring-up plus whatever the caller does afterwards: below it
 * nimble_port_init() runs out of internal RAM and aborts *inside* ESP-IDF
 * instead of returning an error, which reboots the board.
 *
 * Returns false, leaving the radio fully quiet, when the controller's RAM was
 * released for WiFi, when the BT service record does not exist, when the radio
 * will not settle, or when the heap gate fails. Pair with
 * bt_app_radio_release().
 *
 * Not reentrant: callers serialize through the BT service queue, so only one
 * borrower exists at a time -- the same contract BLE Spam already relies on. */
bool bt_app_radio_acquire(size_t min_free_internal);

/** Undo bt_app_radio_acquire(): tear down whatever the borrower left behind
 * and let the BT service restore its own stack. That restore re-checks the
 * BT setting and the heap gate, so on a no-PSRAM board (BT off by default) it
 * stays down and costs nothing. Idempotent. */
void bt_app_radio_release(void);

#ifdef __cplusplus
}
#endif
