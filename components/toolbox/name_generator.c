#include "name_generator.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <ctype.h>
#include <time.h>
#include <furi.h>
#include <furi_hal_random.h>

/* Fixed list of exactly 100 names, used for suggested file names.
 *
 * Previously this was a random adjective/noun generator (21 left x 21 right =
 * 441 combinations) which produced names like "super_maslina" or "kurwa_bobr".
 * The list is now fixed and finite, and the pick advances deterministically so
 * repeated saves get different names without any randomness. */

const char* const name_generator_names[] = {
    "Aurora",    "Badger",   "Basalt",    "Beacon",   "Birch",     "Bison",
    "Blizzard",  "Bramble",  "Breeze",    "Canyon",   "Cedar",     "Cinder",
    "Cobalt",    "Comet",    "Copper",    "Coral",    "Cosmos",    "Cotton",
    "Crane",     "Crimson",  "Crystal",   "Cyclone",  "Delta",     "Dew",
    "Dune",      "Eagle",    "Echo",      "Ember",    "Falcon",    "Fern",
    "Fjord",     "Flint",    "Fossil",    "Fox",      "Frost",     "Galaxy",
    "Garnet",    "Geyser",   "Glacier",   "Granite",  "Grove",     "Harbor",
    "Hazel",     "Heron",    "Hollow",    "Indigo",   "Iris",      "Ivory",
    "Jade",      "Jasper",   "Juniper",   "Kestrel",  "Lagoon",    "Lantern",
    "Larch",     "Lava",     "Lily",      "Lunar",    "Lynx",      "Maple",
    "Marlin",    "Meadow",   "Mesa",      "Meteor",   "Mistral",   "Monsoon",
    "Moss",      "Nectar",   "Nimbus",    "North",    "Nova",      "Oak",
    "Obsidian",  "Onyx",     "Opal",      "Orchid",   "Otter",     "Pebble",
    "Pine",      "Plasma",   "Polaris",   "Prairie",  "Quartz",    "Quill",
    "Raven",     "Reef",     "Ridge",     "River",    "Saffron",   "Sage",
    "Sapphire",  "Sierra",   "Slate",     "Solstice", "Sparrow",   "Summit",
    "Thunder",   "Tundra",   "Velvet",    "Willow",
};

_Static_assert(
    COUNT_OF(name_generator_names) == 100,
    "name list must hold exactly 100 entries");

/* Name chosen in Momentum settings. Empty means "use the fixed list above".
 * Copied rather than referenced: the caller's buffer can outlive the setting
 * screen, and a dangling pointer here would corrupt every later file name. */
static char name_override[32];
static uint8_t name_next;
static bool name_next_seeded;

void name_generator_set_name(const char* name) {
    if(name && name[0] != '\0') {
        strncpy(name_override, name, sizeof(name_override) - 1);
        name_override[sizeof(name_override) - 1] = '\0';
    } else {
        name_override[0] = '\0';
    }
}

const char* name_generator_get_name(void) {
    return name_override[0] != '\0' ? name_override : NULL;
}

const char* const* name_generator_get_names(size_t* count) {
    if(count) *count = COUNT_OF(name_generator_names);
    return name_generator_names;
}

static const char* name_generator_pick(void) {
    if(name_override[0] != '\0') {
        return name_override;
    }
    /* Start at a random offset once per boot. Without this the first capture of
     * every session is always "Aurora" and collides with the previous session's
     * file, because name_next is not persisted. The advance stays deterministic
     * within a session. */
    if(!name_next_seeded) {
        name_next_seeded = true;
        name_next = (uint8_t)(furi_hal_random_get() % COUNT_OF(name_generator_names));
    }
    const char* picked = name_generator_names[name_next % COUNT_OF(name_generator_names)];
    name_next++;
    return picked;
}

void name_generator_make_auto_datetime(
    char* name,
    size_t max_name_size,
    const char* prefix,
    DateTime* custom_time) {
    /* ESP32 port: no FuriHalRtcFlagDetailedFilename flag available,
       default to the fixed-name generator */
    UNUSED(custom_time);
    name_generator_make_random_prefixed(name, max_name_size, prefix);
}

void name_generator_make_auto(char* name, size_t max_name_size, const char* prefix) {
    name_generator_make_auto_datetime(name, max_name_size, prefix, NULL);
}

void name_generator_make_auto_basic(char* name, size_t max_name_size, const char* prefix) {
    /* ESP32 port: no FuriHalRtcFlagDetailedFilename flag available,
       default to the fixed-name generator */
    name_generator_make_random(name, max_name_size);
    UNUSED(prefix);
}

void name_generator_make_random_prefixed(char* name, size_t max_name_size, const char* prefix) {
    furi_check(name);
    furi_check(max_name_size);

    snprintf(
        name,
        max_name_size,
        "%s%s%s",
        prefix ? prefix : "",
        prefix ? "_" : "",
        name_generator_pick());

    // Set first symbol to upper case
    if(islower((int)name[0])) name[0] = name[0] - 0x20;
}

void name_generator_make_random(char* name, size_t max_name_size) {
    name_generator_make_random_prefixed(name, max_name_size, NULL);
}

void name_generator_make_detailed_datetime(
    char* name,
    size_t max_name_size,
    const char* prefix,
    DateTime* custom_time) {
    furi_check(name);
    furi_check(max_name_size);

    DateTime dateTime;
    if(custom_time) {
        dateTime = *custom_time;
    } else {
        /* ESP32 port: use standard C time instead of furi_hal_rtc_get_datetime */
        time_t now;
        time(&now);
        struct tm* tm_info = localtime(&now);
        dateTime.year = tm_info->tm_year + 1900;
        dateTime.month = tm_info->tm_mon + 1;
        dateTime.day = tm_info->tm_mday;
        dateTime.hour = tm_info->tm_hour;
        dateTime.minute = tm_info->tm_min;
        dateTime.second = tm_info->tm_sec;
    }

    snprintf(
        name,
        max_name_size,
        "%s-%.4d_%.2d_%.2d-%.2d_%.2d_%.2d",
        prefix ? prefix : "S",
        dateTime.year,
        dateTime.month,
        dateTime.day,
        dateTime.hour,
        dateTime.minute,
        dateTime.second);

    // Set first symbol to upper case
    if(islower((int)name[0])) name[0] = name[0] - 0x20;
}

void name_generator_make_detailed(char* name, size_t max_name_size, const char* prefix) {
    name_generator_make_detailed_datetime(name, max_name_size, prefix, NULL);
}
