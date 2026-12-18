#include "../subghz_i.h"

#include <dolphin/dolphin.h>

static void subghz_scene_lora_callback(SubGhzCustomEvent event, void* context) {
    furi_assert(context);
    SubGhz* subghz = context;
    view_dispatcher_send_custom_event(subghz->view_dispatcher, event);
}

void subghz_scene_lora_on_enter(void* context) {
    SubGhz* subghz = context;

    /* One radio, one owner: park whatever the preset path was doing before the
     * LoRa engine takes the chip. txrx rebuilds its GFSK preset on the next
     * rx_start / tx_start call, so nothing has to be restored by hand here. */
    subghz_txrx_stop(subghz->txrx);

    subghz_lora_set_callback(subghz->subghz_lora, subghz_scene_lora_callback, subghz);
    subghz_lora_start(subghz->subghz_lora);

    view_dispatcher_switch_to_view(subghz->view_dispatcher, SubGhzViewIdLora);
}

bool subghz_scene_lora_on_event(void* context, SceneManagerEvent event) {
    SubGhz* subghz = context;

    if(event.type == SceneManagerEventTypeCustom) {
        if(event.event == SubGhzCustomEventViewLoraBack) {
            scene_manager_search_and_switch_to_previous_scene(
                subghz->scene_manager, SubGhzSceneStart);
            return true;
        }
    }

    return false;
}

void subghz_scene_lora_on_exit(void* context) {
    SubGhz* subghz = context;

    /* stop() joins the worker, which parks the radio in standby on its way out:
     * no carrier and no receive left armed when the scene closes. */
    subghz_lora_stop(subghz->subghz_lora);
}
