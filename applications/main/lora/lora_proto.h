#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/* On-air framing for the native LoRa app.
 *
 *   0    'L'
 *   1    'R'
 *   2    version
 *   3    type (LoraProtoType)
 *   4    flags (bit 0: relayed by a mesh node)
 *   5    ttl (decremented by every relay, 1 = do not relay)
 *   6..9 src node id, little endian
 *   10..13 destination node id, little endian
 *   14..17 packet id, little endian (dedup key with src)
 *   18..  payload
 *   last 2 bytes: CRC16-CCITT over everything before it, little endian
 *
 * The magic is deliberately not a Meshtastic header: a Meshtastic packet is
 * 14 bytes of unencrypted header followed by ciphertext, and the CRC is what
 * separates our traffic from a foreign packet that must not be relayed. */

#define LORA_PROTO_MAGIC0 'L'
#define LORA_PROTO_MAGIC1 'R'
#define LORA_PROTO_VERSION 1
#define LORA_PROTO_HEADER_LEN 18
#define LORA_PROTO_CRC_LEN 2
#define LORA_PROTO_OVERHEAD (LORA_PROTO_HEADER_LEN + LORA_PROTO_CRC_LEN)
#define LORA_PROTO_MAX_PAYLOAD 200
#define LORA_PROTO_BROADCAST 0xFFFFFFFFu
#define LORA_PROTO_DEFAULT_TTL 3

typedef enum {
    LoraProtoTypeChat = 1,
    LoraProtoTypeBeacon = 2,
} LoraProtoType;

typedef struct {
    uint8_t version;
    uint8_t type;
    uint8_t flags;
    uint8_t ttl;
    uint32_t src;
    uint32_t dst;
    uint32_t packet_id;
    uint8_t payload_len;
    const uint8_t* payload;
} LoraPacket;

/** Validate magic, version and CRC. Payload points into the input buffer. */
bool lora_proto_decode(const uint8_t* data, uint8_t size, LoraPacket* packet);

/** Serialize one packet. Returns the wire size, or 0 when it cannot fit. */
uint8_t lora_proto_encode(uint8_t* out, uint8_t out_size, const LoraPacket* packet);

uint16_t lora_proto_crc16(const uint8_t* data, size_t size);
