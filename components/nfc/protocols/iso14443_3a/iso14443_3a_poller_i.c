#include "iso14443_3a_poller_i.h"

#include <furi.h>

#include "nfc/helpers/iso14443_crc.h"

#define TAG "ISO14443_3A"

static Iso14443_3aError iso14443_3a_poller_process_error(NfcError error) {
    Iso14443_3aError ret = Iso14443_3aErrorNone;
    if(error == NfcErrorNone) {
        ret = Iso14443_3aErrorNone;
    } else if(error == NfcErrorTimeout) {
        ret = Iso14443_3aErrorTimeout;
    } else if(error == NfcErrorCommunication) {
        /* The front-end did not answer: not the same as a silent card. */
        ret = Iso14443_3aErrorCommunication;
    } else {
        ret = Iso14443_3aErrorNotPresent;
    }
    return ret;
}

static Iso14443_3aError iso14443_3a_poller_standard_frame_exchange(
    Iso14443_3aPoller* instance,
    const BitBuffer* tx_buffer,
    BitBuffer* rx_buffer,
    uint32_t fwt) {
    furi_assert(instance);
    furi_assert(tx_buffer);
    furi_assert(rx_buffer);

    const uint16_t tx_bytes = (uint16_t)bit_buffer_get_size_bytes(tx_buffer);
    furi_assert(tx_bytes <= bit_buffer_get_capacity_bytes(instance->tx_buffer) - 2);

    bit_buffer_copy(instance->tx_buffer, tx_buffer);
    iso14443_crc_append(Iso14443CrcTypeA, instance->tx_buffer);
    Iso14443_3aError ret = Iso14443_3aErrorNone;

    do {
        NfcError error =
            nfc_poller_trx(instance->nfc, instance->tx_buffer, instance->rx_buffer, fwt);
        if(error != NfcErrorNone) {
            ret = iso14443_3a_poller_process_error(error);
            break;
        }

        if(bit_buffer_get_capacity_bytes(rx_buffer) <
           bit_buffer_get_size_bytes(instance->rx_buffer)) {
            ret = Iso14443_3aErrorBufferOverflow;
            break;
        }
        bit_buffer_copy(rx_buffer, instance->rx_buffer);

        if(!iso14443_crc_check(Iso14443CrcTypeA, instance->rx_buffer)) {
            ret = Iso14443_3aErrorWrongCrc;
            break;
        }

        iso14443_crc_trim(rx_buffer);
    } while(false);

    return ret;
}

Iso14443_3aError iso14443_3a_poller_check_presence(Iso14443_3aPoller* instance) {
    furi_check(instance);
    furi_check(instance->nfc);

    NfcError error = NfcErrorNone;
    Iso14443_3aError ret = Iso14443_3aErrorNone;
    do {
        error = nfc_iso14443a_poller_trx_short_frame(
            instance->nfc,
            NfcIso14443aShortFrameSensReq,
            instance->rx_buffer,
            ISO14443_3A_FDT_WAIT_FC);
        if(error != NfcErrorNone) {
            ret = iso14443_3a_poller_process_error(error);
            break;
        }
        if(bit_buffer_get_size_bytes(instance->rx_buffer) != sizeof(instance->col_res.sens_resp)) {
            ret = Iso14443_3aErrorCommunication;
            break;
        }
    } while(false);

    return ret;
}

/* ISO/IEC 14443-3 6.4.3: HLTA (0x50 0x00 followed by CRC_A) is the only frame
 * that moves a PICC out of ACTIVE while the carrier stays up, and it is not
 * answered - the card goes to HALT and stays silent. The exchange result is
 * therefore the expected one and is deliberately ignored.
 *
 * The card is in HALT afterwards (a PICC in IDLE or in HALT ignores HLTA and
 * keeps its state), so the poller records it: REQA is not answered from HALT,
 * the next activation has to wake the card with WUPA. */
static void iso14443_3a_poller_send_halt_frame(Iso14443_3aPoller* instance) {
    furi_check(instance);
    furi_check(instance->tx_buffer);
    furi_check(instance->rx_buffer);

    uint8_t halt_cmd[2] = {ISO14443_3A_POLLER_HALT_CMD, 0x00};
    bit_buffer_copy_bytes(instance->tx_buffer, halt_cmd, sizeof(halt_cmd));

    iso14443_3a_poller_standard_frame_exchange(
        instance, instance->tx_buffer, instance->rx_buffer, ISO14443_3A_FDT_WAIT_FC);

    instance->halted = true;
}

Iso14443_3aError iso14443_3a_poller_halt(Iso14443_3aPoller* instance) {
    furi_check(instance);
    furi_check(instance->nfc);

    iso14443_3a_poller_send_halt_frame(instance);

    /* Idle only means "activate() may start from the top"; the card is in
     * HALT, and that fact lives in instance->halted so the next activation
     * does not open with a REQA the card cannot answer. */
    instance->state = Iso14443_3aPollerStateIdle;
    return Iso14443_3aErrorNone;
}

static NfcError iso14443_3a_poller_sens_req_frame(Iso14443_3aPoller* instance, bool wake_up) {
    return nfc_iso14443a_poller_trx_short_frame(
        instance->nfc,
        wake_up ? NfcIso14443aShortFrameAllReqa : NfcIso14443aShortFrameSensReq,
        instance->rx_buffer,
        ISO14443_3A_FDT_WAIT_FC);
}

/* ISO/IEC 14443-3 6.4.1/6.4.2: REQA (0x26) is answered in IDLE only, WUPA
 * (0x52) in IDLE and in HALT, and a PICC in ACTIVE answers neither of them -
 * it leaves ACTIVE on HLTA or on field loss, nothing else.
 *
 * This stack does not cycle the field between pollers: nfc_stop() does drop it,
 * but the scanner allocates a fresh poller for every protocol it tries and the
 * app runs its own activation probe on Read entry, so a card can already be
 * ACTIVE when activate() runs. Reporting it absent on a failed REQA is what
 * made a tag on the coil invisible for a whole sweep. A failed REQA therefore
 * halts the PICC and wakes it with WUPA; HLTA is ignored by a card in IDLE or
 * in HALT, so the sequence is safe in every PICC state.
 *
 * wake_first selects the first short frame: WUPA when this poller halted the
 * card itself (it is in HALT, REQA cannot be answered), REQA otherwise. */
static NfcError iso14443_3a_poller_sens_req(Iso14443_3aPoller* instance, bool wake_first) {
    NfcError error = iso14443_3a_poller_sens_req_frame(instance, wake_first);
    if(error == NfcErrorNone) {
        /* The card answered: it is not in HALT and the flag is stale. */
        instance->halted = false;
        return error;
    }

    /* The front-end did not answer at all: that is not a silent card, and a
     * second frame would only repeat the same failure. It has to surface as
     * Communication, not as "no tag". */
    if(error == NfcErrorCommunication || error == NfcErrorInternal) {
        FURI_LOG_D(TAG, "%s failed in the front-end (%d)", wake_first ? "WUPA" : "REQA", error);
        return error;
    }

    /* Reset a PICC that was left ACTIVE, then wake it with WUPA. */
    FURI_LOG_D(TAG, "%s unanswered (%d), halt then WUPA", wake_first ? "WUPA" : "REQA", error);
    iso14443_3a_poller_send_halt_frame(instance);

    /* Bounded and counted: one missed WUPA on a card that is still on the coil
     * is a transient field miss, and a crack that has just refused a key must
     * not lose the tag over it. The HLTA above already moved an ACTIVE PICC to
     * HALT, and a PICC in IDLE or HALT answers WUPA, so the retries are just
     * WUPA - the loop runs at most ISO14443_3A_WAKE_ATTEMPTS times. */
    for(uint8_t attempt = 0; attempt < ISO14443_3A_WAKE_ATTEMPTS; attempt++) {
        error = iso14443_3a_poller_sens_req_frame(instance, true);
        if(error == NfcErrorNone) {
            instance->halted = false;
            return error;
        }
        FURI_LOG_D(TAG, "WUPA attempt %u unanswered (%d)", attempt + 1, error);
    }

    /* Still silent: the state is unknown, so the next activation wakes the
     * card with WUPA instead of opening with a REQA that cannot be answered. */
    instance->halted = true;
    return error;
}

Iso14443_3aError
    iso14443_3a_poller_activate(Iso14443_3aPoller* instance, Iso14443_3aData* iso14443_3a_data) {
    furi_check(instance);
    furi_check(instance->nfc);
    furi_check(instance->tx_buffer);
    furi_check(instance->rx_buffer);

    // Reset Iso14443_3a poller state
    memset(&instance->col_res, 0, sizeof(instance->col_res));
    memset(instance->data, 0, sizeof(Iso14443_3aData));
    bit_buffer_reset(instance->tx_buffer);
    bit_buffer_reset(instance->rx_buffer);

    /* A card this poller already halted is in HALT and has to be woken with
     * WUPA, not asked a REQA it cannot answer. The state alone is not enough:
     * iso14443_3a_poller_halt() puts it back to Idle, and the mf_classic layer
     * calls it after every refused key, so the PICC state lives in the flag. */
    bool wake_first = instance->halted;
    if(instance->state != Iso14443_3aPollerStateIdle) {
        /* A card left ACTIVE by an earlier poller ignores both short frames:
         * HLTA is the only way to HALT it, and the WUPA then wakes it. */
        iso14443_3a_poller_halt(instance);
        instance->state = Iso14443_3aPollerStateIdle;
        wake_first = true;
    }

    Iso14443_3aError ret = Iso14443_3aErrorNone;
    bool activated = false;

    do {
        NfcError error = iso14443_3a_poller_sens_req(instance, wake_first);
        if(error != NfcErrorNone) {
            /* A timeout is a silent card; anything else is the front-end. */
            FURI_LOG_W(TAG, "No answer to REQA/WUPA: %d", error);
            ret = (error == NfcErrorTimeout) ? Iso14443_3aErrorNotPresent :
                                               Iso14443_3aErrorCommunication;
            break;
        }
        if(bit_buffer_get_size_bytes(instance->rx_buffer) != sizeof(instance->col_res.sens_resp)) {
            FURI_LOG_W(
                TAG,
                "ATQA is %zu bytes, expected %zu",
                bit_buffer_get_size_bytes(instance->rx_buffer),
                sizeof(instance->col_res.sens_resp));
            ret = Iso14443_3aErrorAtqaInvalid;
            break;
        }
        bit_buffer_write_bytes(
            instance->rx_buffer,
            &instance->col_res.sens_resp,
            sizeof(instance->col_res.sens_resp));
        memcpy(
            instance->data->atqa,
            &instance->col_res.sens_resp,
            sizeof(instance->col_res.sens_resp));

        instance->state = Iso14443_3aPollerStateColResInProgress;
        instance->col_res.cascade_level = 0;
        instance->col_res.state = Iso14443_3aPollerColResStateStateNewCascade;

        /* The cascade depth is driven by the SAK cascade bit and bounded to
         * the three levels a 10-byte UID needs. A card that keeps answering
         * with the cascade bit set is dropped instead of walking the SEL
         * command past 0x97 and appending UID bytes past the buffer. */
        while(instance->col_res.cascade_level < ISO14443_3A_MAX_CASCADE_LEVELS &&
              instance->state == Iso14443_3aPollerStateColResInProgress) {
            /* ISO/IEC 14443-3 6.1.1: anticollision is SEL + NVB with NVB=0x20
             * (two command bytes, no UID bits yet). The answer is the 4 UID
             * bytes of this cascade level plus BCC, with parity and no CRC. */
            bit_buffer_set_size_bytes(instance->tx_buffer, 2);
            bit_buffer_set_byte(
                instance->tx_buffer,
                0,
                ISO14443_3A_POLLER_SEL_CMD(instance->col_res.cascade_level));
            bit_buffer_set_byte(instance->tx_buffer, 1, ISO14443_3A_POLLER_SEL_PAR(2, 0));
            error = nfc_iso14443a_poller_trx_sdd_frame(
                instance->nfc,
                instance->tx_buffer,
                instance->rx_buffer,
                ISO14443_3A_FDT_WAIT_FC);
            if(error != NfcErrorNone) {
                FURI_LOG_E(TAG, "Sdd request failed: %d", error);
                ret = Iso14443_3aErrorSddFailed;
                break;
            }
            if(bit_buffer_get_size_bytes(instance->rx_buffer) !=
               sizeof(instance->col_res.sdd_resp)) {
                FURI_LOG_E(
                    TAG,
                    "Sdd response is %zu bytes, expected %zu",
                    bit_buffer_get_size_bytes(instance->rx_buffer),
                    sizeof(instance->col_res.sdd_resp));
                ret = Iso14443_3aErrorSddFailed;
                break;
            }
            bit_buffer_write_bytes(
                instance->rx_buffer, &instance->col_res.sdd_resp, sizeof(Iso14443_3aSddResp));
            instance->col_res.state = Iso14443_3aPollerColResStateStateSelectCascade;

            /* BCC is the XOR of the four bytes before it: a corrupted
             * anti-collision answer must never become a UID. */
            const uint8_t bcc = instance->col_res.sdd_resp.nfcid[0] ^
                                instance->col_res.sdd_resp.nfcid[1] ^
                                instance->col_res.sdd_resp.nfcid[2] ^
                                instance->col_res.sdd_resp.nfcid[3];
            if(bcc != instance->col_res.sdd_resp.bss) {
                FURI_LOG_E(
                    TAG,
                    "Sdd BCC %02X, expected %02X",
                    instance->col_res.sdd_resp.bss,
                    bcc);
                ret = Iso14443_3aErrorBccMismatch;
                break;
            }

            /* ISO/IEC 14443-3 6.1.2: SELECT is SEL + NVB=0x70 + UID CLn + BCC,
             * 40 bits, followed by CRC_A. The answer is SAK + CRC_A. */
            instance->col_res.sel_req.sel_cmd =
                ISO14443_3A_POLLER_SEL_CMD(instance->col_res.cascade_level);
            instance->col_res.sel_req.sel_par = ISO14443_3A_POLLER_SEL_PAR(7, 0);
            memcpy(
                instance->col_res.sel_req.nfcid,
                instance->col_res.sdd_resp.nfcid,
                sizeof(instance->col_res.sdd_resp.nfcid));
            instance->col_res.sel_req.bcc = instance->col_res.sdd_resp.bss;
            bit_buffer_copy_bytes(
                instance->tx_buffer,
                (uint8_t*)&instance->col_res.sel_req,
                sizeof(instance->col_res.sel_req));
            ret = iso14443_3a_poller_send_standard_frame(
                instance, instance->tx_buffer, instance->rx_buffer, ISO14443_3A_FDT_WAIT_FC);
            if(ret != Iso14443_3aErrorNone) {
                FURI_LOG_E(TAG, "Sel request failed: %d", ret);
                ret = Iso14443_3aErrorSelectFailed;
                break;
            }
            if(bit_buffer_get_size_bytes(instance->rx_buffer) !=
               sizeof(instance->col_res.sel_resp)) {
                FURI_LOG_E(
                    TAG,
                    "Sel response is %zu bytes, expected %zu",
                    bit_buffer_get_size_bytes(instance->rx_buffer),
                    sizeof(instance->col_res.sel_resp));
                ret = Iso14443_3aErrorSelectFailed;
                break;
            }
            bit_buffer_write_bytes(
                instance->rx_buffer,
                &instance->col_res.sel_resp,
                sizeof(instance->col_res.sel_resp));
            FURI_LOG_T(TAG, "Sel resp: %02X", instance->col_res.sel_resp.sak);

            if(instance->col_res.sel_resp.sak & ISO14443_3A_SAK_CASCADE) {
                /* This level's UID field starts with the cascade tag CT (0x88)
                 * in place of a UID byte. */
                if(instance->col_res.sdd_resp.nfcid[0] != ISO14443_3A_POLLER_SDD_CL) {
                    FURI_LOG_E(TAG, "Cascade bit without cascade tag");
                    ret = Iso14443_3aErrorCascadeFailed;
                    break;
                }
                if(instance->data->uid_len + 3 > ISO14443_3A_MAX_UID_SIZE) {
                    FURI_LOG_E(TAG, "Cascade would overflow UID buffer");
                    ret = Iso14443_3aErrorUidTooLong;
                    break;
                }
                memcpy(
                    &instance->data->uid[instance->data->uid_len],
                    &instance->col_res.sdd_resp.nfcid[1],
                    3);
                instance->data->uid_len += 3;
                instance->col_res.cascade_level++;
                instance->col_res.state = Iso14443_3aPollerColResStateStateNewCascade;
                continue;
            }

            if(instance->data->uid_len + 4 > ISO14443_3A_MAX_UID_SIZE) {
                FURI_LOG_E(TAG, "UID would overflow buffer");
                ret = Iso14443_3aErrorUidTooLong;
                break;
            }

            FURI_LOG_T(TAG, "Col resolution complete");
            instance->data->sak = instance->col_res.sel_resp.sak;
            memcpy(
                &instance->data->uid[instance->data->uid_len],
                instance->col_res.sdd_resp.nfcid,
                4);
            instance->data->uid_len += 4;
            instance->col_res.state = Iso14443_3aPollerColResStateStateSuccess;
            instance->state = Iso14443_3aPollerStateActivated;
            activated = true;
            break;
        }

        if(!activated && ret == Iso14443_3aErrorNone) {
            /* The loop ran out of cascade levels: every SAK asked for more. */
            FURI_LOG_E(TAG, "Cascade depth exceeded");
            ret = Iso14443_3aErrorCascadeFailed;
        }
    } while(false);

    if(!activated) {
        instance->state = Iso14443_3aPollerStateColResFailed;
        instance->col_res.state = Iso14443_3aPollerColResStateStateFail;
    }

    if(activated && iso14443_3a_data) {
        *iso14443_3a_data = *instance->data;
    }

    return ret;
}

Iso14443_3aError iso14443_3a_poller_txrx_custom_parity(
    Iso14443_3aPoller* instance,
    const BitBuffer* tx_buffer,
    BitBuffer* rx_buffer,
    uint32_t fwt) {
    furi_check(instance);
    furi_check(tx_buffer);
    furi_check(rx_buffer);

    Iso14443_3aError ret = Iso14443_3aErrorNone;
    NfcError error =
        nfc_iso14443a_poller_trx_custom_parity(instance->nfc, tx_buffer, rx_buffer, fwt);
    if(error != NfcErrorNone) {
        ret = iso14443_3a_poller_process_error(error);
    }

    return ret;
}

Iso14443_3aError iso14443_3a_poller_txrx(
    Iso14443_3aPoller* instance,
    const BitBuffer* tx_buffer,
    BitBuffer* rx_buffer,
    uint32_t fwt) {
    furi_check(instance);
    furi_check(tx_buffer);
    furi_check(rx_buffer);

    Iso14443_3aError ret = Iso14443_3aErrorNone;
    NfcError error = nfc_poller_trx(instance->nfc, tx_buffer, rx_buffer, fwt);
    if(error != NfcErrorNone) {
        ret = iso14443_3a_poller_process_error(error);
    }

    return ret;
}

Iso14443_3aError iso14443_3a_poller_send_standard_frame(
    Iso14443_3aPoller* instance,
    const BitBuffer* tx_buffer,
    BitBuffer* rx_buffer,
    uint32_t fwt) {
    furi_check(instance);
    furi_check(tx_buffer);
    furi_check(rx_buffer);

    Iso14443_3aError ret =
        iso14443_3a_poller_standard_frame_exchange(instance, tx_buffer, rx_buffer, fwt);

    return ret;
}
