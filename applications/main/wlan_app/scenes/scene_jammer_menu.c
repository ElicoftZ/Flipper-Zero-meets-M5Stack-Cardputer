#include "../wlan_app.h"
#include "../wlan_jammer.h"

#include <stdio.h>

enum JammerMenuIndex {
    JammerMenuSourceS3,
    JammerMenuSourceC5,
    JammerMenuTarget,
    JammerMenuStrategy,
    JammerMenuPower,
    JammerMenuChannel,
    JammerMenuLink,
    JammerMenuStart,
};

static void wlan_app_scene_jammer_menu_rebuild(WlanApp* app);

static uint32_t jammer_menu_state(const WlanJammer* jam) {
    return (uint32_t)jam->source | ((uint32_t)jam->target << 1) |
           ((uint32_t)jam->strategy << 4) | ((uint32_t)jam->pa << 6) |
           ((uint32_t)jam->channel << 8) |
           (jam->c5_present ? (1u << 16) : 0) |
           (jam->c5_info.bus_ok ? (1u << 17) : 0) |
           ((uint32_t)jam->c5_info.ack_count << 18);
}

/* One line that says what the Grove bus actually sees. */
static void jammer_link_label(const WlanJammer* jam, char* out, size_t sz) {
    const WlanJammerC5Info* info = &jam->c5_info;

    if(!info->bus_ok) {
        snprintf(out, sz, "C5 link: bus error");
        return;
    }
    if(info->present) {
        if(info->ack_count > 1) {
            snprintf(out, sz, "C5 link: v%02X  %u dev", info->version, info->ack_count);
        } else {
            snprintf(out, sz, "C5 link: v%02X  OK", info->version);
        }
        return;
    }
    if(!info->scanned) {
        snprintf(out, sz, "C5 link: not probed");
    } else if(info->ack_count == 0) {
        snprintf(out, sz, "C5 link: nothing on bus");
    } else if(info->ack_addr[0] == BOARD_NFC_I2C_ADDR) {
        /* The RFID2/PN532 answers, the C5 does not: chip-side problem. */
        snprintf(out, sz, "C5 link: no answer (RFID2)");
    } else {
        snprintf(out, sz, "C5 link: no answer %02X", info->ack_addr[0]);
    }
}

static void jammer_menu_cb(void* context, uint32_t index) {
    WlanApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, index);
}

static void wlan_app_scene_jammer_menu_rebuild(WlanApp* app) {
    WlanJammer* jam = &app->jammer;
    char label[56];

    const uint32_t selected = submenu_get_selected_item(app->submenu);

    submenu_reset(app->submenu);
    submenu_set_header_centered(app->submenu, "WiFi Jammer");

    /* The S3 is the primary source and always available. */
    snprintf(label, sizeof(label), "Source: Cardputer S3%s",
             jam->source == WJ_SRC_S3 ? "  *" : "");
    submenu_add_item(app->submenu, label, JammerMenuSourceS3, jammer_menu_cb, app);

    /* The C5 row exists always so the order never shifts; it only selects
       while the Grove link answers. */
    snprintf(label, sizeof(label), "Source: ESP32-C5%s",
             (jam->source == WJ_SRC_C5) ? "  *" : "");
    submenu_add_lockable_item(
        app->submenu,
        jam->c5_present ? label : "Source: ESP32-C5 absent",
        JammerMenuSourceC5,
        jammer_menu_cb,
        app,
        !jam->c5_present,
        "Plug the C5 into Grove\nSDA=2 SCL=1 addr 0x42");

    snprintf(label, sizeof(label), "Target: %s", wlan_jammer_target_name(jam->target));
    submenu_add_item(app->submenu, label, JammerMenuTarget, jammer_menu_cb, app);

    snprintf(label, sizeof(label), "Strategy: %s", wlan_jammer_strategy_name(jam->strategy));
    submenu_add_item(app->submenu, label, JammerMenuStrategy, jammer_menu_cb, app);

    snprintf(label, sizeof(label), "Power: %s", wlan_jammer_pa_name(jam->pa));
    submenu_add_item(app->submenu, label, JammerMenuPower, jammer_menu_cb, app);

    if(jam->target == WJ_TARGET_ALL) {
        /* All-band drives two HT40 carriers of its own; a fixed primary
           channel would replace the sweep with a park. */
        submenu_add_lockable_item(
            app->submenu,
            "Channel: ALL-BAND",
            JammerMenuChannel,
            jammer_menu_cb,
            app,
            true,
            "All-band sweeps ch1/ch9\ntwo 40 MHz carriers");
    } else if(jam->channel == 0) {
        submenu_add_item(app->submenu, "Channel: HOP", JammerMenuChannel, jammer_menu_cb, app);
    } else {
        snprintf(
            label,
            sizeof(label),
            "Channel: %u %s",
            jam->channel,
            jam->channel >= 36 ? "5G" : "2.4G");
        submenu_add_item(app->submenu, label, JammerMenuChannel, jammer_menu_cb, app);
    }

    jammer_link_label(jam, label, sizeof(label));
    submenu_add_item(app->submenu, label, JammerMenuLink, jammer_menu_cb, app);

    submenu_add_separator(app->submenu);
    submenu_add_item_centered(app->submenu, "Start jamming", JammerMenuStart, jammer_menu_cb, app);

    submenu_set_selected_item(app->submenu, selected);

    jam->menu_state = jammer_menu_state(jam);
}

void wlan_app_scene_jammer_menu_on_enter(void* context) {
    WlanApp* app = context;

    wlan_jammer_detect(&app->jammer);
    app->jammer.menu_state = 0xFFFFFFFFu; /* force the first build */
    wlan_app_scene_jammer_menu_rebuild(app);

    view_dispatcher_switch_to_view(app->view_dispatcher, WlanAppViewSubmenu);
}

bool wlan_app_scene_jammer_menu_on_event(void* context, SceneManagerEvent event) {
    WlanApp* app = context;
    WlanJammer* jam = &app->jammer;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeCustom) {
        switch(event.event) {
        case JammerMenuSourceS3:
            jam->source = WJ_SRC_S3;
            jam->band = WJ_BAND_24;
            /* A 5 GHz pick cannot survive a switch to the 2.4 GHz radio. */
            if(jam->channel > 13) jam->channel = 0;
            wlan_app_scene_jammer_menu_rebuild(app);
            consumed = true;
            break;
        case JammerMenuSourceC5:
            if(jam->c5_present) {
                jam->source = WJ_SRC_C5;
                jam->band = (jam->channel >= 36) ? WJ_BAND_5G : WJ_BAND_24;
                wlan_app_scene_jammer_menu_rebuild(app);
            }
            consumed = true;
            break;
        case JammerMenuTarget:
            jam->target = (uint8_t)((jam->target + 1) % WJ_TARGET_COUNT);
            /* All-band has no selectable channel. */
            if(jam->target == WJ_TARGET_ALL) jam->channel = 0;
            wlan_app_scene_jammer_menu_rebuild(app);
            consumed = true;
            break;
        case JammerMenuStrategy:
            jam->strategy = (uint8_t)((jam->strategy + 1) % WJ_STRATEGY_COUNT);
            wlan_app_scene_jammer_menu_rebuild(app);
            consumed = true;
            break;
        case JammerMenuPower:
            jam->pa = (uint8_t)((jam->pa + 1) % WJ_PA_COUNT);
            wlan_app_scene_jammer_menu_rebuild(app);
            consumed = true;
            break;
        case JammerMenuChannel:
            if(jam->target != WJ_TARGET_ALL) {
                jam->channel = wlan_jammer_next_channel(jam->source, jam->channel);
                if(jam->channel != 0) {
                    jam->band = wlan_jammer_channel_band(jam->channel);
                }
                wlan_app_scene_jammer_menu_rebuild(app);
            }
            consumed = true;
            break;
        case JammerMenuLink:
            /* Forced rescan: the answer after plugging the C5 in shows up
               here without leaving the menu. */
            wlan_jammer_scan(jam);
            wlan_app_scene_jammer_menu_rebuild(app);
            consumed = true;
            break;
        case JammerMenuStart:
            /* The S3 always starts; the C5 needs its link. */
            if(jam->source == WJ_SRC_C5 && !jam->c5_present) {
                wlan_jammer_scan(jam);
                wlan_app_scene_jammer_menu_rebuild(app);
            } else {
                scene_manager_next_scene(app->scene_manager, WlanAppSceneJammerRun);
            }
            consumed = true;
            break;
        default:
            break;
        }
    } else if(event.type == SceneManagerEventTypeTick) {
        /* Re-probe at 4 Hz so plugging the C5 in unlocks the source live. */
        wlan_jammer_detect(jam);
        if(jammer_menu_state(jam) != jam->menu_state) {
            wlan_app_scene_jammer_menu_rebuild(app);
        }
        consumed = true;
    }

    return consumed;
}

void wlan_app_scene_jammer_menu_on_exit(void* context) {
    WlanApp* app = context;
    UNUSED(app);
}
