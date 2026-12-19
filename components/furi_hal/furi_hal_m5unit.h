/**
 * @file furi_hal_m5unit.h
 * M5Stack Unit / external-module registry and runtime readiness API.
 *
 * Why this exists: feature availability used to be a compile-time decision
 * (BOARD_HAS_NFC, BOARD_HAS_RFID, BOARD_HAS_SUBGHZ ...). This HAL makes it a
 * runtime property of whatever is physically plugged in, so firmware features
 * unlock themselves when a module is attached and disappear when it is removed.
 *
 * Two detection tiers:
 *   1. Vendor/product: ACK-probe the EXTERNAL Grove/HY2.0-4P I2C bus at the
 *      default addresses declared by the M5Stack unit libraries
 *      (M5UnitUnified ecosystem: `M5_UNIT_COMPONENT_HPP_BUILDER(UnitX, 0xNN)`
 *      and the older `#define XXX_I2C_ADDR 0xNN`), resolve to a capability.
 *   2. Chip identity: the HAL that already owns a bus/peripheral identifies the
 *      bare chip (SubGHz HAL: CC1101 part/version; NFC HAL: PN532
 *      GetFirmwareVersion, WS1850S version, ST25R3916 id; nRF24 app probe for
 *      2.4 GHz). Those owners report their verdict here through
 *      furi_hal_m5unit_report(), so third-party/custom modules that share no M5
 *      product ID are still recognised as "a CC1101"/"an nRF24"/"an NFC
 *      front-end".
 *
 * IMPORTANT: only the external Grove bus (BOARD_NFC_I2C_PORT, else I2C_NUM_1,
 * i.e. GPIO2/GPIO1 on the Cardputer-ADV) is ever probed. The internal bus
 * (I2C_NUM_0, GPIO8/GPIO9) carries the TCA8418 keyboard controller and the IMU
 * and is never touched here.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Capability class of the module attached to the board.
 *
 * The first group unlocks a firmware feature; the second group is only
 * reported (recognised, named, logged) because the firmware has no feature
 * that would gate on it yet.
 */
typedef enum {
    FuriHalM5UnitNone = 0,
    FuriHalM5UnitUnknown, /**< something answered but is not in the catalogue */

    /* ---- capability that unlocks firmware features ---- */
    FuriHalM5UnitNfc13M, /**< 13.56 MHz NFC front-end: PN532, WS1850S/MFRC522, ST25R3916 */
    FuriHalM5UnitRfid125K, /**< 125 kHz LF reader (third-party only: no M5 unit does 125 kHz) */
    FuriHalM5UnitSubghz, /**< CC1101 sub-GHz radio on the EXT SPI bus */
    FuriHalM5UnitNrf24, /**< nRF24L01+ 2.4 GHz radio on the EXT SPI bus */
    FuriHalM5UnitIr, /**< IR TX/RX unit on the Grove connector */
    FuriHalM5UnitGps, /**< GNSS receiver: Cap LoRa GNSS on header UART or Grove UART unit */

    /* ---- catalogue capability (recognised, no feature gate yet) ---- */
    FuriHalM5UnitKeyboard, /**< Grove keyboard unit (CardKB, Faces QWERTY, Tab5 KB) */
    FuriHalM5UnitHub, /**< Grove hub / expander (PaHub2, PbHub) */
    FuriHalM5UnitEnv, /**< environmental sensor (temperature/humidity/pressure/gas) */
    FuriHalM5UnitImu, /**< motion sensor (IMU, magnetometer) */
    FuriHalM5UnitDistance, /**< distance sensor (ToF, ultrasonic, reflective) */
    FuriHalM5UnitLight, /**< light / colour sensor */
    FuriHalM5UnitThermo, /**< temperature sensor / thermal camera */
    FuriHalM5UnitPower, /**< power meter, energy meter, scales */
    FuriHalM5UnitRtc, /**< real time clock */
    FuriHalM5UnitCrypto, /**< secure element / fingerprint reader */
    FuriHalM5UnitAnalog, /**< ADC / DAC */
    FuriHalM5UnitActuator, /**< relay, servo, motor, RGB, DDS, digital I/O */
    FuriHalM5UnitOther, /**< recognised M5 unit without a Flipper capability */

    FuriHalM5UnitMax,
} FuriHalM5Unit;

/** Physical connection used by a registry entry. */
typedef enum {
    FuriHalM5UnitBusI2c, /**< external Grove/HY2.0-4P I2C (GPIO2= SDA, GPIO1= SCL) */
    FuriHalM5UnitBusSpiSubghz, /**< EXT SPI bus, CC1101 chip select */
    FuriHalM5UnitBusSpiNrf24, /**< EXT SPI bus, nRF24L01+ chip select */
    FuriHalM5UnitBusGpioGrove, /**< Grove G1/G2 driven as GPIO (IR unit loopback) */
    FuriHalM5UnitBusUart, /**< external UART: Cap LoRa GNSS G15/G13 or Grove UART G2/G1 */
} FuriHalM5UnitBus;

/** One registry row: a catalogue entry that a probe can resolve to a capability. */
typedef struct {
    /** Model name(s) the upstream libraries map to this address/CS. Several
     * units legitimately share an address, so this is a candidate list. */
    const char* name;
    FuriHalM5Unit unit; /**< capability this entry provides */
    FuriHalM5UnitBus bus;
    /** I2C 7-bit address, or chip-select GPIO number on a SPI bus, 0 = none. */
    uint8_t address;
    /** true: first-party M5Stack product; false: bare chip / third-party module. */
    bool first_party;
} FuriHalM5UnitDesc;

/** Initialize the registry during HAL startup, before module probes. */
void furi_hal_m5unit_init(void);

/** The whole catalogue, for diagnostics / a future "what is on my port" screen. */
const FuriHalM5UnitDesc* furi_hal_m5unit_registry(size_t* count);

/** Human readable name of a capability. Never NULL. */
const char* furi_hal_m5unit_name(FuriHalM5Unit unit);

/**
 * Identify the module attached to the board.
 *
 * The result is cached: the shared Grove bus is probed at most once per second,
 * never from an IRQ and never while an IR transmission is in progress. Returns
 * FuriHalM5UnitNone when nothing is recognised.
 */
FuriHalM5Unit furi_hal_m5unit_detect(void);

/** Whether @p unit (a capability) is currently available. Uses the same cache. */
bool furi_hal_m5unit_is_present(FuriHalM5Unit unit);

/** Bitmask of every FuriHalM5Unit detected in the last probe (bit = enum value). */
uint32_t furi_hal_m5unit_get_present_mask(void);

/** Concrete model string of the last probe, or NULL when nothing answered.
 * Valid until the next probe (the string is static, only the pointer moves). */
const char* furi_hal_m5unit_get_detected_name(void);

/** True when the last probe ran to completion. False means "inconclusive"
 * (bus owned by someone else, probe aborted, or nothing could be looked at),
 * and callers must fall back to their compile-time BOARD_HAS_* default. */
bool furi_hal_m5unit_is_conclusive(void);

/** Report a chip-identity verdict from the HAL that owns the bus.
 * Used by the SubGHz/NFC/nRF24 owners so tier-2 identity feeds the registry
 * without a second probe implementation. Never probes, never blocks. */
void furi_hal_m5unit_report(FuriHalM5Unit unit, bool present);

/** Drop the cache so the next query re-probes (e.g. after a hot-unplug event). */
void furi_hal_m5unit_invalidate(void);

#ifdef __cplusplus
}
#endif
