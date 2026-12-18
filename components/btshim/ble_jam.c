#include "ble_jam.h"

#include <string.h>

#include <esp_bt.h>
#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_log.h>

#include <host/ble_gap.h>
#include <host/ble_hs.h>
#include <host/ble_hs_id.h>

#include <furi.h>
#include <furi_hal_random.h>

#include "ble_stack.h"
#include "btshim.h"

#define TAG "BleJam"

/* One bounded advertising payload: flags AD + manufacturer specific AD. NimBLE
 * validates every element length in ble_gap_adv_set_data(), so the layout is
 * written once and only the payload bytes are rotated in place. */
static uint8_t s_payload[BLE_JAM_PAYLOAD_LEN];

/* Engine thread: 3 KB is enough for the advertising loop plus the NimBLE calls
 * it marshals (the heavy lifting happens on the NimBLE host task). */
#define BLE_JAM_THREAD_STACK 3072

/* Non-connectable undirected advertising with an explicit discoverable flag in
 * the payload; the engine never wants a peer. */
static const FuriBleStackHooks s_hooks = {0};

typedef struct {
    FuriMutex* lock;
    BleJamConfig cfg; /* guarded by lock */
    volatile uint32_t generation; /* bumped on every config change */
    volatile bool stop;
    volatile uint8_t status;
    volatile uint8_t error;
    volatile uint8_t channel_map;
    volatile uint16_t interval_ms;
    volatile int8_t tx_power_dbm;
    volatile uint32_t instances;
    volatile size_t free_internal;
} BleJamRuntime;

static BleJamRuntime s_rt;
static FuriThread* s_thread;

/* esp_power_level_t is an index, not dBm: N12, N9, N6, N3, 0, P3, P6, P9. */
static int8_t jam_level_to_dbm(esp_power_level_t level) {
    static const int8_t dbm[] = {-12, -9, -6, -3, 0, 3, 6, 9};
    const int index = (int)level;
    return (index >= 0 && index <= (int)ESP_PWR_LVL_P9) ? dbm[index] : 0;
}

/* The S3 header tops out at ESP_PWR_LVL_P9 (+9 dBm); parts that expose P20/P21
 * (C5/C6) get their own ceiling. This is the maximum the radio accepts, not a
 * value chosen to look good. */
#if defined(ESP_PWR_LVL_P21)
#define BLE_JAM_TX_LEVEL ESP_PWR_LVL_P21
#elif defined(ESP_PWR_LVL_P20)
#define BLE_JAM_TX_LEVEL ESP_PWR_LVL_P20
#else
#define BLE_JAM_TX_LEVEL ESP_PWR_LVL_P9
#endif

static void jam_apply_tx_power(void) {
    esp_err_t err = esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_ADV, BLE_JAM_TX_LEVEL);
    if(err != ESP_OK) {
        ESP_LOGW(TAG, "adv tx power refused: %s", esp_err_to_name(err));
    }
    esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_DEFAULT, BLE_JAM_TX_LEVEL);
    s_rt.tx_power_dbm = jam_level_to_dbm(esp_ble_tx_power_get(ESP_BLE_PWR_TYPE_ADV));
    ESP_LOGI(TAG, "adv tx power %d dBm", s_rt.tx_power_dbm);
}

/* Rotating payload. The first bytes are a fixed, well-formed AD header; the
 * manufacturer data behind it is re-randomised so a scanner cannot cache the
 * advertisement by its content. One static buffer, no allocation. */
static void jam_rotate_payload(void) {
    s_payload[0] = 0x02; /* AD: flags */
    s_payload[1] = 0x01;
    s_payload[2] = 0x06; /* LE General Discoverable, BR/EDR not supported */
    s_payload[3] = 0xFF; /* AD: manufacturer specific data */
    s_payload[4] = (uint8_t)(BLE_JAM_PAYLOAD_LEN - 4); /* len-1 = type + data */
    furi_hal_random_fill_buf(&s_payload[5], BLE_JAM_PAYLOAD_LEN - 5);
}

/* Random static address (top two bits of the MSB set), so each advertising
 * instance resolves to a different peer. Must not run while advertising; every
 * caller stops the instance first. */
static void jam_random_address(void) {
    uint8_t addr[6];
    furi_hal_random_fill_buf(addr, sizeof(addr));
    addr[5] = (uint8_t)((addr[5] & 0x3F) | 0xC0);
    if(ble_hs_id_set_rnd(addr) != 0) {
        ESP_LOGW(TAG, "ble_hs_id_set_rnd failed");
        s_rt.error = BLE_JAM_ERR_ADV;
    }
}

static uint16_t jam_interval_units(uint16_t interval_ms) {
    switch(interval_ms) {
    case BLE_JAM_INTERVAL_SLOW_MS:
        return 0xA0; /* 100 ms, the spec floor for non-connectable undirected */
    case BLE_JAM_INTERVAL_NORMAL_MS:
        return 0x40; /* 40 ms */
    default:
        return 0x20; /* 20 ms, the fastest this controller accepts */
    }
}

static void jam_adv_stop(void) {
    if(ble_gap_adv_active()) {
        ble_gap_adv_stop();
    }
}

static int jam_gap_event(struct ble_gap_event* event, void* arg) {
    (void)arg;
    switch(event->type) {
    case BLE_GAP_EVENT_CONNECT:
        /* conn_mode is NON, so a peer cannot attach; if one does anyway it
         * holds the single connection slot and every later adv_start fails
         * with BLE_HS_ENOMEM. Drop it immediately. */
        if(event->connect.status == 0) {
            ble_gap_terminate(event->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        break;
    default:
        break;
    }
    return 0;
}

/* Start one advertising instance. Returns 0 or the NimBLE status; *interval_ms
 * receives the interval the controller actually took (the fast interval may be
 * refused, in which case the spec floor is retried). */
static int jam_adv_start(uint16_t interval_ms, uint8_t channel_map, uint16_t* accepted_ms) {
    const uint16_t units = jam_interval_units(interval_ms);
    struct ble_gap_adv_params params = {
        .conn_mode = BLE_GAP_CONN_MODE_NON, /* ADV_NONCONN_IND */
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
        .itvl_min = units,
        .itvl_max = units,
        .channel_map = channel_map,
        .filter_policy = BLE_HCI_CONN_FILT_NO_WL,
    };
    int rc = ble_gap_adv_start(
        BLE_OWN_ADDR_RANDOM, NULL, BLE_HS_FOREVER, &params, jam_gap_event, NULL);
    if(rc == 0) {
        *accepted_ms = (uint16_t)((units * 625) / 1000);
        return 0;
    }
    if(units < 0xA0) {
        /* The controller refuses sub-100 ms for non-connectable advertising.
         * Retry at the spec floor and report what was actually taken. */
        params.itvl_min = 0xA0;
        params.itvl_max = 0xA0;
        rc = ble_gap_adv_start(
            BLE_OWN_ADDR_RANDOM, NULL, BLE_HS_FOREVER, &params, jam_gap_event, NULL);
        if(rc == 0) {
            *accepted_ms = BLE_JAM_INTERVAL_SLOW_MS;
            ESP_LOGW(TAG, "fast interval refused, using 100 ms");
            return 0;
        }
    }
    return rc;
}

static BleJamConfig jam_config_snapshot(void) {
    BleJamConfig cfg;
    furi_mutex_acquire(s_rt.lock, FuriWaitForever);
    cfg = s_rt.cfg;
    furi_mutex_release(s_rt.lock);
    return cfg;
}

static void jam_set_status(uint8_t status) {
    furi_mutex_acquire(s_rt.lock, FuriWaitForever);
    s_rt.status = status;
    furi_mutex_release(s_rt.lock);
}

/* One advertising instance: stop (the controller refuses LE Set Advertising
 * Data and LE Set Random Address while advertising is enabled), new address,
 * new payload, start. This is the unit of churn for FLOOD and ALLBAND. */
static bool jam_churn_instance(uint16_t interval_ms, uint8_t channel_map) {
    jam_adv_stop();
    jam_random_address();
    jam_rotate_payload();
    if(ble_gap_adv_set_data(s_payload, sizeof(s_payload)) != 0) {
        s_rt.error = BLE_JAM_ERR_ADV;
        return false;
    }
    uint16_t accepted_ms = 0;
    const int rc = jam_adv_start(interval_ms, channel_map, &accepted_ms);
    if(rc != 0) {
        ESP_LOGW(TAG, "adv start refused: %d", rc);
        s_rt.error = BLE_JAM_ERR_ADV;
        return false;
    }
    s_rt.interval_ms = accepted_ms;
    s_rt.channel_map = channel_map;
    s_rt.instances++;
    s_rt.error = BLE_JAM_ERR_NONE;
    return true;
}

static void jam_cw_apply(uint16_t interval_ms) {
    jam_adv_stop();
    jam_rotate_payload();
    if(ble_gap_adv_set_data(s_payload, sizeof(s_payload)) != 0) {
        s_rt.error = BLE_JAM_ERR_ADV;
        return;
    }
    uint16_t accepted_ms = 0;
    const int rc = jam_adv_start(interval_ms, BLE_GAP_ADV_DFLT_CHANNEL_MAP, &accepted_ms);
    if(rc != 0) {
        ESP_LOGW(TAG, "adv start refused: %d", rc);
        s_rt.error = BLE_JAM_ERR_ADV;
        return;
    }
    s_rt.interval_ms = accepted_ms;
    s_rt.channel_map = BLE_GAP_ADV_DFLT_CHANNEL_MAP;
    s_rt.instances++;
    s_rt.error = BLE_JAM_ERR_NONE;
}

static int32_t jam_thread(void* context) {
    (void)context;
    s_rt.error = BLE_JAM_ERR_NONE;

    if(!bt_app_radio_acquire(BLE_JAM_MIN_FREE_INTERNAL)) {
        s_rt.error = bt_is_mem_released() ? BLE_JAM_ERR_MEM_RELEASED : BLE_JAM_ERR_NO_RAM;
        jam_set_status(BleJamStatusError);
        return 0;
    }
    if(s_rt.stop) {
        /* stop() landed while the radio hand-over was running: give it back
         * without ever bringing the host up. */
        bt_app_radio_release();
        jam_set_status(BleJamStatusIdle);
        return 0;
    }
    if(!furi_ble_stack_start(&s_hooks, NULL)) {
        if(bt_is_mem_released()) {
            s_rt.error = BLE_JAM_ERR_MEM_RELEASED;
        } else {
            s_rt.error = (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) <
                          BLE_JAM_MIN_FREE_INTERNAL) ?
                             BLE_JAM_ERR_NO_RAM :
                             BLE_JAM_ERR_STACK;
        }
        bt_app_radio_release();
        jam_set_status(BleJamStatusError);
        return 0;
    }
    if(s_rt.stop) {
        jam_adv_stop();
        bt_app_radio_release();
        jam_set_status(BleJamStatusIdle);
        return 0;
    }

    jam_apply_tx_power();
    /* One random static address before the first advertising instance: a
     * non-connectable start with BLE_OWN_ADDR_RANDOM needs a valid local
     * address, and the controller has none until one is set. */
    jam_random_address();
    s_rt.free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    ESP_LOGI(TAG, "stack up, %u B free internal", (unsigned)s_rt.free_internal);

    uint32_t applied_generation = s_rt.generation - 1; /* force the first apply */
    uint32_t churn = 0;
    s_rt.status = BleJamStatusRunning;

    while(!s_rt.stop) {
        const BleJamConfig cfg = jam_config_snapshot();
        const uint16_t interval_ms = (cfg.interval_ms == BLE_JAM_INTERVAL_NORMAL_MS) ?
                                         BLE_JAM_INTERVAL_NORMAL_MS :
                                         (cfg.interval_ms == BLE_JAM_INTERVAL_SLOW_MS) ?
                                             BLE_JAM_INTERVAL_SLOW_MS :
                                             BLE_JAM_INTERVAL_FAST_MS;
        const bool reapply = (s_rt.generation != applied_generation);
        applied_generation = s_rt.generation;

        switch(cfg.strategy) {
        case BleJamStrategyCw:
            /* Start once and never stop: the controller repeats the PDU on its
             * own, so the host stays out of the packet path entirely. */
            if(reapply || !ble_gap_adv_active()) {
                jam_cw_apply(interval_ms);
            }
            furi_delay_ms(10); /* keep the loop responsive to stop+config */
            break;

        case BleJamStrategyFlood:
            /* Full-speed start/stop churn: every restart re-arms the
             * controller's schedule and changes the address and payload. */
            if(!jam_churn_instance(interval_ms, BLE_GAP_ADV_DFLT_CHANNEL_MAP)) {
                furi_delay_ms(5);
            }
            if((++churn & 0x3F) == 0) {
                furi_delay_ms(1); /* let IDLE and the GUI breathe */
            }
            break;

        case BleJamStrategyAllBand:
        default: {
            /* One channel per instance instead of all three: the whole
             * interval's energy lands on 37, then 38, then 39. */
            static const uint8_t maps[] = {0x01, 0x02, 0x04};
            const uint8_t map = maps[churn % (sizeof(maps))];
            if(!jam_churn_instance(interval_ms, map)) {
                furi_delay_ms(5);
            }
            if((++churn & 0x1F) == 0) {
                furi_delay_ms(1);
            }
            break;
        }
        }
    }

    /* Clean stop: no instance left on the air, then the radio goes back to the
     * BT service. */
    jam_adv_stop();
    bt_app_radio_release();
    s_rt.channel_map = 0;
    s_rt.interval_ms = 0;
    jam_set_status(BleJamStatusIdle);
    return 0;
}

void ble_jam_init(void) {
    if(s_rt.lock) {
        return;
    }
    s_rt.lock = furi_mutex_alloc(FuriMutexTypeNormal);
    s_rt.cfg.strategy = BleJamStrategyCw;
    s_rt.cfg.interval_ms = BLE_JAM_INTERVAL_FAST_MS;
    s_rt.status = BleJamStatusIdle;
}

bool ble_jam_start(const BleJamConfig* cfg) {
    ble_jam_init();
    if(s_thread) {
        if(cfg) ble_jam_set_config(cfg);
        return true;
    }

    if(cfg) {
        ble_jam_set_config(cfg);
    }

    s_rt.stop = false;
    s_rt.error = BLE_JAM_ERR_NONE;
    s_rt.instances = 0;
    s_rt.channel_map = 0;
    s_rt.interval_ms = 0;
    s_rt.tx_power_dbm = 0;
    s_rt.status = BleJamStatusStarting;

    s_thread = furi_thread_alloc_ex("BleJam", BLE_JAM_THREAD_STACK, jam_thread, NULL);
    if(!s_thread) {
        s_rt.error = BLE_JAM_ERR_THREAD;
        s_rt.status = BleJamStatusError;
        return false;
    }
    furi_thread_start(s_thread);
    return true;
}

void ble_jam_stop(void) {
    if(s_thread) {
        s_rt.stop = true;
        furi_thread_join(s_thread);
        furi_thread_free(s_thread);
        s_thread = NULL;
    }
    s_rt.status = BleJamStatusIdle;
}

bool ble_jam_is_running(void) {
    return s_thread && (s_rt.status == BleJamStatusRunning ||
                        s_rt.status == BleJamStatusStarting);
}

void ble_jam_set_config(const BleJamConfig* cfg) {
    if(!cfg) {
        return;
    }
    ble_jam_init();
    uint8_t strategy = cfg->strategy;
    if(strategy >= BleJamStrategyCount) {
        strategy = BleJamStrategyCw;
    }
    uint16_t interval_ms = cfg->interval_ms;
    if(interval_ms != BLE_JAM_INTERVAL_FAST_MS && interval_ms != BLE_JAM_INTERVAL_NORMAL_MS &&
       interval_ms != BLE_JAM_INTERVAL_SLOW_MS) {
        interval_ms = BLE_JAM_INTERVAL_FAST_MS;
    }

    furi_mutex_acquire(s_rt.lock, FuriWaitForever);
    s_rt.cfg.strategy = strategy;
    s_rt.cfg.interval_ms = interval_ms;
    s_rt.generation++;
    furi_mutex_release(s_rt.lock);
}

BleJamState ble_jam_get_state(void) {
    BleJamState state = {0};
    if(!s_rt.lock) {
        return state;
    }
    furi_mutex_acquire(s_rt.lock, FuriWaitForever);
    state.status = s_rt.status;
    state.strategy = s_rt.cfg.strategy;
    state.error = s_rt.error;
    state.channel_map = s_rt.channel_map;
    state.interval_ms = s_rt.interval_ms;
    state.tx_power_dbm = s_rt.tx_power_dbm;
    state.instances = s_rt.instances;
    state.free_internal = s_rt.free_internal;
    furi_mutex_release(s_rt.lock);
    return state;
}

const char* ble_jam_strategy_label(uint8_t strategy) {
    switch(strategy) {
    case BleJamStrategyFlood:
        return "FLOOD";
    case BleJamStrategyAllBand:
        return "ALL";
    default:
        return "CW";
    }
}

const char* ble_jam_error_label(uint8_t error) {
    switch(error) {
    case BLE_JAM_ERR_NO_RAM:
        return "NO RAM";
    case BLE_JAM_ERR_MEM_RELEASED:
        return "BT RAM TAKEN";
    case BLE_JAM_ERR_STACK:
        return "STACK";
    case BLE_JAM_ERR_ADV:
        return "ADV REFUSED";
    case BLE_JAM_ERR_THREAD:
        return "THREAD";
    default:
        return "";
    }
}
