#include <furi.h>
#include <furi_hal_rtc.h>
#include <gui/gui.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/submenu.h>
#include <gui/modules/text_input.h>
#include <gui/modules/dialog_ex.h>
#include <string.h>

#include "../../applications/services/desktop/views/desktop_view_pin_input.h"

typedef enum {
    LockViewMenu,
    LockViewPassword,
    LockViewPin,
    LockViewRecoveryCode,
} LockView;

typedef enum {
    LockScreenMenu,
    LockScreenSetup,
    LockScreenConfirm,
    LockScreenAuthChange,
    LockScreenAuthOff,
    LockScreenRecoveryCode,
} LockScreen;

typedef enum {
    LockActionSetPassword,
    LockActionSetPin,
    LockActionChange,
    LockActionOff,
    LockActionSubmit,
    LockActionBack,
    LockActionRecoverySaved,
} LockAction;

typedef struct {
    ViewDispatcher* dispatcher;
    Submenu* menu;
    TextInput* text;
    DesktopViewPinInput* pin;
    DialogEx* recovery_dialog;
    LockScreen screen;
    DesktopTextCredential type;
    DesktopTextCredential new_type;
    char password_entry[DESKTOP_PASSWORD_MAX_LEN + 1];
    char password_first[DESKTOP_PASSWORD_MAX_LEN + 1];
    DesktopPinCode pin_entry;
    char recovery_code[DESKTOP_RECOVERY_CODE_LEN + 1];
} LockSettings;

static void lock_settings_menu_action(void* context, uint32_t action) {
    LockSettings* app = context;
    view_dispatcher_send_custom_event(app->dispatcher, action);
}

static void lock_settings_password_done(void* context) {
    lock_settings_menu_action(context, LockActionSubmit);
}

static void lock_settings_pin_done(const DesktopPinCode* pin, void* context) {
    LockSettings* app = context;
    app->pin_entry = *pin;
    lock_settings_menu_action(app, LockActionSubmit);
}

static void lock_settings_pin_back(void* context) {
    lock_settings_menu_action(context, LockActionBack);
}

static void lock_settings_recovery_dialog_result(DialogExResult result, void* context) {
    if(result == DialogExResultRight) {
        lock_settings_menu_action(context, LockActionRecoverySaved);
    }
}

static void lock_settings_show_menu(LockSettings* app) {
    app->screen = LockScreenMenu;
    memset(app->password_entry, 0, sizeof(app->password_entry));
    memset(app->password_first, 0, sizeof(app->password_first));
    memset(&app->pin_entry, 0, sizeof(app->pin_entry));
    dialog_ex_set_text(app->recovery_dialog, "", 64, 29, AlignCenter, AlignCenter);
    memset(app->recovery_code, 0, sizeof(app->recovery_code));
    text_input_reset(app->text);
    desktop_view_pin_input_reset_pin(app->pin);
    submenu_reset(app->menu);
    app->type = desktop_text_credential_get();
    if(app->type != DesktopCredentialNone) {
        const bool numeric = app->type == DesktopCredentialPin;
        submenu_set_header(app->menu, numeric ? "PIN on" : "Password on");
        submenu_add_item(
            app->menu, numeric ? "Change PIN" : "Change password",
            LockActionChange, lock_settings_menu_action, app);
        submenu_add_item(
            app->menu, numeric ? "Use a password" : "Use a PIN",
            numeric ? LockActionSetPassword : LockActionSetPin, lock_settings_menu_action, app);
        submenu_add_item(
            app->menu, "Turn protection off", LockActionOff, lock_settings_menu_action, app);
    } else if(desktop_pin_code_is_set()) {
        submenu_set_header(app->menu, "Arrow PIN on");
        submenu_add_item(
            app->menu, "Turn off arrow PIN", LockActionOff, lock_settings_menu_action, app);
    } else {
        submenu_set_header(app->menu, "Lock security off");
        submenu_add_item(
            app->menu, "Set password", LockActionSetPassword, lock_settings_menu_action, app);
        submenu_add_item(
            app->menu, "Set PIN", LockActionSetPin, lock_settings_menu_action, app);
    }
    view_dispatcher_switch_to_view(app->dispatcher, LockViewMenu);
}

static void lock_settings_prompt(LockSettings* app, LockScreen screen, const char* label) {
    app->screen = screen;
    if(app->type != DesktopCredentialNone) {
        memset(app->password_entry, 0, sizeof(app->password_entry));
        text_input_reset(app->text);
        text_input_set_masked(app->text, true);
        text_input_set_header_text(app->text, label);
        text_input_set_minimum_length(app->text, DESKTOP_PASSWORD_MIN_LEN);
        text_input_set_result_callback(
            app->text,
            lock_settings_password_done,
            app,
            app->password_entry,
            app->type == DesktopCredentialPin ? DESKTOP_PIN_CODE_MAX_LEN + 1 :
                                                sizeof(app->password_entry),
            false);
        view_dispatcher_switch_to_view(app->dispatcher, LockViewPassword);
    } else {
        desktop_view_pin_input_reset_pin(app->pin);
        desktop_view_pin_input_set_label_secondary(app->pin, 4, 25, label);
        view_dispatcher_switch_to_view(app->dispatcher, LockViewPin);
    }
}

static void lock_settings_setup(LockSettings* app) {
    app->type = app->new_type;
    lock_settings_prompt(
        app, LockScreenSetup, app->type == DesktopCredentialPin ? "New PIN (4-10 digits)" :
                                                                   "New password (4-32)");
}

static const char* lock_settings_auth_label(LockSettings* app) {
    if(app->type == DesktopCredentialPin) return "Current PIN";
    if(app->type == DesktopCredentialPassword) return "Current password";
    return "Current arrow PIN";
}

static void lock_settings_submit(LockSettings* app) {
    switch(app->screen) {
    case LockScreenMenu:
    case LockScreenRecoveryCode:
        break;
    case LockScreenSetup:
        if(app->type == DesktopCredentialPin && !desktop_numeric_pin_valid(app->password_entry)) {
            lock_settings_prompt(app, LockScreenSetup, "PIN needs 4-10 digits");
            break;
        }
        memcpy(app->password_first, app->password_entry, sizeof(app->password_first));
        lock_settings_prompt(
            app, LockScreenConfirm,
            app->type == DesktopCredentialPin ? "Confirm PIN" : "Confirm password");
        break;
    case LockScreenConfirm: {
        if(strcmp(app->password_entry, app->password_first) != 0) {
            lock_settings_prompt(app, LockScreenSetup, "Mismatch. Start again");
            break;
        }
        desktop_recovery_generate(app->recovery_code);
        memset(app->password_entry, 0, sizeof(app->password_entry));
        text_input_reset(app->text);
        app->screen = LockScreenRecoveryCode;
        dialog_ex_set_header(
            app->recovery_dialog, "Did you save the code?", 64, 7, AlignCenter, AlignCenter);
        dialog_ex_set_text(
            app->recovery_dialog, app->recovery_code, 64, 29, AlignCenter, AlignCenter);
        view_dispatcher_switch_to_view(app->dispatcher, LockViewRecoveryCode);
        break;
    }
    case LockScreenAuthChange:
    case LockScreenAuthOff: {
        const bool authenticated = app->type == DesktopCredentialNone ?
                                       desktop_pin_code_check(&app->pin_entry) :
                                       desktop_text_credential_check(app->password_entry);
        if(!authenticated) {
            lock_settings_prompt(app, app->screen, "Wrong credential. Retry");
        } else if(app->screen == LockScreenAuthChange) {
            lock_settings_setup(app);
        } else {
            const bool removed = app->type == DesktopCredentialNone ? desktop_pin_code_reset() :
                                                                      desktop_text_credential_reset();
            if(!removed) {
                lock_settings_prompt(app, LockScreenAuthOff, "Remove failed. Retry");
                break;
            }
            furi_hal_rtc_set_pin_fails(0);
            lock_settings_show_menu(app);
        }
        break;
    }
    }
}

static bool lock_settings_back(void* context) {
    LockSettings* app = context;
    if(app->screen == LockScreenMenu) {
        view_dispatcher_stop(app->dispatcher);
    } else if(app->screen != LockScreenRecoveryCode) {
        lock_settings_show_menu(app);
    }
    return true;
}

static bool lock_settings_event(void* context, uint32_t action) {
    LockSettings* app = context;
    switch(action) {
    case LockActionSetPassword:
    case LockActionSetPin:
        app->new_type = action == LockActionSetPassword ? DesktopCredentialPassword :
                                                          DesktopCredentialPin;
        if(app->type != DesktopCredentialNone) {
            lock_settings_prompt(app, LockScreenAuthChange, lock_settings_auth_label(app));
        } else {
            lock_settings_setup(app);
        }
        break;
    case LockActionChange:
        app->new_type = app->type;
        lock_settings_prompt(app, LockScreenAuthChange, lock_settings_auth_label(app));
        break;
    case LockActionOff:
        lock_settings_prompt(app, LockScreenAuthOff, lock_settings_auth_label(app));
        break;
    case LockActionSubmit:
        lock_settings_submit(app);
        break;
    case LockActionBack:
        return lock_settings_back(app);
    case LockActionRecoverySaved:
        if(app->screen == LockScreenRecoveryCode) {
            if(desktop_text_credential_set(app->type, app->password_first, app->recovery_code)) {
                furi_hal_rtc_set_pin_fails(0);
                lock_settings_show_menu(app);
            } else {
                dialog_ex_set_header(
                    app->recovery_dialog, "Save failed. Retry?", 64, 7, AlignCenter, AlignCenter);
            }
        }
        break;
    default:
        return false;
    }
    return true;
}

int32_t desktop_settings_app(void* p) {
    UNUSED(p);
    LockSettings app = {0};
    Gui* gui = furi_record_open(RECORD_GUI);
    app.dispatcher = view_dispatcher_alloc();
    app.menu = submenu_alloc();
    app.text = text_input_alloc();
    app.pin = desktop_view_pin_input_alloc();
    app.recovery_dialog = dialog_ex_alloc();
    dialog_ex_set_context(app.recovery_dialog, &app);
    dialog_ex_set_result_callback(app.recovery_dialog, lock_settings_recovery_dialog_result);
    dialog_ex_set_left_button_text(app.recovery_dialog, "Not yet");
    dialog_ex_set_right_button_text(app.recovery_dialog, "Yes");
    desktop_view_pin_input_set_context(app.pin, &app);
    desktop_view_pin_input_set_done_callback(app.pin, lock_settings_pin_done);
    desktop_view_pin_input_set_back_callback(app.pin, lock_settings_pin_back);
    desktop_view_pin_input_hide_pin(app.pin, true);
    desktop_view_pin_input_set_pin_position(app.pin, 64, 37);
    desktop_view_pin_input_set_label_button(app.pin, "OK");

    view_dispatcher_set_event_callback_context(app.dispatcher, &app);
    view_dispatcher_set_custom_event_callback(app.dispatcher, lock_settings_event);
    view_dispatcher_set_navigation_event_callback(app.dispatcher, lock_settings_back);
    view_dispatcher_add_view(app.dispatcher, LockViewMenu, submenu_get_view(app.menu));
    view_dispatcher_add_view(app.dispatcher, LockViewPassword, text_input_get_view(app.text));
    view_dispatcher_add_view(app.dispatcher, LockViewPin, desktop_view_pin_input_get_view(app.pin));
    view_dispatcher_add_view(
        app.dispatcher, LockViewRecoveryCode, dialog_ex_get_view(app.recovery_dialog));
    view_dispatcher_attach_to_gui(app.dispatcher, gui, ViewDispatcherTypeFullscreen);
    lock_settings_show_menu(&app);
    view_dispatcher_run(app.dispatcher);

    view_dispatcher_remove_view(app.dispatcher, LockViewRecoveryCode);
    view_dispatcher_remove_view(app.dispatcher, LockViewPin);
    view_dispatcher_remove_view(app.dispatcher, LockViewPassword);
    view_dispatcher_remove_view(app.dispatcher, LockViewMenu);
    desktop_view_pin_input_free(app.pin);
    dialog_ex_free(app.recovery_dialog);
    text_input_free(app.text);
    submenu_free(app.menu);
    view_dispatcher_free(app.dispatcher);
    furi_record_close(RECORD_GUI);
    return 0;
}
