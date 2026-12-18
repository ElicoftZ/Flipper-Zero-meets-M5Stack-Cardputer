/* Host-side lifetime test for the MIFARE Classic dictionary attack and the
 * plain Read path.
 *
 * The units under test are the REAL firmware sources, generated into
 * tests/host/build/ by tests/host/gen_nfc_dict_units.py with #line directives
 * pointing back at the real files.  Every allocation and free of an nfc_poller,
 * a KeysDict, a Stream or the CUID bitmap is tracked; a second free or any use
 * of a freed object is a hard failure that names the real firmware file:line.
 *
 * One sequence per process: the firmware keeps state in file-scope statics, so
 * running one sequence per invocation keeps each run independent.
 *
 * The shim also scripts a PICC in its ISO/IEC 14443-3 6.4 states, because the
 * "Crack stopped / no tag" report is about a tag that a refused AUTH leaves in
 * HALT: it ignores REQA (0x26), answers only WUPA (0x52), and goes back to
 * IDLE only when the field drops.  Sequences 9..12 drive that tag through the
 * real probe in nfc_diag.c and assert on the words the screen ends up showing.
 *
 * Usage: test_nfc_dict_attack_lifetime.exe --list | <index>
 */
#include "nfc_dict_shim/nfc_host_shim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*SequenceFn)(NfcApp* app);

typedef struct {
    const char* name;
    const char* what;
    SequenceFn fn;
    /* How many use-after-free / double-free faults this sequence is expected to
     * provoke.  Zero for the sequences that must be clean; one for the sequence
     * that reproduces the reported crash. */
    int expect_hard_faults;
    /* The sequence asserts the CORRECT behaviour, and the firmware currently
     * fails it: that failure is the field report, so the runner prints
     * DETECTED instead of FAIL.  A passing run means the report is fixed and
     * this flag can be dropped. */
    bool expect_report;
} Sequence;

static void expect_clean_tail(const char* label) {
    int pollers = hst_live_since_baseline(HstObjPoller);
    int dicts = hst_live_since_baseline(HstObjDict);
    int streams = hst_live_since_baseline(HstObjStream);
    int blocks = hst_live_since_baseline(HstObjBlock);
    printf(
        "  live after %s: poller=%d dict=%d stream=%d malloc-blocks=%d\n",
        label,
        pollers,
        dicts,
        streams,
        blocks);
    HST_CHECK(pollers == 0, "a poller was left allocated");
    HST_CHECK(dicts == 0, "a KeysDict was left allocated");
    HST_CHECK(streams == 0, "a Stream was left allocated");
    HST_CHECK(blocks == 0, "a malloc'ed block (CUID dict / bitmap / timer) was left allocated");
}

/* ───────────────────────── dict attack sequences ─────────────────────── */

/* CardDetected -> DataUpdate -> CardLost -> Retry -> CardDetected -> Success */
static void seq_attack_lost_retry_success(NfcApp* app) {
    hst_set_cuid_dict(false);
    hst_set_user_dict(true);
    hst_set_system_dict(true);
    /* The tag left the coil: the probe must say so, or the crack would carry
     * on by itself (a HALTed tag that still answers is not a Retry case). */
    hst_set_diag_stage(NfcDiagStageReqa);

    hst_scene_switch_to(app->scene_manager, NfcSceneMfClassicDictAttack);
    HST_CHECK(app->poller != NULL, "on_enter did not allocate a poller");

    hst_worker_card_detected(app);
    hst_pump(app);
    hst_worker_data_update(app);
    hst_pump(app);
    HST_CHECK(hst_is_live(app->poller), "poller died during CardDetected/DataUpdate");

    hst_worker_card_lost(app);
    hst_pump(app);
    HST_CHECK(app->poller == NULL, "CardLost did not drop the poller");
    HST_CHECK(hst_is_live(app->nfc_dict_context.dict), "CardLost dropped the dictionary too early");

    printf("  press Retry on the \"Crack stopped\" screen\n");
    hst_press_center_button(app);
    hst_pump(app);
    HST_CHECK(app->poller != NULL, "Retry did not restart the poller");
    HST_CHECK(hst_is_live(app->nfc_dict_context.dict), "Retry did not prepare a dictionary");

    hst_set_diag_stage(NfcDiagStageSelect);
    hst_worker_card_detected(app);
    hst_pump(app);
    hst_worker_success(app);
    hst_pump(app);

    hst_scene_switch_to(app->scene_manager, NfcSceneStart);
    expect_clean_tail("exit");
}

/* CardDetected -> CardLost -> on_exit */
static void seq_attack_lost_exit(NfcApp* app) {
    hst_set_diag_stage(NfcDiagStageReqa);
    hst_scene_switch_to(app->scene_manager, NfcSceneMfClassicDictAttack);
    hst_worker_card_detected(app);
    hst_pump(app);
    hst_worker_card_lost(app);
    hst_pump(app);
    HST_CHECK(app->poller == NULL, "CardLost did not drop the poller");
    HST_CHECK(hst_is_live(app->nfc_dict_context.dict), "dictionary should still be owned here");

    hst_scene_dispatch(
        app->scene_manager, (SceneManagerEvent){.type = SceneManagerEventTypeBack, .event = 0});
    expect_clean_tail("Back from the lost screen");
}

/* CardDetected -> Success -> on_exit (CUID dictionary, bitmap allocated) */
static void seq_attack_success_exit(NfcApp* app) {
    hst_set_cuid_dict(true);
    hst_set_card_read(true);
    hst_scene_switch_to(app->scene_manager, NfcSceneMfClassicDictAttack);
    HST_CHECK(app->nfc_dict_context.cuid_key_indices_bitmap != NULL, "CUID bitmap not allocated");

    hst_worker_card_detected(app);
    hst_pump(app);
    hst_worker_success(app);
    hst_pump(app);
    HST_CHECK(app->poller != NULL, "the Success restart lost the poller");

    hst_scene_dispatch(
        app->scene_manager, (SceneManagerEvent){.type = SceneManagerEventTypeBack, .event = 0});
    expect_clean_tail("Success then exit");
}

/* Retry from the lost screen: dict/bitmap freed once, then prepared again. */
static void seq_attack_retry_from_lost(NfcApp* app) {
    hst_set_cuid_dict(true);
    /* Both CardLost steps are the tag leaving the coil (the probe says "no
     * tag"); a tag that still answers keeps the crack running instead. */
    hst_set_diag_stage(NfcDiagStageReqa);
    hst_scene_switch_to(app->scene_manager, NfcSceneMfClassicDictAttack);

    hst_worker_card_detected(app);
    hst_pump(app);
    hst_worker_card_lost(app);
    hst_pump(app);

    int dict_allocs = hst_alloc_count(HstObjDict);
    int block_allocs = hst_alloc_count(HstObjBlock);
    hst_press_center_button(app);
    hst_pump(app);
    HST_CHECK(hst_is_live(app->nfc_dict_context.dict), "Retry prepared no dictionary");
    HST_CHECK(hst_is_live(app->poller), "Retry started no poller");
    printf(
        "  Retry: keys_dict_alloc %d -> %d, malloc blocks %d -> %d, pollers alive %d\n",
        dict_allocs,
        hst_alloc_count(HstObjDict),
        block_allocs,
        hst_alloc_count(HstObjBlock),
        hst_live_count(HstObjPoller));

    hst_worker_card_lost(app);
    hst_pump(app);
    HST_CHECK(app->poller == NULL, "second CardLost did not drop the poller");

    hst_scene_dispatch(
        app->scene_manager, (SceneManagerEvent){.type = SceneManagerEventTypeBack, .event = 0});
    expect_clean_tail("Retry twice then exit");
}

/* The worker posts CardLost, then a Complete that was already queued when the
 * tag died.  The Complete must not restart anything from the dead poller. */
static void seq_attack_lost_then_queued_complete(NfcApp* app) {
    /* The tag died in the field: the probe must find nothing, or the crack
     * would resume on its own and the queued Complete would be a normal one. */
    hst_set_diag_stage(NfcDiagStageReqa);
    hst_scene_switch_to(app->scene_manager, NfcSceneMfClassicDictAttack);

    hst_worker_card_lost(app);
    hst_worker_success(app);
    printf("  queue depth with CardLost + Complete both pending: %zu\n",
           hst_event_queue_depth(app->view_dispatcher));

    hst_pump(app);
    HST_CHECK(app->poller == NULL, "the queued Complete resurrected a poller");
    HST_CHECK(
        hst_scene_current(app->scene_manager) == NfcSceneMfClassicDictAttack,
        "the queued Complete left the crack scene");

    hst_scene_switch_to(app->scene_manager, NfcSceneStart);
    expect_clean_tail("CardLost then queued Complete");
}

/* ───────────── the HALTed tag: a refused AUTH, then the probe ─────────────
 *
 * The field report: mid-crack the screen says "Crack stopped" and the probe says
 * "no tag / no ATQA / put tag on unit" although the tag never left the coil.
 * The PICC is in HALT - a refused AUTH does that by itself, no HLTA goes out -
 * and per ISO/IEC 14443-3 6.4 a HALTed PICC ignores REQA (0x26), answers only
 * WUPA (0x52), and goes back to IDLE only when the field drops.
 *
 * Four sequences, one per model of the front end between the app and the PICC:
 *   9.  the reset really drops the field (furi_hal_nfc.c:2245-2261): the PICC
 *       is IDLE again and a plain REQA answers;
 *   10. the field off never reaches the PICC (the backend reports success
 *       without checking the RFConfiguration): only the probe's WUPA retry can
 *       wake it, and the same front end exposes the double probe in the
 *       CardLost path - the first probe leaves the PICC ACTIVE, the second one
 *       (lost_view, nfc_scene_mf_classic_dict_attack.c:452) then asks an ACTIVE
 *       PICC and reports "no tag";
 *   11. the same, on the current PN532 wake path (pn532_wake_picc());
 *   12. the pre-fix PN532 backend that sent REQA for every short frame
 *       (furi_hal_nfc.c:3468 at revision a28823c5) - the report's origin.
 * "no tag" must not be shown in 9..11 whenever a probe got a full activation,
 * and 12 pins what the report looked like. */

static void seq_attack_halted_card_probe(NfcApp* app) {
    hst_set_cuid_dict(false);
    hst_set_user_dict(true);
    hst_set_system_dict(true);
    /* The tag answers a full activation; only its state (HALT) decides. */
    hst_set_diag_stage(NfcDiagStageSelect);
    hst_set_card_backend(HstCardBackendIso14443a);
    hst_set_front_end_reset_effective(true);
    hst_set_card_present(true);

    hst_scene_switch_to(app->scene_manager, NfcSceneMfClassicDictAttack);
    HST_CHECK(app->poller != NULL, "on_enter did not allocate a poller");

    hst_worker_card_detected(app);
    hst_pump(app);

    printf("  dictionary key refused: the PICC NAKs and goes to HALT\n");
    hst_card_auth_refused();
    printf(
        "  card state after the refused AUTH: %s (refusals %d)\n",
        hst_card_state_name(hst_card_state()),
        hst_card_auth_refusals());
    HST_CHECK(hst_card_state() == HstCardHalt, "the refused AUTH did not HALT the PICC");

    printf("  poller gives up -> CardLost -> \"Crack stopped\" -> probe\n");
    hst_worker_card_lost(app);
    hst_pump(app);

    printf(
        "  probes=%d; asked REQA=%d WUPA=%d; on the wire REQA=%d WUPA=%d; "
        "anticollision/SELECT answers=%d\n",
        hst_card_probes(),
        hst_card_asked(FuriHalNfcaShortFrameSensReq),
        hst_card_asked(FuriHalNfcaShortFrameAllReq),
        hst_card_on_wire(FuriHalNfcaShortFrameSensReq),
        hst_card_on_wire(FuriHalNfcaShortFrameAllReq),
        hst_card_sdd_frames());
    printf("  screen: \"%s\"\n", hst_screen_text());

    HST_CHECK(hst_card_sdd_frames() >= 2, "the probe never got past anticollision");
    HST_CHECK(
        !hst_screen_contains("no tag"),
        "the tag answers on the coil, so the screen must not say \"no tag\"");
    HST_CHECK(
        !hst_screen_contains("no ATQA"),
        "the tag answered ATQA, so the screen must not say \"no ATQA\"");
    /* Either the crack carries on by itself because the probe found the tag, or
     * the one screen says the tag is still here.  What must not happen is the
     * absent-tag screen. */
    HST_CHECK(
        app->poller != NULL || hst_screen_contains("slipped"),
        "the probe reached SELECT, so the crack must not end on a dead screen");

    /* Control: the same probe must be able to say "no tag" - otherwise the
     * assertion above would pass on any text at all.  Lose the tag from a
     * running poller, with a card that answers neither REQA nor WUPA. */
    if(app->poller == NULL) {
        printf("  control: Retry, then a tag that answers nothing\n");
        hst_press_center_button(app);
        hst_pump(app);
    }
    HST_CHECK(app->poller != NULL, "no poller to lose the tag from");

    hst_worker_card_detected(app);
    hst_pump(app);
    hst_set_diag_stage(NfcDiagStageReqa);
    hst_worker_card_lost(app);
    hst_pump(app);

    printf("  control screen: \"%s\"\n", hst_screen_text());
    HST_CHECK(
        hst_screen_contains("no tag"),
        "a tag that answers nothing must show the \"no tag\" hint");

    hst_scene_switch_to(app->scene_manager, NfcSceneStart);
    expect_clean_tail("halted tag then a tag that is gone");
}

/* Same HALTed tag, but the front-end reset does not reach the PICC: the field
 * stays up (the PN532 backend returns success without checking that it took the
 * RFConfiguration, furi_hal_nfc.c:2257-2261).  The probe's WUPA retry does wake
 * the PICC, so the tag must not be reported absent - and it is exactly this
 * front end that makes the double probe in the CardLost path visible: the first
 * probe leaves the PICC ACTIVE, the second one (lost_view) then asks an ACTIVE
 * PICC, which answers neither REQA nor WUPA. */
static void seq_attack_halted_card_reset_noop(NfcApp* app) {
    hst_set_cuid_dict(false);
    hst_set_user_dict(true);
    hst_set_system_dict(true);
    hst_set_diag_stage(NfcDiagStageSelect);
    hst_set_card_backend(HstCardBackendIso14443a);
    hst_set_front_end_reset_effective(false);
    hst_set_card_present(true);

    hst_scene_switch_to(app->scene_manager, NfcSceneMfClassicDictAttack);
    HST_CHECK(app->poller != NULL, "on_enter did not allocate a poller");

    hst_worker_card_detected(app);
    hst_pump(app);
    hst_card_auth_refused();
    HST_CHECK(hst_card_state() == HstCardHalt, "the refused AUTH did not HALT the PICC");

    printf("  reset does not drop the field: the PICC stays in HALT\n");
    hst_worker_card_lost(app);
    hst_pump(app);

    printf(
        "  probes=%d; asked REQA=%d WUPA=%d; on the wire REQA=%d WUPA=%d; "
        "anticollision/SELECT answers=%d\n",
        hst_card_probes(),
        hst_card_asked(FuriHalNfcaShortFrameSensReq),
        hst_card_asked(FuriHalNfcaShortFrameAllReq),
        hst_card_on_wire(FuriHalNfcaShortFrameSensReq),
        hst_card_on_wire(FuriHalNfcaShortFrameAllReq),
        hst_card_sdd_frames());
    printf("  screen: \"%s\"\n", hst_screen_text());

    HST_CHECK(
        hst_card_sdd_frames() >= 2,
        "no probe got a full activation, so the tag really was absent");

    HST_CHECK(
        hst_card_asked(FuriHalNfcaShortFrameAllReq) > 0,
        "the probe never asked the HALTed tag with WUPA (nfc_diag.c:177-178)");
    HST_CHECK(
        hst_card_on_wire(FuriHalNfcaShortFrameAllReq) > 0,
        "WUPA never reached the card");
    HST_CHECK(hst_card_sdd_frames() >= 2, "the probe never got past anticollision");
    HST_CHECK(
        !hst_screen_contains("no tag"),
        "the tag answers WUPA on the coil, so the screen must not say \"no tag\"");
    HST_CHECK(
        !hst_screen_contains("no ATQA"),
        "the tag answered ATQA, so the screen must not say \"no ATQA\"");
    HST_CHECK(
        app->poller != NULL || hst_screen_contains("slipped"),
        "the WUPA answer must leave the crack running or name the tag present");

    hst_scene_switch_to(app->scene_manager, NfcSceneStart);
    expect_clean_tail("reset is a no-op, WUPA wakes the tag");
}

/* The current PN532 HAL: the front-end reset is still a no-op for the PICC, but
 * pn532_wake_picc() (furi_hal_nfc.c:3517-3562) takes the app's WUPA through
 * InSelect, or cycles the carrier when the chip no longer holds the target, so
 * the HALTed PICC is woken below the app too.  This is the tree as it stands:
 * "no tag" must not be shown, and the wake must come from the HAL path. */
static void seq_attack_halted_card_pn532_wake(NfcApp* app) {
    hst_set_cuid_dict(false);
    hst_set_user_dict(true);
    hst_set_system_dict(true);
    hst_set_diag_stage(NfcDiagStageSelect);
    hst_set_card_backend(HstCardBackendPn532Wake);
    hst_set_front_end_reset_effective(false);
    hst_set_card_present(true);

    hst_scene_switch_to(app->scene_manager, NfcSceneMfClassicDictAttack);
    HST_CHECK(app->poller != NULL, "on_enter did not allocate a poller");

    hst_worker_card_detected(app);
    hst_pump(app);
    hst_card_auth_refused();
    hst_worker_card_lost(app);
    hst_pump(app);

    printf(
        "  probes=%d; asked REQA=%d WUPA=%d; on the wire REQA=%d WUPA=%d; "
        "HAL wake frames=%d; anticollision/SELECT answers=%d\n",
        hst_card_probes(),
        hst_card_asked(FuriHalNfcaShortFrameSensReq),
        hst_card_asked(FuriHalNfcaShortFrameAllReq),
        hst_card_on_wire(FuriHalNfcaShortFrameSensReq),
        hst_card_on_wire(FuriHalNfcaShortFrameAllReq),
        hst_card_hal_wakes(),
        hst_card_sdd_frames());
    printf("  screen: \"%s\"\n", hst_screen_text());

    HST_CHECK(
        hst_card_asked(FuriHalNfcaShortFrameAllReq) > 0,
        "the probe never asked for WUPA, so the app-side path is missing");
    HST_CHECK(
        hst_card_hal_wakes() > 0,
        "the PN532 wake path was never taken: the HAL does not honour WUPA");
    HST_CHECK(hst_card_sdd_frames() >= 2, "the probe never got past anticollision");
    HST_CHECK(
        !hst_screen_contains("no tag"),
        "the HAL woke the tag, so the screen must not say \"no tag\"");
    HST_CHECK(
        app->poller != NULL || hst_screen_contains("slipped"),
        "the wake must leave the crack running or name the tag present");

    hst_scene_switch_to(app->scene_manager, NfcSceneStart);
    expect_clean_tail("PN532 wake path, halted tag");
}

/* The PN532 backend at revision a28823c5 threw the requested short frame away
 * ("UNUSED(frame); PN532 always does REQA internally", furi_hal_nfc.c:3468), so
 * both the probe's REQA and its WUPA reached the card as REQA and a HALTed PICC
 * never answered.  With the carrier never really dropped either, this is the
 * field report exactly: "Crack stopped", "no tag / no ATQA / put tag on unit",
 * with the tag still on the coil.  It also fails if that wake path is removed
 * from the HAL again. */
static void seq_attack_halted_card_pn532_drops_frame(NfcApp* app) {
    hst_set_cuid_dict(false);
    hst_set_user_dict(true);
    hst_set_system_dict(true);
    hst_set_diag_stage(NfcDiagStageSelect);
    hst_set_card_backend(HstCardBackendPn532DropsFrame);
    hst_set_front_end_reset_effective(false);
    hst_set_card_present(true);

    hst_scene_switch_to(app->scene_manager, NfcSceneMfClassicDictAttack);
    HST_CHECK(app->poller != NULL, "on_enter did not allocate a poller");

    hst_worker_card_detected(app);
    hst_pump(app);
    hst_card_auth_refused();
    hst_worker_card_lost(app);
    hst_pump(app);

    printf(
        "  probes=%d; asked REQA=%d WUPA=%d; on the wire REQA=%d WUPA=%d; "
        "HAL wake frames=%d; anticollision/SELECT answers=%d\n",
        hst_card_probes(),
        hst_card_asked(FuriHalNfcaShortFrameSensReq),
        hst_card_asked(FuriHalNfcaShortFrameAllReq),
        hst_card_on_wire(FuriHalNfcaShortFrameSensReq),
        hst_card_on_wire(FuriHalNfcaShortFrameAllReq),
        hst_card_hal_wakes(),
        hst_card_sdd_frames());
    printf("  screen: \"%s\"\n", hst_screen_text());

    HST_CHECK(
        hst_card_asked(FuriHalNfcaShortFrameAllReq) > 0,
        "the probe never asked for WUPA, so the app-side fix is missing");
    HST_CHECK(
        hst_card_on_wire(FuriHalNfcaShortFrameAllReq) == 0,
        "a PN532 that drops the frame never puts WUPA on the wire");
    HST_CHECK(
        hst_card_on_wire(FuriHalNfcaShortFrameSensReq) >= 2,
        "both short frames should reach the card as REQA");
    HST_CHECK(
        hst_card_sdd_frames() == 0,
        "a HALTed PICC never answers a REQA, so no anticollision should run");
    HST_CHECK(
        hst_screen_contains("no tag") && hst_screen_contains("no ATQA"),
        "the reproduced field report: the screen says \"no tag / no ATQA\"");
    printf(
        "  reproduced the field report: the app asks for WUPA and this backend\n"
        "  sends REQA instead (components/furi_hal/furi_hal_nfc.c:3468 at\n"
        "  revision a28823c5), with the carrier still up.  The fix therefore\n"
        "  belongs in the HAL wake path, not in the scene.\n");

    hst_scene_switch_to(app->scene_manager, NfcSceneStart);
    expect_clean_tail("pre-fix PN532 backend, halted tag");
}

/* ─────────────────────────── Read path ──────────────────────────────── */

/* Detect probe + Read entry/exit with a clean back navigation. */
static void seq_read_detect_probe(NfcApp* app) {
    hst_set_diag_stage(NfcDiagStageReqa);
    hst_set_hal_ready(true);

    /* nfc_scene_detect_on_enter() runs nfc_diag_probe() once before the
     * scanner starts.  The probe allocates nothing and must leave the carrier
     * off; here it runs for real (units_diag.c is the real nfc_diag.c). */
    NfcDiagReport report;
    NfcDiagStage stage = nfc_diag_probe(&report);
    printf("  detect probe -> stage %s (%d HAL calls)\n", nfc_diag_stage_name(stage), hst_hal_call_count());
    HST_CHECK(stage == NfcDiagStageReqa, "probe did not stop at the unanswered REQA");
    HST_CHECK(hst_live_since_baseline(HstObjBlock) == 0, "the detect probe allocated memory");

    hst_scene_switch_to(app->scene_manager, NfcSceneDetect);
    hst_scene_switch_to(app->scene_manager, NfcSceneRead);
    HST_CHECK(app->poller != NULL, "Read on_enter did not allocate a poller");

    hst_scene_dispatch(
        app->scene_manager, (SceneManagerEvent){.type = SceneManagerEventTypeBack, .event = 0});
    expect_clean_tail("Read exit");
}

/* Read: the card stops answering -> popup, poller dropped, back to Detect. */
static void seq_read_card_lost(NfcApp* app) {
    hst_set_key_cache(false);
    hst_scene_switch_to(app->scene_manager, NfcSceneDetect);
    hst_scene_switch_to(app->scene_manager, NfcSceneRead);

    hst_read_worker_card_lost(app);
    hst_pump(app);
    HST_CHECK(app->poller == NULL, "Read CardLost did not drop the poller");

    int ticks = 0;
    while(hst_scene_current(app->scene_manager) == NfcSceneRead && ticks < 12) {
        view_dispatcher_send_custom_event(app->view_dispatcher, NfcCustomEventReadTick);
        hst_pump(app);
        ticks++;
    }
    printf("  read ticks until the scene left: %d, scene now %u\n", ticks, hst_scene_current(app->scene_manager));
    HST_CHECK(hst_scene_current(app->scene_manager) == NfcSceneDetect, "read never returned to Detect");
    expect_clean_tail("Read card lost");
}

/* Read: cached keys -> Success -> Read result screen.  The read scene must not
 * keep a handle to the poller it just freed: the next scene that trusts
 * instance->poller (the dictionary attack) would stop a freed object. */
static void seq_read_success_exit(NfcApp* app) {
    hst_set_key_cache(true);
    hst_set_card_read(true);
    hst_scene_switch_to(app->scene_manager, NfcSceneDetect);
    hst_scene_switch_to(app->scene_manager, NfcSceneRead);

    hst_read_worker_request_mode(app);
    hst_pump(app);
    hst_read_worker_success(app);
    hst_pump(app);

    HST_CHECK(
        app->poller == NULL || hst_is_live(app->poller),
        "Read left a dangling instance->poller after the Success free");
    hst_scene_switch_to(app->scene_manager, NfcSceneStart);
    expect_clean_tail("Read Success then exit");
}

/* Read: no cached keys -> PollerIncomplete -> the dictionary attack scene.
 * This is the flow the user hits on every MIFARE Classic card that is not in
 * the key cache. */
static void seq_read_incomplete_to_dict_attack(NfcApp* app) {
    hst_set_key_cache(false);
    hst_scene_switch_to(app->scene_manager, NfcSceneDetect);
    hst_scene_switch_to(app->scene_manager, NfcSceneRead);
    HST_CHECK(app->poller != NULL, "Read on_enter did not allocate a poller");

    printf("  read worker: RequestMode, no cached keys -> PollerIncomplete\n");
    hst_read_worker_request_mode(app);
    hst_pump(app);

    HST_CHECK(
        app->poller == NULL || hst_is_live(app->poller),
        "Read left a dangling instance->poller after the Incomplete free");
    printf(
        "  scene now %u (MfClassicDictAttack=%d)\n",
        hst_scene_current(app->scene_manager),
        NfcSceneMfClassicDictAttack);
    hst_scene_switch_to(app->scene_manager, NfcSceneStart);
    expect_clean_tail("Read -> dictionary attack");
}

static const Sequence g_sequences[] = {
    {
        .name = "dict/card-lost-retry-success",
        .what = "CardDetected -> DataUpdate -> CardLost -> Retry -> CardDetected -> Success",
        .fn = seq_attack_lost_retry_success,
        .expect_hard_faults = 0,
    },
    {
        .name = "dict/card-lost-exit",
        .what = "CardDetected -> CardLost -> Back -> on_exit",
        .fn = seq_attack_lost_exit,
        .expect_hard_faults = 0,
    },
    {
        .name = "dict/success-exit",
        .what = "CardDetected -> Success (CUID) -> Back -> on_exit",
        .fn = seq_attack_success_exit,
        .expect_hard_faults = 0,
    },
    {
        .name = "dict/retry-from-lost",
        .what = "CardLost -> Retry (!poller) -> CardLost -> Back",
        .fn = seq_attack_retry_from_lost,
        .expect_hard_faults = 0,
    },
    {
        .name = "dict/card-lost-then-queued-complete",
        .what = "CardLost + Complete both queued, then drained",
        .fn = seq_attack_lost_then_queued_complete,
        .expect_hard_faults = 0,
    },
    {
        .name = "read/detect-probe-enter-exit",
        .what = "detect probe -> Read on_enter -> Back -> on_exit",
        .fn = seq_read_detect_probe,
        .expect_hard_faults = 0,
    },
    {
        .name = "read/card-lost",
        .what = "Read -> CardLost -> tick -> back to Detect",
        .fn = seq_read_card_lost,
        .expect_hard_faults = 0,
    },
    {
        .name = "read/success-exit",
        .what = "Read -> PollerSuccess -> Read result screen -> exit",
        .fn = seq_read_success_exit,
        .expect_hard_faults = 0,
    },
    {
        .name = "read/incomplete-to-dict-attack",
        .what = "Read -> PollerIncomplete -> dictionary attack scene (the crash reported on hardware)",
        .fn = seq_read_incomplete_to_dict_attack,
        .expect_hard_faults = 0,
    },
    {
        .name = "dict/halted-card-after-refused-auth",
        .what = "Crack -> key refused -> PICC HALT -> CardLost -> probe: no \"no tag\"",
        .fn = seq_attack_halted_card_probe,
        .expect_hard_faults = 0,
        .expect_report = false,
    },
    {
        .name = "dict/halted-card-reset-noop",
        .what = "same HALT, front-end reset does not drop the field: no \"no tag\"",
        .fn = seq_attack_halted_card_reset_noop,
        .expect_hard_faults = 0,
        .expect_report = true,
    },
    {
        .name = "dict/halted-card-pn532-wake",
        .what = "same HALT, current PN532 wake path honoured: no \"no tag\"",
        .fn = seq_attack_halted_card_pn532_wake,
        .expect_hard_faults = 0,
        .expect_report = true,
    },
    {
        .name = "dict/halted-card-pn532-drops-frame",
        .what = "model of the pre-fix PN532 HAL (WUPA sent as REQA): it reproduces \"no tag\"",
        .fn = seq_attack_halted_card_pn532_drops_frame,
        .expect_hard_faults = 0,
        .expect_report = false,
    },
};

#define SEQUENCE_COUNT (int)(sizeof(g_sequences) / sizeof(g_sequences[0]))

int main(int argc, char** argv) {
    if(argc >= 2 && strcmp(argv[1], "--list") == 0) {
        for(int i = 0; i < SEQUENCE_COUNT; i++) {
            printf("%d\t%s\t%s\n", i, g_sequences[i].name, g_sequences[i].what);
        }
        return 0;
    }

    int index = 0;
    if(argc >= 2) index = atoi(argv[1]);
    if(index < 0 || index >= SEQUENCE_COUNT) {
        printf("unknown sequence %d\n", index);
        return 2;
    }

    const Sequence* sequence = &g_sequences[index];
    printf("SEQUENCE %d: %s\n", index, sequence->name);
    printf("  %s\n", sequence->what);

    /* argv[2] overrides the expectation, which is how the runner tells this
     * sequence that the stale-handle injection is in place. */
    int expected = sequence->expect_hard_faults;
    if(argc >= 3) expected = atoi(argv[2]);

    hst_setup();
    sequence->fn(hst_app());

    int failures = hst_failure_count();
    int faults = hst_hard_fault_count();
    hst_report_leaks();

    int verdict = 0;
    if(expected == 0) {
        if(failures == 0) {
            if(sequence->expect_report) {
                printf(
                    "PASS %s: the report this sequence pins no longer reproduces "
                    "(drop .expect_report)\n",
                    sequence->name);
            } else {
                printf("PASS %s\n", sequence->name);
            }
        } else if(sequence->expect_report) {
            printf(
                "DETECTED %s: the field report still reproduces -- the assertions "
                "above name the correct behaviour\n",
                sequence->name);
            verdict = 3;
        } else {
            printf("FAIL %s: %d lifetime failure(s)\n", sequence->name, failures);
            verdict = 1;
        }
    } else if(faults >= expected) {
        printf(
            "DETECTED %s: %d use-after-free/double-free fault(s), %d failure(s) total -- "
            "this is the defect the harness exists to catch\n",
            sequence->name,
            faults,
            failures);
        verdict = 3;
    } else {
        printf(
            "FAIL %s: expected at least %d use-after-free/double-free fault(s), saw %d\n",
            sequence->name,
            expected,
            faults);
        verdict = 1;
    }
    fflush(stdout);
    return verdict;
}
