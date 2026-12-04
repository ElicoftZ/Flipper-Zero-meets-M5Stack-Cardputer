// Hotspot Arcade — host app (Cardputer-ADV port of tarikbc/hotspot-arcade).
//
// The device is both the Flipper "host" and the ESP32 "referee" of the upstream
// architecture: this app drives the vendored game engine in-process (ha_engine)
// and the SoftAP + captive-portal + WebSocket server (ha_net). Phones join the
// "Hotspot Arcade" WiFi, land on the bundled game page via the OS captive-portal
// sheet, and play; this screen shows the lobby, the active game and the feed.
#include "ha_bridge.h"
#include "ha_dash_view.h"

#include <furi.h>
#include <gui/gui.h>
#include <gui/view_dispatcher.h>
#include <gui/scene_manager.h>
#include <gui/modules/submenu.h>
#include <notification/notification.h>
#include <notification/notification_messages.h>

#define TAG "ha_app"

typedef enum {
    HaViewDash,
    HaViewSubmenu,
} HaView;

typedef enum {
    HaSceneDash,
    HaSceneGames,
} HaScene;

typedef enum {
    HaEventOpenGames = 100, // dashboard OK button
    HaEventToggle,          // dashboard Down button: Start/Stop session
    HaEventGamePicked,      // a game was selected in the submenu
} HaEvent;

typedef struct {
    Gui* gui;
    SceneManager* scene_manager;
    ViewDispatcher* view_dispatcher;
    Submenu* submenu;
    HaDashView* dash;
    NotificationApp* notifications;
} HaApp;

// which game id the submenu selection maps to (set before the custom event)
static uint8_t s_picked_game = 0;

// ---- actions ----

static void ha_toggle_session(HaApp* app) {
    (void)app;
    if(ha_ui_session_state() == 2) {
        ha_session_stop();
    } else {
        if(!ha_session_start()) {
            notification_message(app->notifications, &sequence_blink_red_100);
        }
    }
}

static void ha_pick_game_cb(void* ctx, uint32_t index) {
    // submenu indices: 0..19 = game ids 1..20, 20 = back to lobby, 21 = reset
    HaApp* app = ctx;
    if(index < 20) {
        s_picked_game = (uint8_t)(index + 1);
        view_dispatcher_send_custom_event(app->view_dispatcher, HaEventGamePicked);
        return;
    }
    if(index == 20) {
        s_picked_game = 0;
        view_dispatcher_send_custom_event(app->view_dispatcher, HaEventGamePicked);
        return;
    }
    if(index == 21) {
        ha_engine_reset_scores();
    }
    scene_manager_previous_scene(app->scene_manager);
}

static void ha_games_scene_on_enter(void* context) {
    HaApp* app = context;
    submenu_reset(app->submenu);
    submenu_set_header(app->submenu, "Hotspot Arcade");

    bool running = (ha_ui_session_state() == 2);
    if(!running) {
        submenu_add_item(app->submenu, "Start session first!", 99, ha_pick_game_cb, app);
    }
    // Engine game list, id order. "none" ids (there are none between 1..20) skip.
    for(uint8_t id = 1; id <= 20; id++) {
        const char* name = ha_ui_game_name(id);
        if(!name || strcmp(name, "none") == 0) continue;
        // The vendored names are the engine's protocol names; show them as-is.
        submenu_add_item(app->submenu, name, id - 1, ha_pick_game_cb, app);
    }
    if(running) {
        submenu_add_item(app->submenu, "< back to lobby", 20, ha_pick_game_cb, app);
        submenu_add_item(app->submenu, "Reset scores", 21, ha_pick_game_cb, app);
    }
    submenu_set_selected_item(app->submenu, 0);
    view_dispatcher_switch_to_view(app->view_dispatcher, HaViewSubmenu);
}

static bool ha_games_scene_on_event(void* context, SceneManagerEvent event) {
    HaApp* app = context;
    bool consumed = false;
    // SceneManagerEvent carries .type (Custom/Back/Tick) and .event (the id).
    // Matching on .event against the type enum never fires for custom ids
    // (100+), which left the Games menu unreachable.
    if(event.type == SceneManagerEventTypeCustom && event.event == HaEventGamePicked) {
        ha_engine_select_game(s_picked_game);
        consumed = true;
        scene_manager_previous_scene(app->scene_manager);
    }
    return consumed;
}

static void ha_games_scene_on_exit(void* context) {
    HaApp* app = context;
    submenu_reset(app->submenu);
    view_dispatcher_switch_to_view(app->view_dispatcher, HaViewDash);
}

static void ha_dash_scene_on_enter(void* context) {
    HaApp* app = context;
    // The dash scene must actually own the screen: without this the
    // dispatcher's fullscreen viewport sits on the GUI with NO active view —
    // nothing is drawn and every key is discarded (dead device until reboot).
    view_dispatcher_switch_to_view(app->view_dispatcher, HaViewDash);
}

static bool ha_dash_scene_on_event(void* context, SceneManagerEvent event) {
    HaApp* app = context;
    bool consumed = false;
    // Match on .type (Custom/Back/Tick), then .event (the custom id). The old
    // code compared .event against the type enum, so custom events (ids 100+)
    // never matched and Enter/Down did nothing.
    if(event.type == SceneManagerEventTypeCustom && event.event == HaEventOpenGames) {
        scene_manager_next_scene(app->scene_manager, HaSceneGames);
        consumed = true;
    } else if(event.type == SceneManagerEventTypeCustom && event.event == HaEventToggle) {
        ha_toggle_session(app);
        consumed = true;
    } else if(event.type == SceneManagerEventTypeTick) {
        // The dashboard draws live data (status, heap, clients) with no view
        // model, so it only repaints when the viewport is invalidated.
        // Reselect it on the dispatcher's existing 500 ms tick: no extra
        // timer, no extra task.
        view_dispatcher_switch_to_view(app->view_dispatcher, HaViewDash);
        consumed = true;
    }
    return consumed;
}

static void ha_dash_scene_on_exit(void* context) {
    (void)context;
}

// Arrays must have scene_num entries; designated-init scene tables are not the
// local convention (see wlan_app/scenes/scenes.c).
static void (*const ha_on_enter[])(void*) = {ha_dash_scene_on_enter, ha_games_scene_on_enter};
static bool (*const ha_on_event[])(void*, SceneManagerEvent) = {
    ha_dash_scene_on_event,
    ha_games_scene_on_event,
};
static void (*const ha_on_exit[])(void*) = {ha_dash_scene_on_exit, ha_games_scene_on_exit};

static const SceneManagerHandlers ha_scene_handlers = {
    .on_enter_handlers = ha_on_enter,
    .on_event_handlers = ha_on_event,
    .on_exit_handlers = ha_on_exit,
    .scene_num = 2,
};

static void ha_app_tick(void* context) {
    HaApp* app = context;
    scene_manager_handle_tick_event(app->scene_manager);
}

static bool ha_app_custom_cb(void* context, uint32_t event) {
    HaApp* app = context;
    return scene_manager_handle_custom_event(app->scene_manager, event);
}

static bool ha_app_back_cb(void* context) {
    HaApp* app = context;
    return scene_manager_handle_back_event(app->scene_manager);
}

static HaApp* ha_app_alloc(void) {
    HaApp* app = malloc(sizeof(HaApp));
    if(!app) return NULL;

    app->gui = furi_record_open(RECORD_GUI);
    app->notifications = furi_record_open(RECORD_NOTIFICATION);
    app->scene_manager = scene_manager_alloc(&ha_scene_handlers, app);
    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, ha_app_custom_cb);
    view_dispatcher_set_navigation_event_callback(app->view_dispatcher, ha_app_back_cb);
    view_dispatcher_set_tick_event_callback(app->view_dispatcher, ha_app_tick, 500);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    app->submenu = submenu_alloc();
    view_dispatcher_add_view(app->view_dispatcher, HaViewSubmenu, submenu_get_view(app->submenu));

    app->dash = ha_dash_view_alloc();
    view_dispatcher_add_view(app->view_dispatcher, HaViewDash, ha_dash_view_get_view(app->dash));

    return app;
}

static void ha_app_free(HaApp* app) {
    ha_session_stop();
    ha_net_deinit(); // nothing may outlive the app: task, event group, AP, sockets
    ha_dash_view_free(app->dash);
    view_dispatcher_remove_view(app->view_dispatcher, HaViewSubmenu);
    view_dispatcher_remove_view(app->view_dispatcher, HaViewDash);
    submenu_free(app->submenu);
    view_dispatcher_free(app->view_dispatcher);
    scene_manager_free(app->scene_manager);
    furi_record_close(RECORD_NOTIFICATION);
    furi_record_close(RECORD_GUI);
    free(app);
}

// Route the dashboard's buttons through the dispatcher as custom events.
static void ha_dash_menu_cb(void* ctx) {
    HaApp* app = ctx;
    view_dispatcher_send_custom_event(app->view_dispatcher, HaEventOpenGames);
}

static void ha_dash_toggle_cb(void* ctx) {
    HaApp* app = ctx;
    view_dispatcher_send_custom_event(app->view_dispatcher, HaEventToggle);
}

int32_t hotspot_arcade_app(void* p) {
    (void)p;
    // Idempotent one-time network task; on failure the dashboard status line
    // shows "no heap: net" instead of a dead screen.
    ha_net_init();

    HaApp* app = ha_app_alloc();
    if(!app) return 1;
    ha_dash_view_set_callbacks(app->dash, ha_dash_menu_cb, ha_dash_toggle_cb, app);

    scene_manager_next_scene(app->scene_manager, HaSceneDash);
    view_dispatcher_run(app->view_dispatcher);

    ha_app_free(app);
    return 0;
}
