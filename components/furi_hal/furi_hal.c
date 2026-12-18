#include "furi_hal.h"
#include "boards/board.h"
#include <furi_hal_gpio.h>
#include <esp_log.h>
#include <nvs_flash.h>

static const char* TAG = "FuriHal";

void furi_hal_init_early(void) {
    furi_hal_cortex_init_early();

#ifdef FLIPPER_QEMU
    /* QEMU models the CPU, RAM, flash and UART only. Every pin this block drives
     * belongs to a device that is not in the machine: PWR_EN, the NRF24 CE/CSN
     * lines and the SubGHz band switch. Driving them can only fault on an
     * unmapped register block, so the block is skipped whole. */
    ESP_LOGW(TAG, "QEMU: peripheral GPIO init skipped");
#else
#ifdef BOARD_PIN_PWR_EN
    /* Power-enable must be set early — powers CC1101, BQ27220 fuel gauge, WS2812 */
    static const GpioPin pwr_en = {.port = NULL, .pin = BOARD_PIN_PWR_EN};
    furi_hal_gpio_init_simple(&pwr_en, GpioModeOutputPushPull);
    furi_hal_gpio_write(&pwr_en, true);
    ESP_LOGI(TAG, "PWR_EN GPIO%d set HIGH", BOARD_PIN_PWR_EN);
#endif

#ifdef BOARD_PIN_NRF24_CSN
    furi_hal_gpio_init_simple(&gpio_nrf24_cs, GpioModeOutputPushPull);
    furi_hal_gpio_write(&gpio_nrf24_cs, true);
    ESP_LOGI(TAG, "NRF24_CSN GPIO%d set HIGH (deselect)", gpio_nrf24_cs.pin);
#endif

#ifdef BOARD_PIN_NRF24_CE
    furi_hal_gpio_init_simple(&gpio_nrf24_ce, GpioModeOutputPushPull);
    furi_hal_gpio_write(&gpio_nrf24_ce, false);
    ESP_LOGI(TAG, "NRF24_CE GPIO%d set LOW (standby)", gpio_nrf24_ce.pin);
#endif
#endif /* FLIPPER_QEMU */

    ESP_LOGI(TAG, "Early init complete");
}

void furi_hal_deinit_early(void) {
}

void furi_hal_init(void) {
    /* NVS is required by WiFi and BLE — init once at boot */
    esp_err_t nvs_err = nvs_flash_init();
    if(nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    furi_hal_module_pins_load();
    furi_hal_m5unit_init();

    furi_hal_rtc_init();
    furi_hal_version_init();
    furi_hal_power_init();
    furi_hal_crypto_init();
#ifdef FLIPPER_QEMU
    /* The CC1101/SX1262 probe runs over SPI3, which QEMU does not model: the
     * first transaction would wait on a DMA completion that never arrives.
     * Skipping leaves furi_hal_subghz.connected false, which every caller
     * already handles as "no radio fitted". */
    ESP_LOGW(TAG, "QEMU: SubGHz radio init skipped");
#else
    furi_hal_subghz_init();
#endif
    furi_hal_usb_init();
    furi_hal_light_init();
    /* Display stays unconditional: it owns its own QEMU path
     * (CONFIG_FLIPPER_QEMU_DISPLAY in furi_hal_display.c). */
    furi_hal_display_init();
#ifdef FLIPPER_QEMU
    /* I2S has no DMA channel and the ES8311 is not on the bus; the WS1850S NFC
     * front end is not on I2C1 either. Both inits would block on the missing
     * device. */
    ESP_LOGW(TAG, "QEMU: speaker (I2S) and NFC (I2C1) init skipped");
#else
    furi_hal_speaker_init();
    furi_hal_nfc_init();
#endif
    ESP_LOGI(TAG, "Init complete");
}
