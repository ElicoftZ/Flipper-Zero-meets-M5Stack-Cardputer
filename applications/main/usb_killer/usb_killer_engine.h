#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UsbKillerModeStorm, // valid HID reports only
    UsbKillerModeFuzz, // one report descriptor per cycle, raw reports
    UsbKillerModeCombo, // alternate storm and descriptor fuzz
    UsbKillerModeCommand, // type a one-shot payload through Run/cmd
} UsbKillerMode;

typedef struct {
    char name[24];
    UsbKillerMode mode;
    uint16_t duration_s; // 0 = until stopped
    uint16_t burst; // reports per burst, 1..2048
    uint16_t delay_ms; // pause between bursts
    uint16_t cycles; // 0 = until stopped
    uint8_t desc_start; // first descriptor index
    bool sysrq; // send Alt+SysRq+C during storm bursts (Linux panic path)
} UsbKillerConfig;

typedef struct UsbKillerEngine UsbKillerEngine;

typedef struct {
    bool active;
    bool usb_connected;
    uint32_t reports;
    uint32_t descriptors;
    uint32_t cycles;
    uint32_t elapsed_ms;
    char status[40];
} UsbKillerStatus;

UsbKillerEngine* usb_killer_engine_alloc(void);
void usb_killer_engine_free(UsbKillerEngine* engine);

/** Start the attack thread. Returns false if USB is locked or busy. */
bool usb_killer_engine_start(UsbKillerEngine* engine, const UsbKillerConfig* config);

/** Signal the thread and wait for teardown. Safe to call when idle. */
void usb_killer_engine_stop(UsbKillerEngine* engine);

void usb_killer_engine_get_status(UsbKillerEngine* engine, UsbKillerStatus* status);

const char* usb_killer_mode_name(UsbKillerMode mode);
bool usb_killer_mode_parse(const char* text, UsbKillerMode* mode);

#ifdef __cplusplus
}
#endif
