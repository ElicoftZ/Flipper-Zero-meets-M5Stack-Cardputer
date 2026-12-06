#include "lora_proto.h"

#include <string.h>

uint16_t lora_proto_crc16(const uint8_t* data, size_t size) {
    uint16_t crc = 0xFFFF;
    for(size_t i = 0; i < size; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for(uint8_t bit = 0; bit < 8; bit++) {
            if(crc & 0x8000) {
                crc = (uint16_t)((crc << 1) ^ 0x1021);
            } else {
                crc = (uint16_t)(crc << 1);
            }
        }
    }
    return crc;
}

bool lora_proto_decode(const uint8_t* data, uint8_t size, LoraPacket* packet) {
    if(!data || !packet || size < LORA_PROTO_OVERHEAD) return false;
    if(data[0] != LORA_PROTO_MAGIC0 || data[1] != LORA_PROTO_MAGIC1) return false;
    if(data[2] != LORA_PROTO_VERSION) return false;

    const uint16_t expected =
        (uint16_t)data[size - 2] | ((uint16_t)data[size - 1] << 8);
    if(lora_proto_crc16(data, (size_t)size - LORA_PROTO_CRC_LEN) != expected) return false;

    packet->version = data[2];
    packet->type = data[3];
    packet->flags = data[4];
    packet->ttl = data[5];
    packet->src = (uint32_t)data[6] | ((uint32_t)data[7] << 8) | ((uint32_t)data[8] << 16) |
                  ((uint32_t)data[9] << 24);
    packet->dst = (uint32_t)data[10] | ((uint32_t)data[11] << 8) |
                  ((uint32_t)data[12] << 16) | ((uint32_t)data[13] << 24);
    packet->packet_id = (uint32_t)data[14] | ((uint32_t)data[15] << 8) |
                        ((uint32_t)data[16] << 16) | ((uint32_t)data[17] << 24);
    packet->payload_len = (uint8_t)(size - LORA_PROTO_OVERHEAD);
    packet->payload = data + LORA_PROTO_HEADER_LEN;
    return true;
}

uint8_t lora_proto_encode(uint8_t* out, uint8_t out_size, const LoraPacket* packet) {
    if(!out || !packet) return 0;
    if(packet->payload_len > LORA_PROTO_MAX_PAYLOAD) return 0;

    const uint16_t total = (uint16_t)LORA_PROTO_OVERHEAD + packet->payload_len;
    if(total > out_size) return 0;

    out[0] = LORA_PROTO_MAGIC0;
    out[1] = LORA_PROTO_MAGIC1;
    out[2] = LORA_PROTO_VERSION;
    out[3] = packet->type;
    out[4] = packet->flags;
    out[5] = packet->ttl;
    out[6] = (uint8_t)(packet->src & 0xFF);
    out[7] = (uint8_t)((packet->src >> 8) & 0xFF);
    out[8] = (uint8_t)((packet->src >> 16) & 0xFF);
    out[9] = (uint8_t)((packet->src >> 24) & 0xFF);
    out[10] = (uint8_t)(packet->dst & 0xFF);
    out[11] = (uint8_t)((packet->dst >> 8) & 0xFF);
    out[12] = (uint8_t)((packet->dst >> 16) & 0xFF);
    out[13] = (uint8_t)((packet->dst >> 24) & 0xFF);
    out[14] = (uint8_t)(packet->packet_id & 0xFF);
    out[15] = (uint8_t)((packet->packet_id >> 8) & 0xFF);
    out[16] = (uint8_t)((packet->packet_id >> 16) & 0xFF);
    out[17] = (uint8_t)((packet->packet_id >> 24) & 0xFF);
    if(packet->payload_len) {
        memcpy(out + LORA_PROTO_HEADER_LEN, packet->payload, packet->payload_len);
    }

    const uint16_t crc =
        lora_proto_crc16(out, (size_t)total - LORA_PROTO_CRC_LEN);
    out[total - 2] = (uint8_t)(crc & 0xFF);
    out[total - 1] = (uint8_t)(crc >> 8);
    return (uint8_t)total;
}
