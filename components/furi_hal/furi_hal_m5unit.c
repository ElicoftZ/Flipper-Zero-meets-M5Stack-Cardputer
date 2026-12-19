/**
 * @file furi_hal_m5unit.c
 * M5Stack Unit / external-module registry and runtime readiness API.
 *
 * See furi_hal_m5unit.h for the design. Short version:
 *   - the EXTERNAL Grove/HY2.0-4P bus is ACK-probed at the default addresses of
 *     the M5Stack unit catalogue (extracted from the M5UnitUnified ecosystem,
 *     MIT (c) M5Stack: every `M5Unit-<NAME>` library declares its default
 *     address with M5_UNIT_COMPONENT_HPP_BUILDER(UnitX, 0xNN) or, in the older
 *     libraries, `#define XXX_I2C_ADDR 0xNN`),
 *   - the HAL that already owns a peripheral identifies the bare chip and
 *     reports it here (tier 2), so third-party CC1101/nRF24/NFC modules with no
 *     M5 product ID are still recognised,
 *   - the result is cached, so a query never fights the NFC driver for the bus.
 *
 * Bus acquisition follows furi_hal_infrared_detect_tx_output(): a bus that was
 * already installed by another owner (the NFC HAL) is reused and never deleted;
 * only a bus we installed ourselves is torn down again.
 */

#include <furi_hal_m5unit.h>
#include <furi_hal_infrared.h>
#include <furi_hal_nfc.h>
#include <furi_hal_subghz.h>

#include <furi.h>

#include <driver/gpio.h>
#include <driver/i2c.h>

#include BOARD_INCLUDE

#define TAG "M5Unit"

/* One probe per second at most: the Grove bus is shared with the NFC driver and
 * with the IR pin loopback, so a query must not turn into a bus storm. */
#define M5UNIT_CACHE_TTL_MS 1000
/* Timeout of an address-only (ACK) probe. A NAK on a healthy 100 kHz bus comes
 * back in well under a millisecond; the timeout only covers clock stretching. */
#define M5UNIT_PROBE_TIMEOUT_MS 5
/* A caller never waits longer than this for the registry lock. */
#define M5UNIT_LOCK_WAIT_MS 100
/* A tier-2 chip-identity report is trusted for this long. The owner (NFC HAL,
 * nRF24 probe) confirms whenever it runs; when it stops confirming - because the
 * module was unplugged - the claim expires instead of sticking forever. */
#define M5UNIT_REPORT_TTL_MS 10000
/* Consecutive probe timeouts after which the bus is considered wedged and the
 * probe is reported as inconclusive instead of stalling on every entry. */
#define M5UNIT_MAX_CONSECUTIVE_TIMEOUTS 4
/* Hard budget for one Grove sweep, so a marginal bus can never stall a caller. */
#define M5UNIT_SWEEP_BUDGET_MS 60

#define M5UNIT_BIT(unit) (1UL << (unsigned)(unit))

/* The external Grove connector, never the internal (keyboard/IMU) bus. */
#ifdef BOARD_NFC_I2C_PORT
#define M5UNIT_GROVE_PORT BOARD_NFC_I2C_PORT
#else
#define M5UNIT_GROVE_PORT I2C_NUM_1
#endif

#if defined(BOARD_PIN_CC1101_CSN)
#define M5UNIT_CC1101_CSN BOARD_PIN_CC1101_CSN
#else
#define M5UNIT_CC1101_CSN 0
#endif

#if defined(BOARD_PIN_NRF24_CSN)
#define M5UNIT_NRF24_CSN BOARD_PIN_NRF24_CSN
#else
#define M5UNIT_NRF24_CSN 0
#endif

/* clang-format off */
/*
 * The catalogue. Addresses are upstream defaults, not guesses; where several
 * models share an address the name column lists all of them because an address
 * alone cannot disambiguate (the chip identity probe can, and reports through
 * furi_hal_m5unit_report()).
 *
 * Grove I2C rows (bus FuriHalM5UnitBusI2c) are the ones the probe sweeps.
 */
static const FuriHalM5UnitDesc m5unit_registry[] = {
    /* ---- Grove I2C: 0x08 .. 0x77 ---- */
    {"Faces QWERTY (A003)",                                     FuriHalM5UnitKeyboard,  FuriHalM5UnitBusI2c, 0x08, true},
    {"AK8963 (DoF9 / DoF10)",                                   FuriHalM5UnitImu,       FuriHalM5UnitBusI2c, 0x0C, true},
    {"MAG3110",                                                 FuriHalM5UnitImu,       FuriHalM5UnitBusI2c, 0x0E, true},
    {"BMM150",                                                  FuriHalM5UnitImu,       FuriHalM5UnitBusI2c, 0x10, true},
    {"DualKmeter (M127)",                                       FuriHalM5UnitPower,     FuriHalM5UnitBusI2c, 0x11, true},
    {"BMM350",                                                  FuriHalM5UnitImu,       FuriHalM5UnitBusI2c, 0x14, true},
    {"Hbridge",                                                 FuriHalM5UnitActuator,  FuriHalM5UnitBusI2c, 0x20, true},
    {"QRCode",                                                  FuriHalM5UnitOther,     FuriHalM5UnitBusI2c, 0x21, true},
    {"Light / BH1750FVI (U021)",                                FuriHalM5UnitLight,     FuriHalM5UnitBusI2c, 0x23, true},
    {"PN532 NFC front-end",                                     FuriHalM5UnitNfc13M,    FuriHalM5UnitBusI2c, 0x24, false},
    {"8Servo",                                                  FuriHalM5UnitActuator,  FuriHalM5UnitBusI2c, 0x25, true},
    {"WeightI2C (U180) / Scales / MiniScales (U177)",            FuriHalM5UnitPower,     FuriHalM5UnitBusI2c, 0x26, true},
    {"RFID2 (U031-B) WS1850S / MFRC522",                        FuriHalM5UnitNfc13M,    FuriHalM5UnitBusI2c, 0x28, true},
    {"ToF VL53L0X/L1X (U010/U172) / Color TCS3472x (U009)",     FuriHalM5UnitDistance,  FuriHalM5UnitBusI2c, 0x29, true},
    {"DigiClock",                                               FuriHalM5UnitOther,     FuriHalM5UnitBusI2c, 0x30, true},
    {"DDS (U105)",                                              FuriHalM5UnitActuator,  FuriHalM5UnitBusI2c, 0x31, true},
    {"RTC RX8130 / Thermal2 (U149)",                            FuriHalM5UnitRtc,       FuriHalM5UnitBusI2c, 0x32, true},
    {"UnitID ATECC608B (U124)",                                 FuriHalM5UnitCrypto,    FuriHalM5UnitBusI2c, 0x35, true},
    {"Hat Yun (U070)",                                          FuriHalM5UnitEnv,       FuriHalM5UnitBusI2c, 0x38, true},
    {"Glass",                                                   FuriHalM5UnitOther,     FuriHalM5UnitBusI2c, 0x3D, true},
    {"SHT20 (ENV) / Encoder / Scroll",                          FuriHalM5UnitEnv,       FuriHalM5UnitBusI2c, 0x40, true},
    {"8Encoder / INA226-10A (U200)",                            FuriHalM5UnitPower,     FuriHalM5UnitBusI2c, 0x41, true},
    {"ACMeasure",                                               FuriHalM5UnitPower,     FuriHalM5UnitBusI2c, 0x42, true},
    {"8Angle",                                                  FuriHalM5UnitOther,     FuriHalM5UnitBusI2c, 0x43, true},
    {"SHT30 / SHT40 (ENV II / III / IV)",                       FuriHalM5UnitEnv,       FuriHalM5UnitBusI2c, 0x44, true},
    {"ExtIO2 (U011-B) / SHT4x secondary address",               FuriHalM5UnitActuator,  FuriHalM5UnitBusI2c, 0x45, true},
    {"ADS1100 / ADS1110 / Ameter (U086)",                       FuriHalM5UnitAnalog,    FuriHalM5UnitBusI2c, 0x48, true},
    {"Vmeter (U087)",                                           FuriHalM5UnitPower,     FuriHalM5UnitBusI2c, 0x49, true},
    /* 0x50 is shared by the NFC unit and the ACSSR relay: only the chip
     * identity probe (ST25R3916 id register) can tell them apart. */
    {"NFC (U216) ST25R3916 / ACSSR relay",                      FuriHalM5UnitNfc13M,    FuriHalM5UnitBusI2c, 0x50, true},
    {"RTC PCF8563 (U126)",                                      FuriHalM5UnitRtc,       FuriHalM5UnitBusI2c, 0x51, true},
    {"TimerPWR",                                                FuriHalM5UnitPower,     FuriHalM5UnitBusI2c, 0x56, true},
    {"Sonic (U098-B1) / RCWL9620 / MAX3010x (U029)",            FuriHalM5UnitDistance,  FuriHalM5UnitBusI2c, 0x57, true},
    {"SGP30",                                                   FuriHalM5UnitEnv,       FuriHalM5UnitBusI2c, 0x58, true},
    {"ExtEncoder / DAC2 GP8413",                                FuriHalM5UnitAnalog,    FuriHalM5UnitBusI2c, 0x59, true},
    {"NCIR2 (U150) / MLX90614 / STHS34PF80",                    FuriHalM5UnitThermo,    FuriHalM5UnitBusI2c, 0x5A, true},
    {"DHT12",                                                   FuriHalM5UnitEnv,       FuriHalM5UnitBusI2c, 0x5C, true},
    {"CardKB (U035-B) / CardKB2 (U215)",                        FuriHalM5UnitKeyboard,  FuriHalM5UnitBusI2c, 0x5F, true},
    {"DAC MCP4725 (U012)",                                      FuriHalM5UnitAnalog,    FuriHalM5UnitBusI2c, 0x60, true},
    {"PbHub (U041-B)",                                          FuriHalM5UnitHub,       FuriHalM5UnitBusI2c, 0x61, true},
    {"SCD40 (U103) / SCD41 (U104)",                             FuriHalM5UnitEnv,       FuriHalM5UnitBusI2c, 0x62, true},
    {"Joystick2",                                               FuriHalM5UnitOther,     FuriHalM5UnitBusI2c, 0x63, true},
    {"BLDC",                                                    FuriHalM5UnitActuator,  FuriHalM5UnitBusI2c, 0x65, true},
    {"KmeterISO (U133-V11)",                                    FuriHalM5UnitPower,     FuriHalM5UnitBusI2c, 0x66, true},
    {"MPU6050 / MPU6500 / MPU6886 / MPU9250",                   FuriHalM5UnitImu,       FuriHalM5UnitBusI2c, 0x68, true},
    {"BMI270 (DoF9 / DoF10)",                                   FuriHalM5UnitImu,       FuriHalM5UnitBusI2c, 0x69, true},
    {"SH200Q",                                                  FuriHalM5UnitImu,       FuriHalM5UnitBusI2c, 0x6C, true},
    {"Tab5 Keyboard (A164)",                                    FuriHalM5UnitKeyboard,  FuriHalM5UnitBusI2c, 0x6D, true},
    {"PaHub2 PCA9548A (U040-B) / QMP6988 (U169)",               FuriHalM5UnitHub,       FuriHalM5UnitBusI2c, 0x70, true},
    {"Gesture PAJ7620U2 (U127)",                                FuriHalM5UnitOther,     FuriHalM5UnitBusI2c, 0x73, true},
    {"BMP280 / SPA06 (ENV)",                                    FuriHalM5UnitEnv,       FuriHalM5UnitBusI2c, 0x76, true},
    {"BME688 (ENV Pro U169)",                                   FuriHalM5UnitEnv,       FuriHalM5UnitBusI2c, 0x77, true},

    /* ---- not on the Grove I2C bus: identified by the owning HAL, listed here
     * so the registry answers "what is plugged in" for the whole catalogue ---- */
    {"Cap CC1101 & NFC (U219) - ST25R3916 on SPI3",              FuriHalM5UnitNfc13M,    FuriHalM5UnitBusSpiSubghz, 6, true},
    {"CC1101 sub-GHz module",                                   FuriHalM5UnitSubghz,    FuriHalM5UnitBusSpiSubghz, M5UNIT_CC1101_CSN, false},
    {"nRF24L01+ 2.4 GHz module",                                FuriHalM5UnitNrf24,     FuriHalM5UnitBusSpiNrf24,  M5UNIT_NRF24_CSN, false},
    {"IR (U002) IR TX/RX unit",                                 FuriHalM5UnitIr,        FuriHalM5UnitBusGpioGrove, 0, true},
    {"GPS (ATGM336H/AT6668) - Cap LoRa or Grove UART",           FuriHalM5UnitGps,       FuriHalM5UnitBusUart, 0, false},
};
/* clang-format on */

/* Feature capabilities in the order furi_hal_m5unit_detect() prefers them when
 * more than one module answers (a Grove hub can expose several units). */
static const FuriHalM5Unit m5unit_priority[] = {
    FuriHalM5UnitNfc13M,
    FuriHalM5UnitSubghz,
    FuriHalM5UnitNrf24,
    FuriHalM5UnitIr,
    FuriHalM5UnitGps,
    FuriHalM5UnitRfid125K,
    FuriHalM5UnitKeyboard,
    FuriHalM5UnitHub,
    FuriHalM5UnitEnv,
    FuriHalM5UnitImu,
    FuriHalM5UnitDistance,
    FuriHalM5UnitLight,
    FuriHalM5UnitThermo,
    FuriHalM5UnitPower,
    FuriHalM5UnitRtc,
    FuriHalM5UnitCrypto,
    FuriHalM5UnitAnalog,
    FuriHalM5UnitActuator,
    FuriHalM5UnitOther,
};

static const char* const m5unit_names[] = {
    [FuriHalM5UnitNone] = "none",
    [FuriHalM5UnitUnknown] = "unknown device",
    [FuriHalM5UnitNfc13M] = "NFC 13.56 MHz",
    [FuriHalM5UnitRfid125K] = "RFID 125 kHz",
    [FuriHalM5UnitSubghz] = "Sub-GHz CC1101",
    [FuriHalM5UnitNrf24] = "nRF24 2.4 GHz",
    [FuriHalM5UnitIr] = "Infrared",
    [FuriHalM5UnitGps] = "GPS receiver",
    [FuriHalM5UnitKeyboard] = "Keyboard unit",
    [FuriHalM5UnitHub] = "Grove hub",
    [FuriHalM5UnitEnv] = "Environment sensor",
    [FuriHalM5UnitImu] = "Motion sensor",
    [FuriHalM5UnitDistance] = "Distance sensor",
    [FuriHalM5UnitLight] = "Light sensor",
    [FuriHalM5UnitThermo] = "Temperature sensor",
    [FuriHalM5UnitPower] = "Power meter",
    [FuriHalM5UnitRtc] = "RTC",
    [FuriHalM5UnitCrypto] = "Secure element",
    [FuriHalM5UnitAnalog] = "ADC / DAC",
    [FuriHalM5UnitActuator] = "Actuator",
    [FuriHalM5UnitOther] = "M5 unit",
};

/* ──────────────────────────── Cache ─────────────────────────────────────── */

static FuriMutex* m5unit_mutex = NULL;
static bool m5unit_cache_valid = false;
static bool m5unit_conclusive = false;
static bool m5unit_probing = false;
static uint32_t m5unit_cache_tick = 0;
/* Capabilities found by the last probe. */
static uint32_t m5unit_probed_mask = 0;
/* Capabilities reported by a tier-2 owner (NFC HAL, nRF24 probe, ...) with the
 * tick of the last confirmation. Kept apart so a probe that cannot look at that
 * bus does not erase them. */
static uint32_t m5unit_report_tick[FuriHalM5UnitMax];
static const char* m5unit_detected_name = NULL;

static uint32_t m5unit_effective_mask(void) {
    uint32_t mask = m5unit_probed_mask;
    uint32_t now = furi_get_tick();

    for(unsigned unit = 0; unit < FuriHalM5UnitMax; unit++) {
        uint32_t tick = m5unit_report_tick[unit];
        if(tick != 0 && (now - tick) < M5UNIT_REPORT_TTL_MS) {
            mask |= M5UNIT_BIT(unit);
        }
    }
    return mask;
}

/* ──────────────────────────── Grove I2C access ──────────────────────────── */

#if defined(BOARD_PIN_QWIIC_SDA) && defined(BOARD_PIN_QWIIC_SCL)

static i2c_config_t m5unit_grove_config(void) {
    i2c_config_t conf = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = BOARD_PIN_QWIIC_SDA,
        .scl_io_num = BOARD_PIN_QWIIC_SCL,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = 100000,
    };
    return conf;
}

/* Same acquisition rule as furi_hal_infrared_detect_tx_output() and
 * furi_hal_nfc's pn532_i2c_init():
 *   - i2c_driver_install() failing means the bus is already installed by
 *     another owner: reuse it and never delete it,
 *   - i2c_param_config() is applied in both cases because the IR probe may have
 *     left the Grove pins as plain GPIO. */
static bool m5unit_grove_bus_open(bool* we_installed) {
    i2c_config_t conf = m5unit_grove_config();

    *we_installed = (i2c_driver_install(M5UNIT_GROVE_PORT, conf.mode, 0, 0, 0) == ESP_OK);

    esp_err_t err = i2c_param_config(M5UNIT_GROVE_PORT, &conf);
    if(err != ESP_OK) {
        FURI_LOG_W(TAG, "Grove bus param_config failed: %s", esp_err_to_name(err));
        if(*we_installed) {
            i2c_driver_delete(M5UNIT_GROVE_PORT);
            *we_installed = false;
        }
        return false;
    }
    return true;
}

static void m5unit_grove_bus_close(void) {
    /* Only what we installed ourselves is torn down. */
    i2c_driver_delete(M5UNIT_GROVE_PORT);
}

/* Address-only (ACK) probe: START + address+W + STOP. More permissive than a
 * register read, so write-only units answer too, and it changes no state. */
static esp_err_t m5unit_grove_probe(uint8_t address) {
    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (uint8_t)(address << 1) | I2C_MASTER_WRITE, true);
    i2c_master_stop(cmd);
    esp_err_t err =
        i2c_master_cmd_begin(M5UNIT_GROVE_PORT, cmd, pdMS_TO_TICKS(M5UNIT_PROBE_TIMEOUT_MS));
    i2c_cmd_link_delete(cmd);
    return err;
}

/**
 * Hardware loopback probe for the M5Unit IR module on the Grove connector
 * (moved here from furi_hal_infrared_detect_tx_output() so the Grove port has a
 * single owner and a single cache).
 *
 * Grove SDA (G2) feeds the module's IR LED; Grove SCL (G1) is the TSOP receiver
 * output (active-LOW when it sees a 38 kHz carrier). Emit ~20 cycles of 38 kHz
 * on G2 and watch G1: if it pulls LOW the module is present.
 *
 * Only called when nothing answered on Grove I2C and no other driver owns the
 * bus, so reconfiguring G1/G2 as GPIO cannot corrupt an attached I2C device.
 */
static bool m5unit_grove_ir_loopback(void) {
    const gpio_num_t tx_gpio = (gpio_num_t)BOARD_PIN_QWIIC_SDA;
    const gpio_num_t rx_gpio = (gpio_num_t)BOARD_PIN_QWIIC_SCL;

    gpio_config_t tx_cfg = {
        .pin_bit_mask = (1ULL << tx_gpio),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&tx_cfg);

    gpio_config_t rx_cfg = {
        .pin_bit_mask = (1ULL << rx_gpio),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&rx_cfg);

    gpio_set_level(tx_gpio, 0);
    furi_delay_ms(2);

    bool module_detected = false;
    for(int i = 0; i < 20 && !module_detected; i++) {
        gpio_set_level(tx_gpio, 1);
        furi_delay_us(13); /* ~38 kHz half-period */
        gpio_set_level(tx_gpio, 0);
        furi_delay_us(13);
        if(gpio_get_level(rx_gpio) == 0) {
            module_detected = true;
        }
    }

    /* Restore both pins to Hi-Z so the RMT RX/TX HAL can reclaim them. */
    gpio_config_t restore_cfg = {
        .pin_bit_mask = (1ULL << tx_gpio) | (1ULL << rx_gpio),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&restore_cfg);

    return module_detected;
}

static void m5unit_sweep(
    uint32_t* mask,
    const char** name,
    uint8_t* found,
    bool* conclusive) {
    unsigned consecutive_timeouts = 0;
    uint32_t start = furi_get_tick();

    for(size_t i = 0; i < COUNT_OF(m5unit_registry); i++) {
        const FuriHalM5UnitDesc* entry = &m5unit_registry[i];
        if(entry->bus != FuriHalM5UnitBusI2c) continue;

        if((furi_get_tick() - start) >= M5UNIT_SWEEP_BUDGET_MS) {
            FURI_LOG_W(TAG, "Grove sweep budget exhausted, result is partial");
            *conclusive = false;
            break;
        }

        esp_err_t err = m5unit_grove_probe(entry->address);
        if(err == ESP_OK) {
            consecutive_timeouts = 0;
            *mask |= M5UNIT_BIT(entry->unit);
            (*found)++;
            if(*name == NULL) *name = entry->name;
            FURI_LOG_I(TAG, "0x%02X ACKs: %s", entry->address, entry->name);
        } else if(err == ESP_ERR_TIMEOUT) {
            /* Clock stretching or a shorted bus: stop instead of stalling on
             * every remaining entry, and tell callers the result is partial. */
            if(++consecutive_timeouts >= M5UNIT_MAX_CONSECUTIVE_TIMEOUTS) {
                FURI_LOG_W(TAG, "Grove bus not answering, probe aborted");
                *conclusive = false;
                break;
            }
        } else {
            consecutive_timeouts = 0;
        }
    }
}

#else /* no external Grove connector on this board */

static bool m5unit_grove_bus_open(bool* we_installed) {
    UNUSED(we_installed);
    return false;
}

static void m5unit_grove_bus_close(void) {}

static bool m5unit_grove_ir_loopback(void) {
    return false;
}

static void m5unit_sweep(uint32_t* mask, const char** name, uint8_t* found, bool* conclusive) {
    UNUSED(mask);
    UNUSED(name);
    UNUSED(found);
    UNUSED(conclusive);
}

#endif

/* ──────────────────────────── Probe ─────────────────────────────────────── */

static void m5unit_probe(void) {
    uint32_t mask = 0;
    const char* name = NULL;
    bool conclusive = true;
    uint8_t i2c_found = 0;

    /* Tier 2, sub-GHz radio: the SubGHz HAL owns that probe (CC1101 part number
     * 0x30 / version 0x31 on its own SPI bus) and is already rate limited, so
     * reuse it instead of opening a second SPI probe path. It also covers
     * third-party/custom CC1101 modules, which is the point of tier 2. */
    if(furi_hal_subghz_is_connected()) {
        mask |= M5UNIT_BIT(FuriHalM5UnitSubghz);
        name = "CC1101 sub-GHz module";
    }

    /* Tier 2, NFC: furi_hal_nfc owns the chip identity probe (PN532
     * GetFirmwareVersion, WS1850S version register, ST25R3916 id register).
     * While an application holds the HAL a card session may be running: do not
     * touch that bus, just report the capability the session established. */
    bool nfc_in_use = furi_hal_nfc_is_hal_busy();
    if(nfc_in_use) {
        mask |= M5UNIT_BIT(FuriHalM5UnitNfc13M);
        if(name == NULL) name = "NFC front-end";
    }

    bool we_installed = false;
    if(!nfc_in_use) {
        /* Tier 1: ACK sweep of the external Grove bus. */
        if(m5unit_grove_bus_open(&we_installed)) {
            if(furi_hal_nfc_is_hal_busy()) {
                /* TOCTOU: an NFC session began between the first busy check
                 * and opening the bus. Never interleave with a live card
                 * session on this bus - close what we installed, report the
                 * capability the session implies, and skip the sweep. */
                if(we_installed) m5unit_grove_bus_close();
                we_installed = false;
                mask |= M5UNIT_BIT(FuriHalM5UnitNfc13M);
                if(name == NULL) name = "NFC front-end";
            } else {
                m5unit_sweep(&mask, &name, &i2c_found, &conclusive);

            /* IR unit: GPIO loopback on the Grove pins. Only when nothing
             * answered on I2C and no IR transmission is running - the same
             * conditions the probe used when it lived in furi_hal_infrared.c,
             * because driving G2 while another chip sits on the bus would
             * corrupt that chip's traffic. */
            if(i2c_found == 0 && !furi_hal_infrared_is_busy()) {
                if(we_installed) {
                    m5unit_grove_bus_close();
                }
                if(m5unit_grove_ir_loopback()) {
                    mask |= M5UNIT_BIT(FuriHalM5UnitIr);
                    if(name == NULL) name = "IR (U002) TX/RX unit";
                    FURI_LOG_I(TAG, "M5Unit IR module detected on Grove (G2/G1)");
                }
                if(!we_installed) {
                    /* The bus belongs to the NFC HAL: the GPIO reconfiguration
                     * above dropped the I2C peripheral routing on G1/G2. Hand
                     * the pins back or the next NFC probe finds a dead bus.
                     * (Same restore the old in-place IR probe performed.) */
                    i2c_config_t conf = m5unit_grove_config();
                    i2c_param_config(M5UNIT_GROVE_PORT, &conf);
                }
            } else if(we_installed) {
                m5unit_grove_bus_close();
            }
        }
        } else {
            /* Could not even open the bus: never guess, let callers fall back
             * to their compile-time default. */
            conclusive = false;
        }
    }

    /* Short critical section, no bus access inside: wait for it so the probe
     * slot is always released again. */
    furi_check(furi_mutex_acquire(m5unit_mutex, FuriWaitForever) == FuriStatusOk);
    m5unit_probed_mask = mask;
    m5unit_conclusive = conclusive;
    m5unit_detected_name = name;
    m5unit_cache_valid = true;
    m5unit_cache_tick = furi_get_tick();
    m5unit_probing = false;
    furi_mutex_release(m5unit_mutex);
}

/** Refresh the cache when it is stale. Never probes twice concurrently and
 * never holds the registry lock while touching a bus (the NFC HAL reports into
 * this registry from inside its own probe). */
static void m5unit_refresh(void) {
    if(furi_mutex_acquire(m5unit_mutex, M5UNIT_LOCK_WAIT_MS) != FuriStatusOk) {
        /* Somebody else is busy with the registry: keep serving the cache. */
        return;
    }

    bool fresh = m5unit_cache_valid &&
                 (furi_get_tick() - m5unit_cache_tick) < M5UNIT_CACHE_TTL_MS;
    if(m5unit_probing || fresh) {
        furi_mutex_release(m5unit_mutex);
        return;
    }
    m5unit_probing = true;
    furi_mutex_release(m5unit_mutex);

    m5unit_probe();
}

/* ──────────────────────────── Public API ────────────────────────────────── */

void furi_hal_m5unit_init(void) {
    m5unit_mutex = furi_mutex_alloc(FuriMutexTypeNormal);
}

const FuriHalM5UnitDesc* furi_hal_m5unit_registry(size_t* count) {
    if(count) *count = COUNT_OF(m5unit_registry);
    return m5unit_registry;
}

const char* furi_hal_m5unit_name(FuriHalM5Unit unit) {
    if((unsigned)unit >= COUNT_OF(m5unit_names) || m5unit_names[unit] == NULL) {
        return "unknown";
    }
    return m5unit_names[unit];
}

FuriHalM5Unit furi_hal_m5unit_detect(void) {
    m5unit_refresh();

    uint32_t mask = 0;
    if(m5unit_mutex && furi_mutex_acquire(m5unit_mutex, M5UNIT_LOCK_WAIT_MS) == FuriStatusOk) {
        mask = m5unit_effective_mask();
        furi_mutex_release(m5unit_mutex);
    }

    for(size_t i = 0; i < COUNT_OF(m5unit_priority); i++) {
        if(mask & M5UNIT_BIT(m5unit_priority[i])) return m5unit_priority[i];
    }
    return FuriHalM5UnitNone;
}

bool furi_hal_m5unit_is_present(FuriHalM5Unit unit) {
    if(unit == FuriHalM5UnitNone || unit == FuriHalM5UnitUnknown) return false;
    if((unsigned)unit >= (unsigned)FuriHalM5UnitMax) return false;
    return (furi_hal_m5unit_get_present_mask() & M5UNIT_BIT(unit)) != 0;
}

uint32_t furi_hal_m5unit_get_present_mask(void) {
    m5unit_refresh();

    uint32_t mask = 0;
    if(m5unit_mutex && furi_mutex_acquire(m5unit_mutex, M5UNIT_LOCK_WAIT_MS) == FuriStatusOk) {
        mask = m5unit_effective_mask();
        furi_mutex_release(m5unit_mutex);
    }
    return mask;
}

const char* furi_hal_m5unit_get_detected_name(void) {
    m5unit_refresh();

    const char* name = NULL;
    if(m5unit_mutex && furi_mutex_acquire(m5unit_mutex, M5UNIT_LOCK_WAIT_MS) == FuriStatusOk) {
        name = m5unit_detected_name;
        furi_mutex_release(m5unit_mutex);
    }
    return name;
}

bool furi_hal_m5unit_is_conclusive(void) {
    m5unit_refresh();

    bool conclusive = false;
    if(m5unit_mutex && furi_mutex_acquire(m5unit_mutex, M5UNIT_LOCK_WAIT_MS) == FuriStatusOk) {
        conclusive = m5unit_conclusive;
        furi_mutex_release(m5unit_mutex);
    }
    return conclusive;
}

void furi_hal_m5unit_report(FuriHalM5Unit unit, bool present) {
    if((unsigned)unit >= (unsigned)FuriHalM5UnitMax || unit == FuriHalM5UnitNone) return;

    if(furi_mutex_acquire(m5unit_mutex, M5UNIT_LOCK_WAIT_MS) != FuriStatusOk) return;

    const bool was = m5unit_report_tick[unit] != 0;
    if(present) {
        m5unit_report_tick[unit] = furi_get_tick();
        if(m5unit_detected_name == NULL) {
            /* Keep the log honest about where the identity came from. */
            for(size_t i = 0; i < COUNT_OF(m5unit_registry); i++) {
                if(m5unit_registry[i].unit == unit) {
                    m5unit_detected_name = m5unit_registry[i].name;
                    break;
                }
            }
        }
        /* GPS refreshes its claim while NMEA runs; only log the transition. */
        if(!was) FURI_LOG_I(TAG, "%s reported present", furi_hal_m5unit_name(unit));
    } else {
        /* Withdraw the claim immediately, whichever tier established it. */
        m5unit_report_tick[unit] = 0;
        m5unit_probed_mask &= ~M5UNIT_BIT(unit);
        if(was) FURI_LOG_I(TAG, "%s reported absent", furi_hal_m5unit_name(unit));
    }
    furi_mutex_release(m5unit_mutex);
}

void furi_hal_m5unit_invalidate(void) {
    if(m5unit_mutex == NULL) return;
    if(furi_mutex_acquire(m5unit_mutex, M5UNIT_LOCK_WAIT_MS) != FuriStatusOk) return;
    m5unit_cache_valid = false;
    m5unit_cache_tick = 0;
    furi_mutex_release(m5unit_mutex);
}
