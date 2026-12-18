#pragma once

typedef enum {
    // Reserve first 100 events for button types and indexes, starting from 0
    NfcCustomEventReserved = 100,

    // Mf classic dict attack events
    NfcCustomEventDictAttackComplete,
    NfcCustomEventDictAttackSkip,
    NfcCustomEventDictAttackDataUpdate,

    NfcCustomEventCardDetected,
    NfcCustomEventCardLost,

    NfcCustomEventViewExit,
    NfcCustomEventRetry,
    NfcCustomEventWorkerExit,
    NfcCustomEventWorkerUpdate,
    NfcCustomEventWrongCard,
    NfcCustomEventTimerExpired,
    NfcCustomEventByteInputDone,
    NfcCustomEventTextInputDone,
    NfcCustomEventDictAttackDone,

    NfcCustomEventRpcLoadFile,
    NfcCustomEventRpcExit,
    NfcCustomEventRpcSessionClose,

    NfcCustomEventPollerSuccess,
    NfcCustomEventPollerIncomplete,
    NfcCustomEventPollerFailure,

    NfcCustomEventListenerUpdate,

    NfcCustomEventEmulationTimeExpired,

    // ChameleonUltra BLE backend
    NfcCustomEventChameleonButton,
    NfcCustomEventChameleonConnected,
    NfcCustomEventChameleonFailed,
    NfcCustomEventChameleonCardRead,
    NfcCustomEventReadTick,

    // Repeating presence poll while the start scene waits for the Grove module
    // to be attached (the app no longer exits when it is missing).
    NfcCustomEventModuleCheck,

    // The scan worker lost the Grove front-end, then got it back. The detect
    // scene reports it instead of scanning for a card that cannot be seen.
    NfcCustomEventNoReader,
    NfcCustomEventReaderRestored,
} NfcCustomEvent;
