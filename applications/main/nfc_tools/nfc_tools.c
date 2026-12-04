// NFC Tools -- one entry point that groups the NFC/RFID apps.
//
// The Cardputer-ADV has no NFC front-end of its own: "nfc" and friends only do
// anything with an external module on the Grove I2C bus (e.g. M5Stack Unit
// RFID2, or a Grove N2 NFC module), which each app reports on its own screen.
// This app is only a menu. Selecting a row hands the target appid to the
// loader (same path the app list uses) and exits.

#include <furi.h>
#include <gui/gui.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/submenu.h>
#include <loader/loader.h>
#include <rpc/rpc_app.h>
#include <esp_heap_caps.h>
#include <furi_hal_diag.h>

enum {
    NfcToolsViewSubmenu,
};

/* Menu rows send their row index as the custom event, so the RPC exit uses a
 * value no row can produce. */
#define NFC_TOOLS_EVENT_RPC_EXIT 0xFFFF

// Indexed by the submenu row; the launch name is the appid the loader resolves.
static const char* const nfc_tools_appids[] = {
    "nfc",
    "nfc_magic",
    "nfc_rfid_detector",
    "mifare_fuzzer",
    "rfid2_reader",
};

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    Submenu* submenu;
    RpcAppSystem* rpc_ctx;
} NfcToolsApp;

/* Every other app in the NFC family parses the "RPC %08lX" line the loader is
 * handed by the phone. Without this one the handset can start this menu but can
 * never stop it: the exit request is answered with ERROR_APP_NOT_RUNNING, the
 * menu keeps the loader locked, and every later app_start is refused. */
static void nfc_tools_rpc_command_callback(const RpcAppSystemEvent* event, void* context) {
    furi_assert(context);
    NfcToolsApp* app = (NfcToolsApp*)context;

    furi_assert(app->rpc_ctx);

    if(event->type == RpcAppEventTypeSessionClose || event->type == RpcAppEventTypeAppExit) {
        fw_diag_log("NT rpc exit ev=%d", (int)event->type);
        view_dispatcher_send_custom_event(app->view_dispatcher, NFC_TOOLS_EVENT_RPC_EXIT);
    } else {
        rpc_system_app_confirm(app->rpc_ctx, false);
    }
}

static void nfc_tools_menu_callback(void* context, uint32_t index) {
    NfcToolsApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, index);
}

static bool nfc_tools_custom_event_callback(void* context, uint32_t event) {
    NfcToolsApp* app = context;

    if(event == NFC_TOOLS_EVENT_RPC_EXIT) {
        view_dispatcher_stop(app->view_dispatcher);
        return true;
    }

    if(event >= COUNT_OF(nfc_tools_appids)) return false;

    Loader* loader = furi_record_open(RECORD_LOADER);
    loader_start_detached_with_gui_error(loader, nfc_tools_appids[event], NULL);
    furi_record_close(RECORD_LOADER);

    // Give the loader a moment to spawn the app so it owns the screen before
    // this menu tears itself down.
    furi_delay_ms(50);
    view_dispatcher_stop(app->view_dispatcher);
    return true;
}

static bool nfc_tools_back_event_callback(void* context) {
    NfcToolsApp* app = context;
    view_dispatcher_stop(app->view_dispatcher);
    return true;
}

int32_t nfc_tools_app(void* p) {
    const char* args = p;

    NfcToolsApp* app = malloc(sizeof(NfcToolsApp));
    if(!app) return 0;
    memset(app, 0, sizeof(NfcToolsApp));

    app->gui = furi_record_open(RECORD_GUI);
    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, nfc_tools_custom_event_callback);
    view_dispatcher_set_navigation_event_callback(
        app->view_dispatcher, nfc_tools_back_event_callback);
    view_dispatcher_attach_to_gui(
        app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    app->submenu = submenu_alloc();
    submenu_set_header(app->submenu, "NFC Tools");
    submenu_add_item(app->submenu, "NFC", 0, nfc_tools_menu_callback, app);
    submenu_add_item(app->submenu, "NFC Magic", 1, nfc_tools_menu_callback, app);
    submenu_add_item(app->submenu, "RFID Detector", 2, nfc_tools_menu_callback, app);
    submenu_add_item(app->submenu, "Mifare Fuzzer", 3, nfc_tools_menu_callback, app);
    submenu_add_item(app->submenu, "RFID2 Reader", 4, nfc_tools_menu_callback, app);

    view_dispatcher_add_view(
        app->view_dispatcher, NfcToolsViewSubmenu, submenu_get_view(app->submenu));
    view_dispatcher_switch_to_view(app->view_dispatcher, NfcToolsViewSubmenu);

    /* A launch carrying "RPC <ctx>" comes from the phone; claim the session so
     * the handset can actually close this menu again. */
    if(args && sscanf(args, "RPC %p", &app->rpc_ctx) == 1) {
        fw_diag_log(
            "NT start rpc free=%u",
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        rpc_system_app_set_callback(app->rpc_ctx, nfc_tools_rpc_command_callback, app);
        rpc_system_app_send_started(app->rpc_ctx);
    }

    view_dispatcher_run(app->view_dispatcher);

    if(app->rpc_ctx) {
        fw_diag_log("NT exit");
        rpc_system_app_send_exited(app->rpc_ctx);
        rpc_system_app_set_callback(app->rpc_ctx, NULL, NULL);
        app->rpc_ctx = NULL;
    }

    view_dispatcher_remove_view(app->view_dispatcher, NfcToolsViewSubmenu);
    submenu_free(app->submenu);
    view_dispatcher_free(app->view_dispatcher);
    furi_record_close(RECORD_GUI);
    free(app);
    return 0;
}
