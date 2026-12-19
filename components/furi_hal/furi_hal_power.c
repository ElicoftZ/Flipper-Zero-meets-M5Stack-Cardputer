#include "furi_hal_power.h"
#include "furi_hal_bq27220.h"
#include "furi_hal_bq25896.h"
#include "furi_hal_diag.h"
#include "furi_hal_display.h"
#include "furi_hal_light.h"
#include "boards/board.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>

#include <esp_adc/adc_cali.h>
#include <esp_adc/adc_cali_scheme.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_bt.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_sleep.h>
#include <soc/soc_caps.h>
#include <driver/i2c.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <driver/gpio.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <furi.h>

#include "furi_hal_resources.h"

#define TAG "FuriHalPower"

#define FURI_HAL_POWER_USB_PRESENT_THRESHOLD_V  (4.6f)
#define FURI_HAL_POWER_LOW_BATTERY_THRESHOLD_V  (3.35f)
#define FURI_HAL_POWER_EMPTY_BATTERY_VOLTAGE_V  (3.27f)
#define FURI_HAL_POWER_FULL_BATTERY_VOLTAGE_V   (4.20f)
/* The battery-sense voltage divider ratio is board-specific and MUST come from
 * the board header (the Cardputer/Cardputer-ADV use 2.0). Only fall back to 3.0
 * if a board didn't define it — previously this unconditional 3.0 overrode the
 * board's 2.0 (redefine warning), reading Vbat 1.5x too high so the gauge sat
 * near 100% regardless of real charge. */
#ifndef FURI_HAL_POWER_ADC_DIVIDER_RATIO
#define FURI_HAL_POWER_ADC_DIVIDER_RATIO        (3.0f)
#endif
#define FURI_HAL_POWER_SAMPLE_REFRESH_US        (250000LL)
/* The pre-halt drain bound lives with the driver it protects:
 * FURI_HAL_DISPLAY_DRAIN_TIMEOUT_MS in furi_hal_display.c. A stripe is under
 * a millisecond on the wire, so it only expires when the completion interrupt
 * is not coming at all — in which case halting would strand the esp_lcd
 * transaction slot forever.

 * Skip records are rate limited: they repeat every idle cycle, and each record
 * is a flash page write. */
#define FURI_HAL_POWER_SLEEP_DIAG_LIMIT         (8U)
/* Keep a full SLEEP trail for the first cycles of a boot, then one every N. */
#define FURI_HAL_POWER_SLEEP_TRACE_LIMIT        (8U)
#define FURI_HAL_POWER_SLEEP_TRACE_EVERY        (8U)
/* ADC quiet window after a light-sleep exit.
 *
 * The SAR ADC oneshot path polls its RTC-controller done bit *inside*
 * portENTER_CRITICAL(&rtc_spinlock) and that poll has no timeout:
 *   esp_adc/adc_oneshot.c: portENTER_CRITICAL -> adc_oneshot_hal_convert()
 *   hal/adc_oneshot_hal.c: while (!adc_oneshot_ll_get_event(event)) { ; }
 * The first conversion issued in the instant after esp_light_sleep_start()
 * returns can miss that event (the RTC/analog side is still settling) and then
 * spins forever with the calling core's interrupts off: the FreeRTOS tick on
 * that core stops, every task on it stops, no diag record is written, and
 * nothing resets the chip -- IDF's one-second RTC watchdog is armed only
 * *inside* esp_light_sleep_start() and is already disarmed by the time we get
 * back. Serve the pre-sleep sample for this window instead. */
#define FURI_HAL_POWER_WAKE_ADC_QUIET_US        (2000000LL)
#define FURI_HAL_POWER_CHARGE_LIMIT_MIN_V       (3.840f)
#define FURI_HAL_POWER_CHARGE_LIMIT_MAX_V       (4.208f)
#define FURI_HAL_POWER_CHARGE_LIMIT_STEP_V      (0.016f)

typedef struct {
    bool initialized;
    bool init_attempted;
    bool adc_ready;
    bool adc_cali_ready;
    bool last_sample_ok;
    bool otg_enabled;
    bool has_battery_reading;
    uint8_t insomnia;
    uint8_t suppress_charge;
    int64_t last_sample_us;
    float charge_voltage_limit;
    float last_supply_voltage;
    float last_battery_voltage;
    adc_unit_t adc_unit;
    adc_channel_t adc_channel;
    adc_oneshot_unit_handle_t adc_handle;
    adc_cali_handle_t adc_cali_handle;
} FuriHalPowerState;

typedef struct {
    float voltage;
    uint8_t pct;
} FuriHalPowerCurvePoint;

static FuriHalPowerState furi_hal_power = {
    .initialized = false,
    .init_attempted = false,
    .adc_ready = false,
    .adc_cali_ready = false,
    .last_sample_ok = false,
    .otg_enabled = false,
    .has_battery_reading = false,
    .insomnia = 0,
    .suppress_charge = 0,
    .last_sample_us = 0,
    .charge_voltage_limit = FURI_HAL_POWER_FULL_BATTERY_VOLTAGE_V,
    .last_supply_voltage = 0.0f,
    .last_battery_voltage = FURI_HAL_POWER_FULL_BATTERY_VOLTAGE_V,
};

static const FuriHalPowerCurvePoint furi_hal_power_curve[] = {
    {3.27f, 0},
    {3.61f, 5},
    {3.69f, 10},
    {3.71f, 20},
    {3.73f, 30},
    {3.75f, 40},
    {3.77f, 50},
    {3.79f, 60},
    {3.82f, 70},
    {3.87f, 80},
    {3.94f, 90},
    {4.20f, 100},
};

static bool furi_hal_power_adc_calibration_init(
    adc_unit_t unit,
    adc_channel_t channel,
    adc_atten_t atten,
    adc_cali_handle_t* out_handle) {
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cali_config = {
        .unit_id = unit,
        .chan = channel,
        .atten = atten,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if(adc_cali_create_scheme_curve_fitting(&cali_config, out_handle) == ESP_OK) {
        return true;
    }
#endif
#if ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    adc_cali_line_fitting_config_t cali_config = {
        .unit_id = unit,
        .atten = atten,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if(adc_cali_create_scheme_line_fitting(&cali_config, out_handle) == ESP_OK) {
        return true;
    }
#endif
    return false;
}

static float furi_hal_power_quantize_charge_limit(float voltage) {
    float clamped = voltage;
    if(clamped < FURI_HAL_POWER_CHARGE_LIMIT_MIN_V) {
        clamped = FURI_HAL_POWER_CHARGE_LIMIT_MIN_V;
    } else if(clamped > FURI_HAL_POWER_CHARGE_LIMIT_MAX_V) {
        clamped = FURI_HAL_POWER_CHARGE_LIMIT_MAX_V;
    }

    const float steps =
        floorf((clamped - FURI_HAL_POWER_CHARGE_LIMIT_MIN_V) / FURI_HAL_POWER_CHARGE_LIMIT_STEP_V);
    return FURI_HAL_POWER_CHARGE_LIMIT_MIN_V + steps * FURI_HAL_POWER_CHARGE_LIMIT_STEP_V;
}

static uint8_t furi_hal_power_voltage_to_pct(float voltage) {
    if(voltage <= furi_hal_power_curve[0].voltage) {
        return furi_hal_power_curve[0].pct;
    }

    for(size_t i = 1; i < COUNT_OF(furi_hal_power_curve); i++) {
        const FuriHalPowerCurvePoint* previous = &furi_hal_power_curve[i - 1];
        const FuriHalPowerCurvePoint* current = &furi_hal_power_curve[i];
        if(voltage <= current->voltage) {
            const float range = current->voltage - previous->voltage;
            if(range <= 0.0f) {
                return current->pct;
            }

            const float factor = (voltage - previous->voltage) / range;
            return (uint8_t)lroundf(previous->pct + factor * (current->pct - previous->pct));
        }
    }

    return 100;
}

/* esp_timer deadline before which furi_hal_power_refresh_sample() must not
 * issue an ADC conversion (set on every light-sleep exit). Declared up here
 * because the sample path and the sleep path both use it. */
static int64_t furi_hal_power_adc_quiet_until_us;

static void furi_hal_power_ensure_initialized(void) {
#ifdef FLIPPER_QEMU
    /* APB_SARADC is not modelled by QEMU: adc_oneshot_new_unit() would touch an
     * unmapped register block, and even if it returned the channel conversion
     * would never complete. Staying "no ADC" is a state every getter below
     * already handles — furi_hal_power_get_pct() reports 100% (USB powered) and
     * furi_hal_power_get_estimated_battery_voltage() reports 0, which keeps
     * furi_hal_power_is_shutdown_requested() false. */
    furi_hal_power.init_attempted = true;
    return;
#endif
    if(furi_hal_power.init_attempted) {
        return;
    }

    furi_hal_power.init_attempted = true;
    furi_hal_power.charge_voltage_limit =
        furi_hal_power_quantize_charge_limit(FURI_HAL_POWER_FULL_BATTERY_VOLTAGE_V);

    adc_unit_t adc_unit = ADC_UNIT_1;
    adc_channel_t adc_channel = ADC_CHANNEL_0;
    const esp_err_t map_result =
        adc_oneshot_io_to_channel(gpio_battery_sense.pin, &adc_unit, &adc_channel);
    if(map_result != ESP_OK) {
        ESP_LOGW(TAG, "Unable to map BAT_ADC GPIO%u: %s", gpio_battery_sense.pin, esp_err_to_name(map_result));
        return;
    }

    const adc_oneshot_unit_init_cfg_t init_config = {
        .unit_id = adc_unit,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };

    const esp_err_t unit_result =
        adc_oneshot_new_unit(&init_config, &furi_hal_power.adc_handle);
    if(unit_result != ESP_OK) {
        ESP_LOGW(TAG, "Unable to initialize ADC unit: %s", esp_err_to_name(unit_result));
        return;
    }

    const adc_oneshot_chan_cfg_t channel_config = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };

    const esp_err_t channel_result =
        adc_oneshot_config_channel(furi_hal_power.adc_handle, adc_channel, &channel_config);
    if(channel_result != ESP_OK) {
        ESP_LOGW(TAG, "Unable to configure BAT_ADC channel: %s", esp_err_to_name(channel_result));
        return;
    }

    furi_hal_power.adc_unit = adc_unit;
    furi_hal_power.adc_channel = adc_channel;
    furi_hal_power.adc_ready = true;
    furi_hal_power.adc_cali_ready = furi_hal_power_adc_calibration_init(
        adc_unit, adc_channel, channel_config.atten, &furi_hal_power.adc_cali_handle);
    furi_hal_power.initialized = true;
}

static bool furi_hal_power_is_usb_present(void) {
    return furi_hal_power.last_supply_voltage >= FURI_HAL_POWER_USB_PRESENT_THRESHOLD_V;
}

static void furi_hal_power_refresh_sample(void) {
    furi_hal_power_ensure_initialized();
    if(!furi_hal_power.adc_ready) {
        furi_hal_power.last_sample_ok = false;
        return;
    }

    const int64_t now = esp_timer_get_time();
    if(now < furi_hal_power_adc_quiet_until_us) {
        /* Just came out of light sleep (see FURI_HAL_POWER_WAKE_ADC_QUIET_US):
         * keep the cached sample and leave the ADC alone until it has settled.
         * Bounded by construction -- the deadline is set from esp_timer, which
         * keeps counting across the halt. */
        return;
    }
    if((now - furi_hal_power.last_sample_us) < FURI_HAL_POWER_SAMPLE_REFRESH_US &&
       furi_hal_power.last_sample_ok) {
        return;
    }

    int raw_value = 0;
    if(adc_oneshot_read(furi_hal_power.adc_handle, furi_hal_power.adc_channel, &raw_value) != ESP_OK) {
        furi_hal_power.last_sample_ok = false;
        return;
    }

    int pin_mv = 0;
    if(furi_hal_power.adc_cali_ready) {
        if(adc_cali_raw_to_voltage(furi_hal_power.adc_cali_handle, raw_value, &pin_mv) != ESP_OK) {
            furi_hal_power.last_sample_ok = false;
            return;
        }
    } else {
        pin_mv = (raw_value * 3300) / 4095;
    }

    float supply_voltage = ((float)pin_mv / 1000.0f) * FURI_HAL_POWER_ADC_DIVIDER_RATIO;
    if(supply_voltage < 0.0f) {
        supply_voltage = 0.0f;
    } else if(supply_voltage > 6.0f) {
        supply_voltage = 6.0f;
    }

    furi_hal_power.last_supply_voltage = supply_voltage;
    if(!furi_hal_power_is_usb_present()) {
        furi_hal_power.has_battery_reading = true;
        if(supply_voltage < FURI_HAL_POWER_EMPTY_BATTERY_VOLTAGE_V) {
            furi_hal_power.last_battery_voltage = FURI_HAL_POWER_EMPTY_BATTERY_VOLTAGE_V;
        } else if(supply_voltage > furi_hal_power.charge_voltage_limit) {
            furi_hal_power.last_battery_voltage = furi_hal_power.charge_voltage_limit;
        } else {
            furi_hal_power.last_battery_voltage = supply_voltage;
        }
    }

    furi_hal_power.last_sample_us = now;
    furi_hal_power.last_sample_ok = true;
}

static float furi_hal_power_get_estimated_battery_voltage(void) {
    furi_hal_power_refresh_sample();

    if(!furi_hal_power.last_sample_ok) {
        return 0.0f;
    }

    if(furi_hal_power_is_usb_present()) {
        return furi_hal_power.last_battery_voltage;
    }

    return furi_hal_power.last_supply_voltage;
}

void furi_hal_power_init(void) {
#ifdef FLIPPER_QEMU
    /* No ADC, no BQ27220/BQ25896 and no I2C controller to probe them on. The
     * ensure_initialized() call above the board's I2C block already returns
     * early under QEMU; this keeps the chip probes and the 50 ms settle wait
     * off the boot path as well. */
    furi_hal_power_ensure_initialized();
    ESP_LOGW(TAG, "QEMU: power ADC/I2C init skipped (neutral: USB powered, 100%%)");
    return;
#else
    furi_hal_power_ensure_initialized();

    /* Initialize shared I2C bus for power ICs (BQ27220 + BQ25896).
     * A board with no I2C fuel gauge (e.g. Cardputer-ADV uses ADC battery
     * sensing) can set BOARD_POWER_SKIP_I2C to keep this from seizing
     * I2C_NUM_0 — which on those boards belongs to another device such as the
     * keyboard controller. */
#if defined(BOARD_PIN_QWIIC_SDA) && defined(BOARD_PIN_QWIIC_SCL) && \
    !defined(BOARD_POWER_SKIP_I2C)
    {
        i2c_config_t conf = {
            .mode = I2C_MODE_MASTER,
            .sda_io_num = BOARD_PIN_QWIIC_SDA,
            .scl_io_num = BOARD_PIN_QWIIC_SCL,
            .sda_pullup_en = GPIO_PULLUP_ENABLE,
            .scl_pullup_en = GPIO_PULLUP_ENABLE,
            .master.clk_speed = 100000,
        };
        i2c_param_config(I2C_NUM_0, &conf);
        esp_err_t i2c_err = i2c_driver_install(I2C_NUM_0, I2C_MODE_MASTER, 0, 0, 0);
        if(i2c_err != ESP_OK && i2c_err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "Power I2C bus init failed: %s", esp_err_to_name(i2c_err));
        }
    }
#endif

    /* Allow power ICs to stabilize after PWR_EN and I2C bus init */
    vTaskDelay(pdMS_TO_TICKS(50));

    /* BQ27220 first (needs clean I2C bus), then BQ25896 */
    furi_hal_bq27220_init();
    furi_hal_bq25896_init();
    furi_hal_power_refresh_sample();
    if(furi_hal_bq27220_is_present()) {
        ESP_LOGI(TAG, "Fuel gauge: BQ27220 (%umV, %u%%)",
            furi_hal_bq27220_get_voltage_mv(), furi_hal_bq27220_get_charge_pct());
    }
    if(furi_hal_bq25896_is_present()) {
        ESP_LOGI(TAG, "Charger: BQ25896 (VBUS=%umV, VREG=%umV)",
            furi_hal_bq25896_get_vbus_voltage_mv(), furi_hal_bq25896_get_vreg_voltage_mv());
    }
#endif /* FLIPPER_QEMU */
}

bool furi_hal_power_gauge_is_ok(void) {
    if(furi_hal_bq27220_is_present()) return true;
    if(!furi_hal_power.adc_handle) return true;
    furi_hal_power_refresh_sample();
    return furi_hal_power.last_sample_ok;
}

bool furi_hal_power_is_shutdown_requested(void) {
    const float battery_voltage = furi_hal_power_get_estimated_battery_voltage();
    return !furi_hal_power_is_usb_present() &&
           (battery_voltage > 0.0f) &&
           (battery_voltage <= FURI_HAL_POWER_LOW_BATTERY_THRESHOLD_V);
}

uint16_t furi_hal_power_insomnia_level(void) {
    return furi_hal_power.insomnia;
}

void furi_hal_power_insomnia_enter(void) {
    FURI_CRITICAL_ENTER();
    furi_check(furi_hal_power.insomnia < UINT8_MAX);
    furi_hal_power.insomnia++;
    FURI_CRITICAL_EXIT();
}

void furi_hal_power_insomnia_exit(void) {
    FURI_CRITICAL_ENTER();
    furi_check(furi_hal_power.insomnia > 0);
    furi_hal_power.insomnia--;
    FURI_CRITICAL_EXIT();
}

bool furi_hal_power_sleep_available(void) {
    return furi_hal_power.insomnia == 0;
}

void furi_hal_power_sleep(void) {
    vTaskDelay(pdMS_TO_TICKS(1));
}

uint8_t furi_hal_power_get_pct(void) {
    /* BQ27220 fuel gauge (T-Embed CC1101) takes priority over ADC */
    if(furi_hal_bq27220_is_present()) {
        return furi_hal_bq27220_get_charge_pct();
    }
    if(!furi_hal_power.adc_handle) {
        return 100; /* No ADC, no fuel gauge → USB powered */
    }
    const float battery_voltage = furi_hal_power_get_estimated_battery_voltage();
    if(battery_voltage <= 0.0f) {
        return 0;
    }

    return furi_hal_power_voltage_to_pct(battery_voltage);
}

uint8_t furi_hal_power_get_bat_health_pct(void) {
    if(furi_hal_bq27220_is_present()) {
        return furi_hal_bq27220_get_health_pct();
    }
    return furi_hal_power_gauge_is_ok() ? 100 : 0;
}

bool furi_hal_power_is_charging(void) {
    /* Prefer BQ25896 charger status (like STM32), fallback to BQ27220 */
    if(furi_hal_bq25896_is_present()) {
        return furi_hal_bq25896_is_charging();
    }
    if(furi_hal_bq27220_is_present()) {
        return furi_hal_bq27220_is_charging();
    }
    furi_hal_power_refresh_sample();
    return furi_hal_power_is_usb_present() && (furi_hal_power.suppress_charge == 0);
}

bool furi_hal_power_is_charging_done(void) {
    if(furi_hal_bq25896_is_present()) {
        return furi_hal_bq25896_is_charging_done();
    }
    if(!furi_hal_power.has_battery_reading) {
        return false;
    }
    return furi_hal_power_is_charging() && (furi_hal_power_get_pct() >= 100);
}

void furi_hal_power_shutdown(void) {
    /* Wait for button release to avoid immediate wakeup */
    while(gpio_get_level((gpio_num_t)BOARD_PIN_BUTTON_BOOT) == 0) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    vTaskDelay(pdMS_TO_TICKS(200)); /* debounce */

    /* Cut the backlight: the LEDC PWM duty is irrelevant once the peripheral
     * powers down in deep sleep, so drive the pin to its OFF level and latch it
     * with gpio_hold so it does not float back ON (the backlight LED is the
     * single biggest idle drain at ~20-60 mA). */
#ifdef BOARD_PIN_LCD_BL
    furi_hal_display_set_backlight(0);
    gpio_set_direction((gpio_num_t)BOARD_PIN_LCD_BL, GPIO_MODE_OUTPUT);
    gpio_set_level((gpio_num_t)BOARD_PIN_LCD_BL, BOARD_LCD_BL_ACTIVE_LOW ? 1 : 0);
    gpio_hold_en((gpio_num_t)BOARD_PIN_LCD_BL);
#endif

    /* Put the ST7789 panel to sleep (DISPOFF + SLPIN) — saves another
     * ~10-15 mA. The in-flight stripe is reaped first: cutting the CPU with a
     * transfer pending would strand the esp_lcd slot, and the next boot's first
     * draw would be the one that wedges. The return value is advisory here
     * (deep sleep resets everything anyway). */
    (void)furi_hal_display_sleep();

    /* Power down peripherals (CC1101 + WS2812) */
#ifdef BOARD_PIN_PWR_EN
    gpio_set_level((gpio_num_t)BOARD_PIN_PWR_EN, 0);
#endif

    /* Keep the held GPIO levels latched across deep sleep. Only needed on
     * targets without per-pin deep-sleep hold (e.g. ESP32-S3): there the
     * global latch arms the gpio_hold_en() above. Targets that support
     * single-IO hold in deep sleep (e.g. ESP32-C6) latch per pin already and
     * don't provide gpio_deep_sleep_hold_en() — matches gpio.h's guard. */
#if SOC_GPIO_SUPPORT_HOLD_IO_IN_DSLP && !SOC_GPIO_SUPPORT_HOLD_SINGLE_IO_IN_DSLP
    gpio_deep_sleep_hold_en();
#endif

    /* Configure BOOT/encoder button (GPIO0) as wake-up source (active low) */
#if SOC_PM_SUPPORT_EXT0_WAKEUP
    esp_sleep_enable_ext0_wakeup((gpio_num_t)BOARD_PIN_BUTTON_BOOT, 0);
#else
    esp_deep_sleep_enable_gpio_wakeup(BIT(BOARD_PIN_BUTTON_BOOT), ESP_GPIO_WAKEUP_GPIO_LOW);
#endif
    esp_deep_sleep_start();
}

uint32_t furi_hal_power_get_uptime_sec(void) {
    /* esp_timer is advanced by the measured sleep duration on wake, so this
     * keeps counting through light sleep (unlike the frozen FreeRTOS tick). */
    return (uint32_t)(esp_timer_get_time() / 1000000LL);
}

static atomic_uint furi_hal_power_g0_wake;

/* Bounded: one skip record per idle cycle would write the diag flash page
 * every 2 minutes forever (USB stays plugged in for days). */
static uint32_t furi_hal_power_sleep_diag_count;
static uint32_t furi_hal_power_sleep_count;

bool furi_hal_power_take_g0_wake(void) {
    return atomic_exchange_explicit(&furi_hal_power_g0_wake, 0, memory_order_relaxed) != 0;
}

bool furi_hal_power_light_sleep(void) {
    if(!furi_hal_power_sleep_available()) return false;

    /* Inhibit while USB is connected: keep the console / flashing port alive and
     * avoid re-enumerating the USB-Serial-JTAG on every sleep/wake cycle. */
    furi_hal_power_refresh_sample();
    if(furi_hal_power_is_usb_present()) return false;

    /* Never halt the CPU while another driver owns a bus (SD card, CC1101,
     * NRF24, LCD): a transaction cut by the halt never completes, and that
     * driver's next queue blocks on a completion that can no longer arrive.
     * furi_hal_spi_acquire() raises the insomnia level around every SPI
     * transaction, so this is the system-wide "no transaction in flight"
     * gate. */
    if(!furi_hal_power_sleep_available()) return false;

    /* Never light-sleep while the BLE controller is initialised. This build
     * leaves CONFIG_BT_CTRL_MODEM_SLEEP off, so the controller's PHY/baseband is
     * not parked for sleep and its state is lost across esp_light_sleep_start():
     * the stack can assert or wedge on wake, which is the reported "slept a long
     * time, then frozen". Bluetooth is enabled by default, so in practice the
     * device now stays awake (idle-dimmed) rather than risking a hang; turning
     * Bluetooth off in Settings brings light sleep back. Every other radio path
     * in this tree already gates on this same controller status before touching
     * the radio -- the sleep path was the one place that did not. */
    if(esp_bt_controller_get_status() != ESP_BT_CONTROLLER_STATUS_IDLE) {
        if(furi_hal_power_sleep_diag_count < FURI_HAL_POWER_SLEEP_DIAG_LIMIT) {
            furi_hal_power_sleep_diag_count++;
            fw_diag_log("SLP skip bt=%d", (int)esp_bt_controller_get_status());
        }
        return false;
    }

    /* Reap the frame that is in flight *before* the halt. esp_lcd's SPI panel
     * IO has a single transaction slot that only its completion callback
     * returns, and furi_hal_display_sleep() drains it under the SPI bus lock.
     * It refuses (returns false) when the completion does not arrive in time:
     * halting then would leave the slot owned by a transfer that can never
     * complete, and the first draw after the wake would block inside
     * spi_device_queue_trans(portMAX_DELAY) holding the bus mutex -- every
     * painter, the wake repaint and the input->notification hand-off behind
     * it. A refused sleep costs idle power, never the display. */
    if(!furi_hal_display_sleep()) {
        if(furi_hal_power_sleep_diag_count < FURI_HAL_POWER_SLEEP_DIAG_LIMIT) {
            furi_hal_power_sleep_diag_count++;
            fw_diag_log("SLP skip display=drain");
        }
        return false;
    }

    /* Backlight fully OFF for sleep — bypass the readable-idle floor clamp in
     * furi_hal_display_set_backlight() (which never goes below ~86%). The
     * display HAL keeps the level the user had, and furi_hal_display_wake()
     * restores it. */
    furi_hal_light_set(LightBacklight, 0);
    /* Latch the pad OFF: the LEDC is clock-gated while the CPU is halted, and a
     * floating backlight enable reads as ON on this panel (lit screen showing
     * the retained image, which is exactly what a dead-but-"frozen" device
     * looked like). Released after the halt, before display_wake() restores
     * the level. */
    furi_hal_light_backlight_hold(true);
    furi_hal_light_set_rgb_all(0, 0, 0); /* status LED / WS2812 dark during sleep */

    /* Wake sources:
     *  - keyboard controller INT (active low) → any key wakes.
     *  - BOOT / power button (active low) → reliable hardware force-wake fallback
     *    if the keyboard-INT path ever misbehaves.
     *  - timer watchdog → bounds each sleep chunk so the loop can re-arm the
     *    timer; any GPIO wake breaks out, so the device can never stay asleep
     *    while a wake source is armed. */
#ifdef KB_PIN_INT
    /* The TCA8418 INT line is open-drain and no furi_hal GPIO init claims it,
     * so give it input + pull-up first — otherwise the pin floats and the
     * low-level wake either fires instantly or never registers a keypress. */
    const gpio_config_t kb_int_cfg = {
        .pin_bit_mask = 1ULL << KB_PIN_INT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&kb_int_cfg);
    gpio_wakeup_enable((gpio_num_t)KB_PIN_INT, GPIO_INTR_LOW_LEVEL);
#endif
    gpio_wakeup_enable((gpio_num_t)BOARD_PIN_BUTTON_BOOT, GPIO_INTR_LOW_LEVEL);
    esp_sleep_enable_gpio_wakeup();

    /* Halting point marker. The RESUME record is written as the first thing
     * after esp_light_sleep_start() returns, so a freeze with SLEEP as the
     * last record names the halt exit (not the panel, not the GUI, not the
     * notification worker): IDF's one-second RTC watchdog already proves the
     * sleep itself was left. */
    furi_hal_power_sleep_count++;
    /* Rate limited: an unattended device sleeps every idle cycle and every
     * record is a flash program. Keep the whole trail for the first cycles of a
     * boot (where a fresh build fails first) and one in every TRACE_EVERY
     * afterwards. RESUME is still written for every wake (user-driven, rare). */
    if(furi_hal_power_sleep_count <= FURI_HAL_POWER_SLEEP_TRACE_LIMIT ||
       (furi_hal_power_sleep_count % FURI_HAL_POWER_SLEEP_TRACE_EVERY) == 0) {
        fw_diag_log(
            "SLEEP n=%u up=%us",
            (unsigned)furi_hal_power_sleep_count,
            (unsigned)furi_hal_power_get_uptime_sec());
    }

    const uint64_t LS_WATCHDOG_US = 15ULL * 1000000ULL; /* one bounded chunk */
    esp_sleep_wakeup_cause_t cause = ESP_SLEEP_WAKEUP_UNDEFINED;
    unsigned sleep_chunks = 0;
    /* esp_timer (not the FreeRTOS tick) is the only clock that keeps counting
     * across the halt: ESP-IDF advances it by the measured sleep duration on
     * wake, so this reports the real idle time. */
    const int64_t sleep_start_us = esp_timer_get_time();
    do {
        esp_sleep_enable_timer_wakeup(LS_WATCHDOG_US);
        if(esp_light_sleep_start() != ESP_OK) break; /* couldn't sleep → bail out */
        sleep_chunks++;
        /* Re-arm the settle window after every chunk, not only once the loop
         * exits: between a timer wake and the next sleep entry another task
         * can run, and the ADC hang lives in the instant after the halt. */
        furi_hal_power_adc_quiet_until_us = esp_timer_get_time() + FURI_HAL_POWER_WAKE_ADC_QUIET_US;
        cause = esp_sleep_get_wakeup_cause();
        if(cause != ESP_SLEEP_WAKEUP_TIMER) {
            /* G0 also controls the lock screen while awake. Leave the current
             * press to the wake path and let the input service rearm on release. */
            if(cause == ESP_SLEEP_WAKEUP_GPIO && gpio_get_level(BOARD_PIN_BUTTON_BOOT) == 0) {
                atomic_store_explicit(&furi_hal_power_g0_wake, 1, memory_order_relaxed);
            }
            break;
        }
        /* A timer chunk only bounds one sleep period: go straight back to
         * sleep. Deliberately no battery/ADC/USB sample here (see
         * FURI_HAL_POWER_WAKE_ADC_QUIET_US): the first thing to touch after the
         * halt must be nothing at all, and USB plug-in cannot wake this chip
         * anyway (the USB-Serial-JTAG is not a light-sleep wake source on the
         * S3). The entry check above notices a cable on the next idle cycle. */
    } while(true);

    /* The halt is over. Hold every caller off the ADC for the settle window,
     * including the power service's 1 s poll, which fires as soon as the timer
     * daemon resumes and would otherwise be the first conversion. */
    furi_hal_power_adc_quiet_until_us = esp_timer_get_time() + FURI_HAL_POWER_WAKE_ADC_QUIET_US;

    /* Stage 1 of the resume chain, written *before* the wake-source teardown
     * and before any peripheral or bus is touched, so a freeze still names the
     * halt exit instead of dying silently in front of the record. The stages
     * after this one: display (furi_hal_display_wake) -> desktop (first GUI
     * frame after the repaint) -> input (notification worker). */
    fw_diag_log(
        "RESUME stage=wake chunks=%u ms=%d cause=%d",
        sleep_chunks,
        (int)((esp_timer_get_time() - sleep_start_us) / 1000),
        (int)cause);

    /* Tear down every wake source we added, trigger included: a GPIO wake
     * trigger left armed would wake the deep-sleep shutdown path too, and the
     * next light sleep must arm its own sources again. */
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
#ifdef KB_PIN_INT
    gpio_wakeup_disable((gpio_num_t)KB_PIN_INT);
#endif
    gpio_wakeup_disable((gpio_num_t)BOARD_PIN_BUTTON_BOOT);

    /* Release the latched backlight pad before display_wake() restores it. */
    furi_hal_light_backlight_hold(false);

    /* Restore the panel before the light: a panel that is still in SLPIN shows
     * nothing, and a lit backlight over a slept panel reads as a frozen black
     * screen. furi_hal_display_wake() re-runs the full panel init (SLPOUT +
     * MADCTL/COLMOD/invert/swap/mirror/gap + DISPON), repaints the retained
     * frame and restores the last requested backlight level. */
    furi_hal_display_wake();
    return true;
}

void furi_hal_power_off(void) {
    furi_hal_power_shutdown();
}

FURI_NORETURN void furi_hal_power_reset(void) {
    esp_restart();
    __builtin_unreachable();
}

bool furi_hal_power_enable_otg(void) {
    furi_hal_power.otg_enabled = true;
    return true;
}

void furi_hal_power_disable_otg(void) {
    furi_hal_power.otg_enabled = false;
}

bool furi_hal_power_check_otg_fault(void) {
    return false;
}

void furi_hal_power_check_otg_status(void) {
}

bool furi_hal_power_is_otg_enabled(void) {
    return furi_hal_power.otg_enabled;
}

float furi_hal_power_get_battery_charge_voltage_limit(void) {
    if(furi_hal_bq25896_is_present()) {
        return (float)furi_hal_bq25896_get_vreg_voltage_mv() / 1000.0f;
    }
    return furi_hal_power.charge_voltage_limit;
}

void furi_hal_power_set_battery_charge_voltage_limit(float voltage) {
    furi_hal_power.charge_voltage_limit = furi_hal_power_quantize_charge_limit(voltage);
    if(furi_hal_bq25896_is_present()) {
        furi_hal_bq25896_set_vreg_voltage_mv((uint16_t)(voltage * 1000.0f));
    }
}

uint32_t furi_hal_power_get_battery_remaining_capacity(void) {
    if(furi_hal_bq27220_is_present()) {
        return furi_hal_bq27220_get_remaining_capacity_mah();
    }
    return (uint32_t)((furi_hal_power_get_pct() * FURI_HAL_POWER_VIRTUAL_CAPACITY_MAH) / 100U);
}

uint32_t furi_hal_power_get_battery_full_capacity(void) {
    if(furi_hal_bq27220_is_present()) {
        return furi_hal_bq27220_get_full_charge_capacity_mah();
    }
    return FURI_HAL_POWER_VIRTUAL_CAPACITY_MAH;
}

uint32_t furi_hal_power_get_battery_design_capacity(void) {
    if(furi_hal_bq27220_is_present()) {
        return furi_hal_bq27220_get_design_capacity_mah();
    }
    return FURI_HAL_POWER_VIRTUAL_CAPACITY_MAH;
}

float furi_hal_power_get_battery_voltage(FuriHalPowerIC ic) {
    if(ic == FuriHalPowerICCharger && furi_hal_bq25896_is_present()) {
        return (float)furi_hal_bq25896_get_vbat_voltage_mv() / 1000.0f;
    }
    if(ic == FuriHalPowerICFuelGauge && furi_hal_bq27220_is_present()) {
        return (float)furi_hal_bq27220_get_voltage_mv() / 1000.0f;
    }
    /* Fallback: try whichever is available */
    if(furi_hal_bq27220_is_present()) {
        return (float)furi_hal_bq27220_get_voltage_mv() / 1000.0f;
    }
    if(furi_hal_bq25896_is_present()) {
        return (float)furi_hal_bq25896_get_vbat_voltage_mv() / 1000.0f;
    }
    return furi_hal_power_get_estimated_battery_voltage();
}

float furi_hal_power_get_battery_current(FuriHalPowerIC ic) {
    if(ic == FuriHalPowerICCharger && furi_hal_bq25896_is_present()) {
        return (float)furi_hal_bq25896_get_vbat_current_ma() / 1000.0f;
    }
    if(ic == FuriHalPowerICFuelGauge && furi_hal_bq27220_is_present()) {
        return (float)furi_hal_bq27220_get_current_ma() / 1000.0f;
    }
    if(furi_hal_bq27220_is_present()) {
        return (float)furi_hal_bq27220_get_current_ma() / 1000.0f;
    }
    return 0.0f;
}

float furi_hal_power_get_battery_temperature(FuriHalPowerIC ic) {
    if(ic == FuriHalPowerICCharger && furi_hal_bq25896_is_present()) {
        return (float)furi_hal_bq25896_get_temperature_mc() / 1000.0f;
    }
    if(ic == FuriHalPowerICFuelGauge && furi_hal_bq27220_is_present()) {
        /* BQ27220 returns 0.1°K, convert to °C: (raw - 2731) / 10 */
        uint16_t raw = furi_hal_bq27220_get_temperature_raw();
        return ((float)raw - 2731.0f) / 10.0f;
    }
    /* Fallback */
    if(furi_hal_bq27220_is_present()) {
        uint16_t raw = furi_hal_bq27220_get_temperature_raw();
        return ((float)raw - 2731.0f) / 10.0f;
    }
    if(furi_hal_bq25896_is_present()) {
        return (float)furi_hal_bq25896_get_temperature_mc() / 1000.0f;
    }
    return 25.0f;
}

float furi_hal_power_get_usb_voltage(void) {
    if(furi_hal_bq25896_is_present()) {
        return (float)furi_hal_bq25896_get_vbus_voltage_mv() / 1000.0f;
    }
    furi_hal_power_refresh_sample();
    return furi_hal_power_is_usb_present() ? furi_hal_power.last_supply_voltage : 0.0f;
}

void furi_hal_power_enable_external_3_3v(void) {
}

void furi_hal_power_disable_external_3_3v(void) {
}

void furi_hal_power_suppress_charge_enter(void) {
    FURI_CRITICAL_ENTER();
    if(furi_hal_power.suppress_charge < UINT8_MAX) {
        furi_hal_power.suppress_charge++;
    }
    FURI_CRITICAL_EXIT();
}

void furi_hal_power_suppress_charge_exit(void) {
    FURI_CRITICAL_ENTER();
    if(furi_hal_power.suppress_charge > 0) {
        furi_hal_power.suppress_charge--;
    }
    FURI_CRITICAL_EXIT();
}

void furi_hal_power_info_get(PropertyValueCallback out, char sep, void* context) {
    furi_check(out);

    FuriString* key = furi_string_alloc();
    FuriString* value = furi_string_alloc();
    PropertyValueContext property_context = {
        .key = key,
        .value = value,
        .out = out,
        .sep = sep,
        .last = false,
        .context = context,
    };

    property_value_out(&property_context, NULL, 2, "format", "major", "2");
    property_value_out(&property_context, NULL, 2, "format", "minor", "0");
    property_value_out(&property_context, "%u", 2, "charge", "level", furi_hal_power_get_pct());
    property_value_out(
        &property_context,
        NULL,
        2,
        "charge",
        "state",
        furi_hal_power_is_charging() ?
            (furi_hal_power_is_charging_done() ? "charged" : "charging") :
            "discharging");
    property_value_out(
        &property_context,
        "%u",
        3,
        "charge",
        "voltage",
        "limit",
        (unsigned int)lroundf(furi_hal_power_get_battery_charge_voltage_limit() * 1000.0f));
    property_value_out(
        &property_context,
        "%u",
        2,
        "battery",
        "voltage",
        (unsigned int)lroundf(
            furi_hal_power_get_battery_voltage(FuriHalPowerICFuelGauge) * 1000.0f));
    property_value_out(
        &property_context,
        "%u",
        2,
        "battery",
        "health",
        furi_hal_power_get_bat_health_pct());
    property_context.last = true;
    property_value_out(
        &property_context,
        "%lu",
        2,
        "capacity",
        "remain",
        (unsigned long)furi_hal_power_get_battery_remaining_capacity());

    furi_string_free(key);
    furi_string_free(value);
}

void furi_hal_power_debug_get(PropertyValueCallback out, void* context) {
    furi_check(out);

    FuriString* key = furi_string_alloc();
    FuriString* value = furi_string_alloc();
    PropertyValueContext property_context = {
        .key = key,
        .value = value,
        .out = out,
        .sep = '.',
        .last = false,
        .context = context,
    };

    property_value_out(&property_context, NULL, 2, "format", "major", "1");
    property_value_out(&property_context, NULL, 2, "format", "minor", "0");
    property_value_out(
        &property_context,
        "%u",
        2,
        "adc",
        "gpio",
        (unsigned int)gpio_battery_sense.pin);
    property_value_out(
        &property_context,
        "%u",
        2,
        "adc",
        "ready",
        furi_hal_power_gauge_is_ok() ? 1U : 0U);
    property_value_out(
        &property_context,
        "%u",
        2,
        "supply",
        "mv",
        (unsigned int)lroundf(furi_hal_power.last_supply_voltage * 1000.0f));
    property_context.last = true;
    property_value_out(
        &property_context,
        "%u",
        2,
        "battery",
        "mv",
        (unsigned int)lroundf(furi_hal_power_get_estimated_battery_voltage() * 1000.0f));

    furi_string_free(key);
    furi_string_free(value);
}
