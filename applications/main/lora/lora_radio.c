#include <boards/board.h>

#include "lora_radio.h"

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_spi.h>

#include <sx126x.h>

#include <esp_log.h>
#include <esp_random.h>
#include <string.h>

#define TAG "LoraRadio"

#define LORA_TX_QUEUE_DEPTH 4
#define LORA_SEEN_COUNT     32
#define LORA_SEEN_TTL_MS    60000u
#define LORA_THREAD_STACK   6144

typedef struct {
    uint8_t size;
    uint8_t data[SX126X_MAX_PAYLOAD];
} LoraTxItem;

typedef struct {
    uint32_t src;
    uint32_t packet_id;
    uint32_t tick;
} LoraSeen;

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
        status->last_src = event->packet.src;
        status->last_id = event->packet.packet_id;
        status->last_type = event->packet.type;
        status->last_len = event->packet.payload_len;
    } else {
        status->foreign_count++;
        status->rssi = event->rssi;
        status->snr = event->snr;
        status->last_rx_tick = furi_get_tick();
        status->last_type = 0;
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

static void lora_radio_relay(LoraRadio* radio, const LoraPacket* packet) {
    if(radio->settings.mesh_relay == false) return;
    if(packet->ttl <= 1) return;

    /* Deterministic jitter derived from the packet id: two relays that heard
     * the same frame do not answer in the same slot, and a retry of the same
     * frame keeps the same delay. */
    furi_delay_ms(40 + (packet->packet_id % 160));

    uint8_t buffer[SX126X_MAX_PAYLOAD];
    LoraPacket relay = *packet;
    relay.flags |= 0x01;
    relay.ttl = (uint8_t)(packet->ttl - 1);
    const uint8_t size = lora_proto_encode(buffer, sizeof(buffer), &relay);
    if(size == 0) return;

    LoraTxItem item;
    item.size = size;
    memcpy(item.data, buffer, size);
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
    if(lora_proto_decode(data, size, &packet)) {
        event.valid = true;
        event.packet = packet;

        lora_radio_status_push(radio, &event, false);

        /* Our own frame echoed by a relay: not an inbound message. */
        if(packet.src == radio->settings.node_id) return;

        /* A flooding mesh hears the same frame from every neighbour. The first
         * copy is what the app displays; the rest are dropped here so a chat
         * message is never printed twice just because two relays repeated it. */
        if(lora_seen_check(radio, packet.src, packet.packet_id)) return;

        const bool for_us =
            packet.dst == radio->settings.node_id || packet.dst == LORA_PROTO_BROADCAST;

        if(radio->callback) radio->callback(&event, radio->context);

        if(!for_us && packet.ttl > 1) {
            lora_radio_relay(radio, &packet);
        }
        return;
    }

    event.raw_len = size > sizeof(event.raw) ? sizeof(event.raw) : size;
    memcpy(event.raw, data, event.raw_len);
    lora_radio_status_push(radio, &event, false);
    if(radio->callback) radio->callback(&event, radio->context);
}

static void lora_radio_tx(LoraRadio* radio) {
    LoraTxItem item;
    if(furi_message_queue_get(radio->queue, &item, 25) != FuriStatusOk) return;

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
}

static int32_t lora_radio_thread(void* context) {
    LoraRadio* radio = context;
    uint8_t data[SX126X_MAX_PAYLOAD];

    while(radio->running) {
        lora_radio_tx(radio);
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
        .spreading_factor = radio->settings.sf,
        .bandwidth = radio->settings.bw,
        .coding_rate = radio->settings.cr,
        .preamble_length = radio->settings.preamble,
        .sync_word = radio->settings.sync_word,
        .crc = radio->settings.crc,
        .invert_iq = false,
        .power_dbm = radio->settings.power,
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
    memset(radio, 0, sizeof(LoraRadio));
    radio->settings = *settings;
    radio->callback = callback;
    radio->context = context;
    radio->queue = furi_message_queue_alloc(LORA_TX_QUEUE_DEPTH, sizeof(LoraTxItem));
    radio->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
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

    if(!lora_radio_hw_start(radio)) {
        furi_mutex_acquire(radio->mutex, FuriWaitForever);
        radio->status.active = false;
        furi_mutex_release(radio->mutex);
        return false;
    }

    lora_radio_status_reset(radio);

    radio->thread = furi_thread_alloc_ex("LoraRadio", LORA_THREAD_STACK, lora_radio_thread, radio);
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
    furi_mutex_acquire(radio->mutex, FuriWaitForever);
    radio->status.active = false;
    furi_mutex_release(radio->mutex);
}

bool lora_radio_is_active(LoraRadio* radio) {
    return radio && radio->active;
}

bool lora_radio_send(
    LoraRadio* radio,
    uint8_t type,
    uint32_t dst,
    const uint8_t* payload,
    uint8_t len) {
    if(!radio || !radio->active || len > LORA_PROTO_MAX_PAYLOAD) return false;
    if(len && !payload) return false;

    uint8_t buffer[SX126X_MAX_PAYLOAD];
    const LoraPacket packet = {
        .version = LORA_PROTO_VERSION,
        .type = type,
        .flags = 0,
        .ttl = LORA_PROTO_DEFAULT_TTL,
        .src = radio->settings.node_id,
        .dst = dst,
        .packet_id = radio->next_packet_id++,
        .payload = payload,
        .payload_len = len,
    };

    const uint8_t size = lora_proto_encode(buffer, sizeof(buffer), &packet);
    if(size == 0) return false;

    LoraTxItem item;
    item.size = size;
    memcpy(item.data, buffer, size);
    return furi_message_queue_put(radio->queue, &item, 0) == FuriStatusOk;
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
