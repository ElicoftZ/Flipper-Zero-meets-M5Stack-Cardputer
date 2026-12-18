#pragma once

#include <gui/view.h>
#include <stdint.h>

typedef struct {
    char state[12];   /* REC / STOP */
    char aps[24];     /* "APs 42  uniq 17" */
    char file[40];    /* session basename shown on the card */
    char gps[20];     /* "GPS 7sats" / "no fix yet" / "no GPS unit" */
    char coords[24];  /* "52.123456 4.123456" */
    char error[32];   /* replaces the position rows when set */
} WlanWardriveViewModel;

View* wlan_wardrive_view_alloc(void);
void wlan_wardrive_view_free(View* view);

void wlan_wardrive_view_update(
    View* view,
    const char* state,
    const char* aps,
    const char* file,
    const char* gps,
    const char* coords,
    const char* error);
