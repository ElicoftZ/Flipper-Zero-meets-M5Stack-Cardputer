/* Host-build shim for <furi.h>.
 *
 * The NFC protocol translation units under test only need furi's check and
 * logging macros plus the C runtime headers. Nothing here emulates furi; it
 * exists so the *real* protocol source can be compiled and run on the build
 * machine, against a scripted card, without FreeRTOS or the ESP-IDF. */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

void host_furi_check_failed(const char* expr, const char* file, int line);
void host_furi_log(char level, const char* tag, const char* fmt, ...);

#define furi_check(expr) ((expr) ? (void)0 : host_furi_check_failed(#expr, __FILE__, __LINE__))
#define furi_assert(expr) furi_check(expr)
#define furi_crash(msg) (host_furi_check_failed((msg), __FILE__, __LINE__))

#define FURI_LOG_T(tag, ...) host_furi_log('T', (tag), __VA_ARGS__)
#define FURI_LOG_D(tag, ...) host_furi_log('D', (tag), __VA_ARGS__)
#define FURI_LOG_I(tag, ...) host_furi_log('I', (tag), __VA_ARGS__)
#define FURI_LOG_W(tag, ...) host_furi_log('W', (tag), __VA_ARGS__)
#define FURI_LOG_E(tag, ...) host_furi_log('E', (tag), __VA_ARGS__)

#ifndef UNUSED
#define UNUSED(x) ((void)(x))
#endif

#ifndef COUNT_OF
#define COUNT_OF(x) (sizeof(x) / sizeof((x)[0]))
#endif

#ifndef FURI_BIT
#define FURI_BIT(x, n) (((x) >> (n)) & 0x01U)
#endif

#ifndef MIN
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#endif

#ifndef MAX
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#endif
