// Hotspot Arcade — dashboard view (host side).
// One canvas screen: session state, roster size, active game, recent events,
// and the Start/Stop soft button. Games are picked in a submenu scene.
#pragma once
#include <gui/view.h>

typedef struct HaDashView HaDashView;

typedef void (*HaDashActionCb)(void* context);

HaDashView* ha_dash_view_alloc(void);
void ha_dash_view_free(HaDashView* v);
View* ha_dash_view_get_view(HaDashView* v);

// Callbacks into the app: OK opens the game menu, Right (legacy alias: Down)
// toggles Start/Stop — matching the drawn soft buttons Games / Start-Stop.
void ha_dash_view_set_callbacks(HaDashView* v, HaDashActionCb on_menu, HaDashActionCb on_toggle, void* ctx);
