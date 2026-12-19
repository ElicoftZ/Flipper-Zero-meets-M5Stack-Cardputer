/* Control Center view API adapted from Momentum firmware
 * (ElicoftZ/Momuntum_Flipper_For_T_Embed, revision b4bce74931eaa78ea264dd7047bc00e7f8cbf770),
 * GPLv3. */

#pragma once

#include <gui/view.h>
#include "desktop_events.h"
#include "../desktop_settings.h"

#define HINT_TIMEOUT 2

typedef struct NotificationApp NotificationApp;

typedef struct DesktopLockMenuView DesktopLockMenuView;

typedef void (*DesktopLockMenuViewCallback)(DesktopEvent event, void* context);

struct DesktopLockMenuView {
    View* view;
    DesktopLockMenuViewCallback callback;
    void* context;
};

/* Shared Control Centre model: the existing OFW-style scrolling list and the
 * Momentum-style tile grid. */
typedef struct {
    uint8_t idx; // selected item (list index, or fixed layout slot)
    uint8_t top_row; // first visible list item
    bool adjust; // slider adjust sub-mode
    // Toggle states, filled by desktop_lock_menu_set_states():
    bool qflipper_on;
    bool bt_on;
    bool big_fap_on;
    bool status_led_on;
    bool dark_on;
    DesktopControlCenterStyle style;
    /* Brightness/Volume are adjusted live from inside the view, mirroring
     * Momentum's Control Centre. NULL is tolerated (sliders read as empty). */
    NotificationApp* notification;
} DesktopLockMenuViewModel;

void desktop_lock_menu_set_callback(
    DesktopLockMenuView* lock_menu,
    DesktopLockMenuViewCallback callback,
    void* context);

View* desktop_lock_menu_get_view(DesktopLockMenuView* lock_menu);
void desktop_lock_menu_set_idx(DesktopLockMenuView* lock_menu, uint8_t idx);

/** Choose between the existing OFW list and the Momentum-style tile grid. */
void desktop_lock_menu_set_style(
    DesktopLockMenuView* lock_menu,
    DesktopControlCenterStyle style);

/** Give the view the notification service so the Brightness/Volume controls can
 *  read and adjust the live values. Safe to pass NULL. */
void desktop_lock_menu_set_notification(
    DesktopLockMenuView* lock_menu,
    NotificationApp* notification);

/** Rebuild the menu items from the current toggle states. `usb_available` gates
 *  the qFlipper / USB-Storage entries (USB-OTG is ESP32-S3/S2 only).
 *  `custom_layout` and `layout` come from DesktopSettings: when set, the
 *  Momentum tile grid loads that saved list instead of the fixed tile list. */
void desktop_lock_menu_set_states(
    DesktopLockMenuView* lock_menu,
    bool usb_available,
    bool qflipper_on,
    bool bt_on,
    bool big_fap_on,
    bool status_led_on,
    bool dark_on,
    bool custom_layout,
    const uint8_t* layout);

DesktopLockMenuView* desktop_lock_menu_alloc(void);
void desktop_lock_menu_free(DesktopLockMenuView* lock_menu);
