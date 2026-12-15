#include "../nfc_magic_app_i.h"
#include <furi_hal_nfc.h>
#include <string.h>

enum {
    NfcMagicSceneWriteStateCardSearch,
    NfcMagicSceneWriteStateCardFound,
};

NfcCommand nfc_magic_scene_write_gen1_poller_callback(Gen1aPollerEvent event, void* context) {
    NfcMagicApp* instance = context;
    furi_assert(event.data);

    NfcCommand command = NfcCommandContinue;

    if(event.type == Gen1aPollerEventTypeDetected) {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventCardDetected);
    } else if(event.type == Gen1aPollerEventTypeRequestMode) {
        event.data->request_mode.mode = Gen1aPollerModeWrite;
    } else if(event.type == Gen1aPollerEventTypeRequestDataToWrite) {
        const MfClassicData* mfc_data =
            nfc_device_get_data(instance->source_dev, NfcProtocolMfClassic);
        event.data->data_to_write.mfc_data = mfc_data;
    } else if(event.type == Gen1aPollerEventTypeSuccess) {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventWorkerSuccess);
        command = NfcCommandStop;
    } else if(event.type == Gen1aPollerEventTypeFail) {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventWorkerFail);
        command = NfcCommandStop;
    }

    return command;
}

NfcCommand nfc_magic_scene_write_gen2_poller_callback(Gen2PollerEvent event, void* context) {
    NfcMagicApp* instance = context;
    furi_assert(event.data);

    NfcCommand command = NfcCommandContinue;

    if(event.type == Gen2PollerEventTypeDetected) {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventCardDetected);
    } else if(event.type == Gen2PollerEventTypeRequestMode) {
        event.data->poller_mode.mode = Gen2PollerModeWrite;
    } else if(event.type == Gen2PollerEventTypeRequestDataToWrite) {
        const MfClassicData* mfc_data =
            nfc_device_get_data(instance->source_dev, NfcProtocolMfClassic);
        event.data->data_to_write.mfc_data = mfc_data;
    } else if(event.type == Gen2PollerEventTypeRequestTargetData) {
        const MfClassicData* mfc_data =
            nfc_device_get_data(instance->target_dev, NfcProtocolMfClassic);
        event.data->target_data.mfc_data = mfc_data;
    } else if(event.type == Gen2PollerEventTypeSuccess) {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventWorkerSuccess);
        command = NfcCommandStop;
    } else if(event.type == Gen2PollerEventTypePartial) {
        instance->gen2_partial_blocks_total = event.data->partial.blocks_total;
        instance->gen2_partial_failed_count = event.data->partial.failed_count;
        memcpy(
            instance->gen2_partial_failed_bitmap,
            event.data->partial.failed_bitmap,
            sizeof(instance->gen2_partial_failed_bitmap));
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventWorkerPartial);
        command = NfcCommandStop;
    } else if(event.type == Gen2PollerEventTypeFail) {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventWorkerFail);
        command = NfcCommandStop;
    }

    return command;
}

NfcCommand nfc_magic_scene_write_gen4_poller_callback(Gen4PollerEvent event, void* context) {
    NfcMagicApp* instance = context;
    furi_assert(event.data);

    NfcCommand command = NfcCommandContinue;

    if(event.type == Gen4PollerEventTypeCardDetected) {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventCardDetected);
    } else if(event.type == Gen4PollerEventTypeRequestMode) {
        event.data->request_mode.mode = Gen4PollerModeWrite;
    } else if(event.type == Gen4PollerEventTypeRequestDataToWrite) {
        NfcProtocol protocol = nfc_device_get_protocol(instance->source_dev);
        event.data->request_data.protocol = protocol;
        event.data->request_data.data = nfc_device_get_data(instance->source_dev, protocol);
    } else if(event.type == Gen4PollerEventTypeSuccess) {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventWorkerSuccess);
        command = NfcCommandStop;
    } else if(event.type == Gen4PollerEventTypeFail) {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventWorkerFail);
        command = NfcCommandStop;
    }

    return command;
}

NfcCommand
    nfc_magic_scene_write_uscuid_ul_poller_callback(UscuidUlPollerEvent event, void* context) {
    NfcMagicApp* instance = context;
    furi_assert(event.data);

    NfcCommand command = NfcCommandContinue;

    if(event.type == UscuidUlPollerEventTypeDetected) {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventCardDetected);
    } else if(event.type == UscuidUlPollerEventTypeRequestMode) {
        event.data->poller_mode.mode = instance->uscuid_ul_is_wipe_mode ? UscuidUlPollerModeWipe :
                                                                          UscuidUlPollerModeWrite;
    } else if(event.type == UscuidUlPollerEventTypeRequestDataToWrite) {
        event.data->data_to_write.data =
            nfc_device_get_data(instance->source_dev, NfcProtocolMfUltralight);
    } else if(event.type == UscuidUlPollerEventTypeWriteProgress) {
        instance->write_progress_current = event.data->write_progress.pages_written;
        instance->write_progress_total = event.data->write_progress.pages_total;
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventWorkerProgress);
    } else if(event.type == UscuidUlPollerEventTypeSuccess) {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventWorkerSuccess);
        command = NfcCommandStop;
    } else if(event.type == UscuidUlPollerEventTypePartial) {
        instance->write_progress_current = event.data->partial.pages_written;
        instance->write_progress_total = event.data->partial.pages_total;
        instance->write_failed_count = event.data->partial.failed_count;
        memcpy(
            instance->write_failed_bitmap,
            event.data->partial.failed_bitmap,
            sizeof(instance->write_failed_bitmap));
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventWorkerPartial);
        command = NfcCommandStop;
    } else if(event.type == UscuidUlPollerEventTypeFail) {
        instance->write_progress_current = event.data->fail.pages_written;
        instance->write_progress_total = event.data->fail.pages_total;
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventWorkerFail);
        command = NfcCommandStop;
    } else if(event.type == UscuidUlPollerEventTypeAuthFailed) {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventWorkerAuthFail);
        command = NfcCommandStop;
    }

    return command;
}

static void nfc_magic_scene_write_setup_view(NfcMagicApp* instance) {
    Popup* popup = instance->popup;
    popup_reset(popup);
    uint32_t state = scene_manager_get_scene_state(instance->scene_manager, NfcMagicSceneWrite);

    if(state == NfcMagicSceneWriteStateCardSearch) {
        popup_set_icon(instance->popup, 0, 8, &I_NFC_manual_60x50);
        popup_set_text(
            instance->popup, "Apply the\nsame card\nto the back", 128, 32, AlignRight, AlignCenter);
    } else {
        popup_set_icon(popup, 12, 23, &I_Loading_24);
        popup_set_header(
            popup,
            instance->uscuid_ul_is_wipe_mode ? "Wiping\nDon't move..." : "Writing\nDon't move...",
            52,
            32,
            AlignLeft,
            AlignCenter);
    }

    view_dispatcher_switch_to_view(instance->view_dispatcher, NfcMagicAppViewPopup);
}

static bool cuid_std_write_block_with_candidates(
    Nfc* nfc,
    const MfClassicData* src,
    uint8_t sector,
    uint8_t block_num,
    bool prefer_src_keys) {
    MfClassicKey default_key;
    memset(default_key.data, 0xFF, sizeof(default_key.data));
    MfClassicBlock blk;
    memcpy(blk.data, src->block[block_num].data, sizeof(blk.data));

    const MfClassicSectorTrailer* trailer = mf_classic_get_sector_trailer_by_sector(src, sector);
    bool has_a = mf_classic_is_key_found(src, sector, MfClassicKeyTypeA);
    bool has_b = mf_classic_is_key_found(src, sector, MfClassicKeyTypeB);

    if(prefer_src_keys) {
        if(has_a &&
           mf_classic_poller_sync_write_block(
               nfc, block_num, (MfClassicKey*)&trailer->key_a, MfClassicKeyTypeA, &blk) ==
               MfClassicErrorNone) {
            return true;
        }
        if(has_b &&
           mf_classic_poller_sync_write_block(
               nfc, block_num, (MfClassicKey*)&trailer->key_b, MfClassicKeyTypeB, &blk) ==
               MfClassicErrorNone) {
            return true;
        }
    }

    if(mf_classic_poller_sync_write_block(
           nfc, block_num, &default_key, MfClassicKeyTypeA, &blk) == MfClassicErrorNone) {
        return true;
    }
    if(mf_classic_poller_sync_write_block(
           nfc, block_num, &default_key, MfClassicKeyTypeB, &blk) == MfClassicErrorNone) {
        return true;
    }

    if(!prefer_src_keys) {
        if(has_a &&
           mf_classic_poller_sync_write_block(
               nfc, block_num, (MfClassicKey*)&trailer->key_a, MfClassicKeyTypeA, &blk) ==
               MfClassicErrorNone) {
            return true;
        }
        if(has_b &&
           mf_classic_poller_sync_write_block(
               nfc, block_num, (MfClassicKey*)&trailer->key_b, MfClassicKeyTypeB, &blk) ==
               MfClassicErrorNone) {
            return true;
        }
    }
    return false;
}

static int32_t nfc_magic_cuid_std_write_worker(void* context) {
    NfcMagicApp* instance = context;
    const MfClassicData* src = nfc_device_get_data(instance->source_dev, NfcProtocolMfClassic);
    if(!src) {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventWorkerFail);
        return 0;
    }

    while(!instance->cuid_std_stop) {
        NfcPoller* poller = nfc_poller_alloc(instance->nfc, NfcProtocolIso14443_3a);
        bool detected = nfc_poller_detect(poller);
        nfc_poller_free(poller);
        if(detected) break;
        furi_delay_ms(50);
    }

    if(instance->cuid_std_stop) return 0;

    view_dispatcher_send_custom_event(
        instance->view_dispatcher, NfcMagicCustomEventCardDetected);

    uint8_t total_sectors = mf_classic_get_total_sectors_num(src->type);
    uint16_t total_blocks = mf_classic_get_total_block_num(src->type);
    uint16_t written = 0;
    uint16_t failed = 0;
    uint16_t succeeded = 0;

    instance->gen2_partial_blocks_total = total_blocks;
    instance->gen2_partial_failed_count = 0;
    memset(instance->gen2_partial_failed_bitmap, 0, sizeof(instance->gen2_partial_failed_bitmap));
    instance->write_progress_total = total_blocks;

    /* Step 1: Write block 0 first (acts as CUID pre-check; abort before touching other blocks). */
    bool blk0_ok = cuid_std_write_block_with_candidates(instance->nfc, src, 0, 0, false);
    if(blk0_ok && !instance->cuid_std_stop) {
        /* Step 2: Re-activate tag so PN532 adopts the new UID, then verify block 0. */
        furi_hal_nfc_low_power_mode_start();
        furi_delay_ms(30);
        furi_hal_nfc_low_power_mode_stop();

        MfClassicBlock verify_blk;
        MfClassicKey default_key;
        memset(default_key.data, 0xFF, sizeof(default_key.data));
        const MfClassicSectorTrailer* t0 = mf_classic_get_sector_trailer_by_sector(src, 0);
        bool read_ok = false;
        if(mf_classic_poller_sync_read_block(
               instance->nfc, 0, &default_key, MfClassicKeyTypeA, &verify_blk) ==
           MfClassicErrorNone) {
            read_ok = true;
        } else if(
            mf_classic_poller_sync_read_block(
                instance->nfc, 0, &default_key, MfClassicKeyTypeB, &verify_blk) ==
            MfClassicErrorNone) {
            read_ok = true;
        } else if(
            mf_classic_is_key_found(src, 0, MfClassicKeyTypeA) &&
            mf_classic_poller_sync_read_block(
                instance->nfc, 0, (MfClassicKey*)&t0->key_a, MfClassicKeyTypeA, &verify_blk) ==
                MfClassicErrorNone) {
            read_ok = true;
        } else if(
            mf_classic_is_key_found(src, 0, MfClassicKeyTypeB) &&
            mf_classic_poller_sync_read_block(
                instance->nfc, 0, (MfClassicKey*)&t0->key_b, MfClassicKeyTypeB, &verify_blk) ==
                MfClassicErrorNone) {
            read_ok = true;
        }
        if(!read_ok || memcmp(verify_blk.data, src->block[0].data, 16) != 0) {
            blk0_ok = false;
        }
    }

    if(instance->cuid_std_stop) return 0;

    if(!blk0_ok) {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventWorkerFail);
        return 0;
    }

    written = 1;
    succeeded = 1;
    instance->write_progress_current = written;
    view_dispatcher_send_custom_event(
        instance->view_dispatcher, NfcMagicCustomEventWorkerProgress);

    /* Step 3: Write blocks 1..N-1 using the newly activated UID. */
    for(uint8_t s = 0; s < total_sectors && !instance->cuid_std_stop; s++) {
        uint8_t first_blk = mf_classic_get_first_block_num_of_sector(s);
        uint8_t blk_cnt = mf_classic_get_blocks_num_in_sector(s);
        for(uint8_t i = 0; i < blk_cnt && !instance->cuid_std_stop; i++) {
            uint8_t blk_num = first_blk + i;
            if(blk_num == 0) continue;
            bool skip_unread = !mf_classic_is_block_read(src, blk_num);
            if(!skip_unread && mf_classic_is_sector_trailer(blk_num) &&
               (!mf_classic_is_key_found(src, s, MfClassicKeyTypeA) ||
                !mf_classic_is_key_found(src, s, MfClassicKeyTypeB))) {
                skip_unread = true;
            }
            if(skip_unread ||
               !cuid_std_write_block_with_candidates(instance->nfc, src, s, blk_num, false)) {
                failed++;
                if(blk_num / 8 < sizeof(instance->gen2_partial_failed_bitmap)) {
                    instance->gen2_partial_failed_bitmap[blk_num / 8] |= (1U << (blk_num % 8));
                }
            } else {
                succeeded++;
            }
            written++;
            instance->write_progress_current = written;
            view_dispatcher_send_custom_event(
                instance->view_dispatcher, NfcMagicCustomEventWorkerProgress);
        }
    }

    if(instance->cuid_std_stop) return 0;

    instance->gen2_partial_failed_count = failed;
    if(failed == 0) {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventWorkerSuccess);
    } else if(succeeded > 0) {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventWorkerPartial);
    } else {
        view_dispatcher_send_custom_event(
            instance->view_dispatcher, NfcMagicCustomEventWorkerFail);
    }
    return 0;
}

void nfc_magic_scene_write_on_enter(void* context) {
    NfcMagicApp* instance = context;

    instance->write_progress_current = 0;
    instance->write_progress_total = 0;
    instance->write_failed_count = 0;

    scene_manager_set_scene_state(
        instance->scene_manager, NfcMagicSceneWrite, NfcMagicSceneWriteStateCardSearch);
    nfc_magic_scene_write_setup_view(instance);

    nfc_magic_app_blink_start(instance);

    if(instance->protocol == NfcMagicProtocolGen1) {
        instance->gen1a_poller = gen1a_poller_alloc(instance->nfc);
        gen1a_poller_start(
            instance->gen1a_poller, nfc_magic_scene_write_gen1_poller_callback, instance);
    } else if(instance->protocol == NfcMagicProtocolGen2) {
        instance->gen2_poller = gen2_poller_alloc(instance->nfc);
        gen2_poller_start(
            instance->gen2_poller, nfc_magic_scene_write_gen2_poller_callback, instance);
    } else if(instance->cuid_std_mode) {
        instance->cuid_std_stop = false;
        instance->cuid_std_worker = furi_thread_alloc_ex(
            "NfcMagicCuidStd", 4096, nfc_magic_cuid_std_write_worker, instance);
        furi_thread_start(instance->cuid_std_worker);
    } else if(instance->protocol == NfcMagicProtocolClassic) {
        instance->gen2_poller = gen2_poller_alloc(instance->nfc);
        gen2_poller_start(
            instance->gen2_poller, nfc_magic_scene_write_gen2_poller_callback, instance);
    } else if(
        instance->protocol == NfcMagicProtocolUscuidUl ||
        instance->protocol == NfcMagicProtocolUscuidUlNotDetected) {
        instance->uscuid_ul_poller = uscuid_ul_poller_alloc(instance->nfc);
        // Pick the write transport from detection: direct (CUID/ATS) vs backdoor wakeup.
        // A not-detected tag has zeroed data (wakeup None) -> the direct engine.
        uscuid_ul_poller_set_wakeup(instance->uscuid_ul_poller, instance->uscuid_ul_data.wakeup);
        if(instance->uscuid_ul_password_set) {
            // Authenticate before writes so protected pages on a genuine/ATS tag are writable.
            uscuid_ul_poller_set_password(
                instance->uscuid_ul_poller, instance->uscuid_ul_password);
        }
        uscuid_ul_poller_start(
            instance->uscuid_ul_poller, nfc_magic_scene_write_uscuid_ul_poller_callback, instance);
    } else {
        instance->gen4_poller = gen4_poller_alloc(instance->nfc);
        gen4_poller_set_password(instance->gen4_poller, instance->gen4_password);
        gen4_poller_start(
            instance->gen4_poller, nfc_magic_scene_write_gen4_poller_callback, instance);
    }
}

bool nfc_magic_scene_write_on_event(void* context, SceneManagerEvent event) {
    NfcMagicApp* instance = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeCustom) {
        if(event.event == NfcMagicCustomEventCardDetected) {
            scene_manager_set_scene_state(
                instance->scene_manager, NfcMagicSceneWrite, NfcMagicSceneWriteStateCardFound);
            nfc_magic_scene_write_setup_view(instance);
            consumed = true;
        } else if(event.event == NfcMagicCustomEventCardLost) {
            scene_manager_set_scene_state(
                instance->scene_manager, NfcMagicSceneWrite, NfcMagicSceneWriteStateCardSearch);
            nfc_magic_scene_write_setup_view(instance);
            consumed = true;
        } else if(event.event == NfcMagicCustomEventWorkerProgress) {
            // Live "Writing X/N" while the USCUID-UL poller advances page by page.
            snprintf(
                instance->text_store,
                sizeof(instance->text_store),
                "%s\n%u / %u",
                instance->uscuid_ul_is_wipe_mode ? "Wiping" : "Writing",
                instance->write_progress_current,
                instance->write_progress_total);
            popup_set_header(
                instance->popup, instance->text_store, 52, 32, AlignLeft, AlignCenter);
            consumed = true;
        } else if(event.event == NfcMagicCustomEventWorkerSuccess) {
            scene_manager_next_scene(instance->scene_manager, NfcMagicSceneSuccess);
            consumed = true;
        } else if(event.event == NfcMagicCustomEventWorkerPartial) {
            // Gen2/Classic clone uses the shared per-block partial screen; USCUID-UL has its own.
            if(instance->protocol == NfcMagicProtocolGen2 ||
               instance->protocol == NfcMagicProtocolClassic) {
                scene_manager_next_scene(instance->scene_manager, NfcMagicSceneGen2WipePartial);
            } else {
                scene_manager_next_scene(instance->scene_manager, NfcMagicSceneUscuidUlPartial);
            }
            consumed = true;
        } else if(event.event == NfcMagicCustomEventWorkerAuthFail) {
            scene_manager_next_scene(instance->scene_manager, NfcMagicSceneUscuidUlAuthFail);
            consumed = true;
        } else if(event.event == NfcMagicCustomEventWorkerFail) {
            scene_manager_next_scene(instance->scene_manager, NfcMagicSceneWriteFail);
            consumed = true;
        }
    }

    return consumed;
}

void nfc_magic_scene_write_on_exit(void* context) {
    NfcMagicApp* instance = context;

    if(instance->protocol == NfcMagicProtocolGen1) {
        gen1a_poller_stop(instance->gen1a_poller);
        gen1a_poller_free(instance->gen1a_poller);
    } else if(instance->cuid_std_mode) {
        if(instance->cuid_std_worker) {
            instance->cuid_std_stop = true;
            furi_thread_join(instance->cuid_std_worker);
            furi_thread_free(instance->cuid_std_worker);
            instance->cuid_std_worker = NULL;
        }
    } else if(
        instance->protocol == NfcMagicProtocolGen2 ||
        instance->protocol == NfcMagicProtocolClassic) {
        gen2_poller_stop(instance->gen2_poller);
        gen2_poller_free(instance->gen2_poller);
    } else if(instance->protocol == NfcMagicProtocolGen4) {
        gen4_poller_stop(instance->gen4_poller);
        gen4_poller_free(instance->gen4_poller);
    } else if(
        instance->protocol == NfcMagicProtocolUscuidUl ||
        instance->protocol == NfcMagicProtocolUscuidUlNotDetected) {
        uscuid_ul_poller_stop(instance->uscuid_ul_poller);
        uscuid_ul_poller_free(instance->uscuid_ul_poller);
    }
    scene_manager_set_scene_state(
        instance->scene_manager, NfcMagicSceneWrite, NfcMagicSceneWriteStateCardSearch);
    // Clear view
    popup_reset(instance->popup);

    nfc_magic_app_blink_stop(instance);
}
