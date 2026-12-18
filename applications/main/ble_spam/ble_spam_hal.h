#pragma once

#include <stdbool.h>
#include <stdint.h>

/** Legacy advertising data limit on this build (extended advertising is off), so
 *  a payload includes its AD flags, its header bytes and its data in 31 bytes.
 *  Everything that hands a payload to the radio is bounded by this. */
#define BLE_SPAM_ADV_DATA_MAX 31

/** Outcome of one advertising cycle: stop, rotate the address, set the payload,
 *  start. Anything other than BleSpamHalOk means nothing of that payload went
 *  on air; the running scene renders ble_spam_hal_result_text() and stops the
 *  spam thread instead of leaving the UI claiming it is spamming. */
typedef enum {
    BleSpamHalOk = 0,
    /* The radio was never brought up (prewarm refused, HAL stopped). */
    BleSpamHalErrNotStarted,
    /* Payload empty or longer than BLE_SPAM_ADV_DATA_MAX. */
    BleSpamHalErrAdvData,
    /* BLE_HS_ENOMEM: connectable advertising needs the one connection slot
     * and a peer holds it. */
    BleSpamHalErrNoAdvSlot,
    /* The host or controller went down under us (BLE_HS_EDISABLED). */
    BleSpamHalErrStackDown,
    /* Any other controller/HCI refusal (EINVAL, EALREADY, ...). */
    BleSpamHalErrRefused,
} BleSpamHalResult;

/** True if there is enough free internal RAM to bring up the BLE controller +
 *  NimBLE host for spam/walk. On a no-PSRAM board the app's own UI + UUID DB
 *  can leave less than this, in which case ble_spam_hal_start() would fail;
 *  callers should check this at launch and refuse gracefully instead of
 *  retry-looping. */
bool ble_spam_hal_have_ram(void);

/** Stop btshim, init the BLE controller + NimBLE host for raw advertising.
 *  Idempotent: cheap no-op while the radio is already up from a previous
 *  attack in this session. Also claims the dolphin deed.
 *  @return true on success */
bool ble_spam_hal_start(void);

/** Same bring-up as ble_spam_hal_start() without the dolphin deed, so opening
 *  the spam menu can pay the one-time controller + host cost and the attack
 *  itself goes on air in a few milliseconds. Idempotent.
 *  @return true on success */
bool ble_spam_hal_prewarm(void);

/** Stop BLE spam advertising, deinit the stack, restart btshim. */
void ble_spam_hal_stop(void);

/** Rotate the advertising address and the payload, then advertise again.
 *
 *  The controller refuses LE Set Advertising Data while an advertising instance
 *  is enabled, and LE Set Random Address is refused while advertising is on,
 *  so a payload swap is stop -> new address -> new data -> start. All of those
 *  are synchronous HCI command-tx calls (they return on Command Complete), so
 *  the cycle contains no fixed sleeps. Bounded: at most 3 start attempts.
 *
 *  @param data        complete AD structure, <= BLE_SPAM_ADV_DATA_MAX bytes
 *  @param len         data length
 *  @param connectable true for ADV_IND (pairable prompts need it), false for
 *                     ADV_NONCONN_IND (continuity popups only need scanning)
 *  @return BleSpamHalOk when the payload is advertising */
BleSpamHalResult
    ble_spam_hal_adv_cycle(const uint8_t* data, uint8_t len, bool connectable);

/** Stop the current advertising instance, keep the stack up. Synchronous. */
void ble_spam_hal_stop_adv(void);

/* The scene composes the advertisement (address + payload) and then hands both to
 * the HAL before starting a cycle; declared here because the running scene calls
 * them directly and ble_spam_hal.c defines them. */
void ble_spam_hal_set_random_addr(void);
void ble_spam_hal_set_adv_data(const uint8_t* data, uint8_t len);

/** Short, allocation-free text for a cycle result (screen + logs). */
const char* ble_spam_hal_result_text(BleSpamHalResult result);
