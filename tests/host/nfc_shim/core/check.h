/* Host-build shim for <core/check.h>: the real one pulls the furi core, the
 * host build only needs the check macros, which live in the furi.h shim. */
#pragma once

#include <furi.h>
