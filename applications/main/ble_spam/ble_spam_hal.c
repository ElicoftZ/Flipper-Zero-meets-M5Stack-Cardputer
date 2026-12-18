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
/* The dolphin deed is claimed once per app run by the first real attack, not by
 * the menu prewarm, so browsing the menu does not bump it. */
static bool s_deed_claimed = false;

/* Advertising parameters.

 * 0x20 = 20 ms in 0.625 ms units and is the shortest legacy interval this
 * host accepts: ble_gap_adv_validate() rejects itvl_min < 0x20 unless
 * BLE_HIGH_DUTY_ADV_ITVL is enabled, and it is not in sdkconfig. min == max
 * on purpose: with a range the controller is free to stretch the interval
 * towards 40 ms, which halves how often each payload is repeated while it is
 * on air.
 *
 * channel_map 0x07 = channels 37, 38 and 39. Legacy advertising sends one
 * PDU per enabled channel per advertising event, so 3 PDUs go out every
 * 20 ms and a phone scanning any single channel still hears the payload.
 *
 * disc_mode NON: the spam payloads are never scannable (no scan response
 * data is set), so advertising is ADV_IND or ADV_NONCONN_IND and nothing
 * answers SCAN_REQ. The own address type is BLE_OWN_ADDR_RANDOM: spam
 * rotates a random static address per packet. */
#define SPAM_ADV_ITVL 0x20
#define SPAM_ADV_CHANNEL_MAP 0x07
/* One retry per start attempt for a busy connection slot, then give up and
 * report: a refused start must not turn into a retry loop. */
#define SPAM_ADV_START_ATTEMPTS 3
#define SPAM_ADV_RETRY_DELAY_MS 5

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
         * raising ADV_COMPLETE (ble_gap.c: ble_gap_slave_reset_state()),
         * and the pair-prompt payloads advertise connectable because
         * Android's Fast Pair searcher needs a connectable advertisement.
         * An accepted link therefore sits in the single connection slot
         * (MAX_CONNECTIONS=1) and a later connectable
         * ble_gap_adv_start() fails with BLE_HS_ENOMEM, because
         * connectable advertising needs a free connection object
         * (ble_hs_conn_can_alloc()). Spam never wants a peer: drop the
         * link immediately so the slot goes back to advertising. */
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

/* Random static address (top two bits of the MSB set), written while
 * advertising is stopped. ble_hs_id_set_rnd() issues HCI LE Set Random Address
 * and returns on Command Complete, so no wait is needed after it. */
static BleSpamHalResult ble_spam_hal_rotate_addr(void) {
    /* NimBLE order: val[5] is the most significant octet of the address. */
    uint8_t addr[6];
    furi_hal_random_fill_buf(addr, 6);
    /* Random static address: top two bits of MSB must be 11 (0xC0..0xFF). */
    addr[5] = (addr[5] & 0x3F) | 0xC0;
    int rc = ble_hs_id_set_rnd(addr);
    if(rc != 0) {
        /* Only rejected for a malformed static address (all-zero / all-one
         * random part), which is a 1-in-2^46 event. */
        ESP_LOGW(TAG, "ble_hs_id_set_rnd: %d", rc);
        return BleSpamHalErrRefused;
    }
    return BleSpamHalOk;
}

static bool ble_spam_hal_bringup(void) {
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
    ble_spam_hal_rotate_addr();

    s_hal_started = true;
    ESP_LOGI(TAG, "BLE spam HAL ready");
    return true;
}

bool ble_spam_hal_start(void) {
    // Already up from a previous attack in this session: reuse it. This is what
    // keeps repeated attacks from cycling (and leaking) the controller.
    if(!ble_spam_hal_bringup()) return false;
    /* Claim the deed once per app run, on the first real attack: the menu
     * prewarm brings the radio up without it, and reusing a warm radio must
     * not bump the counters again. */
    if(!s_deed_claimed) {
        s_deed_claimed = true;
        dolphin_deed(DolphinDeedBleSpam);
    }
    return true;
}

bool ble_spam_hal_prewarm(void) {
    return ble_spam_hal_bringup();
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

    // Stop advertising (synchronous: returns on the controller's Command
    // Complete, so the stack is quiet before it is torn down).
    ble_spam_hal_stop_adv();

    ble_spam_hal_radio_teardown();

    ESP_LOGI(TAG, "BLE spam HAL stopped, btshim restored");
}

BleSpamHalResult
    ble_spam_hal_adv_cycle(const uint8_t* data, uint8_t len, bool connectable) {
    if(!s_hal_started) return BleSpamHalErrNotStarted;
    if(len == 0 || len > BLE_SPAM_ADV_DATA_MAX) return BleSpamHalErrAdvData;

    /* Stop first: the controller rejects LE Set Advertising Data with Command
     * Disallowed while an advertising instance is enabled, and rejects LE Set
     * Random Address while advertising, and ble_gap_adv_set_data() does not
     * guard against that itself. Trust the host's real state over the shadow
     * flag. */
    ble_spam_hal_stop_adv();

    BleSpamHalResult res = ble_spam_hal_rotate_addr();
    if(res != BleSpamHalOk) return res;

    int rc = ble_gap_adv_set_data(data, len);
    if(rc != 0) {
        ESP_LOGW(TAG, "ble_gap_adv_set_data: %d", rc);
        return BleSpamHalErrRefused;
    }

    struct ble_gap_adv_params adv_params = {
        /* ADV_IND for the pairing prompts (Android's Fast Pair searcher only
         * considers a connectable advertisement), ADV_NONCONN_IND for the
         * continuity popups, which only need to be scanned: a phone cannot
         * connect and therefore cannot take the single connection slot the
         * spam needs. */
        .conn_mode = connectable ? BLE_GAP_CONN_MODE_UND : BLE_GAP_CONN_MODE_NON,
        .disc_mode = BLE_GAP_DISC_MODE_NON,
        .itvl_min = SPAM_ADV_ITVL,
        .itvl_max = SPAM_ADV_ITVL,
        .channel_map = SPAM_ADV_CHANNEL_MAP,
        .filter_policy = BLE_HCI_CONN_FILT_NO_WL,
    };

    for(uint8_t attempt = 0; attempt < SPAM_ADV_START_ATTEMPTS; attempt++) {
        rc = ble_gap_adv_start(
            BLE_OWN_ADDR_RANDOM, NULL, BLE_HS_FOREVER, &adv_params, spam_gap_event, NULL);
        if(rc == 0) {
            s_advertising = true;
            return BleSpamHalOk;
        }
        /* Only a busy connection slot is worth retrying: spam_gap_event
         * terminates any accepted link, so the slot frees within a few
         * milliseconds. Everything else is a real refusal and is reported. */
        if(rc != BLE_HS_ENOMEM || attempt + 1 >= SPAM_ADV_START_ATTEMPTS) break;
        furi_delay_ms(SPAM_ADV_RETRY_DELAY_MS);
        ble_spam_hal_stop_adv();
    }

    ESP_LOGW(TAG, "ble_gap_adv_start: %d (connectable=%d)", rc, connectable);
    switch(rc) {
    case BLE_HS_ENOMEM:
        return BleSpamHalErrNoAdvSlot;
    case BLE_HS_EDISABLED:
        return BleSpamHalErrStackDown;
    default:
        return BleSpamHalErrRefused;
    }
}

void ble_spam_hal_stop_adv(void) {
    /* ble_gap_adv_active() is a plain read of the host's slave state, so it
     * cannot be stale the way the shadow flag can. Without this check a stale
     * flag leaves advertising on, and the next set_adv_data is refused by the
     * controller for the rest of the session. ble_gap_adv_stop() returns on
     * the controller's Command Complete, so advertising is already off when
     * this returns -- no delay needed. */
    if(s_advertising || ble_gap_adv_active()) {
        ble_gap_adv_stop();
        s_advertising = false;
    }
}

const char* ble_spam_hal_result_text(BleSpamHalResult result) {
    switch(result) {
    case BleSpamHalOk:
        return "ok";
    case BleSpamHalErrNotStarted:
        return "radio not up";
    case BleSpamHalErrAdvData:
        return "bad adv data";
    case BleSpamHalErrNoAdvSlot:
        return "no adv slot";
    case BleSpamHalErrStackDown:
        return "stack went down";
    case BleSpamHalErrRefused:
    default:
        return "adv refused";
    }
}
