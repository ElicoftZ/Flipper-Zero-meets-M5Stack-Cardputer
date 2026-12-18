#include "crashlog.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <furi.h>
#include <esp_log.h>
#include <furi_hal_diag.h>
#include <gui/canvas.h>
#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_holder.h>
#include <storage/storage.h>

#include <esp_app_desc.h>
#include <esp_debug_helpers.h>
#include <esp_partition.h>
#include <esp_rom_sys.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_private/panic_internal.h>

#if defined(__XTENSA__)
#include "xtensa_context.h"
#endif

#define TAG "CrashLog"

/* Partition: see partitions_singleapp_large.csv, entry "crashlog". The subtype
 * is a custom data subtype on purpose: IDF already owns 0x03 (coredump). */
#define CRASHLOG_PART_NAME    "crashlog"
#define CRASHLOG_PART_SUBTYPE ((esp_partition_subtype_t)0x99)

#define CRASHLOG_SECTOR_SIZE  0x1000u
/* A graceful esp_restart() writes this word; the sector erase that precedes a
 * crash record wipes it, so "record present, mark absent" == the last shutdown
 * was a panic. */
#define CRASHLOG_CLEAN_OFFSET 0xF00u
#define CRASHLOG_CLEAN_MARK   0x41454C43u /* "CLEA" */

#define CRASHLOG_TEXT_SIZE 768
#define CRASHLOG_UI_TIMEOUT_MS 30000
#define CRASHLOG_THREAD_STACK  5120
#define CRASHLOG_SD_PATH "/ext/crashlog.txt"

_Static_assert(sizeof(CrashLogRecord) == 140, "record layout must match the decoder");
_Static_assert(sizeof(CrashLogRecord) % 4 == 0, "partition writes are 4-byte aligned");

typedef struct {
    CrashLogRecord rec;
    bool present; /* a valid panic record was found */
    bool clean_shutdown; /* the clean mark was set */
    esp_reset_reason_t reset_reason;
} CrashLogBoot;

static const esp_partition_t* s_part = NULL;
/* Written from the panic handler, read from the boot thread: a plain struct in
 * .bss, no allocation, no locks (a panic cannot wait for anything). */
static CrashLogRecord s_record;
static volatile bool s_recording = false;

static CrashLogBoot s_boot;
static FuriEventFlag* s_ui_flag = NULL;
static volatile bool s_ui_clear = false;
static FuriThread* s_thread = NULL;

/* ------------------------------------------------------------------------- */
/* Record helpers (panic-safe: no allocation, no printf, bounded loops)       */
/* ------------------------------------------------------------------------- */

static uint32_t crashlog_checksum(const CrashLogRecord* rec) {
    const uint8_t* bytes = (const uint8_t*)rec;
    uint32_t hash = 0;
    for(size_t i = offsetof(CrashLogRecord, fault_pc); i < sizeof(*rec); i++) {
        hash = (hash * 31u) + bytes[i];
    }
    return hash;
}

static void crashlog_copy_str(char* dst, size_t dst_size, const char* src) {
    if(dst_size == 0) return;
    size_t i = 0;
    if(src) {
        for(; i + 1 < dst_size && src[i] != '\0'; i++) dst[i] = src[i];
    }
    for(; i < dst_size; i++) dst[i] = '\0';
}

static const char* crashlog_exception_name(uint32_t exception) {
    switch(exception) {
    case PANIC_EXCEPTION_DEBUG:
        return "Debug";
    case PANIC_EXCEPTION_IWDT:
        return "IntWDT";
    case PANIC_EXCEPTION_TWDT:
        return "TaskWDT";
    case PANIC_EXCEPTION_ABORT:
        return "Abort";
    case PANIC_EXCEPTION_FAULT:
        return "Fault";
    default:
        return "Unknown";
    }
}

static const char* crashlog_reset_reason_name(esp_reset_reason_t reason) {
    switch(reason) {
    case ESP_RST_UNKNOWN:
        return "UNKNOWN";
    case ESP_RST_POWERON:
        return "POWERON";
    case ESP_RST_EXT:
        return "EXT";
    case ESP_RST_SW:
        return "SW";
    case ESP_RST_PANIC:
        return "PANIC";
    case ESP_RST_INT_WDT:
        return "INT_WDT";
    case ESP_RST_TASK_WDT:
        return "TASK_WDT";
    case ESP_RST_WDT:
        return "WDT";
    case ESP_RST_DEEPSLEEP:
        return "DEEPSLEEP";
    case ESP_RST_BROWNOUT:
        return "BROWNOUT";
    case ESP_RST_SDIO:
        return "SDIO";
    default:
        return "?";
    }
}

static bool crashlog_reset_reason_is_crash(esp_reset_reason_t reason) {
    return reason == ESP_RST_PANIC || reason == ESP_RST_TASK_WDT ||
           reason == ESP_RST_INT_WDT || reason == ESP_RST_WDT;
}

/* ------------------------------------------------------------------------- */
/* Storage                                                                   */
/* ------------------------------------------------------------------------- */

static bool crashlog_partition_read(void* dst, size_t offset, size_t size) {
    if(!s_part || offset + size > s_part->size) return false;
    return esp_partition_read(s_part, offset, dst, size) == ESP_OK;
}

static bool crashlog_partition_write_sector(const void* src, size_t size) {
    if(!s_part || s_part->size < CRASHLOG_SECTOR_SIZE || size > CRASHLOG_SECTOR_SIZE) {
        return false;
    }
    if(esp_partition_erase_range(s_part, 0, CRASHLOG_SECTOR_SIZE) != ESP_OK) return false;
    return esp_partition_write(s_part, 0, src, size) == ESP_OK;
}

/* Runs in the panic path, right before IDF writes its own core dump. */
static void crashlog_store(const CrashLogRecord* rec) {
    s_record = *rec;
    s_record.checksum = crashlog_checksum(&s_record);
    crashlog_partition_write_sector(&s_record, sizeof(s_record));
}

static void crashlog_erase(void) {
    if(!s_part || s_part->size < CRASHLOG_SECTOR_SIZE) return;
    esp_partition_erase_range(s_part, 0, CRASHLOG_SECTOR_SIZE);
    memset(&s_record, 0, sizeof(s_record));
}

static void crashlog_write_clean_mark(void) {
    if(!s_part || s_part->size < CRASHLOG_SECTOR_SIZE) return;
    uint32_t mark = CRASHLOG_CLEAN_MARK;
    esp_partition_write(s_part, CRASHLOG_CLEAN_OFFSET, &mark, sizeof(mark));
}

/* Graceful restart only: a panic goes through esp_restart_noos() and never
 * runs shutdown handlers (esp_system/panic_handler.c:panic_restart()). */
static void crashlog_shutdown_handler(void) {
    crashlog_write_clean_mark();
}

static bool crashlog_record_valid(const CrashLogRecord* rec) {
    return rec->magic == CRASHLOG_MAGIC && rec->version == CRASHLOG_VERSION &&
           rec->size == sizeof(CrashLogRecord) && rec->checksum == crashlog_checksum(rec);
}

/* ------------------------------------------------------------------------- */
/* Panic capture                                                             */
/* ------------------------------------------------------------------------- */

static void crashlog_capture(panic_info_t* info) {
    if(!s_part || s_recording || !info) return;
    s_recording = true;

    CrashLogRecord rec;
    memset(&rec, 0, sizeof(rec));
    rec.magic = CRASHLOG_MAGIC;
    rec.version = CRASHLOG_VERSION;
    rec.size = sizeof(rec);
    rec.has_record = 1;
    rec.exception = (uint32_t)info->exception;
    rec.core = (uint32_t)info->core;
    rec.uptime_ms = (uint32_t)(esp_timer_get_time() / 1000);
    rec.reset_reason = (uint32_t)esp_reset_reason();

    const char* reason = info->reason;
    if(!reason) reason = g_panic_abort_details;
    crashlog_copy_str(rec.reason, sizeof(rec.reason), reason ? reason : "panic");

    /* The faulting thread tells us which app was running: the loader names app
     * threads after the application and tags them with the appid. Both helpers
     * are TLS/TCB lookups, no allocation, and are IRQ-safe. */
    FuriThreadId thread_id = furi_thread_get_current_id();
    crashlog_copy_str(rec.appid, sizeof(rec.appid), furi_thread_get_appid(thread_id));
    crashlog_copy_str(rec.thread, sizeof(rec.thread), furi_thread_get_name(thread_id));

    /* Which build produced this record: the first 4 hex digits of the image
     * SHA256. Flashing an app does not erase the partition, so without this a
     * stale record would be symbolised against the new ELF. */
    char elf_sha[8] = {0};
    if(esp_app_get_elf_sha256(elf_sha, sizeof(elf_sha)) >= 4) {
        memcpy(&rec.elf_sha0, elf_sha, sizeof(rec.elf_sha0));
    }

    rec.fault_pc = (uint32_t)info->addr;

#if defined(__XTENSA__)
    const XtExcFrame* frame = (const XtExcFrame*)info->frame;
    if(frame) {
        rec.exccause = (uint16_t)frame->exccause;
        rec.excvaddr = (uint32_t)frame->excvaddr;
        rec.fault_pc = (uint32_t)frame->pc;

        esp_backtrace_frame_t bt = {
            .pc = (uint32_t)frame->pc,
            .sp = (uint32_t)frame->a1,
            .next_pc = (uint32_t)frame->a0,
            .exc_frame = frame,
        };
        for(uint8_t i = 0; i < CRASHLOG_PC_COUNT; i++) {
            if(bt.pc == 0) break;
            rec.pcs[rec.pc_count++] = bt.pc;
            if(!esp_backtrace_get_next_frame(&bt)) break;
        }
    }
#endif

    if(rec.pc_count == 0 && rec.fault_pc) {
        rec.pcs[rec.pc_count++] = rec.fault_pc;
    }

    crashlog_store(&rec);

    /* The USB console usually dies with the reset, but while the panic is still
     * in progress this line reaches it. ROM output: no locks, no allocation. */
    esp_rom_printf(
        "\r\n[CRASHLOG] %s/%s pc=0x%08x -> '%s' partition\r\n",
        rec.appid[0] ? rec.appid : "?",
        rec.thread[0] ? rec.thread : "?",
        (unsigned int)rec.fault_pc,
        CRASHLOG_PART_NAME);

    s_recording = false;
}

/* Linker --wrap=esp_panic_handler (see CMakeLists.txt): record first, then let
 * IDF print the registers and write the core dump. */
void __real_esp_panic_handler(panic_info_t* info);
void __wrap_esp_panic_handler(panic_info_t* info);

void __wrap_esp_panic_handler(panic_info_t* info) {
    crashlog_capture(info);
    __real_esp_panic_handler(info);
}

/* ------------------------------------------------------------------------- */
/* Text form of the record (log, SD card, decode tool)                       */
/* ------------------------------------------------------------------------- */

static size_t crashlog_append(char* buf, size_t size, size_t off, const char* fmt, ...) {
    if(off >= size) return size;
    va_list args;
    va_start(args, fmt);
    int written = vsnprintf(buf + off, size - off, fmt, args);
    va_end(args);
    if(written < 0) return off;
    size_t next = off + (size_t)written;
    return next >= size ? size - 1 : next;
}

static void crashlog_format_text(char* buf, size_t size, const CrashLogBoot* boot) {
    size_t off = 0;
    off = crashlog_append(buf, size, off, "crashlog v%d\n", CRASHLOG_VERSION);
    off = crashlog_append(
        buf, size, off, "reset=%s\n", crashlog_reset_reason_name(boot->reset_reason));
    off = crashlog_append(buf, size, off, "clean_shutdown=%d\n", boot->clean_shutdown ? 1 : 0);

    if(!boot->present) {
        off = crashlog_append(buf, size, off, "record=none\n");
        return;
    }

    const CrashLogRecord* rec = &boot->rec;
    /* The 4 bytes are ASCII hex digits of the image SHA256 (see crashlog_capture). */
    char elf_sha[5] = {0};
    memcpy(elf_sha, &rec->elf_sha0, sizeof(rec->elf_sha0));
    off = crashlog_append(buf, size, off, "elf_sha=%.4s\n", elf_sha);
    off = crashlog_append(buf, size, off, "reason=%s\n", rec->reason);
    off = crashlog_append(
        buf, size, off, "exception=%s\n", crashlog_exception_name(rec->exception));
    off = crashlog_append(buf, size, off, "exccause=%u\n", (unsigned)rec->exccause);
    off = crashlog_append(buf, size, off, "core=%u\n", (unsigned)rec->core);
    off = crashlog_append(buf, size, off, "appid=%s\n", rec->appid[0] ? rec->appid : "?");
    off = crashlog_append(buf, size, off, "thread=%s\n", rec->thread[0] ? rec->thread : "?");
    off = crashlog_append(buf, size, off, "uptime_ms=%lu\n", (unsigned long)rec->uptime_ms);
    off = crashlog_append(
        buf,
        size,
        off,
        "reset_at_crash=%s\n",
        crashlog_reset_reason_name((esp_reset_reason_t)rec->reset_reason));
    off = crashlog_append(buf, size, off, "fault=0x%08lx\n", (unsigned long)rec->fault_pc);
    off = crashlog_append(buf, size, off, "excvaddr=0x%08lx\n", (unsigned long)rec->excvaddr);
    off = crashlog_append(buf, size, off, "pc_count=%u\n", (unsigned)rec->pc_count);
    for(uint8_t i = 0; i < rec->pc_count && i < CRASHLOG_PC_COUNT; i++) {
        off = crashlog_append(
            buf, size, off, "pc%u=0x%08lx\n", (unsigned)i, (unsigned long)rec->pcs[i]);
    }
}

static void crashlog_write_sd(const char* text) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, CRASHLOG_SD_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        storage_file_write(file, text, strlen(text));
        FURI_LOG_I(TAG, "record mirrored to " CRASHLOG_SD_PATH);
    } else {
        /* No card is a normal state, not a failure of the capture. */
        FURI_LOG_W(TAG, "cannot write " CRASHLOG_SD_PATH " (card absent?)");
    }
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
}

static void crashlog_log_summary(const CrashLogBoot* boot) {
    if(!boot->present) {
        FURI_LOG_W(
            TAG,
            "last boot ended in %s but no record was stored (panic before "
            "crashlog_init?)",
            crashlog_reset_reason_name(boot->reset_reason));
        fw_diag_log(
            "CRASH lost rst=%s", crashlog_reset_reason_name(boot->reset_reason));
        return;
    }

    const CrashLogRecord* rec = &boot->rec;
    FURI_LOG_W(
        TAG,
        "PANIC '%s' (%s) app=%s thread=%s pc=0x%08lx cause=%u uptime=%lums",
        rec->reason,
        crashlog_exception_name(rec->exception),
        rec->appid[0] ? rec->appid : "?",
        rec->thread[0] ? rec->thread : "?",
        (unsigned long)rec->fault_pc,
        (unsigned)rec->exccause,
        (unsigned long)rec->uptime_ms);
    for(uint8_t i = 0; i < rec->pc_count && i < CRASHLOG_PC_COUNT; i++) {
        FURI_LOG_W(TAG, "  pc%u=0x%08lx", (unsigned)i, (unsigned long)rec->pcs[i]);
    }

    /* The diag ring is 64-byte records, so it gets one summary line; the full
     * PC list lives in the crashlog partition and on the SD card. */
    fw_diag_log(
        "CRASH %s app=%s pc=%08lx",
        rec->reason,
        rec->appid[0] ? rec->appid : "?",
        (unsigned long)rec->fault_pc);
}

/* ------------------------------------------------------------------------- */
/* Boot screen                                                               */
/* ------------------------------------------------------------------------- */

static void crashlog_view_draw(Canvas* canvas, void* context) {
    UNUSED(context);
    const CrashLogBoot* boot = &s_boot;
    char line[48];

    canvas_set_color(canvas, ColorWhite);
    canvas_draw_box(canvas, 2, 2, canvas_width(canvas) - 4, canvas_height(canvas) - 4);
    canvas_set_color(canvas, ColorBlack);
    canvas_draw_rframe(canvas, 1, 1, canvas_width(canvas) - 2, canvas_height(canvas) - 2, 3);

    canvas_set_font(canvas, FontSecondary);
    if(boot->present) {
        /* Precision: the record's char arrays are bounded but not guaranteed to
         * be terminated as far as the compiler can see. */
        snprintf(line, sizeof(line), "CRASH %.23s", boot->rec.reason);
    } else {
        snprintf(
            line,
            sizeof(line),
            "CRASH %.10s (lost)",
            crashlog_reset_reason_name(boot->reset_reason));
    }
    canvas_draw_str_aligned(canvas, 64, 4, AlignCenter, AlignTop, line);

    canvas_set_font(canvas, FontBatteryPercent);
    if(boot->present) {
        snprintf(
            line,
            sizeof(line),
            "%.15s|%.23s c%u",
            boot->rec.appid[0] ? boot->rec.appid : "?",
            boot->rec.thread[0] ? boot->rec.thread : "?",
            (unsigned)boot->rec.exccause);
    } else {
        snprintf(
            line,
            sizeof(line),
            "reset %.10s",
            crashlog_reset_reason_name(boot->reset_reason));
    }
    canvas_draw_str_aligned(canvas, 64, 15, AlignCenter, AlignTop, line);

    /* Up to 8 PCs, two columns of four, 5x7 font: the same list that
     * tools/decode_backtrace.py symbolises. */
    if(boot->present) {
        for(uint8_t i = 0; i < boot->rec.pc_count && i < CRASHLOG_PC_COUNT; i++) {
            uint8_t column = (uint8_t)(i / 4);
            uint8_t row = (uint8_t)(i % 4);
            snprintf(
                line, sizeof(line), "%u %08lx", (unsigned)i, (unsigned long)boot->rec.pcs[i]);
            canvas_draw_str(canvas, 4 + column * 62, 26 + row * 8, line);
        }
    }

    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 56, AlignCenter, AlignTop, "OK clear  ESC keep");
}

static bool crashlog_view_input(InputEvent* event, void* context) {
    UNUSED(context);
    if(!event) return false;
    if(event->type != InputTypeShort && event->type != InputTypeLong) return false;

    s_ui_clear = (event->key == InputKeyOk);
    if(s_ui_flag) furi_event_flag_set(s_ui_flag, 1);
    return true;
}

static void crashlog_show_ui(void) {
    s_ui_flag = furi_event_flag_alloc();
    if(!s_ui_flag) return;

    Gui* gui = furi_record_open(RECORD_GUI);
    ViewHolder* holder = view_holder_alloc();
    view_holder_attach_to_gui(holder, gui);

    View* view = view_alloc();
    view_set_draw_callback(view, crashlog_view_draw);
    view_set_input_callback(view, crashlog_view_input);
    view_holder_set_view(holder, view);

    furi_event_flag_wait(s_ui_flag, 1, FuriFlagWaitAny, CRASHLOG_UI_TIMEOUT_MS);

    view_holder_set_view(holder, NULL);
    view_free(view);
    view_holder_free(holder);
    furi_record_close(RECORD_GUI);
    furi_event_flag_free(s_ui_flag);
    s_ui_flag = NULL;
}

static int32_t crashlog_boot_thread(void* context) {
    UNUSED(context);

    s_boot.reset_reason = esp_reset_reason();
    s_boot.present = crashlog_partition_read(&s_boot.rec, 0, sizeof(s_boot.rec)) &&
                     crashlog_record_valid(&s_boot.rec);

    uint32_t mark = 0;
    s_boot.clean_shutdown =
        crashlog_partition_read(&mark, CRASHLOG_CLEAN_OFFSET, sizeof(mark)) &&
        mark == CRASHLOG_CLEAN_MARK;

    bool crashed = s_boot.present || crashlog_reset_reason_is_crash(s_boot.reset_reason);
    if(!crashed) {
        FURI_LOG_I(
            TAG,
            "no crash record (reset=%s, clean_shutdown=%d)",
            crashlog_reset_reason_name(s_boot.reset_reason),
            s_boot.clean_shutdown ? 1 : 0);
        return 0;
    }

    crashlog_log_summary(&s_boot);

    char text[CRASHLOG_TEXT_SIZE];
    crashlog_format_text(text, sizeof(text), &s_boot);
    crashlog_write_sd(text);

    crashlog_show_ui();

    if(s_ui_clear && s_boot.present) {
        crashlog_erase();
        FURI_LOG_I(TAG, "record cleared by user");
    }
    return 0;
}

static void crashlog_thread_state_callback(
    FuriThread* thread,
    FuriThreadState state,
    void* context) {
    UNUSED(context);
    if(state != FuriThreadStateStopped) return;
    if(s_thread != thread) return;
    furi_thread_free(thread);
    s_thread = NULL;
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

void crashlog_init(void) {
    if(s_part) return;

    s_part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, CRASHLOG_PART_SUBTYPE, CRASHLOG_PART_NAME);
    if(!s_part) {
        ESP_LOGE(
            TAG,
            "partition '%s' (data/0x%02x) not in the partition table: crash records "
            "disabled",
            CRASHLOG_PART_NAME,
            (unsigned)CRASHLOG_PART_SUBTYPE);
        return;
    }

    esp_register_shutdown_handler(crashlog_shutdown_handler);
    ESP_LOGI(
        TAG,
        "armed: '%s' @ 0x%08lx (%lu KiB), panics write a record before the reset",
        s_part->label,
        (unsigned long)s_part->address,
        (unsigned long)(s_part->size / 1024));
}

void crashlog_boot_check(void) {
    if(!s_part) return;
    if(s_thread) return;

    s_thread = furi_thread_alloc_ex("CrashLog", CRASHLOG_THREAD_STACK, crashlog_boot_thread, NULL);
    if(!s_thread) {
        FURI_LOG_E(TAG, "cannot allocate the boot thread");
        return;
    }
    furi_thread_set_state_callback(s_thread, crashlog_thread_state_callback);
    furi_thread_start(s_thread);
}
