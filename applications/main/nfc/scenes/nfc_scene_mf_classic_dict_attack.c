#include "../nfc_app_i.h"
#include "../helpers/nfc_diag.h"

#include <bit_lib.h>
#include <dolphin/dolphin.h>
#include <furi_hal_diag.h>
#include <toolbox/stream/buffered_file_stream.h>

#define TAG            "NfcMfClassicDictAttack"
// Eigener Bit-Extraktor; nicht "BIT" nennen -> kollidiert mit xtensa <xt_utils.h> BIT(n)=(1<<n)
#define DICT_BIT(x, n) ((x) >> (n) & 1)

/* Dictionary passes per phase before the run reports its result. A transient
 * miss used to end the crack with the tag still answering; the same phase now
 * runs at most this many times, counted on screen. */
/* Single pass: one attempt per key, so the crack is quick. The pass retry only
 * existed for a tag that misses; with the HALT wake fixed it is not needed. */
#define NFC_CRACK_PASS_MAX  (1)
/* CUID dictionary table: one entry per key index, 7 bytes each (index byte +
 * 6-byte key). 1792 bytes, allocated only when the card's own dictionary
 * exists, so a key request never scans the file again. */
#define NFC_CUID_KEY_MAX    (256)
#define NFC_CUID_KEY_SIZE   (sizeof(MfClassicKey) + 1)
/* The table holds one entry per value a key index byte can carry, so the
 * per-entry bound below is a compile-time property, not a runtime check. */
_Static_assert(NFC_CUID_KEY_MAX >= (UINT8_MAX + 1), "CUID key table too small");

// TODO FL-3926: Fix lag when leaving the dictionary attack view after Hardnested
// TODO FL-3926: Re-enters backdoor detection between user and system dictionary if no backdoor is found

// KeysDict structure definition for inline CUID dictionary allocation
struct KeysDict {
    Stream* stream;
    size_t key_size;
    size_t key_size_symbols;
    size_t total_keys;
};

typedef enum {
    DictAttackStateCUIDDictInProgress,
    DictAttackStateUserDictInProgress,
    DictAttackStateSystemDictInProgress,
} DictAttackState;

NfcCommand nfc_dict_attack_worker_callback(NfcGenericEvent event, void* context) {
    furi_assert(context);
    furi_assert(event.event_data);
    furi_assert(event.instance);
    furi_assert(event.protocol == NfcProtocolMfClassic);

    NfcCommand command = NfcCommandContinue;
    MfClassicPollerEvent* mfc_event = event.event_data;

    NfcApp* instance = context;
    if(mfc_event->type == MfClassicPollerEventTypeCardDetected) {
        instance->nfc_dict_context.is_card_present = true;
        view_dispatcher_send_custom_event(instance->view_dispatcher, NfcCustomEventCardDetected);
    } else if(mfc_event->type == MfClassicPollerEventTypeCardLost) {
        instance->nfc_dict_context.is_card_present = false;
        view_dispatcher_send_custom_event(instance->view_dispatcher, NfcCustomEventCardLost);
    } else if(mfc_event->type == MfClassicPollerEventTypeRequestMode) {
        uint32_t state =
            scene_manager_get_scene_state(instance->scene_manager, NfcSceneMfClassicDictAttack);
        bool is_cuid_dict = (state == DictAttackStateCUIDDictInProgress);

        const MfClassicData* mfc_data =
            nfc_device_get_data(instance->nfc_device, NfcProtocolMfClassic);

        // Select mode based on dictionary type
        if(is_cuid_dict) {
            mfc_event->data->poller_mode.mode = MfClassicPollerModeDictAttackCUID;
        } else if(instance->nfc_dict_context.enhanced_dict) {
            mfc_event->data->poller_mode.mode = MfClassicPollerModeDictAttackEnhanced;
        } else {
            mfc_event->data->poller_mode.mode = MfClassicPollerModeDictAttackStandard;
        }

        mfc_event->data->poller_mode.data = mfc_data;
        instance->nfc_dict_context.sectors_total =
            mf_classic_get_total_sectors_num(mfc_data->type);
        mf_classic_get_read_sectors_and_keys(
            mfc_data,
            &instance->nfc_dict_context.sectors_read,
            &instance->nfc_dict_context.keys_found);
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcCustomEventDictAttackDataUpdate);
    } else if(mfc_event->type == MfClassicPollerEventTypeRequestKey) {
        uint32_t state =
            scene_manager_get_scene_state(instance->scene_manager, NfcSceneMfClassicDictAttack);
        bool is_cuid_dict = (state == DictAttackStateCUIDDictInProgress);

        MfClassicKey key = {};
        bool key_found = false;

        if(is_cuid_dict) {
            /* CUID dictionary: the single load pass built a table of
             * (key index, key) entries, so answering a key request is a
             * lookup instead of a second scan of the whole file from its
             * first line (the bitmap pass and the key pass used to read the
             * same dictionary twice). */
            uint16_t target_key_idx = instance->nfc_dict_context.current_key_idx;
            uint8_t* cuid_keys = instance->nfc_dict_context.cuid_keys;

            // Check if this key index exists in the bitmap (only valid for 0-255)
            if((target_key_idx < NFC_CUID_KEY_MAX) && (cuid_keys != NULL) &&
               DICT_BIT(
                   instance->nfc_dict_context.cuid_key_indices_bitmap[target_key_idx / 8],
                   target_key_idx % 8)) {
                const uint8_t* entry = &cuid_keys[target_key_idx * NFC_CUID_KEY_SIZE];

                if(entry[0] == (uint8_t)target_key_idx) {
                    // Copy the actual key (starts at byte 1 of the entry)
                    memcpy(key.data, &entry[1], sizeof(MfClassicKey));
                    key_found = true;
                    instance->nfc_dict_context.dict_keys_current++;
                }
            }
        } else {
            // Standard dictionary: read 12 bytes
            if(keys_dict_get_next_key(
                   instance->nfc_dict_context.dict, key.data, sizeof(MfClassicKey))) {
                key_found = true;
                instance->nfc_dict_context.dict_keys_current++;
            }
        }

        if(key_found) {
            mfc_event->data->key_request_data.key = key;
            // In CUID mode, set key_type based on key_idx (odd = B, even = A)
            if(is_cuid_dict) {
                uint16_t target_key_idx = instance->nfc_dict_context.current_key_idx;
                mfc_event->data->key_request_data.key_type =
                    (target_key_idx % 2 == 0) ? MfClassicKeyTypeA : MfClassicKeyTypeB;
            }
            mfc_event->data->key_request_data.key_provided = true;
            if(instance->nfc_dict_context.dict_keys_current % 10 == 0) {
                view_dispatcher_send_custom_event(
                    instance->view_dispatcher, NfcCustomEventDictAttackDataUpdate);
            }
        } else {
            mfc_event->data->key_request_data.key_provided = false;
        }
    } else if(mfc_event->type == MfClassicPollerEventTypeDataUpdate) {
        MfClassicPollerEventDataUpdate* data_update = &mfc_event->data->data_update;
        instance->nfc_dict_context.sectors_read = data_update->sectors_read;
        instance->nfc_dict_context.keys_found = data_update->keys_found;
        instance->nfc_dict_context.current_sector = data_update->current_sector;
        instance->nfc_dict_context.nested_phase = data_update->nested_phase;
        instance->nfc_dict_context.prng_type = data_update->prng_type;
        instance->nfc_dict_context.backdoor = data_update->backdoor;
        instance->nfc_dict_context.nested_target_key = data_update->nested_target_key;
        instance->nfc_dict_context.msb_count = data_update->msb_count;
        instance->nfc_dict_context.retry_count = data_update->retry_count;
        instance->nfc_dict_context.retry_max = data_update->retry_max;
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcCustomEventDictAttackDataUpdate);
    } else if(mfc_event->type == MfClassicPollerEventTypeNextSector) {
        uint32_t state =
            scene_manager_get_scene_state(instance->scene_manager, NfcSceneMfClassicDictAttack);
        bool is_cuid_dict = (state == DictAttackStateCUIDDictInProgress);

        // In CUID mode, increment the key index and calculate sector from it
        if(is_cuid_dict) {
            /* The CUID keys live in a RAM table, so there is no file cursor
             * to rewind per sector. */
            instance->nfc_dict_context.current_key_idx++;
            // Calculate sector from key_idx (each sector has 2 keys: A and B)
            instance->nfc_dict_context.current_sector =
                instance->nfc_dict_context.current_key_idx / 2;
            // Write back to event data so poller can read it
            mfc_event->data->next_sector_data.current_sector =
                instance->nfc_dict_context.current_sector;
        } else {
            keys_dict_rewind(instance->nfc_dict_context.dict);
            instance->nfc_dict_context.dict_keys_current = 0;
            instance->nfc_dict_context.current_sector =
                mfc_event->data->next_sector_data.current_sector;
        }

        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcCustomEventDictAttackDataUpdate);
    } else if(mfc_event->type == MfClassicPollerEventTypeFoundKeyA) {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcCustomEventDictAttackDataUpdate);
    } else if(mfc_event->type == MfClassicPollerEventTypeFoundKeyB) {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcCustomEventDictAttackDataUpdate);
    } else if(mfc_event->type == MfClassicPollerEventTypeKeyAttackStart) {
        instance->nfc_dict_context.key_attack_current_sector =
            mfc_event->data->key_attack_data.current_sector;
        instance->nfc_dict_context.is_key_attack = true;
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcCustomEventDictAttackDataUpdate);
    } else if(mfc_event->type == MfClassicPollerEventTypeKeyAttackStop) {
        keys_dict_rewind(instance->nfc_dict_context.dict);
        instance->nfc_dict_context.is_key_attack = false;
        instance->nfc_dict_context.dict_keys_current = 0;
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcCustomEventDictAttackDataUpdate);
    } else if(mfc_event->type == MfClassicPollerEventTypeSuccess) {
        const MfClassicData* mfc_data = nfc_poller_get_data(instance->poller);
        nfc_device_set_data(instance->nfc_device, NfcProtocolMfClassic, mfc_data);
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcCustomEventDictAttackComplete);
        command = NfcCommandStop;
    }

    return command;
}

void nfc_dict_attack_dict_attack_result_callback(DictAttackEvent event, void* context) {
    furi_assert(context);
    NfcApp* instance = context;

    if(event == DictAttackEventSkipPressed) {
        view_dispatcher_send_custom_event(instance->view_dispatcher, NfcCustomEventDictAttackSkip);
    }
}

static void nfc_scene_mf_classic_dict_attack_update_view(NfcApp* instance) {
    NfcMfClassicDictAttackContext* mfc_dict = &instance->nfc_dict_context;

    if(mfc_dict->is_key_attack) {
        dict_attack_set_key_attack(instance->dict_attack, mfc_dict->key_attack_current_sector);
        dict_attack_set_retry(
            instance->dict_attack, mfc_dict->retry_count, mfc_dict->retry_max);
    } else {
        dict_attack_reset_key_attack(instance->dict_attack);
        dict_attack_set_sectors_total(instance->dict_attack, mfc_dict->sectors_total);
        dict_attack_set_sectors_read(instance->dict_attack, mfc_dict->sectors_read);
        dict_attack_set_keys_found(instance->dict_attack, mfc_dict->keys_found);
        dict_attack_set_current_dict_key(instance->dict_attack, mfc_dict->dict_keys_current);
        dict_attack_set_current_sector(instance->dict_attack, mfc_dict->current_sector);
        dict_attack_set_nested_phase(instance->dict_attack, mfc_dict->nested_phase);
        dict_attack_set_prng_type(instance->dict_attack, mfc_dict->prng_type);
        dict_attack_set_backdoor(instance->dict_attack, mfc_dict->backdoor);
        dict_attack_set_nested_target_key(instance->dict_attack, mfc_dict->nested_target_key);
        dict_attack_set_msb_count(instance->dict_attack, mfc_dict->msb_count);
        dict_attack_set_retry(
            instance->dict_attack, mfc_dict->retry_count, mfc_dict->retry_max);
    }
}

static void nfc_scene_mf_classic_dict_attack_prepare_view(NfcApp* instance) {
    /* This whole function is the "starting" wait: it reads the dictionary from
     * the card, which is the long part of pressing Crack. Measure it so the
     * figure is on the crack screen instead of a guess. */
    uint32_t load_start = furi_get_tick();
    uint32_t state =
        scene_manager_get_scene_state(instance->scene_manager, NfcSceneMfClassicDictAttack);
    if(state == DictAttackStateCUIDDictInProgress) {
        size_t cuid_len = 0;
        const uint8_t* cuid = nfc_device_get_uid(instance->nfc_device, &cuid_len);
        FuriString* cuid_dict_path = furi_string_alloc_printf(
            "%s/mf_classic_dict_%08lx.nfc",
            EXT_PATH("nfc/assets"),
            (uint32_t)bit_lib_bytes_to_num_be(cuid + (cuid_len - 4), 4));

        do {
            if(!keys_dict_check_presence(furi_string_get_cstr(cuid_dict_path))) {
                state = DictAttackStateUserDictInProgress;
                break;
            }

            // Manually create KeysDict and scan once to count + populate the key table
            KeysDict* dict = malloc(sizeof(KeysDict));
            Storage* storage = furi_record_open(RECORD_STORAGE);
            dict->stream = buffered_file_stream_alloc(storage);
            dict->key_size = sizeof(MfClassicKey) + 1;
            dict->key_size_symbols = dict->key_size * 2 + 1;
            dict->total_keys = 0;

            if(!buffered_file_stream_open(
                   dict->stream,
                   furi_string_get_cstr(cuid_dict_path),
                   FSAM_READ_WRITE,
                   FSOM_OPEN_EXISTING)) {
                /* The stream was allocated before the open failed, so closing it
                 * without freeing the Stream leaks one per failed open. */
                buffered_file_stream_close(dict->stream);
                stream_free(dict->stream);
                free(dict);
                state = DictAttackStateUserDictInProgress;
                break;
            }

            /* Bitmap of key indices present in the CUID dictionary (256 bits)
             * and the keys themselves, both filled by the single pass below so
             * the dictionary is read once for the whole crack. */
            instance->nfc_dict_context.cuid_key_indices_bitmap = malloc(NFC_CUID_KEY_MAX / 8);
            instance->nfc_dict_context.cuid_keys =
                malloc(NFC_CUID_KEY_MAX * NFC_CUID_KEY_SIZE);
            if((instance->nfc_dict_context.cuid_key_indices_bitmap == NULL) ||
               (instance->nfc_dict_context.cuid_keys == NULL)) {
                /* Out of RAM: report it instead of walking a NULL table. */
                if(instance->nfc_dict_context.cuid_key_indices_bitmap) {
                    free(instance->nfc_dict_context.cuid_key_indices_bitmap);
                    instance->nfc_dict_context.cuid_key_indices_bitmap = NULL;
                }
                if(instance->nfc_dict_context.cuid_keys) {
                    free(instance->nfc_dict_context.cuid_keys);
                    instance->nfc_dict_context.cuid_keys = NULL;
                }
                keys_dict_free(dict);
                state = DictAttackStateUserDictInProgress;
                break;
            }
            memset(instance->nfc_dict_context.cuid_key_indices_bitmap, 0, NFC_CUID_KEY_MAX / 8);
            memset(instance->nfc_dict_context.cuid_keys, 0, NFC_CUID_KEY_MAX * NFC_CUID_KEY_SIZE);

            // Scan dictionary once: count keys, set the bitmap and store the key
            uint8_t key_with_idx[dict->key_size];
            while(keys_dict_get_next_key(dict, key_with_idx, dict->key_size)) {
                uint8_t key_idx = key_with_idx[0];

                instance->nfc_dict_context.cuid_key_indices_bitmap[key_idx / 8] |=
                    (1 << (key_idx % 8));
                memcpy(
                    &instance->nfc_dict_context.cuid_keys[key_idx * NFC_CUID_KEY_SIZE],
                    key_with_idx,
                    NFC_CUID_KEY_SIZE);
                dict->total_keys++;
            }
            keys_dict_rewind(dict);

            if(dict->total_keys == 0) {
                keys_dict_free(dict);
                free(instance->nfc_dict_context.cuid_key_indices_bitmap);
                instance->nfc_dict_context.cuid_key_indices_bitmap = NULL;
                free(instance->nfc_dict_context.cuid_keys);
                instance->nfc_dict_context.cuid_keys = NULL;
                state = DictAttackStateUserDictInProgress;
                break;
            }

            instance->nfc_dict_context.dict = dict;
            dict_attack_set_header(instance->dict_attack, "MF Classic CUID Dictionary");
            instance->nfc_dict_context.current_key_idx = 0; // Initialize key index for CUID mode
        } while(false);

        furi_string_free(cuid_dict_path);
    }
    if(state == DictAttackStateUserDictInProgress) {
        do {
            instance->nfc_dict_context.enhanced_dict = true;

            /* The nested copies of the dictionaries are made by the poller when
             * it opens them, not here: copying both dictionaries on every
             * entry to this scene cost 40-70 KB of file I/O before the first
             * frame of the attack. */

            if(!keys_dict_check_presence(NFC_APP_MF_CLASSIC_DICT_USER_PATH)) {
                state = DictAttackStateSystemDictInProgress;
                break;
            }

            instance->nfc_dict_context.dict = keys_dict_alloc(
                NFC_APP_MF_CLASSIC_DICT_USER_PATH, KeysDictModeOpenAlways, sizeof(MfClassicKey));
            if(keys_dict_get_total_keys(instance->nfc_dict_context.dict) == 0) {
                keys_dict_free(instance->nfc_dict_context.dict);
                /* Same rule as every other free site: a freed handle is NULL,
                 * or a later path can free it a second time. */
                instance->nfc_dict_context.dict = NULL;
                state = DictAttackStateSystemDictInProgress;
                break;
            }

            dict_attack_set_header(instance->dict_attack, "MF Classic User Dictionary");
        } while(false);
    }
    if(state == DictAttackStateSystemDictInProgress) {
        instance->nfc_dict_context.dict = keys_dict_alloc(
            NFC_APP_MF_CLASSIC_DICT_SYSTEM_PATH, KeysDictModeOpenExisting, sizeof(MfClassicKey));
        dict_attack_set_header(instance->dict_attack, "MF Classic System Dictionary");
    }

    instance->nfc_dict_context.dict_keys_total =
        keys_dict_get_total_keys(instance->nfc_dict_context.dict);
    dict_attack_set_total_dict_keys(
        instance->dict_attack, instance->nfc_dict_context.dict_keys_total);
    instance->nfc_dict_context.dict_keys_current = 0;

    dict_attack_set_callback(
        instance->dict_attack, nfc_dict_attack_dict_attack_result_callback, instance);

    instance->nfc_dict_context.load_ms = furi_get_tick() - load_start;
    dict_attack_set_load_time(instance->dict_attack, instance->nfc_dict_context.load_ms);
    fw_diag_log(
        "CR load dict=%ums state=%u keys=%u",
        (unsigned)instance->nfc_dict_context.load_ms,
        (unsigned)state,
        (unsigned)instance->nfc_dict_context.dict_keys_total);

    nfc_scene_mf_classic_dict_attack_update_view(instance);

    scene_manager_set_scene_state(instance->scene_manager, NfcSceneMfClassicDictAttack, state);
}

/* ── Stop and restart ─────────────────────────────────────────────────────
 * A tag that stops answering mid-attack used to leave the poller running, so it
 * re-detected the tag and re-entered the crack on its own: "lost the tag",
 * "crack", "lost the tag" forever. A lost tag now ends the attack here - the
 * poller is stopped and dropped, one screen names the reason, and the only way
 * back in is the user pressing Retry. */
static void nfc_scene_mf_classic_dict_attack_stop(NfcApp* instance) {
    if(instance->poller) {
        nfc_poller_stop(instance->poller);
        nfc_poller_free(instance->poller);
        instance->poller = NULL;
    }
    nfc_blink_stop(instance);
}

static void nfc_scene_mf_classic_dict_attack_start(NfcApp* instance) {
    nfc_scene_mf_classic_dict_attack_stop(instance);
    instance->poller = nfc_poller_alloc(instance->nfc, NfcProtocolMfClassic);
    nfc_poller_start(instance->poller, nfc_dict_attack_worker_callback, instance);
    nfc_blink_read_start(instance);
}

/* Re-run the current dictionary phase while the tag is still answering.
 * The card data already in nfc_device keeps every key and block found so far,
 * so the next pass only re-tries what a transient miss skipped - it never
 * starts over. Bounded by the caller (NFC_CRACK_PASS_MAX passes). */
static void nfc_scene_mf_classic_dict_attack_restart(NfcApp* instance) {
    nfc_scene_mf_classic_dict_attack_stop(instance);
    if(instance->nfc_dict_context.dict) {
        keys_dict_rewind(instance->nfc_dict_context.dict);
    }
    instance->nfc_dict_context.dict_keys_current = 0;
    instance->nfc_dict_context.is_key_attack = false;
    view_dispatcher_switch_to_view(instance->view_dispatcher, NfcViewDictAttack);
    nfc_scene_mf_classic_dict_attack_start(instance);
}

static void nfc_scene_mf_classic_dict_attack_retry_callback(
    GuiButtonType result,
    InputType type,
    void* context) {
    UNUSED(result);
    UNUSED(type);
    furi_assert(context);

    NfcApp* instance = context;
    view_dispatcher_send_custom_event(instance->view_dispatcher, NfcCustomEventDictAttackSkip);
}

/* One defined screen instead of a bounce: the stage that stopped answering,
 * passed in by the caller that already probed, and the way back. It must not
 * probe again - the first probe leaves the PICC ACTIVE, and a second probe asks
 * an ACTIVE card that answers neither REQA nor WUPA, so it would always report
 * "no tag" even when the first probe got a full activation. */
static void nfc_scene_mf_classic_dict_attack_lost_view(NfcApp* instance, NfcDiagStage stage) {
    Widget* widget = instance->widget;

    const char* reason;
    if(stage == NfcDiagStageSelect) {
        /* The tag answers a full activation right after the stop, so it was a
         * slip off the coil, not a dead unit. */
        reason = "the tag slipped\noff the coil:\nhold it still";
    } else {
        reason = nfc_diag_stage_hint(stage);
    }

    widget_reset(widget);
    widget_add_string_element(
        widget, 64, 2, AlignCenter, AlignTop, FontPrimary, "Crack stopped");
    widget_add_string_multiline_element(
        widget, 64, 16, AlignCenter, AlignTop, FontSecondary, reason);
    widget_add_button_element(
        widget,
        GuiButtonTypeCenter,
        "Retry",
        nfc_scene_mf_classic_dict_attack_retry_callback,
        instance);
    view_dispatcher_switch_to_view(instance->view_dispatcher, NfcViewWidget);
}

void nfc_scene_mf_classic_dict_attack_on_enter(void* context) {
    NfcApp* instance = context;
    NfcMfClassicDictAttackContext* mfc_dict = &instance->nfc_dict_context;

    scene_manager_set_scene_state(
        instance->scene_manager, NfcSceneMfClassicDictAttack, DictAttackStateCUIDDictInProgress);

    /* Load first, show second: the dictionary read is the long part of
     * "starting" and used to run behind the previous screen, so pressing Crack
     * looked like it did nothing for the whole load. Put the crack screen up
     * with a "Starting / Loading dictionary" state, then load. */
    mfc_dict->crack_pass = 1;
    mfc_dict->retry_count = 0;
    mfc_dict->retry_max = 0;
    dict_attack_set_starting(instance->dict_attack, true);
    dict_attack_set_load_time(instance->dict_attack, 0);
    dict_attack_set_pass(instance->dict_attack, 1, NFC_CRACK_PASS_MAX);
    dict_attack_set_retry(instance->dict_attack, 0, 0);
    dict_attack_set_card_state(instance->dict_attack, true);
    view_dispatcher_switch_to_view(instance->view_dispatcher, NfcViewDictAttack);

    const uint32_t enter_start = furi_get_tick();
    nfc_scene_mf_classic_dict_attack_prepare_view(instance);
    const uint32_t prep_ms = furi_get_tick() - enter_start;

    dict_attack_set_starting(instance->dict_attack, false);
    nfc_scene_mf_classic_dict_attack_start(instance);

    /* The two halves of the start, measured: the dictionary load above and the
     * poller bring-up that follows (HAL is already up from boot). */
    fw_diag_log(
        "CR start prep=%ums run=%ums",
        (unsigned)prep_ms,
        (unsigned)(furi_get_tick() - enter_start - prep_ms));
}

static void nfc_scene_mf_classic_dict_attack_notify_read(NfcApp* instance) {
    const MfClassicData* mfc_data = nfc_poller_get_data(instance->poller);
    bool is_card_fully_read = mf_classic_is_card_read(mfc_data);
    if(is_card_fully_read) {
        notification_message(instance->notifications, &sequence_success);
    } else {
        notification_message(instance->notifications, &sequence_semi_success);
    }
}

bool nfc_scene_mf_classic_dict_attack_on_event(void* context, SceneManagerEvent event) {
    NfcApp* instance = context;
    bool consumed = false;

    uint32_t state =
        scene_manager_get_scene_state(instance->scene_manager, NfcSceneMfClassicDictAttack);
    if(event.type == SceneManagerEventTypeCustom) {
        if(event.event == NfcCustomEventDictAttackComplete) {
            bool ran_nested_dict = instance->nfc_dict_context.nested_phase !=
                                   MfClassicNestedPhaseNone;
            if(!instance->poller) {
                /* A "complete" queued before the tag-lost stop: the stop
                 * screen owns the flow now, so never restart from a stale
                 * poller event. */
                consumed = true;
            } else if(state == DictAttackStateCUIDDictInProgress) {
                nfc_poller_stop(instance->poller);
                nfc_poller_free(instance->poller);
                /* F2: the handle must not survive its own free, or the
                 * retry helper's if(poller) sees a dangling pointer. */
                instance->poller = NULL;
                keys_dict_free(instance->nfc_dict_context.dict);
                instance->nfc_dict_context.dict = NULL;
                if(instance->nfc_dict_context.cuid_key_indices_bitmap) {
                    free(instance->nfc_dict_context.cuid_key_indices_bitmap);
                    instance->nfc_dict_context.cuid_key_indices_bitmap = NULL;
                }
                if(instance->nfc_dict_context.cuid_keys) {
                    free(instance->nfc_dict_context.cuid_keys);
                    instance->nfc_dict_context.cuid_keys = NULL;
                }
                scene_manager_set_scene_state(
                    instance->scene_manager,
                    NfcSceneMfClassicDictAttack,
                    DictAttackStateUserDictInProgress);
                /* A new phase starts a fresh pass budget. */
                instance->nfc_dict_context.crack_pass = 1;
                dict_attack_set_pass(instance->dict_attack, 1, NFC_CRACK_PASS_MAX);
                dict_attack_set_starting(instance->dict_attack, true);
                nfc_scene_mf_classic_dict_attack_prepare_view(instance);
                dict_attack_set_starting(instance->dict_attack, false);
                instance->poller = nfc_poller_alloc(instance->nfc, NfcProtocolMfClassic);
                nfc_poller_start(instance->poller, nfc_dict_attack_worker_callback, instance);
                consumed = true;
            } else if(state == DictAttackStateUserDictInProgress && !(ran_nested_dict)) {
                nfc_poller_stop(instance->poller);
                nfc_poller_free(instance->poller);
                /* F2: same rule as the CUID phase - a freed handle is NULL. */
                instance->poller = NULL;
                keys_dict_free(instance->nfc_dict_context.dict);
                instance->nfc_dict_context.dict = NULL;
                scene_manager_set_scene_state(
                    instance->scene_manager,
                    NfcSceneMfClassicDictAttack,
                    DictAttackStateSystemDictInProgress);
                instance->nfc_dict_context.crack_pass = 1;
                dict_attack_set_pass(instance->dict_attack, 1, NFC_CRACK_PASS_MAX);
                dict_attack_set_starting(instance->dict_attack, true);
                nfc_scene_mf_classic_dict_attack_prepare_view(instance);
                dict_attack_set_starting(instance->dict_attack, false);
                instance->poller = nfc_poller_alloc(instance->nfc, NfcProtocolMfClassic);
                nfc_poller_start(instance->poller, nfc_dict_attack_worker_callback, instance);
                consumed = true;
            } else {
                const MfClassicData* mfc_data = nfc_poller_get_data(instance->poller);
                bool card_read = mf_classic_is_card_read(mfc_data);
                /* "Failed crack" with the tag still answering: one transient
                 * miss skipped blocks, the tag was never lost. Run this
                 * dictionary phase again - counted, bounded - instead of
                 * leaving the crack with the card still on the coil. The
                 * third case (pass budget spent) and a lost tag keep the
                 * existing screens. */
                if(!card_read && instance->nfc_dict_context.is_card_present &&
                   (instance->nfc_dict_context.crack_pass < NFC_CRACK_PASS_MAX)) {
                    instance->nfc_dict_context.crack_pass++;
                    dict_attack_set_pass(
                        instance->dict_attack,
                        instance->nfc_dict_context.crack_pass,
                        NFC_CRACK_PASS_MAX);
                    fw_diag_log(
                        "CR pass %u/%u read=%u/%u",
                        (unsigned)instance->nfc_dict_context.crack_pass,
                        (unsigned)NFC_CRACK_PASS_MAX,
                        (unsigned)instance->nfc_dict_context.sectors_read,
                        (unsigned)instance->nfc_dict_context.sectors_total);
                    nfc_scene_mf_classic_dict_attack_restart(instance);
                } else {
                    fw_diag_log(
                        "CR done pass=%u read=%u/%u",
                        (unsigned)instance->nfc_dict_context.crack_pass,
                        (unsigned)instance->nfc_dict_context.sectors_read,
                        (unsigned)instance->nfc_dict_context.sectors_total);
                    nfc_scene_mf_classic_dict_attack_notify_read(instance);
                    scene_manager_next_scene(instance->scene_manager, NfcSceneReadSuccess);
                    dolphin_deed(DolphinDeedNfcReadSuccess);
                }
                consumed = true;
            }
        } else if(event.event == NfcCustomEventCardDetected) {
            dict_attack_set_card_state(instance->dict_attack, true);
            consumed = true;
        } else if(event.event == NfcCustomEventCardLost) {
            /* The tag stopped answering mid-attack. Stop the poller first: the
             * probe below has to own the front end, and a running poller owns
             * it too. A lost event is not by itself a removal: a refused auth
             * HALTs the PICC (components/nfc/protocols/mf_classic/mf_classic_poller_i.c:226-228),
             * the poller reports that HALT as CardLost once its bounded
             * activation retries are spent
             * (components/nfc/protocols/mf_classic/mf_classic_poller.c:2384-2400),
             * and the HLTA the protocol layer then sends is intercepted rather
             * than transmitted (components/furi_hal/furi_hal_nfc.c:2996-3008).
             * Classify it on the coil: the probe resets the front end and asks
             * the tag, so a card left in HALT answers here instead of being
             * reported absent. */
            nfc_scene_mf_classic_dict_attack_stop(instance);
            dict_attack_set_card_state(instance->dict_attack, false);

            NfcDiagReport report;
            NfcDiagStage stage = nfc_diag_probe(&report);
            /* An ATQA is proof the tag is on the coil: only a front end that
             * never came up or a short frame the tag ignored means absent. */
            bool tag_on_coil = (stage != NfcDiagStageField) && (stage != NfcDiagStageReqa);

            if(tag_on_coil && (instance->nfc_dict_context.crack_pass < NFC_CRACK_PASS_MAX)) {
                /* The tag answered, so this was the HALT a refused auth leaves
                 * behind, not the user lifting the tag: run this dictionary
                 * phase again, counted on screen, instead of ending the crack.
                 * The card data already in nfc_device keeps every key and
                 * block found so far. */
                instance->nfc_dict_context.crack_pass++;
                dict_attack_set_pass(
                    instance->dict_attack,
                    instance->nfc_dict_context.crack_pass,
                    NFC_CRACK_PASS_MAX);
                dict_attack_set_card_state(instance->dict_attack, true);
                /* The probe found the card, so the worker's "lost" flag is
                 * stale until its next CardDetected. */
                instance->nfc_dict_context.is_card_present = true;
                fw_diag_log(
                    "CR lost=%s pass %u/%u read=%u/%u",
                    nfc_diag_stage_name(stage),
                    (unsigned)instance->nfc_dict_context.crack_pass,
                    (unsigned)NFC_CRACK_PASS_MAX,
                    (unsigned)instance->nfc_dict_context.sectors_read,
                    (unsigned)instance->nfc_dict_context.sectors_total);
                nfc_scene_mf_classic_dict_attack_restart(instance);
            } else {
                /* A silent coil, or the pass budget is spent: one screen names
                 * the stage, and the only way back in is the Retry press. */
                fw_diag_log(
                    "CR stop=%s pass %u/%u",
                    nfc_diag_stage_name(stage),
                    (unsigned)instance->nfc_dict_context.crack_pass,
                    (unsigned)NFC_CRACK_PASS_MAX);
                nfc_scene_mf_classic_dict_attack_lost_view(instance, stage);
            }
            consumed = true;
        } else if(event.event == NfcCustomEventDictAttackDataUpdate) {
            nfc_scene_mf_classic_dict_attack_update_view(instance);
        } else if(event.event == NfcCustomEventDictAttackSkip) {
            if(!instance->poller) {
                /* Retry from the "tag lost" screen. The scene state still
                 * names the dictionary phase, so this restarts that phase -
                 * not the whole flow, and only on the user's press. The crack
                 * view stays on "Lost the tag!" until the poller sees the tag
                 * again. One press, one attempt - never a loop. */
                if(instance->nfc_dict_context.dict) {
                    keys_dict_free(instance->nfc_dict_context.dict);
                    instance->nfc_dict_context.dict = NULL;
                }
                if(instance->nfc_dict_context.cuid_key_indices_bitmap) {
                    free(instance->nfc_dict_context.cuid_key_indices_bitmap);
                    instance->nfc_dict_context.cuid_key_indices_bitmap = NULL;
                }
                if(instance->nfc_dict_context.cuid_keys) {
                    free(instance->nfc_dict_context.cuid_keys);
                    instance->nfc_dict_context.cuid_keys = NULL;
                }
                /* A user press restarts that phase with a fresh pass budget. */
                instance->nfc_dict_context.crack_pass = 1;
                dict_attack_set_pass(instance->dict_attack, 1, NFC_CRACK_PASS_MAX);
                dict_attack_set_retry(instance->dict_attack, 0, 0);
                dict_attack_set_starting(instance->dict_attack, true);
                nfc_scene_mf_classic_dict_attack_prepare_view(instance);
                dict_attack_set_starting(instance->dict_attack, false);
                view_dispatcher_switch_to_view(instance->view_dispatcher, NfcViewDictAttack);
                nfc_scene_mf_classic_dict_attack_start(instance);
                consumed = true;
            } else {
                const MfClassicData* mfc_data = nfc_poller_get_data(instance->poller);
                nfc_device_set_data(instance->nfc_device, NfcProtocolMfClassic, mfc_data);
                bool ran_nested_dict = instance->nfc_dict_context.nested_phase !=
                                       MfClassicNestedPhaseNone;
                if(state == DictAttackStateCUIDDictInProgress) {
                    if(instance->nfc_dict_context.is_card_present) {
                        nfc_poller_stop(instance->poller);
                        nfc_poller_free(instance->poller);
                        instance->poller = NULL;
                        keys_dict_free(instance->nfc_dict_context.dict);
                        instance->nfc_dict_context.dict = NULL;
                        if(instance->nfc_dict_context.cuid_key_indices_bitmap) {
                            free(instance->nfc_dict_context.cuid_key_indices_bitmap);
                            instance->nfc_dict_context.cuid_key_indices_bitmap = NULL;
                        }
                        if(instance->nfc_dict_context.cuid_keys) {
                            free(instance->nfc_dict_context.cuid_keys);
                            instance->nfc_dict_context.cuid_keys = NULL;
                        }
                        scene_manager_set_scene_state(
                            instance->scene_manager,
                            NfcSceneMfClassicDictAttack,
                            DictAttackStateUserDictInProgress);
                        instance->nfc_dict_context.crack_pass = 1;
                        dict_attack_set_pass(instance->dict_attack, 1, NFC_CRACK_PASS_MAX);
                        dict_attack_set_starting(instance->dict_attack, true);
                        nfc_scene_mf_classic_dict_attack_prepare_view(instance);
                        dict_attack_set_starting(instance->dict_attack, false);
                        nfc_scene_mf_classic_dict_attack_start(instance);
                    } else {
                        nfc_scene_mf_classic_dict_attack_notify_read(instance);
                        scene_manager_next_scene(instance->scene_manager, NfcSceneReadSuccess);
                        dolphin_deed(DolphinDeedNfcReadSuccess);
                    }
                    consumed = true;
                } else if(state == DictAttackStateUserDictInProgress && !(ran_nested_dict)) {
                    if(instance->nfc_dict_context.is_card_present) {
                        nfc_poller_stop(instance->poller);
                        nfc_poller_free(instance->poller);
                        instance->poller = NULL;
                        keys_dict_free(instance->nfc_dict_context.dict);
                        instance->nfc_dict_context.dict = NULL;
                        scene_manager_set_scene_state(
                            instance->scene_manager,
                            NfcSceneMfClassicDictAttack,
                            DictAttackStateSystemDictInProgress);
                        instance->nfc_dict_context.crack_pass = 1;
                        dict_attack_set_pass(instance->dict_attack, 1, NFC_CRACK_PASS_MAX);
                        dict_attack_set_starting(instance->dict_attack, true);
                        nfc_scene_mf_classic_dict_attack_prepare_view(instance);
                        dict_attack_set_starting(instance->dict_attack, false);
                        nfc_scene_mf_classic_dict_attack_start(instance);
                    } else {
                        nfc_scene_mf_classic_dict_attack_notify_read(instance);
                        scene_manager_next_scene(instance->scene_manager, NfcSceneReadSuccess);
                        dolphin_deed(DolphinDeedNfcReadSuccess);
                    }
                    consumed = true;
                } else {
                    nfc_scene_mf_classic_dict_attack_notify_read(instance);
                    scene_manager_next_scene(instance->scene_manager, NfcSceneReadSuccess);
                    dolphin_deed(DolphinDeedNfcReadSuccess);
                    consumed = true;
                }
            }
        }
    } else if(event.type == SceneManagerEventTypeBack) {
        scene_manager_next_scene(instance->scene_manager, NfcSceneExitConfirm);
        consumed = true;
    }
    return consumed;
}

void nfc_scene_mf_classic_dict_attack_on_exit(void* context) {
    NfcApp* instance = context;

    /* NULL-safe: the tag-lost stop may already have dropped the poller. */
    nfc_scene_mf_classic_dict_attack_stop(instance);

    dict_attack_reset(instance->dict_attack);
    scene_manager_set_scene_state(
        instance->scene_manager, NfcSceneMfClassicDictAttack, DictAttackStateCUIDDictInProgress);

    if(instance->nfc_dict_context.dict) {
        keys_dict_free(instance->nfc_dict_context.dict);
        instance->nfc_dict_context.dict = NULL;
    }

    // Free CUID bitmap and key table if allocated
    if(instance->nfc_dict_context.cuid_key_indices_bitmap) {
        free(instance->nfc_dict_context.cuid_key_indices_bitmap);
        instance->nfc_dict_context.cuid_key_indices_bitmap = NULL;
    }
    if(instance->nfc_dict_context.cuid_keys) {
        free(instance->nfc_dict_context.cuid_keys);
        instance->nfc_dict_context.cuid_keys = NULL;
    }

    instance->nfc_dict_context.current_sector = 0;
    instance->nfc_dict_context.sectors_total = 0;
    instance->nfc_dict_context.sectors_read = 0;
    instance->nfc_dict_context.keys_found = 0;
    instance->nfc_dict_context.dict_keys_total = 0;
    instance->nfc_dict_context.dict_keys_current = 0;
    instance->nfc_dict_context.is_key_attack = false;
    instance->nfc_dict_context.key_attack_current_sector = 0;
    instance->nfc_dict_context.is_card_present = false;
    instance->nfc_dict_context.nested_phase = MfClassicNestedPhaseNone;
    instance->nfc_dict_context.prng_type = MfClassicPrngTypeUnknown;
    instance->nfc_dict_context.backdoor = MfClassicBackdoorUnknown;
    instance->nfc_dict_context.nested_target_key = 0;
    instance->nfc_dict_context.msb_count = 0;
    instance->nfc_dict_context.enhanced_dict = false;
    instance->nfc_dict_context.current_key_idx = 0;
    instance->nfc_dict_context.crack_pass = 1;
    instance->nfc_dict_context.retry_count = 0;
    instance->nfc_dict_context.retry_max = 0;
    instance->nfc_dict_context.load_ms = 0;
    instance->nfc_dict_context.starting = false;

    // Clean up temporary files used for nested dictionary attack
    if(keys_dict_check_presence(NFC_APP_MF_CLASSIC_DICT_USER_NESTED_PATH)) {
        storage_common_remove(instance->storage, NFC_APP_MF_CLASSIC_DICT_USER_NESTED_PATH);
    }
    if(keys_dict_check_presence(NFC_APP_MF_CLASSIC_DICT_SYSTEM_NESTED_PATH)) {
        storage_common_remove(instance->storage, NFC_APP_MF_CLASSIC_DICT_SYSTEM_NESTED_PATH);
    }

    /* The tag-lost stop may have left its own screen in the widget. */
    widget_reset(instance->widget);
    nfc_blink_stop(instance);
}
