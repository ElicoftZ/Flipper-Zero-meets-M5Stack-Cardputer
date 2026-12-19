#include "lora_proto.h"

#include <string.h>

/* Default LongFast primary channel key (CryptoEngine.cpp defaultpsk): the
 * one-byte AQ== PSK selector expands to these 16 bytes. */
static const uint8_t lora_mt_default_key[16] = {
    0xd4, 0xf1, 0xbb, 0x3a, 0x20, 0x29, 0x07, 0x59,
    0xf0, 0xbc, 0xff, 0xab, 0xcf, 0x4e, 0x69, 0x01,
};

/* ------------------------------------------------------------------------- */
/* AES-128 (encrypt block only; CTR needs no inverse cipher)                  */
/* ------------------------------------------------------------------------- */

static const uint8_t lora_aes_sbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

static void lora_aes_expand_key(const uint8_t key[16], uint8_t rk[176]) {
    memcpy(rk, key, 16);
    uint8_t rcon = 1;
    for(int i = 16; i < 176; i += 4) {
        uint8_t t[4];
        memcpy(t, rk + i - 4, 4);
        if((i % 16) == 0) {
            const uint8_t tmp = t[0];
            t[0] = (uint8_t)(lora_aes_sbox[t[1]] ^ rcon);
            t[1] = lora_aes_sbox[t[2]];
            t[2] = lora_aes_sbox[t[3]];
            t[3] = lora_aes_sbox[tmp];
            rcon = (uint8_t)((rcon << 1) ^ ((rcon & 0x80) ? 0x1B : 0));
        }
        rk[i + 0] = (uint8_t)(rk[i - 16] ^ t[0]);
        rk[i + 1] = (uint8_t)(rk[i - 15] ^ t[1]);
        rk[i + 2] = (uint8_t)(rk[i - 14] ^ t[2]);
        rk[i + 3] = (uint8_t)(rk[i - 13] ^ t[3]);
    }
}

static uint8_t lora_aes_xtime(uint8_t x) {
    return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1B : 0));
}

static void lora_aes_encrypt_block(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    for(int i = 0; i < 16; i++) {
        s[i] = (uint8_t)(in[i] ^ rk[i]);
    }

    for(int round = 1; round <= 10; round++) {
        uint8_t t[16];
        /* SubBytes + ShiftRows; the state is column-major, s[row + 4*col]. */
        for(int col = 0; col < 4; col++) {
            for(int row = 0; row < 4; row++) {
                t[col * 4 + row] = lora_aes_sbox[s[((col + row) & 3) * 4 + row]];
            }
        }
        if(round < 10) {
            for(int col = 0; col < 4; col++) {
                const uint8_t a0 = t[col * 4 + 0];
                const uint8_t a1 = t[col * 4 + 1];
                const uint8_t a2 = t[col * 4 + 2];
                const uint8_t a3 = t[col * 4 + 3];
                const uint8_t x = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
                s[col * 4 + 0] = (uint8_t)(a0 ^ x ^ lora_aes_xtime((uint8_t)(a0 ^ a1)));
                s[col * 4 + 1] = (uint8_t)(a1 ^ x ^ lora_aes_xtime((uint8_t)(a1 ^ a2)));
                s[col * 4 + 2] = (uint8_t)(a2 ^ x ^ lora_aes_xtime((uint8_t)(a2 ^ a3)));
                s[col * 4 + 3] = (uint8_t)(a3 ^ x ^ lora_aes_xtime((uint8_t)(a3 ^ a0)));
            }
        } else {
            memcpy(s, t, 16);
        }
        for(int i = 0; i < 16; i++) {
            s[i] ^= rk[round * 16 + i];
        }
    }
    memcpy(out, s, 16);
}

/* NIST SP 800-38A counter mode: the 16-byte nonce is the initial counter
 * block, read as a big-endian 128-bit integer and incremented per block. */
static void lora_aes_ctr(const uint8_t key[16], const uint8_t nonce[16], uint8_t* data, size_t len) {
    uint8_t rk[176];
    lora_aes_expand_key(key, rk);

    uint8_t counter[16];
    memcpy(counter, nonce, 16);
    uint8_t stream[16];

    size_t offset = 0;
    while(offset < len) {
        lora_aes_encrypt_block(rk, counter, stream);
        size_t chunk = len - offset;
        if(chunk > 16) chunk = 16;
        for(size_t i = 0; i < chunk; i++) {
            data[offset + i] ^= stream[i];
        }
        offset += chunk;
        for(int i = 15; i >= 0; i--) {
            if(++counter[i] != 0) break;
        }
    }
}

/* Meshtastic's AES-CTR nonce: packet id (8 bytes LE, the 32-bit id zero
 * extended), sender node (4 bytes LE), then four zero bytes. */
static void lora_nonce(uint8_t nonce[16], uint32_t packet_id, uint32_t from) {
    memset(nonce, 0, 16);
    nonce[0] = (uint8_t)(packet_id & 0xFF);
    nonce[1] = (uint8_t)((packet_id >> 8) & 0xFF);
    nonce[2] = (uint8_t)((packet_id >> 16) & 0xFF);
    nonce[3] = (uint8_t)((packet_id >> 24) & 0xFF);
    nonce[8] = (uint8_t)(from & 0xFF);
    nonce[9] = (uint8_t)((from >> 8) & 0xFF);
    nonce[10] = (uint8_t)((from >> 16) & 0xFF);
    nonce[11] = (uint8_t)((from >> 24) & 0xFF);
}

/* ------------------------------------------------------------------------- */
/* Channel hash                                                              */
/* ------------------------------------------------------------------------- */

static uint8_t lora_xor_hash(const uint8_t* data, size_t len) {
    uint8_t h = 0;
    for(size_t i = 0; i < len; i++) {
        h ^= data[i];
    }
    return h;
}

uint8_t lora_proto_channel_hash(const char* channel) {
    uint8_t h = 0;
    if(channel && strcmp(channel, "Default") != 0) {
        h = lora_xor_hash((const uint8_t*)channel, strlen(channel));
    }
    h ^= lora_xor_hash(lora_mt_default_key, sizeof(lora_mt_default_key));
    return h;
}

/* ------------------------------------------------------------------------- */
/* Protobuf                                                                  */
/* ------------------------------------------------------------------------- */

static bool lora_pb_write_varint(uint8_t* out, size_t out_size, size_t* pos, uint32_t value) {
    while(true) {
        if(*pos >= out_size) return false;
        uint8_t byte = (uint8_t)(value & 0x7F);
        value >>= 7;
        if(value) byte |= 0x80;
        out[(*pos)++] = byte;
        if(!value) return true;
    }
}

static bool lora_pb_write_tag(
    uint8_t* out,
    size_t out_size,
    size_t* pos,
    uint32_t field,
    uint32_t wire) {
    return lora_pb_write_varint(out, out_size, pos, (field << 3) | wire);
}

static bool lora_pb_write_bytes(
    uint8_t* out,
    size_t out_size,
    size_t* pos,
    uint32_t field,
    const uint8_t* data,
    size_t len) {
    if(!lora_pb_write_tag(out, out_size, pos, field, 2)) return false;
    if(!lora_pb_write_varint(out, out_size, pos, (uint32_t)len)) return false;
    if(*pos + len > out_size) return false;
    if(len) memcpy(out + *pos, data, len);
    *pos += len;
    return true;
}

static bool lora_pb_write_string(
    uint8_t* out,
    size_t out_size,
    size_t* pos,
    uint32_t field,
    const char* text) {
    return lora_pb_write_bytes(
        out, out_size, pos, field, (const uint8_t*)(text ? text : ""),
        text ? strlen(text) : 0);
}

static bool lora_pb_read_varint(
    const uint8_t* data,
    size_t len,
    size_t* pos,
    uint32_t* out) {
    uint32_t value = 0;
    uint8_t shift = 0;
    while(*pos < len && shift < 35) {
        const uint8_t byte = data[(*pos)++];
        value |= (uint32_t)(byte & 0x7F) << shift;
        if(!(byte & 0x80)) {
            *out = value;
            return true;
        }
        shift = (uint8_t)(shift + 7);
    }
    return false;
}

static bool lora_pb_skip_field(
    const uint8_t* data,
    size_t len,
    size_t* pos,
    uint32_t wire) {
    switch(wire) {
    case 0: {
        uint32_t ignored = 0;
        return lora_pb_read_varint(data, len, pos, &ignored);
    }
    case 1:
        if(*pos + 8 > len) return false;
        *pos += 8;
        return true;
    case 2: {
        uint32_t size = 0;
        if(!lora_pb_read_varint(data, len, pos, &size)) return false;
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

static uint32_t lora_pb_read_fixed32(const uint8_t* data, size_t pos) {
    return (uint32_t)data[pos] | ((uint32_t)data[pos + 1] << 8) |
           ((uint32_t)data[pos + 2] << 16) | ((uint32_t)data[pos + 3] << 24);
}

static uint32_t lora_le32(const uint8_t* data) {
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16) |
           ((uint32_t)data[3] << 24);
}

static void lora_put_le32(uint8_t* data, uint32_t value) {
    data[0] = (uint8_t)(value & 0xFF);
    data[1] = (uint8_t)((value >> 8) & 0xFF);
    data[2] = (uint8_t)((value >> 16) & 0xFF);
    data[3] = (uint8_t)((value >> 24) & 0xFF);
}

static bool lora_pb_write_fixed32(
    uint8_t* out,
    size_t out_size,
    size_t* pos,
    uint32_t field,
    uint32_t value) {
    if(!lora_pb_write_tag(out, out_size, pos, field, 5)) return false;
    if(*pos + 4 > out_size) return false;
    lora_put_le32(out + *pos, value);
    *pos += 4;
    return true;
}

static bool lora_pb_decode_data(const uint8_t* data, size_t len, LoraPacket* packet) {
    size_t pos = 0;
    packet->portnum = 0;
    packet->want_response = false;
    packet->request_id = 0;
    packet->reply_id = 0;
    packet->payload_len = 0;

    while(pos < len) {
        uint32_t tag = 0;
        if(!lora_pb_read_varint(data, len, &pos, &tag)) return false;
        const uint32_t field = tag >> 3;
        const uint32_t wire = tag & 7;
        if(field == 0) return false;

        if(field == 1 && wire == 0) {
            if(!lora_pb_read_varint(data, len, &pos, &packet->portnum)) return false;
        } else if(field == 2 && wire == 2) {
            uint32_t size = 0;
            if(!lora_pb_read_varint(data, len, &pos, &size)) return false;
            if(size > len - pos || size > sizeof(packet->payload)) return false;
            if(size) memcpy(packet->payload, data + pos, size);
            packet->payload_len = (uint8_t)size;
            pos += size;
        } else if(field == 3 && wire == 0) {
            uint32_t value = 0;
            if(!lora_pb_read_varint(data, len, &pos, &value)) return false;
            packet->want_response = value != 0;
        } else if((field == 4 || field == 5 || field == 6 || field == 7) && wire == 5) {
            if(pos + 4 > len) return false;
            const uint32_t value = lora_pb_read_fixed32(data, pos);
            if(field == 6) packet->request_id = value;
            if(field == 7) packet->reply_id = value;
            pos += 4;
        } else {
            if(!lora_pb_skip_field(data, len, &pos, wire)) return false;
        }
    }

    return packet->portnum != 0 && packet->portnum <= LORA_MT_PORT_MAX;
}

static bool lora_pb_parse_user(
    const uint8_t* data,
    size_t len,
    LoraNodeInfo* info,
    bool* has_id,
    bool* has_long,
    bool* has_short,
    bool* has_hw) {
    size_t pos = 0;
    while(pos < len) {
        uint32_t tag = 0;
        if(!lora_pb_read_varint(data, len, &pos, &tag)) return false;
        const uint32_t field = tag >> 3;
        const uint32_t wire = tag & 7;
        if(field == 0) return false;

        if((field == 1 || field == 2 || field == 3) && wire == 2) {
            uint32_t size = 0;
            if(!lora_pb_read_varint(data, len, &pos, &size)) return false;
            if(size > len - pos) return false;
            char* out = NULL;
            size_t cap = 0;
            if(field == 1) {
                out = info->id;
                cap = sizeof(info->id);
                *has_id = true;
            } else if(field == 2) {
                out = info->long_name;
                cap = sizeof(info->long_name);
                *has_long = true;
            } else {
                out = info->short_name;
                cap = sizeof(info->short_name);
                *has_short = true;
            }
            size_t copy = size;
            if(copy > cap - 1) copy = cap - 1;
            memcpy(out, data + pos, copy);
            out[copy] = '\0';
            pos += size;
        } else if(field == 5 && wire == 0) {
            uint32_t value = 0;
            if(!lora_pb_read_varint(data, len, &pos, &value)) return false;
            info->hw_model = (uint8_t)value;
            *has_hw = true;
        } else {
            if(!lora_pb_skip_field(data, len, &pos, wire)) return false;
        }
    }
    return true;
}

bool lora_proto_decode_nodeinfo(const uint8_t* data, uint8_t size, LoraNodeInfo* info) {
    if(!data || !info || size == 0) return false;

    memset(info, 0, sizeof(*info));
    bool has_num = false;
    bool has_id = false;
    bool has_long = false;
    bool has_short = false;
    bool has_hw = false;

    size_t pos = 0;
    while(pos < size) {
        uint32_t tag = 0;
        if(!lora_pb_read_varint(data, size, &pos, &tag)) return false;
        const uint32_t field = tag >> 3;
        const uint32_t wire = tag & 7;
        if(field == 0) return false;

        if(field == 1 && wire == 0) {
            if(!lora_pb_read_varint(data, size, &pos, &info->num)) return false;
            has_num = true;
        } else if(field == 2 && wire == 2) {
            uint32_t len = 0;
            if(!lora_pb_read_varint(data, size, &pos, &len)) return false;
            if(len > size - pos) return false;
            if(!lora_pb_parse_user(
                   data + pos, len, info, &has_id, &has_long, &has_short, &has_hw)) {
                return false;
            }
            pos += len;
        } else {
            if(!lora_pb_skip_field(data, size, &pos, wire)) return false;
        }
    }

    return has_num || has_id || has_long || has_short || has_hw;
}

/* ------------------------------------------------------------------------- */
/* Packet encode / decode                                                    */
/* ------------------------------------------------------------------------- */

static void lora_write_header(
    uint8_t* out,
    uint32_t to,
    uint32_t from,
    uint32_t id,
    uint8_t channel_hash,
    uint8_t hop_limit,
    bool want_ack) {
    lora_put_le32(out + 0, to);
    lora_put_le32(out + 4, from);
    lora_put_le32(out + 8, id);
    out[12] = (uint8_t)((hop_limit & 0x07) | (want_ack ? LORA_MT_FLAG_WANT_ACK : 0) |
                        ((hop_limit & 0x07) << LORA_MT_FLAG_HOP_START_SHIFT));
    out[13] = channel_hash;
    out[14] = 0;
    out[15] = (uint8_t)(from & 0xFF);
}

static uint8_t lora_encode_data_frame(
    uint8_t* out,
    uint8_t out_size,
    uint32_t to,
    uint32_t from,
    uint32_t id,
    const char* channel,
    uint32_t portnum,
    const uint8_t* payload,
    size_t payload_len,
    uint32_t request_id,
    uint32_t reply_id,
    bool want_ack,
    uint8_t hop_limit) {
    if(!out || out_size <= LORA_MT_HEADER_LEN) return 0;
    if(payload_len > LORA_MT_DATA_MAX - 16) return 0;
    if(hop_limit > LORA_MT_HOP_MAX) hop_limit = LORA_MT_HOP_MAX;

    uint8_t data[LORA_MT_DATA_MAX];
    size_t pos = 0;
    if(!lora_pb_write_tag(data, sizeof(data), &pos, 1, 0)) return 0;
    if(!lora_pb_write_varint(data, sizeof(data), &pos, portnum)) return 0;
    if(!lora_pb_write_bytes(data, sizeof(data), &pos, 2, payload, payload_len)) return 0;
    if(request_id && !lora_pb_write_fixed32(data, sizeof(data), &pos, 6, request_id)) return 0;
    if(reply_id && !lora_pb_write_fixed32(data, sizeof(data), &pos, 7, reply_id)) return 0;

    const size_t total = LORA_MT_HEADER_LEN + pos;
    if(total > out_size || total > LORA_MT_MAX_PACKET) return 0;

    lora_write_header(
        out, to, from, id, lora_proto_channel_hash(channel), hop_limit, want_ack);
    memcpy(out + LORA_MT_HEADER_LEN, data, pos);

    uint8_t nonce[16];
    lora_nonce(nonce, id, from);
    lora_aes_ctr(lora_mt_default_key, nonce, out + LORA_MT_HEADER_LEN, pos);
    return (uint8_t)total;
}

uint8_t lora_proto_encode_text_to(
    uint8_t* out,
    uint8_t out_size,
    uint32_t to,
    uint32_t from,
    uint32_t id,
    const char* channel,
    const char* text,
    uint8_t text_len,
    bool want_ack) {
    if(!text) return 0;
    if(text_len > LORA_TEXT_MAX) text_len = LORA_TEXT_MAX;
    return lora_encode_data_frame(
        out,
        out_size,
        to,
        from,
        id,
        channel,
        LORA_MT_PORT_TEXT,
        (const uint8_t*)text,
        text_len,
        0,
        0,
        want_ack,
        LORA_MT_HOP_LIMIT);
}

uint8_t lora_proto_encode_text(
    uint8_t* out,
    uint8_t out_size,
    uint32_t from,
    uint32_t id,
    const char* channel,
    const char* text,
    uint8_t text_len) {
    return lora_proto_encode_text_to(
        out,
        out_size,
        LORA_MT_BROADCAST,
        from,
        id,
        channel,
        text,
        text_len,
        false);
}

uint8_t lora_proto_encode_nodeinfo(
    uint8_t* out,
    uint8_t out_size,
    uint32_t from,
    uint32_t id,
    const char* channel,
    const LoraNodeInfo* info) {
    if(!info) return 0;

    uint8_t user[96];
    size_t ulen = 0;
    if(!lora_pb_write_string(user, sizeof(user), &ulen, 1, info->id)) return 0;
    if(!lora_pb_write_string(user, sizeof(user), &ulen, 2, info->long_name)) return 0;
    if(!lora_pb_write_string(user, sizeof(user), &ulen, 3, info->short_name)) return 0;
    if(!lora_pb_write_tag(user, sizeof(user), &ulen, 5, 0)) return 0;
    if(!lora_pb_write_varint(user, sizeof(user), &ulen, info->hw_model)) return 0;

    uint8_t nodeinfo[128];
    size_t nlen = 0;
    if(!lora_pb_write_tag(nodeinfo, sizeof(nodeinfo), &nlen, 1, 0)) return 0;
    if(!lora_pb_write_varint(nodeinfo, sizeof(nodeinfo), &nlen, info->num)) return 0;
    if(!lora_pb_write_bytes(nodeinfo, sizeof(nodeinfo), &nlen, 2, user, ulen)) return 0;

    return lora_encode_data_frame(
        out,
        out_size,
        LORA_MT_BROADCAST,
        from,
        id,
        channel,
        LORA_MT_PORT_NODEINFO,
        nodeinfo,
        nlen,
        0,
        0,
        false,
        LORA_MT_HOP_LIMIT);
}

uint8_t lora_proto_encode_routing(
    uint8_t* out,
    uint8_t out_size,
    uint32_t from,
    uint32_t id,
    uint32_t to,
    uint32_t request_id,
    const char* channel,
    uint8_t error,
    uint8_t hop_limit) {
    uint8_t routing[8];
    size_t rlen = 0;
    if(!lora_pb_write_tag(routing, sizeof(routing), &rlen, 3, 0)) return 0;
    if(!lora_pb_write_varint(routing, sizeof(routing), &rlen, error)) return 0;

    return lora_encode_data_frame(
        out,
        out_size,
        to,
        from,
        id,
        channel,
        LORA_MT_PORT_ROUTING,
        routing,
        rlen,
        request_id,
        0,
        false,
        hop_limit);
}

bool lora_proto_decode(
    const uint8_t* data,
    uint8_t size,
    const char* channel,
    LoraPacket* packet) {
    if(!data || !packet || size <= LORA_MT_HEADER_LEN) return false;

    const uint32_t from = lora_le32(data + 4);
    if(from == 0) return false;

    const uint8_t want_hash = lora_proto_channel_hash(channel);
    const uint8_t hash = data[13];
    if(hash != want_hash && hash != 0x02 && hash != 0x08) return false;

    const uint8_t encrypted_len = (uint8_t)(size - LORA_MT_HEADER_LEN);
    if(encrypted_len > LORA_MT_DATA_MAX) return false;

    uint8_t body[LORA_MT_DATA_MAX];
    memcpy(body, data + LORA_MT_HEADER_LEN, encrypted_len);

    const uint32_t id = lora_le32(data + 8);
    uint8_t nonce[16];
    lora_nonce(nonce, id, from);
    lora_aes_ctr(lora_mt_default_key, nonce, body, encrypted_len);

    packet->to = lora_le32(data + 0);
    packet->from = from;
    packet->id = id;
    packet->flags = data[12];
    packet->hop_limit = (uint8_t)(packet->flags & 0x07);
    packet->want_ack = (packet->flags & LORA_MT_FLAG_WANT_ACK) != 0;
    packet->via_mqtt = (packet->flags & LORA_MT_FLAG_VIA_MQTT) != 0;
    packet->hop_start = (uint8_t)((packet->flags >> LORA_MT_FLAG_HOP_START_SHIFT) & 0x07);
    packet->channel_hash = hash;
    packet->next_hop = data[14];
    packet->relay_node = data[15];

    return lora_pb_decode_data(body, encrypted_len, packet);
}

uint8_t lora_proto_relay_frame(
    uint8_t* out,
    uint8_t out_size,
    const uint8_t* frame,
    uint8_t size,
    uint32_t my_node) {
    if(!out || !frame || size <= LORA_MT_HEADER_LEN || size > out_size) return 0;

    const uint8_t hop_limit = (uint8_t)(frame[12] & 0x07);
    if(hop_limit == 0) return 0;

    memcpy(out, frame, size);
    out[12] = (uint8_t)((frame[12] & 0xF8) | (hop_limit - 1));
    out[15] = (uint8_t)(my_node & 0xFF);
    return size;
}

bool lora_proto_decode_routing(const uint8_t* data, uint8_t size, uint8_t* error) {
    if(!error) return false;
    *error = LORA_MT_ROUTING_NONE;
    if(!data || size == 0) return true;

    size_t pos = 0;
    while(pos < size) {
        uint32_t tag = 0;
        if(!lora_pb_read_varint(data, size, &pos, &tag)) return false;
        const uint32_t field = tag >> 3;
        const uint32_t wire = tag & 7;
        if(field == 0) return false;

        if(field == 3 && wire == 0) {
            uint32_t value = 0;
            if(!lora_pb_read_varint(data, size, &pos, &value)) return false;
            *error = (uint8_t)value;
        } else {
            if(!lora_pb_skip_field(data, size, &pos, wire)) return false;
        }
    }
    return true;
}

bool lora_proto_decode_position(const uint8_t* data, uint8_t size, LoraPosition* position) {
    if(!data || !position || size == 0) return false;
    memset(position, 0, sizeof(*position));

    size_t pos = 0;
    while(pos < size) {
        uint32_t tag = 0;
        if(!lora_pb_read_varint(data, size, &pos, &tag)) return false;
        const uint32_t field = tag >> 3;
        const uint32_t wire = tag & 7;
        if(field == 0) return false;

        if((field == 1 || field == 2) && wire == 5) {
            if(pos + 4 > size) return false;
            const int32_t value = (int32_t)lora_pb_read_fixed32(data, pos);
            if(field == 1) {
                position->latitude_i = value;
                position->has_latitude = true;
            } else {
                position->longitude_i = value;
                position->has_longitude = true;
            }
            pos += 4;
        } else {
            if(!lora_pb_skip_field(data, size, &pos, wire)) return false;
        }
    }
    return position->has_latitude || position->has_longitude;
}

bool lora_proto_parse_header(const uint8_t* data, uint8_t size, LoraPacket* packet) {
    if(!data || !packet || size < LORA_MT_HEADER_LEN) return false;

    memset(packet, 0, sizeof(*packet));
    packet->to = lora_le32(data + 0);
    packet->from = lora_le32(data + 4);
    if(packet->from == 0) return false;
    packet->id = lora_le32(data + 8);
    packet->flags = data[12];
    packet->hop_limit = (uint8_t)(packet->flags & 0x07);
    packet->want_ack = (packet->flags & LORA_MT_FLAG_WANT_ACK) != 0;
    packet->via_mqtt = (packet->flags & LORA_MT_FLAG_VIA_MQTT) != 0;
    packet->hop_start = (uint8_t)((packet->flags >> LORA_MT_FLAG_HOP_START_SHIFT) & 0x07);
    packet->channel_hash = data[13];
    packet->next_hop = data[14];
    packet->relay_node = data[15];
    return true;
}
