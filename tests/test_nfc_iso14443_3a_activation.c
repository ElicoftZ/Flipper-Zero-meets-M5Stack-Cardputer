/**
 * @file test_nfc_iso14443_3a_activation.c
 * @brief Host-side proof for the ISO14443-3A activation state machine.
 *
 * The real components/nfc/protocols/iso14443_3a/iso14443_3a_poller_i.c is
 * compiled unmodified against a scripted PICC: every frame the poller emits is
 * decoded and checked against ISO/IEC 14443-3 (SEL/NVB, UID cascade layout,
 * BCC, CRC_A, HLTA), and every answer is a recorded byte stream - good and
 * deliberately damaged. The test asserts the same decisions the poller makes
 * on the coil: the UID bytes and length, the SAK, the ATQA, and which
 * activation step reported the failure.
 *
 * No hardware, no furi, no FreeRTOS: see tests/host/nfc_shim/.
 *
 * Build and run: tests/run_nfc_activation_test.cmd
 */

#include "iso14443_3a_poller_i.h"

#include <furi.h> /* host shim */

#include "nfc/helpers/iso14443_crc.h"

#include <stdio.h>
#include <stdarg.h>
#include <string.h>

/* ───────────────────────────── host furi shim ───────────────────────────── */

void host_furi_check_failed(const char* expr, const char* file, int line) {
    printf("  !! furi_check failed: %s (%s:%d)\n", expr, file, line);
    fflush(stdout);
    exit(2);
}

void host_furi_log(char level, const char* tag, const char* fmt, ...) {
    va_list args;
    printf("     [%c] %-14s ", level, tag);
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    printf("\n");
}

/* ───────────────────────────── scripted PICC ────────────────────────────── */

typedef enum {
    PiccStateIdle, /**< Answers REQA and WUPA. */
    PiccStateReady, /**< Answered ATQA: answers the anticollision frame. */
    PiccStateActive, /**< Selected: ignores REQA and WUPA, only HLTA lands. */
    PiccStateHalt, /**< Halted: answers WUPA only. */
} PiccState;

typedef enum {
    FaultNone,
    FaultNoCard, /**< Field on, nothing on the coil. */
    FaultFrontEndDead, /**< The reader itself does not answer. */
    FaultAtqaShort, /**< ATQA truncated to one byte. */
    FaultSddShort, /**< Anticollision answer truncated to four bytes. */
    FaultSddBadBcc, /**< Anticollision answer with a corrupted BCC. */
    FaultSakBadCrc, /**< SAK answer with a corrupted CRC_A. */
    FaultCascadeForever, /**< SAK keeps asking for another level. */
    FaultCascadeWithoutCt, /**< SAK asks for another level, UID has no CT. */
} Fault;

typedef struct {
    uint8_t uid[ISO14443_3A_MAX_UID_SIZE];
    uint8_t uid_len;
    uint8_t atqa[2];
    uint8_t sak;
    PiccState state;
    Fault fault;
} FakePicc;

static FakePicc g_picc;

#define FRAME_LOG_MAX (24)
static char g_frames[FRAME_LOG_MAX][64];
static int g_frame_count;
static int g_bad_frames; /**< Frames the poller emitted wrongly. */

static void frame_log(const char* fmt, ...) {
    if(g_frame_count >= FRAME_LOG_MAX) return;
    va_list args;
    va_start(args, fmt);
    vsnprintf(g_frames[g_frame_count], sizeof(g_frames[0]), fmt, args);
    va_end(args);
    g_frame_count++;
}

static void picc_reset(Fault fault, const uint8_t* uid, uint8_t uid_len, uint8_t sak) {
    memset(&g_picc, 0, sizeof(g_picc));
    memcpy(g_picc.uid, uid, uid_len);
    g_picc.uid_len = uid_len;
    g_picc.atqa[0] = 0x04; /* single/double/triple size bits live in ATQA[0] */
    g_picc.atqa[1] = 0x00;
    g_picc.sak = sak;
    g_picc.state = PiccStateIdle;
    g_picc.fault = fault;
    g_frame_count = 0;
    g_bad_frames = 0;
}

/* ISO/IEC 14443-3 6.1.1: the UID field of a cascade level is four bytes. The
 * first is the cascade tag CT (0x88) unless this is the last level. */
static int picc_cascade_levels(void) {
    if(g_picc.uid_len <= ISO14443_3A_UID_4_BYTES) return 1;
    if(g_picc.uid_len <= ISO14443_3A_UID_7_BYTES) return 2;
    return 3;
}

static void picc_level_uid(int level, uint8_t out[4]) {
    const int levels = picc_cascade_levels();
    /* FaultCascadeForever: every level answers with a cascade tag and asks for
     * another one, so the poller has to stop on its own depth bound. */
    if(g_picc.fault == FaultCascadeForever || level < levels - 1) {
        out[0] = ISO14443_3A_POLLER_SDD_CL;
        out[1] = g_picc.uid[(level * 3 + 0) % g_picc.uid_len];
        out[2] = g_picc.uid[(level * 3 + 1) % g_picc.uid_len];
        out[3] = g_picc.uid[(level * 3 + 2) % g_picc.uid_len];
    } else {
        out[0] = g_picc.uid[level * 3 + 0];
        out[1] = g_picc.uid[level * 3 + 1];
        out[2] = g_picc.uid[level * 3 + 2];
        out[3] = g_picc.uid[level * 3 + 3];
    }
}

static uint8_t picc_level_sak(int level) {
    const int levels = picc_cascade_levels();
    return (level < levels - 1) ? (uint8_t)(g_picc.sak | ISO14443_3A_SAK_CASCADE) : g_picc.sak;
}

static void picc_crc_a(uint8_t* data, size_t len) {
    BitBuffer* buf = bit_buffer_alloc(16);
    bit_buffer_copy_bytes(buf, data, len);
    iso14443_crc_append(Iso14443CrcTypeA, buf);
    bit_buffer_write_bytes(buf, data, len + sizeof(uint16_t));
    bit_buffer_free(buf);
}

static void picc_respond(BitBuffer* rx, const uint8_t* data, size_t len, size_t bits) {
    bit_buffer_copy_bytes(rx, data, len);
    bit_buffer_set_size(rx, bits);
}

/* ─────────────────────── the transport the poller sees ──────────────────── */

NfcError nfc_iso14443a_poller_trx_short_frame(
    Nfc* nfc,
    NfcIso14443aShortFrame frame,
    BitBuffer* rx_buffer,
    uint32_t fwt) {
    UNUSED(nfc);
    UNUSED(fwt);

    const bool wake_up = (frame == NfcIso14443aShortFrameAllReqa);
    frame_log("%s (0x%02X, 7 bits)", wake_up ? "WUPA" : "REQA", wake_up ? 0x52 : 0x26);

    if(g_picc.fault == FaultFrontEndDead) return NfcErrorCommunication;
    if(g_picc.fault == FaultNoCard) return NfcErrorTimeout;

    /* ISO/IEC 14443-3 6.4.1/6.4.2: ACTIVE answers neither short frame; HALT
     * answers WUPA only. */
    if(g_picc.state == PiccStateActive) return NfcErrorTimeout;
    if(g_picc.state == PiccStateHalt && !wake_up) return NfcErrorTimeout;

    g_picc.state = PiccStateReady;

    const size_t len = (g_picc.fault == FaultAtqaShort) ? 1 : sizeof(g_picc.atqa);
    picc_respond(rx_buffer, g_picc.atqa, len, len * 8);
    return NfcErrorNone;
}

NfcError nfc_iso14443a_poller_trx_sdd_frame(
    Nfc* nfc,
    const BitBuffer* tx_buffer,
    BitBuffer* rx_buffer,
    uint32_t fwt) {
    UNUSED(nfc);
    UNUSED(fwt);

    const size_t tx_bytes = bit_buffer_get_size_bytes(tx_buffer);
    uint8_t tx[8] = {0};
    bit_buffer_write_bytes(tx_buffer, tx, tx_bytes);
    frame_log("SDD %02X %02X (%zu bytes)", tx[0], tx[1], tx_bytes);

    if(g_picc.fault == FaultFrontEndDead) return NfcErrorCommunication;

    /* ISO/IEC 14443-3 6.1.1: exactly two bytes, NVB = 0x20, no CRC. */
    if(bit_buffer_get_size(tx_buffer) != 16 || tx_bytes != 2 || (tx[1] & 0x0F) != 0x00 ||
       (tx[0] != 0x93 && tx[0] != 0x95 && tx[0] != 0x97)) {
        g_bad_frames++;
        return NfcErrorTimeout;
    }

    if(g_picc.state != PiccStateReady) return NfcErrorTimeout;

    const int level = (tx[0] - 0x93) / 2;
    if(level < 0 || level >= ISO14443_3A_MAX_CASCADE_LEVELS) {
        g_bad_frames++;
        return NfcErrorTimeout;
    }

    uint8_t out[5];
    picc_level_uid(level, out);
    if(g_picc.fault == FaultCascadeWithoutCt && level == 0) {
        /* Damaged card: no cascade tag in the UID field. */
        memcpy(out, g_picc.uid, 4);
    }
    out[4] = out[0] ^ out[1] ^ out[2] ^ out[3];
    if(g_picc.fault == FaultSddBadBcc) out[4] ^= 0xFF;

    const size_t len = (g_picc.fault == FaultSddShort) ? 4 : sizeof(out);
    picc_respond(rx_buffer, out, len, len * 8);
    return NfcErrorNone;
}

NfcError
    nfc_poller_trx(Nfc* nfc, const BitBuffer* tx_buffer, BitBuffer* rx_buffer, uint32_t fwt) {
    UNUSED(nfc);
    UNUSED(fwt);

    const size_t tx_bytes = bit_buffer_get_size_bytes(tx_buffer);
    uint8_t tx[16] = {0};
    if(tx_bytes > sizeof(tx)) {
        g_bad_frames++;
        return NfcErrorTimeout;
    }
    bit_buffer_write_bytes(tx_buffer, tx, tx_bytes);

    /* Every standard frame this stack emits carries CRC_A, and CRC_A is
     * verified before the frame is decoded: a wrong CRC is a poller bug. */
    if(!iso14443_crc_check(Iso14443CrcTypeA, tx_buffer)) {
        frame_log("BAD CRC frame (%zu bytes) %02X..", tx_bytes, tx[0]);
        g_bad_frames++;
        return NfcErrorTimeout;
    }
    const size_t payload = tx_bytes - sizeof(uint16_t);

    if(payload == 2 && tx[0] == ISO14443_3A_POLLER_HALT_CMD && tx[1] == 0x00) {
        frame_log("HLTA 50 00 + CRC_A (4 bytes)");
        if(g_picc.fault == FaultFrontEndDead) return NfcErrorCommunication;
        if(g_picc.fault == FaultNoCard) return NfcErrorTimeout;
        /* ISO/IEC 14443-3 6.4.3: HLTA is never answered; ACTIVE -> HALT. */
        if(g_picc.state == PiccStateActive) g_picc.state = PiccStateHalt;
        return NfcErrorTimeout;
    }

    if(payload == 7 && (tx[0] == 0x93 || tx[0] == 0x95 || tx[0] == 0x97) && tx[1] == 0x70) {
        const int level = (tx[0] - 0x93) / 2;
        uint8_t expected[4];
        picc_level_uid(level, expected);
        if(g_picc.fault == FaultCascadeWithoutCt && level == 0) {
            memcpy(expected, g_picc.uid, 4);
        }
        frame_log(
            "SELECT %02X 70 %02X%02X%02X%02X BCC=%02X + CRC_A",
            tx[0],
            tx[2],
            tx[3],
            tx[4],
            tx[5],
            tx[6]);

        /* The poller must echo exactly the UID bytes it received, with the
         * BCC the card sent, and a valid CRC_A. */
        if(memcmp(&tx[2], expected, 4) != 0 ||
           tx[6] != (uint8_t)(expected[0] ^ expected[1] ^ expected[2] ^ expected[3])) {
            g_bad_frames++;
            return NfcErrorTimeout;
        }
        if(g_picc.state != PiccStateReady) return NfcErrorTimeout;

        uint8_t resp[3];
        resp[0] = picc_level_sak(level);
        if(g_picc.fault == FaultCascadeForever) resp[0] |= ISO14443_3A_SAK_CASCADE;
        if(g_picc.fault == FaultCascadeWithoutCt) resp[0] |= ISO14443_3A_SAK_CASCADE;
        picc_crc_a(resp, 1);
        if(g_picc.fault == FaultSakBadCrc) resp[1] ^= 0xFF;
        picc_respond(rx_buffer, resp, sizeof(resp), 24);
        if(!(resp[0] & ISO14443_3A_SAK_CASCADE)) g_picc.state = PiccStateActive;
        return NfcErrorNone;
    }

    frame_log("unexpected standard frame %02X (%zu bytes)", tx[0], tx_bytes);
    g_bad_frames++;
    return NfcErrorTimeout;
}

NfcError nfc_iso14443a_poller_trx_custom_parity(
    Nfc* nfc,
    const BitBuffer* tx_buffer,
    BitBuffer* rx_buffer,
    uint32_t fwt) {
    UNUSED(nfc);
    UNUSED(tx_buffer);
    UNUSED(rx_buffer);
    UNUSED(fwt);
    return NfcErrorTimeout;
}

/* ────────────────────────────── the harness ─────────────────────────────── */

static int g_failures;
/* UID length accumulated inside the poller, valid even when activation failed:
 * proves the cascade accumulator never ran past ISO14443_3A_MAX_UID_SIZE. */
static uint8_t g_last_partial_uid_len;

#define CHECK(cond)                                     \
    do {                                                \
        if(!(cond)) {                                   \
            printf("    FAIL line %d: %s\n", __LINE__, #cond); \
            g_failures++;                               \
        }                                               \
    } while(false)

static Iso14443_3aError run_activation(Iso14443_3aData* out) {
    Iso14443_3aPoller instance;
    memset(&instance, 0, sizeof(instance));
    instance.nfc = (Nfc*)&g_picc;
    instance.state = Iso14443_3aPollerStateIdle;
    instance.tx_buffer = bit_buffer_alloc(ISO14443_3A_POLLER_MAX_BUFFER_SIZE);
    instance.rx_buffer = bit_buffer_alloc(ISO14443_3A_POLLER_MAX_BUFFER_SIZE);
    instance.data = malloc(sizeof(Iso14443_3aData));
    memset(instance.data, 0, sizeof(Iso14443_3aData));

    memset(out, 0, sizeof(*out));
    Iso14443_3aError error = iso14443_3a_poller_activate(&instance, out);
    g_last_partial_uid_len = instance.data->uid_len;

    /* An activation that claims success must leave the poller Activated. */
    if(error == Iso14443_3aErrorNone) {
        CHECK(instance.state == Iso14443_3aPollerStateActivated);
    } else {
        CHECK(instance.state == Iso14443_3aPollerStateColResFailed);
    }

    bit_buffer_free(instance.tx_buffer);
    bit_buffer_free(instance.rx_buffer);
    free(instance.data);
    return error;
}

static const char* error_name(Iso14443_3aError error) {
    switch(error) {
    case Iso14443_3aErrorNone: return "None";
    case Iso14443_3aErrorNotPresent: return "NotPresent";
    case Iso14443_3aErrorColResFailed: return "ColResFailed";
    case Iso14443_3aErrorBufferOverflow: return "BufferOverflow";
    case Iso14443_3aErrorCommunication: return "Communication";
    case Iso14443_3aErrorFieldOff: return "FieldOff";
    case Iso14443_3aErrorWrongCrc: return "WrongCrc";
    case Iso14443_3aErrorTimeout: return "Timeout";
    case Iso14443_3aErrorAtqaInvalid: return "AtqaInvalid";
    case Iso14443_3aErrorSddFailed: return "SddFailed";
    case Iso14443_3aErrorBccMismatch: return "BccMismatch";
    case Iso14443_3aErrorSelectFailed: return "SelectFailed";
    case Iso14443_3aErrorCascadeFailed: return "CascadeFailed";
    case Iso14443_3aErrorUidTooLong: return "UidTooLong";
    }
    return "?";
}

static void dump_frames(void) {
    for(int i = 0; i < g_frame_count; i++) {
        printf("      %d: %s\n", i + 1, g_frames[i]);
    }
}

static void case_begin(const char* title) {
    printf("\n  %s\n", title);
}

static void case_end(void) {
    dump_frames();
    CHECK(g_bad_frames == 0);
}

/* ──────────────────────────────── the cases ─────────────────────────────── */

static void test_uid_4(void) {
    case_begin("4-byte UID: DE AD BE EF, SAK 0x08");
    const uint8_t uid[] = {0xDE, 0xAD, 0xBE, 0xEF};
    picc_reset(FaultNone, uid, sizeof(uid), 0x08);

    Iso14443_3aData data;
    Iso14443_3aError error = run_activation(&data);
    printf("    -> %s, uid_len=%u, sak=%02X\n", error_name(error), data.uid_len, data.sak);
    CHECK(error == Iso14443_3aErrorNone);
    CHECK(data.uid_len == 4);
    CHECK(memcmp(data.uid, uid, 4) == 0);
    CHECK(data.sak == 0x08);
    CHECK(data.atqa[0] == 0x04 && data.atqa[1] == 0x00);
    CHECK(g_frame_count == 3); /* REQA, SDD, SELECT */
    case_end();
}

static void test_uid_7(void) {
    case_begin("7-byte UID: 04 11 22 33 44 55 66, SAK 0x00 (two cascade levels)");
    const uint8_t uid[] = {0x04, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    picc_reset(FaultNone, uid, sizeof(uid), 0x00);

    Iso14443_3aData data;
    Iso14443_3aError error = run_activation(&data);
    printf("    -> %s, uid_len=%u, sak=%02X\n", error_name(error), data.uid_len, data.sak);
    CHECK(error == Iso14443_3aErrorNone);
    CHECK(data.uid_len == 7);
    CHECK(memcmp(data.uid, uid, 7) == 0);
    CHECK(data.sak == 0x00);
    CHECK(g_frame_count == 5); /* REQA, SDD, SEL, SDD, SEL */
    case_end();
}

static void test_uid_10(void) {
    case_begin("10-byte UID (three cascade levels)");
    const uint8_t uid[] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A};
    picc_reset(FaultNone, uid, sizeof(uid), 0x20);

    Iso14443_3aData data;
    Iso14443_3aError error = run_activation(&data);
    printf("    -> %s, uid_len=%u, sak=%02X\n", error_name(error), data.uid_len, data.sak);
    CHECK(error == Iso14443_3aErrorNone);
    CHECK(data.uid_len == 10);
    CHECK(memcmp(data.uid, uid, 10) == 0);
    CHECK(data.sak == 0x20);
    CHECK(g_frame_count == 7); /* REQA + 3 x (SDD, SEL) */
    case_end();
}

static void test_uid_starts_with_88(void) {
    case_begin("4-byte UID that begins with 0x88, SAK without cascade bit");
    const uint8_t uid[] = {0x88, 0x04, 0x11, 0x22};
    picc_reset(FaultNone, uid, sizeof(uid), 0x08);

    Iso14443_3aData data;
    Iso14443_3aError error = run_activation(&data);
    printf("    -> %s, uid_len=%u\n", error_name(error), data.uid_len);
    CHECK(error == Iso14443_3aErrorNone);
    /* The SAK cascade bit is the authority: 0x88 is UID0 here, not a CT. */
    CHECK(data.uid_len == 4);
    CHECK(memcmp(data.uid, uid, 4) == 0);
    CHECK(g_frame_count == 3);
    case_end();
}

static void test_atqa_short(void) {
    case_begin("ATQA truncated to one byte");
    const uint8_t uid[] = {0xDE, 0xAD, 0xBE, 0xEF};
    picc_reset(FaultAtqaShort, uid, sizeof(uid), 0x08);

    Iso14443_3aData data;
    Iso14443_3aError error = run_activation(&data);
    printf("    -> %s\n", error_name(error));
    CHECK(error == Iso14443_3aErrorAtqaInvalid);
    case_end();
}

static void test_sdd_short(void) {
    case_begin("Anticollision answer truncated to four bytes");
    const uint8_t uid[] = {0xDE, 0xAD, 0xBE, 0xEF};
    picc_reset(FaultSddShort, uid, sizeof(uid), 0x08);

    Iso14443_3aData data;
    Iso14443_3aError error = run_activation(&data);
    printf("    -> %s\n", error_name(error));
    CHECK(error == Iso14443_3aErrorSddFailed);
    case_end();
}

static void test_sdd_bad_bcc(void) {
    case_begin("Anticollision answer with a corrupted BCC");
    const uint8_t uid[] = {0xDE, 0xAD, 0xBE, 0xEF};
    picc_reset(FaultSddBadBcc, uid, sizeof(uid), 0x08);

    Iso14443_3aData data;
    Iso14443_3aError error = run_activation(&data);
    printf("    -> %s, uid_len=%u\n", error_name(error), data.uid_len);
    CHECK(error == Iso14443_3aErrorBccMismatch);
    CHECK(data.uid_len == 0); /* a corrupt answer must never become a UID */
    case_end();
}

static void test_sak_bad_crc(void) {
    case_begin("SELECT answer with a damaged CRC_A");
    const uint8_t uid[] = {0xDE, 0xAD, 0xBE, 0xEF};
    picc_reset(FaultSakBadCrc, uid, sizeof(uid), 0x08);

    Iso14443_3aData data;
    Iso14443_3aError error = run_activation(&data);
    printf("    -> %s\n", error_name(error));
    CHECK(error == Iso14443_3aErrorSelectFailed);
    case_end();
}

static void test_cascade_without_ct(void) {
    case_begin("SAK asks for another level but the UID has no cascade tag");
    const uint8_t uid[] = {0xDE, 0xAD, 0xBE, 0xEF};
    picc_reset(FaultCascadeWithoutCt, uid, sizeof(uid), 0x08);

    Iso14443_3aData data;
    Iso14443_3aError error = run_activation(&data);
    printf("    -> %s\n", error_name(error));
    CHECK(error == Iso14443_3aErrorCascadeFailed);
    case_end();
}

static void test_cascade_forever(void) {
    case_begin("SAK keeps asking for another level (3 levels, then refused)");
    const uint8_t uid[] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A};
    picc_reset(FaultCascadeForever, uid, sizeof(uid), 0x08);

    Iso14443_3aData data;
    Iso14443_3aError error = run_activation(&data);
    printf("    -> %s, uid_len=%u\n", error_name(error), data.uid_len);
    CHECK(error == Iso14443_3aErrorCascadeFailed);
    /* Three levels copied three bytes each; the fourth was refused. A failed
     * activation hands the caller nothing (fail closed), so the accumulator is
     * inspected directly. */
    CHECK(g_last_partial_uid_len == 9);
    CHECK(data.uid_len == 0);
    CHECK(g_frame_count == 7); /* REQA + 3 x (SDD, SEL) */
    case_end();
}

static void test_card_left_active(void) {
    case_begin("Card left ACTIVE by an earlier poller (REQA and WUPA ignored)");
    const uint8_t uid[] = {0xDE, 0xAD, 0xBE, 0xEF};
    picc_reset(FaultNone, uid, sizeof(uid), 0x08);
    g_picc.state = PiccStateActive;

    Iso14443_3aData data;
    Iso14443_3aError error = run_activation(&data);
    printf("    -> %s, uid_len=%u\n", error_name(error), data.uid_len);
    CHECK(error == Iso14443_3aErrorNone);
    CHECK(data.uid_len == 4);
    CHECK(memcmp(data.uid, uid, 4) == 0);
    /* REQA, HLTA, WUPA, SDD, SELECT */
    CHECK(g_frame_count == 5);
    case_end();
}

static void test_probe_released_card(void) {
    case_begin("Probe left the card ACTIVE, then dropped the field (back to IDLE)");
    const uint8_t uid[] = {0xDE, 0xAD, 0xBE, 0xEF};
    picc_reset(FaultNone, uid, sizeof(uid), 0x08);

    /* The Read-entry probe selects the card and leaves it ACTIVE; ISO/IEC
     * 14443-3 6.4 keeps it there, answering neither REQA nor WUPA, until HLTA
     * or field loss. The probe drops the carrier, so the PICC is back in IDLE
     * when the scanner's field_on brings it up. */
    g_picc.state = PiccStateActive;
    g_picc.state = PiccStateIdle;

    Iso14443_3aData data;
    Iso14443_3aError error = run_activation(&data);
    printf("    -> %s, uid_len=%u\n", error_name(error), data.uid_len);
    CHECK(error == Iso14443_3aErrorNone);
    CHECK(data.uid_len == 4);
    CHECK(memcmp(data.uid, uid, 4) == 0);
    /* REQA, SDD, SELECT: a released card needs no HLTA/WUPA recovery. */
    CHECK(g_frame_count == 3);
    case_end();
}

static void test_no_card(void) {
    case_begin("No card on the coil");
    const uint8_t uid[] = {0xDE, 0xAD, 0xBE, 0xEF};
    picc_reset(FaultNoCard, uid, sizeof(uid), 0x08);

    Iso14443_3aData data;
    Iso14443_3aError error = run_activation(&data);
    printf("    -> %s\n", error_name(error));
    CHECK(error == Iso14443_3aErrorNotPresent);
    /* REQA, HLTA, WUPA, WUPA: bounded, never a third HLTA. */
    CHECK(g_frame_count == 4);
    case_end();
}

static void test_front_end_dead(void) {
    case_begin("Front-end does not answer at all");
    const uint8_t uid[] = {0xDE, 0xAD, 0xBE, 0xEF};
    picc_reset(FaultFrontEndDead, uid, sizeof(uid), 0x08);

    Iso14443_3aData data;
    Iso14443_3aError error = run_activation(&data);
    printf("    -> %s\n", error_name(error));
    /* Distinguishable from "no tag": the reader, not the card, said nothing.
     * No HLTA and no WUPA afterwards: a dead front-end would repeat itself. */
    CHECK(error == Iso14443_3aErrorCommunication);
    CHECK(g_frame_count == 1);
    case_end();
}

static void test_second_activation_on_same_poller(void) {
    case_begin("Re-activation on an already Activated poller (HALT then WUPA)");
    const uint8_t uid[] = {0xDE, 0xAD, 0xBE, 0xEF};
    picc_reset(FaultNone, uid, sizeof(uid), 0x08);

    Iso14443_3aPoller instance;
    memset(&instance, 0, sizeof(instance));
    instance.nfc = (Nfc*)&g_picc;
    instance.state = Iso14443_3aPollerStateIdle;
    instance.tx_buffer = bit_buffer_alloc(ISO14443_3A_POLLER_MAX_BUFFER_SIZE);
    instance.rx_buffer = bit_buffer_alloc(ISO14443_3A_POLLER_MAX_BUFFER_SIZE);
    instance.data = malloc(sizeof(Iso14443_3aData));
    memset(instance.data, 0, sizeof(Iso14443_3aData));

    Iso14443_3aData data;
    Iso14443_3aError first = iso14443_3a_poller_activate(&instance, &data);
    const int first_frames = g_frame_count;
    Iso14443_3aError second = iso14443_3a_poller_activate(&instance, &data);
    printf(
        "    -> first %s (%d frames), second %s (%d frames), uid_len=%u\n",
        error_name(first),
        first_frames,
        error_name(second),
        g_frame_count - first_frames,
        data.uid_len);

    CHECK(first == Iso14443_3aErrorNone);
    CHECK(second == Iso14443_3aErrorNone);
    CHECK(data.uid_len == 4);
    CHECK(memcmp(data.uid, uid, 4) == 0);
    /* HLTA (the card was Activated), WUPA (a halted card does not answer
     * REQA), SDD, SELECT: no wasted frame. */
    CHECK(g_frame_count - first_frames == 4);

    bit_buffer_free(instance.tx_buffer);
    bit_buffer_free(instance.rx_buffer);
    free(instance.data);
    case_end();
}

static void test_halt_then_activate(void) {
    case_begin("halt() after a refused key, then activate() (WUPA first, no REQA)");
    const uint8_t uid[] = {0xDE, 0xAD, 0xBE, 0xEF};
    picc_reset(FaultNone, uid, sizeof(uid), 0x08);

    Iso14443_3aPoller instance;
    memset(&instance, 0, sizeof(instance));
    instance.nfc = (Nfc*)&g_picc;
    instance.state = Iso14443_3aPollerStateIdle;
    instance.tx_buffer = bit_buffer_alloc(ISO14443_3A_POLLER_MAX_BUFFER_SIZE);
    instance.rx_buffer = bit_buffer_alloc(ISO14443_3A_POLLER_MAX_BUFFER_SIZE);
    instance.data = malloc(sizeof(Iso14443_3aData));
    memset(instance.data, 0, sizeof(Iso14443_3aData));

    Iso14443_3aData data;
    CHECK(iso14443_3a_poller_activate(&instance, &data) == Iso14443_3aErrorNone);
    const int first_frames = g_frame_count;

    /* The mf_classic layer calls exactly this after every refused key: the
     * PICC is now in HALT and REQA cannot be answered from there. */
    CHECK(iso14443_3a_poller_halt(&instance) == Iso14443_3aErrorNone);
    CHECK(instance.state == Iso14443_3aPollerStateIdle);

    Iso14443_3aError error = iso14443_3a_poller_activate(&instance, &data);
    printf(
        "    -> after halt: %s, %d frames, uid_len=%u\n",
        error_name(error),
        g_frame_count - first_frames,
        data.uid_len);
    CHECK(error == Iso14443_3aErrorNone);
    CHECK(data.uid_len == 4);
    CHECK(memcmp(data.uid, uid, 4) == 0);
    /* HLTA (from halt()), WUPA (the card is in HALT: REQA is a dead frame),
     * SDD, SELECT. */
    CHECK(g_frame_count - first_frames == 4);
    CHECK(strncmp(g_frames[first_frames + 1], "WUPA", 4) == 0);
    case_end();
}

int main(void) {
    printf("ISO14443-3A activation, host-side\n");
    printf("real TU: components/nfc/protocols/iso14443_3a/iso14443_3a_poller_i.c\n");

    test_uid_4();
    test_uid_7();
    test_uid_10();
    test_uid_starts_with_88();
    test_atqa_short();
    test_sdd_short();
    test_sdd_bad_bcc();
    test_sak_bad_crc();
    test_cascade_without_ct();
    test_cascade_forever();
    test_card_left_active();
    test_probe_released_card();
    test_no_card();
    test_front_end_dead();
    test_second_activation_on_same_poller();
    test_halt_then_activate();

    printf("\n%s: %d failure(s)\n", g_failures ? "FAILED" : "PASSED", g_failures);
    return g_failures ? 1 : 0;
}
