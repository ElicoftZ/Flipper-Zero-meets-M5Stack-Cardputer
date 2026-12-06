#include "lora_app.h"

#include <furi.h>
#include <furi_hal.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "LoraApp"

enum {
    LoraMenuItemChat,
    LoraMenuItemBeacon,
    LoraMenuItemMonitor,
    LoraMenuItemSettings,
    LoraMenuItemAbout,
};

enum {
    LoraSettingsItemPreset,
    LoraSettingsItemFrequency,
    LoraSettingsItemSf,
    LoraSettingsItemBw,
    LoraSettingsItemCr,
    LoraSettingsItemPower,
    LoraSettingsItemMesh,
    LoraSettingsItemCallsign,
};

#define LORA_SF_STEPS      (LORA_SF_MAX - LORA_SF_MIN + 1)
#define LORA_CR_STEPS      LORA_CR_MAX
#define LORA_POWER_STEPS   11
#define LORA_PRESET_ITEMS  (LORA_PRESET_COUNT + 1) /* + "Custom" */

static void lora_app_tick(void* context);
static void lora_app_input_done(void* context);
static void lora_app_popup_done(void* context);
static void lora_app_settings_changed(VariableItem* item);
static void lora_app_settings_enter(void* context, uint32_t index);
static void lora_app_settings_refresh(LoraApp* app);

/* ------------------------------------------------------------------------- */
/* Shared state                                                              */
/* ------------------------------------------------------------------------- */

void lora_app_append_log(
    LoraApp* app,
    bool own,
    bool beacon,
    uint32_t src,
    const char* callsign,
    const char* text,
    int16_t rssi,
    int8_t snr) {
    furi_check(app);
    furi_mutex_acquire(app->lock, FuriWaitForever);

    LoraLogEntry* entry = &app->log[app->log_head];
    memset(entry, 0, sizeof(*entry));
    entry->used = true;
    entry->own = own;
    entry->beacon = beacon;
    entry->src = src;
    entry->rssi = rssi;
    entry->snr = snr;
    entry->tick = furi_get_tick();
    snprintf(entry->callsign, sizeof(entry->callsign), "%s", callsign ? callsign : "");
    snprintf(entry->text, sizeof(entry->text), "%s", text ? text : "");

    app->log_head = (uint8_t)((app->log_head + 1) % LORA_LOG_COUNT);
    if(app->log_count < LORA_LOG_COUNT) app->log_count++;

    furi_mutex_release(app->lock);
}

void lora_app_remember_peer(
    LoraApp* app,
    uint32_t src,
    const char* callsign,
    int16_t rssi,
    int8_t snr) {
    furi_check(app);
    furi_mutex_acquire(app->lock, FuriWaitForever);

    LoraPeer* peer = NULL;
    for(uint8_t i = 0; i < app->peer_count; i++) {
        if(app->peers[i].used && app->peers[i].src == src) {
            peer = &app->peers[i];
            break;
        }
    }
    if(!peer && app->peer_count < LORA_PEER_COUNT) {
        peer = &app->peers[app->peer_count++];
    }
    if(!peer) {
        /* Replace the oldest entry so a busy channel keeps learning callsigns
         * instead of filling up on the first sixteen beacons heard. */
        peer = &app->peers[0];
        for(uint8_t i = 1; i < LORA_PEER_COUNT; i++) {
            if(app->peers[i].tick < peer->tick) peer = &app->peers[i];
        }
    }

    peer->used = true;
    peer->src = src;
    peer->rssi = rssi;
    peer->snr = snr;
    peer->tick = furi_get_tick();
    snprintf(peer->callsign, sizeof(peer->callsign), "%s", callsign ? callsign : "");

    furi_mutex_release(app->lock);
}

void lora_app_peer_name(LoraApp* app, uint32_t src, char* out, size_t out_size) {
    if(!out || out_size == 0) return;
    furi_check(app);
    furi_mutex_acquire(app->lock, FuriWaitForever);

    bool found = false;
    for(uint8_t i = 0; i < app->peer_count; i++) {
        if(app->peers[i].used && app->peers[i].src == src) {
            snprintf(out, out_size, "%s", app->peers[i].callsign);
            found = true;
            break;
        }
    }
    furi_mutex_release(app->lock);

    if(!found || out[0] == '\0') {
        snprintf(out, out_size, "LR%04X", (unsigned)(src & 0xFFFFu));
    }
}

uint8_t lora_app_log_snapshot(LoraApp* app, LoraLogEntry* out, uint8_t max, uint32_t scroll) {
    if(!app || !out || !max) return 0;

    furi_mutex_acquire(app->lock, FuriWaitForever);

    const uint8_t count = app->log_count;
    uint8_t visible = count < max ? count : max;
    const uint32_t max_scroll = (uint32_t)(count - visible);
    if(scroll > max_scroll) scroll = max_scroll;

    const uint8_t end = (uint8_t)(count - scroll);
    const uint8_t start = (uint8_t)(end - visible);
    const uint8_t tail =
        (uint8_t)((app->log_head + LORA_LOG_COUNT - count) % LORA_LOG_COUNT);

    for(uint8_t i = 0; i < visible; i++) {
        const uint8_t index = (uint8_t)((tail + start + i) % LORA_LOG_COUNT);
        out[i] = app->log[index];
    }

    furi_mutex_release(app->lock);
    return visible;
}

/* ------------------------------------------------------------------------- */
/* Radio                                                                     */
/* ------------------------------------------------------------------------- */

static void lora_app_rx_callback(const LoraRxEvent* event, void* context) {
    LoraApp* app = context;
    if(!event->valid) return;

    const LoraPacket* packet = &event->packet;
    if(packet->type == LoraProtoTypeBeacon) {
        char callsign[LORA_CALLSIGN_MAX];
        const uint8_t length = packet->payload_len < (LORA_CALLSIGN_MAX - 1) ?
                                   packet->payload_len :
                                   (LORA_CALLSIGN_MAX - 1);
        memcpy(callsign, packet->payload, length);
        callsign[length] = '\0';
        for(uint8_t i = 0; i < length; i++) {
            if(callsign[i] < 0x20 || callsign[i] > 0x7E) callsign[i] = '?';
        }
        if(callsign[0] == '\0') {
            snprintf(callsign, sizeof(callsign), "LR%04X", (unsigned)(packet->src & 0xFFFFu));
        }

        lora_app_remember_peer(app, packet->src, callsign, event->rssi, event->snr);
        lora_app_append_log(
            app, false, true, packet->src, callsign, "", event->rssi, event->snr);
    } else if(packet->type == LoraProtoTypeChat) {
        char text[LORA_LOG_TEXT];
        const uint8_t length = packet->payload_len < (LORA_LOG_TEXT - 1) ? packet->payload_len :
                                                                           (LORA_LOG_TEXT - 1);
        memcpy(text, packet->payload, length);
        text[length] = '\0';
        for(uint8_t i = 0; i < length; i++) {
            if((text[i] < 0x20 && text[i] != '\t') || text[i] > 0x7E) text[i] = '?';
        }

        char name[LORA_CALLSIGN_MAX];
        lora_app_peer_name(app, packet->src, name, sizeof(name));
        lora_app_append_log(
            app, false, false, packet->src, name, text, event->rssi, event->snr);
    }
}

bool lora_app_start_radio(LoraApp* app) {
    furi_check(app);
    if(app->radio) return true;

    app->radio = lora_radio_alloc(&app->settings, lora_app_rx_callback, app);
    if(!lora_radio_start(app->radio)) {
        lora_radio_free(app->radio);
        app->radio = NULL;
        app->radio_error = true;
        return false;
    }

    app->radio_error = false;
    return true;
}

void lora_app_leave_radio(LoraApp* app) {
    if(!app) return;
    if(app->radio) {
        lora_radio_free(app->radio);
        app->radio = NULL;
    }
    app->last_beacon_tick = 0;
}

void lora_app_send_chat(LoraApp* app, const char* text) {
    if(!app || !text) return;

    while(*text == ' ') text++;
    if(*text == '\0') return;

    size_t length = strlen(text);
    if(length > LORA_PROTO_MAX_PAYLOAD) length = LORA_PROTO_MAX_PAYLOAD;

    if(lora_radio_send(app->radio, LoraProtoTypeChat, LORA_PROTO_BROADCAST, (const uint8_t*)text, (uint8_t)length)) {
        app->chat_sent++;
        lora_app_append_log(
            app,
            true,
            false,
            app->settings.node_id,
            app->settings.callsign,
            text,
            0,
            0);
    } else {
        lora_app_append_log(
            app, true, false, app->settings.node_id, app->settings.callsign, "[tx failed]", 0, 0);
    }
}

void lora_app_send_beacon(LoraApp* app) {
    if(!app || !lora_radio_is_active(app->radio)) return;

    const uint8_t length = (uint8_t)strlen(app->settings.callsign);
    if(lora_radio_send(
           app->radio,
           LoraProtoTypeBeacon,
           LORA_PROTO_BROADCAST,
           (const uint8_t*)app->settings.callsign,
           length)) {
        app->beacons_sent++;
    }
    /* Move the schedule on failure too: a full queue must not turn the tick
     * into a retry loop that crowds out receive. */
    app->last_beacon_tick = furi_get_tick();
    if(app->last_beacon_tick == 0) app->last_beacon_tick = 1;
}

/* ------------------------------------------------------------------------- */
/* Navigation                                                                */
/* ------------------------------------------------------------------------- */

void lora_app_switch(LoraApp* app, LoraViewId view) {
    switch(view) {
    case LoraViewMenu:
        app->screen = LoraScreenMenu;
        break;
    case LoraViewChat:
        app->screen = LoraScreenChat;
        break;
    case LoraViewMonitor:
        app->screen = LoraScreenMonitor;
        break;
    case LoraViewBeacon:
        app->screen = LoraScreenBeacon;
        break;
    case LoraViewSettings:
        app->screen = LoraScreenSettings;
        break;
    case LoraViewTextInput:
        app->screen = LoraScreenInput;
        break;
    case LoraViewPopup:
        app->screen = LoraScreenPopup;
        break;
    }
    view_dispatcher_switch_to_view(app->dispatcher, view);
}

uint32_t lora_app_previous_callback(void* context) {
    LoraApp* app = context;
    lora_app_leave_radio(app);
    app->screen = LoraScreenMenu;
    return LoraViewMenu;
}

static uint32_t lora_popup_previous_callback(void* context) {
    (void)context;
    return LoraViewMenu;
}

static bool lora_app_navigation_callback(void* context) {
    LoraApp* app = context;

    if(app->screen == LoraScreenMenu) return false;

    if(app->screen == LoraScreenInput) {
        lora_app_switch(
            app, app->input_return == LoraScreenSettings ? LoraViewSettings : LoraViewChat);
        return true;
    }

    if(app->screen == LoraScreenSettings || app->screen == LoraScreenPopup) {
        lora_app_switch(app, LoraViewMenu);
        return true;
    }

    return false;
}

static void lora_app_show_popup(LoraApp* app, const char* header, const char* text) {
    popup_reset(app->popup);
    popup_set_header(app->popup, header, 120, 26, AlignCenter, AlignBottom);
    popup_set_text(app->popup, text, 120, 30, AlignCenter, AlignTop);
    popup_set_timeout(app->popup, 2500);
    popup_enable_timeout(app->popup);
    popup_set_context(app->popup, app);
    popup_set_callback(app->popup, lora_app_popup_done);
    lora_app_switch(app, LoraViewPopup);
}

static void lora_app_popup_done(void* context) {
    LoraApp* app = context;
    lora_app_switch(app, LoraViewMenu);
}

/* ------------------------------------------------------------------------- */
/* Input                                                                     */
/* ------------------------------------------------------------------------- */

void lora_app_open_input(LoraApp* app, bool for_callsign) {
    furi_check(app);

    app->input_return = app->screen;
    app->input_for_callsign = for_callsign;
    app->input[0] = '\0';
    if(for_callsign) {
        snprintf(app->input, sizeof(app->input), "%s", app->settings.callsign);
    }

    text_input_reset(app->text_input);
    text_input_set_header_text(app->text_input, for_callsign ? "Callsign" : "Message");
    text_input_set_result_callback(
        app->text_input,
        lora_app_input_done,
        app,
        app->input,
        sizeof(app->input),
        true);

    lora_app_switch(app, LoraViewTextInput);
}

static void lora_app_input_done(void* context) {
    LoraApp* app = context;

    if(app->input_for_callsign) {
        char* trimmed = app->input;
        while(*trimmed == ' ') trimmed++;
        if(trimmed[0]) {
            snprintf(
                app->settings.callsign,
                sizeof(app->settings.callsign),
                "%.*s",
                (int)(sizeof(app->settings.callsign) - 1),
                trimmed);
            lora_settings_save(&app->settings);
            lora_app_settings_refresh(app);
        }
        lora_app_switch(app, LoraViewSettings);
        return;
    }

    lora_app_send_chat(app, app->input);
    lora_app_switch(app, LoraViewChat);
}

/* ------------------------------------------------------------------------- */
/* Menu                                                                      */
/* ------------------------------------------------------------------------- */

static void lora_app_menu_callback(void* context, uint32_t index) {
    LoraApp* app = context;

    switch(index) {
    case LoraMenuItemChat:
        if(!lora_app_start_radio(app)) {
            lora_app_show_popup(
                app, "No LoRa radio", "Fit an M5Stack Cap LoRa\n(SX1262) and reopen.");
            return;
        }
        app->scroll = 0;
        lora_app_switch(app, LoraViewChat);
        break;
    case LoraMenuItemBeacon:
        if(!lora_app_start_radio(app)) {
            lora_app_show_popup(
                app, "No LoRa radio", "Fit an M5Stack Cap LoRa\n(SX1262) and reopen.");
            return;
        }
        app->beacons_sent = 0;
        app->last_beacon_tick = 0;
        lora_app_switch(app, LoraViewBeacon);
        break;
    case LoraMenuItemMonitor:
        if(!lora_app_start_radio(app)) {
            lora_app_show_popup(
                app, "No LoRa radio", "Fit an M5Stack Cap LoRa\n(SX1262) and reopen.");
            return;
        }
        lora_app_switch(app, LoraViewMonitor);
        break;
    case LoraMenuItemSettings:
        lora_app_settings_refresh(app);
        lora_app_switch(app, LoraViewSettings);
        break;
    case LoraMenuItemAbout:
        lora_app_show_popup(
            app,
            "LoRa",
            "Native SX1262 chat and mesh.\n"
            "Broadcast, relay, monitor.\n"
            "MESHTASTIC-compatible PHY.");
        break;
    }
}

/* ------------------------------------------------------------------------- */
/* Settings                                                                  */
/* ------------------------------------------------------------------------- */

static void lora_app_settings_changed(VariableItem* item) {
    LoraApp* app = variable_item_get_context(item);
    const uint8_t index = variable_item_get_current_value_index(item);

    if(item == app->item_preset) {
        /* The last row is "Custom": selecting it must not overwrite the PHY
         * the user just dialled in by hand. */
        if(index < LORA_PRESET_COUNT) lora_settings_apply_preset(&app->settings, index);
    } else if(item == app->item_freq) {
        app->settings.frequency = lora_settings_frequency_at(index);
    } else if(item == app->item_sf) {
        app->settings.sf = (uint8_t)(LORA_SF_MIN + index);
    } else if(item == app->item_bw) {
        app->settings.bw = lora_settings_bw_from_index(index);
    } else if(item == app->item_cr) {
        app->settings.cr = (uint8_t)(index + 1);
    } else if(item == app->item_power) {
        app->settings.power = (int8_t)(2 + index * 2);
    } else if(item == app->item_mesh) {
        app->settings.mesh_relay = index != 0;
    }

    lora_settings_save(&app->settings);
    lora_app_settings_refresh(app);
}

static void lora_app_settings_enter(void* context, uint32_t index) {
    LoraApp* app = context;
    if(index == LoraSettingsItemCallsign) {
        lora_app_open_input(app, true);
    }
}

static void lora_app_settings_refresh(LoraApp* app) {
    char text[24];

    const uint8_t preset = lora_settings_match_preset(&app->settings);
    variable_item_set_current_value_index(app->item_preset, preset);
    variable_item_set_current_value_text(
        app->item_preset,
        preset < LORA_PRESET_COUNT ? lora_settings_preset_name(preset) : "Custom");

    variable_item_set_current_value_index(
        app->item_freq, lora_settings_freq_index(app->settings.frequency));
    lora_settings_frequency_label(app->settings.frequency, text, sizeof(text));
    variable_item_set_current_value_text(app->item_freq, text);

    variable_item_set_current_value_index(
        app->item_sf, (uint8_t)(app->settings.sf - LORA_SF_MIN));
    snprintf(text, sizeof(text), "%u", app->settings.sf);
    variable_item_set_current_value_text(app->item_sf, text);

    variable_item_set_current_value_index(
        app->item_bw, lora_settings_bw_index(app->settings.bw));
    variable_item_set_current_value_text(
        app->item_bw, lora_settings_bw_label(app->settings.bw));

    variable_item_set_current_value_index(app->item_cr, (uint8_t)(app->settings.cr - 1));
    snprintf(text, sizeof(text), "4/%u", app->settings.cr + 4);
    variable_item_set_current_value_text(app->item_cr, text);

    variable_item_set_current_value_index(
        app->item_power, (uint8_t)((app->settings.power - 2) / 2));
    snprintf(text, sizeof(text), "%d dBm", (int)app->settings.power);
    variable_item_set_current_value_text(app->item_power, text);

    variable_item_set_current_value_index(app->item_mesh, app->settings.mesh_relay ? 1 : 0);
    variable_item_set_current_value_text(app->item_mesh, app->settings.mesh_relay ? "on" : "off");

    variable_item_set_current_value_text(app->item_callsign, app->settings.callsign);
}

/* ------------------------------------------------------------------------- */
/* Tick                                                                      */
/* ------------------------------------------------------------------------- */

static void lora_app_tick(void* context) {
    LoraApp* app = context;

    if(app->screen == LoraScreenBeacon) {
        if(lora_radio_is_active(app->radio)) {
            const uint32_t now = furi_get_tick();
            if(app->last_beacon_tick == 0 || (now - app->last_beacon_tick) >= LORA_BEACON_MS) {
                lora_app_send_beacon(app);
            }
        }
        view_commit_model(app->beacon_view, true);
    } else if(app->screen == LoraScreenChat) {
        view_commit_model(app->chat_view, true);
    } else if(app->screen == LoraScreenMonitor) {
        view_commit_model(app->monitor_view, true);
    }
}

/* ------------------------------------------------------------------------- */
/* Entry point                                                               */
/* ------------------------------------------------------------------------- */

int32_t lora_app(void* p) {
    UNUSED(p);

    LoraApp* app = malloc(sizeof(LoraApp));
    furi_check(app);
    memset(app, 0, sizeof(LoraApp));

    app->lock = furi_mutex_alloc(FuriMutexTypeNormal);
    lora_settings_load(&app->settings);

    app->gui = furi_record_open(RECORD_GUI);
    app->dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->dispatcher, app);
    view_dispatcher_set_navigation_event_callback(app->dispatcher, lora_app_navigation_callback);
    view_dispatcher_set_tick_event_callback(app->dispatcher, lora_app_tick, 250);

    app->submenu = submenu_alloc();
    submenu_set_header(app->submenu, "LoRa");
    submenu_add_item(
        app->submenu, "Chat", LoraMenuItemChat, lora_app_menu_callback, app);
    submenu_add_item(
        app->submenu, "Beacon", LoraMenuItemBeacon, lora_app_menu_callback, app);
    submenu_add_item(
        app->submenu, "Monitor", LoraMenuItemMonitor, lora_app_menu_callback, app);
    submenu_add_item(
        app->submenu, "Settings", LoraMenuItemSettings, lora_app_menu_callback, app);
    submenu_add_item(
        app->submenu, "About", LoraMenuItemAbout, lora_app_menu_callback, app);

    app->chat_view = lora_chat_view_alloc(app);
    app->monitor_view = lora_monitor_view_alloc(app);
    app->beacon_view = lora_beacon_view_alloc(app);

    app->settings_list = variable_item_list_alloc();
    variable_item_list_set_header(app->settings_list, "LoRa Settings");
    app->item_preset = variable_item_list_add(
        app->settings_list,
        "Preset",
        LORA_PRESET_ITEMS,
        lora_app_settings_changed,
        app);
    app->item_freq = variable_item_list_add(
        app->settings_list,
        "Frequency",
        LORA_FREQ_COUNT,
        lora_app_settings_changed,
        app);
    app->item_sf = variable_item_list_add(
        app->settings_list, "Spreading", LORA_SF_STEPS, lora_app_settings_changed, app);
    app->item_bw = variable_item_list_add(
        app->settings_list, "Bandwidth", LORA_BW_COUNT, lora_app_settings_changed, app);
    app->item_cr = variable_item_list_add(
        app->settings_list, "Coding", LORA_CR_STEPS, lora_app_settings_changed, app);
    app->item_power = variable_item_list_add(
        app->settings_list, "Power", LORA_POWER_STEPS, lora_app_settings_changed, app);
    app->item_mesh = variable_item_list_add(
        app->settings_list, "Mesh relay", 2, lora_app_settings_changed, app);
    app->item_callsign = variable_item_list_add(
        app->settings_list, "Callsign", 1, lora_app_settings_changed, app);
    variable_item_list_set_enter_callback(
        app->settings_list, lora_app_settings_enter, app);

    app->text_input = text_input_alloc();
    app->popup = popup_alloc();

    view_dispatcher_add_view(
        app->dispatcher, LoraViewMenu, submenu_get_view(app->submenu));
    view_dispatcher_add_view(app->dispatcher, LoraViewChat, app->chat_view);
    view_dispatcher_add_view(app->dispatcher, LoraViewMonitor, app->monitor_view);
    view_dispatcher_add_view(app->dispatcher, LoraViewBeacon, app->beacon_view);
    view_dispatcher_add_view(
        app->dispatcher, LoraViewSettings, variable_item_list_get_view(app->settings_list));
    view_dispatcher_add_view(
        app->dispatcher, LoraViewTextInput, text_input_get_view(app->text_input));
    view_dispatcher_add_view(app->dispatcher, LoraViewPopup, popup_get_view(app->popup));

    lora_app_settings_refresh(app);

    view_dispatcher_attach_to_gui(app->dispatcher, app->gui, ViewDispatcherTypeFullscreen);
    lora_app_switch(app, LoraViewMenu);
    view_dispatcher_run(app->dispatcher);

    lora_app_leave_radio(app);

    view_dispatcher_remove_view(app->dispatcher, LoraViewMenu);
    view_dispatcher_remove_view(app->dispatcher, LoraViewChat);
    view_dispatcher_remove_view(app->dispatcher, LoraViewMonitor);
    view_dispatcher_remove_view(app->dispatcher, LoraViewBeacon);
    view_dispatcher_remove_view(app->dispatcher, LoraViewSettings);
    view_dispatcher_remove_view(app->dispatcher, LoraViewTextInput);
    view_dispatcher_remove_view(app->dispatcher, LoraViewPopup);
    view_dispatcher_free(app->dispatcher);

    popup_free(app->popup);
    text_input_free(app->text_input);
    variable_item_list_free(app->settings_list);
    view_free(app->chat_view);
    view_free(app->monitor_view);
    view_free(app->beacon_view);
    submenu_free(app->submenu);

    furi_record_close(RECORD_GUI);
    furi_mutex_free(app->lock);
    free(app);
    return 0;
}
