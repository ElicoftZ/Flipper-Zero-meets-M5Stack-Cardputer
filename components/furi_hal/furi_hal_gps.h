#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** One snapshot of the GNSS receiver state. `valid` is false until the module
 * has produced a fix with a checked RMC sentence. */
typedef struct {
    bool valid;
    double latitude; /* decimal degrees, south negative */
    double longitude; /* decimal degrees, west negative */
    float altitude_m;
    float speed_kph;
    float course_deg; /* true course, 0 = north */
    uint8_t satellites;
    float hdop;
    uint32_t utc_epoch; /* Unix UTC seconds from the last RMC */
} FuriHalGpsFix;

/** Start the receiver worker. Idempotent. Returns false when the board has no
 * GNSS or the UART could not be installed; the worker is never started twice. */
bool furi_hal_gps_init(void);

/** Stop the worker and release the UART. Idempotent. */
void furi_hal_gps_deinit(void);

/** True once at least one valid NMEA sentence has been parsed. */
bool furi_hal_gps_is_present(void);

/** Copy the current fix. Returns false when there is no fix yet. */
bool furi_hal_gps_get_fix(FuriHalGpsFix* fix);

#ifdef __cplusplus
}
#endif
