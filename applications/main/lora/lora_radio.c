#include <boards/board.h>

#include "lora_radio.h"

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_spi.h>

#include <sx126x.h>

#include <esp_log.h>
#include <esp_random.h>
#include <string.h>

#define TAG "MeshtasicRadio"

#define LORA_TX_QUEUE_DEPTH   4
#define LORA_SEEN_COUNT       32
#define LORA_SEEN_TTL_MS      60000u
#define LORA_PENDING_COUNT    8
#define LORA_PENDING_TTL_MS   60000u
#define LORA_THREAD_STACK     6144

/* Fixed Meshtastic LongFast PHY: SF11 / BW250 / CR 4/5, 16-symbol preamble,
 * sync word 0x2B, 22 dBm. */
#define LORA_PHY_SF       11
#define LORA_PHY_BW       Sx126xLoraBw250
#define LORA_PHY_CR       1
#define LORA_PHY_PREAMBLE 16
#define LORA_PHY_SYNC     0x2B
#define LORA_PHY_POWER    22

typedef struct {
    uint8_t size;
    uint8_t data[SX126X_MAX_PAYLOAD];
} LoraTxItem;

typedef struct {
    uint32_t src;
    uint32_t packet_id;
    uint32_t tick;
} LoraSeen;

/* One of our own sent messages awaiting an ACK, NAK or implicit ACK (a
 * rebroadcast of our frame heard back from a neighbour). */
typedef struct {
    bool used;
    uint32_t id;
    uint32_t to;
    uint32_t tick;
} LoraPending;

struct LoraRadio {
    LoraSettings settings;
    LoraRadioRxCallback callback;
    void* context;

    FuriThread* thread;
    FuriMessageQueue* queue;
    FuriMutex* mutex;
    Sx126x dev;

    volatile bool running;
    bool active;
    uint32_t next_packet_id;

    LoraRadioStatus status;
    LoraSeen seen[LORA_SEEN_COUNT];
    uint8_t seen_next;
    LoraPending pending[LORA_PENDING_COUNT];
    uint8_t pending_next;
};

static void lora_radio_status_reset(LoraRadio* radio) {
    furi_mutex_acquire(radio->mutex, FuriWaitForever);
    memset(&radio->status, 0, sizeof(radio->status));
    radio->status.active = true;
    radio->status.settings = radio->settings;
    radio->status.rssi = -127;
    furi_mutex_release(radio->mutex);
}

static void lora_radio_status_push(LoraRadio* radio, const LoraRxEvent* event, bool crc_error) {
    furi_mutex_acquire(radio->mutex, FuriWaitForever);
    LoraRadioStatus* status = &radio->status;
    if(crc_error) {
        status->crc_errors++;
    } else if(event->valid) {
        status->rx_count++;
        status->rssi = event->rssi;
        status->snr = event->snr;
        status->last_rx_tick = furi_get_tick();
        status->last_src = event->packet.from;
        status->last_id = event->packet.id;
        status->last_portnum = event->packet.portnum;
        status->last_len = event->packet.payload_len;
    } else {
        status->foreign_count++;
        status->rssi = event->rssi;
        status->snr = event->snr;
        status->last_rx_tick = furi_get_tick();
        status->last_portnum = 0;
        status->last_len = event->raw_len;
    }
    if(!event->valid && event->raw_len) {
        const uint8_t copy = event->raw_len > sizeof(status->last_raw) ? sizeof(status->last_raw) :
                                                                         event->raw_len;
        memcpy(status->last_raw, event->raw, copy);
    }
    furi_mutex_release(radio->mutex);
}

static bool lora_seen_check(LoraRadio* radio, uint32_t src, uint32_t packet_id) {
    const uint32_t now = furi_get_tick();
    for(size_t i = 0; i < LORA_SEEN_COUNT; i++) {
        LoraSeen* entry = &radio->seen[i];
        if(entry->tick == 0) continue;
        if((now - entry->tick) > LORA_SEEN_TTL_MS) continue;
        if(entry->src == src && entry->packet_id == packet_id) return true;
    }

    LoraSeen* slot = &radio->seen[radio->seen_next];
    radio->seen_next = (uint8_t)((radio->seen_next + 1) % LORA_SEEN_COUNT);
    slot->src = src;
    slot->packet_id = packet_id;
    slot->tick = now ? now : 1;
    return false;
}

static uint32_t lora_radio_next_id(LoraRadio* radio) {
    furi_mutex_acquire(radio->mutex, FuriWaitForever);
    uint32_t id = radio->next_packet_id++;
    if(id == 0) id = radio->next_packet_id++;
    furi_mutex_release(radio->mutex);
    return id;
}

static void lora_radio_pending_add(LoraRadio* radio, uint32_t id, uint32_t to) {
    if(!radio || id == 0) return;
    furi_mutex_acquire(radio->mutex, FuriWaitForever);

    const uint32_t now = furi_get_tick();
    LoraPending* slot = NULL;
    for(uint8_t i = 0; i < LORA_PENDING_COUNT; i++) {
        LoraPending* item = &radio->pending[i];
        if(item->used && (now - item->tick) > LORA_PENDING_TTL_MS) item->used = false;
        if(!slot && !item->used) slot = item;
    }
    if(!slot) {
        slot = &radio->pending[radio->pending_next];
        radio->pending_next =
            (uint8_t)((radio->pending_next + 1) % LORA_PENDING_COUNT);
    }
    slot->used = true;
    slot->id = id;
    slot->to = to;
    slot->tick = now ? now : 1;

    furi_mutex_release(radio->mutex);
}

/* Mark a pending message answered. any_peer accepts a reply from any node
 * (an implicit ACK heard back as a rebroadcast of our own frame); otherwise
 * the reply must come from the addressed node or the message was broadcast. */
static bool lora_radio_pending_take(
    LoraRadio* radio,
    uint32_t id,
    uint32_t from,
    bool any_peer) {
    if(!radio || id == 0) return false;

    bool found = false;
    furi_mutex_acquire(radio->mutex, FuriWaitForever);
    const uint32_t now = furi_get_tick();
    for(uint8_t i = 0; i < LORA_PENDING_COUNT; i++) {
        LoraPending* item = &radio->pending[i];
        if(!item->used) continue;
        if((now - item->tick) > LORA_PENDING_TTL_MS) {
            item->used = false;
            continue;
        }
        if(item->id != id) continue;
        if(!any_peer && item->to != LORA_MT_BROADCAST && item->to != from) continue;
        item->used = false;
        found = true;
        break;
    }
    furi_mutex_release(radio->mutex);
    return found;
}

static void lora_radio_pending_clear(LoraRadio* radio) {
    if(!radio) return;
    furi_mutex_acquire(radio->mutex, FuriWaitForever);
    memset(radio->pending, 0, sizeof(radio->pending));
    radio->pending_next = 0;
    furi_mutex_release(radio->mutex);
}

/* Same answer stock firmware gives: direct replies need at most two extra
 * hops, and a sender that asked for zero hops gets a zero-hop reply. */
static uint8_t lora_radio_reply_hop_limit(const LoraPacket* packet) {
    if(packet->hop_start == 0) return 0;
    const uint8_t hops = packet->hop_start >= packet->hop_limit ?
                             (uint8_t)(packet->hop_start - packet->hop_limit) :
                             0;
    uint8_t limit = (uint8_t)(hops + 2);
    if(limit > LORA_MT_HOP_LIMIT) limit = LORA_MT_HOP_LIMIT;
    return limit;
}

static bool lora_radio_queue_frame(
    LoraRadio* radio,
    const uint8_t* data,
    uint8_t size);

static bool lora_radio_send_routing(
    LoraRadio* radio,
    uint32_t to,
    uint32_t request_id,
    uint8_t error,
    uint8_t hop_limit) {
    if(!radio || !radio->active || to == 0 || request_id == 0) return false;

    uint8_t buffer[SX126X_MAX_PAYLOAD];
    const uint32_t id = lora_radio_next_id(radio);
    const uint8_t size = lora_proto_encode_routing(
        buffer,
        sizeof(buffer),
        radio->settings.node_id,
        id,
        to,
        request_id,
        radio->settings.channel,
        error,
        hop_limit);
    return lora_radio_queue_frame(radio, buffer, size);
}

static void lora_radio_relay(LoraRadio* radio, const uint8_t* frame, uint8_t size, uint32_t packet_id) {
    /* Deterministic jitter derived from the packet id: two relays that heard
     * the same frame do not answer in the same slot, and a retry of the same
     * frame keeps the same delay. */
    furi_delay_ms(40 + (packet_id % 160));

    uint8_t buffer[SX126X_MAX_PAYLOAD];
    const uint8_t relayed = lora_proto_relay_frame(
        buffer, sizeof(buffer), frame, size, radio->settings.node_id);
    if(relayed == 0) return;

    LoraTxItem item;
    item.size = relayed;
    memcpy(item.data, buffer, relayed);
    if(furi_message_queue_put(radio->queue, &item, 0) == FuriStatusOk) {
        furi_mutex_acquire(radio->mutex, FuriWaitForever);
        radio->status.relay_count++;
        furi_mutex_release(radio->mutex);
    }
}

static void lora_radio_handle_frame(
    LoraRadio* radio,
    const uint8_t* data,
    uint8_t size,
    int16_t rssi,
    int8_t snr) {
    LoraRxEvent event = {
        .valid = false,
        .rssi = rssi,
        .snr = snr,
    };

    LoraPacket packet;
    if(lora_proto_decode(data, size, radio->settings.channel, &packet)) {
        event.valid = true;
        event.packet = packet;

        lora_radio_status_push(radio, &event, false);

        /* Our own frame heard back from a neighbour (a relay repeated it):
         * that is an implicit ACK for a message we sent. Never an inbound
         * message, never relayed again. */
        if(packet.from == radio->settings.node_id) {
            if(lora_radio_pending_take(radio, packet.id, packet.from, true)) {
                LoraRxEvent ack = {
                    .valid = true,
                    .packet = packet,
                    .rssi = rssi,
                    .snr = snr,
                    .ack = true,
                    .ack_id = packet.id,
                    .ack_error = LORA_MT_ROUTING_NONE,
                };
                if(radio->callback) radio->callback(&ack, radio->context);
            }
            return;
        }

        /* A retransmission means our ACK got lost, so ACK a want_ack packet
         * addressed to us before the duplicate gate (stock does the same). */
        if(packet.to == radio->settings.node_id && packet.want_ack) {
            lora_radio_send_routing(
                radio,
                packet.from,
                packet.id,
                LORA_MT_ROUTING_NONE,
                lora_radio_reply_hop_limit(&packet));
        }

        /* A flooding mesh hears the same frame from every neighbour. The first
         * copy is what the app displays and relays; the rest are dropped here
         * so a message is never printed or relayed twice. */
        if(lora_seen_check(radio, packet.from, packet.id)) return;

        /* Explicit routing ACK or routing error for one of our messages. */
        if(packet.to == radio->settings.node_id &&
           packet.portnum == LORA_MT_PORT_ROUTING) {
            uint8_t routing_error = LORA_MT_ROUTING_NONE;
            if(lora_proto_decode_routing(
                   packet.payload, packet.payload_len, &routing_error) &&
               lora_radio_pending_take(radio, packet.request_id, packet.from, false)) {
                event.ack = true;
                event.ack_id = packet.request_id;
                event.ack_error = routing_error;
            }
        }

        /* A want_response request to us that we have no app-layer reply for
         * gets a NO_RESPONSE routing error. NodeInfo requests are answered
         * with our NodeInfo by the app instead. */
        if(packet.to == radio->settings.node_id && packet.want_response &&
           packet.portnum != LORA_MT_PORT_ROUTING &&
           packet.portnum != LORA_MT_PORT_NODEINFO) {
            lora_radio_send_routing(
                radio,
                packet.from,
                packet.id,
                LORA_MT_ROUTING_NO_RESPONSE,
                lora_radio_reply_hop_limit(&packet));
        }

        if(radio->callback) radio->callback(&event, radio->context);

        /* Packets addressed to other nodes (or broadcast) are flooded on with
         * hop_limit - 1 and our relay byte; our own packets never get here. */
        if(radio->settings.mesh_relay && packet.to != radio->settings.node_id &&
           packet.hop_limit > 0) {
            lora_radio_relay(radio, data, size, packet.id);
        }
        return;
    }

    /* Undecodable frame: if it was a want_ack request addressed to us, tell
     * the sender there was no matching channel instead of dropping it. */
    LoraPacket header;
    if(lora_proto_parse_header(data, size, &header)) {
        if(header.to == radio->settings.node_id &&
           header.from != radio->settings.node_id && header.want_ack) {
            lora_radio_send_routing(
                radio,
                header.from,
                header.id,
                LORA_MT_ROUTING_NO_CHANNEL,
                lora_radio_reply_hop_limit(&header));
        }
    }

    event.raw_len = size > sizeof(event.raw) ? sizeof(event.raw) : size;
    memcpy(event.raw, data, event.raw_len);
    lora_radio_status_push(radio, &event, false);
    if(radio->callback) radio->callback(&event, radio->context);
}

static bool lora_radio_tx(LoraRadio* radio) {
    LoraTxItem item;
    if(furi_message_queue_get(radio->queue, &item, 25) != FuriStatusOk) return true;

    const bool ok = sx126x_transmit(&radio->dev, item.data, item.size);
    /* transmit() parks the chip in standby; every path back into the loop must
     * re-arm receive or the radio goes deaf after the first send. */
    sx126x_start_receive(&radio->dev);

    furi_mutex_acquire(radio->mutex, FuriWaitForever);
    if(ok) {
        radio->status.tx_count++;
    } else {
        radio->status.tx_fail++;
    }
    furi_mutex_release(radio->mutex);
    return true;
}

static int32_t lora_radio_thread(void* context) {
    LoraRadio* radio = context;
    uint8_t data[SX126X_MAX_PAYLOAD];

    while(radio->running) {
        if(!lora_radio_tx(radio)) continue;
        if(!radio->running) break;

        if(!sx126x_packet_ready(&radio->dev)) continue;

        const bool crc_ok = sx126x_packet_crc_ok(&radio->dev);
        float snr_f = sx126x_get_snr(&radio->dev);
        float rssi_f = sx126x_get_packet_rssi(&radio->dev);
        uint8_t size = 0;
        const bool read_ok = sx126x_read_packet(&radio->dev, data, &size);
        if(!read_ok) continue;

        const int16_t rssi = (int16_t)(rssi_f - 0.5f);
        const int8_t snr = (int8_t)(snr_f >= 0 ? snr_f + 0.5f : snr_f - 0.5f);

        if(!crc_ok) {
            LoraRxEvent event = {.valid = false, .rssi = rssi, .snr = snr};
            lora_radio_status_push(radio, &event, true);
            continue;
        }

        lora_radio_handle_frame(radio, data, size, rssi, snr);
    }

    return 0;
}

static bool lora_radio_hw_start(LoraRadio* radio) {
#ifdef BOARD_PIN_LORA_NSS
    furi_hal_spi_bus_handle_init(&furi_hal_spi_bus_handle_lora);

    if(!sx126x_init(
           &radio->dev,
           &furi_hal_spi_bus_handle_lora,
           &gpio_lora_rst,
           &gpio_lora_busy,
           &gpio_lora_dio1)) {
        ESP_LOGE(TAG, "SX1262 did not answer");
        return false;
    }

    const Sx126xLoraConfig config = {
        .frequency = radio->settings.frequency,
        .spreading_factor = LORA_PHY_SF,
        .bandwidth = LORA_PHY_BW,
        .coding_rate = LORA_PHY_CR,
        .preamble_length = LORA_PHY_PREAMBLE,
        .sync_word = LORA_PHY_SYNC,
        .crc = true,
        .invert_iq = false,
        .power_dbm = LORA_PHY_POWER,
    };

    if(!sx126x_configure_lora(&radio->dev, &config)) {
        ESP_LOGE(TAG, "SX1262 LoRa setup failed (err %d)", sx126x_get_last_error(&radio->dev));
        sx126x_deinit(&radio->dev);
        return false;
    }

    if(!sx126x_start_receive(&radio->dev)) {
        ESP_LOGE(TAG, "SX1262 RX arm failed");
        sx126x_deinit(&radio->dev);
        return false;
    }

    return true;
#else
    (void)radio;
    return false;
#endif
}

LoraRadio* lora_radio_alloc(
    const LoraSettings* settings,
    LoraRadioRxCallback callback,
    void* context) {
    furi_check(settings);

    LoraRadio* radio = malloc(sizeof(LoraRadio));
    if(!radio) return NULL;
    memset(radio, 0, sizeof(LoraRadio));
    radio->settings = *settings;
    radio->callback = callback;
    radio->context = context;
    radio->queue = furi_message_queue_alloc(LORA_TX_QUEUE_DEPTH, sizeof(LoraTxItem));
    radio->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    if(!radio->queue || !radio->mutex) {
        if(radio->queue) furi_message_queue_free(radio->queue);
        if(radio->mutex) furi_mutex_free(radio->mutex);
        free(radio);
        return NULL;
    }
    radio->next_packet_id = esp_random() | 1u;
    radio->status.rssi = -127;
    radio->status.settings = *settings;
    return radio;
}

bool lora_radio_start(LoraRadio* radio) {
    furi_check(radio);
    if(radio->running) return true;

    furi_message_queue_reset(radio->queue);
    memset(radio->seen, 0, sizeof(radio->seen));
    radio->seen_next = 0;
    lora_radio_pending_clear(radio);

    if(!lora_radio_hw_start(radio)) {
        furi_mutex_acquire(radio->mutex, FuriWaitForever);
        radio->status.active = false;
        furi_mutex_release(radio->mutex);
        return false;
    }

    lora_radio_status_reset(radio);

    radio->thread = furi_thread_alloc_ex("MeshtasicRadio", LORA_THREAD_STACK, lora_radio_thread, radio);
    if(!radio->thread) {
        /* Stack allocation failed: the caller frees the radio, which deinits
         * the chip and leaves the status inactive. */
        radio->active = false;
        return false;
    }
    radio->active = true;
    radio->running = true;
    furi_thread_start(radio->thread);
    return true;
}

void lora_radio_stop(LoraRadio* radio) {
    if(!radio) return;

    if(radio->running) {
        radio->running = false;
        furi_thread_join(radio->thread);
    }
    if(radio->thread) {
        furi_thread_free(radio->thread);
        radio->thread = NULL;
    }

#ifdef BOARD_PIN_LORA_NSS
    if(radio->dev.initialized) {
        sx126x_set_sleep(&radio->dev, true);
        sx126x_deinit(&radio->dev);
    }
#endif

    radio->active = false;
    lora_radio_pending_clear(radio);
    furi_mutex_acquire(radio->mutex, FuriWaitForever);
    radio->status.active = false;
    furi_mutex_release(radio->mutex);
}

bool lora_radio_is_active(LoraRadio* radio) {
    return radio && radio->active;
}

static bool lora_radio_queue_frame(LoraRadio* radio, const uint8_t* data, uint8_t size) {
    if(size == 0) return false;
    LoraTxItem item;
    item.size = size;
    memcpy(item.data, data, size);
    return furi_message_queue_put(radio->queue, &item, 0) == FuriStatusOk;
}

bool lora_radio_send_text_to(
    LoraRadio* radio,
    uint32_t to,
    const char* text,
    uint8_t len,
    uint32_t* out_id) {
    if(out_id) *out_id = 0;
    if(!radio || !radio->active || !text) return false;
    if(len > LORA_TEXT_MAX) len = LORA_TEXT_MAX;
    if(to == 0) to = LORA_MT_BROADCAST;

    uint8_t buffer[SX126X_MAX_PAYLOAD];
    const uint32_t id = lora_radio_next_id(radio);
    const bool want_ack = to != LORA_MT_BROADCAST;
    const uint8_t size = lora_proto_encode_text_to(
        buffer,
        sizeof(buffer),
        to,
        radio->settings.node_id,
        id,
        radio->settings.channel,
        text,
        len,
        want_ack);
    if(!lora_radio_queue_frame(radio, buffer, size)) return false;
    lora_radio_pending_add(radio, id, to);
    if(out_id) *out_id = id;
    return true;
}

bool lora_radio_send_text(
    LoraRadio* radio,
    const char* text,
    uint8_t len,
    uint32_t* out_id) {
    return lora_radio_send_text_to(radio, LORA_MT_BROADCAST, text, len, out_id);
}

bool lora_radio_send_nodeinfo(
    LoraRadio* radio,
    const LoraNodeInfo* info,
    uint32_t* out_id) {
    if(out_id) *out_id = 0;
    if(!radio || !radio->active || !info) return false;

    uint8_t buffer[SX126X_MAX_PAYLOAD];
    const uint32_t id = lora_radio_next_id(radio);
    const uint8_t size = lora_proto_encode_nodeinfo(
        buffer,
        sizeof(buffer),
        radio->settings.node_id,
        id,
        radio->settings.channel,
        info);
    if(!lora_radio_queue_frame(radio, buffer, size)) return false;
    lora_radio_pending_add(radio, id, LORA_MT_BROADCAST);
    if(out_id) *out_id = id;
    return true;
}

void lora_radio_get_status(LoraRadio* radio, LoraRadioStatus* status) {
    if(!radio || !status) return;
    furi_mutex_acquire(radio->mutex, FuriWaitForever);
    *status = radio->status;
    furi_mutex_release(radio->mutex);
}

void lora_radio_free(LoraRadio* radio) {
    if(!radio) return;
    lora_radio_stop(radio);
    furi_message_queue_free(radio->queue);
    furi_mutex_free(radio->mutex);
    free(radio);
}
