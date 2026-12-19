#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/** Show the Firmware Update file picker. */
int32_t firmware_update_app(void* p);

/** Boot-time release check (background): reads the release metadata when
 * `Check on boot` is on and marks the Firmware Update row when a newer
 * version exists. Nothing is downloaded or installed. */
void firmware_update_boot_probe(void);

#ifdef __cplusplus
}
#endif
