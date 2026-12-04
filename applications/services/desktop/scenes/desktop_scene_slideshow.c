#include <storage/storage.h>
#include <nvs.h>

#include "../desktop_i.h"
#include "../views/desktop_view_slideshow.h"
#include "../views/desktop_events.h"
#include "desktop_scene.h"
#include <power/power_service/power.h>

#define INTRO_NAMESPACE "desktop_ui"
#define INTRO_SEEN_KEY  "welcome_seen"

static bool desktop_intro_pending(void) {
    nvs_handle_t nvs;
    esp_err_t result = nvs_open(INTRO_NAMESPACE, NVS_READONLY, &nvs);
    if(result != ESP_OK) return result == ESP_ERR_NVS_NOT_FOUND;
    uint8_t seen = 0;
    result = nvs_get_u8(nvs, INTRO_SEEN_KEY, &seen);
    nvs_close(nvs);
    return result == ESP_ERR_NVS_NOT_FOUND || (result == ESP_OK && !seen);
}

static void desktop_intro_mark_seen(void) {
    nvs_handle_t nvs;
    if(nvs_open(INTRO_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK) {
        if(nvs_set_u8(nvs, INTRO_SEEN_KEY, 1) == ESP_OK) nvs_commit(nvs);
        nvs_close(nvs);
    }
}

void desktop_scene_slideshow_maybe_open(Desktop* desktop) {
    if(desktop->intro_checked || desktop->locked || desktop->app_running ||
       scene_manager_get_current_scene(desktop->scene_manager) != DesktopSceneMain) return;
    desktop->intro_checked = true;
    if(desktop_intro_pending() || storage_file_exists(desktop->storage, SLIDESHOW_FS_PATH)) {
        scene_manager_next_scene(desktop->scene_manager, DesktopSceneSlideshow);
    }
}

void desktop_scene_slideshow_callback(DesktopEvent event, void* context) {
    Desktop* desktop = (Desktop*)context;
    view_dispatcher_send_custom_event(desktop->view_dispatcher, event);
}

void desktop_scene_slideshow_on_enter(void* context) {
    Desktop* desktop = (Desktop*)context;
    DesktopSlideshowView* slideshow_view = desktop->slideshow_view;

    desktop_view_slideshow_set_callback(slideshow_view, desktop_scene_slideshow_callback, desktop);
    const bool staged = storage_file_exists(desktop->storage, SLIDESHOW_FS_PATH);
    scene_manager_set_scene_state(desktop->scene_manager, DesktopSceneSlideshow, staged);
    desktop_view_slideshow_configure(slideshow_view, staged ? SLIDESHOW_FS_PATH : NULL, true);

    /* A welcome slideshow with a battery icon over it looks broken, so use the
     * same status-bar hide the lock menu uses while the slideshow is visible. */
    gui_set_status_bar_hidden(desktop->gui, true);

    view_dispatcher_switch_to_view(desktop->view_dispatcher, DesktopViewIdSlideshow);
}

bool desktop_scene_slideshow_on_event(void* context, SceneManagerEvent event) {
    Desktop* desktop = (Desktop*)context;
    bool consumed = false;
    Power* power = NULL;

    if(event.type == SceneManagerEventTypeCustom) {
        switch(event.event) {
        case DesktopSlideshowCompleted:
            desktop_intro_mark_seen();
            if(scene_manager_get_scene_state(desktop->scene_manager, DesktopSceneSlideshow)) {
                storage_common_remove(desktop->storage, SLIDESHOW_FS_PATH);
            }
            scene_manager_previous_scene(desktop->scene_manager);
            consumed = true;
            break;
        case DesktopSlideshowPoweroff:
            power = furi_record_open(RECORD_POWER);
            power_off(power);
            furi_record_close(RECORD_POWER);
            consumed = true;
            break;

        default:
            break;
        }
    }
    return consumed;
}

void desktop_scene_slideshow_on_exit(void* context) {
    Desktop* desktop = context;
    /* Put the status bar back; the lock screen manages this flag too, so it
     * must not be left set by a scene that merely borrowed it. */
    gui_set_status_bar_hidden(desktop->gui, false);
}
