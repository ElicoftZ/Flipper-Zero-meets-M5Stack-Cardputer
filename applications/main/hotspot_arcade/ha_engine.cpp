// Hotspot Arcade — engine glue (Cardputer-ADV port).
//
// Owns the vendored upstream game engine (ha_games.h, verbatim from
// tarikbc/hotspot-arcade @ 88d935e) and implements the "sinks" the engine calls
// out through. Upstream runs the engine on a companion ESP32-S2 board and
// reports to a Flipper over UART; here the Cardputer IS the host device, so the
// UART sinks become the on-device event log the dashboard displays.
//
// The engine instance is heap-allocated only while a session is running: it is
// ~45 KB of state, and this no-PSRAM board needs every byte of that back when
// the session stops (WiFi buffers and lwIP sockets compete for the same heap).
//
// Threading: the network task (ha_net.c) drives engine inputs/ticks; the GUI
// thread reads snapshots and drives select/reset. Both paths cross one FreeRTOS
// mutex guarding the engine. All engine calls from this file happen under it.
#include <new>

#include "Arduino.h"
#include "ha_json.h"
#include "ha_proto.h"
#include "ha_games.h"
#include "ha_packs.h"

#include "ha_bridge.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <string.h>

#define TAG "ha_engine"

// Heap a SINGLE game's content may need beyond sizeof(Engine). Measured from the embedded
// pack files through this streamer and ha_games.h's loaders (String buffers are rounded up
// to 16 bytes by ha_string.h's reserve(), and ESP-IDF adds an 8-byte header per block):
//
//   Trivia (worst content game)  3 topics, 203 Strings, 4,960 B (+1,624) + topic slots 3,888
//   Spyfall       171 Strings 3,376 B    Would You Rather  98 Strings 3,152 B
//   Fill the Blank 73 Strings 3,088 B    Spectrum         130 Strings 2,096 B
//   Secrets        33 Strings 1,888 B    Kiss Marry Kill   66 Strings 1,168 B
//   Word Scramble  66 Strings 1,056 B    Draw & Guess      66 Strings 1,056 B
//
// All 17 pack files together are 906 Strings / 21,840 B (29,088 B with allocator headers),
// which the old code kept resident on top of a 40 KB reservation "just in case": 29,896 B
// of engine + 40,960 B of budget = 70,856 B had to be free before esp_wifi_init could run.
// Now only the selected game's packs exist, and Frankendraw's 14,616 B stroke store is the
// largest single-game buffer of all (it never coexists with a content game's packs). 15 KB
// covers both peaks with room to spare.
#define HA_ENGINE_CONTENT_BUDGET (15 * 1024)

// ---- engine instance + lock ----

static Engine* s_engine = NULL;
static SemaphoreHandle_t s_engine_mtx = NULL;
#define ENGINE_LOCK() xSemaphoreTakeRecursive(s_engine_mtx, portMAX_DELAY)
#define ENGINE_UNLOCK() xSemaphoreGiveRecursive(s_engine_mtx)

// ---- host event log (the old UART EVENT stream, now for the dashboard) ----
// Small fixed ring; the GUI reads the newest window. Sized so a busy round
// (trivia reveals, joins) keeps a few lines visible without any heap churn.
#define HA_EVT_MAX 8
#define HA_EVT_LEN 96
static char s_events[HA_EVT_MAX][HA_EVT_LEN];
static volatile int s_evt_count = 0;
static int s_evt_head = 0;

static void evt_reset(void) {
    s_evt_count = 0;
    s_evt_head = 0;
}

static void evt_push(const char* line) {
    if(!line) return;
    // Printable-only, like upstream's haLog: a UTF-8 nickname must never be able
    // to carry bytes that would confuse the display.
    char dst[HA_EVT_LEN];
    size_t n = 0;
    for(const char* p = line; *p && n < sizeof(dst) - 1; p++)
        dst[n++] = (*p >= 0x20 && (uint8_t)*p < 0x7F) ? *p : '?';
    dst[n] = '\0';
    int slot = s_evt_head;
    s_evt_head = (s_evt_head + 1) % HA_EVT_MAX;
    if(s_evt_count < HA_EVT_MAX) s_evt_count++;
    strncpy(s_events[slot], dst, HA_EVT_LEN - 1);
    s_events[slot][HA_EVT_LEN - 1] = '\0';
}

// ---- content packs (mirrors the upstream Flipper streamer, ha_session.c) ----
// Grammar: "Key: value" lines; a blank or "---" line ends a block; "Pack:" names
// the pack and is not part of an item. Items ship to the engine as a JSON object
// of the file's own (lowercased) keys — the engine owns every game's semantics.

static void pack_copy_trim(const char* start, const char* end, char* out, size_t cap) {
    while(start < end && (*start == ' ' || *start == '\t')) start++;
    while(end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) end--;
    size_t n = 0;
    for(const char* p = start; p < end && n < cap - 1; p++) out[n++] = *p;
    out[n] = '\0';
}

static void pack_json_escape_cat(char* out, size_t cap, size_t* used, const char* s) {
    for(const char* p = s; *p && *used < cap - 2; p++) {
        char c = *p;
        if(c == '"' || c == '\\') {
            out[(*used)++] = '\\';
            out[(*used)++] = c;
        } else if(c == '\n') {
            out[(*used)++] = '\\';
            out[(*used)++] = 'n';
        } else if((unsigned char)c >= 0x20) {
            out[(*used)++] = c;
        }
    }
}

// Stream one pack file into the engine. Mirrors upstream's
// content_stream_pack(): CONTENT_PACK(game, name) first, then one
// CONTENT_ITEM JSON object per block.
static void content_stream_pack(uint8_t game, const char* content, const char* fallback) {
    char name[64];
    strncpy(name, fallback, sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';

    // Pass one: the pack name, so CONTENT_PACK can go first.
    for(const char* p = content; p && *p;) {
        const char* eol = strchr(p, '\n');
        if(!eol) eol = p + strlen(p);
        if(strncmp(p, "Pack:", 5) == 0) {
            char v[64];
            pack_copy_trim(p + 5, eol, v, sizeof(v));
            if(v[0]) strncpy(name, v, sizeof(name) - 1), name[sizeof(name) - 1] = '\0';
            break;
        }
        p = (*eol) ? eol + 1 : eol;
    }
    s_engine->contentPack(game, name);

    // Pass two: blocks.
    char obj[512];
    strcpy(obj, "{");
    size_t used = 1;
    bool any = false;
    char key[40], val[256];

    for(const char* p = content; p && *p;) {
        const char* eol = strchr(p, '\n');
        if(!eol) eol = p + strlen(p);
        const char* s = p;
        const char* e = eol;
        while(s < e && (*s == ' ' || *s == '\t' || *s == '\r')) s++;
        while(e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) e--;
        bool sep = (s == e) || (e - s == 3 && strncmp(s, "---", 3) == 0);
        if(sep) {
            if(any) {
                obj[used] = '\0';
                strcat(obj, "}");
                s_engine->contentItem(obj);
                strcpy(obj, "{");
                used = 1;
                any = false;
            }
        } else {
            const char* colon = (const char*)memchr(s, ':', (size_t)(e - s));
            if(colon) {
                pack_copy_trim(s, colon, key, sizeof(key));
                pack_copy_trim(colon + 1, e, val, sizeof(val));
                for(char* c = key; *c; c++)
                    if(*c >= 'A' && *c <= 'Z') *c += 32;
                if(key[0] && strcmp(key, "pack") != 0) {
                    if(used + strlen(key) + 8 < sizeof(obj)) {
                        if(any) obj[used++] = ',';
                        obj[used++] = '"';
                        pack_json_escape_cat(obj, sizeof(obj), &used, key);
                        obj[used++] = '"';
                        obj[used++] = ':';
                        obj[used++] = '"';
                        pack_json_escape_cat(obj, sizeof(obj), &used, val);
                        obj[used++] = '"';
                        any = true;
                    }
                }
            }
        }
        p = (*eol) ? eol + 1 : eol;
    }
    if(any) {
        obj[used] = '\0';
        strcat(obj, "}");
        s_engine->contentItem(obj);
    }
}

// Stream the embedded packs for ONE game. The engine keeps only the selected game's packs
// resident (Engine::contentArrayGrow), so this runs on every select rather than once at
// start: it releases the previous game's packs -- Strings and all -- before parsing this
// game's files.
static void engine_stream_packs_for(uint8_t game) {
    s_engine->contentClear(); // release whatever the previous game held
    if(!game) return; // back to the lobby: nothing to load
    int want = 0;
    for(size_t i = 0; i < HA_PACK_COUNT; i++) {
        if(ha_packs[i].game != game) continue;
        content_stream_pack(ha_packs[i].game, ha_packs[i].text, ha_packs[i].name);
        want++;
    }
    if(want == 0) return; // a game with no content packs (pong, chess, werewolf, ...)
    // A game whose packs did not all fit is still playable with the ones that did, but the
    // operator has to be able to SEE that: the serial console is taken over by TinyUSB
    // after boot, so this goes to the dashboard's event ring as well as the log.
    int got = s_engine->contentPackCount(game);
    if(got < want) {
        char line[48];
        snprintf(line, sizeof(line), "no heap: %d/%d packs game %u", got, want, (unsigned)game);
        haUartEvent(String(line));
        ESP_LOGW(TAG, "content %d/%d packs for game %u", got, want, (unsigned)game);
    }
}

// Engine::selectGame() calls this for the incoming game (see setPackLoader), so a
// phone-approved game-change vote loads its packs by the same path as a host select.
static void engine_pack_loader(void* ctx, uint8_t game) {
    (void)ctx;
    engine_stream_packs_for(game);
}

// ---- engine lifecycle ----

bool ha_engine_start(void) {
    if(s_engine) return true;
    if(!s_engine_mtx) s_engine_mtx = xSemaphoreCreateRecursiveMutex();

    // Heap budget: the engine struct plus the content of ONE game, because packs are
    // streamed per selection now (see engine_stream_packs_for). That leaves WiFi init +
    // lwIP + sockets their share (wlan_app's proven floor is 56 KB before esp_wifi_init)
    // instead of reserving 40 KB of pack space up front.
    size_t free_heap = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t need = sizeof(Engine) + (size_t)HA_ENGINE_CONTENT_BUDGET;
    if(free_heap < need) {
        ESP_LOGE(TAG, "engine start refused: %u B free, need >= %u (engine %u + one game)",
                 (unsigned)free_heap, (unsigned)need, (unsigned)sizeof(Engine));
        return false;
    }

    s_engine = (Engine*)malloc(sizeof(Engine));
    if(!s_engine) return false;
    // Placement-new, not memset: the engine holds Strings (and other objects with
    // invariants); zeroing would leave them with garbage pointers. Matches how
    // upstream constructs a fresh board (Engine ctor + reset()).
    new (s_engine) Engine();
    ENGINE_LOCK();
    s_engine->reset();
    evt_reset();
    // No pack is parsed here: selectGame() asks for the incoming game's packs through this
    // loader, so a session starts on a 4,256 B engine instead of engine + all 17 packs
    // (29,896 + 29,088 B of Strings and allocator blocks).
    s_engine->setPackLoader(engine_pack_loader, NULL);
    ENGINE_UNLOCK();
    ESP_LOGI(TAG, "engine up: %u B, free after %u B", (unsigned)sizeof(Engine),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    return true;
}

void ha_engine_stop(void) {
    if(!s_engine) return;
    ENGINE_LOCK();
    s_engine->setPackLoader(NULL, NULL);
    s_engine->~Engine(); // frees the pack arrays, their Strings, the topic store and the stroke store
    ENGINE_UNLOCK();
    free(s_engine);
    s_engine = NULL;
    s_evt_count = 0;
    s_evt_head = 0;
    ESP_LOGI(TAG, "engine down");
}

bool ha_engine_select_game(uint8_t id) {
    if(!s_engine) return false;
    ENGINE_LOCK();
    s_engine->selectGame(id);
    ENGINE_UNLOCK();
    return true;
}

void ha_engine_reset_scores(void) {
    if(!s_engine) return;
    ENGINE_LOCK();
    s_engine->resetScores();
    ENGINE_UNLOCK();
}

// ---- engine hooks for the network task ----

void ha_engine_ws_input(uint32_t wsId, const char* json) {
    if(!s_engine) return;
    ENGINE_LOCK();
    // deviceKey 0 = "unknown": the engine keys identity on the client's own
    // stable localStorage id (sent in every hello) and falls back to one
    // player per connection. Upstream's MAC/lease table is not needed.
    s_engine->onInput(wsId, 0, json);
    ENGINE_UNLOCK();
}

void ha_engine_ws_disconnect(uint32_t wsId) {
    if(!s_engine) return;
    ENGINE_LOCK();
    s_engine->onWsDisconnect(wsId);
    ENGINE_UNLOCK();
}

void ha_engine_tick(void) {
    if(!s_engine) return;
    ENGINE_LOCK();
    s_engine->tick(millis());
    ENGINE_UNLOCK();
}

// ---- sinks (engine -> outside). Called under the engine lock. ----

void haWsSendWs(uint32_t wsId, const String& msg) {
    ha_net_send_ws(wsId, msg.c_str(), msg.length());
}

void haWsBroadcast(const String& msg) {
    ha_net_broadcast_ws(msg.c_str(), msg.length());
}

// The old UART host-report sinks become dashboard events. SCORE/TOTAL deltas are
// folded into short lines; the roster snapshot in the UI is authoritative anyway.
void haUartJoin(uint8_t pid, const char* nick) {
    char line[HA_EVT_LEN];
    snprintf(line, sizeof(line), "+ \"%s\" (pid %u)", nick, (unsigned)pid);
    evt_push(line);
}

void haUartLeave(uint8_t pid) {
    char line[HA_EVT_LEN];
    snprintf(line, sizeof(line), "player %u left", (unsigned)pid);
    evt_push(line);
}

void haUartScore(uint8_t pid, int delta, const char* reason) {
    (void)pid;
    (void)delta;
    (void)reason; // too chatty for the 8-line display; the roster shows scores live
}

void haUartTotal(uint8_t pid, int32_t total) {
    (void)pid;
    (void)total;
}

void haUartEvent(const String& json) {
    evt_push(json.c_str());
}

void haUartRoundResult(const String& json) {
    // Round results arrive as raw game JSON (e.g. {"c4":"A vs B started"}); keep
    // the game-tagged payloads only, drop plain trivia answer counts (too chatty).
    if(strstr(json.c_str(), "{\"answers\":") == json.c_str()) return;
    evt_push(json.c_str());
}

void haUartArt(uint8_t op, const String& json) {
    // Frankendraw gallery art: nothing to keep on a device without an SD card.
    (void)op;
    (void)json;
}

void haLogJoin(uint8_t pid, uint64_t deviceKey, const char* nick, bool consolidated) {
    (void)deviceKey;
    char line[HA_EVT_LEN];
    snprintf(line, sizeof(line), "%s%s (pid %u)", consolidated ? "rejoin " : "", nick,
             (unsigned)pid);
    evt_push(line);
}

// ---- C-side UI snapshot API ----

int ha_ui_snapshot(HaUiPlayer out[], int max) {
    if(!s_engine || !out) return 0;
    uint8_t pids[HA_UI_MAX_PLAYERS];
    char nicks[HA_UI_MAX_PLAYERS][HA_NICK_LEN];
    char avatars[HA_UI_MAX_PLAYERS][8];
    int32_t scores[HA_UI_MAX_PLAYERS], totals[HA_UI_MAX_PLAYERS];
    ENGINE_LOCK();
    int n = s_engine->uiRoster(pids, nicks, avatars, scores, totals, max);
    ENGINE_UNLOCK();
    for(int i = 0; i < n && i < max; i++) {
        out[i].pid = pids[i];
        strncpy(out[i].nick, nicks[i], HA_UI_NICK_LEN - 1);
        out[i].nick[HA_UI_NICK_LEN - 1] = '\0';
        strncpy(out[i].avatar, avatars[i], 7);
        out[i].avatar[7] = '\0';
        out[i].score = scores[i];
        out[i].total = totals[i];
    }
    return n;
}

uint8_t ha_ui_active_game(void) {
    if(!s_engine) return 0;
    ENGINE_LOCK();
    uint8_t g = s_engine->activeGame();
    ENGINE_UNLOCK();
    return g;
}

const char* ha_ui_game_name(uint8_t id) {
    return Engine::publicGameName(id);
}

int ha_ui_min_players(void) {
    if(!s_engine) return 0;
    ENGINE_LOCK();
    int m = s_engine->activeGameMinPlayers();
    ENGINE_UNLOCK();
    return m;
}

int ha_ui_events(HaUiEvent out[], int max) {
    if(!out || max <= 0) return 0;
    int count = s_evt_count;
    // Oldest first: walk back from the head over the live window.
    int written = 0;
    for(int i = count; i > 0 && written < max; i--) {
        int slot = (s_evt_head - i + HA_EVT_MAX * 2) % HA_EVT_MAX;
        strncpy(out[written].text, s_events[slot], HA_EVT_LEN - 1);
        out[written].text[HA_EVT_LEN - 1] = '\0';
        written++;
    }
    return written;
}

int ha_ui_session_state(void) {
    return ha_net_state();
}

size_t ha_ui_free_heap(void) {
    return heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

int ha_ui_client_count(void) {
    return ha_net_client_count();
}

void* ps_malloc(size_t size) {
    // This board has no PSRAM: the engine's "prefer PSRAM" allocator is plain
    // internal-heap malloc, exactly the fallback path upstream uses.
    return malloc(size);
}
