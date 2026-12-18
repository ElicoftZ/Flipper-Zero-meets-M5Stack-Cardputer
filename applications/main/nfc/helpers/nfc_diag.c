#include "nfc_diag.h"

#include <furi.h>
#include <furi_hal_nfc.h>
#include <furi_hal_diag.h>

#include <esp_timer.h>

/* The diag ring holds 64 records per boot and the scan loop runs forever, so
 * this path records a bounded number of passes: every pass while the ring budget
 * lasts, then only when the deepest stage changes (a tag placed or removed). */
#define NFC_DIAG_PASSES_LOGGED 6
#define NFC_DIAG_RECORDS_MAX   18

/* Power-down settle on both sides of the carrier: the PICC has to lose the field
 * and fall back to IDLE before it is asked anything, and again before the
 * scanner powers it. Same 10 ms the NFC worker waits after its own field-off,
 * for the same reason. */
#define NFC_DIAG_FIELD_DOWN_MS 10

#define NFC_DIAG_REQA_TX 0x26 /* REQA: 7-bit short frame */
#define NFC_DIAG_SDD_SEL 0x93 /* SEL for cascade level 1 */
#define NFC_DIAG_SDD_NVB 0x20 /* NVB = 2: request UID CL1 */
#define NFC_DIAG_SEL_NVB 0x70 /* NVB = 7: SELECT with full UID */

static uint8_t nfc_diag_passes = 0;
static uint8_t nfc_diag_records = 0;
static NfcDiagStage nfc_diag_last_stage = NfcDiagStageField;
static bool nfc_diag_last_valid = false;

/* Same polynomial and init as the driver's crc_a_append(): SELECT carries
 * CRC_A, the anticollision frame does not. Kept local so the app does not
 * depend on a private HAL helper for one frame. */
static void nfc_diag_crc_a_append(uint8_t* data, size_t len) {
    uint16_t crc = 0x6363;
    for(size_t i = 0; i < len; i++) {
        uint8_t bt = (uint8_t)(data[i] ^ (uint8_t)(crc & 0xFF));
        bt = (uint8_t)(bt ^ (bt << 4));
        crc = (uint16_t)((crc >> 8) ^ ((uint16_t)bt << 8) ^ ((uint16_t)bt << 3) ^
                         ((uint16_t)bt >> 4));
    }
    data[len] = (uint8_t)(crc & 0xFF);
    data[len + 1] = (uint8_t)(crc >> 8);
}

static uint32_t nfc_diag_now_us(void) {
    return (uint32_t)esp_timer_get_time();
}

static bool nfc_diag_should_log(NfcDiagStage stage) {
    if(nfc_diag_records >= NFC_DIAG_RECORDS_MAX) return false;
    if(nfc_diag_passes < NFC_DIAG_PASSES_LOGGED) return true;
    /* Past the budget: only a change of answer is news. */
    return !nfc_diag_last_valid || stage != nfc_diag_last_stage;
}

static void nfc_diag_log_pass(
    NfcDiagStage stage,
    int result,
    NfcDiagReport* report,
    uint32_t us) {
    report->stage = stage;

    if(!nfc_diag_should_log(stage)) return;
    nfc_diag_records++;
    nfc_diag_passes++;
    nfc_diag_last_stage = stage;
    nfc_diag_last_valid = true;

    switch(stage) {
    case NfcDiagStageField:
        fw_diag_log("NFC at st=field r=%d us=%u", result, us);
        break;
    case NfcDiagStageReqa:
        fw_diag_log("NFC at st=reqa tx=%02X r=%d us=%u", NFC_DIAG_REQA_TX, result, us);
        break;
    case NfcDiagStageAtqa:
        fw_diag_log(
            "NFC at st=atqa r=%d a=%02X%02X us=%u",
            result,
            report->atqa[0],
            report->atqa[1],
            us);
        break;
    case NfcDiagStageSdd:
        fw_diag_log(
            "NFC at st=sdd tx=%02X%02X r=%d u=%02X%02X%02X%02X us=%u",
            NFC_DIAG_SDD_SEL,
            NFC_DIAG_SDD_NVB,
            result,
            report->uid[0],
            report->uid[1],
            report->uid[2],
            report->uid[3],
            us);
        break;
    case NfcDiagStageSelect:
        fw_diag_log(
            "NFC at st=sel tx=%02X%02X r=%d sak=%02X us=%u",
            NFC_DIAG_SDD_SEL,
            NFC_DIAG_SEL_NVB,
            result,
            report->sak,
            us);
        break;
    case NfcDiagStageRelease:
        /* The probe cleaned up after itself: carrier dropped, PICC back to
         * IDLE. Recorded so a dump shows the hand-back, not just the frames. */
        fw_diag_log("NFC at st=release field=off r=%d us=%u", result, us);
        break;
    }
}

/* ISO/IEC 14443-3 6.4: a PICC that answered SELECT is in ACTIVE and answers
 * neither REQA nor WUPA; one that answered the anticollision frame but not
 * SELECT is in READY and ignores REQA too. HLTA only leaves ACTIVE, is never
 * answered, and this stack's PN532 backend fakes it by releasing its target
 * without putting the frame on the wire. Dropping the carrier is the one step
 * that returns every state to IDLE, so the scanner's own field_on is followed
 * by a real activation instead of a REQA the card ignores. */
static void nfc_diag_release_field(NfcDiagReport* report) {
    uint32_t start = nfc_diag_now_us();
    furi_hal_nfc_low_power_mode_start();
    uint32_t us = nfc_diag_now_us() - start;
    furi_delay_ms(NFC_DIAG_FIELD_DOWN_MS);
    nfc_diag_log_pass(NfcDiagStageRelease, 0, report, us);
}

/* Bring the front end up from a defined state instead of from whatever the
 * previous session left behind.
 *
 * An earlier session does not leave this front end clean: the poller stop only
 * turns the RF field off and zeroes the driver's target counter
 * (furi_hal_nfc.c:2225-2240), and a refused MIFARE auth clears the same
 * counter without releasing the target (furi_hal_nfc.c:3844-3854). The HLTA the
 * protocol layer sends right after that refusal is intercepted and skipped for
 * that reason (furi_hal_nfc.c:2996-3008), so the PICC is left in HALT with the
 * carrier still up. A HALTed PICC answers WUPA only (ISO/IEC 14443-3 6.4), and
 * on this front end WUPA is the same InListPassiveTarget as REQA
 * (furi_hal_nfc.c:3468), so no frame this app can send wakes it: only a front
 * end reset does. That is the worker's own reset sequence
 * (components/nfc/nfc.c:251-258), and then the carrier comes up. */
static FuriHalNfcError nfc_diag_reset_front_end(uint32_t* us) {
    uint32_t start = nfc_diag_now_us();
    FuriHalNfcError err = furi_hal_nfc_low_power_mode_start();
    furi_delay_ms(NFC_DIAG_FIELD_DOWN_MS);
    if(err == FuriHalNfcErrorNone) err = furi_hal_nfc_low_power_mode_stop();
    if(err == FuriHalNfcErrorNone) err = furi_hal_nfc_poller_field_on();
    *us = nfc_diag_now_us() - start;
    return err;
}

/* Frames 2..4 of the activation, carrier already up. Returns the deepest stage
 * the PICC answered; the caller owns the carrier and the release. */
static NfcDiagStage nfc_diag_activate(NfcDiagReport* report) {
    uint32_t start;
    uint32_t us;
    size_t bits = 0;
    uint8_t buf[8];

    /* 1. REQA (0x26, 7 bits). ATQA is read back through the SDD buffer
     * exactly like the poller does. */
    start = nfc_diag_now_us();
    FuriHalNfcError err = furi_hal_nfc_iso14443a_poller_trx_short_frame(FuriHalNfcaShortFrameSensReq);
    if(err == FuriHalNfcErrorNone) {
        err = furi_hal_nfc_iso14443a_rx_sdd_frame(buf, sizeof(buf), &bits);
        if(err == FuriHalNfcErrorNone && bits != 16) err = FuriHalNfcErrorDataFormat;
    }
    us = nfc_diag_now_us() - start;
    if(err != FuriHalNfcErrorNone) {
        /* A card left in HALT - which a refused auth does - ignores REQA (0x26)
         * and answers only WUPA (0x52). Retry with WUPA before calling the tag
         * absent. On the PN532 front end this retry is the same
         * InListPassiveTarget call as the REQA above (furi_hal_nfc.c:3468), so
         * it only decides the answer on the ST25R3916/WS1850S units; the reset
         * above is what returns a HALTed PICC to IDLE on all of them. */
        start = nfc_diag_now_us();
        err = furi_hal_nfc_iso14443a_poller_trx_short_frame(FuriHalNfcaShortFrameAllReq);
        if(err == FuriHalNfcErrorNone) {
            err = furi_hal_nfc_iso14443a_rx_sdd_frame(buf, sizeof(buf), &bits);
            if(err == FuriHalNfcErrorNone && bits != 16) err = FuriHalNfcErrorDataFormat;
        }
        us += nfc_diag_now_us() - start;
        if(err != FuriHalNfcErrorNone) {
            nfc_diag_log_pass(NfcDiagStageReqa, (int)err, report, us);
            return NfcDiagStageReqa;
        }
    }
    report->atqa[0] = buf[0];
    report->atqa[1] = buf[1];
    report->stage = NfcDiagStageAtqa;

    /* 2. Anticollision: SEL CL1 + NVB=2, answered with UID CL1 + BCC. */
    uint8_t sdd[2] = {NFC_DIAG_SDD_SEL, NFC_DIAG_SDD_NVB};
    start = nfc_diag_now_us();
    err = furi_hal_nfc_iso14443a_tx_sdd_frame(sdd, sizeof(sdd) * 8);
    if(err == FuriHalNfcErrorNone) {
        err = furi_hal_nfc_iso14443a_rx_sdd_frame(buf, sizeof(buf), &bits);
        if(err == FuriHalNfcErrorNone && bits != 40) err = FuriHalNfcErrorDataFormat;
    }
    us = nfc_diag_now_us() - start;
    if(err != FuriHalNfcErrorNone) {
        nfc_diag_log_pass(NfcDiagStageAtqa, (int)err, report, us);
        return NfcDiagStageAtqa;
    }
    for(size_t i = 0; i < 4; i++) {
        report->uid[i] = buf[i];
    }
    report->stage = NfcDiagStageSdd;

    /* 3. SELECT: SEL CL1 + NVB=7 + UID CL1 + BCC + CRC_A, answered with
     * SAK + CRC_A. This is the last frame the activation chain owns; auth and
     * block reads belong to the protocol poller that runs after this probe. */
    uint8_t sel[9];
    sel[0] = NFC_DIAG_SDD_SEL;
    sel[1] = NFC_DIAG_SEL_NVB;
    for(size_t i = 0; i < 4; i++) {
        sel[2 + i] = buf[i];
    }
    sel[6] = buf[4];
    nfc_diag_crc_a_append(sel, 7);

    start = nfc_diag_now_us();
    err = furi_hal_nfc_iso14443a_tx_sdd_frame(sel, sizeof(sel) * 8);
    if(err == FuriHalNfcErrorNone) {
        err = furi_hal_nfc_iso14443a_rx_sdd_frame(buf, sizeof(buf), &bits);
        if(err == FuriHalNfcErrorNone && bits != 24) err = FuriHalNfcErrorDataFormat;
    }
    us = nfc_diag_now_us() - start;
    if(err != FuriHalNfcErrorNone) {
        nfc_diag_log_pass(NfcDiagStageSdd, (int)err, report, us);
        return NfcDiagStageSdd;
    }
    report->sak = buf[0];
    nfc_diag_log_pass(NfcDiagStageSelect, 0, report, us);
    return NfcDiagStageSelect;
}

NfcDiagStage nfc_diag_probe(NfcDiagReport* report) {
    NfcDiagReport local;
    if(!report) report = &local;
    furi_check(report);
    *report = (NfcDiagReport){0};

    uint32_t us;

    /* Carrier. A field that does not come up cannot be fixed by any frame. The
     * front end is checked first so a missing unit reports "no carrier" here
     * rather than an error that blames the tag. */
    if(furi_hal_nfc_is_hal_ready() != FuriHalNfcErrorNone) {
        nfc_diag_log_pass(NfcDiagStageField, (int)FuriHalNfcErrorCommunication, report, 0);
        return NfcDiagStageField;
    }

    /* The probe owns the front end: reset it, then bring the carrier up. Asking
     * whatever the previous session left behind is how a HALTed PICC - the state
     * a refused auth leaves - made the probe report "no tag" with the tag on the
     * coil (see nfc_diag_reset_front_end). */
    FuriHalNfcError err = nfc_diag_reset_front_end(&us);
    if(err != FuriHalNfcErrorNone) {
        nfc_diag_log_pass(NfcDiagStageField, (int)err, report, us);
        return NfcDiagStageField;
    }

    NfcDiagStage stage = nfc_diag_activate(report);

    /* Unconditional: ACTIVE, READY and HALT all have to be cleared before the
     * scanner polls, and the release is a field command, not a frame. */
    nfc_diag_release_field(report);
    return stage;
}

const char* nfc_diag_stage_name(NfcDiagStage stage) {
    switch(stage) {
    case NfcDiagStageField: return "field";
    case NfcDiagStageReqa: return "REQA";
    case NfcDiagStageAtqa: return "ATQA";
    case NfcDiagStageSdd: return "SDD";
    case NfcDiagStageSelect: return "SELECT";
    case NfcDiagStageRelease: return "release";
    default: return "?";
    }
}

const char* nfc_diag_stage_hint(NfcDiagStage stage) {
    switch(stage) {
    case NfcDiagStageField:
        return "no carrier\nre-plug\nthe unit";
    case NfcDiagStageReqa:
        return "no tag\nno ATQA\nput tag on unit";
    case NfcDiagStageAtqa:
        return "no UID\nATQA ok\nno SDD";
    case NfcDiagStageSdd:
        return "no SAK\nUID ok\nno SELECT";
    case NfcDiagStageSelect:
    case NfcDiagStageRelease:
        /* Release only follows a successful SELECT: the tag answered, the
         * probe dropped the carrier, the scan is what comes next. */
        return "tag ok\nreading";
    default:
        return "scanning";
    }
}
