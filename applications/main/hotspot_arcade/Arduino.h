// Arduino.h shim for the vendored Hotspot Arcade engine on the Cardputer-ADV
// firmware. The engine (ha_games.h) and its JSON/proto helpers include
// <Arduino.h>; on this firmware there is no Arduino core, so this header
// supplies exactly what they use:
//   - String            -> ha_string.h (minimal, engine-scoped replacement)
//   - millis()          -> esp_timer, 1 ms resolution
//   - random(max)       -> arduino-style, from esp_random()
//   - ps_malloc()       -> the engine's "prefer PSRAM" allocator; this board has
//                          no PSRAM, so it is plain internal-heap malloc
//   - esp_random()      -> IDF native (the engine calls it directly)
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>
#include <math.h>

#include <esp_timer.h>
#include <esp_random.h>

#include "ha_string.h"

// Host-side RAM sizing for the no-PSRAM Cardputer build (the engine supports
// exactly these two knobs; see the comments in ha_games.h). 6 topics/packs per
// game and 96 stroke segments per Frankendraw panel keep the engine well inside
// the heap this firmware can spare next to the WiFi stack.
#define TRIVIA_MAX_TOPICS 6
#define FD_PANEL_STROKES 96

inline uint32_t millis() {
    return (uint32_t)(esp_timer_get_time() / 1000LL);
}

void* ps_malloc(size_t size);

// Arduino's random(max): uniform-ish over [0, max). Single-argument form only --
// that is the only shape the engine uses (verified across ha_games.h).
inline long random(long max) {
    if(max <= 0) return 0;
    return (long)(esp_random() % (uint32_t)max);
}
