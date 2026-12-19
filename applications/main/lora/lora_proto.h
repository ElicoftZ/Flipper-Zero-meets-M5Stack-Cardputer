#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/* Meshtastic wire format, transcribed from meshtastic/firmware
 * (RadioInterface.h, RadioLibInterface.cpp, Channels.cpp, CryptoEngine.cpp)
 * and meshtastic/protobufs (mesh.proto, portnums.proto).
 *
 * Every LoRa payload starts with the 16-byte unencrypted PacketHeader:
 *
 *   0..3   destination node id, little endian (0xFFFFFFFF = broadcast)
 *   4..7   sender node id, little endian
 *   8..11  packet id, little endian (also the AES-CTR nonce seed)
 *   12     flags: hop_limit 0-2, want_ack 3, via_mqtt 4, hop_start 5-7
 *   13     channel hash (xor of channel name and PSK bytes)
 *   14     next_hop (low byte of the next-hop node)
 *   15     relay_node (low byte of the relaying node)
 *
 * The bytes after the header are the AES-CTR encrypted Data protobuf. The
 * default LongFast primary channel uses the one-byte AQ== PSK selector, which
 * expands to the default key below. */

#define LORA_MT_HEADER_LEN 16
#define LORA_MT_DATA_MAX   233
#define LORA_MT_MAX_PACKET (LORA_MT_HEADER_LEN + LORA_MT_DATA_MAX)
#define LORA_MT_BROADCAST  0xFFFFFFFFu
#define LORA_MT_HOP_LIMIT  3
#define LORA_MT_HOP_MAX    7

#define LORA_MT_FLAG_WANT_ACK 0x08
#define LORA_MT_FLAG_VIA_MQTT 0x10
#define LORA_MT_FLAG_HOP_START_SHIFT 5

#define LORA_MT_PORT_TEXT     1
#define LORA_MT_PORT_POSITION 3
#define LORA_MT_PORT_NODEINFO 4
#define LORA_MT_PORT_ROUTING  5
#define LORA_MT_PORT_MAX      511

/* Routing.Error values carried in a ROUTING_APP payload. */
#define LORA_MT_ROUTING_NONE        0
#define LORA_MT_ROUTING_NO_ROUTE    1
#define LORA_MT_ROUTING_NO_CHANNEL  6
#define LORA_MT_ROUTING_NO_RESPONSE 8

#define LORA_MT_HW_M5STACK              42
#define LORA_MT_HW_M5STACK_CARDPUTER_ADV 112

#define LORA_NAME_MAX    25
#define LORA_SHORT_MAX   5
#define LORA_CHANNEL_MAX 16
#define LORA_TEXT_MAX    200

typedef struct {
    uint32_t to;
    uint32_t from;
    uint32_t id;
    uint8_t flags;
    uint8_t channel_hash;
    uint8_t next_hop;
    uint8_t relay_node;
    uint8_t hop_limit;
    uint8_t hop_start;
    bool want_ack;
    bool via_mqtt;

    /* Decoded Data protobuf. */
    uint32_t portnum;
    uint32_t request_id;
    uint32_t reply_id;
    bool want_response;
    uint8_t payload_len;
    uint8_t payload[LORA_MT_DATA_MAX];
} LoraPacket;

typedef struct {
    uint32_t num;
    char id[16];
    char long_name[LORA_NAME_MAX];
    char short_name[LORA_SHORT_MAX];
    uint8_t hw_model;
} LoraNodeInfo;

typedef struct {
    int32_t latitude_i;
    int32_t longitude_i;
    bool has_latitude;
    bool has_longitude;
} LoraPosition;

/** Channel hash the firmware puts in the header: xor of the channel name
 * ("Default" counts as empty) and the channel PSK bytes. */
uint8_t lora_proto_channel_hash(const char* channel);

/** Validate the 16-byte header, the channel hash and the AES-CTR payload and
 * decode the Data protobuf. Accepts the configured channel hash, the stock
 * empty-name default (0x02) and the LongFast preset hash (0x08). */
bool lora_proto_decode(
    const uint8_t* data,
    uint8_t size,
    const char* channel,
    LoraPacket* packet);

/** Serialize one broadcast text message (TEXT_MESSAGE_APP). Returns the wire
 * size or 0 when it does not fit. */
uint8_t lora_proto_encode_text(
    uint8_t* out,
    uint8_t out_size,
    uint32_t from,
    uint32_t id,
    const char* channel,
    const char* text,
    uint8_t text_len);

/** Serialize one text message to a destination (broadcast when to is
 * LORA_MT_BROADCAST). Unicast frames ask for an ACK. Returns the wire size
 * or 0 when it does not fit. */
uint8_t lora_proto_encode_text_to(
    uint8_t* out,
    uint8_t out_size,
    uint32_t to,
    uint32_t from,
    uint32_t id,
    const char* channel,
    const char* text,
    uint8_t text_len,
    bool want_ack);

/** Serialize one broadcast NodeInfo (NODEINFO_APP). Returns the wire size or 0
 * when it does not fit. */
uint8_t lora_proto_encode_nodeinfo(
    uint8_t* out,
    uint8_t out_size,
    uint32_t from,
    uint32_t id,
    const char* channel,
    const LoraNodeInfo* info);

/** Serialize one ROUTING_APP reply (ACK with error NONE, or a routing error)
 * addressed to the node that sent request_id. Returns the wire size or 0. */
uint8_t lora_proto_encode_routing(
    uint8_t* out,
    uint8_t out_size,
    uint32_t from,
    uint32_t id,
    uint32_t to,
    uint32_t request_id,
    const char* channel,
    uint8_t error,
    uint8_t hop_limit);

/** Rebuild a received frame for rebroadcasting: hop_limit decremented, the
 * relay_node low byte set to us. Returns the wire size or 0 when it must not be
 * relayed (no hops left). */
uint8_t lora_proto_relay_frame(
    uint8_t* out,
    uint8_t out_size,
    const uint8_t* frame,
    uint8_t size,
    uint32_t my_node);

/** Decode a NodeInfo payload (the Data payload of NODEINFO_APP). */
bool lora_proto_decode_nodeinfo(
    const uint8_t* data,
    uint8_t size,
    LoraNodeInfo* info);

/** Decode a Position payload (the Data payload of POSITION_APP). */
bool lora_proto_decode_position(
    const uint8_t* data,
    uint8_t size,
    LoraPosition* position);

/** Decode a Routing payload (the Data payload of ROUTING_APP). An empty
 * payload is the NONE ACK. Returns the routing error code in *error. */
bool lora_proto_decode_routing(
    const uint8_t* data,
    uint8_t size,
    uint8_t* error);

/** Parse only the 16-byte PacketHeader, without decrypting the Data payload:
 * lets the radio answer an undecodable want_ack packet addressed to us with a
 * routing error instead of dropping it silently. */
bool lora_proto_parse_header(
    const uint8_t* data,
    uint8_t size,
    LoraPacket* packet);
