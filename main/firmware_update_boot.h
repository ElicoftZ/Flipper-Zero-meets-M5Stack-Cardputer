#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/** Arm the updater as the next boot target while an installed update waits
 * for the desktop to come up. Call first thing in app_main(), before
 * anything else can panic, so a failed boot lands in the updater. */
void firmware_update_boot_arm(void);

/** Show the Dolphin "Update complete" popup when the updater has just
 * rewritten the factory firmware, and confirm a pending update once the
 * desktop is up. Call once the GUI and storage services are up; the UI runs
 * in its own short-lived thread and returns immediately. */
void firmware_update_boot_check(void);

#ifdef __cplusplus
}
#endif
