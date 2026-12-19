/* MicroPython embed-port configuration for the Python app.
 *
 * The generated sources in this directory come from tools/micropython_embed.sh;
 * this header is the project's configuration and is not overwritten. */

#include <port/mpconfigport_common.h>

/* Minimal core: the language, compiler and GC. Hardware modules are left out
 * because the app only runs plain .py files. */
#define MICROPY_CONFIG_ROM_LEVEL          (MICROPY_CONFIG_ROM_LEVEL_MINIMUM)

#define MICROPY_ENABLE_COMPILER           (1)
#define MICROPY_ENABLE_GC                 (1)
#define MICROPY_ENABLE_SOURCE_LINE        (1)
#define MICROPY_ENABLE_SCHEDULER          (1)
#define MICROPY_PY_GC                     (1)
#define MICROPY_PY_SYS                    (1)
#define MICROPY_PY_MATH                   (1)
#define MICROPY_FLOAT_IMPL                (MICROPY_FLOAT_IMPL_FLOAT)

/* No threads, radios, filesystem, stdin or persistent .mpy loader. */
#define MICROPY_PY_THREAD                 (0)
#define MICROPY_PY_THREAD_GIL             (0)
#define MICROPY_PY_TIME                   (0)
#define MICROPY_PY_OS                     (0)
#define MICROPY_PY_IO                     (0)
#define MICROPY_PY_NETWORK                (0)
#define MICROPY_PY_BLUETOOTH              (0)
#define MICROPY_PY_ESPNOW                 (0)
#define MICROPY_PY_ASYNCIO                (0)
#define MICROPY_PY_JSON                   (0)
#define MICROPY_PY_VFS                    (0)
#define MICROPY_PY_BUILTINS_INPUT         (0)
#define MICROPY_PY_BUILTINS_EXECFILE      (0)
#define MICROPY_PY_BUILTINS_HELP          (0)
#define MICROPY_PERSISTENT_CODE_LOAD      (0)
#define MICROPY_PY_BUILTINS_STR_UNICODE   (1)
