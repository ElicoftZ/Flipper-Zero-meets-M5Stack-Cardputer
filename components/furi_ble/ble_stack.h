/**
 * @file ble_stack.h
 * Shared NimBLE host/controller bring-up for the Flipper ESP32 BLE profiles.
 *
 * The NimBLE host differs from Bluedroid in two ways that shape this API:
 *  - GATT services must be registered while the host is still "mutable",
 *    i.e. after nimble_port_init() but BEFORE the host task starts and syncs
 *    with the controller. The register_services hook runs exactly there.
 *  - The host is a single FreeRTOS task ("nimble_host"); there is no
 *    separate BTC/BTU task set to size.
 *
 * Idempotent: furi_ble_stack_start() returns immediately if the stack is
 * already up, furi_ble_stack_stop() is safe when already down.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct FuriBleStackHooks {
    /** Called after nimble_port_init(), while the GATT database is still
     * mutable: register services (ble_gatts_count_cfg/ble_gatts_add_svcs),
     * fill ble_hs_cfg (security params), set the GAP device name and the
     * preferred ATT MTU here. May also install its own ble_hs_cfg.sync_cb /
     * reset_cb (the esp-hidd NimBLE backend does); furi_ble_stack chains
     * them behind its own wrappers. Return 0 on success. May be NULL. */
    int (*register_services)(void* context);
    /** Called once the host is synced with the controller, after any
     * pre-registered sync_cb was chained. Use for ble_hs_id_copy_addr() and
     * ble_gap_adv_set_data(). May be NULL. */
    void (*on_sync)(void* context);
} FuriBleStackHooks;

/** Bring up the BT controller + NimBLE host. Blocks until the host syncs with
 * the controller (typ. < 200 ms after controller enable) or a 5 s timeout.
 * The heap gate (BT_MIN_FREE_INTERNAL in btshim.h) must be checked by the
 * CALLER before calling this: OOM inside IDF aborts the firmware.
 * @return true when synced and ready. On failure the stack is fully torn
 * down again before returning. */
bool furi_ble_stack_start(const FuriBleStackHooks* hooks, void* context);

/** Full teardown from any state: stops advertising/connections via the
 * NimBLE stop procedure (only if synced — otherwise the host task is
 * deleted hard), deinits host AND controller. Reversible: a later
 * furi_ble_stack_start() brings everything back; no esp_bt_controller_
 * mem_release() is ever done here. Cheap and idempotent. */
void furi_ble_stack_stop(void);

/** true while a furi_ble_stack_start() succeeded and no stop() happened. */
bool furi_ble_stack_is_up(void);

#ifdef __cplusplus
}
#endif
