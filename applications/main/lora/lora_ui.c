#include "lora_ui.h"
#include "lora_gfx.h"

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_display.h>
#include <furi_hal_power.h>
#include <furi_hal_spi_bus.h>

#include <esp_lcd_panel_ops.h>
#include <esp_heap_caps.h>

#include <stdio.h>
#include <string.h>

#define TAG "Meshtasic"

/* Layout of the 240x135 colour screen. Everything below the 18 px header is
 * content; the 12 px footer carries the key hints. */
#define LORA_UI_W        240
#define LORA_UI_H        135
#define LORA_UI_HEADER_H 18
#define LORA_UI_FOOTER_Y 123
#define LORA_UI_ROW_H    20
#define LORA_UI_TEXT_H   9

/* Six settings rows have to share the 18..123 content area: 16 px per row
 * (14 px bubble, 1 px gap) starting at y=20 ends at y=114, clear of the footer. */
#define LORA_SETTINGS_ROW_H 16
#define LORA_SETTINGS_TOP   20

#define LORA_CHAT_DRAW_MAX 5
#define LORA_CHAT_LINES    2
#define LORA_CHAT_CHARS    36
#define LORA_CHAT_TOP      34

#define LORA_PEER_DRAW_MAX 6

#define LORA_INPUT_CHARS 36

enum {
    LoraMenuItemChat,
    LoraMenuItemNodeInfo,
    LoraMenuItemMonitor,
    LoraMenuItemSettings,
    LoraMenuItemAbout,
    LoraMenuItemCount,
};

enum {
    LoraSettingsItemName,
    LoraSettingsItemShort,
    LoraSettingsItemRegion,
    LoraSettingsItemChannel,
    LoraSettingsItemMesh,
    LoraSettingsItemBle,
    LoraSettingsItemCount,
};

typedef struct {
    uint8_t count;
    LoraLogEntry entries[LORA_CHAT_DRAW_MAX];
} LoraChatModel;

typedef struct {
    uint8_t count;
    LoraPeer peers[LORA_PEER_DRAW_MAX];
} LoraPeerModel;

struct LoraUi {
    esp_lcd_panel_handle_t panel;
    uint16_t width;
    uint16_t height;
    uint16_t* stripe;
    LoraGfx gfx;

    /* Per-frame snapshots, taken once before the stripes are painted so all
     * stripes show the same data and the app lock is only taken once. */
    LoraChatModel chat;
    LoraPeerModel peers;
    uint8_t peer_total;
    LoraRadioStatus status;
    uint8_t battery_pct;
    bool charging;
};

static void lora_ui_draw_screen(LoraApp* app, LoraGfx* gfx);

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */

static uint32_t lora_ui_age_ms(uint32_t tick) {
    const uint32_t hz = furi_kernel_get_tick_frequency();
    if(hz == 0) return 0;
    const uint32_t ticks = furi_get_tick() - tick;
    return (uint32_t)(((uint64_t)ticks * 1000u) / hz);
}

static void lora_ui_age_text(uint32_t tick, char* out, size_t out_size) {
    if(!out || out_size == 0) return;
    if(tick == 0) {
        snprintf(out, out_size, "-");
        return;
    }

    const uint32_t seconds = lora_ui_age_ms(tick) / 1000u;
    if(seconds < 60u) {
        snprintf(out, out_size, "%us", (unsigned)seconds);
    } else if(seconds < 3600u) {
        snprintf(out, out_size, "%um", (unsigned)(seconds / 60u));
    } else {
        snprintf(out, out_size, "%uh", (unsigned)(seconds / 3600u));
    }
}

static const char* lora_ui_port_name(uint32_t portnum) {
    if(portnum == LORA_MT_PORT_TEXT) return "TEXT";
    if(portnum == LORA_MT_PORT_NODEINFO) return "NODEINFO";
    if(portnum == LORA_MT_PORT_POSITION) return "POSITION";
    if(portnum == LORA_MT_PORT_ROUTING) return "ROUTING";
    return "OTHER";
}

static const char* lora_chat_body(const LoraLogEntry* entry) {
    if(entry->beacon) return "node info";
    const char* text = entry->text;
    while(*text == ' ') text++;
    return *text ? text : "(empty)";
}

/* Word-wrap helper for chat bubbles: returns the length of the first line
 * (never more than max_chars) and stores how much text that line consumes
 * (the trailing space run included) in next. */
static size_t lora_chat_line_cut(const char* text, size_t max_chars, size_t* next) {
    const size_t length = strlen(text);
    if(length <= max_chars) {
        *next = length;
        return length;
    }

    size_t cut = max_chars;
    while(cut > 0 && text[cut] != ' ' && text[cut - 1] != ' ') cut--;
    if(cut == 0) cut = max_chars;

    size_t consumed = cut;
    while(consumed < length && text[consumed] == ' ') consumed++;
    *next = consumed;

    while(cut > 0 && text[cut - 1] == ' ') cut--;
    return cut;
}

typedef struct {
    uint8_t count;
    uint8_t start[LORA_CHAT_LINES];
    uint8_t length[LORA_CHAT_LINES];
    bool ellipsis[LORA_CHAT_LINES];
} LoraChatText;

static void lora_chat_wrap_text(const char* text, LoraChatText* out) {
    memset(out, 0, sizeof(*out));

    const size_t length = strlen(text);
    size_t offset = 0;
    while(offset < length && out->count < LORA_CHAT_LINES) {
        size_t next = 0;
        size_t cut = lora_chat_line_cut(text + offset, LORA_CHAT_CHARS, &next);
        if(cut == 0) {
            offset += next ? next : 1;
            continue;
        }

        const bool last = out->count == LORA_CHAT_LINES - 1;
        if(last && offset + next < length && cut > LORA_CHAT_CHARS - 2) {
            cut = LORA_CHAT_CHARS - 2;
        }

        out->start[out->count] = (uint8_t)offset;
        out->length[out->count] = (uint8_t)cut;
        out->ellipsis[out->count] = last && offset + next < length;
        out->count++;
        offset += next;
    }
}

static size_t lora_ui_input_limit(const LoraApp* app) {
    switch((LoraInputField)app->input_field) {
    case LoraInputLongName:
        return LORA_NAME_MAX - 1;
    case LoraInputShortName:
        return LORA_SHORT_MAX - 1;
    case LoraInputChannel:
        return LORA_CHANNEL_MAX - 1;
    default:
        return LORA_INPUT_MAX;
    }
}

/* ------------------------------------------------------------------------- */
/* Screen takeover                                                           */
/* ------------------------------------------------------------------------- */

void lora_ui_alloc(LoraApp* app) {
    furi_check(app);

    LoraUi* ui = malloc(sizeof(LoraUi));
    furi_check(ui);
    memset(ui, 0, sizeof(LoraUi));
    app->ui = ui;

    ui->panel = furi_hal_display_get_panel_handle();
    ui->width = furi_hal_display_get_h_res();
    ui->height = furi_hal_display_get_v_res();

    gui_direct_draw_acquire(app->gui);

    if(ui->panel && ui->width && ui->height) {
        const size_t bytes = (size_t)ui->width * LORA_GFX_STRIPE * sizeof(uint16_t);
        ui->stripe = heap_caps_malloc(bytes, MALLOC_CAP_DMA);
        if(!ui->stripe) {
            FURI_LOG_E(TAG, "stripe alloc failed (%u bytes)", (unsigned)bytes);
        }
    } else {
        FURI_LOG_E(TAG, "no display panel for direct draw");
    }

    FURI_LOG_I(
        TAG,
        "colour UI %ux%u, %u-row DMA stripe",
        (unsigned)ui->width,
        (unsigned)ui->height,
        (unsigned)LORA_GFX_STRIPE);
}

void lora_ui_free(LoraApp* app) {
    if(!app) return;
    LoraUi* ui = app->ui;
    if(!ui) return;

    if(ui->stripe) free(ui->stripe);
    app->ui = NULL;
    gui_direct_draw_release(app->gui);
    free(ui);
}

/* ------------------------------------------------------------------------- */
/* Chrome: header, footer, label/value rows                                  */
/* ------------------------------------------------------------------------- */

static void lora_ui_header(LoraApp* app, LoraGfx* gfx, const char* title) {
    lora_gfx_fill(gfx, 0, 0, LORA_UI_W, LORA_UI_HEADER_H, LORA_COLOR_ACCENT);

    const uint8_t pct = app->ui->battery_pct;
    const bool charging = app->ui->charging;

    char text[8];
    snprintf(text, sizeof(text), "%u%%%s", (unsigned)pct, charging ? "+" : "");
    const int text_w = lora_gfx_text_width(text, 1);
    const int bx = LORA_UI_W - 4 - text_w - 4 - 18;

    lora_gfx_text_fit(gfx, 4, 2, bx - 4, title, LORA_COLOR_DARK, 2);
    lora_gfx_text(gfx, LORA_UI_W - 4 - text_w, 5, text, LORA_COLOR_DARK, 1);

    /* Battery: hollow shell, nub and a fill proportional to the percentage. */
    const int by = 4;
    lora_gfx_frame(gfx, bx, by, 18, 9, LORA_COLOR_DARK);
    lora_gfx_fill(gfx, bx + 18, by + 2, 2, 5, LORA_COLOR_DARK);
    int fill = ((int)pct * 13 + 50) / 100;
    if(fill > 13) fill = 13;
    if(fill > 0) lora_gfx_fill(gfx, bx + 2, by + 2, fill, 5, LORA_COLOR_DARK);
}

static void lora_ui_footer(LoraGfx* gfx, const char* hint) {
    const int h = LORA_UI_H - LORA_UI_FOOTER_Y;
    lora_gfx_fill(gfx, 0, LORA_UI_FOOTER_Y, LORA_UI_W, h, LORA_COLOR_CARD);
    lora_gfx_text_center(
        gfx, LORA_UI_FOOTER_Y + (h - LORA_GFX_FONT_HEIGHT) / 2, hint, LORA_COLOR_MUTED, 1);
}

/* One settings row: label on the left, value right-aligned (or truncated
 * with ".." when it cannot fit next to the label). */
static void lora_ui_value_row(
    LoraGfx* gfx,
    int y,
    const char* label,
    const char* value,
    uint16_t label_color,
    uint16_t value_color) {
    lora_gfx_text(gfx, 12, y, label, label_color, 1);

    const int value_reserved = LORA_UI_W - 12;
    const int value_x = 12 + lora_gfx_text_width(label, 1) + 8;
    const int value_w = lora_gfx_text_width(value, 1);
    if(value_x + value_w <= value_reserved) {
        lora_gfx_text(gfx, value_reserved - value_w, y, value, value_color, 1);
    } else {
        lora_gfx_text_fit(gfx, value_x, y, value_reserved, value, value_color, 1);
    }
}

/* ------------------------------------------------------------------------- */
/* Main menu                                                                 */
/* ------------------------------------------------------------------------- */

static void lora_app_radio_notice(LoraApp* app) {
    if(app->radio_low_ram) {
        lora_app_notice(
            app,
            "Not enough RAM",
            "Close other apps or reboot,",
            "then open the radio again.",
            NULL);
        return;
    }
    lora_app_notice(
        app,
        "No LoRa radio",
        "Fit an M5Stack Cap LoRa",
        "(SX1262) and reopen.",
        NULL);
}

static void lora_ui_menu_open(LoraApp* app, uint8_t index) {
    switch(index) {
    case LoraMenuItemChat:
        if(!lora_app_start_radio(app)) {
            lora_app_radio_notice(app);
            return;
        }
        app->scroll = 0;
        lora_app_switch(app, LoraScreenChat);
        break;

    case LoraMenuItemNodeInfo:
        app->beacons_sent = 0;
        app->last_beacon_tick = 0;
        app->peer_scroll = 0;
        if(!lora_app_start_radio(app)) {
            lora_app_radio_notice(app);
            return;
        }
        lora_app_switch(app, LoraScreenBeacon);
        break;

    case LoraMenuItemMonitor:
        if(!lora_app_start_radio(app)) {
            lora_app_radio_notice(app);
            return;
        }
        lora_app_switch(app, LoraScreenMonitor);
        break;

    case LoraMenuItemSettings:
        lora_app_switch(app, LoraScreenSettings);
        break;

    case LoraMenuItemAbout:
        lora_app_switch(app, LoraScreenAbout);
        break;
    }
}

static void lora_ui_draw_menu(LoraApp* app, LoraGfx* gfx) {
    static const char* const items[LoraMenuItemCount] = {
        "Chat",
        "Node info",
        "Monitor",
        "Settings",
        "About",
    };

    lora_ui_header(app, gfx, "Meshtasic");

    for(int i = 0; i < LoraMenuItemCount; i++) {
        const int y = 22 + i * LORA_UI_ROW_H;
        const bool selected = app->menu_selected == i;
        if(selected) {
            lora_gfx_bubble(gfx, 4, y, LORA_UI_W - 8, 18, LORA_COLOR_ACCENT);
            lora_gfx_text(gfx, 14, y + 2, items[i], LORA_COLOR_DARK, 2);
            lora_gfx_text_right(gfx, LORA_UI_W - 12, y + 2, ">", LORA_COLOR_DARK, 2);
        } else {
            lora_gfx_text(gfx, 14, y + 2, items[i], LORA_COLOR_TEXT, 2);
        }
    }

    lora_ui_footer(gfx, "ENTER: open  BACK: exit");
}

/* ------------------------------------------------------------------------- */
/* Chat                                                                      */
/* ------------------------------------------------------------------------- */

static void lora_ui_draw_chat(LoraApp* app, LoraGfx* gfx) {
    LoraUi* ui = app->ui;

    lora_ui_header(app, gfx, "Chat");

    /* Channel strip: frequency + channel on the left, short name on the right. */
    lora_gfx_bubble(gfx, 4, 19, LORA_UI_W - 8, 13, LORA_COLOR_CARD);

    char line[64];
    char freq[16];
    lora_settings_frequency_label(app->settings.frequency, freq, sizeof(freq));
    snprintf(line, sizeof(line), "%s %s", freq, app->settings.channel);
    const int short_w = lora_gfx_text_width(app->settings.short_name, 1);
    lora_gfx_text_fit(
        gfx, 8, 22, LORA_UI_W - 8 - short_w - 6, line, LORA_COLOR_MUTED, 1);
    lora_gfx_text_right(
        gfx, LORA_UI_W - 8, 22, app->settings.short_name, LORA_COLOR_ACCENT, 1);

    if(ui->chat.count == 0) {
        lora_gfx_text_center(gfx, 54, "No messages yet.", LORA_COLOR_TEXT, 1);
        lora_gfx_text_center(gfx, 68, "ENTER: type a message", LORA_COLOR_MUTED, 1);
        if(app->radio_error) {
            lora_gfx_text_center(gfx, 84, "SX1262 not detected.", LORA_COLOR_ERROR, 1);
        }
        lora_ui_footer(gfx, "ENTER: type  BACK: menu");
        return;
    }

    int bottom = LORA_UI_FOOTER_Y - 4;

    /* Newest at the bottom, older bubbles stack upward until the body is full. */
    for(int index = (int)ui->chat.count - 1; index >= 0; index--) {
        const LoraLogEntry* entry = &ui->chat.entries[index];
        const char* body = lora_chat_body(entry);

        LoraChatText wrapped;
        lora_chat_wrap_text(body, &wrapped);
        const int lines = wrapped.count ? (int)wrapped.count : 1;

        int text_w = 0;
        for(uint8_t i = 0; i < wrapped.count; i++) {
            int w = (int)wrapped.length[i] * LORA_GFX_FONT_ADVANCE;
            if(wrapped.ellipsis[i]) w += 2 * LORA_GFX_FONT_ADVANCE;
            if(w > text_w) text_w = w;
        }

        char meta[24];
        meta[0] = '\0';
        char status[16];
        status[0] = '\0';
        size_t name_len = strlen(entry->callsign);
        if(name_len > 15) name_len = 15;

        int header_w = 0;
        if(entry->own) {
            if(entry->ack == 1) {
                snprintf(status, sizeof(status), "ack");
            } else if(entry->ack == 2) {
                snprintf(status, sizeof(status), "nak %u", (unsigned)entry->ack_error);
            }
            const int status_w = lora_gfx_text_width(status, 1);
            if(status_w > text_w) text_w = status_w;
        } else {
            snprintf(
                meta,
                sizeof(meta),
                "H%u %ddBm S%d",
                (unsigned)entry->hops,
                (int)entry->rssi,
                (int)entry->snr);
            header_w = (int)name_len * LORA_GFX_FONT_ADVANCE + 8 +
                       lora_gfx_text_width(meta, 1);
        }

        int inner_w = text_w > header_w ? text_w : header_w;
        if(inner_w > (LORA_CHAT_CHARS * LORA_GFX_FONT_ADVANCE)) {
            inner_w = LORA_CHAT_CHARS * LORA_GFX_FONT_ADVANCE;
        }
        const int bubble_w = inner_w + 8;
        const int own_status_lines = (entry->own && entry->ack) ? 1 : 0;
        const int bubble_h = 4 + (entry->own ? own_status_lines * 8 : 8) + lines * 8;
        if(bottom - bubble_h < LORA_CHAT_TOP) break;

        bottom -= bubble_h;
        const int bx = entry->own ? (LORA_UI_W - 4 - bubble_w) : 4;
        const int by = bottom;

        if(entry->own) {
            lora_gfx_bubble(gfx, bx, by, bubble_w, bubble_h, LORA_COLOR_ACCENT);
            int ty = by + 2;
            for(uint8_t i = 0; i < wrapped.count; i++) {
                lora_gfx_text_n(
                    gfx, bx + 4, ty, body + wrapped.start[i], wrapped.length[i], LORA_COLOR_DARK, 1);
                if(wrapped.ellipsis[i]) {
                    lora_gfx_text_n(
                        gfx,
                        bx + 4 + (int)wrapped.length[i] * LORA_GFX_FONT_ADVANCE,
                        ty,
                        "..",
                        2,
                        LORA_COLOR_DARK,
                        1);
                }
                ty += 8;
            }
            if(own_status_lines) {
                lora_gfx_text(gfx, bx + 4, ty, status, LORA_COLOR_DARK, 1);
            }
        } else {
            lora_gfx_bubble(gfx, bx, by, bubble_w, bubble_h, LORA_COLOR_CARD);
            lora_gfx_text_n(gfx, bx + 4, by + 2, entry->callsign, name_len, LORA_COLOR_ACCENT, 1);
            lora_gfx_text_right(gfx, bx + bubble_w - 4, by + 2, meta, LORA_COLOR_MUTED, 1);

            int ty = by + 2 + 8;
            for(uint8_t i = 0; i < wrapped.count; i++) {
                lora_gfx_text_n(
                    gfx, bx + 4, ty, body + wrapped.start[i], wrapped.length[i], LORA_COLOR_TEXT, 1);
                if(wrapped.ellipsis[i]) {
                    lora_gfx_text_n(
                        gfx,
                        bx + 4 + (int)wrapped.length[i] * LORA_GFX_FONT_ADVANCE,
                        ty,
                        "..",
                        2,
                        LORA_COLOR_TEXT,
                        1);
                }
                ty += 8;
            }
        }

        bottom -= 3;
    }

    if(app->scroll) {
        const int pill_w = 54;
        const int pill_x = LORA_UI_W - 6 - pill_w;
        lora_gfx_bubble(gfx, pill_x, 35, pill_w, 13, LORA_COLOR_CARD);
        lora_gfx_text(gfx, pill_x + 4, 38, "^ older", LORA_COLOR_WARN, 1);
    }

    lora_ui_footer(gfx, "ENTER: type  UP/DOWN: scroll  BACK");
}

/* ------------------------------------------------------------------------- */
/* Node info (own NodeInfo card + heard nodes list)                          */
/* ------------------------------------------------------------------------- */

static void lora_ui_draw_beacon(LoraApp* app, LoraGfx* gfx) {
    LoraUi* ui = app->ui;

    lora_ui_header(app, gfx, "Node info");

    /* Own identity card. */
    lora_gfx_bubble(gfx, 4, 21, LORA_UI_W - 8, 32, LORA_COLOR_CARD);
    lora_gfx_text_fit(
        gfx, 8, 24, LORA_UI_W - 10, app->settings.long_name, LORA_COLOR_ACCENT, 2);

    char line[48];
    snprintf(
        line,
        sizeof(line),
        "%s  !%08lX",
        app->settings.short_name,
        (unsigned long)app->settings.node_id);
    lora_gfx_text_fit(gfx, 8, 41, 176, line, LORA_COLOR_MUTED, 1);

    snprintf(line, sizeof(line), "TX %lu", (unsigned long)app->beacons_sent);
    lora_gfx_text_right(gfx, LORA_UI_W - 8, 41, line, LORA_COLOR_TEXT, 1);

    lora_gfx_fill(gfx, 4, 56, LORA_UI_W - 8, 1, LORA_COLOR_LINE);

    if(ui->peer_total == 0) {
        lora_gfx_text_center(gfx, 76, "No nodes heard yet.", LORA_COLOR_TEXT, 1);
        lora_gfx_text_center(gfx, 90, "OK sends NodeInfo.", LORA_COLOR_MUTED, 1);
    } else {
        for(uint8_t i = 0; i < ui->peers.count; i++) {
            const LoraPeer* peer = &ui->peers.peers[i];
            const int y = 60 + (int)i * 10;
            if(y + LORA_GFX_FONT_HEIGHT > LORA_UI_FOOTER_Y) break;

            char meta[32];
            char age[8];
            lora_ui_age_text(peer->tick, age, sizeof(age));
            snprintf(
                meta,
                sizeof(meta),
                "H%u %ddBm S%d %s",
                (unsigned)peer->hops,
                (int)peer->rssi,
                (int)peer->snr,
                age);

            const int meta_w = lora_gfx_text_width(meta, 1);
            const int name_max = LORA_UI_W - 4 - meta_w - 6;
            char fallback[8];
            snprintf(fallback, sizeof(fallback), "!%04X", (unsigned)(peer->src & 0xFFFFu));
            const char* name = peer->long_name[0] ? peer->long_name :
                               (peer->short_name[0] ? peer->short_name : fallback);
            lora_gfx_text_fit(gfx, 4, y, name_max, name, LORA_COLOR_TEXT, 1);
            lora_gfx_text_right(gfx, LORA_UI_W - 4, y, meta, LORA_COLOR_MUTED, 1);
        }
    }

    if(ui->peer_total > LORA_PEER_DRAW_MAX) {
        lora_ui_footer(gfx, "UP/DOWN  OK: send  BACK");
    } else {
        lora_ui_footer(gfx, "OK: send  BACK: menu");
    }
}

/* ------------------------------------------------------------------------- */
/* Monitor                                                                   */
/* ------------------------------------------------------------------------- */

static void lora_ui_draw_monitor(LoraApp* app, LoraGfx* gfx) {
    LoraUi* ui = app->ui;
    const LoraRadioStatus* status = &ui->status;

    lora_ui_header(app, gfx, "Monitor");

    /* Status strip: radio state dot, frequency, SNR. */
    lora_gfx_bubble(gfx, 4, 19, LORA_UI_W - 8, 13, LORA_COLOR_CARD);
    lora_gfx_fill(
        gfx, 8, 24, 5, 5, status->active ? LORA_COLOR_ACCENT : LORA_COLOR_ERROR);

    char line[64];
    char freq[16];
    lora_settings_frequency_label(app->settings.frequency, freq, sizeof(freq));
    snprintf(line, sizeof(line), "%s %s", status->active ? "RX" : "off", freq);
    lora_gfx_text(gfx, 16, 22, line, LORA_COLOR_TEXT, 1);

    if(status->active) {
        snprintf(line, sizeof(line), "SNR %d", (int)status->snr);
        lora_gfx_text_right(gfx, LORA_UI_W - 8, 22, line, LORA_COLOR_MUTED, 1);
    }

    if(!status->active) {
        lora_gfx_text_center(gfx, 58, "Radio is not running.", LORA_COLOR_TEXT, 1);
        lora_gfx_text_center(gfx, 74, "Open Chat or Node info.", LORA_COLOR_MUTED, 1);
        lora_ui_footer(gfx, "BACK: menu");
        return;
    }

    const uint16_t rssi_color = status->rssi >= -100 ? LORA_COLOR_ACCENT :
                                (status->rssi >= -115 ? LORA_COLOR_WARN : LORA_COLOR_ERROR);

    /* Big RSSI readout and SNR, then the signal bar. */
    snprintf(line, sizeof(line), "%d", (int)status->rssi);
    lora_gfx_text(gfx, 4, 36, line, rssi_color, 2);
    lora_gfx_text(
        gfx,
        4 + lora_gfx_text_width(line, 2) + 3,
        43,
        "dBm",
        LORA_COLOR_MUTED,
        1);

    snprintf(line, sizeof(line), "SNR %d", (int)status->snr);
    lora_gfx_text_right(gfx, LORA_UI_W - 4, 36, line, LORA_COLOR_TEXT, 2);

    const int bar_x = 4;
    const int bar_y = 54;
    const int bar_w = LORA_UI_W - 8;
    const int bar_h = 7;
    lora_gfx_frame(gfx, bar_x, bar_y, bar_w, bar_h, LORA_COLOR_LINE);
    int level = status->rssi;
    if(level < -120) level = -120;
    if(level > -20) level = -20;
    const int filled = ((level + 120) * (bar_w - 2)) / 100;
    if(filled > 0) lora_gfx_fill(gfx, bar_x + 1, bar_y + 1, filled, bar_h - 2, rssi_color);

    /* Counters: 3 x 2 cards. */
    static const char* const labels[6] = {"RX", "TX", "RLY", "FRN", "CRC", "FAIL"};
    const uint32_t values[6] = {
        status->rx_count,
        status->tx_count,
        status->relay_count,
        status->foreign_count,
        status->crc_errors,
        status->tx_fail,
    };

    for(int i = 0; i < 6; i++) {
        const int col = i % 3;
        const int row = i / 3;
        const int cx = 4 + col * 79;
        const int cy = 64 + row * 23;

        lora_gfx_bubble(gfx, cx, cy, 74, 21, LORA_COLOR_CARD);
        lora_gfx_text(gfx, cx + 4, cy + 2, labels[i], LORA_COLOR_MUTED, 1);
        snprintf(line, sizeof(line), "%lu", (unsigned long)values[i]);
        lora_gfx_text_fit(gfx, cx + 4, cy + 11, cx + 74 - 4, line, LORA_COLOR_TEXT, 1);
    }

    if(status->last_rx_tick && status->last_portnum) {
        char age[8];
        lora_ui_age_text(status->last_rx_tick, age, sizeof(age));
        snprintf(
            line,
            sizeof(line),
            "PORT %s %uB %s",
            lora_ui_port_name(status->last_portnum),
            (unsigned)status->last_len,
            age);
    } else if(status->last_rx_tick) {
        char age[8];
        lora_ui_age_text(status->last_rx_tick, age, sizeof(age));
        snprintf(line, sizeof(line), "FOREIGN %uB %s", (unsigned)status->last_len, age);
    } else {
        snprintf(line, sizeof(line), "WAITING FOR PACKETS");
    }
    lora_gfx_text_fit(gfx, 4, 112, LORA_UI_W - 4, line, LORA_COLOR_MUTED, 1);

    lora_ui_footer(gfx, "BACK: menu");
}

/* ------------------------------------------------------------------------- */
/* Settings                                                                  */
/* ------------------------------------------------------------------------- */

static void lora_ui_draw_settings(LoraApp* app, LoraGfx* gfx) {
    static const char* const labels[LoraSettingsItemCount] = {
        "Node name",
        "Short name",
        "Region",
        "Channel",
        "Mesh relay",
        "Phone BLE",
    };
    const char* values[LoraSettingsItemCount] = {
        app->settings.long_name,
        app->settings.short_name,
        lora_settings_region_name(app->settings.region),
        app->settings.channel,
        app->settings.mesh_relay ? "on" : "off",
        app->settings.ble ? "on" : "off",
    };

    lora_ui_header(app, gfx, "Settings");

    for(int i = 0; i < LoraSettingsItemCount; i++) {
        const int y = LORA_SETTINGS_TOP + i * LORA_SETTINGS_ROW_H;
        const bool selected = app->settings_selected == i;
        if(selected) {
            lora_gfx_bubble(gfx, 4, y, LORA_UI_W - 8, 14, LORA_COLOR_ACCENT);
        }
        lora_ui_value_row(
            gfx,
            y + 3,
            labels[i],
            values[i],
            selected ? LORA_COLOR_DARK : LORA_COLOR_MUTED,
            selected ? LORA_COLOR_DARK : LORA_COLOR_TEXT);
    }

    lora_ui_footer(gfx, "ENTER: edit  L/R: change  BACK");
}

/* ------------------------------------------------------------------------- */
/* Text input                                                                */
/* ------------------------------------------------------------------------- */

static void lora_ui_draw_input(LoraApp* app, LoraGfx* gfx) {
    const LoraInputField field = (LoraInputField)app->input_field;
    const char* title = "Message";
    const char* hint = "Max 200 chars";
    const char* footer = "ENTER: send  BACK: del  HOLD: cancel";
    switch(field) {
    case LoraInputLongName:
        title = "Node name";
        hint = "Max 24 chars";
        footer = "ENTER: save  BACK: del  HOLD: cancel";
        break;
    case LoraInputShortName:
        title = "Short name";
        hint = "Max 4 chars";
        footer = "ENTER: save  BACK: del  HOLD: cancel";
        break;
    case LoraInputChannel:
        title = "Channel";
        hint = "Max 15 chars";
        footer = "ENTER: save  BACK: del  HOLD: cancel";
        break;
    default:
        break;
    }

    lora_ui_header(app, gfx, title);

    /* Text card: fixed-width font, LORA_INPUT_CHARS characters per line and
     * 8 lines, which holds the full 200-character message. */
    lora_gfx_bubble(gfx, 4, 22, LORA_UI_W - 8, 80, LORA_COLOR_CARD);

    const size_t length = strlen(app->input);
    if(length == 0) {
        lora_gfx_fill(gfx, 8, 25, 6, 9, LORA_COLOR_ACCENT);
        lora_gfx_text(gfx, 18, 26, "Type here...", LORA_COLOR_MUTED, 1);
    } else {
        int y = 26;
        for(size_t offset = 0; offset < length; offset += LORA_INPUT_CHARS) {
            size_t chunk = length - offset;
            if(chunk > LORA_INPUT_CHARS) chunk = LORA_INPUT_CHARS;
            lora_gfx_text_n(gfx, 8, y, app->input + offset, chunk, LORA_COLOR_TEXT, 1);
            y += LORA_UI_TEXT_H;
        }
    }

    /* Cursor after the last character (or before the placeholder). */
    const size_t line = length / LORA_INPUT_CHARS;
    const size_t col = length % LORA_INPUT_CHARS;
    lora_gfx_fill(
        gfx, 8 + (int)col * LORA_GFX_FONT_ADVANCE, 26 + (int)line * LORA_UI_TEXT_H - 1,
        6, 9, LORA_COLOR_ACCENT);

    lora_gfx_text(gfx, 4, 106, hint, LORA_COLOR_MUTED, 1);

    char count[24];
    snprintf(
        count,
        sizeof(count),
        "%u/%u",
        (unsigned)length,
        (unsigned)lora_ui_input_limit(app));
    lora_gfx_text_right(gfx, LORA_UI_W - 4, 106, count, LORA_COLOR_MUTED, 1);

    lora_ui_footer(gfx, footer);
}

/* ------------------------------------------------------------------------- */
/* Notice and About                                                          */
/* ------------------------------------------------------------------------- */

static void lora_ui_draw_notice(LoraApp* app, LoraGfx* gfx) {
    lora_ui_header(app, gfx, app->notice_title);

    int y = 46;
    for(int i = 0; i < 3; i++) {
        if(app->notice_text[i][0] == '\0') continue;
        lora_gfx_text_center(
            gfx, y, app->notice_text[i], i == 0 ? LORA_COLOR_TEXT : LORA_COLOR_MUTED, 1);
        y += 16;
    }
    if(y == 46) {
        lora_gfx_text_center(gfx, 60, "No details.", LORA_COLOR_MUTED, 1);
    }

    lora_ui_footer(gfx, "OK: back");
}

static void lora_ui_draw_about(LoraApp* app, LoraGfx* gfx) {
    lora_ui_header(app, gfx, "Meshtasic");

    lora_gfx_text_center(gfx, 34, "Meshtasic", LORA_COLOR_ACCENT, 2);
    lora_gfx_text_center(gfx, 58, "Meshtastic node on SX1262.", LORA_COLOR_TEXT, 1);
    lora_gfx_text_center(gfx, 72, "LongFast AES-CTR channel.", LORA_COLOR_MUTED, 1);
    lora_gfx_text_center(gfx, 86, "Text and NodeInfo.", LORA_COLOR_MUTED, 1);
    lora_gfx_text_center(gfx, 100, "240x135 colour UI", LORA_COLOR_MUTED, 1);

    lora_ui_footer(gfx, "OK: back");
}

/* ------------------------------------------------------------------------- */
/* Frame painting                                                            */
/* ------------------------------------------------------------------------- */

static void lora_ui_prepare(LoraApp* app) {
    LoraUi* ui = app->ui;

    const uint8_t raw_pct = furi_hal_power_get_pct();
    ui->battery_pct = raw_pct > 100 ? 100 : raw_pct;
    ui->charging = furi_hal_power_is_charging();

    switch(app->screen) {
    case LoraScreenChat:
        ui->chat.count =
            lora_app_log_snapshot(app, ui->chat.entries, LORA_CHAT_DRAW_MAX, app->scroll);
        break;

    case LoraScreenBeacon:
        ui->peer_total = lora_app_peer_count(app);
        if(ui->peer_total > LORA_PEER_DRAW_MAX) {
            const uint8_t max_scroll = (uint8_t)(ui->peer_total - LORA_PEER_DRAW_MAX);
            if(app->peer_scroll > max_scroll) app->peer_scroll = max_scroll;
        } else {
            app->peer_scroll = 0;
        }
        ui->peers.count =
            lora_app_peer_snapshot(app, ui->peers.peers, LORA_PEER_DRAW_MAX, app->peer_scroll);
        break;

    case LoraScreenMonitor:
        memset(&ui->status, 0, sizeof(ui->status));
        ui->status.rssi = -127;
        lora_radio_get_status(app->radio, &ui->status);
        break;

    default:
        break;
    }
}

static void lora_ui_draw_screen(LoraApp* app, LoraGfx* gfx) {
    switch(app->screen) {
    case LoraScreenMenu:
        lora_ui_draw_menu(app, gfx);
        break;
    case LoraScreenChat:
        lora_ui_draw_chat(app, gfx);
        break;
    case LoraScreenMonitor:
        lora_ui_draw_monitor(app, gfx);
        break;
    case LoraScreenBeacon:
        lora_ui_draw_beacon(app, gfx);
        break;
    case LoraScreenSettings:
        lora_ui_draw_settings(app, gfx);
        break;
    case LoraScreenInput:
        lora_ui_draw_input(app, gfx);
        break;
    case LoraScreenNotice:
        lora_ui_draw_notice(app, gfx);
        break;
    case LoraScreenAbout:
        lora_ui_draw_about(app, gfx);
        break;
    }
}

void lora_ui_draw(LoraApp* app) {
    if(!app || !app->ui) return;
    LoraUi* ui = app->ui;
    if(!ui->panel || !ui->stripe || ui->width == 0 || ui->height == 0) return;

    lora_ui_prepare(app);

    for(uint16_t y0 = 0; y0 < ui->height; y0 += LORA_GFX_STRIPE) {
        uint16_t rows = (uint16_t)(ui->height - y0);
        if(rows > LORA_GFX_STRIPE) rows = LORA_GFX_STRIPE;

        lora_gfx_begin(
            &ui->gfx,
            ui->stripe,
            (int16_t)ui->width,
            (int16_t)ui->height,
            (int16_t)y0,
            (int16_t)rows);
        lora_gfx_clear(&ui->gfx, LORA_COLOR_BG);
        lora_ui_draw_screen(app, &ui->gfx);

        furi_hal_spi_bus_lock();
        esp_lcd_panel_draw_bitmap(
            ui->panel, 0, (int)y0, (int)ui->width, (int)(y0 + rows), ui->stripe);
        furi_hal_spi_bus_unlock();
    }
}

/* ------------------------------------------------------------------------- */
/* Input                                                                     */
/* ------------------------------------------------------------------------- */

static bool lora_ui_back(const InputEvent* event) {
    return event->key == InputKeyBack &&
           (event->type == InputTypeShort || event->type == InputTypeLong);
}

static bool lora_ui_nav(const InputEvent* event) {
    return event->type == InputTypeShort || event->type == InputTypeRepeat;
}

static void lora_ui_delete_char(LoraApp* app) {
    const size_t length = strlen(app->input);
    if(length == 0) return;
    app->input[length - 1] = '\0';
    app->dirty = true;
}

static bool lora_ui_input_menu(LoraApp* app, const InputEvent* event) {
    if(lora_ui_back(event)) return false;
    if(!lora_ui_nav(event)) return true;

    switch(event->key) {
    case InputKeyUp:
        app->menu_selected =
            (uint8_t)((app->menu_selected + LoraMenuItemCount - 1) % LoraMenuItemCount);
        app->dirty = true;
        break;
    case InputKeyDown:
        app->menu_selected = (uint8_t)((app->menu_selected + 1) % LoraMenuItemCount);
        app->dirty = true;
        break;
    case InputKeyOk:
        if(event->type == InputTypeShort) lora_ui_menu_open(app, app->menu_selected);
        break;
    default:
        break;
    }
    return true;
}

static bool lora_ui_input_chat(LoraApp* app, const InputEvent* event) {
    if(lora_ui_back(event)) {
        lora_app_leave_radio(app);
        lora_app_switch(app, LoraScreenMenu);
        return true;
    }

    if(lora_ui_nav(event)) {
        if(event->key == InputKeyUp) {
            const uint8_t count = lora_app_log_count(app);
            const uint8_t max_scroll = count > 1 ? (uint8_t)(count - 1) : 0;
            if(app->scroll < max_scroll) {
                app->scroll++;
                app->dirty = true;
            }
            return true;
        }
        if(event->key == InputKeyDown) {
            if(app->scroll) {
                app->scroll--;
                app->dirty = true;
            }
            return true;
        }
        if(event->key == InputKeyOk && event->type == InputTypeShort) {
            lora_app_open_input(app, LoraInputMessage);
            return true;
        }
    }

    /* Typing on the chat screen starts a new message right away. */
    if(event->type == InputTypeText) {
        const unsigned char ch = (unsigned char)event->key;
        if(ch >= 0x20 && ch <= 0x7E) {
            lora_app_open_input(app, LoraInputMessage);
            app->input[0] = (char)ch;
            app->input[1] = '\0';
            app->dirty = true;
        }
    }
    return true;
}

static bool lora_ui_input_beacon(LoraApp* app, const InputEvent* event) {
    if(lora_ui_back(event)) {
        lora_app_leave_radio(app);
        lora_app_switch(app, LoraScreenMenu);
        return true;
    }

    if(lora_ui_nav(event)) {
        if(event->key == InputKeyOk && event->type == InputTypeShort) {
            lora_app_send_beacon(app);
            app->dirty = true;
            return true;
        }
        if(event->key == InputKeyUp) {
            const uint8_t count = lora_app_peer_count(app);
            const uint8_t max_scroll =
                count > LORA_PEER_DRAW_MAX ? (uint8_t)(count - LORA_PEER_DRAW_MAX) : 0;
            if(app->peer_scroll < max_scroll) {
                app->peer_scroll++;
                app->dirty = true;
            }
            return true;
        }
        if(event->key == InputKeyDown) {
            if(app->peer_scroll) {
                app->peer_scroll--;
                app->dirty = true;
            }
            return true;
        }
    }
    return true;
}

static bool lora_ui_input_monitor(LoraApp* app, const InputEvent* event) {
    if(lora_ui_back(event)) {
        lora_app_leave_radio(app);
        lora_app_switch(app, LoraScreenMenu);
    }
    return true;
}

static void lora_ui_region_step(LoraApp* app, int delta) {
    int region = (int)app->settings.region + delta;
    while(region < 0) region += LORA_REGION_COUNT;
    app->settings.region = (uint8_t)(region % LORA_REGION_COUNT);
    app->settings.frequency = lora_settings_frequency_at(app->settings.region);
    lora_settings_save(&app->settings);
    app->dirty = true;
}

static void lora_ui_mesh_set(LoraApp* app, bool on) {
    if(app->settings.mesh_relay == on) return;
    app->settings.mesh_relay = on;
    lora_settings_save(&app->settings);
    app->dirty = true;
}

static void lora_ui_ble_set(LoraApp* app, bool on) {
    if(app->settings.ble == on) return;
    app->settings.ble = on;
    lora_settings_save(&app->settings);
    app->dirty = true;
    if(on) {
        if(!lora_ble_is_active(app)) lora_ble_start(app);
    } else {
        lora_ble_stop(app);
    }
}

static bool lora_ui_input_settings(LoraApp* app, const InputEvent* event) {
    if(lora_ui_back(event)) {
        lora_app_switch(app, LoraScreenMenu);
        return true;
    }
    if(!lora_ui_nav(event)) return true;

    switch(event->key) {
    case InputKeyUp:
        app->settings_selected =
            (uint8_t)((app->settings_selected + LoraSettingsItemCount - 1) %
                      LoraSettingsItemCount);
        app->dirty = true;
        break;
    case InputKeyDown:
        app->settings_selected =
            (uint8_t)((app->settings_selected + 1) % LoraSettingsItemCount);
        app->dirty = true;
        break;
    case InputKeyOk:
        if(event->type != InputTypeShort) break;
        switch(app->settings_selected) {
        case LoraSettingsItemName:
            lora_app_open_input(app, LoraInputLongName);
            break;
        case LoraSettingsItemShort:
            lora_app_open_input(app, LoraInputShortName);
            break;
        case LoraSettingsItemRegion:
            lora_ui_region_step(app, 1);
            break;
        case LoraSettingsItemChannel:
            lora_app_open_input(app, LoraInputChannel);
            break;
        case LoraSettingsItemMesh:
            lora_ui_mesh_set(app, !app->settings.mesh_relay);
            break;
        case LoraSettingsItemBle:
            lora_ui_ble_set(app, !app->settings.ble);
            break;
        default:
            break;
        }
        break;
    case InputKeyLeft:
        if(app->settings_selected == LoraSettingsItemRegion) {
            lora_ui_region_step(app, -1);
        } else if(app->settings_selected == LoraSettingsItemMesh) {
            lora_ui_mesh_set(app, false);
        } else if(app->settings_selected == LoraSettingsItemBle) {
            lora_ui_ble_set(app, false);
        }
        break;
    case InputKeyRight:
        if(app->settings_selected == LoraSettingsItemRegion) {
            lora_ui_region_step(app, 1);
        } else if(app->settings_selected == LoraSettingsItemMesh) {
            lora_ui_mesh_set(app, true);
        } else if(app->settings_selected == LoraSettingsItemBle) {
            lora_ui_ble_set(app, true);
        }
        break;
    default:
        break;
    }
    return true;
}

static void lora_ui_save_field(LoraApp* app, char* dest, size_t size) {
    char* text = app->input;
    while(*text == ' ') text++;

    char* end = text + strlen(text);
    while(end > text && (end[-1] == ' ' || end[-1] == '\t')) end--;
    *end = '\0';

    if(*text == '\0') return;
    snprintf(dest, size, "%s", text);
    lora_settings_save(&app->settings);
}

static void lora_ui_input_commit(LoraApp* app) {
    switch((LoraInputField)app->input_field) {
    case LoraInputLongName:
        lora_ui_save_field(app, app->settings.long_name, sizeof(app->settings.long_name));
        lora_app_switch(app, LoraScreenSettings);
        return;

    case LoraInputShortName:
        lora_ui_save_field(app, app->settings.short_name, sizeof(app->settings.short_name));
        lora_app_switch(app, LoraScreenSettings);
        return;

    case LoraInputChannel:
        lora_ui_save_field(app, app->settings.channel, sizeof(app->settings.channel));
        lora_app_switch(app, LoraScreenSettings);
        return;

    default:
        lora_app_send_chat(app, app->input);
        app->input[0] = '\0';
        app->scroll = 0;
        lora_app_switch(app, LoraScreenChat);
        return;
    }
}

static bool lora_ui_input_text(LoraApp* app, const InputEvent* event) {
    if(event->type == InputTypeText) {
        const unsigned char ch = (unsigned char)event->key;
        if(ch == 0x7F || ch == 0x08) {
            lora_ui_delete_char(app);
        } else if(ch == 0x1B) {
            lora_app_switch(app, app->input_return);
        } else if(ch >= 0x20 && ch <= 0x7E) {
            const size_t length = strlen(app->input);
            if(length < lora_ui_input_limit(app) && length < LORA_INPUT_MAX) {
                app->input[length] = (char)ch;
                app->input[length + 1] = '\0';
                app->dirty = true;
            }
        }
        return true;
    }

    if(event->type == InputTypeLong && event->key == InputKeyBack) {
        lora_app_switch(app, app->input_return);
        return true;
    }

    if(lora_ui_nav(event) && event->key == InputKeyBack) {
        if(app->input[0] == '\0') {
            lora_app_switch(app, app->input_return);
        } else {
            lora_ui_delete_char(app);
        }
        return true;
    }

    if(event->type == InputTypeShort && event->key == InputKeyOk) {
        lora_ui_input_commit(app);
        return true;
    }
    return true;
}

static bool lora_ui_input_about(LoraApp* app, const InputEvent* event) {
    if(lora_ui_back(event) ||
       (event->type == InputTypeShort && event->key == InputKeyOk)) {
        lora_app_switch(app, LoraScreenMenu);
    }
    return true;
}

static bool lora_ui_input_notice(LoraApp* app, const InputEvent* event) {
    return lora_ui_input_about(app, event);
}

bool lora_ui_input(LoraApp* app, const InputEvent* event) {
    if(!app || !event) return true;
    switch(app->screen) {
    case LoraScreenMenu:
        return lora_ui_input_menu(app, event);
    case LoraScreenChat:
        return lora_ui_input_chat(app, event);
    case LoraScreenMonitor:
        return lora_ui_input_monitor(app, event);
    case LoraScreenBeacon:
        return lora_ui_input_beacon(app, event);
    case LoraScreenSettings:
        return lora_ui_input_settings(app, event);
    case LoraScreenInput:
        return lora_ui_input_text(app, event);
    case LoraScreenNotice:
        return lora_ui_input_notice(app, event);
    case LoraScreenAbout:
        return lora_ui_input_about(app, event);
    }
    return true;
}
