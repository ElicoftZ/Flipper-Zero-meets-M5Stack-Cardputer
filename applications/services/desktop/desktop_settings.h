#pragma once

#include <stdint.h>

#define DISPLAY_BATTERY_BAR              0
#define DISPLAY_BATTERY_PERCENT          1
#define DISPLAY_BATTERY_INVERTED_PERCENT 2
#define DISPLAY_BATTERY_RETRO_3          3
#define DISPLAY_BATTERY_RETRO_5          4
#define DISPLAY_BATTERY_BAR_PERCENT      5
#define DISPLAY_BATTERY_OFF              6

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    FavoriteAppLeftShort,
    FavoriteAppLeftLong,
    FavoriteAppRightShort,
    FavoriteAppRightLong,
    FavoriteAppOkLong,

    FavoriteAppNumber,
} FavoriteAppShortcut;

typedef enum {
    DummyAppLeftShort,
    DummyAppLeftLong,
    DummyAppRightShort,
    DummyAppRightLong,
    DummyAppUpLong,
    DummyAppDownShort,
    DummyAppDownLong,
    DummyAppOkShort,
    DummyAppOkLong,

    DummyAppNumber,
} DummyAppShortcut;

typedef struct {
    char name_or_path[128];
} FavoriteApp;

typedef enum {
    DesktopHoldOkActionFavoriteApp = 0,
    DesktopHoldOkActionControlCenter,
    DesktopHoldOkActionCount,
} DesktopHoldOkAction;

typedef enum {
    DesktopControlCenterStyleCurrent = 0,
    DesktopControlCenterStyleMomentum,
    DesktopControlCenterStyleCount,
} DesktopControlCenterStyle;

/* One tile slot in the Momentum Control Centre grid (slots 0..5; brightness
 * and volume keep the two fixed slider slots). Values are stored in
 * DesktopSettings.control_center_layout and must stay in step with the CcId
 * order in desktop_view_lock_menu.c. */
#define DESKTOP_CONTROL_CENTER_TILE_COUNT 6
typedef enum {
    DesktopControlCenterNone = 0,
    DesktopControlCenterQflipper,
    DesktopControlCenterUsbStorage,
    DesktopControlCenterBluetooth,
    DesktopControlCenterMeshClients,
    DesktopControlCenterBigFap,
    DesktopControlCenterStatusLed,
    DesktopControlCenterDarkMode,
    DesktopControlCenterLock,
    DesktopControlCenterChoiceCount,
} DesktopControlCenterTile;

typedef struct {
    uint32_t auto_lock_delay_ms;
    uint8_t usb_inhibit_auto_lock;
    uint8_t displayBatteryPercentage;
    uint8_t dummy_mode;
    uint8_t display_clock;
    FavoriteApp favorite_apps[FavoriteAppNumber];
    FavoriteApp dummy_apps[DummyAppNumber];
    uint8_t hold_ok_action;
    uint8_t control_center_style;
    uint8_t control_center_custom; /* 1 = load control_center_layout */
    uint8_t control_center_layout[DESKTOP_CONTROL_CENTER_TILE_COUNT];
} DesktopSettings;

void desktop_settings_load(DesktopSettings* settings);
void desktop_settings_save(const DesktopSettings* settings);

/* Name of a selectable Control Centre tile app, never NULL. */
const char* desktop_control_center_tile_name(uint8_t tile);

/* Fixed tile list used when no custom layout is saved. */
void desktop_control_center_default_layout(uint8_t layout[DESKTOP_CONTROL_CENTER_TILE_COUNT]);

#ifdef __cplusplus
}
#endif
