#include <furi.h>
#include <gui/scene_manager.h>

#include <btshim.h>
#include <furi_hal_big_fap.h>
#include <loader/loader.h>
#include <momentum/settings.h>

#include "../desktop_i.h"
#include "../views/desktop_view_lock_menu.h"
#include "../helpers/qflipper_bridge.h"
#include "desktop_scene.h"

#include "sdkconfig.h"

/* qFlipper / USB-Storage need USB-OTG (ESP32-S3 / S2 only). */
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32S2
#define LOCK_MENU_USB_AVAILABLE true
#else
#define LOCK_MENU_USB_AVAILABLE false
#endif

void desktop_scene_lock_menu_callback(DesktopEvent event, void* context) {
    Desktop* desktop = (Desktop*)context;
    view_dispatcher_send_custom_event(desktop->view_dispatcher, event);
}

static bool desktop_lock_menu_bt_enabled(void) {
    Bt* bt = furi_record_open(RECORD_BT);
    BtSettings settings;
    bt_get_settings(bt, &settings);
    furi_record_close(RECORD_BT);
    return settings.enabled;
}

static void desktop_lock_menu_set_bt_enabled(bool enabled) {
    Bt* bt = furi_record_open(RECORD_BT);
    BtSettings settings;
    bt_get_settings(bt, &settings);
    settings.enabled = enabled;
    bt_set_settings(bt, &settings);
    furi_record_close(RECORD_BT);
}

/* Rebuild the menu from the live toggle states (used on enter and after a
 * toggle, so the Enable/Disable labels track reality). */
static void desktop_scene_lock_menu_refresh(Desktop* desktop) {
    desktop_lock_menu_set_style(
        desktop->lock_menu,
        (DesktopControlCenterStyle)desktop->settings.control_center_style);
    desktop_lock_menu_set_notification(desktop->lock_menu, desktop->notification);
    desktop_lock_menu_set_states(
        desktop->lock_menu,
        LOCK_MENU_USB_AVAILABLE,
        qflipper_bridge_is_active(),
        desktop_lock_menu_bt_enabled(),
        furi_hal_big_fap_is_active(),
        notification_status_led_get(desktop->notification),
        momentum_settings.dark_mode,
        desktop->settings.control_center_custom != 0,
        desktop->settings.control_center_layout);
}

void desktop_scene_lock_menu_on_enter(void* context) {
    Desktop* desktop = (Desktop*)context;

    desktop_lock_menu_set_callback(desktop->lock_menu, desktop_scene_lock_menu_callback, desktop);
    desktop_scene_lock_menu_refresh(desktop);
    gui_set_status_bar_hidden(desktop->gui, true);

    view_dispatcher_switch_to_view(desktop->view_dispatcher, DesktopViewIdLockMenu);
}

bool desktop_scene_lock_menu_on_event(void* context, SceneManagerEvent event) {
    Desktop* desktop = (Desktop*)context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeCustom) {
        switch(event.event) {
        case DesktopLockMenuEventOpenDisplaySettings:
            scene_manager_previous_scene(desktop->scene_manager);
            loader_start_detached_with_gui_error(desktop->loader, "notification_settings", NULL);
            consumed = true;
            break;
        case DesktopLockMenuEventQflipperToggle:
            if(qflipper_bridge_is_active()) {
                qflipper_bridge_stop();
            } else {
                qflipper_bridge_start();
            }
            /* Stay in the menu; refresh so the label flips. */
            desktop_scene_lock_menu_refresh(desktop);
            consumed = true;
            break;

        case DesktopLockMenuEventUsbStorage:
            /* The USB-Storage scene stops the qFlipper bridge itself (shared
             * composite / mutual exclusion). */
            scene_manager_next_scene(desktop->scene_manager, DesktopSceneUsbStorage);
            consumed = true;
            break;

        case DesktopLockMenuEventBluetoothToggle:
            desktop_lock_menu_set_bt_enabled(!desktop_lock_menu_bt_enabled());
            desktop_scene_lock_menu_refresh(desktop);
            consumed = true;
            break;

        case DesktopLockMenuEventMeshClients:
            /* T-Embed ist immer Master; der Master-Mesh-Service läuft on-demand in
             * der Mesh-Clients-Scene. */
            scene_manager_next_scene(desktop->scene_manager, DesktopSceneMeshClients);
            consumed = true;
            break;

        case DesktopLockMenuEventBigFapToggle:
            /* Both paths soft-reset and do NOT return: enter() reboots into the
             * clean max-heap state, exit() reboots back to normal. */
            if(furi_hal_big_fap_is_active()) {
                furi_hal_big_fap_exit();
            } else {
                furi_hal_big_fap_enter();
            }
            consumed = true;
            break;

        case DesktopLockMenuEventStatusLedToggle:
            notification_status_led_set(
                desktop->notification, !notification_status_led_get(desktop->notification));
            desktop_scene_lock_menu_refresh(desktop);
            consumed = true;
            break;

        case DesktopLockMenuEventLock:
            /* Lock now. desktop_lock() switches to the locked scene itself, so the
             * control centre is left behind automatically. With no credential the
             * locked screen unlocks with Back three times; with a PIN/password it
             * asks for it. */
            desktop_lock(desktop);
            consumed = true;
            break;

        case DesktopLockMenuEventDarkModeToggle:
            /* canvas.c inverts the whole UI on this flag; persist it. */
            momentum_settings.dark_mode = !momentum_settings.dark_mode;
            momentum_settings_save();
            desktop_scene_lock_menu_refresh(desktop);
            consumed = true;
            break;

        default:
            break;
        }
    }

    return consumed;
}

void desktop_scene_lock_menu_on_exit(void* context) {
    Desktop* desktop = (Desktop*)context;
    gui_set_status_bar_hidden(desktop->gui, false);
}
