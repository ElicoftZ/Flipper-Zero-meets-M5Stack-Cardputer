#pragma once

#include <stddef.h>
#include <stdint.h>

/* Largest frame any builder here emits; callers size their stack buffer to this. */
#define FRAME_MAX_LEN 192

/*
 * All builders return the frame length in bytes, or -1 when the caller's
 * buffer is too small. The buffer is fully written up to the returned length.
 */

/* 802.11 beacon: random locally-administered BSSID, random SSID, DS param = channel. */
int frame_beacon(uint8_t *buf, size_t cap, uint8_t channel, uint32_t seq);

/* Broadcast deauthentication, reason 7 (class 3 frame from nonassociated STA). */
int frame_deauth(uint8_t *buf, size_t cap, uint32_t seq);

/* Broadcast disassociation, reason 8 (STA leaving BSS). */
int frame_disassoc(uint8_t *buf, size_t cap, uint32_t seq);
