#pragma once

#include <furi.h>
#include <gui/gui.h>
#include <input/input.h>

#include "lora_proto.h"
#include "lora_radio.h"
#include "lora_settings.h"
#include "lora_ble.h"

#define LORA_LOG_COUNT    24
#define LORA_LOG_TEXT     104
#define LORA_PEER_COUNT   16
#define LORA_INPUT_MAX    200
#define LORA_BEACON_MS    30000
#define LORA_CALLSIGN_MAX 16

/* RAM budget on the no-PSRAM Cardputer-ADV. The app owns one heap block
 * (message log, node database and input capped by the constants above,
 * ~5 KB) plus the colour UI (snapshots ~1 KB, 7.7 KB DMA stripe, ~0.2 KB
 * input queue), and the radio adds its own state, TX queue, pending-ACK
 * table and 6 KB worker stack (~9 KB). The Phone BLE transport adds its
 * ~4 KB of buffers and the NimBLE controller + host (~23 KB). The gate is
 * the free internal heap needed before the app opens so the SX1262 and the
 * Meshtasic buffers still fit after the app's own allocation; the radio
 * gate is the floor left for bringing the SX1262 and its worker up later,
 * and the BLE gate the heap needed before handing the radio to NimBLE. */
#define LORA_APP_MIN_FREE_INTERNAL     (36 * 1024)
#define LORA_APP_MIN_LARGEST_INTERNAL  (12 * 1024)
#define LORA_RADIO_MIN_FREE_INTERNAL   (16 * 1024)
#define LORA_RADIO_MIN_LARGEST_INTERNAL (8 * 1024)
#define LORA_BLE_MIN_FREE_INTERNAL     (48 * 1024)
#define LORA_BLE_MIN_LARGEST_INTERNAL  (12 * 1024)

typedef enum {
    LoraInputMessage = 0,
    LoraInputLongName,
    LoraInputShortName,
    LoraInputChannel,
} LoraInputField;

typedef enum {
    LoraScreenMenu,
    LoraScreenChat,
    LoraScreenMonitor,
    LoraScreenBeacon,
    LoraScreenSettings,
    LoraScreenInput,
    LoraScreenNotice,
    LoraScreenAbout,
} LoraScreen;

typedef struct {
    bool used;
    bool own;
    bool beacon;
    uint32_t src;
    uint32_t id; /* packet id: matches ACKs and routing errors */
    uint8_t hops;
    uint8_t ack; /* 0 waiting, 1 ACKed, 2 routing error */
    uint8_t ack_error;
    int16_t rssi;
    int8_t snr;
    uint32_t tick;
    char callsign[LORA_CALLSIGN_MAX];
    char text[LORA_LOG_TEXT];
} LoraLogEntry;

/* Node database entry: id, names, position, last heard, hops, RSSI/SNR. */
typedef struct {
    bool used;
    bool has_position;
    uint32_t src;
    int32_t latitude_i;
    int32_t longitude_i;
    int16_t rssi;
    int8_t snr;
    uint8_t hops;
    uint32_t tick;
    char long_name[LORA_NAME_MAX];
    char short_name[LORA_SHORT_MAX];
} LoraPeer;

typedef struct LoraUi LoraUi;

/* The Meshtasic app paints its own 240x135 colour UI through gui_direct_draw;
 * the GUI's 128x64 Flipper canvas stays suspended while the app runs. */
struct LoraApp {
    Gui* gui;
    FuriPubSub* input;
    FuriPubSubSubscription* input_sub;
    FuriMessageQueue* events;

    FuriMutex* lock;
    LoraRadio* radio;
    LoraSettings settings;

    LoraScreen screen;
    LoraScreen input_return;
    uint8_t menu_selected;
    uint8_t settings_selected;
    uint8_t input_field;

    LoraLogEntry log[LORA_LOG_COUNT];
    uint8_t log_head;
    uint8_t log_count;

    LoraPeer peers[LORA_PEER_COUNT];
    uint8_t peer_count;
    uint8_t peer_scroll;

    char input[LORA_INPUT_MAX + 1];
    uint32_t scroll;

    uint32_t last_beacon_tick;
    uint32_t beacons_sent;
    uint32_t chat_sent;
    bool radio_error;
    bool radio_low_ram;
    volatile bool dirty;

    LoraBle* ble;
    volatile bool ble_radio_wanted;

    char notice_title[24];
    char notice_text[3][48];

    LoraUi* ui;
};

/* --- shared between the app and its colour UI --- */

void lora_app_append_log(
    LoraApp* app,
    bool own,
    bool beacon,
    uint32_t src,
    uint32_t id,
    const char* callsign,
    const char* text,
    uint8_t hops,
    int16_t rssi,
    int8_t snr);

void lora_app_peer_name(LoraApp* app, uint32_t src, char* out, size_t out_size);

/* Insert or refresh a node: names and position are only overwritten when
 * non-empty/present, while last heard, hops, RSSI and SNR always refresh. */
void lora_app_remember_node(
    LoraApp* app,
    uint32_t src,
    const char* long_name,
    const char* short_name,
    bool has_position,
    int32_t latitude_i,
    int32_t longitude_i,
    uint8_t hops,
    int16_t rssi,
    int8_t snr);

/* Record an ACK (error NONE) or a routing error against one of our own
 * messages in the chat log. */
void lora_app_note_ack(LoraApp* app, uint32_t id, uint8_t error);

/* Copy the newest max entries in chronological order. Returns how many were
 * copied. scroll counts entries back from the newest. Locking is internal. */
uint8_t lora_app_log_snapshot(LoraApp* app, LoraLogEntry* out, uint8_t max, uint32_t scroll);
uint8_t lora_app_log_count(LoraApp* app);

/* Copy up to max peers, newest first, skipping skip entries. Returns how many
 * were copied. Locking is internal. */
uint8_t lora_app_peer_snapshot(LoraApp* app, LoraPeer* out, uint8_t max, uint8_t skip);
uint8_t lora_app_peer_count(LoraApp* app);

void lora_app_switch(LoraApp* app, LoraScreen screen);
void lora_app_leave_radio(LoraApp* app);
bool lora_app_start_radio(LoraApp* app);

/* Ask the app thread to bring the SX1262 up for the phone's mesh traffic
 * (the NimBLE host task must not drive the radio itself). */
void lora_app_request_radio(LoraApp* app);

/* Actions the UI can trigger without owning the radio. */
void lora_app_open_input(LoraApp* app, LoraInputField field);
void lora_app_send_chat(LoraApp* app, const char* text);
void lora_app_send_beacon(LoraApp* app);
void lora_app_notice(
    LoraApp* app,
    const char* title,
    const char* line1,
    const char* line2,
    const char* line3);
