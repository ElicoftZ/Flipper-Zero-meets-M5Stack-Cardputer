#ifndef FW_CFG_unit_tests

#include "nfc.h"

#include <furi_hal_nfc.h>
#include <furi/furi.h>

#define TAG "Nfc"

#define NFC_MAX_BUFFER_SIZE (256)

#define NFC_FELICA_LISTENER_RESPONSE_TIME_A_FC (512 * 64)
#define NFC_FELICA_LISTENER_RESPONSE_TIME_B_FC (256 * 64)

typedef enum {
    NfcStateIdle,
    NfcStateRunning,
} NfcState;

typedef enum {
    NfcPollerStateStart,
    NfcPollerStateReady,
    NfcPollerStateReset,
    NfcPollerStateStop,

    NfcPollerStateNum,
} NfcPollerState;

typedef enum {
    NfcCommStateIdle,
    NfcCommStateWaitBlockTxTimer,
    NfcCommStateReadyTx,
    NfcCommStateWaitTxEnd,
    NfcCommStateWaitRxStart,
    NfcCommStateWaitRxEnd,
    NfcCommStateFailed,
} NfcCommState;

typedef enum {
    NfcConfigurationStateIdle,
    NfcConfigurationStateDone,
} NfcConfigurationState;

struct Nfc {
    NfcState state;
    NfcPollerState poller_state;
    NfcCommState comm_state;
    NfcConfigurationState config_state;
    NfcMode mode;
    bool hal_acquired;
    /* Set by nfc_stop()/nfc_free(). Poller handlers can block for up to a
     * transaction timeout, so the worker checks this flag between handler
     * invocations instead of relying on the state field alone. */
    volatile bool stop_requested;
    volatile bool start_pending;

    uint32_t fdt_listen_fc;
    uint32_t mask_rx_time_fc;
    uint32_t fdt_poll_fc;
    uint32_t fdt_poll_poll_us;
    uint32_t guard_time_us;
    NfcEventCallback callback;
    void* context;

    uint8_t tx_buffer[NFC_MAX_BUFFER_SIZE];
    size_t tx_bits;
    uint8_t rx_buffer[NFC_MAX_BUFFER_SIZE];
    size_t rx_bits;

    FuriThread* worker_thread;
};

typedef bool (*NfcWorkerPollerStateHandler)(Nfc* instance);

static const FuriHalNfcTech nfc_tech_table[NfcModeNum][NfcTechNum] = {
    [NfcModePoller] =
        {
            [NfcTechIso14443a] = FuriHalNfcTechIso14443a,
            [NfcTechIso14443b] = FuriHalNfcTechIso14443b,
            [NfcTechIso15693] = FuriHalNfcTechIso15693,
            [NfcTechFelica] = FuriHalNfcTechFelica,
        },
    [NfcModeListener] =
        {
            [NfcTechIso14443a] = FuriHalNfcTechIso14443a,
            [NfcTechIso14443b] = FuriHalNfcTechInvalid,
            [NfcTechIso15693] = FuriHalNfcTechIso15693,
            [NfcTechFelica] = FuriHalNfcTechFelica,
        },
};

static NfcError nfc_process_hal_error(FuriHalNfcError error) {
    NfcError ret = NfcErrorNone;

    switch(error) {
    case FuriHalNfcErrorNone:
        ret = NfcErrorNone;
        break;
    case FuriHalNfcErrorIncompleteFrame:
        ret = NfcErrorIncompleteFrame;
        break;
    case FuriHalNfcErrorDataFormat:
        ret = NfcErrorDataFormat;
        break;
    case FuriHalNfcErrorCommunicationTimeout:
        ret = NfcErrorTimeout;
        break;
    case FuriHalNfcErrorCommunication:
    case FuriHalNfcErrorBusy:
    case FuriHalNfcErrorOscillator:
    case FuriHalNfcErrorBufferOverflow:
        /* The front-end, not the card: keep it separate so a dead or NACKing
         * unit is not reported as "no tag on the coil". */
        ret = NfcErrorCommunication;
        break;

    default:
        ret = NfcErrorInternal;
    }

    return ret;
}

static int32_t nfc_worker_listener(void* context) {
    furi_assert(context);

    Nfc* instance = context;
    furi_assert(instance->callback);
    furi_assert(instance->config_state == NfcConfigurationStateDone);

    instance->state = NfcStateRunning;

    furi_hal_nfc_event_start();

    /* nfc_start() resets the flag, but abort/stop may have raced the thread
     * start; never enter an infinite event wait after a stop request. */
    if(instance->stop_requested) {
        instance->config_state = NfcConfigurationStateIdle;
        return 0;
    }

    NfcEventData event_data = {};
    event_data.buffer = bit_buffer_alloc(NFC_MAX_BUFFER_SIZE);
    NfcEvent nfc_event = {.data = event_data};
    NfcCommand command = NfcCommandContinue;

    while(true) {
        FuriHalNfcEvent event = furi_hal_nfc_listener_wait_event(FURI_HAL_NFC_EVENT_WAIT_FOREVER);
        if(event & FuriHalNfcEventAbortRequest) {
            nfc_event.type = NfcEventTypeUserAbort;
            instance->callback(nfc_event, instance->context);
            break;
        }
        if(event & FuriHalNfcEventFieldOn) {
            nfc_event.type = NfcEventTypeFieldOn;
            instance->callback(nfc_event, instance->context);
        }
        if(event & FuriHalNfcEventFieldOff) {
            nfc_event.type = NfcEventTypeFieldOff;
            instance->callback(nfc_event, instance->context);
            furi_hal_nfc_listener_idle();
        }
        if(event & FuriHalNfcEventListenerActive) {
            nfc_event.type = NfcEventTypeListenerActivated;
            instance->callback(nfc_event, instance->context);
        }
        if(event & FuriHalNfcEventRxEnd) {
            furi_hal_nfc_timer_block_tx_start(instance->fdt_listen_fc);

            nfc_event.type = NfcEventTypeRxEnd;
            furi_hal_nfc_listener_rx(
                instance->rx_buffer, sizeof(instance->rx_buffer), &instance->rx_bits);
            bit_buffer_copy_bits(event_data.buffer, instance->rx_buffer, instance->rx_bits);
            command = instance->callback(nfc_event, instance->context);
            if(command == NfcCommandStop) {
                break;
            } else if(command == NfcCommandReset) {
                furi_hal_nfc_listener_enable_rx();
            } else if(command == NfcCommandSleep) {
                furi_hal_nfc_listener_idle();
            }
        }
    }

    furi_hal_nfc_reset_mode();
    instance->config_state = NfcConfigurationStateIdle;

    bit_buffer_free(event_data.buffer);
    furi_hal_nfc_low_power_mode_start();
    return 0;
}

/* Bounded wait for the FDT (block-TX) guard timer. These loops used to wait
 * FOREVER for the timer flag; any lost flag parked the poller for good. 200 ms
 * is far above the longest real FDT delay, so a genuine expiry is always seen. */
#define NFC_BLOCK_TX_WAIT_TIMEOUT_MS (200u)

static void nfc_poller_wait_block_tx_expired(void) {
    uint32_t deadline = furi_get_tick() + NFC_BLOCK_TX_WAIT_TIMEOUT_MS;
    while(furi_hal_nfc_timer_block_tx_is_running()) {
        FuriHalNfcEvent event =
            furi_hal_nfc_poller_wait_event(NFC_BLOCK_TX_WAIT_TIMEOUT_MS);
        if(event & FuriHalNfcEventTimerBlockTxExpired) return;
        if(event == FuriHalNfcEventTimeout && (int32_t)(furi_get_tick() - deadline) >= 0) {
            FURI_LOG_W(TAG, "Block TX timer wait timed out");
            furi_hal_nfc_timer_block_tx_stop();
            return;
        }
    }
}

bool nfc_worker_poller_start_handler(Nfc* instance) {
    /* Field-on is the step that makes any poll possible, and its result used to
     * be dropped: a front-end that NACKs the field command then spends the
     * whole sweep on frames that never leave the antenna. One retry covers a
     * transient NACK; after that the sweep proceeds and each frame fails fast
     * instead of the poller retrying the field forever. */
    FuriHalNfcError field_error = furi_hal_nfc_poller_field_on();
    if(field_error != FuriHalNfcErrorNone) {
        FURI_LOG_W(TAG, "Field on failed (%d), retrying", (int)field_error);
        field_error = furi_hal_nfc_poller_field_on();
        if(field_error != FuriHalNfcErrorNone) {
            FURI_LOG_E(TAG, "Field on failed (%d), no poll possible", (int)field_error);
        }
    }
    if(instance->guard_time_us) {
        furi_hal_nfc_timer_block_tx_start_us(instance->guard_time_us);
        /* Bounded: do not furi_assert on the flag - a stale or missed timer
         * flag must not crash or park the worker; the guard time only spaces
         * out the first REQA. */
        nfc_poller_wait_block_tx_expired();
    }
    instance->poller_state = NfcPollerStateReady;

    return false;
}

bool nfc_worker_poller_ready_handler(Nfc* instance) {
    NfcCommand command = NfcCommandContinue;

    NfcEvent event = {.type = NfcEventTypePollerReady};
    command = instance->callback(event, instance->context);
    instance->start_pending = false;
    if(command == NfcCommandReset) {
        instance->poller_state = NfcPollerStateReset;
    } else if(command == NfcCommandStop) {
        instance->poller_state = NfcPollerStateStop;
    }

    return false;
}

bool nfc_worker_poller_reset_handler(Nfc* instance) {
    furi_hal_nfc_low_power_mode_start();
    furi_delay_ms(100);
    furi_hal_nfc_low_power_mode_stop();
    instance->poller_state = NfcPollerStateStart;

    return false;
}

bool nfc_worker_poller_stop_handler(Nfc* instance) {
    furi_hal_nfc_reset_mode();
    instance->config_state = NfcConfigurationStateIdle;

    furi_hal_nfc_low_power_mode_start();
    // Wait after field is off some time to reset tag power
    furi_delay_ms(10);
    instance->poller_state = NfcPollerStateStart;
    instance->start_pending = false;

    return true;
}

static const NfcWorkerPollerStateHandler nfc_worker_poller_state_handlers[NfcPollerStateNum] = {
    [NfcPollerStateStart] = nfc_worker_poller_start_handler,
    [NfcPollerStateReady] = nfc_worker_poller_ready_handler,
    [NfcPollerStateReset] = nfc_worker_poller_reset_handler,
    [NfcPollerStateStop] = nfc_worker_poller_stop_handler,
};

static int32_t nfc_worker_poller(void* context) {
    furi_assert(context);

    Nfc* instance = context;
    furi_assert(instance->callback);
    instance->state = NfcStateRunning;
    instance->poller_state = NfcPollerStateStart;

    furi_hal_nfc_event_start();

    bool exit = false;
    while(!exit) {
        if(instance->stop_requested && !instance->start_pending) {
            instance->poller_state = NfcPollerStateStop;
        }
        exit = nfc_worker_poller_state_handlers[instance->poller_state](instance);
    }

    return 0;
}

bool nfc_acquire(Nfc* instance) {
    furi_check(instance);

    if(instance->hal_acquired) return true;
    if(furi_hal_nfc_acquire() != FuriHalNfcErrorNone) return false;

    instance->hal_acquired = true;
    return true;
}

Nfc* nfc_alloc(void) {
    Nfc* instance = malloc(sizeof(Nfc));
    if(!instance) return NULL; /* out of RAM */
    instance->hal_acquired = false;
    instance->stop_requested = false;
    instance->start_pending = false;
    instance->state = NfcStateIdle;
    instance->comm_state = NfcCommStateIdle;
    instance->config_state = NfcConfigurationStateIdle;

    /* The worker (8 KB stack) is created on first use by nfc_start(): the start
     * menu never needs it, and on this no-PSRAM board 8 KB is most of what is
     * left once the BLE stack is resident. */
    instance->worker_thread = NULL;

    /* The module is hot-pluggable: a failed acquire is a normal state, not a
     * reason to abort. nfc_scene_start polls and calls nfc_acquire() again
     * once the unit answers. */
    nfc_acquire(instance);

    return instance;
}

void nfc_free(Nfc* instance) {
    furi_check(instance);

    /* App teardown must never abort: a scene that left the worker running
     * (or a stop that raced the worker's first tick) used to hit the
     * furi_check below and reboot the board on app exit. Shut the worker
     * down cleanly instead. */
    if(instance->worker_thread) {
        instance->stop_requested = true;
        if(instance->mode == NfcModeListener) {
            furi_hal_nfc_abort();
        }
        /* The worker can be running even if a start/stop race left the state
         * field behind; joining here prevents it from touching this instance
         * after free. Handler runs are bounded, so the join terminates. */
        furi_thread_join(instance->worker_thread);
        instance->state = NfcStateIdle;
        furi_thread_free(instance->worker_thread);
    }

    const bool hal_acquired = instance->hal_acquired;
    free(instance);

    if(hal_acquired) {
        furi_hal_nfc_release();
    }
}

void nfc_config(Nfc* instance, NfcMode mode, NfcTech tech) {
    furi_check(instance);
    furi_check(mode < NfcModeNum);
    furi_check(tech < NfcTechNum);
    furi_check(instance->config_state == NfcConfigurationStateIdle);

    FuriHalNfcTech hal_tech = nfc_tech_table[mode][tech];
    if(hal_tech == FuriHalNfcTechInvalid) {
        furi_crash("Unsupported mode for given tech");
    }
    FuriHalNfcMode hal_mode = (mode == NfcModePoller) ? FuriHalNfcModePoller :
                                                        FuriHalNfcModeListener;
    furi_hal_nfc_low_power_mode_stop();
    furi_hal_nfc_set_mode(hal_mode, hal_tech);

    instance->mode = mode;
    instance->config_state = NfcConfigurationStateDone;
}

void nfc_set_fdt_poll_fc(Nfc* instance, uint32_t fdt_poll_fc) {
    furi_check(instance);
    instance->fdt_poll_fc = fdt_poll_fc;
}

void nfc_set_fdt_listen_fc(Nfc* instance, uint32_t fdt_listen_fc) {
    furi_check(instance);
    instance->fdt_listen_fc = fdt_listen_fc;
}

void nfc_set_fdt_poll_poll_us(Nfc* instance, uint32_t fdt_poll_poll_us) {
    furi_check(instance);
    instance->fdt_poll_poll_us = fdt_poll_poll_us;
}

void nfc_set_guard_time_us(Nfc* instance, uint32_t guard_time_us) {
    furi_check(instance);
    instance->guard_time_us = guard_time_us;
}

void nfc_set_mask_receive_time_fc(Nfc* instance, uint32_t mask_rx_time_fc) {
    furi_check(instance);
    instance->mask_rx_time_fc = mask_rx_time_fc;
}

void nfc_start(Nfc* instance, NfcEventCallback callback, void* context) {
    furi_check(instance);
    furi_check(callback);
    furi_check(instance->config_state == NfcConfigurationStateDone);

    instance->callback = callback;
    instance->context = context;
    instance->stop_requested = false;
    instance->start_pending = (instance->mode == NfcModePoller);
    if(!instance->worker_thread) {
        instance->worker_thread = furi_thread_alloc_ex(
            "NfcWorker", 8 * 1024, nfc_worker_poller, instance);
        if(!instance->worker_thread) {
            /* Out of contiguous RAM: report it instead of faulting later in
             * furi_thread_start(). */
            NfcEvent event = {.type = NfcEventTypeUserAbort};
            callback(event, context);
            return;
        }
        furi_thread_set_priority(instance->worker_thread, FuriThreadPriorityHighest);
    }
    if(instance->mode == NfcModePoller) {
        furi_thread_set_callback(instance->worker_thread, nfc_worker_poller);
    } else {
        furi_thread_set_callback(instance->worker_thread, nfc_worker_listener);
    }
    instance->comm_state = NfcCommStateIdle;
    furi_thread_start(instance->worker_thread);
}

void nfc_stop(Nfc* instance) {
    furi_check(instance);

    /* Tolerate stop on a worker that never reached Running: the worker is
     * created lazily on first start and only the worker thread itself sets
     * state to Running, so a stop issued before its first tick (or after an
     * out-of-RAM start failure) used to abort here and reboot the board.
     * Still ask the worker to stop and join it, otherwise the thread would
     * keep running against a torn-down scene. */
    if(!instance->worker_thread) {
        instance->state = NfcStateIdle;
        return;
    }

    instance->stop_requested = true;

    if(instance->mode == NfcModeListener) {
        furi_hal_nfc_abort();
    }

    /* On ESP32 with FreeRTOS preemptive scheduling, view_dispatcher_send_custom_event
     * from a worker callback can trigger synchronous event processing in the main thread
     * (higher priority). If the event handler calls nfc_stop, we'd be trying to join
     * the worker thread from within itself → deadlock.
     * Skip the join if called from the worker thread; it will exit naturally. */
    FuriThreadId current = furi_thread_get_current_id();
    FuriThreadId worker = furi_thread_get_id(instance->worker_thread);
    FURI_LOG_D("Nfc", "nfc_stop: current=%p worker=%p", (void*)current, (void*)worker);
    if(current != worker) {
        furi_thread_join(instance->worker_thread);
    } else {
        FURI_LOG_W("Nfc", "nfc_stop: skipping join (same thread)");
    }

    instance->state = NfcStateIdle;
}

NfcError nfc_listener_tx(Nfc* instance, const BitBuffer* tx_buffer) {
    furi_check(instance);
    furi_check(tx_buffer);

    NfcError ret = NfcErrorNone;

    while(furi_hal_nfc_timer_block_tx_is_running()) {
    }

    FuriHalNfcError error =
        furi_hal_nfc_listener_tx(bit_buffer_get_data(tx_buffer), bit_buffer_get_size(tx_buffer));
    if(error != FuriHalNfcErrorNone) {
        FURI_LOG_D(TAG, "Failed in listener TX");
        ret = nfc_process_hal_error(error);
    }

    return ret;
}

/* Upper bound on one poller exchange, in milliseconds, when the caller asks
 * for no particular frame wait time. */
#define NFC_TRX_DEADLINE_MIN_MS (100u)
/* Slack added on top of the requested FWT for the event plumbing itself. */
#define NFC_TRX_DEADLINE_MARGIN_MS (50u)
/* Absolute cap: a front-end that stops answering parks the worker for at most
 * this long, whatever FWT the protocol layer asked for. */
#define NFC_TRX_DEADLINE_MAX_MS (6000u)

/* The FWT is expressed in carrier cycles (fc), 13.56 MHz. A type 4 block
 * exchange may legitimately wait up to (4096 x 2^14)/fc = 4.95 s (ISO/IEC
 * 14443-4 7.1, FWI = 14), and the 4A layer passes exactly that value here.
 * A fixed 100 ms deadline turned every one of those waits into a timeout, so
 * the deadline is derived from the wait that was actually requested. */
static uint32_t nfc_trx_deadline_ms(uint32_t fwt_fc) {
    uint64_t us = ((uint64_t)fwt_fc * 1000ULL) / 13560ULL;
    uint64_t ms = us / 1000ULL + NFC_TRX_DEADLINE_MARGIN_MS;
    if(ms < NFC_TRX_DEADLINE_MIN_MS) ms = NFC_TRX_DEADLINE_MIN_MS;
    if(ms > NFC_TRX_DEADLINE_MAX_MS) ms = NFC_TRX_DEADLINE_MAX_MS;
    return (uint32_t)ms;
}

static NfcError nfc_poller_trx_state_machine(Nfc* instance, uint32_t fwt_fc) {
    FuriHalNfcEvent event = 0;
    NfcError error = NfcErrorNone;

    /* Bounded: the state machine used to wait FOREVER for RxStart/RxEnd. A
     * single lost or unexpected event flag (esp_timer task racing the worker,
     * chip in an unexpected state) then parked the poller forever and the app
     * sat on the read popup for good. Cap the whole exchange at the FWT that
     * was requested - any real response arrives within it - and time out
     * cleanly. */
    const uint32_t deadline = furi_get_tick() + nfc_trx_deadline_ms(fwt_fc);

    while(true) {
        event = furi_hal_nfc_poller_wait_event(50);
        if(event == FuriHalNfcEventTimeout) {
            if((int32_t)(furi_get_tick() - deadline) >= 0) {
                FURI_LOG_W(TAG, "TRX state machine timeout");
                error = NfcErrorTimeout;
                furi_hal_nfc_timer_fwt_stop();
                furi_hal_nfc_timer_block_tx_stop();
                instance->comm_state = NfcCommStateReadyTx;
                break;
            }
            continue;
        }
        if(event & FuriHalNfcEventTimerBlockTxExpired) {
            if(instance->comm_state == NfcCommStateWaitBlockTxTimer) {
                instance->comm_state = NfcCommStateReadyTx;
            }
        }
        if(event & FuriHalNfcEventTxEnd) {
            if(instance->comm_state == NfcCommStateWaitTxEnd) {
                if(fwt_fc) {
                    furi_hal_nfc_timer_fwt_start(fwt_fc);
                }
                furi_hal_nfc_timer_block_tx_start_us(instance->fdt_poll_poll_us);
                instance->comm_state = NfcCommStateWaitRxStart;
            }
        }
        if(event & FuriHalNfcEventRxStart) {
            if(instance->comm_state == NfcCommStateWaitRxStart) {
                furi_hal_nfc_timer_block_tx_stop();
                furi_hal_nfc_timer_fwt_stop();
                instance->comm_state = NfcCommStateWaitRxEnd;
            }
        }
        if(event & FuriHalNfcEventRxEnd) {
            furi_hal_nfc_timer_block_tx_start(instance->fdt_poll_fc);
            furi_hal_nfc_timer_fwt_stop();
            instance->comm_state = NfcCommStateWaitBlockTxTimer;
            break;
        }
        if(event & FuriHalNfcEventTimerFwtExpired) {
            if(instance->comm_state == NfcCommStateWaitRxStart) {
                error = NfcErrorTimeout;
                FURI_LOG_D(TAG, "FWT Timeout");
                if(furi_hal_nfc_timer_block_tx_is_running()) {
                    instance->comm_state = NfcCommStateWaitBlockTxTimer;
                } else {
                    instance->comm_state = NfcCommStateReadyTx;
                }
                break;
            }
        }
    }

    return error;
}

NfcError nfc_iso14443a_poller_trx_custom_parity(
    Nfc* instance,
    const BitBuffer* tx_buffer,
    BitBuffer* rx_buffer,
    uint32_t fwt) {
    furi_check(instance);
    furi_check(tx_buffer);
    furi_check(rx_buffer);

    furi_check(instance->poller_state == NfcPollerStateReady);

    NfcError ret = NfcErrorNone;
    FuriHalNfcError error = FuriHalNfcErrorNone;
    do {
        furi_hal_nfc_trx_reset();
        nfc_poller_wait_block_tx_expired();
        bit_buffer_write_bytes_with_parity(
            tx_buffer, instance->tx_buffer, sizeof(instance->tx_buffer), &instance->tx_bits);
        error =
            furi_hal_nfc_iso14443a_poller_tx_custom_parity(instance->tx_buffer, instance->tx_bits);
        if(error != FuriHalNfcErrorNone) {
            FURI_LOG_D(TAG, "Failed in poller TX");
            ret = nfc_process_hal_error(error);
            break;
        }
        instance->comm_state = NfcCommStateWaitTxEnd;
        ret = nfc_poller_trx_state_machine(instance, fwt);
        if(ret != NfcErrorNone) {
            FURI_LOG_T(TAG, "Failed TRX state machine");
            break;
        }

        error = furi_hal_nfc_poller_rx(
            instance->rx_buffer, sizeof(instance->rx_buffer), &instance->rx_bits);
        if(error != FuriHalNfcErrorNone) {
            FURI_LOG_D(TAG, "Failed in poller RX");
            ret = nfc_process_hal_error(error);
            break;
        }
        if(instance->rx_bits >= 9) {
            if((instance->rx_bits % 9) != 0) {
                ret = NfcErrorDataFormat;
                break;
            }
        }

        bit_buffer_copy_bytes_with_parity(rx_buffer, instance->rx_buffer, instance->rx_bits);
    } while(false);

    return ret;
}

NfcError
    nfc_poller_trx(Nfc* instance, const BitBuffer* tx_buffer, BitBuffer* rx_buffer, uint32_t fwt) {
    furi_check(instance);
    furi_check(tx_buffer);
    furi_check(rx_buffer);

    furi_check(instance->poller_state == NfcPollerStateReady);

    NfcError ret = NfcErrorNone;
    FuriHalNfcError error = FuriHalNfcErrorNone;
    do {
        furi_hal_nfc_trx_reset();
        nfc_poller_wait_block_tx_expired();
        error =
            furi_hal_nfc_poller_tx(bit_buffer_get_data(tx_buffer), bit_buffer_get_size(tx_buffer));
        if(error != FuriHalNfcErrorNone) {
            FURI_LOG_D(TAG, "Failed in poller TX");
            ret = nfc_process_hal_error(error);
            break;
        }
        instance->comm_state = NfcCommStateWaitTxEnd;
        ret = nfc_poller_trx_state_machine(instance, fwt);
        if(ret != NfcErrorNone) {
            FURI_LOG_T(TAG, "Failed TRX state machine");
            break;
        }

        error = furi_hal_nfc_poller_rx(
            instance->rx_buffer, sizeof(instance->rx_buffer), &instance->rx_bits);
        if(error != FuriHalNfcErrorNone) {
            FURI_LOG_D(TAG, "Failed in poller RX");
            ret = nfc_process_hal_error(error);
            break;
        }

        bit_buffer_copy_bits(rx_buffer, instance->rx_buffer, instance->rx_bits);
    } while(false);

    return ret;
}

NfcError nfc_iso14443a_listener_set_col_res_data(
    Nfc* instance,
    uint8_t* uid,
    uint8_t uid_len,
    uint8_t* atqa,
    uint8_t sak) {
    furi_check(instance);

    FuriHalNfcError error =
        furi_hal_nfc_iso14443a_listener_set_col_res_data(uid, uid_len, atqa, sak);
    instance->comm_state = NfcCommStateIdle;
    return nfc_process_hal_error(error);
}

NfcError nfc_iso14443a_poller_trx_short_frame(
    Nfc* instance,
    NfcIso14443aShortFrame frame,
    BitBuffer* rx_buffer,
    uint32_t fwt) {
    furi_check(instance);
    furi_check(rx_buffer);

    FuriHalNfcaShortFrame short_frame = (frame == NfcIso14443aShortFrameAllReqa) ?
                                            FuriHalNfcaShortFrameAllReq :
                                            FuriHalNfcaShortFrameSensReq;

    furi_check(instance->poller_state == NfcPollerStateReady);

    NfcError ret = NfcErrorNone;
    FuriHalNfcError error = FuriHalNfcErrorNone;
    do {
        furi_hal_nfc_trx_reset();
        nfc_poller_wait_block_tx_expired();
        error = furi_hal_nfc_iso14443a_poller_trx_short_frame(short_frame);
        if(error != FuriHalNfcErrorNone) {
            FURI_LOG_D(TAG, "Failed in poller TX");
            ret = nfc_process_hal_error(error);
            break;
        }
        instance->comm_state = NfcCommStateWaitTxEnd;
        ret = nfc_poller_trx_state_machine(instance, fwt);
        if(ret != NfcErrorNone) {
            FURI_LOG_T(TAG, "Failed TRX state machine");
            break;
        }

        error = furi_hal_nfc_poller_rx(
            instance->rx_buffer, sizeof(instance->rx_buffer), &instance->rx_bits);
        if(error != FuriHalNfcErrorNone) {
            FURI_LOG_D(TAG, "Failed in poller RX");
            ret = nfc_process_hal_error(error);
            break;
        }

        bit_buffer_copy_bits(rx_buffer, instance->rx_buffer, instance->rx_bits);
    } while(false);

    return ret;
}

NfcError nfc_iso14443a_poller_trx_sdd_frame(
    Nfc* instance,
    const BitBuffer* tx_buffer,
    BitBuffer* rx_buffer,
    uint32_t fwt) {
    furi_check(instance);
    furi_check(tx_buffer);
    furi_check(rx_buffer);

    furi_check(instance->poller_state == NfcPollerStateReady);

    NfcError ret = NfcErrorNone;
    FuriHalNfcError error = FuriHalNfcErrorNone;
    do {
        furi_hal_nfc_trx_reset();
        nfc_poller_wait_block_tx_expired();
        error = furi_hal_nfc_iso14443a_tx_sdd_frame(
            bit_buffer_get_data(tx_buffer), bit_buffer_get_size(tx_buffer));
        if(error != FuriHalNfcErrorNone) {
            FURI_LOG_D(TAG, "Failed in poller TX");
            ret = nfc_process_hal_error(error);
            break;
        }
        instance->comm_state = NfcCommStateWaitTxEnd;
        ret = nfc_poller_trx_state_machine(instance, fwt);
        if(ret != NfcErrorNone) {
            FURI_LOG_T(TAG, "Failed TRX state machine");
            break;
        }

        error = furi_hal_nfc_poller_rx(
            instance->rx_buffer, sizeof(instance->rx_buffer), &instance->rx_bits);
        if(error != FuriHalNfcErrorNone) {
            FURI_LOG_D(TAG, "Failed in poller RX");
            ret = nfc_process_hal_error(error);
            break;
        }

        bit_buffer_copy_bits(rx_buffer, instance->rx_buffer, instance->rx_bits);
    } while(false);

    return ret;
}

NfcError nfc_iso14443a_listener_tx_custom_parity(Nfc* instance, const BitBuffer* tx_buffer) {
    furi_check(instance);
    furi_check(tx_buffer);

    NfcError ret = NfcErrorNone;
    FuriHalNfcError error = FuriHalNfcErrorNone;

    const uint8_t* tx_data = bit_buffer_get_data(tx_buffer);
    const uint8_t* tx_parity = bit_buffer_get_parity(tx_buffer);
    size_t tx_bits = bit_buffer_get_size(tx_buffer);

    error = furi_hal_nfc_iso14443a_listener_tx_custom_parity(tx_data, tx_parity, tx_bits);
    ret = nfc_process_hal_error(error);

    return ret;
}

NfcError nfc_iso15693_listener_tx_sof(Nfc* instance) {
    furi_check(instance);

    while(furi_hal_nfc_timer_block_tx_is_running()) {
    }

    FuriHalNfcError error = furi_hal_nfc_iso15693_listener_tx_sof();
    NfcError ret = nfc_process_hal_error(error);

    return ret;
}

NfcError nfc_felica_listener_set_sensf_res_data(
    Nfc* instance,
    const uint8_t* idm,
    const uint8_t idm_len,
    const uint8_t* pmm,
    const uint8_t pmm_len,
    const uint16_t sys_code) {
    furi_check(instance);

    FuriHalNfcError error =
        furi_hal_nfc_felica_listener_set_sensf_res_data(idm, idm_len, pmm, pmm_len, sys_code);
    instance->comm_state = NfcCommStateIdle;
    return nfc_process_hal_error(error);
}

void nfc_felica_listener_timer_anticol_start(Nfc* instance, uint8_t target_time_slot) {
    furi_check(instance);

    furi_hal_nfc_timer_block_tx_start(
        NFC_FELICA_LISTENER_RESPONSE_TIME_A_FC +
        target_time_slot * NFC_FELICA_LISTENER_RESPONSE_TIME_B_FC);
}

void nfc_felica_listener_timer_anticol_stop(Nfc* instance) {
    furi_check(instance);

    if(furi_hal_nfc_timer_block_tx_is_running()) {
        furi_hal_nfc_timer_block_tx_stop();
    }
}

#endif // FW_CFG_unit_tests
