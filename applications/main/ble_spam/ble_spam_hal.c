#include "ble_spam_hal.h"

#include <esp_bt.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <furi.h>
#include <furi_hal_random.h>
#include <btshim.h>
#include <dolphin/dolphin.h>
#include <string.h>

#include <ble_stack.h>
#include <host/ble_gap.h>
#include <host/ble_hs.h>
#include <host/ble_hs_id.h>

/* Minimum free internal heap required to bring up the BLE controller +
 * NimBLE host for spam. Below this, nimble_port_init()'s internal msys pool
 * allocations run out of RAM and abort inside ESP-IDF instead of returning an
 * error.
 *
 * Memory budget (cardputer_adv, serial capture 2026-07-02): controller +
 * Bluedroid consume ~36 KB total (free goes 74 KB -> 37.7 KB at "HAL ready")
 * and bring-up allocations accumulate monotonically, so the gate only has to
 * guarantee free >= consumption + a floor for the running app/GUI afterwards.
 * 48 KB = ~36 KB measured consumption + a 12 KB floor (above the 10 KB
 * "safe to allocate a thread" floor btshim uses). It also stays below the
 * ~54-60 KB left after any previous BLE session -- the first Bluedroid init
 * on a boot costs a one-time ~13 KB of persistent globals that deinit does
 * not reclaim, plus ~7 KB per further init/deinit cycle -- so back-to-back
 * handovers (e.g. BLE Detector -> BLE Spam) still start. The old 54 KB
 * threshold sat exactly on that post-session floor and made the reverse
 * handover flaky. */
#define BLE_SPAM_MIN_FREE_INTERNAL (48 * 1024)

#define TAG "BleSpamHal"

static volatile bool s_advertising = false;
/* The BLE controller + NimBLE host deinit leaks ~13-20 KB per init/deinit
 * cycle on this no-PSRAM IDF build, so cycling it per spam attack quickly drops
 * below the 72 KB start threshold and the next start fails. Keep the stack up
 * across attacks: start() is idempotent, the running scene only stops
 * *advertising* on exit, and full teardown happens once when leaving the spam
 * section. */
static bool s_hal_started = false;

/* Advertising parameters, converted from the old esp_ble_adv_params_t:
 * connectable undirected (allows pairing), all channels, 20-40 ms interval,
 * any scan/connect filter policy. The own address type is passed per call to
 * ble_gap_adv_start() as BLE_OWN_ADDR_RANDOM (spam rotates a random static
 * address per packet). */
#define SPAM_ADV_ITVL_MIN 0x20 /* 20 ms (0.625 ms units) */
#define SPAM_ADV_ITVL_MAX 0x40 /* 40 ms */

/* Stack bring-up hooks: spam only advertises, it registers no GATT services. */
static const FuriBleStackHooks spam_stack_hooks = {0};

/* NimBLE GAP event callback: tracks advertising state only (spam never
 * accepts connections; a peer connecting ends the advertising instance). */
static int spam_gap_event(struct ble_gap_event* event, void* arg) {
    (void)arg;
    switch(event->type) {
    case BLE_GAP_EVENT_ADV_COMPLETE:
        s_advertising = false;
        break;
    case BLE_GAP_EVENT_CONNECT:
        /* NimBLE clears the slave state on an inbound connection WITHOUT
         * raising ADV_COMPLETE (ble_gap.c: ble_gap_slave_reset_state()), and
         * spam advertises connectable because the payloads require it. An
         * accepted link therefore sits in the single connection slot
         * (MAX_CONNECTIONS=1) and every later ble_gap_adv_start() fails with
         * BLE_HS_ENOMEM, because connectable advertising needs a free
         * connection object (ble_hs_conn_can_alloc()). Spam stopped silently
         * and permanently the first time a phone or scanner connected.
         * Spam never wants a peer: drop the link immediately. */
        s_advertising = false;
        if(event->connect.status == 0) {
            ble_gap_terminate(event->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        break;
    default:
        break;
    }
    return 0;
}

/* Full radio teardown + btshim restore, safe from any state. Used by the
 * normal stop path AND to undo a partial start: a failed start used to leave
 * the controller INITED/ENABLED behind (stop() early-returns on
 * !s_hal_started), which wedges every later BLE app -- they all require
 * esp_bt_controller_get_status() == IDLE / host fully down and bail
 * silently -- and loses the phone's serial link. */
static void ble_spam_hal_radio_teardown(void) {
    /* Same semantics as before (full Bluedroid + controller teardown from any
     * state), now centralized in btshim with bounded status polling instead of
     * the fixed furi_delay_ms(50) chain. */
    bt_radio_teardown(1000);

    // Restart btshim
    Bt* bt = furi_record_open(RECORD_BT);
    bt_start_stack(bt);
    furi_record_close(RECORD_BT);
}

bool ble_spam_hal_have_ram(void) {
    /* WiFi released the BLE controller's RAM this boot — it cannot be re-inited
     * until reboot. Report "no RAM" so the app gates off gracefully. */
    if(bt_is_mem_released()) return false;
    /* If the btshim serial stack is currently up (Bluetooth enabled in
     * Settings), it is holding ~64 KB right now — but ble_spam_hal_start()
     * stops it first and reclaims that RAM before it needs it. So don't refuse
     * at the launch gate just because free looks low; there will be plenty once
     * the serial stack is swapped out. The phone's serial link drops while
     * spamming and is restored on exit (ble_spam_hal_stop -> bt_start_stack).
     * The strict free check only applies when BT is already off (stack down,
     * nothing to reclaim) — this is what start() itself sees after bt_stop_stack. */
    if(esp_bt_controller_get_status() != ESP_BT_CONTROLLER_STATUS_IDLE) {
        return true;
    }
    return heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >= BLE_SPAM_MIN_FREE_INTERNAL;
}

bool ble_spam_hal_start(void) {
    // Already up from a previous attack in this session: reuse it. This is what
    // keeps repeated attacks from cycling (and leaking) the controller.
    if(s_hal_started) {
        ESP_LOGI(TAG, "BLE spam HAL already started, reusing");
        return true;
    }

    // WiFi released the BLE controller's RAM this boot — esp_bt_controller_init()
    // would fault. Refuse cleanly; the radio needs a reboot to come back.
    if(bt_is_mem_released()) {
        ESP_LOGE(TAG, "BLE controller RAM was released for WiFi; reboot to use BLE");
        return false;
    }

    ESP_LOGI(TAG, "Starting BLE spam HAL...");

    // Stop btshim BLE stack
    Bt* bt = furi_record_open(RECORD_BT);
    bt_stop_stack(bt);
    furi_record_close(RECORD_BT);
    /* bt_stop_stack() is synchronous and (since the btshim teardown now also
     * deinit's the controller) returns with the radio fully quiet; the old
     * fixed furi_delay_ms(100) covered nothing. Bounded poll as a belt-and-
     * braces check for the IDLE/UNINITIALIZED state the memory gate reads. */
    bt_wait_radio_idle(500);

    // Memory gate: bringing up the BLE controller + NimBLE host needs ~48 KB
    // internal RAM. If it fails mid-init it aborts inside ESP-IDF instead of
    // returning an error, taking the whole device down. Check now (after
    // freeing the serial stack) and bail cleanly if there isn't enough -- the
    // caller returns to the menu.
    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if(free_internal < BLE_SPAM_MIN_FREE_INTERNAL) {
        ESP_LOGE(
            TAG,
            "Not enough RAM for BLE spam: %u free, need >= %u",
            (unsigned)free_internal,
            (unsigned)BLE_SPAM_MIN_FREE_INTERNAL);
        ble_spam_hal_radio_teardown();
        return false;
    }

    // Bring up controller + NimBLE host (replaces the old controller init /
    // bluedroid init chain). No GATT services are registered: spam only
    // advertises.
    if(!furi_ble_stack_start(&spam_stack_hooks, NULL)) {
        ESP_LOGE(TAG, "BLE stack start failed");
        ble_spam_hal_radio_teardown();
        return false;
    }

    // Set TX power to maximum for all BLE power types
#ifdef ESP_PWR_LVL_P21
    esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_ADV, ESP_PWR_LVL_P21);
    esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_DEFAULT, ESP_PWR_LVL_P21);
#else
    esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_ADV, ESP_PWR_LVL_P20);
    esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_DEFAULT, ESP_PWR_LVL_P20);
#endif

    s_advertising = false;

    // Set an initial random static address so that the first advertising
    // start can use BLE_OWN_ADDR_RANDOM without falling back to an invalid
    // zero address.
    ble_spam_hal_set_random_addr();

    s_hal_started = true;
    ESP_LOGI(TAG, "BLE spam HAL ready");
    dolphin_deed(DolphinDeedBleSpam);
    return true;
}

void ble_spam_hal_stop(void) {
    if(!s_hal_started) {
        /* A Tracker Scan / Walk session starts the NimBLE host directly through
         * its own HAL and never goes through ble_spam_hal_start(), so
         * s_hal_started stays false while the stack is up and holds ~64 KB.
         * Hand the radio back in that case instead of leaking it for the rest of
         * the boot. When the stack is already down this is a no-op, which is
         * what keeps the normal idempotent path (scene_main on_enter) cheap. */
        if(furi_ble_stack_is_up()) ble_spam_hal_radio_teardown();
        return;
    }
    s_hal_started = false;
    ESP_LOGI(TAG, "Stopping BLE spam HAL...");

    // Stop advertising
    if(s_advertising) {
        ble_gap_adv_stop();
        s_advertising = false;
        furi_delay_ms(50);
    }

    ble_spam_hal_radio_teardown();

    ESP_LOGI(TAG, "BLE spam HAL stopped, btshim restored");
}

bool ble_spam_hal_set_adv_data(const uint8_t* data, uint8_t len) {
    if(len > 31) return false;

    /* NimBLE: setting the payload and starting advertising are synchronous
     * calls (the old Bluedroid flow waited for ADV_DATA_RAW_SET_COMPLETE and
     * started from the callback). Stop any running instance first — the
     * controller rejects LE Set Advertising Data with Command Disallowed while
     * advertising is enabled, and ble_gap_adv_set_data() does not guard against
     * that itself. Trust the host's real state over the shadow flag. */
    if(s_advertising || ble_gap_adv_active()) {
        ble_gap_adv_stop();
        s_advertising = false;
    }

    int rc = ble_gap_adv_set_data(data, len);
    if(rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_set_data: %d", rc);
        return false;
    }

    struct ble_gap_adv_params adv_params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,   // connectable, allows pairing
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
        .itvl_min = SPAM_ADV_ITVL_MIN,        // 20 ms
        .itvl_max = SPAM_ADV_ITVL_MAX,        // 40 ms
        .channel_map = BLE_GAP_ADV_DFLT_CHANNEL_MAP,
        .filter_policy = BLE_HCI_CONN_FILT_NO_WL,
    };
    rc = ble_gap_adv_start(BLE_OWN_ADDR_RANDOM, NULL, BLE_HS_FOREVER,
                           &adv_params, spam_gap_event, NULL);
    if(rc != 0) {
        ESP_LOGW(TAG, "ble_gap_adv_start: %d", rc);
        return false;
    }
    s_advertising = true;
    return true;
}

void ble_spam_hal_stop_adv(void) {
    /* ble_gap_adv_active() is a plain read of the host's slave state, so it
     * cannot be stale the way the shadow flag can. Without this check a stale
     * flag leaves advertising on, and the next set_adv_data is refused by the
     * controller for the rest of the session. */
    if(s_advertising || ble_gap_adv_active()) {
        ble_gap_adv_stop();
        s_advertising = false;
    }
    furi_delay_ms(2);
}

void ble_spam_hal_set_random_addr(void) {
    /* NimBLE order: val[5] is the most significant octet of the address. */
    uint8_t addr[6];
    furi_hal_random_fill_buf(addr, 6);
    // Random static address: top two bits of MSB must be 11 (0xC0..0xFF).
    addr[5] = (addr[5] & 0x3F) | 0xC0;
    /* ble_hs_id_set_rnd writes the HCI LE_Set_Random_Address command
     * synchronously — no event wait needed (the old code polled for
     * SET_STATIC_RAND_ADDR_EVT). Must not be called while advertising, but
     * the caller already stopped it (see ble_spam_hal_set_adv_data). */
    int rc = ble_hs_id_set_rnd(addr);
    if(rc != 0) {
        ESP_LOGW(TAG, "ble_hs_id_set_rnd: %d", rc);
        return;
    }
    furi_delay_ms(2);
}
