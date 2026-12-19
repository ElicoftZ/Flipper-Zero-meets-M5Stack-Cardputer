#include "python_runtime.h"

#include <furi.h>
#include <storage/storage.h>

#include <esp_heap_caps.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if __has_include("port/micropython_embed.h")
#include "port/micropython_embed.h"
#include "py/compile.h"
#include "py/gc.h"
#include "py/lexer.h"
#include "py/mphal.h"
#include "py/nlr.h"
#include "py/obj.h"
#include "py/runtime.h"
#define PYTHON_HAVE_MICROPYTHON 1
#else
#define PYTHON_HAVE_MICROPYTHON 0
#endif

#define TAG "PythonApp"

struct PythonRuntime {
    FuriThread* thread;
    FuriMutex* lock;

    volatile PythonRunState state;
    volatile bool stop_requested;
    volatile uint32_t heartbeat;

    char path[PYTHON_PATH_MAX];
    char output[PYTHON_OUTPUT_SIZE];
    size_t output_head;
    size_t output_count;
};

static void python_runtime_output_push_locked(PythonRuntime* runtime, char ch) {
    if(runtime->output_count < PYTHON_OUTPUT_SIZE) {
        const size_t slot = (runtime->output_head + runtime->output_count) % PYTHON_OUTPUT_SIZE;
        runtime->output[slot] = ch;
        runtime->output_count++;
    } else {
        runtime->output[runtime->output_head] = ch;
        runtime->output_head = (runtime->output_head + 1) % PYTHON_OUTPUT_SIZE;
    }
}

void python_runtime_output_push(PythonRuntime* runtime, const char* str, size_t len) {
    if(!runtime || !str || len == 0) return;
    furi_mutex_acquire(runtime->lock, FuriWaitForever);
    for(size_t i = 0; i < len; i++) {
        python_runtime_output_push_locked(runtime, str[i]);
    }
    runtime->heartbeat = furi_get_tick();
    furi_mutex_release(runtime->lock);
}

#if PYTHON_HAVE_MICROPYTHON
/* MicroPython's embed port ships a printf-based mphalport.c. We compile that
 * file out (see components/micropython_embed/CMakeLists.txt) and provide the
 * HAL here so every print() lands in the colour console instead of UART0.
 * Only one Python app runs at a time, so one active pointer is enough. */
static PythonRuntime* s_output_runtime = NULL;

mp_uint_t mp_hal_stdout_tx_strn(const char* str, size_t len) {
    if(s_output_runtime) python_runtime_output_push(s_output_runtime, str, len);
    return (mp_uint_t)len;
}

void mp_hal_stdout_tx_strn_cooked(const char* str, size_t len) {
    if(s_output_runtime) python_runtime_output_push(s_output_runtime, str, len);
}

int mp_hal_stdin_rx_chr(void) {
    return 0;
}

uintptr_t mp_hal_stdio_poll(uintptr_t poll_flags) {
    (void)poll_flags;
    return 0;
}

static bool python_exec_source(PythonRuntime* runtime, const char* src) {
    nlr_buf_t nlr;
    if(nlr_push(&nlr) == 0) {
        mp_lexer_t* lex = mp_lexer_new_from_str_len(MP_QSTR__lt_stdin_gt_, src, strlen(src), 0);
        qstr source_name = lex->source_name;
        mp_parse_tree_t parse_tree = mp_parse(lex, MP_PARSE_FILE_INPUT);
        mp_obj_t module_fun = mp_compile(&parse_tree, source_name, true);
        mp_call_function_0(module_fun);
        nlr_pop();
        return true;
    }

    mp_obj_print_exception(&mp_plat_print, (mp_obj_t)nlr.ret_val);
    (void)runtime;
    return false;
}
#endif

static bool python_read_file(const char* path, char** out_src, size_t* out_size, char* err, size_t err_size) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    bool ok = false;
    bool opened = false;
    char* src = NULL;

    do {
        if(!storage_file_open(file, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
            snprintf(err, err_size, "cannot open %s", path);
            break;
        }
        opened = true;

        const uint64_t size = storage_file_size(file);
        if(size == 0 || size > PYTHON_SCRIPT_MAX) {
            snprintf(err, err_size, "script must be 1..%u bytes", (unsigned)PYTHON_SCRIPT_MAX);
            break;
        }

        src = malloc((size_t)size + 1);
        if(!src) {
            snprintf(err, err_size, "no memory for script");
            break;
        }

        size_t total = 0;
        while(total < (size_t)size) {
            size_t want = (size_t)size - total;
            if(want > 0xF000) want = 0xF000;
            const uint16_t got = storage_file_read(file, src + total, (uint16_t)want);
            if(got == 0) break;
            total += got;
        }
        if(total != (size_t)size) {
            snprintf(err, err_size, "short read (%u/%u)", (unsigned)total, (unsigned)size);
            free(src);
            src = NULL;
            break;
        }
        src[total] = '\0';
        *out_src = src;
        *out_size = total;
        ok = true;
    } while(false);

    if(opened) storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    return ok;
}

static int32_t python_worker(void* context) {
    PythonRuntime* runtime = context;
    runtime->heartbeat = furi_get_tick();

#if PYTHON_HAVE_MICROPYTHON
    char error[80] = {0};
    char* src = NULL;
    size_t src_size = 0;

    if(!python_read_file(runtime->path, &src, &src_size, error, sizeof(error))) {
        python_runtime_output_push(runtime, error, strlen(error));
        python_runtime_output_push(runtime, "\n", 1);
        runtime->state = PythonRunError;
        runtime->heartbeat = furi_get_tick();
        return 0;
    }

    void* heap = heap_caps_malloc(PYTHON_HEAP_SIZE, MALLOC_CAP_INTERNAL);
    if(!heap) {
        free(src);
        const char* msg = "not enough internal heap for MicroPython\n";
        python_runtime_output_push(runtime, msg, strlen(msg));
        runtime->state = PythonRunError;
        runtime->heartbeat = furi_get_tick();
        return 0;
    }

    volatile uint32_t stack_marker = 0;
    mp_embed_init(heap, PYTHON_HEAP_SIZE, (void*)&stack_marker);
    s_output_runtime = runtime;

    const bool ok = python_exec_source(runtime, src);

    s_output_runtime = NULL;
    mp_embed_deinit();
    free(src);
    heap_caps_free(heap);

    if(runtime->stop_requested) {
        runtime->state = PythonRunStopped;
    } else {
        runtime->state = ok ? PythonRunDone : PythonRunError;
    }
#else
    const char* msg =
        "MicroPython core not built.\nRun tools/micropython_embed.sh once,\nthen rebuild.\n";
    python_runtime_output_push(runtime, msg, strlen(msg));
    runtime->state = PythonRunError;
#endif

    runtime->heartbeat = furi_get_tick();
    return 0;
}

PythonRuntime* python_runtime_alloc(void) {
    PythonRuntime* runtime = malloc(sizeof(PythonRuntime));
    furi_check(runtime);
    memset(runtime, 0, sizeof(PythonRuntime));
    runtime->lock = furi_mutex_alloc(FuriMutexTypeNormal);
    runtime->state = PythonRunIdle;
    return runtime;
}

void python_runtime_free(PythonRuntime* runtime) {
    if(!runtime) return;
    if(runtime->thread) {
        furi_thread_join(runtime->thread);
        furi_thread_free(runtime->thread);
        runtime->thread = NULL;
    }
    if(runtime->lock) {
        furi_mutex_free(runtime->lock);
        runtime->lock = NULL;
    }
    free(runtime);
}

bool python_runtime_start(PythonRuntime* runtime, const char* path) {
    if(!runtime || !path) return false;
    if(runtime->thread) {
        furi_thread_join(runtime->thread);
        furi_thread_free(runtime->thread);
        runtime->thread = NULL;
    }

    snprintf(runtime->path, sizeof(runtime->path), "%s", path);
    runtime->stop_requested = false;
    runtime->output_head = 0;
    runtime->output_count = 0;
    runtime->heartbeat = furi_get_tick();

    runtime->thread = furi_thread_alloc_ex("PythonWorker", 12 * 1024, python_worker, runtime);
    if(!runtime->thread) {
        runtime->state = PythonRunError;
        return false;
    }

    runtime->state = PythonRunRunning;
    furi_thread_start(runtime->thread);
    return true;
}

void python_runtime_stop(PythonRuntime* runtime) {
    if(!runtime) return;
    runtime->stop_requested = true;
#if PYTHON_HAVE_MICROPYTHON
    if(runtime->state == PythonRunRunning) {
        mp_sched_keyboard_interrupt();
    }
#endif
}

PythonRunState python_runtime_state(const PythonRuntime* runtime) {
    if(!runtime) return PythonRunIdle;
    return runtime->state;
}

uint32_t python_runtime_heartbeat(const PythonRuntime* runtime) {
    if(!runtime) return 0;
    return runtime->heartbeat;
}

size_t python_runtime_output(const PythonRuntime* runtime, char* out, size_t out_size) {
    if(!runtime || !out || out_size == 0) return 0;
    PythonRuntime* rt = (PythonRuntime*)runtime;

    furi_mutex_acquire(rt->lock, FuriWaitForever);
    size_t count = rt->output_count;
    if(count > out_size) count = out_size;
    /* If the caller asked for less than the whole ring, give the newest bytes. */
    const size_t skip = rt->output_count - count;
    for(size_t i = 0; i < count; i++) {
        const size_t slot = (rt->output_head + skip + i) % PYTHON_OUTPUT_SIZE;
        out[i] = rt->output[slot];
    }
    furi_mutex_release(rt->lock);
    return count;
}
