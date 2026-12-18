/*
 * ZeroFIDO
 * Copyright (C) 2026 Alex Stoyanov
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, version 3 or later.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

#include "../../zerofido_pin.h"

#include <string.h>

#include "../../zerofido_app_i.h"
#include "../internal.h"
#include "../store/state_store.h"

bool zf_pin_persist_state(Storage *storage, const ZfClientPinState *state) {
    return zf_pin_state_store_persist(storage, state);
}

static bool zf_pin_refresh_key_agreement(ZfP256KeyAgreementKey *key_agreement) {
    memset(key_agreement, 0, sizeof(*key_agreement));
    return zf_crypto_generate_key_agreement_key(key_agreement);
}

/*
 * Growing delay after consecutive PIN failures. The first three attempts of a
 * burst are free (the CTAP 3-try budget), then every further failure doubles
 * the wait until it caps at a minute. The delay is runtime-only: a restart
 * clears it, and each restart still earns only the single attempt below.
 */
static uint32_t zf_pin_retry_delay_for_stage(uint8_t stage) {
    if (stage <= 3U) {
        return 0U;
    }
    if (stage == 4U) {
        return 5000U;
    }
    if (stage == 5U) {
        return 15000U;
    }
    if (stage == 6U) {
        return 30000U;
    }
    return 60000U;
}

void zf_pin_clear_retry_delay(ZfClientPinState *state) {
    state->pin_retry_delay_until = 0U;
    state->pin_retry_backoff_stage = 0U;
}

static bool zf_pin_retry_delay_is_active(const ZfClientPinState *state) {
    if (!state || state->pin_retry_delay_until == 0U) {
        return false;
    }
    return (int32_t)(furi_get_tick() - state->pin_retry_delay_until) < 0;
}

void zf_pin_note_retry_failure(ZfClientPinState *state) {
    uint32_t delay_ms = 0U;

    if (state->pin_retry_backoff_stage < UINT8_MAX) {
        state->pin_retry_backoff_stage++;
    }
    delay_ms = zf_pin_retry_delay_for_stage(state->pin_retry_backoff_stage);
    state->pin_retry_delay_until = delay_ms ? furi_get_tick() + delay_ms : 0U;
}

void zf_pin_clear_auth_block_state(ZfClientPinState *state) {
    state->pin_consecutive_mismatches = 0;
    state->pin_auth_blocked = false;
}

static void zf_pin_force_runtime_block(ZfClientPinState *state) {
    state->pin_retries = 0;
    state->pin_consecutive_mismatches = 3;
    state->pin_auth_blocked = true;
    zf_pin_invalidate_token_state(state);
}

/*
 * Records a pinUvAuthParam mismatch. This does not decrement pin_retries, but
 * three consecutive mismatches enter PIN_AUTH_BLOCKED until explicit local
 * resume/restart handling clears the temporary throttle.
 */
uint8_t zf_pin_note_pin_auth_mismatch(Storage *storage, ZfClientPinState *state) {
    if (state->pin_consecutive_mismatches < UINT8_MAX) {
        state->pin_consecutive_mismatches++;
    }
    if (state->pin_consecutive_mismatches >= 3) {
        state->pin_auth_blocked = true;
    }

    /*
     * Fail closed when storage is degraded: keep the stricter in-memory mismatch and block
     * state even if persisting it does not succeed.
     */
    if (!zf_pin_persist_state(storage, state) && !zf_pin_state_store_fail_closed(storage, state)) {
        zf_pin_force_runtime_block(state);
    }

    return state->pin_auth_blocked ? ZF_CTAP_ERR_PIN_AUTH_BLOCKED : ZF_CTAP_ERR_PIN_AUTH_INVALID;
}

/*
 * Records a failed PIN-hash verification. This consumes one durable retry,
 * refreshes the key-agreement key per CTAP expectations, and fail-closes if the
 * stricter state cannot be persisted.
 */
uint8_t zf_pin_auth_failure(Storage *storage, ZfClientPinState *state) {
    ZfP256KeyAgreementKey next_key_agreement;

    if (state->pin_auth_blocked) {
        return ZF_CTAP_ERR_PIN_AUTH_BLOCKED;
    }
    if (!zf_pin_refresh_key_agreement(&next_key_agreement)) {
        return ZF_CTAP_ERR_OTHER;
    }
    state->key_agreement = next_key_agreement;
    zf_crypto_secure_zero(&next_key_agreement, sizeof(next_key_agreement));
    if (state->pin_retries > 0) {
        state->pin_retries--;
    }
    if (state->pin_consecutive_mismatches < UINT8_MAX) {
        state->pin_consecutive_mismatches++;
    }
    if (state->pin_consecutive_mismatches >= 3) {
        state->pin_auth_blocked = true;
    }
    zf_pin_note_retry_failure(state);

    /*
     * Preserve the stricter in-memory retry, block, and key-agreement state even if persistence
     * fails so degraded storage cannot reopen brute-force attempts during the running session.
     */
    if (!zf_pin_persist_state(storage, state) && !zf_pin_state_store_fail_closed(storage, state)) {
        zf_pin_force_runtime_block(state);
    }
    if (state->pin_retries == 0) {
        return ZF_CTAP_ERR_PIN_BLOCKED;
    }

    return state->pin_auth_blocked ? ZF_CTAP_ERR_PIN_AUTH_BLOCKED : ZF_CTAP_ERR_PIN_INVALID;
}

uint8_t zf_pin_auth_success(Storage *storage, ZfClientPinState *state) {
    uint8_t previous_pin_retries = state->pin_retries;
    uint8_t previous_pin_consecutive_mismatches = state->pin_consecutive_mismatches;
    bool previous_pin_auth_blocked = state->pin_auth_blocked;
    uint32_t previous_pin_retry_delay_until = state->pin_retry_delay_until;
    uint8_t previous_pin_retry_backoff_stage = state->pin_retry_backoff_stage;
    bool previous_pin_retry_window_used = state->pin_retry_window_used;

    state->pin_retries = ZF_PIN_RETRIES_MAX;
    zf_pin_clear_auth_block_state(state);
    zf_pin_clear_retry_delay(state);
    state->pin_retry_window_used = false;
    if (zf_pin_persist_state(storage, state)) {
        return ZF_CTAP_SUCCESS;
    }

    state->pin_retries = previous_pin_retries;
    state->pin_consecutive_mismatches = previous_pin_consecutive_mismatches;
    state->pin_auth_blocked = previous_pin_auth_blocked;
    state->pin_retry_delay_until = previous_pin_retry_delay_until;
    state->pin_retry_backoff_stage = previous_pin_retry_backoff_stage;
    state->pin_retry_window_used = previous_pin_retry_window_used;
    return ZF_CTAP_ERR_OTHER;
}

bool zerofido_pin_is_retry_blocked(const ZfClientPinState *state) {
    if (!state || !state->pin_set) {
        return false;
    }
    if (state->pin_auth_blocked) {
        return true;
    }
    if (zf_pin_retry_delay_is_active(state)) {
        return true;
    }
    return state->pin_retries == 0U && state->pin_retry_window_used;
}

uint32_t zerofido_pin_get_retry_delay_ms(const ZfClientPinState *state) {
    int32_t remaining = 0;

    if (!state || state->pin_retry_delay_until == 0U) {
        return 0U;
    }
    remaining = (int32_t)(state->pin_retry_delay_until - furi_get_tick());
    return remaining > 0 ? (uint32_t)remaining : 0U;
}

uint8_t zf_pin_verify_hash(Storage *storage, ZfClientPinState *state,
                           const uint8_t pin_hash[ZF_PIN_HASH_LEN]) {
    if (!state->pin_set) {
        return ZF_CTAP_ERR_PIN_NOT_SET;
    }
    if (state->pin_auth_blocked) {
        return ZF_CTAP_ERR_PIN_AUTH_BLOCKED;
    }
    if (zf_pin_retry_delay_is_active(state)) {
        return ZF_CTAP_ERR_PIN_AUTH_BLOCKED;
    }
    if (state->pin_retries == 0) {
        /*
         * The durable retry counter stays exhausted; one attempt per restart or
         * explicit local resume keeps a mistyped PIN from destroying the key.
         * The window is consumed before the comparison so a retry pump cannot
         * get more than one attempt out of a single restart.
         */
        if (state->pin_retry_window_used) {
            return ZF_CTAP_ERR_PIN_BLOCKED;
        }
        state->pin_retry_window_used = true;
    }
    if (!zf_crypto_constant_time_equal(pin_hash, state->pin_hash, ZF_PIN_HASH_LEN)) {
        return zf_pin_auth_failure(storage, state);
    }

    return zf_pin_auth_success(storage, state);
}

bool zerofido_pin_resume_auth_attempts(Storage *storage, ZfClientPinState *state) {
    uint8_t previous_pin_consecutive_mismatches = state->pin_consecutive_mismatches;
    bool previous_pin_auth_blocked = state->pin_auth_blocked;
    bool previous_pin_retry_window_used = state->pin_retry_window_used;

    if (!state->pin_set) {
        return false;
    }
    if (!state->pin_auth_blocked && state->pin_consecutive_mismatches == 0 &&
        !(state->pin_retries == 0U && state->pin_retry_window_used)) {
        return true;
    }

    /*
     * Stock external apps do not have an app-owned retained power-session primitive.
     * ZeroFIDO therefore persists PIN_AUTH_BLOCKED and clears it only through this
     * explicit local unblock ceremony instead of depending on fragile hidden firmware
     * state. This is deliberate, even though it is not literal CTAP power-cycle semantics.
     *
     * The same ceremony re-arms one attempt when the durable retry counter is
     * exhausted. The growing failure delay is kept: the ceremony clears the
     * block flag, not the wait, so a local operator still cannot use it for a
     * fast brute force.
     */
    zf_pin_clear_auth_block_state(state);
    state->pin_retry_window_used = false;
    if (zf_pin_persist_state(storage, state)) {
        return true;
    }

    state->pin_consecutive_mismatches = previous_pin_consecutive_mismatches;
    state->pin_auth_blocked = previous_pin_auth_blocked;
    state->pin_retry_window_used = previous_pin_retry_window_used;
    return false;
}
