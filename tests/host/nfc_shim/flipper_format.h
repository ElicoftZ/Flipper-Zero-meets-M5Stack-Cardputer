/* Host-build shim for <flipper_format.h>.
 *
 * nfc_device_base_i.h only needs the two opaque types in its callback
 * signatures. The host test never loads or saves a file, so forward
 * declarations are the whole contract. */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef struct FlipperFormat FlipperFormat;
typedef struct FuriString FuriString;
