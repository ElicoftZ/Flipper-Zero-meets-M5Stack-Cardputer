#pragma once

/* TEMPORARY bring-up diagnostic. The USB-Serial-JTAG console shares its PHY with
 * TinyUSB on this board, so launch/gate events are appended to an unused flash
 * page and read back over the ROM port with esptool. Remove before shipping. */

#include <stdarg.h>
#include <stdint.h>

void fw_diag_log(const char* fmt, ...);

/* Count already-recorded entries whose text starts with prefix (survives
 * reboots), so a boot-time self test can tell which step to run next. */
int fw_diag_count_prefix(const char* prefix);

/* Small control word kept in its own flash page, used to sequence a multi-boot
 * self test without any user interaction. */
uint32_t fw_diag_ctrl_get(void);
void fw_diag_ctrl_set(uint32_t value);
