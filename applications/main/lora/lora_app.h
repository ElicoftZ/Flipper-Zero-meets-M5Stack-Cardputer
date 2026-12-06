#pragma once

#include <furi.h>
#include <gui/gui.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/popup.h>
#include <gui/modules/submenu.h>
#include <gui/modules/text_input.h>
#include <gui/modules/variable_item_list.h>

#include "lora_proto.h"
#include "lora_radio.h"
#include "lora_settings.h"

#define LORA_LOG_COUNT     24
#define LORA_LOG_TEXT      104
#define LORA_PEER_COUNT    16
#define LORA_INPUT_MAX     200
#define LORA_BEACON_MS     30000
#define LORA_CHAT_VISIBLE  4

typedef enum {
    LoraViewMenu,
    LoraViewChat,
    LoraViewMonitor,
    LoraViewBeacon,
    LoraViewSettings,
    LoraViewTextInput,
    LoraViewPopup,
} LoraViewId;

typedef enum {
    LoraScreenMenu,
    LoraScreenChat,
    LoraScreenMonitor,
    LoraScreenBeacon,
    LoraScreenSettings,
    LoraScreenInput,
    LoraScreenPopup,
} LoraScreen;

typedef struct {
    bool used;
    bool own;
    bool beacon;
    uint32_t src;
    int16_t rssi;
    int8_t snr;
    uint32_t tick;
    char callsign[LORA_CALLSIGN_MAX];
    char text[LORA_LOG_TEXT];
} LoraLogEntry;

typedef struct {
    bool used;
    uint32_t src;
    char callsign[LORA_CALLSIGN_MAX];
    int16_t rssi;
    int8_t snr;
    uint32_t tick;
} LoraPeer;

typedef struct {
    Gui* gui;
    ViewDispatcher* dispatcher;

    Submenu* submenu;
    VariableItemList* settings_list;
    TextInput* text_input;
    Popup* popup;
    View* chat_view;
    View* monitor_view;
    View* beacon_view;

    VariableItem* item_preset;
    VariableItem* item_freq;
    VariableItem* item_sf;
    VariableItem* item_bw;
    VariableItem* item_cr;
    VariableItem* item_power;
    VariableItem* item_mesh;
    VariableItem* item_callsign;

    FuriMutex* lock;
    LoraRadio* radio;
    LoraSettings settings;

    LoraScreen screen;
    LoraScreen input_return;

    LoraLogEntry log[LORA_LOG_COUNT];
    uint8_t log_head;
    uint8_t log_count;

    LoraPeer peers[LORA_PEER_COUNT];
    uint8_t peer_count;

    char input[LORA_INPUT_MAX + 1];
    bool input_for_callsign;
    uint32_t scroll;

    uint32_t last_beacon_tick;
    uint32_t beacons_sent;
    uint32_t chat_sent;
    bool radio_error;
} LoraApp;

/* --- shared between the app and its views --- */

void lora_app_append_log(
    LoraApp* app,
    bool own,
    bool beacon,
    uint32_t src,
    const char* callsign,
    const char* text,
    int16_t rssi,
    int8_t snr);

void lora_app_peer_name(LoraApp* app, uint32_t src, char* out, size_t out_size);

void lora_app_remember_peer(
    LoraApp* app,
    uint32_t src,
    const char* callsign,
    int16_t rssi,
    int8_t snr);

/* Copy the newest max entries in chronological order. Returns how many were
 * copied. scroll counts entries back from the newest. Locking is internal. */
uint8_t lora_app_log_snapshot(LoraApp* app, LoraLogEntry* out, uint8_t max, uint32_t scroll);

void lora_app_switch(LoraApp* app, LoraViewId view);
void lora_app_leave_radio(LoraApp* app);
bool lora_app_start_radio(LoraApp* app);
uint32_t lora_app_previous_callback(void* context);

/* Actions the views can trigger without owning the radio. */
void lora_app_open_input(LoraApp* app, bool for_callsign);
void lora_app_send_chat(LoraApp* app, const char* text);
void lora_app_send_beacon(LoraApp* app);

/* Views */
View* lora_chat_view_alloc(LoraApp* app);
View* lora_monitor_view_alloc(LoraApp* app);
View* lora_beacon_view_alloc(LoraApp* app);
