#include "pin_code.h"

#include <furi_hal_rtc.h>
#include <esp_random.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/cmac.h>
#include <nvs.h>

#include <furi.h>
#include <notification/notification_messages.h>

#define DESKTOP_PIN_CODE_DIGIT_BIT_WIDTH (2)
#define DESKTOP_PIN_CODE_LENGTH_OFFSET   (28)

typedef struct {
    uint8_t salt[16];
    uint8_t hash[32];
} DesktopPassword;

static bool desktop_credential_load(const char* key, DesktopPassword* password) {
    nvs_handle_t nvs;
    if(nvs_open("desktop_lock", NVS_READONLY, &nvs) != ESP_OK) return false;
    size_t size = sizeof(*password);
    const bool loaded =
        nvs_get_blob(nvs, key, password, &size) == ESP_OK && size == sizeof(*password);
    nvs_close(nvs);
    return loaded;
}

static bool desktop_password_hash(
    const char* password,
    const DesktopPassword* record,
    uint8_t* hash) {
    const size_t length = strlen(password);
    return length >= DESKTOP_PASSWORD_MIN_LEN && length <= DESKTOP_PASSWORD_MAX_LEN &&
           mbedtls_pkcs5_pbkdf2_hmac_ext(
               MBEDTLS_MD_SHA256,
               (const uint8_t*)password,
               length,
               record->salt,
               sizeof(record->salt),
               12000,
               sizeof(record->hash),
               hash) == 0;
}

static bool desktop_credential_set(const char* key, const char* password) {
    DesktopPassword record;
    esp_fill_random(record.salt, sizeof(record.salt));
    if(!desktop_password_hash(password, &record, record.hash)) return false;
    nvs_handle_t nvs;
    if(nvs_open("desktop_lock", NVS_READWRITE, &nvs) != ESP_OK) return false;
    const bool saved =
        nvs_set_blob(nvs, key, &record, sizeof(record)) == ESP_OK &&
        nvs_commit(nvs) == ESP_OK;
    nvs_close(nvs);
    return saved;
}

static bool desktop_credential_check(const DesktopPassword* record, const char* password) {
    uint8_t hash[sizeof(record->hash)];
    if(!desktop_password_hash(password, record, hash)) {
        return false;
    }
    unsigned difference = 0;
    for(size_t i = 0; i < sizeof(hash); i++) {
        difference |= hash[i] ^ record->hash[i];
    }
    return difference == 0;
}

static bool desktop_credential_reset(const char* key) {
    nvs_handle_t nvs;
    if(nvs_open("desktop_lock", NVS_READWRITE, &nvs) != ESP_OK) return false;
    const esp_err_t result = nvs_erase_key(nvs, key);
    const bool removed =
        result == ESP_ERR_NVS_NOT_FOUND || (result == ESP_OK && nvs_commit(nvs) == ESP_OK);
    nvs_close(nvs);
    return removed;
}

typedef struct {
    DesktopPassword data;
    uint8_t type;
    uint8_t recovery_key[16];
    uint8_t recovery_tag[16];
    uint8_t recovery_failures;
} DesktopTextCredentialRecord;

static DesktopTextCredential
    desktop_text_credential_load(DesktopTextCredentialRecord* record, bool* recovery_enabled) {
    if(recovery_enabled) *recovery_enabled = false;
    nvs_handle_t nvs;
    if(nvs_open("desktop_lock", NVS_READONLY, &nvs) != ESP_OK) return DesktopCredentialNone;
    size_t size = sizeof(*record);
    const esp_err_t result = nvs_get_blob(nvs, "password", record, &size);
    nvs_close(nvs);
    if(result != ESP_OK) return DesktopCredentialNone;
    /* The original password record contained only the salt and hash. */
    if(size == sizeof(record->data)) return DesktopCredentialPassword;
    if(size != sizeof(*record) && size != offsetof(DesktopTextCredentialRecord, recovery_key)) {
        return DesktopCredentialNone;
    }
    if(record->type == DesktopCredentialPassword || record->type == DesktopCredentialPin) {
        if(recovery_enabled) *recovery_enabled = size == sizeof(*record);
        return record->type;
    }
    return DesktopCredentialNone;
}

DesktopTextCredential desktop_text_credential_get(void) {
    DesktopTextCredentialRecord record;
    return desktop_text_credential_load(&record, NULL);
}

bool desktop_numeric_pin_valid(const char* value) {
    const size_t length = strlen(value);
    if(length < DESKTOP_PIN_CODE_MIN_LEN || length > DESKTOP_PIN_CODE_MAX_LEN) return false;
    for(size_t i = 0; i < length; i++) {
        if(value[i] < '0' || value[i] > '9') return false;
    }
    return true;
}

static bool desktop_recovery_tag(
    const DesktopTextCredentialRecord* record,
    const char* code,
    uint8_t* tag) {
    uint8_t derived[sizeof(record->data.hash)];
    return desktop_password_hash(code, &record->data, derived) &&
           mbedtls_cipher_cmac(
               mbedtls_cipher_info_from_type(MBEDTLS_CIPHER_AES_128_ECB),
               record->recovery_key,
               sizeof(record->recovery_key) * 8,
               derived,
               sizeof(derived),
               tag) == 0;
}

static char desktop_recovery_random_char(char start, unsigned count) {
    const uint32_t limit = UINT32_MAX - UINT32_MAX % count;
    uint32_t sample;
    do {
        sample = esp_random();
    } while(sample >= limit);
    return start + sample % count;
}

void desktop_recovery_generate(char recovery_code[DESKTOP_RECOVERY_CODE_LEN + 1]) {
    for(size_t i = 0; i < 3; i++) {
        recovery_code[i] = desktop_recovery_random_char('A', 26);
        recovery_code[i + 3] = desktop_recovery_random_char('0', 10);
    }
    recovery_code[DESKTOP_RECOVERY_CODE_LEN] = '\0';
}

static bool desktop_recovery_normalize(const char* value, char* code) {
    if(strlen(value) != DESKTOP_RECOVERY_CODE_LEN) return false;
    for(size_t i = 0; i < DESKTOP_RECOVERY_CODE_LEN; i++) {
        char c = value[i];
        if(i < 3 && c >= 'a' && c <= 'z') c -= 'a' - 'A';
        if(i < 3 ? (c < 'A' || c > 'Z') : (c < '0' || c > '9')) return false;
        code[i] = c;
    }
    code[DESKTOP_RECOVERY_CODE_LEN] = '\0';
    return true;
}

static bool desktop_text_record_save(const DesktopTextCredentialRecord* record) {
    nvs_handle_t nvs;
    if(nvs_open("desktop_lock", NVS_READWRITE, &nvs) != ESP_OK) return false;
    const bool saved =
        nvs_set_blob(nvs, "password", record, sizeof(*record)) == ESP_OK &&
        nvs_commit(nvs) == ESP_OK;
    nvs_close(nvs);
    return saved;
}

bool desktop_text_credential_set(
    DesktopTextCredential type,
    const char* value,
    const char* recovery_code) {
    if(type != DesktopCredentialPassword &&
       (type != DesktopCredentialPin || !desktop_numeric_pin_valid(value))) return false;
    char code[DESKTOP_RECOVERY_CODE_LEN + 1];
    if(!desktop_recovery_normalize(recovery_code, code)) return false;
    DesktopTextCredentialRecord record = {.type = type};
    esp_fill_random(record.data.salt, sizeof(record.data.salt));
    if(!desktop_password_hash(value, &record.data, record.data.hash)) return false;
    esp_fill_random(record.recovery_key, sizeof(record.recovery_key));
    return desktop_recovery_tag(&record, code, record.recovery_tag) &&
           desktop_text_record_save(&record);
}

bool desktop_text_credential_check(const char* value) {
    DesktopTextCredentialRecord record;
    const DesktopTextCredential type = desktop_text_credential_load(&record, NULL);
    return type != DesktopCredentialNone &&
           (type != DesktopCredentialPin || desktop_numeric_pin_valid(value)) &&
           desktop_credential_check(&record.data, value);
}

bool desktop_text_credential_reset(void) {
    return desktop_credential_reset("password");
}

bool desktop_credential_required(void) {
    return desktop_text_credential_get() != DesktopCredentialNone || desktop_pin_code_is_set();
}

bool desktop_recovery_available(void) {
    DesktopTextCredentialRecord record;
    bool enabled;
    desktop_text_credential_load(&record, &enabled);
    return enabled;
}

#define DESKTOP_RECOVERY_MAX_FAILURES 10

DesktopRecoveryResult desktop_recovery_redeem(const char* value) {
    DesktopTextCredentialRecord record;
    bool enabled;
    desktop_text_credential_load(&record, &enabled);
    if(!enabled) return DesktopRecoveryStorageError;
    if(record.recovery_failures >= DESKTOP_RECOVERY_MAX_FAILURES) {
        return DesktopRecoveryLimitReached;
    }

    char code[DESKTOP_RECOVERY_CODE_LEN + 1];
    if(desktop_recovery_normalize(value, code)) {
        uint8_t tag[sizeof(record.recovery_tag)];
        if(!desktop_recovery_tag(&record, code, tag)) return DesktopRecoveryStorageError;
        unsigned difference = 0;
        for(size_t i = 0; i < sizeof(tag); i++) {
            difference |= tag[i] ^ record.recovery_tag[i];
        }
        if(difference == 0) {
            return desktop_text_credential_reset() ? DesktopRecoverySuccess :
                                                     DesktopRecoveryStorageError;
        }
    }
    record.recovery_failures++;
    if(!desktop_text_record_save(&record)) return DesktopRecoveryStorageError;
    return record.recovery_failures >= DESKTOP_RECOVERY_MAX_FAILURES ?
               DesktopRecoveryLimitReached :
               DesktopRecoveryWrongCode;
}

static const NotificationSequence sequence_pin_fail = {
    &message_display_backlight_on,

    &message_red_255,
    &message_vibro_on,
    &message_delay_100,
    &message_vibro_off,
    &message_red_0,

    &message_delay_250,

    &message_red_255,
    &message_vibro_on,
    &message_delay_100,
    &message_vibro_off,
    &message_red_0,
    NULL,
};

static const uint8_t desktop_helpers_fails_timeout[] = {
    0,
    0,
    0,
    0,
    30,
    60,
    90,
    120,
    150,
    180,
    /* +60 for every next fail */
};

static uint32_t desktop_pin_code_pack(const DesktopPinCode* pin_code) {
    furi_check(pin_code);
    furi_check(pin_code->length <= sizeof(pin_code->data));

    uint32_t reg_value = 0;

    for(uint8_t i = 0; i < pin_code->length; ++i) {
        furi_check(pin_code->data[i] < (1 << DESKTOP_PIN_CODE_DIGIT_BIT_WIDTH));
        reg_value |= (uint32_t)pin_code->data[i] << (i * DESKTOP_PIN_CODE_DIGIT_BIT_WIDTH);
    }

    reg_value |= (uint32_t)pin_code->length << DESKTOP_PIN_CODE_LENGTH_OFFSET;

    return reg_value;
}

bool desktop_pin_code_is_set(void) {
    DesktopPassword record;
    if(desktop_credential_load("arrow_pin", &record)) return true;
    uint8_t length = furi_hal_rtc_get_pin_value() >> DESKTOP_PIN_CODE_LENGTH_OFFSET;
    return length >= DESKTOP_PIN_CODE_MIN_LEN && length <= DESKTOP_PIN_CODE_MAX_LEN;
}

static void desktop_pin_code_to_string(const DesktopPinCode* pin_code, char* out) {
    furi_check(pin_code->length <= DESKTOP_PIN_CODE_MAX_LEN);
    for(uint8_t i = 0; i < pin_code->length; i++) {
        out[i] = '0' + pin_code->data[i];
    }
    out[pin_code->length] = '\0';
}

bool desktop_pin_code_set(const DesktopPinCode* pin_code) {
    char value[DESKTOP_PIN_CODE_MAX_LEN + 1];
    desktop_pin_code_to_string(pin_code, value);
    if(!desktop_credential_set("arrow_pin", value)) return false;
    furi_hal_rtc_set_pin_value(0);
    return true;
}

bool desktop_pin_code_reset(void) {
    if(!desktop_credential_reset("arrow_pin")) return false;
    furi_hal_rtc_set_pin_value(0);
    return true;
}

bool desktop_pin_code_check(const DesktopPinCode* pin_code) {
    DesktopPassword record;
    if(desktop_credential_load("arrow_pin", &record)) {
        char value[DESKTOP_PIN_CODE_MAX_LEN + 1];
        desktop_pin_code_to_string(pin_code, value);
        return desktop_credential_check(&record, value);
    }
    return furi_hal_rtc_get_pin_value() == desktop_pin_code_pack(pin_code);
}

bool desktop_pin_code_is_equal(const DesktopPinCode* pin_code1, const DesktopPinCode* pin_code2) {
    furi_check(pin_code1);
    furi_check(pin_code1->length <= sizeof(pin_code1->data));
    furi_check(pin_code2);
    furi_check(pin_code2->length <= sizeof(pin_code2->data));

    return pin_code1->length == pin_code2->length &&
           memcmp(pin_code1->data, pin_code2->data, pin_code1->length) == 0;
}

void desktop_pin_lock_error_notify(void) {
    NotificationApp* notification = furi_record_open(RECORD_NOTIFICATION);
    notification_message(notification, &sequence_pin_fail);
    furi_record_close(RECORD_NOTIFICATION);
}

uint32_t desktop_pin_lock_get_fail_timeout(void) {
    uint32_t pin_fails = furi_hal_rtc_get_pin_fails();
    uint32_t pin_timeout = 0;
    uint32_t max_index = COUNT_OF(desktop_helpers_fails_timeout) - 1;
    if(pin_fails <= max_index) {
        pin_timeout = desktop_helpers_fails_timeout[pin_fails];
    } else {
        pin_timeout = desktop_helpers_fails_timeout[max_index] + (pin_fails - max_index) * 60;
    }

    return pin_timeout;
}
