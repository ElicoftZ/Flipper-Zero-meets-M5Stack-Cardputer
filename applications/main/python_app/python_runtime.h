#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PYTHON_OUTPUT_SIZE 1536
#define PYTHON_PATH_MAX    160
#define PYTHON_SCRIPT_MAX  (16 * 1024)
#define PYTHON_HEAP_SIZE   (48 * 1024)

typedef enum {
    PythonRunIdle = 0,
    PythonRunRunning,
    PythonRunDone,
    PythonRunError,
    PythonRunStopped,
} PythonRunState;

typedef struct PythonRuntime PythonRuntime;

PythonRuntime* python_runtime_alloc(void);
void python_runtime_free(PythonRuntime* runtime);

/* Read and execute one .py file on the worker. Returns false only when the
 * task could not be created; script errors are reported through state and the
 * output ring. */
bool python_runtime_start(PythonRuntime* runtime, const char* path);

/* Ask the running script to stop (keyboard interrupt). */
void python_runtime_stop(PythonRuntime* runtime);

PythonRunState python_runtime_state(const PythonRuntime* runtime);
uint32_t python_runtime_heartbeat(const PythonRuntime* runtime);

/* Copy the newest output bytes in chronological order. Returns how many bytes
 * were copied (at most out_size). Locking is internal. */
size_t python_runtime_output(const PythonRuntime* runtime, char* out, size_t out_size);

/* Push bytes into the output ring; called by the MicroPython stdout hook and
 * by the runtime itself. */
void python_runtime_output_push(PythonRuntime* runtime, const char* str, size_t len);
