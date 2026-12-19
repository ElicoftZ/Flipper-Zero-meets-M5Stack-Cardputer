#pragma once
/* Minimal host shim for compiling the real furi_hal_gps.c parser/probe on a
 * PC. No ESP-IDF, FreeRTOS, or hardware. All stubs live in this header; the
 * per-header files under gps_shim\ just include it. */
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <furi_hal_m5unit.h>

/* The GPS HAL reports its receiver into the unit registry for diagnostics;
 * the host test does not run the registry, so the call is a no-op here. */
#define furi_hal_m5unit_report(unit, present) ((void)(unit), (void)(present))

/* ---- board stub ---- */
#define BOARD_HAS_GPS 1
#define BOARD_HAS_GPS_GROVE 1
#define BOARD_PIN_GPS_RX 15
#define BOARD_PIN_GPS_TX 13
#define BOARD_PIN_GPS_BAUD 115200
#define BOARD_PIN_GPS_GROVE_RX 2
#define BOARD_PIN_GPS_GROVE_TX 1
#define BOARD_PIN_GPS_GROVE_BAUD 9600
#define BOARD_PIN_GPS_UART 1

/* ---- logging ---- */
static char gps_shim_log_buf[4096];
static size_t gps_shim_log_used = 0;

static void gps_shim_log(const char* tag, const char* fmt, ...) {
    const size_t room = sizeof(gps_shim_log_buf) - gps_shim_log_used;
    if(room == 0) return;
    int n = snprintf(gps_shim_log_buf + gps_shim_log_used, room, "[%s] ", tag ? tag : "?");
    if(n > 0) gps_shim_log_used += (size_t)n < room ? (size_t)n : room - 1;
    if(gps_shim_log_used >= sizeof(gps_shim_log_buf) - 1) return;
    va_list ap;
    va_start(ap, fmt);
    n = vsnprintf(
        gps_shim_log_buf + gps_shim_log_used,
        sizeof(gps_shim_log_buf) - gps_shim_log_used,
        fmt,
        ap);
    va_end(ap);
    if(n > 0) gps_shim_log_used += (size_t)n < sizeof(gps_shim_log_buf) - gps_shim_log_used
                                       ? (size_t)n
                                       : sizeof(gps_shim_log_buf) - gps_shim_log_used - 1;
    if(gps_shim_log_used < sizeof(gps_shim_log_buf) - 1) {
        gps_shim_log_buf[gps_shim_log_used++] = '\n';
        gps_shim_log_buf[gps_shim_log_used] = 0;
    }
}

#define ESP_LOGI(tag, ...) gps_shim_log(tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) gps_shim_log(tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) gps_shim_log(tag, __VA_ARGS__)

/* ---- ticks ---- */
typedef uint32_t TickType_t;
static uint32_t gps_shim_ticks = 0;
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))

static uint32_t furi_get_tick(void) {
    return gps_shim_ticks;
}

static uint32_t furi_ms_to_ticks(uint32_t ms) {
    return ms;
}

/* ---- UART (two baud-tagged input streams) ---- */
typedef int uart_port_t;
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define UART_PIN_NO_CHANGE (-1)
#define UART_DATA_8_BITS 0
#define UART_PARITY_DISABLE 0
#define UART_STOP_BITS_1 0
#define UART_HW_FLOWCTRL_DISABLE 0
#define UART_SCLK_DEFAULT 0

typedef struct {
    int baud_rate;
    int data_bits;
    int parity;
    int stop_bits;
    int flow_ctrl;
    int source_clk;
} uart_config_t;

typedef struct {
    const char* data;
    size_t len;
    size_t pos;
    uint32_t baud;
    int rx;
    int tx;
    bool used;
} GpsShimStream;

static GpsShimStream gps_shim_streams[3];
static uint32_t gps_shim_baud = 0;
static int gps_shim_rx = UART_PIN_NO_CHANGE;
static int gps_shim_tx = UART_PIN_NO_CHANGE;

/* Wildcard stream: answers on any pin pair at that baud (what the original
 * baud-only tests set). */
static void gps_shim_set_stream(uint32_t baud, const char* data) {
    for(size_t i = 0; i < 3; i++) {
        if(!gps_shim_streams[i].used || gps_shim_streams[i].baud == baud) {
            gps_shim_streams[i].used = true;
            gps_shim_streams[i].baud = baud;
            gps_shim_streams[i].rx = UART_PIN_NO_CHANGE;
            gps_shim_streams[i].tx = UART_PIN_NO_CHANGE;
            gps_shim_streams[i].data = data;
            gps_shim_streams[i].len = data ? strlen(data) : 0;
            gps_shim_streams[i].pos = 0;
            return;
        }
    }
}

/* Pin-specific stream: only the receiver wired to rx/tx answers. */
static void gps_shim_set_stream_on(uint32_t baud, int rx, int tx, const char* data) {
    for(size_t i = 0; i < 3; i++) {
        if(!gps_shim_streams[i].used ||
           (gps_shim_streams[i].baud == baud && gps_shim_streams[i].rx == rx &&
            gps_shim_streams[i].tx == tx)) {
            gps_shim_streams[i].used = true;
            gps_shim_streams[i].baud = baud;
            gps_shim_streams[i].rx = rx;
            gps_shim_streams[i].tx = tx;
            gps_shim_streams[i].data = data;
            gps_shim_streams[i].len = data ? strlen(data) : 0;
            gps_shim_streams[i].pos = 0;
            return;
        }
    }
}

static bool gps_shim_stream_matches(const GpsShimStream* s) {
    if(!s->used || s->baud != gps_shim_baud) return false;
    if(s->rx == UART_PIN_NO_CHANGE && s->tx == UART_PIN_NO_CHANGE) return true;
    return s->rx == gps_shim_rx && s->tx == gps_shim_tx;
}

static void gps_shim_reset_uart(void) {
    memset(gps_shim_streams, 0, sizeof(gps_shim_streams));
    gps_shim_baud = 0;
    gps_shim_rx = UART_PIN_NO_CHANGE;
    gps_shim_tx = UART_PIN_NO_CHANGE;
    gps_shim_ticks = 0;
    gps_shim_log_used = 0;
    gps_shim_log_buf[0] = 0;
}

static const char* gps_shim_log_text(void) {
    return gps_shim_log_buf;
}

static inline const char* esp_err_to_name(esp_err_t err) {
    return err == ESP_OK ? "ESP_OK" : "ESP_FAIL";
}

static inline esp_err_t uart_driver_install(
    uart_port_t uart,
    int rx_buffer,
    int tx_buffer,
    int queue_size,
    void* queue,
    int flags) {
    (void)uart;
    (void)rx_buffer;
    (void)tx_buffer;
    (void)queue_size;
    (void)queue;
    (void)flags;
    return ESP_OK;
}

static inline esp_err_t uart_param_config(uart_port_t uart, const uart_config_t* config) {
    (void)uart;
    gps_shim_baud = (uint32_t)config->baud_rate;
    return ESP_OK;
}

static inline esp_err_t uart_set_pin(
    uart_port_t uart,
    int tx,
    int rx,
    int rts,
    int cts) {
    (void)uart;
    (void)rts;
    (void)cts;
    gps_shim_tx = tx;
    gps_shim_rx = rx;
    return ESP_OK;
}

static inline esp_err_t uart_set_baudrate(uart_port_t uart, uint32_t baud) {
    (void)uart;
    gps_shim_baud = baud;
    return ESP_OK;
}

static inline esp_err_t uart_flush_input(uart_port_t uart) {
    (void)uart;
    for(size_t i = 0; i < 3; i++) {
        if(gps_shim_stream_matches(&gps_shim_streams[i])) {
            gps_shim_streams[i].pos = 0;
        }
    }
    return ESP_OK;
}

static inline esp_err_t uart_driver_delete(uart_port_t uart) {
    (void)uart;
    return ESP_OK;
}

static inline int uart_read_bytes(
    uart_port_t uart,
    void* buffer,
    uint32_t length,
    TickType_t ticks_to_wait) {
    (void)uart;
    uint8_t* out = (uint8_t*)buffer;
    for(size_t i = 0; i < 3; i++) {
        GpsShimStream* s = &gps_shim_streams[i];
        if(!gps_shim_stream_matches(s) || s->pos >= s->len) continue;
        size_t remaining = s->len - s->pos;
        size_t n = remaining < length ? remaining : length;
        memcpy(out, s->data + s->pos, n);
        s->pos += n;
        return (int)n;
    }
    gps_shim_ticks += ticks_to_wait ? ticks_to_wait : 1;
    return 0;
}

/* ---- GPIO ---- */
typedef int gpio_num_t;
static inline void gpio_reset_pin(gpio_num_t pin) {
    (void)pin;
}

/* ---- furi / FreeRTOS ---- */
#define UNUSED(x) (void)(x)
typedef enum { FuriMutexTypeNormal = 0 } FuriMutexType;
typedef struct {
    int dummy;
} FuriMutex;
typedef struct {
    int dummy;
} FuriThread;
#define FuriWaitForever 0xFFFFFFFFu

static inline FuriMutex* furi_mutex_alloc(FuriMutexType type) {
    (void)type;
    static FuriMutex mutex;
    return &mutex;
}

static inline void furi_mutex_acquire(FuriMutex* mutex, uint32_t timeout) {
    (void)mutex;
    (void)timeout;
}

static inline void furi_mutex_release(FuriMutex* mutex) {
    (void)mutex;
}

static inline FuriThread* furi_thread_alloc_ex(
    const char* name,
    uint32_t stack,
    int32_t (*callback)(void*),
    void* context) {
    (void)name;
    (void)stack;
    (void)callback;
    (void)context;
    static FuriThread thread;
    return &thread;
}

static inline void furi_thread_set_priority(FuriThread* thread, int priority) {
    (void)thread;
    (void)priority;
}

static inline void furi_thread_start(FuriThread* thread) {
    (void)thread;
}

static inline void furi_thread_join(FuriThread* thread) {
    (void)thread;
}

static inline void furi_thread_free(FuriThread* thread) {
    (void)thread;
}

/* ---- RTC / Sub-GHz ---- */
static uint32_t gps_shim_rtc_epoch = 0;
static bool gps_shim_lora = false;

static inline void furi_hal_rtc_set_timestamp(uint32_t timestamp) {
    gps_shim_rtc_epoch = timestamp;
}

static inline bool furi_hal_subghz_is_lora(void) {
    return gps_shim_lora;
}
