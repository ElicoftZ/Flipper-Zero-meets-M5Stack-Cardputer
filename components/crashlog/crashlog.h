/**
 * @file crashlog.h
 * @brief A crash record that survives the reset.
 *
 * The Cardputer-ADV console (USB-Serial-JTAG) says nothing after a reset, so a
 * panic used to leave no artifact at all: Olivia got "NFC crashes" with no
 * reason, no PC, no app name.
 *
 * This component captures the panic *before* the chip reboots:
 *
 *  - a `esp_panic_handler` hook (linker --wrap, see the component CMakeLists)
 *    copies the exception reason, the faulting address, the exception cause, the
 *    current app/thread name and up to 8 backtrace PCs into a fixed-size record
 *    and writes it, allocation-free, into the `crashlog` data partition;
 *  - `esp_register_shutdown_handler` marks a *graceful* restart, so a panic that
 *    failed to record is still distinguishable from a normal reboot;
 *  - on the next boot `crashlog_boot_check()` mirrors the record to
 *    `/ext/crashlog.txt` on the SD card, appends one summary line to the
 *    furi_hal diag ring (`tools/diag_decode.py`), and shows it on screen.
 *
 * Storage layout (partitions_singleapp_large.csv, 8 MB flash):
 *
 *     factory    0x010000  0x600000
 *     coredump   0x610000  0x010000   IDF's own ELF core dump
 *     crashlog   0x620000  0x001000   this record (data subtype 0x99)
 *
 * The symbolised backtrace comes from `tools/decode_backtrace.py`, which turns
 * the recorded PCs into `function + file:line` with the matching ELF.
 *
 * Record format (packed, little-endian, version 1) - keep in sync with
 * tools/decode_backtrace.py:
 *
 *     u32 magic 'CRSH', u16 version, u16 size, u32 checksum (djb2-ish over
 *     everything from fault_pc on),
 *     u32 fault_pc, u32 excvaddr, u32 exception, u32 core, u32 uptime_ms,
 *     u32 reset_reason, u8 pc_count, u8 has_record, u16 exccause,
 *     u32 elf_sha0 (first 4 hex chars of the ELF SHA256),
 *     char reason[24], char appid[16], char thread[24], u32 pcs[8]
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CRASHLOG_MAGIC   0x48535243u /**< "CRSH" */
#define CRASHLOG_VERSION 1u
#define CRASHLOG_PC_COUNT 8

typedef struct __attribute__((packed)) {
    uint32_t magic; /**< CRASHLOG_MAGIC */
    uint16_t version; /**< CRASHLOG_VERSION */
    uint16_t size; /**< sizeof(CrashLogRecord) */
    uint32_t checksum; /**< over [fault_pc .. end of record] */
    uint32_t fault_pc; /**< PC that faulted (first backtrace entry) */
    uint32_t excvaddr; /**< Xtensa EXCVADDR, 0 if not a fault */
    uint32_t exception; /**< panic_exception_t */
    uint32_t core; /**< core that panicked */
    uint32_t uptime_ms; /**< ms since boot when the panic happened */
    uint32_t reset_reason; /**< esp_reset_reason() read at panic time */
    uint8_t pc_count; /**< valid entries in pcs[] */
    uint8_t has_record; /**< 1 = captured by the panic hook */
    uint16_t exccause; /**< Xtensa EXCCAUSE (28 = load, 29 = store, ...) */
    uint32_t elf_sha0; /**< first 4 hex chars of the app image SHA256, so the
                        *   decoder can tell a record from an older build */
    char reason[24]; /**< IDF's exception string, e.g. "LoadStoreError" */
    char appid[16]; /**< furi appid of the faulting thread, e.g. "nfc" */
    char thread[24]; /**< furi thread name, e.g. "NFC" */
    uint32_t pcs[CRASHLOG_PC_COUNT]; /**< backtrace, pcs[0] == fault_pc */
} CrashLogRecord;

/** Resolve the `crashlog` partition and arm the panic/shutdown hooks.
 *  Call this as early as possible in app_main(); until it runs a panic cannot
 *  be recorded. Safe to call more than once. */
void crashlog_init(void);

/** If the previous boot ended in a panic, mirror the record to the SD card and
 *  the diag ring and show it on screen (OK clears, ESC keeps). Call once the
 *  services (GUI, storage) are up. Returns immediately: the UI runs in its own
 *  short-lived thread. */
void crashlog_boot_check(void);

#ifdef __cplusplus
}
#endif
