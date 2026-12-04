/**
 * @file ble_types_compat.h
 * Minimal replacements for the Bluedroid common-API types the BLE apps store
 * and pass around (esp_bd_addr_t, esp_ble_addr_type_t, esp_bt_uuid_t).
 *
 * The Bluedroid host was replaced by NimBLE, and IDF no longer exposes
 * esp_bt_defs.h, but these plain types are still the app-facing storage
 * format throughout ble_spam/, ble_detector/ and nfc/chameleon/. The
 * definitions below are byte-compatible with the old esp_bt_defs.h ones, so
 * no call site changes.
 *
 * Byte order (same as Bluedroid):
 *  - esp_bd_addr_t is MSB-first: addr[0] is what scanners print first.
 *    NimBLE's ble_addr_t.val is LSB-first (val[5] is the MSB) — convert with
 *    ble_compat_addr_from_nimble().
 *  - esp_bt_uuid_t.uuid.uuid16 is the native 16-bit value (0x180A stays
 *    0x180A) and uuid.uuid128 is LITTLE-endian (reversed). NimBLE's
 *    ble_uuid128_t.value is MSB-first — convert with
 *    ble_compat_uuid_from_nimble().
 */
#pragma once

#include <stdint.h>
#include <string.h>

#include <host/ble_uuid.h>
#include <host/ble_hs.h>

#define ESP_BD_ADDR_LEN  6
#define ESP_UUID_LEN_16  2
#define ESP_UUID_LEN_32  4
#define ESP_UUID_LEN_128 16

typedef uint8_t esp_bd_addr_t[ESP_BD_ADDR_LEN];

typedef enum {
    BLE_ADDR_TYPE_PUBLIC     = 0x00,
    BLE_ADDR_TYPE_RANDOM     = 0x01,
    BLE_ADDR_TYPE_RPA_PUBLIC = 0x02,
    BLE_ADDR_TYPE_RPA_RANDOM = 0x03,
} esp_ble_addr_type_t;

typedef struct __attribute__((packed)) {
    uint16_t len;
    union {
        uint16_t uuid16;
        uint32_t uuid32;
        uint8_t uuid128[ESP_UUID_LEN_128];
    } uuid;
} esp_bt_uuid_t;

/** NimBLE ble_addr_t (LSB-first) -> esp_bd_addr_t (MSB-first). */
static inline void ble_compat_addr_from_nimble(esp_bd_addr_t out, const ble_addr_t* src) {
    for(int i = 0; i < 6; i++) out[i] = src->val[5 - i];
}

/** esp_bd_addr_t (MSB-first) -> NimBLE ble_addr_t (LSB-first). */
static inline void ble_compat_addr_to_nimble(ble_addr_t* out, const esp_bd_addr_t src) {
    out->type = BLE_ADDR_RANDOM;
    for(int i = 0; i < 6; i++) out->val[i] = src[5 - i];
}

/** NimBLE ble_uuid_any_t -> esp_bt_uuid_t (16-bit native, 128-bit reversed).
 *  (The GATT client callbacks deliver ble_uuid_any_t.) */
static inline void ble_compat_uuid_from_nimble(esp_bt_uuid_t* out, const ble_uuid_any_t* src) {
    const ble_uuid_t* u = &src->u;
    if(u->type == BLE_UUID_TYPE_16) {
        out->len = ESP_UUID_LEN_16;
        out->uuid.uuid16 = ((const ble_uuid16_t*)src)->value;
    } else if(u->type == BLE_UUID_TYPE_32) {
        out->len = ESP_UUID_LEN_32;
        out->uuid.uuid32 = ((const ble_uuid32_t*)u)->value;
    } else {
        out->len = ESP_UUID_LEN_128;
        const uint8_t* v = ((const ble_uuid128_t*)u)->value;
        for(int i = 0; i < 16; i++) out->uuid.uuid128[i] = v[15 - i];
    }
}
