#pragma once

#include <gui/view.h>

/** Dolphin scan screen: the NFC mascot with pulsing field arcs.
 *
 * Replaces the static A_Loading_24 spinner on the start and detect screens.
 * The dolphin itself is a single-frame icon; the motion is the field around
 * it, so the animation costs one timer and no extra bitmap data.
 */
typedef struct NfcScanView NfcScanView;

typedef enum {
    /** Idle dolphin, slow arcs: "waiting for a module". */
    NfcScanModeIdle,
    /** Faster arcs plus travelling dots: "scanning for a card". */
    NfcScanModeScanning,
} NfcScanMode;

NfcScanView* nfc_scan_view_alloc(void);
void nfc_scan_view_free(NfcScanView* instance);

View* nfc_scan_view_get_view(NfcScanView* instance);

/** Copy the strings into the view model. The view does not take ownership. */
void nfc_scan_view_set_text(
    NfcScanView* instance,
    const char* header,
    const char* detail,
    const char* footer);

void nfc_scan_view_set_mode(NfcScanView* instance, NfcScanMode mode);

/** Weak link to the scene that owns this view, so the center button can send
 * a custom event without the view knowing about the app. */
typedef void (*NfcScanViewCenterCallback)(void* context);
void nfc_scan_view_set_center_callback(
    NfcScanView* instance,
    NfcScanViewCenterCallback callback,
    void* context);
