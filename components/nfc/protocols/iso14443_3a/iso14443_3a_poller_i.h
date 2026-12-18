#pragma once

#include "iso14443_3a_poller.h"

#include <toolbox/bit_buffer.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ISO14443_3A_POLLER_MAX_BUFFER_SIZE (512U)

#define ISO14443_3A_POLLER_SEL_CMD(cascade_lvl) (0x93 + 2 * (cascade_lvl))
#define ISO14443_3A_POLLER_SEL_PAR(bytes, bits) (((bytes) << 4 & 0xf0U) | ((bits) & 0x0fU))
#define ISO14443_3A_POLLER_SDD_CL               (0x88U)
/* ISO/IEC 14443-3 6.4.3: HLTA is 0x50 0x00 followed by CRC_A, never answered. */
#define ISO14443_3A_POLLER_HALT_CMD (0x50U)
/* SAK bit b3: the UID is not complete, another cascade level follows. */
#define ISO14443_3A_SAK_CASCADE (0x04U)
/* 4, 7 and 10-byte UIDs need at most three cascade levels. */
#define ISO14443_3A_MAX_CASCADE_LEVELS (3U)
/* WUPA attempts after the first short frame failed: one wake-up after the
 * HLTA plus one repeat for a field miss. Bounded, never more than this. */
#define ISO14443_3A_WAKE_ATTEMPTS (2U)

typedef enum {
    Iso14443_3aPollerColResStateStateIdle,
    Iso14443_3aPollerColResStateStateNewCascade,
    Iso14443_3aPollerColResStateStateSelectCascade,
    Iso14443_3aPollerColResStateStateSuccess,
    Iso14443_3aPollerColResStateStateFail,
} Iso14443_3aPollerColResState;

typedef struct {
    Iso14443_3aPollerColResState state;
    Iso14443_3aSensResp sens_resp;
    Iso14443_3aSddReq sdd_req;
    Iso14443_3aSddResp sdd_resp;
    Iso14443_3aSelReq sel_req;
    Iso14443_3aSelResp sel_resp;
    uint8_t cascade_level;
} Iso14443_3aPollerColRes;

typedef enum {
    Iso14443_3aPollerStateIdle,
    Iso14443_3aPollerStateColResInProgress,
    Iso14443_3aPollerStateColResFailed,
    Iso14443_3aPollerStateActivated,
} Iso14443_3aPollerState;

struct Iso14443_3aPoller {
    Nfc* nfc;
    Iso14443_3aPollerState state;
    /* The PICC is in HALT: this poller sent it HLTA (after a refused auth, a
     * sector change, or because it was left ACTIVE by an earlier poller), or an
     * activation failed and its state is unknown. A PICC in HALT ignores REQA
     * (ISO/IEC 14443-3 6.4.1), so the next activation has to wake it with
     * WUPA first instead of paying for a REQA that cannot be answered. It
     * survives iso14443_3a_poller_halt(), which is what the mf_classic layer
     * calls after every refused key, and is cleared once the card answers. */
    bool halted;
    Iso14443_3aPollerColRes col_res;
    Iso14443_3aData* data;
    BitBuffer* tx_buffer;
    BitBuffer* rx_buffer;

    NfcGenericEvent general_event;
    Iso14443_3aPollerEvent iso14443_3a_event;
    Iso14443_3aPollerEventData iso14443_3a_event_data;
    NfcGenericCallback callback;
    void* context;
};

const Iso14443_3aData* iso14443_3a_poller_get_data(Iso14443_3aPoller* instance);

#ifdef __cplusplus
}
#endif
