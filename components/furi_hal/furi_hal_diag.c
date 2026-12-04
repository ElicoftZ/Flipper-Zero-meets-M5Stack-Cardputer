#include "furi_hal_diag.h"

#include <furi_hal_rtc.h>

#include <esp_flash.h>
#include <esp_system.h>
#include <stdio.h>
#include <string.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#define DIAG_FLASH_ADDR 0x7FF000u
#define DIAG_FLASH_SIZE 0x1000u
#define DIAG_REC_SIZE 64u
#define DIAG_CTRL_ADDR 0x7FE000u

static size_t diag_off = 0;
static bool diag_ready = false;
/* Several tasks log (BLE, loader, app), and the append is read-modify-write on
 * diag_off plus a flash program. Unprotected, two callers wrote the same slot
 * and left torn records in the log. */
static SemaphoreHandle_t diag_mutex = NULL;

static void diag_init(void) {
    diag_ready = true;
    diag_off = 0;
    if(!esp_flash_default_chip) return;

    /* Records survive reboots: resume at the first empty slot so a crash loop
     * still leaves the history of what ran before it. */
    char rec[DIAG_REC_SIZE];
    while(diag_off + DIAG_REC_SIZE <= DIAG_FLASH_SIZE) {
        if(esp_flash_read(
               esp_flash_default_chip, rec, DIAG_FLASH_ADDR + diag_off, DIAG_REC_SIZE) != ESP_OK) {
            break;
        }
        if((uint8_t)rec[0] == 0xFF || rec[0] == '\0') break;
        diag_off += DIAG_REC_SIZE;
    }

    if(diag_off + DIAG_REC_SIZE > DIAG_FLASH_SIZE) {
        esp_flash_erase_region(esp_flash_default_chip, DIAG_FLASH_ADDR, DIAG_FLASH_SIZE);
        diag_off = 0;
    }
}

int fw_diag_count_prefix(const char* prefix) {
    if(!esp_flash_default_chip) return 0;
    const size_t plen = strlen(prefix);
    int count = 0;
    char rec[DIAG_REC_SIZE];
    for(size_t off = 0; off + DIAG_REC_SIZE <= DIAG_FLASH_SIZE; off += DIAG_REC_SIZE) {
        if(esp_flash_read(
               esp_flash_default_chip, rec, DIAG_FLASH_ADDR + off, DIAG_REC_SIZE) != ESP_OK) {
            break;
        }
        if((uint8_t)rec[0] == 0xFF || rec[0] == '\0') continue;
        if(strncmp(rec, prefix, plen) == 0) count++;
    }
    return count;
}

uint32_t fw_diag_ctrl_get(void) {
    if(!esp_flash_default_chip) return 0;
    uint32_t value = 0xFFFFFFFFu;
    if(esp_flash_read(esp_flash_default_chip, &value, DIAG_CTRL_ADDR, sizeof(value)) != ESP_OK) {
        return 0;
    }
    return (value == 0xFFFFFFFFu) ? 0 : value;
}

void fw_diag_ctrl_set(uint32_t value) {
    if(!esp_flash_default_chip) return;
    esp_flash_erase_region(esp_flash_default_chip, DIAG_CTRL_ADDR, 0x1000);
    esp_flash_write(esp_flash_default_chip, &value, DIAG_CTRL_ADDR, sizeof(value));
}

void fw_diag_log(const char* fmt, ...) {
    if(!diag_mutex) {
        /* Recursive: the first call re-enters itself to write the BOOT record. */
        diag_mutex = xSemaphoreCreateRecursiveMutex();
        if(!diag_mutex) return;
    }
    xSemaphoreTakeRecursive(diag_mutex, portMAX_DELAY);
    if(!diag_ready) diag_init();
    if(diag_off + DIAG_REC_SIZE > DIAG_FLASH_SIZE) {
        /* Page full: start over instead of dropping records silently. */
        esp_flash_erase_region(esp_flash_default_chip, DIAG_FLASH_ADDR, DIAG_FLASH_SIZE);
        diag_off = 0;
    }

    static bool boot_marked = false;
    if(!boot_marked) {
        boot_marked = true;
        fw_diag_log("BOOT up rst=%d", (int)esp_reset_reason());
        fw_diag_log("INPUT lefty=%d", (int)furi_hal_rtc_is_flag_set(FuriHalRtcFlagHandOrient));
    }

    char buf[DIAG_REC_SIZE];
    memset(buf, 0, sizeof(buf));
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf) - 1, fmt, args);
    va_end(args);

    esp_flash_write(esp_flash_default_chip, buf, DIAG_FLASH_ADDR + diag_off, DIAG_REC_SIZE);
    diag_off += DIAG_REC_SIZE;
    xSemaphoreGiveRecursive(diag_mutex);
}
