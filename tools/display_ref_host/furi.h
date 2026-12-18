/* Host stub of <furi.h> for the display-reference harness.
 *
 * The harness links components/toolbox/compress.c (the real icon decoder) and
 * nothing else from furi. compress.c uses exactly one furi symbol, furi_check,
 * so the whole framework is replaced by the fail-closed branch of that macro.
 * A failed check aborts instead of continuing with a garbage pointer. */

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define furi_check(expr)     \
    do {                     \
        if(!(expr)) abort(); \
    } while(0)

#define furi_assert(expr) furi_check(expr)
#define furi_crash() abort()
