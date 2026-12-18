#include "../nfc_app_i.h"
#include "../chameleon/chameleon.h"
#include "../chameleon/chameleon_nfc.h"
#include "../helpers/nfc_diag.h"
#include <dolphin/dolphin.h>

/* The "Read" screen. Default behaviour is unchanged: nfc_scanner (PN532)
 * detects a card and the scene advances to NfcSceneRead. A bottom-center
 * "Chameleon" button switches the read backend to an external ChameleonUltra
 * over BLE; while connected the button shows "Disconnect" and reading is
 * performed by the Chameleon instead of the PN532. */

typedef struct {
    FuriThread* thread;
    volatile bool abort;
    bool running;
    bool scanner_started;
    NfcApp* app;
} NfcSceneDetectChameleon;

static NfcSceneDetectChameleon s_cham;

/* Deepest activation stage answered by the probe taken on Read entry. The scan
 * itself keeps sweeping in the worker, so this is a measurement, not a status:
 * it only drives the wording of the screen under the "Scanning" header. */
static NfcDiagStage s_probe_stage = NfcDiagStageSelect;
static bool s_probe_valid = false;

static int32_t nfc_scene_detect_chameleon_worker(void* context) {
    NfcApp* instance = context;

    if(!chameleon_is_connected()) {
        if(!chameleon_connect(&s_cham.abort)) {
            view_dispatcher_send_custom_event(
                instance->view_dispatcher, NfcCustomEventChameleonFailed);
            return 0;
        }
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcCustomEventChameleonConnected);
    } else {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcCustomEventChameleonConnected);
    }

    /* "Hold card" loop: poll the Chameleon until a card is read or aborted */
    while(!s_cham.abort) {
        if(chameleon_nfc_read_card(instance->nfc_device, &s_cham.abort)) {
            view_dispatcher_send_custom_event(
                instance->view_dispatcher, NfcCustomEventChameleonCardRead);
            break;
        }
        furi_delay_ms(300);
    }
    return 0;
}

static void nfc_scene_detect_chameleon_worker_start(NfcApp* instance) {
    if(s_cham.running) return;
    s_cham.app = instance;
    s_cham.abort = false;
    s_cham.thread =
        furi_thread_alloc_ex("ChamRead", 8 * 1024, nfc_scene_detect_chameleon_worker, instance);
    furi_thread_start(s_cham.thread);
    s_cham.running = true;
}

static void nfc_scene_detect_chameleon_worker_stop(void) {
    if(!s_cham.running) return;
    s_cham.abort = true;
    furi_thread_join(s_cham.thread);
    furi_thread_free(s_cham.thread);
    s_cham.thread = NULL;
    s_cham.running = false;
}

/* Center key on the dolphin screen. Same job the widget's Chameleon button
 * had; the animated view has no button bar, so the hook is a plain callback. */
static void nfc_scene_detect_center_callback(void* context) {
    NfcApp* instance = context;
    view_dispatcher_send_custom_event(
        instance->view_dispatcher, NfcCustomEventChameleonButton);
}

static void nfc_scene_detect_build_view(NfcApp* instance) {
    const bool connected = chameleon_is_connected();

    nfc_scan_view_set_mode(instance->scan_view, NfcScanModeScanning);
    if(connected) {
        nfc_scan_view_set_text(
            instance->scan_view,
            "Chameleon",
            "place card\nat the\nChameleon",
            "OK: disconnect");
    } else {
        /* Name the stage that is still unanswered instead of a permanent
         * "hold card": with no tag on the coil the REQA gets no ATQA, and that
         * is what the probe measured on entry. The poller keeps sweeping
         * underneath, so a tag placed later still advances the flow. */
        nfc_scan_view_set_text(
            instance->scan_view,
            "Scanning",
            s_probe_valid ? nfc_diag_stage_hint(s_probe_stage) : "hold card\nnext to\nthe device",
            "OK: Chameleon");
    }
    nfc_scan_view_set_center_callback(
        instance->scan_view, nfc_scene_detect_center_callback, instance);

    view_dispatcher_switch_to_view(instance->view_dispatcher, NfcViewScan);
}

void nfc_scene_detect_scan_callback(NfcScannerEvent event, void* context) {
    furi_assert(context);

    NfcApp* instance = context;

    if(event.type == NfcScannerEventTypeDetected) {
        nfc_detected_protocols_set(
            instance->detected_protocols, event.data.protocols, event.data.protocol_num);
        view_dispatcher_send_custom_event(instance->view_dispatcher, NfcCustomEventWorkerExit);
    } else if(event.type == NfcScannerEventTypeNoReader) {
        /* No amount of scanning can find a card while the front-end is gone.
         * The worker keeps retrying, so a re-plugged unit resumes the scan on
         * its own, exactly like the start scene's lock. */
        view_dispatcher_send_custom_event(instance->view_dispatcher, NfcCustomEventNoReader);
    } else if(event.type == NfcScannerEventTypeReaderRestored) {
        view_dispatcher_send_custom_event(instance->view_dispatcher, NfcCustomEventReaderRestored);
    }
}

void nfc_scene_detect_on_enter(void* context) {
    NfcApp* instance = context;

    nfc_show_loading_popup(instance, true);
    nfc_supported_cards_load_cache(instance->nfc_supported_cards);
    nfc_show_loading_popup(instance, false);

    nfc_detected_protocols_reset(instance->detected_protocols);

    /* One bounded activation pass before the poller starts: the diag ring gets
     * the exact frame bytes, the exact result and the microseconds for field
     * on, REQA, anticollision and SELECT, and the screen gets the stage that
     * did not answer. Skipped for the Chameleon backend, which does not drive
     * this front-end at all. */
    s_probe_valid = false;
    if(!chameleon_is_connected() && furi_hal_nfc_is_hal_ready() == FuriHalNfcErrorNone) {
        s_probe_stage = nfc_diag_probe(NULL);
        s_probe_valid = true;
    }

    nfc_scene_detect_build_view(instance);

    if(chameleon_is_connected()) {
        /* Chameleon backend active — read via BLE, no PN532 scanner */
        s_cham.scanner_started = false;
        nfc_scene_detect_chameleon_worker_start(instance);
    } else {
        instance->scanner = nfc_scanner_alloc(instance->nfc);
        nfc_scanner_start(instance->scanner, nfc_scene_detect_scan_callback, instance);
        s_cham.scanner_started = true;
    }

    nfc_blink_detect_start(instance);
}

bool nfc_scene_detect_on_event(void* context, SceneManagerEvent event) {
    NfcApp* instance = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeCustom) {
        if(event.event == NfcCustomEventWorkerExit) {
            if(nfc_detected_protocols_get_num(instance->detected_protocols) > 1) {
                notification_message(instance->notifications, &sequence_single_vibro);
                scene_manager_next_scene(instance->scene_manager, NfcSceneSelectProtocol);
            } else {
                scene_manager_next_scene(instance->scene_manager, NfcSceneRead);
            }
            consumed = true;
        } else if(event.event == NfcCustomEventNoReader) {
            /* Same wording as the start scene's lock: the Grove unit is what is
             * missing, and Back is the only way out while it stays away. */
            nfc_scan_view_set_mode(instance->scan_view, NfcScanModeIdle);
            nfc_scan_view_set_text(
                instance->scan_view,
                "NFC",
                "not attached\nplug the unit\ninto Grove",
                furi_hal_nfc_get_backend_name());
            consumed = true;
        } else if(event.event == NfcCustomEventReaderRestored) {
            /* The entry probe ran while the unit was away, so the stage it
             * named is stale; the generic wording is the honest one here. */
            s_probe_valid = false;
            nfc_scene_detect_build_view(instance);
            consumed = true;
        } else if(event.event == NfcCustomEventChameleonButton) {
            if(chameleon_is_connected()) {
                /* Disconnect: stop loop, drop BLE link, resume PN532 */
                nfc_scene_detect_chameleon_worker_stop();
                chameleon_disconnect();
                nfc_scene_detect_build_view(instance);
                instance->scanner = nfc_scanner_alloc(instance->nfc);
                nfc_scanner_start(instance->scanner, nfc_scene_detect_scan_callback, instance);
                s_cham.scanner_started = true;
            } else {
                /* Connect: stop PN532 scanner, spawn connect+read worker */
                if(s_cham.scanner_started) {
                    nfc_scanner_stop(instance->scanner);
                    nfc_scanner_free(instance->scanner);
                    s_cham.scanner_started = false;
                }
                nfc_scan_view_set_mode(instance->scan_view, NfcScanModeIdle);
                nfc_scan_view_set_text(
                    instance->scan_view,
                    "Chameleon",
                    "connecting\nover BLE...",
                    NULL);
                view_dispatcher_switch_to_view(instance->view_dispatcher, NfcViewScan);
                nfc_scene_detect_chameleon_worker_start(instance);
            }
            consumed = true;
        } else if(event.event == NfcCustomEventChameleonConnected) {
            nfc_scene_detect_build_view(instance);
            consumed = true;
        } else if(event.event == NfcCustomEventChameleonFailed) {
            nfc_scene_detect_chameleon_worker_stop();
            nfc_scene_detect_build_view(instance);
            instance->scanner = nfc_scanner_alloc(instance->nfc);
            nfc_scanner_start(instance->scanner, nfc_scene_detect_scan_callback, instance);
            s_cham.scanner_started = true;
            consumed = true;
        } else if(event.event == NfcCustomEventChameleonCardRead) {
            scene_manager_next_scene(instance->scene_manager, NfcSceneReadSuccess);
            consumed = true;
        }
    }

    return consumed;
}

void nfc_scene_detect_on_exit(void* context) {
    NfcApp* instance = context;

    nfc_scene_detect_chameleon_worker_stop();
    if(s_cham.scanner_started) {
        nfc_scanner_stop(instance->scanner);
        nfc_scanner_free(instance->scanner);
        s_cham.scanner_started = false;
    }
    nfc_scan_view_set_mode(instance->scan_view, NfcScanModeIdle);
    nfc_scan_view_set_center_callback(instance->scan_view, NULL, NULL);
    widget_reset(instance->widget);
    popup_reset(instance->popup);

    nfc_blink_stop(instance);
}
