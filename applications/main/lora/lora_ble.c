#include "lora_ble.h"
#include "lora_app.h"

#include <furi.h>
#include <furi_hal_power.h>
#include <furi_hal_version.h>

#include <ble_stack.h>
#include <btshim.h>

#include <host/ble_hs.h>
#include <host/ble_gap.h>
#include <host/ble_gatt.h>
#include <host/ble_att.h>
#include <host/ble_hs_id.h>
#include <host/ble_hs_mbuf.h>
#include <host/ble_sm.h>
#include <os/os_mbuf.h>
#include <services/gap/ble_svc_gap.h>
#include <services/gatt/ble_svc_gatt.h>

#include <esp_heap_caps.h>
#include <esp_log.h>

#include <stdio.h>
#include <string.h>

#define TAG "MeshtasicBle"

/* One protobuf message per GATT read/write, as the Meshtastic Phone API
 * defines it (meshtastic/firmware PhoneAPI.h MAX_TO_FROM_RADIO_SIZE). */
#define LORA_BLE_FROMRADIO_MAX 512
#define LORA_BLE_TORADIO_MAX   512
#define LORA_BLE_QUEUE_BYTES   2048

#define LORA_BLE_CHANNELS   8
#define LORA_BLE_CONFIG_MAX 10
#define LORA_BLE_MODULE_MAX 8

/* Special want_config_id nonces the phone app uses to ask for a subset:
 * 69420 skips the node DB, 69421 asks for the node DB only. */
#define LORA_BLE_SPECIAL_ONLY_CONFIG 69420u
#define LORA_BLE_SPECIAL_ONLY_NODES  69421u

/* The phone app requires a dotted firmware version no older than 2.5.14. */
#define LORA_BLE_FIRMWARE_VERSION "2.8.4.0000000"
#define LORA_BLE_DEVICE_STATE_VER  24

/* ---- Meshtastic GATT identifiers ----------------------------------------- */

/* NimBLE takes 128-bit UUIDs little-endian, i.e. the UUID string's bytes
 * reversed (see ble_serial.c). */
static const ble_uuid128_t lora_ble_svc_uuid =
    BLE_UUID128_INIT(0xfd, 0xea, 0x73, 0xe2, 0xca, 0x5d, 0xa8, 0x9f,
                     0x1f, 0x46, 0xa8, 0x15, 0x18, 0xb2, 0xa1, 0x6b);

static const ble_uuid128_t lora_ble_to_radio_uuid =
    BLE_UUID128_INIT(0xe7, 0x01, 0x44, 0x12, 0x66, 0x78, 0xdd, 0xa1,
                     0xad, 0x4d, 0x9e, 0x12, 0xd2, 0x76, 0x5c, 0xf7);

static const ble_uuid128_t lora_ble_from_radio_uuid =
    BLE_UUID128_INIT(0x02, 0x00, 0x12, 0xac, 0x42, 0x02, 0x78, 0xb8,
                     0xed, 0x11, 0x93, 0x49, 0x9e, 0xe6, 0x55, 0x2c);

static const ble_uuid128_t lora_ble_from_num_uuid =
    BLE_UUID128_INIT(0x53, 0x44, 0xe3, 0x47, 0x75, 0xaa, 0x70, 0xa6,
                     0x66, 0x4f, 0x00, 0xa8, 0x8c, 0xa1, 0x9d, 0xed);

static const ble_uuid16_t lora_ble_bas_svc_uuid = BLE_UUID16_INIT(0x180F);
static const ble_uuid16_t lora_ble_bas_level_uuid = BLE_UUID16_INIT(0x2A19);

static uint16_t lora_ble_h_to_radio;
static uint16_t lora_ble_h_from_radio;
static uint16_t lora_ble_h_from_num;
static uint16_t lora_ble_h_battery;

static int lora_ble_gatt_access(
    uint16_t conn_handle,
    uint16_t attr_handle,
    struct ble_gatt_access_ctxt* ctxt,
    void* arg);

static const struct ble_gatt_svc_def lora_ble_services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &lora_ble_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) { {
            .uuid = &lora_ble_to_radio_uuid.u,
            .access_cb = lora_ble_gatt_access,
            .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
            .val_handle = &lora_ble_h_to_radio,
        }, {
            .uuid = &lora_ble_from_radio_uuid.u,
            .access_cb = lora_ble_gatt_access,
            .flags = BLE_GATT_CHR_F_READ,
            .val_handle = &lora_ble_h_from_radio,
        }, {
            .uuid = &lora_ble_from_num_uuid.u,
            .access_cb = lora_ble_gatt_access,
            .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
            .val_handle = &lora_ble_h_from_num,
        }, {
            0,
        } },
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &lora_ble_bas_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) { {
            .uuid = &lora_ble_bas_level_uuid.u,
            .access_cb = lora_ble_gatt_access,
            .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
            .val_handle = &lora_ble_h_battery,
        }, {
            0,
        } },
    },
    {
        0,
    },
};

/* ---- State --------------------------------------------------------------- */

typedef enum {
    LoraBleStreamIdle = 0,
    LoraBleStreamMyInfo,
    LoraBleStreamUiConfig,
    LoraBleStreamOwnNodeInfo,
    LoraBleStreamMetadata,
    LoraBleStreamChannels,
    LoraBleStreamConfig,
    LoraBleStreamModuleConfig,
    LoraBleStreamNodeInfos,
    LoraBleStreamComplete,
} LoraBleStreamPhase;

struct LoraBle {
    LoraApp* app;
    FuriMutex* lock;

    volatile bool active;
    volatile bool connected;
    uint16_t conn_handle;
    uint32_t from_num;

    /* GATT read/write scratch: both callbacks run on the NimBLE host task. */
    uint8_t out[LORA_BLE_FROMRADIO_MAX];

    /* Radio worker scratch, so building a packet never races a GATT read. */
    uint8_t tx[LORA_BLE_FROMRADIO_MAX];

    /* Queued FromRadio messages, each length-prefixed (2 bytes LE). */
    uint8_t queue[LORA_BLE_QUEUE_BYTES];
    uint16_t queue_head;
    uint16_t queue_tail;
    uint16_t queue_used;

    /* A text message the phone wrote, handed to the app thread on its tick. */
    bool tx_pending;
    uint32_t tx_to;
    uint8_t tx_len;
    uint8_t tx_text[LORA_TEXT_MAX];

    /* Config stream state (NimBLE host task only). */
    bool streaming;
    uint32_t config_nonce;
    uint8_t stream_phase;
    uint8_t stream_index;
    uint8_t stream_peer_index;
};

/* There is only ever one Meshtastic BLE transport, like the serial profile. */
static LoraBle* s_ble;

/* ---- Protobuf writer ----------------------------------------------------- */

/* A nested message reserves two bytes for its length, then patches them when
 * closed. 512 bytes is the largest FromRadio, so two bytes always suffice. */
typedef struct {
    size_t len_pos;
} LoraBleSub;

static bool lora_ble_pb_varint(uint8_t* out, size_t cap, size_t* pos, uint32_t value) {
    do {
        if(*pos >= cap) return false;
        uint8_t byte = (uint8_t)(value & 0x7F);
        value >>= 7;
        if(value) byte |= 0x80;
        out[(*pos)++] = byte;
    } while(value);
    return true;
}

static bool lora_ble_pb_tag(uint8_t* out, size_t cap, size_t* pos, uint32_t field, uint32_t wire) {
    return lora_ble_pb_varint(out, cap, pos, (field << 3) | wire);
}

static bool lora_ble_pb_open(
    uint8_t* out,
    size_t cap,
    size_t* pos,
    uint32_t field,
    LoraBleSub* sub) {
    if(!lora_ble_pb_tag(out, cap, pos, field, 2)) return false;
    if(*pos + 2 > cap) return false;
    sub->len_pos = *pos;
    *pos += 2;
    return true;
}

static void lora_ble_pb_close(uint8_t* out, size_t* pos, const LoraBleSub* sub) {
    const size_t body = *pos - (sub->len_pos + 2);
    if(body < 0x80) {
        out[sub->len_pos] = (uint8_t)body;
        if(body) memmove(out + sub->len_pos + 1, out + sub->len_pos + 2, body);
        (*pos)--;
    } else {
        out[sub->len_pos] = (uint8_t)((body & 0x7F) | 0x80);
        out[sub->len_pos + 1] = (uint8_t)((body >> 7) & 0x7F);
    }
}

static bool lora_ble_pb_uint(
    uint8_t* out,
    size_t cap,
    size_t* pos,
    uint32_t field,
    uint32_t value) {
    if(!lora_ble_pb_tag(out, cap, pos, field, 0)) return false;
    return lora_ble_pb_varint(out, cap, pos, value);
}

static bool lora_ble_pb_bytes(
    uint8_t* out,
    size_t cap,
    size_t* pos,
    uint32_t field,
    const uint8_t* data,
    size_t len) {
    if(!lora_ble_pb_tag(out, cap, pos, field, 2)) return false;
    if(!lora_ble_pb_varint(out, cap, pos, (uint32_t)len)) return false;
    if(*pos + len > cap) return false;
    if(len && data) memcpy(out + *pos, data, len);
    *pos += len;
    return true;
}

static bool lora_ble_pb_string(
    uint8_t* out,
    size_t cap,
    size_t* pos,
    uint32_t field,
    const char* text) {
    if(!text) text = "";
    return lora_ble_pb_bytes(out, cap, pos, field, (const uint8_t*)text, strlen(text));
}

static bool lora_ble_pb_fixed32(
    uint8_t* out,
    size_t cap,
    size_t* pos,
    uint32_t field,
    uint32_t value) {
    if(!lora_ble_pb_tag(out, cap, pos, field, 5)) return false;
    if(*pos + 4 > cap) return false;
    out[*pos + 0] = (uint8_t)(value & 0xFF);
    out[*pos + 1] = (uint8_t)((value >> 8) & 0xFF);
    out[*pos + 2] = (uint8_t)((value >> 16) & 0xFF);
    out[*pos + 3] = (uint8_t)((value >> 24) & 0xFF);
    *pos += 4;
    return true;
}

static bool lora_ble_pb_float(
    uint8_t* out,
    size_t cap,
    size_t* pos,
    uint32_t field,
    float value) {
    uint32_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    return lora_ble_pb_fixed32(out, cap, pos, field, bits);
}

/* ---- Protobuf reader ----------------------------------------------------- */

static bool lora_ble_pb_read_varint(
    const uint8_t* data,
    size_t len,
    size_t* pos,
    uint32_t* out) {
    uint64_t value = 0;
    uint8_t shift = 0;
    while(*pos < len && shift < 70) {
        const uint8_t byte = data[(*pos)++];
        if(shift < 35) value |= (uint64_t)(byte & 0x7F) << shift;
        if(!(byte & 0x80)) {
            *out = (uint32_t)value;
            return true;
        }
        shift = (uint8_t)(shift + 7);
    }
    return false;
}

static bool lora_ble_pb_skip(const uint8_t* data, size_t len, size_t* pos, uint32_t wire) {
    switch(wire) {
    case 0: {
        uint32_t ignored = 0;
        return lora_ble_pb_read_varint(data, len, pos, &ignored);
    }
    case 1:
        if(*pos + 8 > len) return false;
        *pos += 8;
        return true;
    case 2: {
        uint32_t size = 0;
        if(!lora_ble_pb_read_varint(data, len, pos, &size)) return false;
        if(size > len - *pos) return false;
        *pos += size;
        return true;
    }
    case 5:
        if(*pos + 4 > len) return false;
        *pos += 4;
        return true;
    default:
        return false;
    }
}

static uint32_t lora_ble_le32(const uint8_t* data) {
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16) |
           ((uint32_t)data[3] << 24);
}

/* ---- FromRadio messages -------------------------------------------------- */

static uint8_t lora_ble_hw_model(void) {
    const char* board = furi_hal_version_get_board_name();
    if(board && strstr(board, "ADV")) return LORA_MT_HW_M5STACK_CARDPUTER_ADV;
    return LORA_MT_HW_M5STACK;
}

static bool lora_ble_write_my_info(LoraBle* ble, size_t* pos) {
    LoraApp* app = ble->app;
    uint8_t* out = ble->out;
    const size_t cap = sizeof(ble->out);

    LoraBleSub fr;
    if(!lora_ble_pb_open(out, cap, pos, 3, &fr)) return false; /* FromRadio.my_info */

    bool ok = lora_ble_pb_uint(out, cap, pos, 1, app->settings.node_id);
    /* Same Mmmss value stock firmware reports (2.2.00) so current apps accept us. */
    if(ok) ok = lora_ble_pb_uint(out, cap, pos, 11, 30200);
    if(ok) {
        const uint8_t* mac = furi_hal_version_get_ble_mac();
        if(mac) ok = lora_ble_pb_bytes(out, cap, pos, 12, mac, 6);
    }
    if(ok) {
        const char* board = furi_hal_version_get_board_name();
        if(board && board[0]) ok = lora_ble_pb_string(out, cap, pos, 13, board);
    }
    if(ok) {
        const uint32_t count = (uint32_t)lora_app_peer_count(app) + 1u;
        ok = lora_ble_pb_uint(out, cap, pos, 15, count);
    }
    lora_ble_pb_close(out, pos, &fr);
    return ok;
}

static bool lora_ble_write_ui_config(LoraBle* ble, size_t* pos) {
    uint8_t* out = ble->out;
    const size_t cap = sizeof(ble->out);
    LoraBleSub fr;
    if(!lora_ble_pb_open(out, cap, pos, 17, &fr)) return false;
    lora_ble_pb_close(out, pos, &fr);
    return true;
}

static bool lora_ble_write_node_info(
    uint8_t* out,
    size_t cap,
    size_t* pos,
    uint32_t num,
    const char* long_name,
    const char* short_name,
    uint8_t hw_model,
    bool is_favorite,
    bool has_snr,
    int8_t snr,
    uint8_t hops) {
    LoraBleSub fr;
    if(!lora_ble_pb_open(out, cap, pos, 4, &fr)) return false; /* FromRadio.node_info */

    bool ok = lora_ble_pb_uint(out, cap, pos, 1, num);
    if(ok) {
        LoraBleSub user;
        if(lora_ble_pb_open(out, cap, pos, 2, &user)) {
            char id[16];
            snprintf(id, sizeof(id), "!%08lx", (unsigned long)num);
            ok = lora_ble_pb_string(out, cap, pos, 1, id);
            if(ok && long_name && long_name[0]) {
                ok = lora_ble_pb_string(out, cap, pos, 2, long_name);
            }
            if(ok && short_name && short_name[0]) {
                ok = lora_ble_pb_string(out, cap, pos, 3, short_name);
            }
            if(ok && hw_model) ok = lora_ble_pb_uint(out, cap, pos, 5, hw_model);
            lora_ble_pb_close(out, pos, &user);
        } else {
            ok = false;
        }
    }
    if(ok && has_snr) ok = lora_ble_pb_float(out, cap, pos, 4, (float)snr);
    if(ok && !is_favorite) ok = lora_ble_pb_uint(out, cap, pos, 9, hops);
    if(ok && is_favorite) ok = lora_ble_pb_uint(out, cap, pos, 10, 1);
    lora_ble_pb_close(out, pos, &fr);
    return ok;
}

static bool lora_ble_write_own_node_info(LoraBle* ble, size_t* pos) {
    const LoraSettings* settings = &ble->app->settings;
    return lora_ble_write_node_info(
        ble->out,
        sizeof(ble->out),
        pos,
        settings->node_id,
        settings->long_name,
        settings->short_name,
        lora_ble_hw_model(),
        true,
        false,
        0,
        0);
}

static bool lora_ble_write_metadata(LoraBle* ble, size_t* pos) {
    uint8_t* out = ble->out;
    const size_t cap = sizeof(ble->out);

    LoraBleSub fr;
    if(!lora_ble_pb_open(out, cap, pos, 13, &fr)) return false; /* FromRadio.metadata */

    bool ok = lora_ble_pb_string(out, cap, pos, 1, LORA_BLE_FIRMWARE_VERSION);
    if(ok) ok = lora_ble_pb_uint(out, cap, pos, 2, LORA_BLE_DEVICE_STATE_VER);
    if(ok) ok = lora_ble_pb_uint(out, cap, pos, 5, 1); /* hasBluetooth */
    if(ok) ok = lora_ble_pb_uint(out, cap, pos, 9, lora_ble_hw_model());
    lora_ble_pb_close(out, pos, &fr);
    return ok;
}

static bool lora_ble_write_channel(LoraBle* ble, size_t* pos, uint8_t index) {
    uint8_t* out = ble->out;
    const size_t cap = sizeof(ble->out);

    LoraBleSub fr;
    if(!lora_ble_pb_open(out, cap, pos, 10, &fr)) return false; /* FromRadio.channel */

    bool ok = true;
    if(index) ok = lora_ble_pb_uint(out, cap, pos, 1, index); /* Channel.index */
    if(ok && index == 0) {
        LoraBleSub settings;
        if(lora_ble_pb_open(out, cap, pos, 2, &settings)) {
            static const uint8_t default_psk = 0x01; /* AQ== default LongFast key */
            ok = lora_ble_pb_bytes(out, cap, pos, 2, &default_psk, 1);
            if(ok) ok = lora_ble_pb_string(out, cap, pos, 3, ble->app->settings.channel);
            lora_ble_pb_close(out, pos, &settings);
        } else {
            ok = false;
        }
        if(ok) ok = lora_ble_pb_uint(out, cap, pos, 3, 1); /* Channel.PRIMARY */
    }
    /* Other slots stay role DISABLED (the proto3 zero value). */
    lora_ble_pb_close(out, pos, &fr);
    return ok;
}

static bool lora_ble_write_config_lora(LoraBle* ble, uint8_t* out, size_t cap, size_t* pos) {
    const uint8_t region =
        ble->app->settings.region == LORA_REGION_EU ? 3u /* EU_868 */ : 1u /* US */;

    bool ok = lora_ble_pb_uint(out, cap, pos, 1, 1); /* use_preset */
    if(ok) ok = lora_ble_pb_uint(out, cap, pos, 3, 250); /* bandwidth kHz */
    if(ok) ok = lora_ble_pb_uint(out, cap, pos, 4, 11); /* spread factor */
    if(ok) ok = lora_ble_pb_uint(out, cap, pos, 5, 5); /* coding rate 4/5 */
    if(ok) ok = lora_ble_pb_uint(out, cap, pos, 7, region);
    if(ok) ok = lora_ble_pb_uint(out, cap, pos, 8, LORA_MT_HOP_LIMIT);
    if(ok) ok = lora_ble_pb_uint(out, cap, pos, 9, 1); /* tx_enabled */
    if(ok) ok = lora_ble_pb_uint(out, cap, pos, 10, 22); /* tx_power dBm */
    return ok;
}

static bool lora_ble_write_config(LoraBle* ble, size_t* pos, uint8_t tag) {
    uint8_t* out = ble->out;
    const size_t cap = sizeof(ble->out);

    LoraBleSub fr;
    if(!lora_ble_pb_open(out, cap, pos, 5, &fr)) return false; /* FromRadio.config */

    LoraBleSub cfg;
    if(!lora_ble_pb_open(out, cap, pos, tag, &cfg)) {
        lora_ble_pb_close(out, pos, &fr);
        return false;
    }

    bool ok = true;
    if(tag == 1) { /* DeviceConfig */
        ok = lora_ble_pb_uint(out, cap, pos, 7, LORA_BEACON_MS / 1000u);
    } else if(tag == 6) { /* LoRaConfig */
        ok = lora_ble_write_config_lora(ble, out, cap, pos);
    } else if(tag == 7) { /* BluetoothConfig */
        ok = lora_ble_pb_uint(out, cap, pos, 1, 1); /* enabled */
        if(ok) ok = lora_ble_pb_uint(out, cap, pos, 2, 2); /* NO_PIN (Just Works) */
    }
    lora_ble_pb_close(out, pos, &cfg);
    lora_ble_pb_close(out, pos, &fr);
    return ok;
}

static bool lora_ble_write_module_config(LoraBle* ble, size_t* pos, uint8_t tag) {
    uint8_t* out = ble->out;
    const size_t cap = sizeof(ble->out);

    LoraBleSub fr;
    if(!lora_ble_pb_open(out, cap, pos, 9, &fr)) return false; /* FromRadio.moduleConfig */

    LoraBleSub module;
    if(!lora_ble_pb_open(out, cap, pos, tag, &module)) {
        lora_ble_pb_close(out, pos, &fr);
        return false;
    }
    lora_ble_pb_close(out, pos, &module);
    lora_ble_pb_close(out, pos, &fr);
    return true;
}

static bool lora_ble_write_config_complete(LoraBle* ble, size_t* pos, uint32_t nonce) {
    uint8_t* out = ble->out;
    const size_t cap = sizeof(ble->out);
    if(!lora_ble_pb_uint(out, cap, pos, 7, nonce)) return false; /* FromRadio.config_complete_id */
    return true;
}

static bool lora_ble_write_mesh_packet(
    uint8_t* out,
    size_t cap,
    size_t* pos,
    uint32_t from,
    uint32_t to,
    uint32_t id,
    uint32_t portnum,
    const uint8_t* payload,
    uint8_t payload_len,
    bool want_response,
    bool want_ack,
    bool via_mqtt,
    uint8_t hop_limit,
    uint8_t hop_start,
    int16_t rssi,
    int8_t snr) {
    LoraBleSub fr;
    if(!lora_ble_pb_open(out, cap, pos, 2, &fr)) return false; /* FromRadio.packet */

    bool ok = lora_ble_pb_fixed32(out, cap, pos, 1, from);
    if(ok) ok = lora_ble_pb_fixed32(out, cap, pos, 2, to);

    if(ok) {
        LoraBleSub data;
        if(lora_ble_pb_open(out, cap, pos, 4, &data)) { /* MeshPacket.decoded */
            bool dok = lora_ble_pb_uint(out, cap, pos, 1, portnum);
            if(dok && payload_len) {
                dok = lora_ble_pb_bytes(out, cap, pos, 2, payload, payload_len);
            }
            if(dok && want_response) dok = lora_ble_pb_uint(out, cap, pos, 3, 1);
            if(!dok) ok = false;
            lora_ble_pb_close(out, pos, &data);
        } else {
            ok = false;
        }
    }

    if(ok) ok = lora_ble_pb_fixed32(out, cap, pos, 6, id);
    if(ok) ok = lora_ble_pb_float(out, cap, pos, 8, (float)snr);
    if(ok) ok = lora_ble_pb_uint(out, cap, pos, 9, hop_limit);
    if(ok && want_ack) ok = lora_ble_pb_uint(out, cap, pos, 10, 1);
    if(ok) ok = lora_ble_pb_uint(out, cap, pos, 12, (uint32_t)(int32_t)rssi);
    if(ok && via_mqtt) ok = lora_ble_pb_uint(out, cap, pos, 14, 1);
    if(ok) ok = lora_ble_pb_uint(out, cap, pos, 15, hop_start);
    lora_ble_pb_close(out, pos, &fr);
    return ok;
}

static bool lora_ble_write_queue_status(LoraBle* ble, size_t* pos) {
    uint8_t* out = ble->out;
    const size_t cap = sizeof(ble->out);

    LoraBleSub fr;
    if(!lora_ble_pb_open(out, cap, pos, 11, &fr)) return false; /* FromRadio.queueStatus */
    bool ok = lora_ble_pb_uint(out, cap, pos, 2, 4); /* free */
    if(ok) ok = lora_ble_pb_uint(out, cap, pos, 3, 4); /* maxlen */
    lora_ble_pb_close(out, pos, &fr);
    return ok;
}

/* ---- FromRadio queue and config stream ----------------------------------- */

static void lora_ble_notify(LoraBle* ble) {
    if(!ble) return;
    furi_mutex_acquire(ble->lock, FuriWaitForever);
    ble->from_num++;
    const bool active = ble->active;
    furi_mutex_release(ble->lock);
    if(active && lora_ble_h_from_num) ble_gatts_chr_updated(lora_ble_h_from_num);
}

static void lora_ble_queue_drop_locked(LoraBle* ble) {
    if(ble->queue_used < 2) {
        ble->queue_head = ble->queue_tail = ble->queue_used = 0;
        return;
    }
    const uint16_t tail = ble->queue_tail;
    const uint16_t len = (uint16_t)ble->queue[tail] |
                         ((uint16_t)ble->queue[(tail + 1) % LORA_BLE_QUEUE_BYTES] << 8);
    const size_t drop = (size_t)len + 2;
    if(drop > ble->queue_used) {
        ble->queue_head = ble->queue_tail = ble->queue_used = 0;
        return;
    }
    ble->queue_tail = (uint16_t)((tail + drop) % LORA_BLE_QUEUE_BYTES);
    ble->queue_used = (uint16_t)(ble->queue_used - drop);
}

static void lora_ble_queue_push(LoraBle* ble, const uint8_t* data, size_t len) {
    if(!ble || !data || len == 0 || len > LORA_BLE_FROMRADIO_MAX) return;
    if(len + 2 > LORA_BLE_QUEUE_BYTES) return;

    furi_mutex_acquire(ble->lock, FuriWaitForever);
    while(ble->queue_used + len + 2 > LORA_BLE_QUEUE_BYTES && ble->queue_used > 0) {
        lora_ble_queue_drop_locked(ble);
    }
    const uint16_t head = ble->queue_head;
    ble->queue[head] = (uint8_t)(len & 0xFF);
    ble->queue[(head + 1) % LORA_BLE_QUEUE_BYTES] = (uint8_t)((len >> 8) & 0xFF);
    for(size_t i = 0; i < len; i++) {
        ble->queue[(head + 2 + i) % LORA_BLE_QUEUE_BYTES] = data[i];
    }
    ble->queue_head = (uint16_t)((head + 2 + len) % LORA_BLE_QUEUE_BYTES);
    ble->queue_used = (uint16_t)(ble->queue_used + 2 + len);
    furi_mutex_release(ble->lock);

    lora_ble_notify(ble);
}

static size_t lora_ble_queue_pop(LoraBle* ble, uint8_t* out) {
    furi_mutex_acquire(ble->lock, FuriWaitForever);
    if(ble->queue_used < 2) {
        furi_mutex_release(ble->lock);
        return 0;
    }
    const uint16_t tail = ble->queue_tail;
    const uint16_t len = (uint16_t)ble->queue[tail] |
                         ((uint16_t)ble->queue[(tail + 1) % LORA_BLE_QUEUE_BYTES] << 8);
    if(len == 0 || len > LORA_BLE_FROMRADIO_MAX || (size_t)len + 2 > ble->queue_used) {
        ble->queue_head = ble->queue_tail = ble->queue_used = 0;
        furi_mutex_release(ble->lock);
        return 0;
    }
    for(size_t i = 0; i < len; i++) {
        out[i] = ble->queue[(tail + 2 + i) % LORA_BLE_QUEUE_BYTES];
    }
    ble->queue_tail = (uint16_t)((tail + 2 + len) % LORA_BLE_QUEUE_BYTES);
    ble->queue_used = (uint16_t)(ble->queue_used - 2 - len);
    furi_mutex_release(ble->lock);
    return len;
}

/* Build the next message of the want_config stream, or pop a queued packet
 * once the handshake is done. Runs on the NimBLE host task from the
 * FromRadio read. The phone reads until it gets 0 bytes. */
static size_t lora_ble_next_from_radio(LoraBle* ble) {
    if(!ble) return 0;

    while(ble->streaming) {
        size_t pos = 0;
        bool ok = false;

        switch((LoraBleStreamPhase)ble->stream_phase) {
        case LoraBleStreamMyInfo:
            ok = lora_ble_write_my_info(ble, &pos);
            ble->stream_phase = LoraBleStreamUiConfig;
            break;

        case LoraBleStreamUiConfig:
            ok = lora_ble_write_ui_config(ble, &pos);
            ble->stream_phase = LoraBleStreamOwnNodeInfo;
            break;

        case LoraBleStreamOwnNodeInfo:
            ok = lora_ble_write_own_node_info(ble, &pos);
            if(ble->config_nonce == LORA_BLE_SPECIAL_ONLY_NODES) {
                ble->stream_phase = LoraBleStreamNodeInfos;
                ble->stream_peer_index = 0;
            } else {
                ble->stream_phase = LoraBleStreamMetadata;
            }
            break;

        case LoraBleStreamMetadata:
            ok = lora_ble_write_metadata(ble, &pos);
            ble->stream_phase = LoraBleStreamChannels;
            ble->stream_index = 0;
            break;

        case LoraBleStreamChannels:
            ok = lora_ble_write_channel(ble, &pos, ble->stream_index);
            ble->stream_index++;
            if(ble->stream_index >= LORA_BLE_CHANNELS) {
                ble->stream_phase = LoraBleStreamConfig;
                ble->stream_index = 1;
            }
            break;

        case LoraBleStreamConfig:
            ok = lora_ble_write_config(ble, &pos, ble->stream_index);
            ble->stream_index++;
            if(ble->stream_index > LORA_BLE_CONFIG_MAX) {
                ble->stream_phase = LoraBleStreamModuleConfig;
                ble->stream_index = 1;
            }
            break;

        case LoraBleStreamModuleConfig:
            ok = lora_ble_write_module_config(ble, &pos, ble->stream_index);
            ble->stream_index++;
            if(ble->stream_index > LORA_BLE_MODULE_MAX) {
                if(ble->config_nonce == LORA_BLE_SPECIAL_ONLY_CONFIG) {
                    ble->stream_phase = LoraBleStreamComplete;
                } else {
                    ble->stream_phase = LoraBleStreamNodeInfos;
                    ble->stream_peer_index = 0;
                }
            }
            break;

        case LoraBleStreamNodeInfos: {
            LoraPeer peer;
            const uint8_t got =
                lora_app_peer_snapshot(ble->app, &peer, 1, ble->stream_peer_index);
            if(got == 1) {
                ble->stream_peer_index++;
                if(peer.src == ble->app->settings.node_id) continue;
                ok = lora_ble_write_node_info(
                    ble->out,
                    sizeof(ble->out),
                    &pos,
                    peer.src,
                    peer.long_name,
                    peer.short_name,
                    0,
                    false,
                    true,
                    peer.snr,
                    peer.hops);
                break;
            }
            ble->stream_phase = LoraBleStreamComplete;
            continue;
        }

        case LoraBleStreamComplete:
            ok = lora_ble_write_config_complete(ble, &pos, ble->config_nonce);
            ble->streaming = false;
            ble->config_nonce = 0;
            ble->stream_phase = LoraBleStreamIdle;
            break;

        default:
            ble->streaming = false;
            return 0;
        }

        if(!ok) {
            ESP_LOGW(TAG, "fromRadio build failed at phase %u", (unsigned)ble->stream_phase);
            ble->streaming = false;
            ble->config_nonce = 0;
            ble->stream_phase = LoraBleStreamIdle;
            return 0;
        }
        return pos;
    }

    return lora_ble_queue_pop(ble, ble->out);
}

/* ---- ToRadio ------------------------------------------------------------- */

static void lora_ble_queue_tx(
    LoraBle* ble,
    uint32_t to,
    const uint8_t* text,
    uint8_t len) {
    if(!ble || !text || len == 0) return;
    if(len > LORA_TEXT_MAX) len = LORA_TEXT_MAX;

    furi_mutex_acquire(ble->lock, FuriWaitForever);
    ble->tx_pending = true;
    ble->tx_to = to;
    ble->tx_len = len;
    memcpy(ble->tx_text, text, len);
    furi_mutex_release(ble->lock);
}

static void lora_ble_handle_want_config(LoraBle* ble, uint32_t nonce) {
    lora_app_request_radio(ble->app);

    ble->config_nonce = nonce;
    ble->streaming = true;
    ble->stream_index = 0;
    ble->stream_peer_index = 0;
    ble->stream_phase = nonce == LORA_BLE_SPECIAL_ONLY_NODES ? LoraBleStreamOwnNodeInfo :
                                                               LoraBleStreamMyInfo;
    lora_ble_notify(ble);
}

static void lora_ble_parse_data(
    const uint8_t* data,
    size_t len,
    uint32_t* portnum,
    uint8_t* payload,
    uint8_t* payload_len,
    bool* has_payload) {
    size_t pos = 0;
    while(pos < len) {
        uint32_t tag = 0;
        if(!lora_ble_pb_read_varint(data, len, &pos, &tag)) return;
        const uint32_t field = tag >> 3;
        const uint32_t wire = tag & 7;
        if(field == 0) return;

        if(field == 1 && wire == 0) {
            if(!lora_ble_pb_read_varint(data, len, &pos, portnum)) return;
        } else if(field == 2 && wire == 2) {
            uint32_t size = 0;
            if(!lora_ble_pb_read_varint(data, len, &pos, &size)) return;
            if(size > len - pos) return;
            size_t copy = size;
            if(copy > LORA_TEXT_MAX) copy = LORA_TEXT_MAX;
            if(copy) memcpy(payload, data + pos, copy);
            *payload_len = (uint8_t)copy;
            *has_payload = true;
            pos += size;
        } else {
            if(!lora_ble_pb_skip(data, len, &pos, wire)) return;
        }
    }
}

static void lora_ble_handle_packet(LoraBle* ble, const uint8_t* data, size_t len) {
    uint32_t to = 0;
    uint32_t portnum = 0;
    uint8_t payload[LORA_TEXT_MAX];
    uint8_t payload_len = 0;
    bool has_payload = false;

    size_t pos = 0;
    while(pos < len) {
        uint32_t tag = 0;
        if(!lora_ble_pb_read_varint(data, len, &pos, &tag)) return;
        const uint32_t field = tag >> 3;
        const uint32_t wire = tag & 7;
        if(field == 0) return;

        if(field == 2 && wire == 5) {
            if(pos + 4 > len) return;
            to = lora_ble_le32(data + pos);
            pos += 4;
        } else if(field == 4 && wire == 2) {
            uint32_t size = 0;
            if(!lora_ble_pb_read_varint(data, len, &pos, &size)) return;
            if(size > len - pos) return;
            lora_ble_parse_data(
                data + pos, size, &portnum, payload, &payload_len, &has_payload);
            pos += size;
        } else {
            if(!lora_ble_pb_skip(data, len, &pos, wire)) return;
        }
    }

    if(portnum != LORA_MT_PORT_TEXT || !has_payload || payload_len == 0) return;

    lora_ble_queue_tx(ble, to == 0 ? LORA_MT_BROADCAST : to, payload, payload_len);
    lora_app_request_radio(ble->app);
}

static void lora_ble_handle_to_radio(LoraBle* ble, const uint8_t* data, size_t len) {
    size_t pos = 0;
    while(pos < len) {
        uint32_t tag = 0;
        if(!lora_ble_pb_read_varint(data, len, &pos, &tag)) return;
        const uint32_t field = tag >> 3;
        const uint32_t wire = tag & 7;
        if(field == 0) return;

        if(field == 1 && wire == 2) { /* ToRadio.packet */
            uint32_t size = 0;
            if(!lora_ble_pb_read_varint(data, len, &pos, &size)) return;
            if(size > len - pos) return;
            lora_ble_handle_packet(ble, data + pos, size);
            pos += size;
        } else if(field == 3 && wire == 0) { /* ToRadio.want_config_id */
            uint32_t nonce = 0;
            if(!lora_ble_pb_read_varint(data, len, &pos, &nonce)) return;
            lora_ble_handle_want_config(ble, nonce);
        } else if(field == 4 && wire == 0) { /* ToRadio.disconnect */
            uint32_t value = 0;
            if(!lora_ble_pb_read_varint(data, len, &pos, &value)) return;
            ble->streaming = false;
            ble->config_nonce = 0;
            ble->stream_phase = LoraBleStreamIdle;
        } else if(field == 7 && wire == 2) { /* ToRadio.heartbeat */
            uint32_t size = 0;
            if(!lora_ble_pb_read_varint(data, len, &pos, &size)) return;
            if(size > len - pos) return;
            pos += size;
            size_t qpos = 0;
            if(lora_ble_write_queue_status(ble, &qpos)) {
                lora_ble_queue_push(ble, ble->out, qpos);
            }
        } else {
            if(!lora_ble_pb_skip(data, len, &pos, wire)) return;
        }
    }
}

/* ---- GATT access --------------------------------------------------------- */

static int lora_ble_gatt_access(
    uint16_t conn_handle,
    uint16_t attr_handle,
    struct ble_gatt_access_ctxt* ctxt,
    void* arg) {
    (void)conn_handle;
    (void)arg;
    LoraBle* ble = s_ble;
    if(!ble) return BLE_ATT_ERR_UNLIKELY;

    switch(ctxt->op) {
    case BLE_GATT_ACCESS_OP_READ_CHR:
        if(attr_handle == lora_ble_h_from_radio) {
            const size_t len = lora_ble_next_from_radio(ble);
            if(len == 0) return 0;
            if(os_mbuf_append(ctxt->om, ble->out, len) != 0) {
                return BLE_ATT_ERR_INSUFFICIENT_RES;
            }
            return 0;
        } else if(attr_handle == lora_ble_h_from_num) {
            uint32_t value = 0;
            furi_mutex_acquire(ble->lock, FuriWaitForever);
            value = ble->from_num;
            furi_mutex_release(ble->lock);
            uint8_t bytes[4] = {
                (uint8_t)(value & 0xFF),
                (uint8_t)((value >> 8) & 0xFF),
                (uint8_t)((value >> 16) & 0xFF),
                (uint8_t)((value >> 24) & 0xFF),
            };
            return os_mbuf_append(ctxt->om, bytes, sizeof(bytes)) == 0 ?
                       0 :
                       BLE_ATT_ERR_INSUFFICIENT_RES;
        } else if(attr_handle == lora_ble_h_battery) {
            uint8_t level = (uint8_t)furi_hal_power_get_pct();
            if(level > 100) level = 100;
            return os_mbuf_append(ctxt->om, &level, 1) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        return BLE_ATT_ERR_UNLIKELY;

    case BLE_GATT_ACCESS_OP_WRITE_CHR:
        if(attr_handle == lora_ble_h_to_radio) {
            const uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
            if(len == 0) return 0;
            if(len > LORA_BLE_TORADIO_MAX) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            uint16_t got = 0;
            if(ble_hs_mbuf_to_flat(ctxt->om, ble->out, LORA_BLE_TORADIO_MAX, &got) != 0) {
                return BLE_ATT_ERR_UNLIKELY;
            }
            lora_ble_handle_to_radio(ble, ble->out, got);
            return 0;
        }
        return BLE_ATT_ERR_UNLIKELY;

    default:
        return BLE_ATT_ERR_UNLIKELY;
    }
}

/* ---- GAP, advertising and stack hooks ------------------------------------ */

static bool lora_ble_adv_field(
    uint8_t* raw,
    size_t* offset,
    uint8_t type,
    const void* data,
    size_t len) {
    if(*offset + len + 2 > 31) return false;
    raw[*offset] = (uint8_t)(len + 1);
    raw[*offset + 1] = type;
    if(len && data) memcpy(raw + *offset + 2, data, len);
    *offset += len + 2;
    return true;
}

static int lora_ble_gap_event(struct ble_gap_event* event, void* arg);

static void lora_ble_start_adv(LoraBle* ble) {
    if(!ble || !ble->active || ble->connected) return;
    if(ble_gap_adv_active()) return;

    struct ble_gap_adv_params adv_params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
        .itvl_min = 0x20,
        .itvl_max = 0x40,
        .channel_map = BLE_GAP_ADV_DFLT_CHANNEL_MAP,
        .filter_policy = BLE_HCI_CONN_FILT_NO_WL,
    };
    const int rc = ble_gap_adv_start(
        BLE_OWN_ADDR_PUBLIC, NULL, BLE_HS_FOREVER, &adv_params, lora_ble_gap_event, ble);
    if(rc != 0) ESP_LOGW(TAG, "adv start failed: %d", rc);
}

static void lora_ble_reset_session(LoraBle* ble) {
    ble->streaming = false;
    ble->config_nonce = 0;
    ble->stream_phase = LoraBleStreamIdle;
    ble->stream_index = 0;
    ble->stream_peer_index = 0;

    furi_mutex_acquire(ble->lock, FuriWaitForever);
    ble->from_num = 0;
    ble->queue_head = 0;
    ble->queue_tail = 0;
    ble->queue_used = 0;
    ble->tx_pending = false;
    furi_mutex_release(ble->lock);
}

static int lora_ble_gap_event(struct ble_gap_event* event, void* arg) {
    LoraBle* ble = arg;
    if(!ble) return 0;

    switch(event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if(event->connect.status == 0) {
            ble->connected = true;
            ble->conn_handle = event->connect.conn_handle;
            lora_ble_reset_session(ble);
        } else {
            ble->connected = false;
            lora_ble_start_adv(ble);
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ble->connected = false;
        ble->conn_handle = 0;
        lora_ble_reset_session(ble);
        lora_ble_start_adv(ble);
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        lora_ble_start_adv(ble);
        return 0;

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "MTU=%u", (unsigned)event->mtu.value);
        return 0;

    default:
        return 0;
    }
}

static int lora_ble_register_services(void* context) {
    LoraBle* ble = context;
    if(!ble) return -1;

    ble_svc_gap_init();
    ble_svc_gatt_init();

    int rc = ble_gatts_count_cfg(lora_ble_services);
    if(rc != 0) return rc;
    rc = ble_gatts_add_svcs(lora_ble_services);
    if(rc != 0) return rc;

    /* Just Works: the phone app connects and talks to the GATT service without
     * a pairing prompt (BluetoothConfig.mode = NO_PIN). */
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
    ble_hs_cfg.sm_bonding = 0;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 0;

    const char* name = ble->app->settings.long_name;
    if(!name || !name[0]) name = "Meshtasic";
    ble_svc_gap_device_name_set(name);

    /* The Phone API carries one FromRadio/ToRadio protobuf (up to 512 bytes)
     * per GATT value, so ask for the 517-byte MTU the Meshtastic app uses. */
    rc = ble_att_set_preferred_mtu(517);
    if(rc != 0) return rc;

    return 0;
}

static void lora_ble_on_sync(void* context) {
    LoraBle* ble = context;
    if(!ble) return;

    /* Advertising data: flags + the 128-bit Meshtastic service UUID so the
     * phone's scan filter finds us. */
    uint8_t adv[31] = {0};
    size_t adv_len = 0;
    const uint8_t flags = 0x02 | 0x04; /* LE General Discoverable, no BR/EDR */
    lora_ble_adv_field(adv, &adv_len, 0x01, &flags, 1);
    lora_ble_adv_field(adv, &adv_len, 0x07, lora_ble_svc_uuid.value, 16);
    int rc = ble_gap_adv_set_data(adv, (int)adv_len);
    if(rc != 0) {
        ESP_LOGE(TAG, "adv data failed: %d", rc);
        return;
    }

    /* Scan response carries the full node name. */
    const char* name = ble->app->settings.long_name;
    if(!name || !name[0]) name = "Meshtasic";
    size_t name_len = strlen(name);
    if(name_len > 29) name_len = 29;
    uint8_t rsp[31] = {0};
    size_t rsp_len = 0;
    lora_ble_adv_field(rsp, &rsp_len, 0x09, name, name_len);
    rc = ble_gap_adv_rsp_set_data(rsp, (int)rsp_len);
    if(rc != 0) ESP_LOGW(TAG, "adv response failed: %d", rc);

    lora_ble_start_adv(ble);
}

static const FuriBleStackHooks lora_ble_stack_hooks = {
    .register_services = lora_ble_register_services,
    .on_sync = lora_ble_on_sync,
};

/* ---- Public API ---------------------------------------------------------- */

bool lora_ble_start(LoraApp* app) {
    if(!app) return false;
    if(app->ble) return true;

    if(bt_is_mem_released()) {
        lora_app_notice(
            app,
            "Phone BLE",
            "Bluetooth RAM was taken",
            "by Wi-Fi this boot.",
            "Reboot to use Phone BLE.");
        return false;
    }

    const size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if(free_internal < LORA_BLE_MIN_FREE_INTERNAL ||
       largest_internal < LORA_BLE_MIN_LARGEST_INTERNAL) {
        FURI_LOG_W(
            TAG,
            "ble gate: %u B free, %u B largest; need %u B free, %u B largest",
            (unsigned)free_internal,
            (unsigned)largest_internal,
            (unsigned)LORA_BLE_MIN_FREE_INTERNAL,
            (unsigned)LORA_BLE_MIN_LARGEST_INTERNAL);
        lora_app_notice(
            app,
            "Phone BLE",
            "Not enough RAM for BLE.",
            "Close apps or reboot,",
            "then reopen Meshtasic.");
        return false;
    }

    LoraBle* ble = malloc(sizeof(LoraBle));
    if(!ble) {
        lora_app_notice(
            app, "Phone BLE", "Out of memory.", "Close apps or reboot,", "then reopen Meshtasic.");
        return false;
    }
    memset(ble, 0, sizeof(LoraBle));
    ble->app = app;
    ble->lock = furi_mutex_alloc(FuriMutexTypeNormal);
    if(!ble->lock) {
        free(ble);
        lora_app_notice(
            app, "Phone BLE", "Out of memory.", "Close apps or reboot,", "then reopen Meshtasic.");
        return false;
    }

    ble->active = true;
    s_ble = ble;
    app->ble = ble;

    /* Make sure a previous BLE borrower left the controller idle before
     * nimble_port_init() claims it (initialising an already-inited controller
     * faults inside ESP-IDF instead of returning an error). */
    bt_wait_radio_idle(500);
    bt_radio_teardown(1000);

    if(!furi_ble_stack_start(&lora_ble_stack_hooks, ble)) {
        ESP_LOGE(TAG, "stack start failed");
        furi_ble_stack_stop();
        s_ble = NULL;
        app->ble = NULL;
        furi_mutex_free(ble->lock);
        free(ble);
        lora_app_notice(
            app, "Phone BLE", "Bluetooth stack did not", "start. Try again.", NULL);
        return false;
    }

    FURI_LOG_I(TAG, "Phone BLE up (%u B free)", (unsigned)free_internal);
    return true;
}

void lora_ble_stop(LoraApp* app) {
    if(!app) return;
    LoraBle* ble = app->ble;
    if(!ble) {
        if(s_ble && s_ble->app == app) s_ble = NULL;
        return;
    }

    ble->active = false;
    ble->connected = false;
    app->ble = NULL;

    /* Stop the host task and controller before freeing the transport; s_ble
     * stays valid until the host task has finished. */
    furi_ble_stack_stop();

    if(s_ble == ble) s_ble = NULL;
    furi_mutex_free(ble->lock);
    free(ble);
}

bool lora_ble_is_active(LoraApp* app) {
    return app && app->ble && app->ble->active;
}

void lora_ble_rx_packet(LoraApp* app, const LoraPacket* packet, int16_t rssi, int8_t snr) {
    LoraBle* ble = app ? app->ble : NULL;
    if(!ble || !ble->active || !ble->connected || !packet) return;

    switch(packet->portnum) {
    case LORA_MT_PORT_TEXT:
    case LORA_MT_PORT_POSITION:
    case LORA_MT_PORT_NODEINFO:
    case LORA_MT_PORT_ROUTING:
        break;
    default:
        return;
    }

    size_t pos = 0;
    if(!lora_ble_write_mesh_packet(
           ble->tx,
           sizeof(ble->tx),
           &pos,
           packet->from,
           packet->to,
           packet->id,
           packet->portnum,
           packet->payload,
           packet->payload_len,
           packet->want_response,
           packet->want_ack,
           packet->via_mqtt,
           packet->hop_limit,
           packet->hop_start,
           rssi,
           snr)) {
        return;
    }
    lora_ble_queue_push(ble, ble->tx, pos);
}

void lora_ble_node_info(
    LoraApp* app,
    uint32_t src,
    const char* long_name,
    const char* short_name,
    uint8_t hw_model,
    uint8_t hops,
    int8_t snr) {
    LoraBle* ble = app ? app->ble : NULL;
    if(!ble || !ble->active || !ble->connected) return;

    size_t pos = 0;
    if(!lora_ble_write_node_info(
           ble->tx,
           sizeof(ble->tx),
           &pos,
           src,
           long_name,
           short_name,
           hw_model,
           false,
           true,
           snr,
           hops)) {
        return;
    }
    lora_ble_queue_push(ble, ble->tx, pos);
}

bool lora_ble_take_text(LoraApp* app, LoraBleTx* out) {
    LoraBle* ble = app ? app->ble : NULL;
    if(!ble || !out) return false;

    bool got = false;
    furi_mutex_acquire(ble->lock, FuriWaitForever);
    if(ble->tx_pending) {
        out->to = ble->tx_to;
        out->length = ble->tx_len;
        memcpy(out->text, ble->tx_text, ble->tx_len);
        ble->tx_pending = false;
        got = true;
    }
    furi_mutex_release(ble->lock);
    return got;
}
