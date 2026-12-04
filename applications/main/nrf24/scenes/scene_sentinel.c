#include "../nrf24_app.h"
#include "../nrf24_hw.h"
#include "../views/nrf24_sentinel_view.h"

#include <furi.h>
#include <esp_timer.h>
#include <string.h>

#define TAG "Nrf24Sent"

/* ---- tuning ----
 * Dwell per channel is the 140 us used by nrf24_hw_listen_rpd(): the nRF24L01+
 * Received Power Detector is only meaningful after the receiver has been on for
 * ~40 us, and 140 us leaves margin for the RX start-up plus the RPD latch.
 * 126 channels * ~190 us (dwell + SPI) is a ~25 ms sweep, batched 16 channels
 * per SPI acquisition so the shared SPI3 bus is released every ~3 ms. */
#define SENT_CHANNELS        NRF24_SENTINEL_CHANNELS
#define SENT_BATCH_CH        16
#define SENT_WINDOW_SWEEPS   8 /* sweeps averaged into one occupancy window */
#define SENT_CAL_SWEEPS      16 /* sweeps averaged into the baseline */
#define SENT_ACTIVE_LEVEL    64 /* 25%: channel carries energy */
#define SENT_ACTIVE_HYST     40 /* 16%: leave an active channel only below this */
#define SENT_HOT_LEVEL       230 /* 90%: channel busy essentially all the time */
#define SENT_DELTA_LEVEL     60 /* 23%: rise over the learned baseline */
#define SENT_CONFIRM_WINDOWS 3 /* same verdict this many windows = confirmed */
/* Asymmetry is the anti-oscillation: raising an alarm takes 3 windows, dropping
 * one back to clear takes 5. A duty-cycled source then cannot flap the badge. */
#define SENT_RELEASE_WINDOWS 5
#define SENT_CARRIER_WINDOWS 3 /* fully saturated this many windows = steady carrier */
#define SENT_BLE_CONFIRM     2 /* windows all three adv channels must stay raised */
#define SENT_BLE_RAISED      120 /* 47%: an adv channel counts as raised above this */
#define SENT_BLE_SPAN        6 /* +/- channels used as the local reference */
#define SENT_BLE_MARGIN      50 /* 20%: ...and must beat that reference by this */

typedef struct {
    Nrf24App* app;
    FuriThread* worker;
    volatile bool stop;
    volatile bool run;
    volatile bool calibrate;
} SentinelCtx;

static SentinelCtx* g_ctx = NULL;

/* Is BLE advertising channel c raised above its OWN neighbourhood? The RPD is a
 * single bit, so "Ble is present" cannot be told from "Ble sits inside a WiFi
 * cloud" by level alone; what does tell them apart is that an advertiser flood
 * or a BLE jammer lifts 2402/2426/2480 MHz while the channels between them stay
 * as they were. Channels next to c are the reference, the adv channels are not
 * (they would mask each other). */
static bool sentinel_ble_raised(const uint8_t* occ, uint8_t c) {
    if(occ[c] < SENT_BLE_RAISED) return false;
    uint8_t ref = 0;
    for(int d = -SENT_BLE_SPAN; d <= SENT_BLE_SPAN; d++) {
        int n = (int)c + d;
        if(n < 0 || n >= SENT_CHANNELS) continue;
        bool is_adv = false;
        for(uint8_t i = 0; i < NRF24_SENTINEL_BLE_ADV; i++) {
            if(nrf24_sentinel_ble_ch[i] == (uint8_t)n) is_adv = true;
        }
        if(is_adv) continue;
        if(occ[n] > ref) ref = occ[n];
    }
    if(ref > occ[c]) return false;
    return (uint8_t)(occ[c] - ref) >= SENT_BLE_MARGIN;
}

/* Turn one occupancy window into a verdict.
 *
 * The discriminators, in order of strength:
 *   CARRIER   – a narrow run of <= 4 channels at ~100% for several windows: a
 *               continuous tone (jammer), or one very busy fixed channel. On a
 *               BLE channel it is reported as BLE CW instead.
 *   BLE FLOOD – all three BLE advertising channels pushed above their
 *               neighbours for >= 2 windows: advertiser flood or broad BLE
 *               jammer. Checked after a narrow carrier and before WIDEBAND, so
 *               a BLE source inside a WiFi cloud is still named as BLE.
 *   HOPPING   – several separate channels pinned at ~100%, several hot channels
 *               with no contiguous run, or (once calibrated) >= 10 scattered
 *               channels raised above the baseline: a frequency hopper.
 *   WIDEBAND  – a contiguous plateau of >= 8 channels is WiFi/microwave-like
 *               occupancy, not a single-channel jammer.
 *   CONGESTION– raised above the learned baseline but neither narrow-and-steady
 *               nor flat: ordinary bursty traffic, which includes a narrow
 *               channel that only saturates for a window or two. The hit-rate
 *               distribution inside the window (how many of the 8 sweeps hit)
 *               plus the per-channel saturation streak is what separates that
 *               from a real carrier; a single threshold could not.
 * Stability is added by the caller (a verdict must repeat for
 * SENT_CONFIRM_WINDOWS windows before it is reported, and a clear has to hold
 * for SENT_RELEASE_WINDOWS), which is what separates a steady jammer from a
 * one-off burst of traffic. */
static uint8_t sentinel_classify(
    const uint8_t* occ,
    const uint8_t* baseline,
    bool baseline_valid,
    uint8_t* active,
    uint8_t* hot_streak,
    uint8_t* ble_streak,
    uint8_t* ble_state,
    uint8_t* peak_ch,
    uint8_t* peak_occ,
    uint8_t* hot_count,
    uint8_t* raise_out) {
    uint8_t pk = 0, pk_ch = 0, hot = 0;
    for(uint8_t c = 0; c < SENT_CHANNELS; c++) {
        if(occ[c] > pk) {
            pk = occ[c];
            pk_ch = c;
        }
        if(occ[c] >= SENT_HOT_LEVEL) hot++;
    }
    *peak_ch = pk_ch;
    *peak_occ = pk;
    *hot_count = hot;

    uint8_t raised = 0;
    if(baseline_valid) {
        for(uint8_t c = 0; c < SENT_CHANNELS; c++) {
            uint8_t d = (occ[c] > baseline[c]) ? (uint8_t)(occ[c] - baseline[c]) : 0;
            if(d > raised) raised = d;
        }
    }
    *raise_out = raised;

    /* Per-channel hysteresis and saturation streaks. A channel only leaves the
     * active set at SENT_ACTIVE_HYST, so the occupancy pattern (and therefore
     * the runs below) cannot flicker with one window of a duty-cycled source. */
    for(uint8_t c = 0; c < SENT_CHANNELS; c++) {
        if(occ[c] >= SENT_ACTIVE_LEVEL) {
            active[c] = 1;
        } else if(occ[c] < SENT_ACTIVE_HYST) {
            active[c] = 0;
        }
        if(occ[c] >= SENT_HOT_LEVEL) {
            if(hot_streak[c] < 0xFF) hot_streak[c]++;
        } else {
            hot_streak[c] = 0;
        }
    }

    /* BLE advertising channels, evaluated against their own neighbours. */
    uint8_t ble_raised = 0;
    for(uint8_t i = 0; i < NRF24_SENTINEL_BLE_ADV; i++) {
        uint8_t c = nrf24_sentinel_ble_ch[i];
        if(sentinel_ble_raised(occ, c)) ble_raised++;
        ble_state[i] = (hot_streak[c] >= SENT_BLE_CONFIRM) ? 2 : active[c];
    }
    if(ble_raised == NRF24_SENTINEL_BLE_ADV) {
        if(*ble_streak < 0xFF) (*ble_streak)++;
    } else {
        *ble_streak = 0;
    }

    if(pk == 0) return Nrf24SentinelVerdictNoSignal;

    /* Longest contiguous run of active channels, and the run that contains the
     * peak channel (a strong tone leaks into 1-2 neighbours through the RPD
     * threshold, so the width that matters is the run around the peak). */
    uint8_t run = 0, cur = 0;
    for(uint8_t c = 0; c < SENT_CHANNELS; c++) {
        if(active[c]) {
            if(++cur > run) run = cur;
        } else {
            cur = 0;
        }
    }
    uint8_t lo = pk_ch, hi = pk_ch;
    while(lo > 0 && active[lo - 1]) lo--;
    while((hi < SENT_CHANNELS - 1) && active[hi + 1]) hi++;
    uint8_t run_at_peak = (uint8_t)(hi - lo + 1);

    /* Narrow and saturated for several windows: a real continuous carrier. On a
     * BLE channel this is the BLE-relevant case, so it is named as such. */
    if(pk >= 240 && run_at_peak <= 4 && hot_streak[pk_ch] >= SENT_CARRIER_WINDOWS) {
        if(hot >= 3) return Nrf24SentinelVerdictHopping;
        return (pk_ch <= NRF24_SENTINEL_BLE_MAX_CH) ? Nrf24SentinelVerdictBleCarrier :
                                                      Nrf24SentinelVerdictCarrier;
    }

    /* All three advertising channels raised together: a BLE advertiser flood or
     * a broad BLE jammer. Needs SENT_BLE_CONFIRM windows, so one packet storm
     * does not raise it. */
    if(*ble_streak >= SENT_BLE_CONFIRM) return Nrf24SentinelVerdictBleFlood;

    /* One wide plateau: WiFi / microwave oven / broadband interferer. */
    if(run >= 8) return Nrf24SentinelVerdictWideband;

    /* Many elevated channels that do NOT form one block: energy scattered over
     * the band in quick succession, i.e. a frequency hopper. Only trusted once
     * a baseline exists, otherwise ordinary scattered traffic looks the same. */
    uint8_t nactive = 0;
    for(uint8_t c = 0; c < SENT_CHANNELS; c++) {
        if(active[c]) nactive++;
    }
    if(baseline_valid && nactive >= 10 && run <= 4 && raised >= SENT_DELTA_LEVEL) {
        return Nrf24SentinelVerdictHopping;
    }

    /* Several narrow hot channels with no contiguous run: a frequency hopper. */
    if(hot >= 3 && run <= 4) return Nrf24SentinelVerdictHopping;

    /* Narrow and saturated, but not for long enough to be a carrier: bursty
     * traffic on that channel, not a jammer. */
    if(hot >= 1 && pk >= 240 && run_at_peak <= 4) return Nrf24SentinelVerdictCongestion;

    /* Everything else that rose above the learned baseline is ordinary
     * bursty traffic. */
    if(!baseline_valid || raised >= SENT_DELTA_LEVEL) return Nrf24SentinelVerdictCongestion;
    return Nrf24SentinelVerdictClear;
}

/* Push a new newest event, dropping the oldest. */
static void sentinel_log_push(
    Nrf24SentinelEvent* log,
    uint8_t* count,
    uint8_t kind,
    uint8_t ch,
    uint32_t now_ms) {
    uint8_t n = *count;
    if(n < NRF24_SENTINEL_LOG) {
        (*count)++;
    } else {
        n = NRF24_SENTINEL_LOG;
    }
    for(uint8_t i = (uint8_t)(n - 1); i > 0 && n > 1; i--) log[i] = log[i - 1];
    log[0].start_ms = now_ms;
    log[0].dur_ms = 0;
    log[0].peak_ch = ch;
    log[0].kind = kind;
}

static int32_t sentinel_worker(void* context) {
    SentinelCtx* ctx = context;
    Nrf24App* app = ctx->app;

    nrf24_hw_init();

    nrf24_hw_acquire();
    bool ok = nrf24_hw_probe();
    nrf24_hw_release();

    with_view_model(
        app->sentinel_view, Nrf24SentinelModel * model, { model->hardware_ok = ok; }, true);

    if(!ok) {
        /* The app already showed "No NRF24 module" before opening the menu; this
         * is the belt-and-braces case (module unplugged while the app is open). */
        FURI_LOG_W(TAG, "NRF24 probe failed");
        nrf24_hw_deinit();
        return 0;
    }

    uint16_t hits[SENT_CHANNELS];
    uint16_t cal_hits[SENT_CHANNELS];
    uint8_t baseline[SENT_CHANNELS];
    uint8_t occ[SENT_CHANNELS];
    uint8_t active[SENT_CHANNELS]; /* hysteresis state of each channel */
    uint8_t hot_streak[SENT_CHANNELS]; /* consecutive saturated windows */
    uint8_t ble_state[NRF24_SENTINEL_BLE_ADV];
    uint8_t ble_streak = 0; /* consecutive windows with all adv channels raised */
    memset(hits, 0, sizeof(hits));
    memset(cal_hits, 0, sizeof(cal_hits));
    memset(baseline, 0, sizeof(baseline));
    memset(occ, 0, sizeof(occ));
    memset(active, 0, sizeof(active));
    memset(hot_streak, 0, sizeof(hot_streak));
    memset(ble_state, 0, sizeof(ble_state));

    Nrf24SentinelEvent log[NRF24_SENTINEL_LOG];
    memset(log, 0, sizeof(log));

    const int64_t start_us = esp_timer_get_time();
    uint8_t log_count = 0;
    bool baseline_valid = false;
    bool calibrating = false;
    bool event_active = false;
    uint8_t sweeps = 0, cal_sweeps = 0;
    uint8_t confirmed = Nrf24SentinelVerdictClear;
    uint8_t cand = Nrf24SentinelVerdictClear;
    uint8_t cand_count = 0;
    uint16_t sweep_ms = 0;
    uint32_t windows = 0;

    while(!ctx->stop) {
        if(!ctx->run && !ctx->calibrate) {
            furi_delay_ms(20);
            continue;
        }

        if(ctx->calibrate && !calibrating) {
            calibrating = true;
            cal_sweeps = 0;
            memset(cal_hits, 0, sizeof(cal_hits));
            /* The learned baseline is about to change: drop the trend state so
             * no streak survives it. */
            memset(active, 0, sizeof(active));
            memset(hot_streak, 0, sizeof(hot_streak));
            ble_streak = 0;
            with_view_model(
                app->sentinel_view, Nrf24SentinelModel * m, { m->calibrating = true; }, true);
        }

        /* ---- one full sweep, RX only ---- */
        const int64_t t0 = esp_timer_get_time();
        for(uint8_t ch = 0; ch < SENT_CHANNELS; ch = (uint8_t)(ch + SENT_BATCH_CH)) {
            uint8_t end = (uint8_t)(ch + SENT_BATCH_CH);
            if(end > SENT_CHANNELS) end = SENT_CHANNELS;
            nrf24_hw_acquire();
            for(uint8_t c = ch; c < end && !ctx->stop; c++) {
                if(!nrf24_hw_listen_rpd(c)) continue;
                if(calibrating) {
                    cal_hits[c]++;
                } else if(hits[c] < 0xFFFF) {
                    hits[c]++;
                }
            }
            nrf24_hw_release();
        }
        sweep_ms = (uint16_t)((esp_timer_get_time() - t0) / 1000);

        if(calibrating) {
            cal_sweeps++;
            if(cal_sweeps < SENT_CAL_SWEEPS) continue;
            for(uint8_t c = 0; c < SENT_CHANNELS; c++) {
                baseline[c] = (uint8_t)((cal_hits[c] * 255u) / SENT_CAL_SWEEPS);
            }
            baseline_valid = true;
            calibrating = false;
            ctx->calibrate = false;
            memset(hits, 0, sizeof(hits));
            sweeps = 0;
            with_view_model(
                app->sentinel_view, Nrf24SentinelModel * m, { m->calibrating = false; }, true);
            continue;
        }

        if(++sweeps < SENT_WINDOW_SWEEPS) continue;

        /* ---- window complete: hit rate per channel ---- */
        for(uint8_t c = 0; c < SENT_CHANNELS; c++) {
            occ[c] = (uint8_t)((hits[c] * 255u) / SENT_WINDOW_SWEEPS);
        }
        memset(hits, 0, sizeof(hits));
        sweeps = 0;
        windows++;

        uint8_t peak_ch = 0, peak_occ = 0, hot = 0, raised = 0;
        uint8_t verdict = sentinel_classify(
            occ,
            baseline,
            baseline_valid,
            active,
            hot_streak,
            &ble_streak,
            ble_state,
            &peak_ch,
            &peak_occ,
            &hot,
            &raised);

        /* Confirm before reporting: one burst of traffic must not raise an
         * alarm, but a jammer stays put for window after window. Clearing takes
         * longer than raising, so a duty-cycled source cannot flap the verdict. */
        if(verdict != cand) {
            cand = verdict;
            cand_count = 1;
        } else if(cand_count < 0xFF) {
            cand_count++;
        }

        const uint32_t now_ms = (uint32_t)((esp_timer_get_time() - start_us) / 1000);

        const bool cand_quiet = cand == Nrf24SentinelVerdictClear ||
                                cand == Nrf24SentinelVerdictNoSignal;
        const bool confirmed_alarm = confirmed != Nrf24SentinelVerdictClear &&
                                     confirmed != Nrf24SentinelVerdictNoSignal;
        const uint8_t need = (cand_quiet && confirmed_alarm &&
                              cand == Nrf24SentinelVerdictClear) ?
                                 SENT_RELEASE_WINDOWS :
                                 SENT_CONFIRM_WINDOWS;

        if(cand_count >= need && cand != confirmed) {
            confirmed = cand;
            if(confirmed == Nrf24SentinelVerdictClear ||
               confirmed == Nrf24SentinelVerdictNoSignal) {
                if(event_active && log_count > 0) {
                    log[0].dur_ms = now_ms - log[0].start_ms;
                    event_active = false;
                }
            } else {
                /* Close a still-running event before opening the new one. */
                if(event_active && log_count > 0) log[0].dur_ms = now_ms - log[0].start_ms;
                sentinel_log_push(log, &log_count, confirmed, peak_ch, now_ms);
                event_active = true;
            }
        } else if(event_active && log_count > 0) {
            /* Live duration for the screen while the anomaly continues. */
            log[0].dur_ms = now_ms - log[0].start_ms;
        }

        /* How long the running anomaly has persisted, shown next to the
         * metrics: a 40 s carrier is a different finding from a 2 s one. */
        uint32_t anomaly_s = (event_active && log_count > 0) ?
                                 (now_ms - log[0].start_ms) / 1000 :
                                 0;

        with_view_model(
            app->sentinel_view,
            Nrf24SentinelModel * m,
            {
                memcpy(m->occupancy, occ, SENT_CHANNELS);
                memcpy(m->baseline, baseline, SENT_CHANNELS);
                m->baseline_valid = baseline_valid;
                m->verdict = confirmed;
                m->peak_ch = peak_ch;
                m->peak_occ = peak_occ;
                m->hot_count = hot;
                m->raise = raised;
                m->sweep_ms = sweep_ms;
                m->windows = windows;
                m->event_s = anomaly_s;
                memcpy(m->ble_state, ble_state, sizeof(ble_state));
                memcpy(m->log, log, sizeof(log));
                m->log_count = log_count;
                m->event_active = event_active;
                m->running = ctx->run;
            },
            true);
    }

    nrf24_hw_acquire();
    nrf24_hw_power_down();
    nrf24_hw_release();
    nrf24_hw_deinit();
    return 0;
}

void nrf24_app_scene_sentinel_on_enter(void* context) {
    Nrf24App* app = context;

    SentinelCtx* ctx = malloc(sizeof(SentinelCtx));
    if(!ctx) return;
    ctx->app = app;
    ctx->stop = false;
    ctx->run = true; /* start monitoring immediately */
    ctx->calibrate = false;
    g_ctx = ctx;

    with_view_model(
        app->sentinel_view,
        Nrf24SentinelModel * m,
        {
            m->hardware_ok = true;
            m->running = true;
            m->calibrating = false;
            m->baseline_valid = false;
            m->verdict = Nrf24SentinelVerdictClear;
            m->peak_ch = 0;
            m->peak_occ = 0;
            m->raise = 0;
            m->hot_count = 0;
            m->sweep_ms = 0;
            m->windows = 0;
            m->event_s = 0;
            m->log_count = 0;
            m->event_active = false;
            memset(m->occupancy, 0, sizeof(m->occupancy));
            memset(m->baseline, 0, sizeof(m->baseline));
            memset(m->ble_state, 0, sizeof(m->ble_state));
            memset(m->log, 0, sizeof(m->log));
        },
        true);

    view_dispatcher_switch_to_view(app->view_dispatcher, Nrf24ViewSentinel);

    ctx->worker = furi_thread_alloc_ex("Nrf24Sent", 4096, sentinel_worker, ctx);
    furi_thread_start(ctx->worker);
}

bool nrf24_app_scene_sentinel_on_event(void* context, SceneManagerEvent event) {
    Nrf24App* app = context;
    if(event.type != SceneManagerEventTypeCustom || !g_ctx) return false;

    switch(event.event) {
    case Nrf24SentinelEventToggle:
        g_ctx->run = !g_ctx->run;
        with_view_model(
            app->sentinel_view,
            Nrf24SentinelModel * m,
            { m->running = g_ctx->run; },
            true);
        return true;
    case Nrf24SentinelEventCalibrate:
        g_ctx->calibrate = true;
        return true;
    default:
        return false;
    }
}

void nrf24_app_scene_sentinel_on_exit(void* context) {
    UNUSED(context);
    if(!g_ctx) return;

    g_ctx->stop = true;
    furi_thread_join(g_ctx->worker);
    furi_thread_free(g_ctx->worker);
    free(g_ctx);
    g_ctx = NULL;
}
