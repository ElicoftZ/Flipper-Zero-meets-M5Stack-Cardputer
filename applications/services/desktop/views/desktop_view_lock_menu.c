/* Control Center layout and slider semantics adapted from Momentum firmware
 * (ElicoftZ/Momuntum_Flipper_For_T_Embed, revision b4bce74931eaa78ea264dd7047bc00e7f8cbf770),
 * GPLv3. Cardputer-ADV input/layout changes are local. */

#include <furi.h>
#include <gui/elements.h>
#include <assets_icons.h>
#include <notification/notification_app.h>
#include <notification/notification_messages.h>
#include <notification/notification_messages_notes.h>

#include "../desktop_i.h"
#include "desktop_view_lock_menu.h"

#define LOCK_MENU_MAX_ITEMS 10

/* Menu items are built dynamically from the current toggle states:
 *   qFlipper       Enable/Disable (background RPC bridge)   [USB-OTG only]
 *   USB-Storage    open the full-screen mass-storage scene  [USB-OTG only]
 *   Bluetooth      Enable/Disable
 *   Mesh Clients   open the discovery/pairing scene
 *   Big FAP Mode   reboot into the clean max-heap state
 *   Status LED     toggle the status LED
 *   Dark Mode      invert the UI colours
 *   Lock           lock the device immediately
 *
 * The Momentum layout also exposes the two live sliders.
 */
typedef enum {
    CcNone = 0,
    CcQflipper,
    CcUsbStorage,
    CcBluetooth,
    CcMeshClients,
    CcBigFap,
    CcStatusLed,
    CcDarkMode,
    CcLock,
    CcBrightness,
    CcVolume,
    CcCount,
} CcId;

typedef enum {
    CcKindAction,
    CcKindToggle,
    CcKindSlider,
} CcKind;

typedef struct {
    CcKind kind;
    const Icon* icon;
    DesktopEvent event;
} CcInfo;

static const CcInfo cc_info[CcCount] = {
    [CcQflipper] =
        {CcKindToggle, &I_CC_Qflipper_16x16, DesktopLockMenuEventQflipperToggle},
    [CcUsbStorage] =
        {CcKindAction, &I_CC_UsbStorage_16x16, DesktopLockMenuEventUsbStorage},
    [CcBluetooth] =
        {CcKindToggle, &I_CC_Bluetooth_16x16, DesktopLockMenuEventBluetoothToggle},
    [CcMeshClients] = {CcKindAction, &I_CC_Mesh_16x16, DesktopLockMenuEventMeshClients},
    [CcBigFap] = {CcKindToggle, &I_CC_Momentum_16x16, DesktopLockMenuEventBigFapToggle},
    [CcStatusLed] = {CcKindToggle, NULL, DesktopLockMenuEventStatusLedToggle},
    [CcDarkMode] = {CcKindToggle, &I_CC_DarkMode_16x16, DesktopLockMenuEventDarkModeToggle},
    [CcLock] = {CcKindAction, &I_CC_Lock_16x16, DesktopLockMenuEventLock},
    [CcBrightness] = {CcKindSlider, &I_CC_Brightness_16x16, 0},
    [CcVolume] = {CcKindSlider, &I_CC_Volume_16x16, 0},
};

/* Saved Control Centre layout values are the DesktopControlCenterTile enum
 * from desktop_settings.h; the first nine CcId values must stay in step. */
_Static_assert((int)DesktopControlCenterNone == (int)CcNone, "Control Centre tile ids drifted");
_Static_assert(
    (int)DesktopControlCenterQflipper == (int)CcQflipper,
    "Control Centre tile ids drifted");
_Static_assert(
    (int)DesktopControlCenterUsbStorage == (int)CcUsbStorage,
    "Control Centre tile ids drifted");
_Static_assert(
    (int)DesktopControlCenterBluetooth == (int)CcBluetooth,
    "Control Centre tile ids drifted");
_Static_assert(
    (int)DesktopControlCenterMeshClients == (int)CcMeshClients,
    "Control Centre tile ids drifted");
_Static_assert(
    (int)DesktopControlCenterBigFap == (int)CcBigFap,
    "Control Centre tile ids drifted");
_Static_assert(
    (int)DesktopControlCenterStatusLed == (int)CcStatusLed,
    "Control Centre tile ids drifted");
_Static_assert(
    (int)DesktopControlCenterDarkMode == (int)CcDarkMode,
    "Control Centre tile ids drifted");
_Static_assert((int)DesktopControlCenterLock == (int)CcLock, "Control Centre tile ids drifted");

/* Rows that fit on screen below the status bar (each item is 17px tall). */
#define LOCK_MENU_VISIBLE 3

/* Fixed Momentum layout slots: a 4x2 tile grid followed by two vertical
 * sliders. Cardputer exposes eight local tile actions (upstream had six), so
 * the grid is widened; fixed slots keep the two sliders on the right edge.
 * Tiles pack contiguously from slot 0, so a missing entry only leaves a
 * trailing gap at the end of the second row. */
#define CC_TILE_COLS 3
#define CC_SLOT_TILES (CC_TILE_COLS * 2)
#define CC_SLOT_BRIGHTNESS CC_SLOT_TILES
#define CC_SLOT_VOLUME     (CC_SLOT_TILES + 1)
#define CC_SLOT_COUNT      (CC_SLOT_TILES + 2)

/* Full-canvas layout: the scene hides the status bar, so the grid starts at
 * y=1 and uses the whole 64px height. */
#define CC_TILE_W      25
#define CC_TILE_H      30
#define CC_TILE_X      1
#define CC_TILE_Y      1
#define CC_TILE_STEP_X (CC_TILE_W + 1)
#define CC_TILE_STEP_Y (CC_TILE_H + 1)

#define CC_SLIDER_W    21
#define CC_SLIDER_H    61
#define CC_SLIDER_X    84
#define CC_SLIDER_STEP 22
#define CC_SLIDER_Y    1

#define CC_SLIDER_STEP_VALUE 0.05f
#define CC_BRIGHTNESS_MIN    0.20f

_Static_assert(CC_SLOT_COUNT <= LOCK_MENU_MAX_ITEMS, "Control Center item table too small");

static CcId s_slots[CC_SLOT_COUNT];
static CcId s_list[LOCK_MENU_MAX_ITEMS];
static uint8_t s_list_count = 0;

/* Short preview used after each volume step. */
static const NotificationSequence cc_sequence_volume_preview = {
    &message_note_c5,
    &message_delay_100,
    &message_sound_off,
    NULL,
};

static bool cc_slot_available(uint8_t slot) {
    return slot < CC_SLOT_COUNT && s_slots[slot] != CcNone;
}

static uint8_t cc_clamp_slot(uint8_t idx) {
    if(cc_slot_available(idx)) return idx;

    for(uint8_t i = idx; i < CC_SLOT_COUNT; ++i) {
        if(cc_slot_available(i)) return i;
    }
    while(idx > 0) {
        idx--;
        if(cc_slot_available(idx)) return idx;
    }
    return 0;
}

static uint8_t cc_clamp_list(uint8_t idx) {
    if(s_list_count == 0) return 0;
    return idx >= s_list_count ? s_list_count - 1 : idx;
}

/* Keep the selected item inside the visible window of the list. */
static void lock_menu_scroll_to(DesktopLockMenuViewModel* model) {
    if(model->idx < model->top_row) {
        model->top_row = model->idx;
    } else if(model->idx >= model->top_row + LOCK_MENU_VISIBLE) {
        model->top_row = model->idx - LOCK_MENU_VISIBLE + 1;
    }
}

static void lock_menu_build_items(
    bool usb_available,
    bool big_fap_on,
    bool custom,
    const uint8_t* layout) {
    s_list_count = 0;

    for(uint8_t i = 0; i < CC_SLOT_TILES; ++i) {
        s_slots[i] = CcNone;
    }

    /* Big FAP Mode active: the radios are blocked so heavy apps get max heap.
     * qFlipper stays available though — it's a USB bridge, not a radio (low
     * RAM), so files can be moved / the FAP driven over qFlipper. Keep this
     * minimal fixed menu even with a custom layout so the Big FAP exit tile
     * cannot be edited away. */
    if(big_fap_on) {
        if(usb_available) {
            s_slots[0] = CcQflipper;
            s_list[s_list_count++] = CcQflipper;
        }
        s_slots[1] = CcBigFap;
        s_list[s_list_count++] = CcBigFap;

        s_slots[CC_SLOT_BRIGHTNESS] = CcNone;
        s_slots[CC_SLOT_VOLUME] = CcNone;
        return;
    }

    /* The OFW style list always keeps its fixed entries. */
    if(usb_available) {
        s_list[s_list_count++] = CcQflipper;
        s_list[s_list_count++] = CcUsbStorage;
    }
    s_list[s_list_count++] = CcBluetooth;
    s_list[s_list_count++] = CcMeshClients;
    s_list[s_list_count++] = CcStatusLed;
    s_list[s_list_count++] = CcLock;

    if(custom && layout) {
        for(uint8_t i = 0; i < CC_SLOT_TILES; ++i) {
            const uint8_t id = layout[i];
            if(id > (uint8_t)CcLock) continue; /* slider or invalid: empty slot */
            if((id == CcQflipper || id == CcUsbStorage) && !usb_available) continue;
            s_slots[i] = (CcId)id;
        }
    } else {
        if(usb_available) {
            s_slots[0] = CcQflipper;
            s_slots[1] = CcUsbStorage;
        }
        s_slots[2] = CcBluetooth;
        s_slots[3] = CcMeshClients;
        s_slots[4] = CcStatusLed;
        s_slots[5] = CcLock;
    }

    /* Brightness and Volume keep the two fixed slider slots. */
    s_slots[CC_SLOT_BRIGHTNESS] = CcBrightness;
    s_slots[CC_SLOT_VOLUME] = CcVolume;
}

static bool cc_toggle_enabled(CcId id, const DesktopLockMenuViewModel* model) {
    switch(id) {
    case CcQflipper:
        return model->qflipper_on;
    case CcBluetooth:
        return model->bt_on;
    case CcBigFap:
        return model->big_fap_on;
    case CcStatusLed:
        return model->status_led_on;
    case CcDarkMode:
        return model->dark_on;
    default:
        return false;
    }
}

static uint8_t cc_scan_row(uint8_t row, int start_col, int step) {
    for(int col = start_col; col >= 0 && col < CC_TILE_COLS; col += step) {
        const uint8_t slot = row * CC_TILE_COLS + col;
        if(cc_slot_available(slot)) return slot;
    }
    return UINT8_MAX;
}

static uint8_t cc_momentum_move(uint8_t idx, InputKey key) {
    if(idx == CC_SLOT_BRIGHTNESS) {
        switch(key) {
        case InputKeyLeft: {
            const uint8_t slot = cc_scan_row(0, CC_TILE_COLS - 1, -1);
            return slot == UINT8_MAX ? idx : slot;
        }
        case InputKeyRight:
        case InputKeyUp:
        case InputKeyDown:
            return CC_SLOT_VOLUME;
        default:
            return idx;
        }
    } else if(idx == CC_SLOT_VOLUME) {
        switch(key) {
        case InputKeyLeft: {
            const uint8_t slot = cc_scan_row(1, CC_TILE_COLS - 1, -1);
            return slot == UINT8_MAX ? idx : slot;
        }
        case InputKeyRight:
        case InputKeyUp:
        case InputKeyDown:
            return CC_SLOT_BRIGHTNESS;
        default:
            return idx;
        }
    }

    if(idx >= CC_SLOT_TILES) return idx;

    const uint8_t row = idx / CC_TILE_COLS;
    const uint8_t col = idx % CC_TILE_COLS;
    uint8_t next = idx;

    switch(key) {
    case InputKeyLeft:
        next = col > 0 ? cc_scan_row(row, col - 1, -1) : UINT8_MAX;
        if(next == UINT8_MAX) next = cc_scan_row(row, CC_TILE_COLS - 1, -1);
        break;
    case InputKeyRight:
        next = col + 1 < CC_TILE_COLS ? cc_scan_row(row, col + 1, 1) : UINT8_MAX;
        if(next == UINT8_MAX) next = row == 0 ? CC_SLOT_BRIGHTNESS : CC_SLOT_VOLUME;
        break;
    case InputKeyUp:
    case InputKeyDown: {
        const uint8_t other_row = row ^ 1;
        next = other_row * CC_TILE_COLS + col;
        if(!cc_slot_available(next)) {
            next = cc_scan_row(other_row, 0, 1);
        }
        break;
    }
    default:
        break;
    }

    if(next != UINT8_MAX && cc_slot_available(next)) return next;
    return idx;
}

static uint8_t cc_list_move(uint8_t idx, InputKey key) {
    if(s_list_count == 0) return 0;

    if(key == InputKeyUp || key == InputKeyLeft) {
        return idx == 0 ? s_list_count - 1 : idx - 1;
    }
    return idx + 1 >= s_list_count ? 0 : idx + 1;
}

static float cc_slider_value(NotificationApp* notification, CcId id) {
    if(!notification) return 0.0f;

    float value = 0.0f;
    if(id == CcBrightness) {
        value = notification->settings.display_brightness;
    } else if(id == CcVolume) {
        value = notification->settings.speaker_volume;
    }

    if(value < 0.0f) value = 0.0f;
    if(value > 1.0f) value = 1.0f;
    return value;
}

static void cc_slider_adjust(NotificationApp* notification, CcId id, float delta) {
    if(!notification) return;

    float* value = NULL;
    float minimum = 0.0f;
    if(id == CcBrightness) {
        value = &notification->settings.display_brightness;
        minimum = CC_BRIGHTNESS_MIN;
    } else if(id == CcVolume) {
        value = &notification->settings.speaker_volume;
    }
    if(!value) return;

    float next = *value + delta;
    if(next < minimum) next = minimum;
    if(next > 1.0f) next = 1.0f;
    *value = next;

    if(id == CcBrightness) {
        notification_message(notification, &sequence_display_backlight_force_on);
    } else {
        notification_message(notification, &cc_sequence_volume_preview);
    }
}

void desktop_lock_menu_set_callback(
    DesktopLockMenuView* lock_menu,
    DesktopLockMenuViewCallback callback,
    void* context) {
    furi_assert(lock_menu);
    furi_assert(callback);
    lock_menu->callback = callback;
    lock_menu->context = context;
}

void desktop_lock_menu_set_notification(
    DesktopLockMenuView* lock_menu,
    NotificationApp* notification) {
    furi_assert(lock_menu);
    with_view_model(
        lock_menu->view,
        DesktopLockMenuViewModel * model,
        { model->notification = notification; },
        false);
}

void desktop_lock_menu_set_style(
    DesktopLockMenuView* lock_menu,
    DesktopControlCenterStyle style) {
    furi_assert(lock_menu);
    if((unsigned)style >= DesktopControlCenterStyleCount) {
        style = DesktopControlCenterStyleCurrent;
    }

    with_view_model(
        lock_menu->view,
        DesktopLockMenuViewModel * model,
        {
            if(model->style != style) {
                model->style = style;
                model->idx = 0;
                model->top_row = 0;
                model->adjust = false;
            }

            if(model->style == DesktopControlCenterStyleMomentum) {
                model->idx = cc_clamp_slot(model->idx);
            } else {
                model->idx = cc_clamp_list(model->idx);
                lock_menu_scroll_to(model);
            }
        },
        true);
}

void desktop_lock_menu_set_idx(DesktopLockMenuView* lock_menu, uint8_t idx) {
    furi_assert(lock_menu);
    with_view_model(
        lock_menu->view,
        DesktopLockMenuViewModel * model,
        {
            if(model->style == DesktopControlCenterStyleMomentum) {
                model->idx = cc_clamp_slot(idx);
            } else {
                model->idx = cc_clamp_list(idx);
                lock_menu_scroll_to(model);
            }
        },
        true);
}

void desktop_lock_menu_set_states(
    DesktopLockMenuView* lock_menu,
    bool usb_available,
    bool qflipper_on,
    bool bt_on,
    bool big_fap_on,
    bool status_led_on,
    bool dark_on,
    bool custom_layout,
    const uint8_t* layout) {
    furi_assert(lock_menu);
    lock_menu_build_items(usb_available, big_fap_on, custom_layout, layout);

    /* Index nicht resetten — Caller (refresh nach Toggle) erwartet, dass die
     * Selektion stehen bleibt; bei out-of-range clampen wir, damit der Wechsel
     * vom Master- in den Off-Modus (verliert "Mesh Clients") nicht ins Leere
     * zeigt. */
    with_view_model(
        lock_menu->view,
        DesktopLockMenuViewModel * model,
        {
            model->qflipper_on = qflipper_on;
            model->bt_on = bt_on;
            model->big_fap_on = big_fap_on;
            model->status_led_on = status_led_on;
            model->dark_on = dark_on;

            if(model->style == DesktopControlCenterStyleMomentum) {
                model->idx = cc_clamp_slot(model->idx);
                model->top_row = 0;
            } else {
                model->idx = cc_clamp_list(model->idx);
                lock_menu_scroll_to(model);
            }
        },
        true);
}

static void cc_draw_tile_content(
    Canvas* canvas, CcId id, int32_t x, int32_t y, int32_t w, int32_t h) {
    if(id == CcStatusLed) {
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(canvas, x + w / 2, y + h / 2, AlignCenter, AlignCenter, "LED");
        return;
    }

    const Icon* icon = cc_info[id].icon;
    if(icon) {
        canvas_draw_icon(
            canvas,
            x + (w - (int32_t)icon_get_width(icon)) / 2,
            y + (h - (int32_t)icon_get_height(icon)) / 2,
            icon);
    }
}

static void cc_draw_list(
    Canvas* canvas,
    const DesktopLockMenuViewModel* model) {
    canvas_set_color(canvas, ColorBlack);
    canvas_draw_icon(canvas, -57, 0 + STATUS_BAR_Y_SHIFT, &I_DoorLeft_70x55);
    canvas_draw_icon(canvas, 116, 0 + STATUS_BAR_Y_SHIFT, &I_DoorRight_70x55);

    for(uint8_t row = 0; row < LOCK_MENU_VISIBLE; ++row) {
        const uint8_t index = model->top_row + row;
        if(index >= s_list_count) break;

        const CcId id = s_list[index];
        const int32_t y = 1 + row * 17 + STATUS_BAR_Y_SHIFT;
        if(cc_info[id].kind == CcKindToggle && cc_toggle_enabled(id, model)) {
            canvas_draw_rbox(canvas, 52, y, 24, 17, 4);
            canvas_set_color(canvas, ColorWhite);
        }
        cc_draw_tile_content(canvas, id, 52, y, 24, 17);
        canvas_set_color(canvas, ColorBlack);

        if(model->idx == index) {
            elements_frame(canvas, 48, y, 32, 17);
        }
    }
}

static void cc_draw_momentum(
    Canvas* canvas,
    const DesktopLockMenuViewModel* model) {
    canvas_set_color(canvas, ColorBlack);

    for(uint8_t i = 0; i < CC_SLOT_COUNT; ++i) {
        const CcId id = s_slots[i];
        if(id == CcNone) continue;

        const bool selected = model->idx == i;
        const bool slider = cc_info[id].kind == CcKindSlider;
        int32_t x;
        int32_t y;
        int32_t w;
        int32_t h;

        if(i < CC_SLOT_TILES) {
            x = CC_TILE_X + (i % CC_TILE_COLS) * CC_TILE_STEP_X;
            y = CC_TILE_Y + (i / CC_TILE_COLS) * CC_TILE_STEP_Y;
            w = CC_TILE_W;
            h = CC_TILE_H;
        } else {
            x = CC_SLIDER_X + (i - CC_SLOT_BRIGHTNESS) * CC_SLIDER_STEP;
            y = CC_SLIDER_Y;
            w = CC_SLIDER_W;
            h = CC_SLIDER_H;
        }

        if(selected) {
            elements_bold_rounded_frame(canvas, x - 1, y - 1, w + 1, h + 1);
        } else {
            canvas_draw_rframe(canvas, x, y, w, h, 5);
        }

        if(slider) {
            cc_draw_tile_content(canvas, id, x, y + 3, w, 16);

            const int32_t track_x = x + 6;
            const int32_t track_y = y + 21;
            const int32_t track_w = w - 12;
            const int32_t track_h = h - 25;
            const float fraction = cc_slider_value(model->notification, id);
            const int32_t fill = (int32_t)(fraction * (track_h - 2));
            canvas_draw_rframe(canvas, track_x, track_y, track_w, track_h, 2);
            if(fill) {
                canvas_draw_box(
                    canvas, track_x + 2, track_y + track_h - 1 - fill, track_w - 4, fill);
            }

            if(selected && model->adjust) {
                canvas_draw_rframe(canvas, x + 2, y + 2, w - 4, h - 4, 3);
            }
        } else {
            if(cc_info[id].kind == CcKindToggle && cc_toggle_enabled(id, model)) {
                canvas_draw_rbox(canvas, x, y, w, h, 5);
                canvas_set_color(canvas, ColorWhite);
            }
            cc_draw_tile_content(canvas, id, x, y, w, h);
            canvas_set_color(canvas, ColorBlack);
        }
    }
}

void desktop_lock_menu_draw_callback(Canvas* canvas, void* model) {
    DesktopLockMenuViewModel* m = model;

    if(m->style == DesktopControlCenterStyleMomentum) {
        cc_draw_momentum(canvas, m);
    } else {
        cc_draw_list(canvas, m);
    }
}

View* desktop_lock_menu_get_view(DesktopLockMenuView* lock_menu) {
    furi_assert(lock_menu);
    return lock_menu->view;
}

bool desktop_lock_menu_input_callback(InputEvent* event, void* context) {
    furi_assert(event);
    furi_assert(context);

    DesktopLockMenuView* lock_menu = context;
    DesktopControlCenterStyle style = DesktopControlCenterStyleCurrent;
    uint8_t idx = 0;
    bool adjusting = false;
    NotificationApp* notification = NULL;
    with_view_model(
        lock_menu->view,
        DesktopLockMenuViewModel * model,
        {
            style = model->style;
            idx = model->idx;
            adjusting = model->adjust;
            notification = model->notification;
        },
        false);

    const bool direction =
        event->key == InputKeyUp || event->key == InputKeyDown ||
        event->key == InputKeyLeft || event->key == InputKeyRight;
    const bool nav = direction &&
                     (event->type == InputTypeShort || event->type == InputTypeRepeat);
    bool consumed = false;

    if(nav) {
        if(adjusting) {
            const CcId id = style == DesktopControlCenterStyleMomentum ? s_slots[idx] : CcNone;
            if(cc_info[id].kind == CcKindSlider) {
                float delta = 0.0f;
                if(event->key == InputKeyLeft || event->key == InputKeyDown) {
                    delta = -CC_SLIDER_STEP_VALUE;
                } else if(event->key == InputKeyRight || event->key == InputKeyUp) {
                    delta = CC_SLIDER_STEP_VALUE;
                }

                if(delta != 0.0f) {
                    cc_slider_adjust(notification, id, delta);
                    with_view_model(
                        lock_menu->view,
                        DesktopLockMenuViewModel * model,
                        { UNUSED(model); },
                        true);
                    consumed = true;
                }
            }
        } else {
            uint8_t next = idx;
            if(style == DesktopControlCenterStyleMomentum) {
                next = cc_momentum_move(idx, event->key);
            } else {
                next = cc_list_move(idx, event->key);
            }

            if(next != idx) {
                with_view_model(
                    lock_menu->view,
                    DesktopLockMenuViewModel * model,
                    {
                        model->idx = next;
                        if(model->style == DesktopControlCenterStyleCurrent) {
                            lock_menu_scroll_to(model);
                        }
                    },
                    true);
            }
            consumed = true;
        }
    }

    if(event->key == InputKeyOk && event->type == InputTypeShort) {
        if(adjusting) {
            with_view_model(
                lock_menu->view,
                DesktopLockMenuViewModel * model,
                { model->adjust = false; },
                true);
            if(notification) notification_message_save_settings(notification);
            consumed = true;
        } else if(style == DesktopControlCenterStyleMomentum) {
            const CcId id = s_slots[idx];
            if(id != CcNone) {
                if(cc_info[id].kind == CcKindSlider) {
                    with_view_model(
                        lock_menu->view,
                        DesktopLockMenuViewModel * model,
                        { model->adjust = true; },
                        true);
                } else if(cc_info[id].event) {
                    lock_menu->callback(cc_info[id].event, lock_menu->context);
                }
            }
            consumed = true;
        } else if(idx < s_list_count) {
            const DesktopEvent desktop_event = cc_info[s_list[idx]].event;
            if(desktop_event) {
                lock_menu->callback(desktop_event, lock_menu->context);
            }
            consumed = true;
        }
    } else if(
        event->key == InputKeyOk && event->type == InputTypeLong && !adjusting &&
        style == DesktopControlCenterStyleMomentum && idx == CC_SLOT_BRIGHTNESS) {
        lock_menu->callback(DesktopLockMenuEventOpenDisplaySettings, lock_menu->context);
        consumed = true;
    } else if(
        event->key == InputKeyBack &&
        (event->type == InputTypeShort || event->type == InputTypeLong) && adjusting) {
        with_view_model(
            lock_menu->view,
            DesktopLockMenuViewModel * model,
            { model->adjust = false; },
            true);
        if(notification) notification_message_save_settings(notification);
        consumed = true;
    }

    return consumed;
}

DesktopLockMenuView* desktop_lock_menu_alloc(void) {
    DesktopLockMenuView* lock_menu = malloc(sizeof(DesktopLockMenuView));
    lock_menu->callback = NULL;
    lock_menu->context = NULL;
    lock_menu->view = view_alloc();
    view_allocate_model(lock_menu->view, ViewModelTypeLocking, sizeof(DesktopLockMenuViewModel));
    view_set_context(lock_menu->view, lock_menu);
    view_set_draw_callback(lock_menu->view, (ViewDrawCallback)desktop_lock_menu_draw_callback);
    view_set_input_callback(lock_menu->view, desktop_lock_menu_input_callback);

    // Default until the scene fills in real states on enter.
    lock_menu_build_items(false, false, false, NULL);
    with_view_model(
        lock_menu->view,
        DesktopLockMenuViewModel * model,
        {
            model->idx = cc_clamp_slot(0);
            model->top_row = 0;
            model->adjust = false;
            model->qflipper_on = false;
            model->bt_on = false;
            model->big_fap_on = false;
            model->status_led_on = false;
            model->dark_on = false;
            model->style = DesktopControlCenterStyleCurrent;
            model->notification = NULL;
        },
        false);

    return lock_menu;
}

void desktop_lock_menu_free(DesktopLockMenuView* lock_menu_view) {
    furi_assert(lock_menu_view);

    view_free(lock_menu_view->view);
    free(lock_menu_view);
}
