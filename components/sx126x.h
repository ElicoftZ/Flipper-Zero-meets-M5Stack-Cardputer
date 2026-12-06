#pragma once

/* Header-only forwarder, same role as components/cc1101.h: furi_hal sees the
 * SX126x driver API without a build dependency on the subghz component that
 * compiles lib/drivers/sx126x.c. */
#include "../../lib/drivers/sx126x.h"
