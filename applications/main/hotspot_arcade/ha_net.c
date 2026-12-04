// Hotspot Arcade — network server (Cardputer-ADV port).
//
// Brings up the SoftAP + wildcard DNS + one custom HTTP/WebSocket server, the
// same shape the firmware's wlan_app Evil Portal uses, reconfigured for the
// arcade's needs:
//   - ESP32-default SoftAP 192.168.4.1/24, open
//     auth, trimmed WiFi buffers (this no-PSRAM board cannot afford the
//     defaults), DHCP option 114 so phones pop the captive-portal sheet
//   - plus the RFC 8910 captive-api endpoint and DHCP DNS-option handling from
//     upstream's hotspot-arcade firmware (without option 6, iOS reports "no
//     internet" instead of opening the portal -- see their apAnnouncePortal)
//   - the proven OS probe endpoints (Android/Apple/Windows/Firefox/Ubuntu)
//     answer 302 -> the app, so joining phones land on the game
//
// esp_http_server is NOT used: CONFIG_HTTPD_WS_SUPPORT is off in this
// firmware's sdkconfig (WebSocket support compiled out, and sdkconfig is not
// this app's to change), so the game's real-time channel is a small hand-rolled
// RFC 6455 server sharing one select() loop with the HTTP catch-all and the DNS
// responder. That also keeps the socket budget inside CONFIG_LWIP_MAX_SOCKETS=8:
// 1 listener + 1 DNS + HA_NET_MAX_CLIENTS client sockets.
//
// No SD card, no LittleFS: the phone web bundle is a const flash array
// (ha_bundle.h). Everything here serves from there.
#include "ha_bridge.h"

#include <string.h>
#include <stdlib.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <freertos/event_groups.h>
#include <lwip/sockets.h>
#include <lwip/inet.h>
#include <lwip/ip4_addr.h>
#include <fcntl.h>
#include <errno.h>
#include <furi.h>
#include <btshim.h>
#include <dolphin/dolphin.h>

#define TAG "ha_arcade"

// ---- AP / server constants (values proven by wlan_evil_portal.c) ----
#define HA_AP_SSID "Hotspot Arcade" // upstream's default network name
#define HA_AP_CHANNEL 6
// 4 stations, wlan_evil_portal.c's proven value (default 6): the AP path keeps
// per-station state and management buffers, and phones-only portals never see
// more than a couple of concurrent stations. Matches HA_NET_MAX_CLIENTS-1
// client sockets so the socket budget is not the tighter cap.
#define HA_AP_MAX_CONN 4

// AP address, in one place. 192.168.4.1 is the ESP32 SoftAP default and what
// upstream hotspot-arcade's README tells players to open. The bundled client
// contains no hardcoded host (verified: zero IP literals), so it follows the
// origin it was served from -- the DNS hijack below is what must match.
#define HA_AP_IP_A 192
#define HA_AP_IP_B 168
#define HA_AP_IP_C 4
#define HA_AP_IP_D 1
#define HA_AP_IP_STR "192.168.4.1"
#define HA_PORTAL_URL "http://" HA_AP_IP_STR "/"
#define HA_CAPTIVE_API_PATH "/captive-api"

// Sockets: CONFIG_LWIP_MAX_SOCKETS is 8 in this firmware. 1 listener + 1 DNS
// socket + 5 client sockets stays one under the cap.
#define HA_NET_MAX_CLIENTS 5
#define HA_RXBUF_CAP 1024 // per-client request/frame accumulation buffer
// WS text-message cap, both directions. The old comment claimed this matched
// an engine-side limit -- it does not: the engine composes unbounded lobby
// JSON (trivia/fillblank/werewolf/spyfall exceed 512 B at ~6 players), so the
// 512 cap silently truncated whole lobbies. 2048 fits the heap budget;
// anything a caller hands us above it still goes out as RFC 6455 FRAGMENTED
// frames, so nothing is dropped.
#define HA_WS_MSG_MAX 2048
#define HA_WS_FRAME_MAX 2048 // max payload of a single outbound WS frame
// Largest inbound frame we can buffer whole inside the 1024 B rx buffer
// (16-bit length header 4 + mask 4 + payload must fit).
#define HA_WS_RX_FRAME_MAX (HA_RXBUF_CAP - 14)
// Servers must ping: browsers never SEND pings, they only ANSWER them, so an
// idle WS client would otherwise be reaped by the idle timeout below while
// waiting in a lobby or watching a reveal.
#define HA_WS_PING_MS 5000
#define HA_CLIENT_IDLE_MS 20000 // only reached if a client answered NO pings
// Per-CALL send deadline: client sockets are O_NONBLOCK, so lwIP ignores
// SO_SNDTIMEO and a full TX buffer surfaces as EAGAIN. send_all() waits for
// writability via select() under this deadline instead of failing the send.
#define HA_SEND_DEADLINE_MS 3000
#define HA_ETAG "\"" "998f1f2e" "\"" // CRC32 of the embedded bundle (ha_bundle.h)

// WiFi bring-up buffer trims, byte-for-byte the values wlan_evil_portal.c uses:
// the defaults ("static_rx 10 x 1600 + dynamic_rx 32") OOM the heap on this board.
#define HA_WIFI_STATIC_RX 2
#define HA_WIFI_DYNAMIC_RX 4
#define HA_WIFI_DYNAMIC_TX 8

// Heap floor for esp_wifi_init(), measured inputs: after bt_stop_stack() and
// BEFORE the engine's ~45 KB allocation (it used to be made first, splitting
// the heap and clobbering largest-block). Same preconditions as
// wlan_evil_portal.c's proven bring-up on this exact board (BLE stopped, no
// engine), so we adopt its measured floors verbatim:
//   EP_MIN_FREE_INTERNAL 56 KB, EP_MIN_LARGEST_INTERNAL 28 KB.
// esp_wifi_init() needs one large CONTIGUOUS internal block; the largest-block
// floor is the one the old ordering broke.
#define HA_WIFI_MIN_FREE_INTERNAL (56 * 1024)
#define HA_WIFI_MIN_LARGEST_INTERNAL (28 * 1024)

// ---- session state ----
enum {
    HA_STATE_STOPPED = 0,
    HA_STATE_STARTING = 1,
    HA_STATE_LIVE = 2,
};

static volatile int s_state = HA_STATE_STOPPED;
static volatile bool s_request_start = false;
static volatile bool s_request_stop = false;
static TaskHandle_t s_task = NULL;
static EventGroupHandle_t s_events = NULL;
#define HA_EV_START (1 << 0)
#define HA_EV_STOP (1 << 1)
#define HA_EV_EXIT (1 << 2)

// Task stack in BYTES (ESP-IDF xTaskCreate unit). Large: the task runs the
// WiFi bring-up and the select() server loop.
#define HA_TASK_STACK 14336

static esp_netif_t* s_ap_netif = NULL;
static bool s_netif_done = false; // esp_netif_init + default event loop, once ever
static bool s_wifi_up = false;
static bool s_bt_was_on = false;
static int s_listen_fd = -1;
static int s_dns_fd = -1;
// WS TX mutex: ws frames are written from BOTH the net task (this file's
// server loop) and the GUI thread (ha_engine_select_game -> selectGame ->
// pushAll -> ha_net_broadcast_ws). A FreeRTOS mutex (not a FuriMutex) because
// the holders call lwIP send/select directly, and because its priority
// inheritance keeps the GUI thread from being starved behind the net task.
// Deadlock-free: it is the ONLY lock either path takes while held, holders
// never acquire anything else inside the critical section, and the waits are
// bounded (send_all's deadline), so no hold-and-wait cycle can form.
static SemaphoreHandle_t s_ws_tx_mutex = NULL;

// ---- per-client connection ----
typedef enum {
    HA_CS_HTTP, // reading the request
    HA_CS_WS,   // upgraded; parsing frames
} HaClientState;

typedef struct {
    int fd;
    HaClientState st;
    uint32_t wsId; // engine connection id (1-based; 0 = none yet)
    uint32_t last_rx_ms;    // any received byte, incl. pongs, refreshes this
    uint32_t last_ping_ms;  // last server-initiated WS ping
    char rx[HA_RXBUF_CAP + 1]; // +1: kept NUL-terminated at rx_len at all times
    int rx_len;
    // Heap, allocated in clients_init() for the app's session only. 5 x 2 KB of
    // permanent .bss here is what cost BLE Detector its 48 KB/12 KB gate.
    char* msg; // WS text message accumulation (fragmented frames)
    int msg_len;
    int ws_skip; // >0: draining an oversized inbound frame we refused to buffer
    bool dead; // marked for close; only the server loop closes sockets
} HaClient;

static HaClient s_clients[HA_NET_MAX_CLIENTS];
static int s_client_count = 0;

// ---- status line for the dashboard ----
static char s_status[32] = "";

static void status_set(const char* txt) {
    strncpy(s_status, txt, sizeof(s_status) - 1);
    s_status[sizeof(s_status) - 1] = '\0';
}

// ===========================================================================
// tiny SHA-1 + base64 (WebSocket handshake needs exactly one of each)
// ===========================================================================

static void ha_sha1(const uint8_t* data, size_t len, uint8_t out[20]) {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    size_t total = len;
    // message length in bits, appended after padding
    size_t padded = ((len + 9) + 63) & ~(size_t)63;
    uint8_t block[64];
    size_t i = 0;
    while(i < padded) {
        size_t n = 0;
        for(size_t j = 0; j < 64; j++, i++) {
            if(i < len) {
                block[j] = data[i];
                n = j + 1;
            } else if(i == len) {
                block[j] = 0x80;
                n = j + 1;
            } else {
                block[j] = 0;
            }
        }
        if(i == padded) {
            uint64_t bits = (uint64_t)total * 8;
            for(int k = 0; k < 8; k++) block[63 - k] = (uint8_t)(bits >> (8 * k));
            n = 64;
        }
        (void)n;
        uint32_t w[80];
        for(int k = 0; k < 16; k++)
            w[k] = ((uint32_t)block[k * 4] << 24) | ((uint32_t)block[k * 4 + 1] << 16) |
                   ((uint32_t)block[k * 4 + 2] << 8) | (uint32_t)block[k * 4 + 3];
        for(int k = 16; k < 80; k++)
            w[k] = (w[k - 3] ^ w[k - 8] ^ w[k - 14] ^ w[k - 16]) << 1 |
                   ((w[k - 3] ^ w[k - 8] ^ w[k - 14] ^ w[k - 16]) >> 31);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for(int k = 0; k < 80; k++) {
            uint32_t f, kk;
            if(k < 20) {
                f = (b & c) | ((~b) & d);
                kk = 0x5A827999u;
            } else if(k < 40) {
                f = b ^ c ^ d;
                kk = 0x6ED9EBA1u;
            } else if(k < 60) {
                f = (b & c) | (b & d) | (c & d);
                kk = 0x8F1BBCDCu;
            } else {
                f = b ^ c ^ d;
                kk = 0xCA62C1D6u;
            }
            uint32_t tmp = ((a << 5) | (a >> 27)) + f + e + kk + w[k];
            e = d;
            d = c;
            c = (b << 30) | (b >> 2);
            b = a;
            a = tmp;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
    }
    for(int k = 0; k < 5; k++) {
        out[k * 4] = (uint8_t)(h[k] >> 24);
        out[k * 4 + 1] = (uint8_t)(h[k] >> 16);
        out[k * 4 + 2] = (uint8_t)(h[k] >> 8);
        out[k * 4 + 3] = (uint8_t)h[k];
    }
}

static size_t ha_base64(const uint8_t* in, size_t len, char* out) {
    static const char* tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for(size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if(i + 1 < len) v |= (uint32_t)in[i + 1] << 8;
        if(i + 2 < len) v |= (uint32_t)in[i + 2];
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = (i + 1 < len) ? tbl[(v >> 6) & 63] : '=';
        out[o++] = (i + 2 < len) ? tbl[v & 63] : '=';
    }
    out[o] = '\0';
    return o;
}

// ===========================================================================
// bounded blocking send
// ===========================================================================

// Send len bytes, tolerating EAGAIN on the O_NONBLOCK client sockets: wait
// for writability with select() under a per-CALL deadline so a stalled phone
// delays the send (bounded) instead of truncating the response and closing.
static bool send_all(int fd, const char* data, size_t len) {
    uint32_t start_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
    size_t off = 0;
    while(off < len) {
        int n = send(fd, data + off, len - off, 0);
        if(n > 0) {
            off += (size_t)n;
            continue;
        }
        if(n == 0) return false; // TCP should never do this; treat as fatal
        if(errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return false;
        uint32_t elapsed = (uint32_t)(esp_timer_get_time() / 1000LL) - start_ms;
        if(elapsed >= HA_SEND_DEADLINE_MS) return false;
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = (suseconds_t)((HA_SEND_DEADLINE_MS - elapsed) * 1000);
        if(select(fd + 1, NULL, &wfds, NULL, &tv) <= 0) return false;
    }
    return true;
}

// ===========================================================================
// WebSocket framing
// ===========================================================================

// Send one control frame (ping/pong/close) under the TX mutex so it cannot
// interleave with a frame another thread is mid-writing.
static bool ws_send_ctrl(int fd, uint8_t opcode, const uint8_t* payload, size_t len) {
    if(fd < 0 || !s_ws_tx_mutex || len > 125) return false;
    uint8_t hdr[2] = {(uint8_t)(0x80 | opcode), (uint8_t)len};
    xSemaphoreTake(s_ws_tx_mutex, portMAX_DELAY);
    bool ok =
        send_all(fd, (const char*)hdr, 2) &&
        (len == 0 || send_all(fd, (const char*)payload, len));
    xSemaphoreGive(s_ws_tx_mutex);
    return ok;
}

// Send one text message as one or more WS frames. Messages above
// HA_WS_FRAME_MAX go out as RFC 6455 fragmented frames (first frame FIN=0,
// continuations, final FIN=1) so no single send() needs a giant buffer.
// The TX mutex is held across the WHOLE message write: the two send() calls
// (header, payload) must never interleave with another thread's frame.
static bool ws_send_frame(int fd, const char* data, size_t len) {
    if(fd < 0 || len == 0 || !s_ws_tx_mutex) return false;
    xSemaphoreTake(s_ws_tx_mutex, portMAX_DELAY);
    bool ok = true;
    size_t off = 0;
    while(ok && off < len) {
        size_t chunk = len - off;
        if(chunk > HA_WS_FRAME_MAX) chunk = HA_WS_FRAME_MAX;
        bool fin = (off + chunk >= len);
        uint8_t hdr[4];
        int hlen = 0;
        hdr[hlen++] = (uint8_t)((off == 0 ? 0x01 : 0x00) | (fin ? 0x80 : 0x00));
        if(chunk < 126) {
            hdr[hlen++] = (uint8_t)chunk;
        } else {
            hdr[hlen++] = 126;
            hdr[hlen++] = (uint8_t)(chunk >> 8);
            hdr[hlen++] = (uint8_t)chunk;
        }
        ok = send_all(fd, (const char*)hdr, (size_t)hlen) &&
             send_all(fd, data + off, chunk);
        off += chunk;
    }
    xSemaphoreGive(s_ws_tx_mutex);
    return ok;
}

bool ha_net_send_ws(uint32_t wsId, const char* data, size_t len) {
    if(!wsId || !data) return false;
    for(int i = 0; i < HA_NET_MAX_CLIENTS; i++) {
        if(s_clients[i].wsId == wsId && s_clients[i].st == HA_CS_WS) {
            return ws_send_frame(s_clients[i].fd, data, len);
        }
    }
    return false;
}

void ha_net_broadcast_ws(const char* data, size_t len) {
    if(!data) return;
    for(int i = 0; i < HA_NET_MAX_CLIENTS; i++) {
        if(s_clients[i].st == HA_CS_WS && !s_clients[i].dead) {
            ws_send_frame(s_clients[i].fd, data, len);
        }
    }
}

int ha_net_client_count(void) {
    return s_client_count;
}

// ===========================================================================
// DNS: wildcard A hijack (mirrors upstream's DNSServer("*") and wlan's hijack)
// ===========================================================================

static void dns_answer(const uint8_t* q, int qlen, const struct sockaddr_in* to) {
    if(qlen < 12 || qlen > 512) return;
    uint8_t buf[512];
    memcpy(buf, q, qlen);
    // Walk the question's QNAME (labels until root NUL), then read QTYPE/QCLASS.
    int i = 12;
    while(i < qlen && buf[i]) i += buf[i] + 1;
    i++; // skip root NUL
    if(i + 4 > qlen) return;
    uint16_t qtype = (uint16_t)(buf[i] << 8 | buf[i + 1]);
    if(qtype != 1) { // only A; AAAA gets NOERROR/empty so the OS falls back to A
        uint16_t flags = 0x8180; // QR=1, RD=1, RA=1, RCODE=0
        buf[2] = (uint8_t)(flags >> 8);
        buf[3] = (uint8_t)flags;
        buf[6] = buf[7] = 0; // ANCOUNT = 0
        buf[8] = buf[9] = 0;
        buf[10] = buf[11] = 0;
        sendto(s_dns_fd, buf, i + 4, 0, (const struct sockaddr*)to, sizeof(*to));
        return;
    }
    // QR=1 AA=1 RD=1, QDCOUNT 1, ANCOUNT 1
    buf[2] = 0x85;
    buf[3] = 0x80;
    buf[6] = 0;
    buf[7] = 1;
    buf[8] = buf[9] = buf[10] = buf[11] = 0;
    int o = i + 4; // after question
    // The answer below is 16 bytes; a maximum-size question ends at 512.
    if(o + 16 > (int)sizeof(buf)) return;
    // Answer: name pointer to the question, A, IN, TTL 60, RDLENGTH 4
    buf[o++] = 0xC0;
    buf[o++] = 0x0C;
    buf[o++] = 0;
    buf[o++] = 1; // TYPE A
    buf[o++] = 0;
    buf[o++] = 1; // CLASS IN
    buf[o++] = 0;
    buf[o++] = 0;
    buf[o++] = 0;
    buf[o++] = 60; // TTL
    buf[o++] = 0;
    buf[o++] = 4; // RDLENGTH
    uint32_t ip = htonl((uint32_t)((uint32_t)HA_AP_IP_A << 24 | (uint32_t)HA_AP_IP_B << 16 | (uint32_t)HA_AP_IP_C << 8 | (uint32_t)HA_AP_IP_D)); // HA_AP_IP_STR
    memcpy(buf + o, &ip, 4);
    o += 4;
    sendto(s_dns_fd, buf, o, 0, (const struct sockaddr*)to, sizeof(*to));
}

// ===========================================================================
// HTTP responses
// ===========================================================================

#include "ha_bundle.h"

static const char* probe_uris[] = {
    // Android (AOSP / Samsung / most OEMs)
    "/generate_204",
    "/gen_204",
    // Windows NCSI / NLA
    "/connecttest.txt",
    "/ncsi.txt",
    "/redirect",
    "/fwlink",
    // Firefox detectportal
    "/canonical.html",
    "/success.txt",
    // Ubuntu NetworkManager connectivity check
    "/connectivity-check.html",
};

static const char* fast_reject_uris[] = {
    "/wpad.dat",
    "/wpad.da",
    "/proxy.pac",
    "/favicon.ico",
};

static bool uri_is(const char* path, int plen, const char* cand) {
    size_t n = strlen(cand);
    if((size_t)plen < n) return false;
    if(strncmp(path, cand, n) != 0) return false;
    // exact match (esp_httpd compares pre-query paths; we strip queries at parse)
    return (size_t)plen == n;
}

// 302 the OS captive-portal probe onto the app (wlan's proven probe handler).
static bool respond_probe(int fd) {
    const char* resp =
        "HTTP/1.1 302 Found\r\n"
        "Location: " HA_PORTAL_URL "\r\n"
        "Connection: close\r\n"
        "Cache-Control: no-store\r\n"
        "Content-Length: 0\r\n"
        "\r\n";
    bool ok = send_all(fd, resp, strlen(resp));
    return ok;
}

static bool respond_captive_api(int fd) {
    // RFC 8908. DHCP option 114 points HERE, not at the portal: pointing it at
    // the HTML app makes phones discard the whole mechanism (upstream's note).
    const char* body = "{\"captive\":true,\"user-portal-url\":\"" HA_PORTAL_URL "\"}";
    char hdr[192];
    int n = snprintf(
        hdr,
        sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/captive+json\r\n"
        "Cache-Control: no-store\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n\r\n",
        (int)strlen(body));
    if(!send_all(fd, hdr, (size_t)n)) return false;
    return send_all(fd, body, strlen(body));
}

// Minimal landing for non-browser agents (OS probes that fall through to the
// catch-all) — keeps the 63 KB bundle off sockets that are only checking.
static bool respond_landing(int fd) {
    const char* body =
        "<!doctype html><meta name=viewport content='width=device-width,initial-scale=1'>"
        "<body style='margin:0;background:#0b0b12;color:#eee;text-align:center;"
        "font:16px system-ui,sans-serif;padding:2.5em 1em'><h2>Hotspot Arcade</h2>"
        "<p>Open <b>" HA_AP_IP_STR "</b> in your browser to play.</p></body>";
    char hdr[160];
    int n = snprintf(
        hdr,
        sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html\r\n"
        "Cache-Control: no-store\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n\r\n",
        (int)strlen(body));
    if(!send_all(fd, hdr, (size_t)n)) return false;
    return send_all(fd, body, strlen(body));
}

// The game itself: gzip-compressed bundle straight out of flash.
static bool respond_bundle(int fd, bool etag_match) {
    if(etag_match) {
        const char* r304 =
            "HTTP/1.1 304 Not Modified\r\n"
            "ETag: " HA_ETAG "\r\n"
            "Connection: close\r\n\r\n";
        return send_all(fd, r304, strlen(r304));
    }
    char hdr[256];
    int n = snprintf(
        hdr,
        sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Encoding: gzip\r\n"
        "Content-Length: %u\r\n"
        "ETag: " HA_ETAG "\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: close\r\n\r\n",
        (unsigned)HA_BUNDLE_LEN);
    if(!send_all(fd, hdr, (size_t)n)) return false;
    // Stream in ~2 KB slices so lwIP's small socket buffers never overflow.
    for(size_t off = 0; off < HA_BUNDLE_LEN; off += 2048) {
        size_t chunk = HA_BUNDLE_LEN - off;
        if(chunk > 2048) chunk = 2048;
        if(!send_all(fd, (const char*)(ha_bundle_gz + off), chunk)) return false;
    }
    return true;
}

static bool respond_ws_upgrade(int fd, const char* ws_key) {
    const char* guid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    char seed[96];
    snprintf(seed, sizeof(seed), "%s%s", ws_key, guid);
    uint8_t digest[20];
    ha_sha1((const uint8_t*)seed, strlen(seed), digest);
    char accept[32];
    ha_base64(digest, 20, accept);
    char resp[256];
    int n = snprintf(
        resp,
        sizeof(resp),
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: %s\r\n\r\n",
        accept);
    return send_all(fd, resp, (size_t)n);
}

// ===========================================================================
// request handling
// ===========================================================================

typedef struct {
    char path[128];
    char ua[128];
    char ws_key[32];
    bool is_ws;
    bool etag_match;
} HaRequest;

// Parse a complete header block out of the client's rx buffer. The buffer is
// kept NUL-terminated at rx_len by every writer (recv append, memmove here,
// ws_feed) so strstr can never run past the live bytes onto a stale
// terminator, and the header length is bounds-checked before rx_len is
// adjusted -- the old code could drive rx_len negative on a pipelined
// partial request and make the next recv write before the buffer.
static bool parse_request(HaClient* c, HaRequest* rq) {
    memset(rq, 0, sizeof(*rq));
    if(c->rx_len <= 0) return false;
    c->rx[c->rx_len] = '\0';
    const char* end = strstr(c->rx, "\r\n\r\n");
    if(!end) return false;
    size_t hdr_len = (size_t)(end - c->rx) + 4;
    if(hdr_len > (size_t)c->rx_len) return false; // stale terminator paranoia

    // Request line: METHOD SP PATH SP HTTP/1.x
    const char* sp = memchr(c->rx, ' ', end - c->rx);
    if(!sp) return false;
    const char* p = sp + 1;
    const char* e = memchr(p, ' ', (size_t)(end - p));
    if(!e) return false;
    size_t plen = (size_t)(e - p);
    if(plen >= sizeof(rq->path)) plen = sizeof(rq->path) - 1;
    memcpy(rq->path, p, plen);
    rq->path[plen] = '\0';
    // strip query string (esp_httpd matches pre-query; so do we)
    char* q = strchr(rq->path, '?');
    if(q) *q = '\0';

    // headers, one per line, case-insensitive names we care about
    for(const char* line = e + 1; line < end;) {
        const char* leol = memchr(line, '\n', (size_t)(end - line));
        if(!leol) break;
        const char* colon = memchr(line, ':', (size_t)(leol - line));
        if(colon) {
            size_t nlen = (size_t)(colon - line);
            const char* v = colon + 1;
            while(v < leol && (*v == ' ' || *v == '\t')) v++;
            size_t vlen = (size_t)(leol - v);
            while(vlen && (v[vlen - 1] == '\r')) vlen--;
            if(nlen == 10 && strncasecmp(line, "User-Agent", 10) == 0) {
                if(vlen > sizeof(rq->ua) - 1) vlen = sizeof(rq->ua) - 1;
                memcpy(rq->ua, v, vlen);
                rq->ua[vlen] = '\0';
            } else if(nlen == 14 && strncasecmp(line, "Sec-WebSocket-Key", 14) == 0) {
                if(vlen > sizeof(rq->ws_key) - 1) vlen = sizeof(rq->ws_key) - 1;
                memcpy(rq->ws_key, v, vlen);
                rq->ws_key[vlen] = '\0';
            } else if(nlen == 7 && strncasecmp(line, "Upgrade", 7) == 0) {
                rq->is_ws = (strncasecmp(v, "websocket", 9) == 0);
            } else if(nlen == 13 && strncasecmp(line, "If-None-Match", 13) == 0) {
                rq->etag_match = (vlen == strlen(HA_ETAG) && strncmp(v, HA_ETAG, vlen) == 0);
            }
        }
        line = leol + 1;
    }
    // Consume the header only after parsing it (the old code memmoved FIRST,
    // then parsed the moved bytes -- garbage whenever a request was
    // pipelined). Pipelined bytes stay for the next round.
    c->rx_len -= (int)hdr_len;
    if(c->rx_len > 0) memmove(c->rx, end + 4, (size_t)c->rx_len);
    c->rx[c->rx_len] = '\0';
    return true;
}

// Handle one parsed request. Returns the next client state; false = close.
static bool handle_request(HaClient* c, HaRequest* rq) {
    int plen = (int)strlen(rq->path);

    for(size_t i = 0; i < sizeof(probe_uris) / sizeof(probe_uris[0]); i++) {
        if(uri_is(rq->path, plen, probe_uris[i])) {
            ESP_LOGI(TAG, "probe %s -> 302 %s", rq->path, HA_PORTAL_URL);
            respond_probe(c->fd);
            return false; // Connection: close
        }
    }
    // Apple CNA: same 302 treatment (wlan's no-bridge path). The OS opens its
    // sign-in sheet at the portal and the player is in the game.
    if(uri_is(rq->path, plen, "/hotspot-detect.html") ||
       uri_is(rq->path, plen, "/library/test/success.html") ||
       uri_is(rq->path, plen, "/success.html")) {
        respond_probe(c->fd);
        return false;
    }
    for(size_t i = 0; i < sizeof(fast_reject_uris) / sizeof(fast_reject_uris[0]); i++) {
        if(uri_is(rq->path, plen, fast_reject_uris[i])) {
            const char* r404 =
                "HTTP/1.1 404 Not Found\r\nConnection: close\r\nCache-Control: "
                "no-store\r\nContent-Length: 0\r\n\r\n";
            send_all(c->fd, r404, strlen(r404));
            return false;
        }
    }
    if(uri_is(rq->path, plen, HA_CAPTIVE_API_PATH)) {
        respond_captive_api(c->fd);
        return false;
    }
    if(rq->is_ws && rq->ws_key[0]) {
        if(respond_ws_upgrade(c->fd, rq->ws_key)) {
            c->st = HA_CS_WS;
            // wsId = slot+1, stable for the connection's lifetime
            for(int i = 0; i < HA_NET_MAX_CLIENTS; i++) {
                if(&s_clients[i] == c) c->wsId = (uint32_t)(i + 1);
            }
            ESP_LOGI(TAG, "WS connected fd=%d wsId=%u", c->fd, (unsigned)c->wsId);
            return true; // stay open, switch to frame parsing
        }
        return false;
    }
    // Everything else (/, /index.html, random paths): the game for browsers,
    // the tiny landing for OS probes with no Mozilla UA (upstream's rule —
    // serving the bundle to every probe storms the heap on small sockets).
    bool browser = strstr(rq->ua, "Mozilla") != NULL;
    if(!browser) {
        respond_landing(c->fd);
        return false;
    }
    respond_bundle(c->fd, rq->etag_match);
    return false;
}

// ===========================================================================
// WS frame parsing (client frames are masked)
// ===========================================================================

static void ws_close_client(HaClient* c) {
    c->dead = true;
}

// Process WS bytes in c->rx. Returns false to drop the connection.
static bool ws_feed(HaClient* c) {
    while(c->rx_len >= 2) {
        // Draining an oversized frame we refused to buffer: discard its
        // payload as it arrives, keep the connection (the old code closed it).
        if(c->ws_skip > 0) {
            int take = c->ws_skip < c->rx_len ? c->ws_skip : c->rx_len;
            c->rx_len -= take;
            c->ws_skip -= take;
            if(c->rx_len > 0) memmove(c->rx, c->rx + take, (size_t)c->rx_len);
            c->rx[c->rx_len] = '\0';
            continue;
        }
        const uint8_t* p = (const uint8_t*)c->rx;
        bool fin = (p[0] & 0x80) != 0;
        int opcode = p[0] & 0x0F;
        bool masked = (p[1] & 0x80) != 0;
        uint64_t plen = p[1] & 0x7F;
        int hdrlen = 2;
        if(plen == 126) {
            if(c->rx_len < 4) break;
            plen = ((uint64_t)p[2] << 8) | p[3];
            hdrlen = 4;
        } else if(plen == 127) {
            if(c->rx_len < 10) break;
            plen = 0;
            for(int k = 2; k < 10; k++) plen = (plen << 8) | p[k];
            hdrlen = 10;
        }
        if(!masked) {
            // Browsers always mask; an unmasked client frame is a protocol error.
            ESP_LOGW(TAG, "ws unmasked frame, closing");
            return false;
        }
        if(c->rx_len < hdrlen + 4 + (int)plen) break; // wait for the rest
        if(plen > 65535) { // 64-bit length: bogus/hostile, will not fit a sane drain
            ESP_LOGW(TAG, "ws frame absurd (%llu), closing", (unsigned long long)plen);
            return false;
        }
        bool oversize =
            (plen > HA_WS_RX_FRAME_MAX) || !c->msg ||
            (c->msg_len + (int)plen > HA_WS_MSG_MAX);
        if(oversize) {
            // Refuse to buffer a frame we cannot hold, but do NOT close: a
            // phone that posts something big stays connected, only this
            // message is discarded.
            ESP_LOGW(TAG, "ws frame too big (%llu), draining", (unsigned long long)plen);
            c->msg_len = 0;
            c->ws_skip = (int)plen;
            c->rx_len -= hdrlen + 4; // consume header + mask; payload drains above
            if(c->rx_len > 0) memmove(c->rx, p + hdrlen + 4, (size_t)c->rx_len);
            c->rx[c->rx_len] = '\0';
            continue;
        }
        const uint8_t* mask = p + hdrlen;
        const uint8_t* payload = p + hdrlen + 4;

        if(opcode == 0x8) { // close
            ws_send_ctrl(c->fd, 0x88, NULL, 0);
            return false;
        }
        if(opcode == 0x9) { // ping -> pong (echo payload, control frames <=125 B)
            ws_send_ctrl(c->fd, 0x8A, plen <= 125 ? payload : NULL, plen <= 125 ? (size_t)plen : 0);
        } else if(opcode == 0xA) { // pong: activity; last_rx_ms refreshes in the
                                  // server loop's recv path
        } else if(opcode == 0x1 || opcode == 0x0) { // text / continuation
            for(uint64_t k = 0; k < plen; k++)
                c->msg[c->msg_len + (int)k] = (char)(payload[k] ^ mask[k & 3]);
            c->msg_len += (int)plen;
            if(fin && c->msg_len > 0 && c->msg) {
                c->msg[c->msg_len] = '\0';
                ha_engine_ws_input(c->wsId, c->msg);
                c->msg_len = 0;
            }
        }
        // unknown opcodes: skip payload (data frames are refused at dispatch)
        c->rx_len -= hdrlen + 4 + (int)plen;
        if(c->rx_len > 0) memmove(c->rx, c->rx + hdrlen + 4 + plen, (size_t)c->rx_len);
        c->rx[c->rx_len] = '\0';
    }
    return true;
}

// ===========================================================================
// session lifecycle
// ===========================================================================

static bool sockets_open(void) {
    s_listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if(s_listen_fd < 0) {
        ESP_LOGE(TAG, "listen socket: errno %d", errno);
        return false;
    }
    int one = 1;
    setsockopt(s_listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(80);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if(bind(s_listen_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 ||
       listen(s_listen_fd, 4) < 0) {
        ESP_LOGE(TAG, "bind/listen failed: errno %d", errno);
        close(s_listen_fd);
        s_listen_fd = -1;
        return false;
    }
    fcntl(s_listen_fd, F_SETFL, O_NONBLOCK);

    s_dns_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if(s_dns_fd < 0) {
        ESP_LOGE(TAG, "dns socket: errno %d", errno);
        close(s_listen_fd);
        s_listen_fd = -1;
        return false;
    }
    struct sockaddr_in daddr = {0};
    daddr.sin_family = AF_INET;
    daddr.sin_port = htons(53);
    daddr.sin_addr.s_addr = htonl(INADDR_ANY);
    if(bind(s_dns_fd, (struct sockaddr*)&daddr, sizeof(daddr)) < 0) {
        ESP_LOGE(TAG, "dns bind failed: errno %d", errno);
        close(s_dns_fd);
        s_dns_fd = -1;
        close(s_listen_fd);
        s_listen_fd = -1;
        return false;
    }
    fcntl(s_dns_fd, F_SETFL, O_NONBLOCK);
    return true;
}

static void sockets_close(void) {
    for(int i = 0; i < HA_NET_MAX_CLIENTS; i++) {
        if(s_clients[i].fd >= 0) {
            close(s_clients[i].fd);
            s_clients[i].fd = -1;
        }
        s_clients[i].st = HA_CS_HTTP;
        s_clients[i].wsId = 0;
        s_clients[i].rx_len = 0;
        s_clients[i].msg_len = 0;
        s_clients[i].ws_skip = 0;
        s_clients[i].last_ping_ms = 0;
        s_clients[i].dead = false;
    }
    s_client_count = 0;
    if(s_listen_fd >= 0) {
        close(s_listen_fd);
        s_listen_fd = -1;
    }
    if(s_dns_fd >= 0) {
        close(s_dns_fd);
        s_dns_fd = -1;
    }
}

static void clients_init(void) {
    for(int i = 0; i < HA_NET_MAX_CLIENTS; i++) {
        s_clients[i].fd = -1;
        s_clients[i].st = HA_CS_HTTP;
        s_clients[i].wsId = 0;
        s_clients[i].last_rx_ms = 0;
        s_clients[i].last_ping_ms = 0;
        s_clients[i].rx_len = 0;
        s_clients[i].rx[0] = '\0';
        s_clients[i].msg_len = 0;
        s_clients[i].ws_skip = 0;
        s_clients[i].dead = false;
        if(!s_clients[i].msg) s_clients[i].msg = malloc(HA_WS_MSG_MAX + 1);
        if(s_clients[i].msg) s_clients[i].msg[0] = '\0';
    }
}

// Return the per-client WS message buffers. A client without one simply cannot
// accept a WS text message; ws_feed() refuses that explicitly rather than
// writing through a NULL.
static void clients_deinit(void) {
    for(int i = 0; i < HA_NET_MAX_CLIENTS; i++) {
        free(s_clients[i].msg);
        s_clients[i].msg = NULL;
        s_clients[i].msg_len = 0;
    }
}

// DHCP announcement: DNS resolver (option 6) + RFC 8910 captive URI (option 114)
// in one stopped window — the sequence upstream's apAnnouncePortal established.
static void ap_announce_portal(void) {
    if(!s_ap_netif) return;
    esp_netif_dns_info_t dns = {0};
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = htonl(
        (uint32_t)(HA_AP_IP_A << 24 | HA_AP_IP_B << 16 | HA_AP_IP_C << 8 | HA_AP_IP_D));
    esp_netif_dhcps_stop(s_ap_netif);
    esp_netif_set_dns_info(s_ap_netif, ESP_NETIF_DNS_MAIN, &dns);
    uint8_t offer = 0x02; // OFFER_DNS: "also send option 6" (upstream's value)
    esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER,
                           &offer, sizeof(offer));
    // esp_netif keeps the POINTER, so this buffer must outlive the call.
    static char captive_uri[40];
    snprintf(captive_uri, sizeof(captive_uri), "http://" HA_AP_IP_STR "%s", HA_CAPTIVE_API_PATH);
    esp_err_t cp = esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET,
                                         ESP_NETIF_CAPTIVEPORTAL_URI, captive_uri,
                                         strlen(captive_uri));
    esp_netif_dhcps_start(s_ap_netif);
    ESP_LOGI(TAG, "DHCP: option6=yes option114=%s url=%s", cp == ESP_OK ? "ok" : "FAIL",
             captive_uri);
}

static bool ap_bring_up(void) {
    if(!s_netif_done) {
        esp_netif_init();
        esp_err_t evl = esp_event_loop_create_default();
        if(evl != ESP_OK && evl != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "event_loop_create: %s", esp_err_to_name(evl));
        }
        s_netif_done = true;
    }
    if(!s_ap_netif) {
        s_ap_netif = esp_netif_create_default_wifi_ap();
        if(!s_ap_netif) {
            ESP_LOGE(TAG, "AP netif alloc FAILED");
            return false;
        }
        esp_netif_dhcps_stop(s_ap_netif);
        esp_netif_ip_info_t ip_info = {0};
        IP4_ADDR(&ip_info.ip, HA_AP_IP_A, HA_AP_IP_B, HA_AP_IP_C, HA_AP_IP_D);
        IP4_ADDR(&ip_info.gw, HA_AP_IP_A, HA_AP_IP_B, HA_AP_IP_C, HA_AP_IP_D);
        IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);
        esp_err_t ip_err = esp_netif_set_ip_info(s_ap_netif, &ip_info);
        ESP_LOGI(TAG, "AP IP " HA_AP_IP_STR "/24: %s", esp_err_to_name(ip_err));
    }

    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    // Captive-portal AP trims for a no-PSRAM board. wlan_evil_portal.c proved
    // the three buffer counts; the AMPDU/NVS extras are pure fat for this use
    // case (small HTML/WS pages over 1-2 phone links):
    //   static_rx_buf_num  10 -> 2 : saves 8 x 1664 B ~ 13 KB permanently
    //                                 (static RX buffers are all pre-allocated)
    //   dynamic_rx_buf_num 32 -> 4 : caps worst-case on-demand RX ~ 28 x 1.6 KB
    //                                 (only allocated as frames arrive)
    //   dynamic_tx_buf_num 32 -> 8 : same idea on the TX side
    //   ampdu_rx_enable    1 -> 0 : skips per-station BlockAck RX reordering
    //                                 buffers (~2-3 KB per associated station)
    //   ampdu_tx_enable    1 -> 0 : skips TX AMPDU aggregation buffers
    //                                 (~1-2 KB); single-frame TX is fine for
    //                                 <2 KB chunks streamed from flash
    //   nvs_enable         1 -> 0 : no WiFi NVS handle / config sector; we use
    //                                 WIFI_STORAGE_RAM anyway (saves a few
    //                                 hundred B + no NVS writes)
    // Left alone (reviewed, deliberately unchanged):
    //   tx_buf_type = 1 (dynamic TX buffers from the heap -- static TX would
    //     pre-reserve static_tx_buf_num x 1.6 KB and save nothing on average)
    //   mgmt_sbuf_num default (small fixed mgmt short buffers; needed for
    //     association/beacon handling -- trimming risks associations failing)
    //   beacon_max_len default (752 B) -- the beacon must carry the RSN/country
    //     IE set for phones to associate cleanly; shrinking it is a risk with
    //     no meaningful saving
    wcfg.static_rx_buf_num = HA_WIFI_STATIC_RX;
    wcfg.dynamic_rx_buf_num = HA_WIFI_DYNAMIC_RX;
    wcfg.dynamic_tx_buf_num = HA_WIFI_DYNAMIC_TX;
    wcfg.ampdu_rx_enable = 0;
    wcfg.ampdu_tx_enable = 0;
    wcfg.nvs_enable = 0;
    esp_err_t err = esp_wifi_init(&wcfg);
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_init: %s", esp_err_to_name(err));
        return false;
    }
    esp_wifi_set_storage(WIFI_STORAGE_RAM);

    wifi_config_t ap_cfg = {0};
    strncpy((char*)ap_cfg.ap.ssid, HA_AP_SSID, 32);
    ap_cfg.ap.ssid_len = strlen(HA_AP_SSID);
    ap_cfg.ap.channel = HA_AP_CHANNEL;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    ap_cfg.ap.max_connection = HA_AP_MAX_CONN;
    ap_cfg.ap.beacon_interval = 100;

    err = esp_wifi_set_mode(WIFI_MODE_AP);
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "set_mode: %s", esp_err_to_name(err));
        esp_wifi_deinit();
        return false;
    }
    err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "set_config: %s", esp_err_to_name(err));
        esp_wifi_deinit();
        return false;
    }
    err = esp_wifi_start();
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_start: %s", esp_err_to_name(err));
        esp_wifi_deinit();
        return false;
    }
    s_wifi_up = true;

    /* XP: hosting the arcade AP is a WiFi session. Deeds are async and capped
     * per app (20/day), so restarts cannot farm it. */
    dolphin_deed(DolphinDeedWifiPortal);

    vTaskDelay(pdMS_TO_TICKS(200));
    ap_announce_portal();
    return true;
}

static void ap_take_down(void) {
    if(s_wifi_up) {
        esp_wifi_stop();
        esp_wifi_deinit();
        s_wifi_up = false;
    }
}

// Restore the BLE stack exactly once per failed/finished session, mirroring
// the bt_stop_stack() at session_start().
static void bt_restore(void) {
    if(!s_bt_was_on) return;
    Bt* bt = furi_record_open(RECORD_BT);
    bt_start_stack(bt);
    furi_record_close(RECORD_BT);
    s_bt_was_on = false;
}

static void session_stop(void) {
    status_set("stopping");
    sockets_close();       // reverse order of session_start():
    ap_take_down();        // sockets, then radio,
    ha_engine_stop();      // engine LAST (it was started LAST),
    bt_restore();          // then BLE back up
    s_state = HA_STATE_STOPPED;
    status_set("stopped");
    ESP_LOGI(TAG, "session stopped, free internal=%u", (unsigned)ha_ui_free_heap());
}

static bool session_start(void) {
    s_state = HA_STATE_STARTING;
    status_set("starting");

    // 1. Free the BLE stack first: on this board the BLE stack alone eats ~68 KB
    // of the internal heap the WiFi stack needs (wlan_app's proven sequence).
    // The engine is deliberately NOT started yet: its ~45 KB single allocation
    // splits the heap and used to starve esp_wifi_init()'s contiguous block.
    Bt* bt = furi_record_open(RECORD_BT);
    s_bt_was_on = bt_is_enabled(bt);
    if(s_bt_was_on) {
        ESP_LOGI(TAG, "start: stopping BLE stack to free RAM");
        bt_stop_stack(bt);
    }
    furi_record_close(RECORD_BT);

    // 2. Heap gate BEFORE esp_wifi_init(): preconditions now identical to
    // wlan_evil_portal.c's measured bring-up on this board (BLE down, no
    // engine), so its 56 KB / 28 KB floors apply verbatim. The status line
    // carries the real numbers -- serial logs are invisible on this device.
    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t largest_internal =
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_LOGI(TAG, "start: internal free=%u largest=%u", (unsigned)free_internal,
             (unsigned)largest_internal);
    if(free_internal < HA_WIFI_MIN_FREE_INTERNAL ||
       largest_internal < HA_WIFI_MIN_LARGEST_INTERNAL) {
        // Clamp to 3 digits: heap here is <200 KB, and format-truncation is
        // -Werror in this build. Buffer is sized for the compiler's worst case.
        unsigned fk = (unsigned)(free_internal / 1024);
        unsigned lk = (unsigned)(largest_internal / 1024);
        if(fk > 999) fk = 999;
        if(lk > 999) lk = 999;
        char msg[48];
        snprintf(msg, sizeof(msg), "no heap: wifi %uk/%uk", fk, lk);
        ESP_LOGW(TAG, "start refused: %s", msg);
        bt_restore();
        status_set(msg);
        s_state = HA_STATE_STOPPED;
        return false;
    }

    // 3. WiFi up next: esp_wifi_init() takes the big contiguous block while it
    // is still whole. ap_bring_up() does netif + IP + DHCP announce itself.
    if(!ap_bring_up()) {
        bt_restore();
        status_set("wifi failed");
        s_state = HA_STATE_STOPPED;
        return false;
    }
    if(!sockets_open()) {
        ap_take_down();
        bt_restore();
        status_set("sockets failed");
        s_state = HA_STATE_STOPPED;
        return false;
    }

    // 4. Engine LAST: by now the radio has taken its share, and the engine's
    // own internal budget check sees the true post-WiFi heap. Same
    // call/signature as before -- only the order moved.
    if(!ha_engine_start()) {
        size_t fe = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        size_t le = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        unsigned fk = (unsigned)(fe / 1024);
        unsigned lk = (unsigned)(le / 1024);
        if(fk > 999) fk = 999;
        if(lk > 999) lk = 999;
        char msg[48];
        snprintf(msg, sizeof(msg), "no heap: engine %uk/%uk", fk, lk);
        sockets_close();
        ap_take_down();
        bt_restore();
        status_set(msg);
        s_state = HA_STATE_STOPPED;
        return false;
    }

    status_set("AP up " HA_AP_IP_STR);
    s_state = HA_STATE_LIVE;
    ESP_LOGI(TAG, "LIVE: AP '%s' ch=%u, game lobby ready", HA_AP_SSID, HA_AP_CHANNEL);
    return true;
}

// ===========================================================================
// the select() server loop
// ===========================================================================

static void server_loop(void) {
    uint32_t last_tick_ms = 0;
    while(s_state == HA_STATE_LIVE && !s_request_stop) {
        fd_set readfds;
        int maxfd = -1;
        FD_ZERO(&readfds);
        if(s_listen_fd >= 0) {
            FD_SET(s_listen_fd, &readfds);
            if(s_listen_fd > maxfd) maxfd = s_listen_fd;
        }
        if(s_dns_fd >= 0) {
            FD_SET(s_dns_fd, &readfds);
            if(s_dns_fd > maxfd) maxfd = s_dns_fd;
        }
        for(int i = 0; i < HA_NET_MAX_CLIENTS; i++) {
            if(s_clients[i].fd >= 0 && !s_clients[i].dead) {
                FD_SET(s_clients[i].fd, &readfds);
                if(s_clients[i].fd > maxfd) maxfd = s_clients[i].fd;
            }
        }
        struct timeval tv = {0, 10000}; // 10 ms: the engine's tick rate
        int ready = select(maxfd + 1, &readfds, NULL, NULL, &tv);
        if(ready < 0) break;

        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);

        if(s_dns_fd >= 0 && FD_ISSET(s_dns_fd, &readfds)) {
            uint8_t q[512];
            struct sockaddr_in from = {0};
            socklen_t flen = sizeof(from);
            int n = recvfrom(s_dns_fd, q, sizeof(q), 0, (struct sockaddr*)&from, &flen);
            if(n > 0) dns_answer(q, n, &from);
        }
        if(s_listen_fd >= 0 && FD_ISSET(s_listen_fd, &readfds)) {
            int fd = accept(s_listen_fd, NULL, NULL);
            if(fd >= 0) {
                int slot = -1;
                for(int i = 0; i < HA_NET_MAX_CLIENTS; i++) {
                    if(s_clients[i].fd < 0) {
                        slot = i;
                        break;
                    }
                }
                if(slot < 0 || s_client_count >= HA_NET_MAX_CLIENTS) {
                    // Full: a fast reject keeps the browser's retry loop moving.
                    const char* busy = "HTTP/1.1 503 Busy\r\nConnection: close\r\n\r\n";
                    send(fd, busy, strlen(busy), 0);
                    close(fd);
                } else {
                    fcntl(fd, F_SETFL, O_NONBLOCK);
                    // Bound sends: a stalled phone must not block the server loop
                    // while a 63 KB bundle is streaming out of flash.
                    struct timeval st = {5, 0};
                    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &st, sizeof(st));
                    HaClient* c = &s_clients[slot];
                    /* Reset per-connection state but keep c->msg: it is a heap
                     * buffer owned by the slot, not by the connection. Wiping
                     * it made every WS text frame un-bufferable (and leaked
                     * the allocation). */
                    char* keep_msg = c->msg;
                    memset(c, 0, sizeof(*c));
                    c->msg = keep_msg;
                    if(c->msg) c->msg[0] = '\0';
                    c->fd = fd;
                    c->st = HA_CS_HTTP;
                    c->wsId = 0;
                    c->last_rx_ms = now_ms;
                    s_client_count++;
                    ESP_LOGI(TAG, "TCP open fd=%d slot=%d", fd, slot);
                }
            }
        }
        for(int i = 0; i < HA_NET_MAX_CLIENTS; i++) {
            HaClient* c = &s_clients[i];
            if(c->fd < 0 || c->dead) continue;
            if(!FD_ISSET(c->fd, &readfds)) continue;
            c->last_rx_ms = now_ms;
            char tmp[512];
            int n;
            int got_total = 0;
            bool closed = false;
            while((n = recv(c->fd, tmp, sizeof(tmp), 0)) > 0) {
                for(int k = 0; k < n; k++) {
                    if(c->rx_len < HA_RXBUF_CAP) c->rx[c->rx_len++] = tmp[k];
                }
                c->rx[c->rx_len] = '\0'; // parse_request()/ws_feed() rely on this
                got_total += n;
                if(c->st == HA_CS_HTTP) {
                    HaRequest rq;
                    if(parse_request(c, &rq)) {
                        if(!handle_request(c, &rq)) {
                            // HTTP responses are Connection: close; drain the
                            // socket before closing so the response actually
                            // leaves (lwIP buffers it otherwise).
                            closed = true;
                        }
                    }
                    if(c->rx_len >= (int)sizeof(c->rx) - 8 && !closed) {
                        // Header flood: refuse.
                        closed = true;
                    }
                } else {
                    if(!ws_feed(c)) closed = true;
                }
                if(closed) break;
            }
            if(n == 0) closed = true; // orderly close from the client
            if(n < 0 && errno != EWOULDBLOCK && errno != EAGAIN) closed = true;
            if(closed) c->dead = true;
            (void)got_total;
        }
        // keep live WS players connected + reap dead / idle clients (HTTP
        // clients should have been closed right after their Connection: close
        // response; anything lingering goes too). Browsers never send pings,
        // so WE ping every HA_WS_PING_MS; the automatic pong (any received
        // byte) refreshes last_rx_ms in the recv path above. A WS client is
        // reaped below only when it answered NOTHING for HA_CLIENT_IDLE_MS.
        for(int i = 0; i < HA_NET_MAX_CLIENTS; i++) {
            HaClient* c = &s_clients[i];
            if(c->fd < 0) continue;
            bool idle = (now_ms - c->last_rx_ms > HA_CLIENT_IDLE_MS);
            if(c->st == HA_CS_WS && !c->dead && !idle &&
               (c->last_ping_ms == 0 || now_ms - c->last_ping_ms >= HA_WS_PING_MS)) {
                c->last_ping_ms = now_ms;
                if(!ws_send_ctrl(c->fd, 0x89, NULL, 0)) c->dead = true;
            }
            bool drop = c->dead || idle;
            if(drop) {
                if(c->wsId) ha_engine_ws_disconnect(c->wsId);
                close(c->fd);
                ESP_LOGI(TAG, "TCP close fd=%d wsId=%u", c->fd, (unsigned)c->wsId);
                c->fd = -1;
                c->wsId = 0;
                c->st = HA_CS_HTTP;
                c->rx_len = 0;
                c->rx[0] = '\0';
                c->msg_len = 0;
                c->ws_skip = 0;
                c->last_ping_ms = 0;
                c->dead = false;
                if(s_client_count > 0) s_client_count--;
            }
        }
        // engine tick ~100 Hz (upstream drives it from the Arduino loop)
        if(now_ms - last_tick_ms >= 10) {
            last_tick_ms = now_ms;
            ha_engine_tick();
        }
    }
}

// ===========================================================================
// task + public API
// ===========================================================================

static void ha_task(void* arg) {
    (void)arg;
    for(;;) {
        EventBits_t bits = xEventGroupWaitBits(s_events, HA_EV_START | HA_EV_STOP | HA_EV_EXIT,
                                               pdTRUE, pdFALSE, portMAX_DELAY);
        if(bits & HA_EV_EXIT) { // app exiting: tear everything down, then die
            s_request_stop = false;
            if(s_state != HA_STATE_STOPPED) session_stop();
            break;
        }
        if(bits & HA_EV_START) {
            s_request_start = true;
            if(s_state == HA_STATE_STOPPED) {
                if(session_start()) server_loop();
                if(s_state == HA_STATE_LIVE) session_stop(); // loop exited (error)
            }
            s_request_start = false;
        }
        if(bits & HA_EV_STOP) {
            s_request_stop = true;
            if(s_state == HA_STATE_LIVE) {
                server_loop(); // exits immediately on s_request_stop
            }
            s_request_stop = false;
            if(s_state != HA_STATE_STOPPED) session_stop();
            else status_set("stopped");
        }
    }
    s_task = NULL; // ha_net_deinit() waits for this, then frees the event group
    vTaskDelete(NULL);
}

bool ha_net_init(void) {
    if(s_events && s_task) return true; // idempotent: already up
    ha_net_deinit(); // clean up a partial init (event group without a task)
    clients_init();
    status_set("ready");
    if(!s_ws_tx_mutex) {
        s_ws_tx_mutex = xSemaphoreCreateMutex();
        if(!s_ws_tx_mutex) {
            status_set("no heap: net");
            return false;
        }
    }
    s_events = xEventGroupCreate();
    if(!s_events) {
        status_set("no heap: net");
        return false;
    }
    // The task stack is internal RAM; refuse cleanly instead of a dead screen
    // when this no-PSRAM board is out of it.
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if(largest < HA_TASK_STACK + 2048) {
        ESP_LOGE(TAG, "task create refused: largest block %u B", (unsigned)largest);
        vEventGroupDelete(s_events);
        s_events = NULL;
        status_set("no heap: net");
        return false;
    }
    if(xTaskCreate(ha_task, "ha_arcade", HA_TASK_STACK, NULL, 3, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "task create FAILED");
        vEventGroupDelete(s_events);
        s_events = NULL;
        s_task = NULL;
        status_set("no heap: net");
        return false;
    }
    return true;
}

void ha_net_deinit(void) {
    if(!s_events) return; // never inited
    if(s_task) {
        xEventGroupSetBits(s_events, HA_EV_EXIT);
        // Also raise the server-loop stop flag: the loop only re-checks the
        // event group between requests, so a LIVE session would otherwise keep
        // the task inside server_loop() past the EXIT bit.
        s_request_stop = true;
        // ~5 s: a LIVE session must run WiFi teardown + engine stop inside
        // session_stop(), which can outgrow the old 1 s budget. Never
        // delete the event group while s_task is alive (it would block on it).
        for(int i = 0; i < 500 && s_task; i++) vTaskDelay(pdMS_TO_TICKS(10));
        if(s_task) {
            // Must not happen (the task only blocks on the event group and a
            // 10 ms select timeout); never assert or delete a live task's
            // stack from here — leave everything in place instead.
            ESP_LOGE(TAG, "ha_task did not exit");
            return;
        }
    }
    clients_deinit(); // return the 5 x 2 KB WS message buffers to the heap
    vEventGroupDelete(s_events);
    s_events = NULL;
    // s_ws_tx_mutex is deliberately NOT deleted here: the GUI thread may be
    // mid-send holding it. ha_net_init() reuses the existing one.
    status_set("");
}

bool ha_session_start(void) {
    if(!s_events || !s_task) return false;
    if(s_state == HA_STATE_LIVE || s_state == HA_STATE_STARTING) return false;
    xEventGroupSetBits(s_events, HA_EV_START);
    return true;
}

void ha_session_stop(void) {
    if(!s_events || !s_task) return;
    if(s_state != HA_STATE_LIVE && s_state != HA_STATE_STARTING) return;
    xEventGroupSetBits(s_events, HA_EV_STOP);
}

int ha_net_state(void) {
    return s_state;
}

int ha_net_status_text(char* out, size_t cap) {
    if(!out || cap == 0) return 0;
    strncpy(out, s_status, cap - 1);
    out[cap - 1] = '\0';
    return (int)strlen(out);
}
