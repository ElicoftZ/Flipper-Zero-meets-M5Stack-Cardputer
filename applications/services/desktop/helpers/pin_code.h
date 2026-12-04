#pragma once

#include <stdint.h>
#include <stdbool.h>

#define DESKTOP_PIN_CODE_MIN_LEN (4)
#define DESKTOP_PIN_CODE_MAX_LEN (10)
#define DESKTOP_PASSWORD_MIN_LEN 4
#define DESKTOP_PASSWORD_MAX_LEN 32
#define DESKTOP_RECOVERY_CODE_LEN 6

typedef enum {
    DesktopRecoverySuccess,
    DesktopRecoveryWrongCode,
    DesktopRecoveryLimitReached,
    DesktopRecoveryStorageError,
} DesktopRecoveryResult;

typedef enum {
    DesktopCredentialNone,
    DesktopCredentialPassword,
    DesktopCredentialPin,
} DesktopTextCredential;

DesktopTextCredential desktop_text_credential_get(void);
bool desktop_text_credential_set(
    DesktopTextCredential type,
    const char* value,
    const char* recovery_code);
bool desktop_text_credential_check(const char* value);
bool desktop_text_credential_reset(void);
bool desktop_numeric_pin_valid(const char* value);
bool desktop_credential_required(void);
bool desktop_recovery_available(void);
void desktop_recovery_generate(char recovery_code[DESKTOP_RECOVERY_CODE_LEN + 1]);
DesktopRecoveryResult desktop_recovery_redeem(const char* value);

typedef struct {
    uint8_t data[DESKTOP_PIN_CODE_MAX_LEN];
    uint8_t length;
} DesktopPinCode;

bool desktop_pin_code_is_set(void);

bool desktop_pin_code_set(const DesktopPinCode* pin_code);

bool desktop_pin_code_reset(void);

bool desktop_pin_code_check(const DesktopPinCode* pin_code);

bool desktop_pin_code_is_equal(const DesktopPinCode* pin_code1, const DesktopPinCode* pin_code2);

void desktop_pin_lock_error_notify(void);

uint32_t desktop_pin_lock_get_fail_timeout(void);
