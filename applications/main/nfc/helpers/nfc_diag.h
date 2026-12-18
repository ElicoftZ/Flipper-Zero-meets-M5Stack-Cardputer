#pragma once

#include <stdbool.h>
#include <stdint.h>

/** Per-attempt witness for the ISO14443-3A activation chain.
 *
 * The flash diag ring only knows what the drivers choose to print, and the
 * radio driver is not this file's to touch. This probe repeats the first four
 * steps of the poller's own activation (field on, REQA, anticollision, SELECT)
 * in the app, so the ring gets the exact frame bytes, the exact result and the
 * elapsed microseconds for every stage, and the Read screen can name the stage
 * that failed instead of saying "Scanning" forever. It then drops the carrier
 * (NfcDiagStageRelease) so the PICC is back in IDLE for the scan that follows.
 *
 * Bounded by construction: one pass costs at most three frames, one carrier
 * command and a fixed settle, each frame is bounded by the HAL's own timeouts,
 * and the ring writes are capped below. No allocation (all buffers are on the
 * stack). */

typedef enum {
    NfcDiagStageField = 0, /**< Carrier did not come up (front-end NACK). */
    NfcDiagStageReqa, /**< REQA sent, no ATQA came back. */
    NfcDiagStageAtqa, /**< ATQA came back, anticollision (SDD) failed. */
    NfcDiagStageSdd, /**< UID resolved, SELECT failed. */
    NfcDiagStageSelect, /**< SELECT answered: the tag is there and active. */
    NfcDiagStageRelease, /**< Carrier dropped, PICC returned to IDLE. */
} NfcDiagStage;

typedef struct {
    NfcDiagStage stage; /**< Deepest stage reached (Release = probe cleaned up). */
    uint8_t atqa[2]; /**< Valid when stage >= NfcDiagStageAtqa. */
    uint8_t uid[4]; /**< CL1 UID bytes, valid when stage >= NfcDiagStageSdd. */
    uint8_t sak; /**< Valid when stage == NfcDiagStageSelect or Release. */
} NfcDiagReport;

/** Run one bounded activation attempt.
 *
 * @param[out] report stage reached plus whatever the stage returned; may be NULL.
 * @returns the deepest activation stage the tag answered (NfcDiagStageSelect on
 *          a full activation, never NfcDiagStageRelease).
 *
 * Resets the front end first (carrier down, settle, wake-up, carrier up) instead
 * of inheriting the state a previous session left: a refused auth leaves the
 * PICC in HALT, and on this stack's front end neither REQA nor its WUPA alias
 * can wake it, so only the reset makes the answer describe the tag. Drops the
 * carrier before returning: ISO/IEC 14443-3 6.4 leaves a PICC that answered
 * SELECT in ACTIVE, which answers neither REQA nor WUPA, so a card handed back
 * with the field still up is invisible to the poller that starts right after.
 * Field loss is the one transition that returns every state (ACTIVE, READY,
 * HALT) to IDLE. */
NfcDiagStage nfc_diag_probe(NfcDiagReport* report);

/** Short label for the diag ring and the scan screen ("field", "REQA", ...). */
const char* nfc_diag_stage_name(NfcDiagStage stage);

/** What the Read screen shows for a stage: which step is still unanswered. */
const char* nfc_diag_stage_hint(NfcDiagStage stage);
