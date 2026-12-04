// C bridge between the Hotspot Arcade app (GUI, C) / network server (ha_net.c, C)
// and the vendored C++ game engine (ha_engine.cpp).
//
// Everything here is extern "C" and free of C++ types so both sides can include it.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HA_UI_MAX_PLAYERS 12
#define HA_UI_NICK_LEN 20

typedef struct {
    uint8_t pid;
    char nick[HA_UI_NICK_LEN];
    char avatar[8];
    int32_t score;    // current game only
    int32_t total;    // cross-game tally (see PROTOCOL.md §2.3)
} HaUiPlayer;

typedef struct {
    char text[96];
} HaUiEvent;

// ---- host-device UI (GUI thread) ----

// Copy the live roster (used players, pid order). Returns the player count.
int ha_ui_snapshot(HaUiPlayer out[], int max);

// Active game id (0 = lobby/none).
uint8_t ha_ui_active_game(void);

// Engine's canonical game-name for a game id ("none" = unassigned/lobby).
// Static on the engine, so this works even while no session is running.
const char* ha_ui_game_name(uint8_t id);

// Minimal player count of the active game (0 = no gate).
int ha_ui_min_players(void);

// Copy up to `max` most-recent host events (oldest first). Returns how many were
// written. The ring is NOT drained; repeated calls return the same window.
int ha_ui_events(HaUiEvent out[], int max);

// Session state for the dashboard: 0 = stopped, 1 = bringing up, 2 = live.
int ha_ui_session_state(void);

// Free internal heap in bytes, for the dashboard readout.
size_t ha_ui_free_heap(void);

// AP client count (stations with an open TCP/WS connection), 0 when stopped.
int ha_ui_client_count(void);

// Network/server state, owned by ha_net.c: 0 = stopped, 1 = bringing up, 2 = live.
int ha_net_state(void);

// One-time init of the network task (call once from the app's entry point).
// Idempotent: a second call while the task lives is a no-op. Returns false when
// the task or its event group could not be allocated (the dashboard's status
// line shows the reason; Start stays disabled).
bool ha_net_init(void);

// Full teardown of the network task, its event group and any running session
// (AP, sockets, engine). Call from the app's exit path; safe when never inited.
void ha_net_deinit(void);

// Stations with an open TCP/WS connection right now.
int ha_net_client_count(void);

// Host-readable session log line (very short) for the dashboard status field.
// Writes into out (NUL-terminated, truncated to cap). Returns out length.
int ha_net_status_text(char* out, size_t cap);

// ---- engine lifecycle (GUI thread) ----

// Ask the network task to run a full session (engine + AP + server). Non-blocking;
// poll ha_ui_session_state()/ha_net_status_text() for progress. Returns false if a
// session is already running (or the task is not initialized).
bool ha_session_start(void);
void ha_session_stop(void);

// Build the engine (heap-allocated) and stream the embedded content packs into it.
// Returns false on OOM. Called by ha_session_start before the AP comes up.
bool ha_engine_start(void);

// Tear the engine down and free its heap. Safe when not started.
void ha_engine_stop(void);

// Host-driven actions (mirror the UART SELECT_GAME / RESET_SCORES opcodes upstream).
bool ha_engine_select_game(uint8_t id); // 0 = back to lobby
void ha_engine_reset_scores(void);

// ---- engine hooks called from the network task (ha_net.c) ----

// A complete WS text message arrived on connection wsId. The engine keys players on
// the client's own stable id when present (see onInput), so deviceKey is passed as 0.
void ha_engine_ws_input(uint32_t wsId, const char* json);

// The connection wsId closed (or timed out).
void ha_engine_ws_disconnect(uint32_t wsId);

// Advance round timers; called ~every loop of the network task.
void ha_engine_tick(void);

// ---- network hooks called from the engine (implemented in ha_net.c) ----

// Send one WS text frame to connection wsId (0 = no-op). Returns false if the
// connection is gone; the engine treats that as best-effort delivery either way.
bool ha_net_send_ws(uint32_t wsId, const char* data, size_t len);

// Send one WS text frame to every connected client.
void ha_net_broadcast_ws(const char* data, size_t len);

#ifdef __cplusplus
}
#endif
