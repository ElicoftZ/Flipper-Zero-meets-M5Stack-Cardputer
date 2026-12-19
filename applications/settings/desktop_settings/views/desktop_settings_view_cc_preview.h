#pragma once

#include <gui/view.h>
#include <desktop/desktop_settings.h>

typedef struct DesktopSettingsViewCcPreview DesktopSettingsViewCcPreview;

typedef void (*DesktopSettingsViewCcPreviewChangeCallback)(
    void* context,
    const uint8_t layout[DESKTOP_CONTROL_CENTER_TILE_COUNT]);

void desktop_settings_view_cc_preview_set_layout(
    DesktopSettingsViewCcPreview* instance,
    const uint8_t layout[DESKTOP_CONTROL_CENTER_TILE_COUNT],
    uint8_t selected);
void desktop_settings_view_cc_preview_set_change_callback(
    DesktopSettingsViewCcPreview* instance,
    DesktopSettingsViewCcPreviewChangeCallback callback,
    void* context);

DesktopSettingsViewCcPreview* desktop_settings_view_cc_preview_alloc(void);
void desktop_settings_view_cc_preview_free(DesktopSettingsViewCcPreview* instance);
View* desktop_settings_view_cc_preview_get_view(DesktopSettingsViewCcPreview* instance);
