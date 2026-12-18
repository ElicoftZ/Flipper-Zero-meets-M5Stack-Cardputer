#pragma once

#include <toolbox/bit_buffer.h>
#include <protocols/nfc_device_base_i.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ISO14443_3A_UID_4_BYTES  (4U)
#define ISO14443_3A_UID_7_BYTES  (7U)
#define ISO14443_3A_UID_10_BYTES (10U)
#define ISO14443_3A_MAX_UID_SIZE ISO14443_3A_UID_10_BYTES

#define ISO14443_3A_GUARD_TIME_US     (5000)
#define ISO14443_3A_FDT_POLL_FC       (1620)
#define ISO14443_3A_FDT_LISTEN_FC     (1172)
/* ISO/IEC 14443-3 6.1.1, FDT PCD->PICC: (n x 128 + 20)/fc when the last
 * transmitted bit is 0 (= 1172/fc = 86.4 us), (n x 128 + 84)/fc when it is 1
 * (= 1236/fc = 91.2 us), n >= 9, tolerance +/- 0.4 us. FDT_LISTEN_FC is the
 * minimum a listener must wait before answering, so it is the small one.
 * A poller waits for the answer to *start*, so its timer has to cover the
 * large one plus the tolerance: 1236 + 5 fc = 1241, rounded up to 100 us so a
 * receiver's own detection latency does not eat the margin. */
#define ISO14443_3A_FDT_WAIT_FC       (1356)
#define ISO14443_3A_POLLER_MASK_RX_FS ((ISO14443_3A_FDT_LISTEN_FC) / 2)
#define ISO14443_3A_POLL_POLL_MIN_US  (1100)

typedef enum {
    Iso14443_3aErrorNone,
    Iso14443_3aErrorNotPresent,
    Iso14443_3aErrorColResFailed,
    Iso14443_3aErrorBufferOverflow,
    Iso14443_3aErrorCommunication,
    Iso14443_3aErrorFieldOff,
    Iso14443_3aErrorWrongCrc,
    Iso14443_3aErrorTimeout,
    /* Activation steps, one code each, so a failed activation names the frame
     * that did not answer instead of collapsing into "not present". The
     * numeric values are appended: every consumer switches with a default, and
     * the ones that matter (mf_classic, mf_ultralight, iso14443_4a) map an
     * unknown code to a protocol error, which is what these are. */
    Iso14443_3aErrorAtqaInvalid, /**< ATQA came back, but not as two bytes. */
    Iso14443_3aErrorSddFailed, /**< Anticollision (SEL+NVB=20) lost or truncated. */
    Iso14443_3aErrorBccMismatch, /**< Anticollision BCC != XOR of the four UID bytes. */
    Iso14443_3aErrorSelectFailed, /**< SELECT (SEL+NVB=70) lost, truncated or bad CRC. */
    Iso14443_3aErrorCascadeFailed, /**< Cascade bit set without a CT, or depth exceeded. */
    Iso14443_3aErrorUidTooLong, /**< Cascade chain would overflow the UID buffer. */
} Iso14443_3aError;

typedef struct {
    uint8_t sens_resp[2];
} Iso14443_3aSensResp;

typedef struct {
    uint8_t sel_cmd;
    uint8_t sel_par;
    uint8_t data[4]; // max data bit is 32
} Iso14443_3aSddReq;

typedef struct {
    uint8_t nfcid[4];
    uint8_t bss;
} Iso14443_3aSddResp;

typedef struct {
    uint8_t sel_cmd;
    uint8_t sel_par;
    uint8_t nfcid[4];
    uint8_t bcc;
} Iso14443_3aSelReq;

typedef struct {
    uint8_t sak;
} Iso14443_3aSelResp;

typedef struct {
    uint8_t uid[ISO14443_3A_MAX_UID_SIZE];
    uint8_t uid_len;
    uint8_t atqa[2];
    uint8_t sak;
} Iso14443_3aData;

Iso14443_3aData* iso14443_3a_alloc(void);

void iso14443_3a_free(Iso14443_3aData* data);

void iso14443_3a_reset(Iso14443_3aData* data);

void iso14443_3a_copy(Iso14443_3aData* data, const Iso14443_3aData* other);

bool iso14443_3a_verify(Iso14443_3aData* data, const FuriString* device_type);

bool iso14443_3a_load(Iso14443_3aData* data, FlipperFormat* ff, uint32_t version);

bool iso14443_3a_save(const Iso14443_3aData* data, FlipperFormat* ff);

bool iso14443_3a_is_equal(const Iso14443_3aData* data, const Iso14443_3aData* other);

const char* iso14443_3a_get_device_name(const Iso14443_3aData* data, NfcDeviceNameType name_type);

const uint8_t* iso14443_3a_get_uid(const Iso14443_3aData* data, size_t* uid_len);

bool iso14443_3a_set_uid(Iso14443_3aData* data, const uint8_t* uid, size_t uid_len);

Iso14443_3aData* iso14443_3a_get_base_data(const Iso14443_3aData* data);

uint32_t iso14443_3a_get_cuid(const Iso14443_3aData* data);

// Getters and tests

bool iso14443_3a_supports_iso14443_4(const Iso14443_3aData* data);

uint8_t iso14443_3a_get_sak(const Iso14443_3aData* data);

void iso14443_3a_get_atqa(const Iso14443_3aData* data, uint8_t atqa[2]);

// Setters

void iso14443_3a_set_sak(Iso14443_3aData* data, uint8_t sak);

void iso14443_3a_set_atqa(Iso14443_3aData* data, const uint8_t atqa[2]);

#ifdef __cplusplus
}
#endif
