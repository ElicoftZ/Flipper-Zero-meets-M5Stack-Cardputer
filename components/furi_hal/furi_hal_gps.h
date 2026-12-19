#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** One snapshot of the GNSS receiver state. `valid` is false until the module
 * has produced coordinates from a checked RMC or a fix-quality GGA sentence. */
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
 * GNSS, no unit is wired to the port, or the UART could not be installed.
 * The receiver is detected inside the call (a bounded wait for a valid
 * checksummed RMC/GGA sentence, retrying the other supported baud once), so a
 * missing unit fails here instead of starting a thread that waits on a silent
 * line; the worker is never started twice. */
bool furi_hal_gps_init(void);

/** Stop the worker and release the UART. Idempotent. */
void furi_hal_gps_deinit(void);

/** True once at least one valid NMEA sentence has been parsed. */
bool furi_hal_gps_is_present(void);

/** Copy the current fix. Returns false when there is no fix yet. */
bool furi_hal_gps_get_fix(FuriHalGpsFix* fix);

/** Why the last bring-up failed, never NULL. Empty while a receiver is
 * running; otherwise a short reason for the screen (for example when no
 * NMEA answered on either the Cap LoRa header pins or the Grove port). */
const char* furi_hal_gps_error(void);

#ifdef __cplusplus
}
#endif
