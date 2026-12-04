/* Adapted 2026-11-13 from ElicoftZ/Momuntum_Flipper_For_T_Embed.
 * NimBLE and bounded-memory implementation; see LICENSE (GPLv3). */
#include "ble_detector_parse.h"

#include <furi.h>
#include <btshim.h>
#include <dialogs/dialogs.h>
#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/submenu.h>
#include <dolphin/dolphin.h>
#include <esp_bt.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include <ble_stack.h>
#include <host/ble_gap.h>
#include <host/ble_hs.h>

#include <ble_spam/ble_types_compat.h>

/* The device table lives on the heap and grows by doubling: a static 48-entry
 * array ran out long before a busy street does, and static RAM is the scarce
 * resource here. Growth is refused (and reported on screen) instead of failing
 * an allocation; DETECTOR_GROW_RESERVE keeps headroom for the rest of the
 * system, which matters because the BLE stack itself runs on this heap. */
#define DETECTOR_INITIAL_DEVICES 32
#define DETECTOR_MAX_DEVICES 256 /* hard ceiling, ~13 KB at 52 bytes/entry */
#define DETECTOR_GROW_RESERVE (12 * 1024)
#define DETECTOR_GROW_RETRY_MS 1000 /* re-try a refused growth at most this often */
/* Retry interval for a scan that failed to start (and for re-arming one that
 * ended on its own). The scan itself is continuous with duplicate filtering
 * OFF, so this is not a periodic scan restart any more. */
#define DETECTOR_REFRESH_MS 10000
/* Minimum spacing between table writes for one address. Duplicate filtering is
 * off so RSSI stays live; without this gate every advertising packet would
 * rewrite the row. 1 s is the resolution the "last seen" column shows. */
/* Minimum spacing between table writes for one address. Duplicate filtering is
 * off so RSSI stays live; without this gate every advertising packet would
 * rewrite the row. 1 s is the resolution the "last seen" column shows. */
#define DETECTOR_UPDATE_MS 1000
/* Bound how long either side waits for the device table. The NimBLE host task
 * must never block on this mutex: with duplicate filtering off it handles every
 * advertising packet, and an unbounded wait there starved the GUI thread, which
 * froze the UI on the first keypress after the screen dimmed. A report that
 * cannot get the table in time is dropped -- the device will advertise again. */
#define DETECTOR_LOCK_WAIT_MS 10
/* No report for this long while the host still believes a discovery is running
 * means the scan is silently dead; revive it. */
#define DETECTOR_STALL_MS 5000
/* Memory budget for bringing up the BLE radio (no-PSRAM board, see
 * ble_spam_hal.c): measured controller + Bluedroid consumption is ~36 KB
 * (free 74 KB -> 37.7 KB at ready, serial capture 2026-07-02) and bring-up
 * allocations accumulate monotonically, so the gate guarantees free >=
 * consumption + a floor. 48 KB = ~36 KB + a 12 KB floor (above btshim's
 * 10 KB "safe to allocate a thread" floor); the detector only scans
 * afterwards -- no RPC session, no pairing. The old 54 KB threshold sat on
 * the post-BLE-session heap floor (every init/deinit cycle leaves ~13 KB of
 * Bluedroid globals behind) and made the detector refuse to start after
 * running BLE Spam -- silently. Failures are now shown on screen with the
 * actual numbers, so this can be re-tuned from hardware reports. */
#define DETECTOR_MIN_HEAP (48 * 1024)
#define DETECTOR_TIMEOUT_MS 2000

typedef struct {
    uint8_t addr[6];
    uint8_t addr_type;
    int8_t rssi;
    uint32_t last_seen;
    uint32_t kinds;
    char name[32];
} DetectorDevice;

typedef enum {
    DetectorLimitNone = 0,
    DetectorLimitHeap, /* growth refused: not enough free internal heap */
    DetectorLimitCeiling, /* growth refused: DETECTOR_MAX_DEVICES reached */
} DetectorLimit;

/* Callback storage has static lifetime: even a late event cannot access a
 * freed app. The device table is serialised by a sleeping mutex because growth
 * allocates; detector_lock only guards the short `accepting` flag. The two
 * locks are never nested: `accepting` is sampled before the table mutex is
 * taken, so there is no lock-order inversion to maintain. The mutex is static
 * so a late callback can never acquire a deleted one. */
static portMUX_TYPE detector_lock = portMUX_INITIALIZER_UNLOCKED;
static StaticSemaphore_t table_mutex_storage;
static SemaphoreHandle_t table_mutex;
static bool table_live;
static DetectorDevice* devices;
static unsigned device_capacity;
static unsigned device_count;
static DetectorLimit limit;
static uint32_t grow_retry;
static bool accepting;
/* Last time any report reached the table, for the stall watchdog in tick(). */
static volatile uint32_t last_report_tick;

/* Host-task-private cache of recently seen addresses. Duplicate filtering is off,
 * so every advertising packet reaches this callback; without this cache each one
 * would take the shared table mutex, and that traffic is what starved the GUI
 * thread (the UI froze on the first keypress after the screen dimmed). Only the
 * NimBLE host task touches this array, so it needs no lock. One slot per
 * address, hashed; a collision merely lets a report through early. */
#define DETECTOR_RECENT_SLOTS 64
#define DETECTOR_RECENT_MASK (DETECTOR_RECENT_SLOTS - 1)
typedef struct {
    uint8_t addr[6];
    uint8_t type;
    uint32_t last_ms;
} DetectorRecent;
static DetectorRecent recent[DETECTOR_RECENT_SLOTS];

/* Stack bring-up hooks: the detector only scans, it registers no GATT
 * services. */
static const FuriBleStackHooks detector_stack_hooks = {0};

typedef struct {
    DetectorDevice selected;
    unsigned count;
    unsigned index;
    DetectorKind filter;
    bool has_selected;
    bool scanning;
    DetectorLimit limit;
    bool error;
    int last_rc; /* NimBLE rc of the last refused scan start, for the header */
} DetectorModel;

typedef struct {
    ViewDispatcher* dispatcher;
    Submenu* menu;
    View* view;
    DetectorKind filter;
    unsigned selected;
    /* Selection is stored as the device's identity, not as a raw index into the
     * table: the table is re-sorted by signal strength on every update, so an
     * index would silently move the cursor to a different device. */
    uint8_t sel_addr[6];
    uint8_t sel_type;
    bool sel_valid;
    int pending_move; /* +1 / -1 applied to the sorted position by update_model */
    bool in_results;
    bool scanning;
    bool ready;
    bool error;
    bool deed_awarded;
    int last_rc;
    bool borrowed;
    uint32_t last_refresh;
    /* Why radio_start refused, shown in a dialog (the serial log is not a
     * practical debugging channel on this device). */
    /* 96: the radio_start refusal snprintf's worst case (GCC assumes 10
     * digits per %u) is 90 bytes; 80 would fail -Werror=format-truncation. */
    char error_reason[96];
} DetectorApp;

/* Make room for one more device. Called with the table mutex held, never the
 * spinlock: the heap query and realloc below are allowed to block. It refuses
 * instead of allocating when free internal heap is already low, and backs off
 * for DETECTOR_GROW_RETRY_MS after a refusal. The callback's dedupe walk stays
 * O(n); only this call is amortised-realloc. */
static bool detector_grow(void) {
    if(device_capacity >= DETECTOR_MAX_DEVICES) {
        limit = DetectorLimitCeiling;
        return false;
    }
    uint32_t now = furi_get_tick();
    if(limit == DetectorLimitHeap && now - grow_retry < DETECTOR_GROW_RETRY_MS) return false;
    grow_retry = now;
    unsigned capacity = device_capacity ? device_capacity * 2 : DETECTOR_INITIAL_DEVICES;
    if(capacity > DETECTOR_MAX_DEVICES) capacity = DETECTOR_MAX_DEVICES;
    size_t need = sizeof(DetectorDevice) * capacity;
    if(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < need + DETECTOR_GROW_RESERVE) {
        limit = DetectorLimitHeap;
        return false;
    }
    DetectorDevice* grown = realloc(devices, need);
    if(!grown) {
        limit = DetectorLimitHeap;
        return false;
    }
    devices = grown;
    device_capacity = capacity;
    limit = DetectorLimitNone;
    return true;
}

static int detector_gap(struct ble_gap_event* event, void* arg) {
    (void)arg;
    if(event->type == BLE_GAP_EVENT_DISC) {
        /* Liveness for the stall watchdog counts raw RF activity: the 5 s
         * timeout restarts the scan when the adapter wedges, and a quiet room
         * (no matching advertisement) is not a stall. */
        last_report_tick = furi_get_tick();
        const struct ble_gap_disc_desc* d = &event->disc;
        DetectorMatch match = {0};
        /* d->data is the adv payload, or the scan-response payload for
         * SCAN_RSP reports (NimBLE reports them as separate events). */
        ble_detector_parse(d->data, d->length_data, &match);
        if(!match.kinds) return 0;

        /* The spinlock only protects the flag. Table access and growth live
         * under the mutex so realloc/heap queries never run with interrupts
         * disabled. */
        portENTER_CRITICAL(&detector_lock);
        const bool accepted = accepting;
        portEXIT_CRITICAL(&detector_lock);
        if(!accepted) return 0;

        esp_bd_addr_t addr;
        ble_compat_addr_from_nimble(addr, &d->addr);

        /* Cheap pre-filter: drop a report for an address already handled within
         * the update window before touching the shared table at all. */
        const uint8_t addr_type = (uint8_t)d->addr.type;
        const uint32_t now_ms = furi_get_tick();
        const uint8_t slot = (uint8_t)((addr[0] ^ addr[1] ^ addr[2] ^ addr[3] ^ addr[4] ^
                                        addr[5] ^ addr_type) &
                                       DETECTOR_RECENT_MASK);
        DetectorRecent* seen = &recent[slot];
        if(seen->type == addr_type && !memcmp(seen->addr, addr, 6) &&
           now_ms - seen->last_ms < DETECTOR_UPDATE_MS) {
            return 0;
        }
        seen->type = addr_type;
        memcpy(seen->addr, addr, 6);
        seen->last_ms = now_ms;

        if(xSemaphoreTake(table_mutex, pdMS_TO_TICKS(DETECTOR_LOCK_WAIT_MS)) != pdTRUE) {
            /* Table busy: drop this report instead of blocking the NimBLE host
             * task. Blocking here starved every other user of the table. */
            return 0;
        }
        if(table_live) {
            unsigned i;
            for(i = 0; i < device_count; ++i) {
                if(devices[i].addr_type == (uint8_t)d->addr.type &&
                   !memcmp(devices[i].addr, addr, 6)) break;
            }
            if(i == device_count) {
                /* New address: make room, or leave the reason for the screen. */
                if(device_count >= device_capacity) detector_grow();
                if(device_count >= device_capacity && device_capacity) {
                    /* Full (ceiling reached or heap refused growth). Phones and
                     * earbuds rotate resolvable private addresses every ~15 min,
                     * so a fixed table fills with stale MACs and from then on
                     * every new device is dropped for the rest of the session.
                     * Reclaim the oldest entry instead, so the list keeps tracking
                     * what is actually around. */
                    unsigned oldest = 0;
                    for(unsigned j = 1; j < device_count; ++j) {
                        if((int32_t)(devices[j].last_seen - devices[oldest].last_seen) < 0) {
                            oldest = j;
                        }
                    }
                    i = oldest;
                    memset(&devices[i], 0, sizeof(devices[i]));
                    memcpy(devices[i].addr, addr, 6);
                    devices[i].addr_type = (uint8_t)d->addr.type;
                } else if(device_count < device_capacity) {
                    DetectorDevice* added = &devices[device_count];
                    memset(added, 0, sizeof(*added));
                    memcpy(added->addr, addr, 6);
                    added->addr_type = (uint8_t)d->addr.type;
                    i = device_count;
                    ++device_count;
                }
            }
            if(i < device_count) {
                DetectorDevice* dev = &devices[i];
                const uint32_t now = furi_get_tick();
                /* Duplicate filtering is off, so this runs for every advertising
                 * packet of every matched device. Bound the write rate per
                 * address instead of the report rate: one write a second is all
                 * the display needs, and a fresh row (last_seen == 0) always
                 * passes. */
                if(now - dev->last_seen >= DETECTOR_UPDATE_MS) {
                    dev->rssi = d->rssi;
                    dev->last_seen = now;
                    dev->kinds |= match.kinds;
                    if(match.name[0]) {
                        memcpy(dev->name, match.name, sizeof(dev->name));
                        dev->name[sizeof(dev->name) - 1] = 0;
                    }
                }
            }
        }
        xSemaphoreGive(table_mutex);
    }
    return 0;
}

static bool radio_release(DetectorApp* app) {
    portENTER_CRITICAL(&detector_lock);
    accepting = false;
    portEXIT_CRITICAL(&detector_lock);
    if(ble_gap_disc_active()) ble_gap_disc_cancel();
    /* Canonical teardown: stop the NimBLE host + controller and wait until the
     * radio is actually idle. The old direct furi_ble_stack_stop() could return
     * with the controller still alive, leaving btshim status Off for the next
     * BLE app to trip over. */
    bool idle = bt_radio_teardown(1000);
    app->ready = false;
    app->scanning = false;
    return idle;
}

static void radio_fail(DetectorApp* app, const char* reason) {
    strncpy(app->error_reason, reason, sizeof(app->error_reason) - 1);
    app->error_reason[sizeof(app->error_reason) - 1] = 0;
}

static bool radio_start(DetectorApp* app) {
    if(bt_is_mem_released()) {
        radio_fail(app, "BLE radio RAM was\nreleased for WiFi.\nReboot to use BLE.");
        return false;
    }
    Bt* bt = furi_record_open(RECORD_BT);
    bt_stop_stack(bt);
    furi_record_close(RECORD_BT);
    app->borrowed = true;
    /* bt_stop_stack() is synchronous; the old fixed furi_delay_ms(100) covered
     * nothing. Bounded poll for the state the busy-check below reads. */
    bt_wait_radio_idle(500);
    if(esp_bt_controller_get_status() != ESP_BT_CONTROLLER_STATUS_IDLE ||
       furi_ble_stack_is_up()) {
        /* It is not ours to tear down or replace. */
        radio_fail(app, "BLE radio busy.\nExit other BLE apps\nand retry.");
        app->borrowed = false;
        return false;
    }
    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if(free_internal < DETECTOR_MIN_HEAP ||
       largest_internal < BT_MIN_LARGEST_INTERNAL) {
        snprintf(
            app->error_reason,
            sizeof(app->error_reason),
            "Not enough RAM:\n%u KB free, %u KB largest\n(need %u/%u KB)",
            (unsigned)(free_internal / 1024),
            (unsigned)(largest_internal / 1024),
            (unsigned)(DETECTOR_MIN_HEAP / 1024),
            (unsigned)(BT_MIN_LARGEST_INTERNAL / 1024));
        return false;
    }
    /* Bring up controller + NimBLE host (replaces the old controller init /
     * bluedroid init chain). The detector registers no GATT services. */
    if(!furi_ble_stack_start(&detector_stack_hooks, NULL)) {
        radio_fail(app, "BLE stack\nstart failed.");
        return false;
    }
    app->ready = true;
    return true;
}

/* On-screen failure reason, in the style of ble_spam_app.c's "Not enough RAM"
 * dialog -- the serial log is unreadable in practice. */
static void show_start_error(DetectorApp* app) {
    DialogsApp* dialogs = furi_record_open(RECORD_DIALOGS);
    DialogMessage* message = dialog_message_alloc();
    dialog_message_set_header(message, "BLE Detector", 64, 8, AlignCenter, AlignTop);
    dialog_message_set_text(message, app->error_reason, 64, 34, AlignCenter, AlignCenter);
    dialog_message_set_buttons(message, NULL, NULL, "OK");
    dialog_message_show(dialogs, message);
    dialog_message_free(message);
    furi_record_close(RECORD_DIALOGS);
}

static bool scan_start(DetectorApp* app) {
    portENTER_CRITICAL(&detector_lock);
    accepting = true;
    portEXIT_CRITICAL(&detector_lock);
    app->scanning = true;
    app->last_refresh = furi_get_tick();
    /* Seed the stall watchdog: otherwise its window is measured from tick 0 and
     * a fresh scan would look stalled on the very next pass. */
    last_report_tick = app->last_refresh;

    /* Ask NimBLE whether a discovery is really running instead of keeping a
     * shadow flag that can go stale. */
    if(ble_gap_disc_active()) return true;

    /* Active scan, 50 ms interval / 30 ms window — same as the old
     * esp_ble_scan_params. Duplicate filtering is OFF and the scan runs
     * continuously: the old scheme filtered duplicates and re-armed every 10 s,
     * which made every RSSI and "last seen" up to 10 s stale (a device walking
     * towards you still read FAR) and concentrated all reports into a burst
     * right after each re-arm. It also cost three blocking HCI commands per
     * re-arm (LE Set Scan Enable x2 + Set Scan Params, 2 s timeout each) on the
     * GUI thread. The update rate is bounded in detector_gap instead, per
     * address, by DETECTOR_UPDATE_MS. */
    struct ble_gap_disc_params params = {
        .itvl = 0x50,
        .window = 0x30,
        .filter_policy = 0,
        .limited = 0,
        .passive = 0,
        .filter_duplicates = 0,
    };
    int rc = ble_gap_disc(BLE_OWN_ADDR_PUBLIC, BLE_HS_FOREVER, &params,
                          detector_gap, NULL);
    /* Transient rejections: the controller is mid-procedure (a peer connected,
     * or discovery was preempted by it). ble_gap_disc_ext_validate() returns
     * these without starting anything, and ble_gap_disc_active() stays false,
     * so tick() re-arms on its next pass. Latching an error here used to leave
     * the app dead until it was re-entered. */
    if(rc == BLE_HS_EBUSY || rc == BLE_HS_EPREEMPTED) return true;
    if(rc != 0 && rc != BLE_HS_EALREADY) {
        portENTER_CRITICAL(&detector_lock);
        accepting = false;
        portEXIT_CRITICAL(&detector_lock);
        app->scanning = false;
        app->last_rc = rc;
        return false;
    }
    app->last_rc = 0;

    /* XP: award the BLE scan deed once per run, on the first scan the radio
     * actually accepts. Awarding on every re-arm would fire once per
     * DETECTOR_REFRESH_MS; the NRF24 jam scene awards on session start the same
     * way. The Bluetooth bucket is capped at 35/day. Kept in the app so a
     * second launch in one boot awards again ("once per run"); a function
     * static made it once per boot. */
    if(!app->deed_awarded) {
        app->deed_awarded = true;
        dolphin_deed(DolphinDeedBleScan);
    }

    return true;
}

static bool scan_stop(DetectorApp* app) {
    if(!app->scanning) return true;
    portENTER_CRITICAL(&detector_lock);
    accepting = false;
    portEXIT_CRITICAL(&detector_lock);
    /* cancel() fully aborts scanning on success and guarantees a new discovery
     * can start immediately. EALREADY means there was nothing to cancel. Both
     * leave no discovery running. A harder rc (EDISABLED, another HCI error)
     * leaves the procedure live, so report the host's real state instead of
     * assuming success: claiming "paused" while the radio still scans made
     * tick() skip its re-arm and every report get dropped by `accepting`. */
    const int rc = ble_gap_disc_cancel();
    app->scanning = ble_gap_disc_active();
    return rc == 0 || rc == BLE_HS_EALREADY;
}

/* The single label a device is shown under: the active filter, or its first
 * matching kind in All Scan. A device carrying several kinds used to produce
 * one row per kind, so the same address was listed several times. */
static bool detector_device_kind(const DetectorDevice* d, DetectorKind filter, DetectorKind* kind) {
    if(filter != DetectorAll) {
        if(!(d->kinds & DETECTOR_BIT(filter))) return false;
        *kind = filter;
        return true;
    }
    for(DetectorKind k = DetectorFlipper; k < DetectorKindCount; ++k) {
        if(d->kinds & DETECTOR_BIT(k)) {
            *kind = k;
            return true;
        }
    }
    return false;
}

/* Sorted view order, rebuilt by update_model on the GUI thread only. The table
 * itself stays in append order; this holds indices into it, nearest first. */
static unsigned view_order[DETECTOR_MAX_DEVICES];

static void update_model(DetectorApp* app) {
    DetectorModel snapshot = {
        .filter = app->filter,
        .scanning = app->scanning,
        .error = app->error,
        .last_rc = app->last_rc,
    };
    unsigned count = 0;
    /* Copy the fields the UI needs under the sleeping table mutex; interrupts
     * stay enabled while walking up to 256 devices. Bounded wait: if the table
     * is momentarily busy the previous model stays on screen rather than the UI
     * thread blocking (which is what made keypresses appear to do nothing). */
    if(xSemaphoreTake(table_mutex, pdMS_TO_TICKS(DETECTOR_LOCK_WAIT_MS * 5)) != pdTRUE) return;
    snapshot.limit = limit;
    for(unsigned i = 0; i < device_count; ++i) {
        DetectorKind kind;
        if(!detector_device_kind(&devices[i], app->filter, &kind)) continue;
        view_order[count++] = i;
    }
    /* Nearest first. The app exists to answer "what is closest right now", and
     * with up to 256 entries reachable only by Up/Down the append order made the
     * nearest device practically unreachable. Insertion sort: at most 256
     * entries, twice a second. */
    for(unsigned a = 1; a < count; ++a) {
        const unsigned key = view_order[a];
        const int8_t key_rssi = devices[key].rssi;
        unsigned b = a;
        while(b > 0 && devices[view_order[b - 1]].rssi < key_rssi) {
            view_order[b] = view_order[b - 1];
            --b;
        }
        view_order[b] = key;
    }
    /* Resolve the selection by address so the cursor stays on the same device
     * while the order changes underneath it. */
    unsigned pos = 0;
    if(app->sel_valid) {
        for(unsigned k = 0; k < count; ++k) {
            const DetectorDevice* d = &devices[view_order[k]];
            if(d->addr_type == app->sel_type && !memcmp(d->addr, app->sel_addr, 6)) {
                pos = k;
                break;
            }
        }
    }
    if(count && app->pending_move) {
        int next = (int)pos + app->pending_move;
        if(next < 0) next += (int)count; /* wrap backwards without negative modulo */
        pos = (unsigned)(next % (int)count);
    }
    app->pending_move = 0;
    if(count) {
        if(pos >= count) pos = 0;
        const DetectorDevice* d = &devices[view_order[pos]];
        DetectorKind kind;
        snapshot.selected = *d;
        snapshot.selected.kinds = detector_device_kind(d, app->filter, &kind) ?
                                      DETECTOR_BIT(kind) :
                                      d->kinds;
        snapshot.has_selected = true;
        app->selected = pos;
        memcpy(app->sel_addr, d->addr, sizeof(app->sel_addr));
        app->sel_type = d->addr_type;
        app->sel_valid = true;
    } else {
        app->selected = 0;
        app->sel_valid = false;
    }
    xSemaphoreGive(table_mutex);
    snapshot.count = count;
    snapshot.index = app->selected;
    with_view_model(app->view, DetectorModel * model, { *model = snapshot; }, true);
}

static void draw(Canvas* canvas, void* context) {
    DetectorModel* m = context;
    char line[64];
    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    /* The serial log is unreadable on this board, so a refused scan start
     * names its NimBLE rc here instead of only showing "ERR". */
    if(m->error) {
        snprintf(line, sizeof(line), "FOUND: %u ERR%d", m->count, m->last_rc);
    } else {
        snprintf(line, sizeof(line), "FOUND: %u", m->count);
    }
    canvas_draw_str(canvas, 1, 9, line);
    if(m->limit) {
        /* Say that the count is capped instead of freezing silently. */
        canvas_set_font(canvas, FontSecondary);
        snprintf(
            line,
            sizeof(line),
            "limit:%s",
            m->limit == DetectorLimitHeap ? "heap" : "max");
        canvas_draw_str(canvas, 76, 9, line);
    }
    canvas_set_font(canvas, FontSecondary);
    const char* label = detector_labels[m->filter];
    if(m->has_selected && m->filter == DetectorAll) {
        for(DetectorKind k = DetectorFlipper; k < DetectorKindCount; ++k)
            if(m->selected.kinds & DETECTOR_BIT(k)) { label = detector_labels[k]; break; }
    }
    canvas_draw_str(canvas, 1, 19, label);
    if(m->has_selected) {
        DetectorDevice* d = &m->selected;
        const char* distance = d->rssi >= -45 ? "VERY CLOSE" : d->rssi >= -60 ? "NEAR" :
                               d->rssi >= -75 ? "NEARBY" : "FAR";
        snprintf(line, sizeof(line), "%u/%u %s", m->index + 1, m->count, distance);
        canvas_draw_str(canvas, 1, 29, line);
        snprintf(line, sizeof(line), "%02X:%02X:%02X:%02X:%02X:%02X",
                 d->addr[0], d->addr[1], d->addr[2], d->addr[3], d->addr[4], d->addr[5]);
        canvas_draw_str(canvas, 1, 40, line);
        snprintf(line, sizeof(line), "%d dBm  %lus ago", d->rssi,
                 (unsigned long)((furi_get_tick() - d->last_seen) / 1000));
        canvas_draw_str(canvas, 1, 50, line);
        if(d->name[0]) canvas_draw_str(canvas, 1, 60, d->name);
    } else {
        canvas_draw_str(canvas, 1, 35, m->error ? "Recovering, OK to retry" :
                        m->scanning ? "Scanning..." : "Paused");
        canvas_draw_str(canvas, 1, 52, "OK pause/resume");
    }
}

static bool input(InputEvent* event, void* context) {
    DetectorApp* app = context;
    if((event->type == InputTypeShort || event->type == InputTypeRepeat) &&
       (event->key == InputKeyUp || event->key == InputKeyDown || event->key == InputKeyOk)) {
        view_dispatcher_send_custom_event(app->dispatcher, event->key);
        return true;
    }
    return false;
}

static void menu_select(void* context, uint32_t index) {
    DetectorApp* app = context;
    app->filter = index;
    app->selected = 0;
    app->sel_valid = false;
    app->pending_move = 0;
    /* Re-selecting a filter retries after a failure (e.g. the periodic scan
     * re-arm below failing): otherwise an error would need an app restart. */
    app->error = false;
    app->in_results = true;
    view_dispatcher_switch_to_view(app->dispatcher, 1);
    if(!app->ready && !app->error && !radio_start(app)) {
        app->error = true;
        show_start_error(app);
    }
    if(app->ready && !app->error && !scan_start(app)) app->error = true;
    update_model(app);
}

static bool back(void* context) {
    DetectorApp* app = context;
    if(!app->in_results) return false;
    if(!scan_stop(app)) app->error = true;
    app->in_results = false;
    view_dispatcher_switch_to_view(app->dispatcher, 0);
    return true;
}

static bool custom(void* context, uint32_t event) {
    DetectorApp* app = context;
    if(event == InputKeyOk && app->error) {
        /* OK forces an immediate retry instead of waiting for the refresh tick,
         * and brings the radio back up if that is what failed, so a transient
         * problem never needs an app restart. */
        app->error = false;
        if(!app->ready && !radio_start(app)) {
            app->error = true;
            show_start_error(app);
        }
        if(app->ready && !scan_start(app)) app->error = true;
    } else if(event == InputKeyOk) {
        if(app->scanning) {
            if(!scan_stop(app)) app->error = true;
        } else if(app->ready && !scan_start(app)) app->error = true;
    } else if(event == InputKeyUp || event == InputKeyDown) {
        /* A move is relative to the sorted view, so it is applied inside
         * update_model where that order is known. */
        app->pending_move = (event == InputKeyUp) ? -1 : 1;
    }
    update_model(app);
    return true;
}

static void tick(void* context) {
    DetectorApp* app = context;
    if(!app->in_results) return;
    if(app->scanning && !ble_gap_disc_active()) {
        /* Discovery ended on its own (duration or preemption); start it again. */
        if(!scan_start(app)) app->error = true;
    } else if(
        app->scanning && ble_gap_disc_active() &&
        furi_get_tick() - last_report_tick > DETECTOR_STALL_MS) {
        /* The host still thinks a discovery is running but nothing has arrived
         * for a while: revive it. This is what a scan that silently stopped (for
         * example after the device idled) looks like on screen -- a list that
         * never updates again. */
        scan_stop(app);
        if(!scan_start(app)) app->error = true;
        last_report_tick = furi_get_tick();
    } else if(!app->scanning && app->ready && app->error &&
              furi_get_tick() - app->last_refresh >= DETECTOR_REFRESH_MS) {
        /* A start failed hard (heap, HCI, preemption) and the old code left the
         * app frozen on "ERR" until it was re-entered. Retry at the refresh
         * interval so a transient failure heals itself; a persistent one keeps
         * its rc on screen. A user pause is not an error, so it is not retried. */
        app->last_refresh = furi_get_tick();
        if(scan_start(app)) app->error = false;
    }
    update_model(app);
}

int32_t ble_detector_app(void* args) {
    UNUSED(args);
    DetectorApp* app = calloc(1, sizeof(*app));
    if(!app) return -1;
    if(!table_mutex) {
        table_mutex = xSemaphoreCreateMutexStatic(&table_mutex_storage);
        if(!table_mutex) {
            free(app);
            return -1;
        }
    }
    portENTER_CRITICAL(&detector_lock);
    accepting = false;
    portEXIT_CRITICAL(&detector_lock);

    xSemaphoreTake(table_mutex, portMAX_DELAY);
    device_count = 0;
    limit = DetectorLimitNone;
    /* Drop the previous session's recent-report cache so its one-second window
     * cannot suppress the first reports of this run. */
    memset(recent, 0, sizeof(recent));
    /* One initial allocation up front so the first scan report never has to
     * allocate; the table then grows from the callback. */
    devices = calloc(DETECTOR_INITIAL_DEVICES, sizeof(DetectorDevice));
    device_capacity = devices ? DETECTOR_INITIAL_DEVICES : 0;
    grow_retry = furi_get_tick() - DETECTOR_GROW_RETRY_MS;
    table_live = true;
    xSemaphoreGive(table_mutex);
    Gui* gui = furi_record_open(RECORD_GUI);
    app->dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->dispatcher, custom);
    view_dispatcher_set_navigation_event_callback(app->dispatcher, back);
    view_dispatcher_set_tick_event_callback(app->dispatcher, tick, 500);
    view_dispatcher_attach_to_gui(app->dispatcher, gui, ViewDispatcherTypeFullscreen);
    app->menu = submenu_alloc();
    for(DetectorKind k = DetectorAll; k < DetectorKindCount; ++k)
        submenu_add_item(app->menu, detector_labels[k], k, menu_select, app);
    view_dispatcher_add_view(app->dispatcher, 0, submenu_get_view(app->menu));
    app->view = view_alloc();
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(DetectorModel));
    view_set_context(app->view, app);
    view_set_draw_callback(app->view, draw);
    view_set_input_callback(app->view, input);
    view_dispatcher_add_view(app->dispatcher, 1, app->view);
    view_dispatcher_switch_to_view(app->dispatcher, 0);
    view_dispatcher_run(app->dispatcher);
    scan_stop(app);
    if(app->ready) radio_release(app);
    bool borrowed = app->borrowed;
    view_dispatcher_remove_view(app->dispatcher, 0);
    view_dispatcher_remove_view(app->dispatcher, 1);
    submenu_free(app->menu);
    view_free(app->view);
    view_dispatcher_free(app->dispatcher);
    furi_record_close(RECORD_GUI);
    xSemaphoreTake(table_mutex, portMAX_DELAY);
    table_live = false;
    free(devices);
    devices = NULL;
    device_count = 0;
    device_capacity = 0;
    xSemaphoreGive(table_mutex);
    free(app);
    if(borrowed) {
        Bt* bt = furi_record_open(RECORD_BT);
        bt_start_stack(bt);
        furi_record_close(RECORD_BT);
    }
    return 0;
}
