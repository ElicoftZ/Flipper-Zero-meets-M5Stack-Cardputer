#include "../wlan_app.h"
#include "../wlan_jammer.h"

#include <stdio.h>

static void jammer_run_draw(WlanApp* app) {
    WlanJammer* jam = &app->jammer;
    char line[48];

    widget_reset(app->widget);

    snprintf(
        line,
        sizeof(line),
        "%s %s",
        jam->source == WJ_SRC_C5 ? "C5" : "S3",
        jam->live_band == WJ_BAND_5G ? "5 GHz" : "2.4 GHz");
    widget_add_string_element(app->widget, 2, 1, AlignLeft, AlignTop, FontPrimary, line);
    widget_add_string_element(app->widget, 126, 1, AlignRight, AlignTop, FontPrimary,
                              jam->running ? "RUN" : "STOP");

    snprintf(line, sizeof(line), "Target: %s", wlan_jammer_target_short(jam->target));
    widget_add_string_element(app->widget, 2, 18, AlignLeft, AlignTop, FontSecondary, line);

    snprintf(line, sizeof(line), "Strategy: %s", wlan_jammer_strategy_name(jam->strategy));
    widget_add_string_element(app->widget, 2, 28, AlignLeft, AlignTop, FontSecondary, line);

    if(jam->channel == 0) {
        snprintf(line, sizeof(line), "CH: hop  air %u", jam->live_channel);
    } else {
        snprintf(line, sizeof(line), "CH: %u  air %u", jam->channel, jam->live_channel);
    }
    widget_add_string_element(app->widget, 2, 38, AlignLeft, AlignTop, FontSecondary, line);

    snprintf(line, sizeof(line), "F:%lu dA:%lu", (unsigned long)jam->frames,
             (unsigned long)jam->deauths);
    widget_add_string_element(app->widget, 2, 48, AlignLeft, AlignTop, FontSecondary, line);

    if(jam->source == WJ_SRC_C5) {
        snprintf(line, sizeof(line), "Link: C5 v%02X err %02X", jam->c5_version, jam->c5_error);
    } else {
        snprintf(line, sizeof(line), "Link: S3 local err %02X", jam->c5_error);
    }
    widget_add_string_element(app->widget, 2, 56, AlignLeft, AlignTop, FontSecondary, line);
}

static void jammer_run_fail(WlanApp* app) {
    WlanJammer* jam = &app->jammer;

    widget_reset(app->widget);
    widget_add_string_element(app->widget, 2, 2, AlignLeft, AlignTop, FontPrimary,
                              "Start failed");
    widget_add_string_element(app->widget, 2, 20, AlignLeft, AlignTop, FontSecondary,
                              jam->source == WJ_SRC_C5 ? "C5 link is gone" : "S3 radio busy");
    if(jam->c5_error) {
        char line[32];
        snprintf(line, sizeof(line), "err %02X", jam->c5_error);
        widget_add_string_element(app->widget, 2, 32, AlignLeft, AlignTop, FontSecondary, line);
    }
    widget_add_string_element(app->widget, 2, 48, AlignLeft, AlignTop, FontSecondary,
                              "Back = menu");
}

void wlan_app_scene_jammer_run_on_enter(void* context) {
    WlanApp* app = context;
    WlanJammer* jam = &app->jammer;

    if(!wlan_jammer_start(jam)) {
        /* Link dropped or radio busy between menu and start: bounce back, the
           menu re-probes on its next tick. */
        jam->running = false;
        jammer_run_fail(app);
        view_dispatcher_switch_to_view(app->view_dispatcher, WlanAppViewWidget);
        return;
    }

    jammer_run_draw(app);
    view_dispatcher_switch_to_view(app->view_dispatcher, WlanAppViewWidget);
}

bool wlan_app_scene_jammer_run_on_event(void* context, SceneManagerEvent event) {
    WlanApp* app = context;
    WlanJammer* jam = &app->jammer;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeTick) {
        wlan_jammer_poll(jam);
        jammer_run_draw(app);
        consumed = true;
    } else if(event.type == SceneManagerEventTypeBack) {
        wlan_jammer_stop(jam);
        scene_manager_previous_scene(app->scene_manager);
        consumed = true;
    }

    return consumed;
}

void wlan_app_scene_jammer_run_on_exit(void* context) {
    WlanApp* app = context;
    /* Safety net: leaving by any route must never leave a radio blasting. */
    if(app->jammer.running) wlan_jammer_stop(&app->jammer);
}
