#pragma once

#include <stdbool.h>

void furi_hal_subghz_set_dangerous_frequency(bool state_i);

/* Force an immediate CC1101 detection pass, ignoring the hot-plug backoff.
 * For explicit user demand (app entry): the backoff exists so an absent module
 * does not tear SPI3 down every 500 ms forever, but it must never be the reason
 * a launch reports "no radio" after one transient probe failure. */
bool furi_hal_subghz_reprobe(void);
