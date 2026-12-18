#include "i2c_link.h"

#include <string.h>

#include "config.h"
#include "jammer.h"

#include "driver/i2c_slave.h"
#include "esp_check.h"
#include "esp_log.h"

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "link";

/*
 * Register map, 16 bytes, mirrored into one shadow buffer the master reads whole.
 *
 *   0  W: command 1=start 2=stop 3=ping      R: status 0 idle 1 running 2 faulted
 *   1  W: band    0=2.4 GHz 1=5 GHz
 *   2  W: mode    0=beacon 1=deauth 2=mixed 3=wide park(2.4G) 4=ble 5=all-band
 *   3  W: channel 0=hop whole band, else fixed primary channel
 *   4  W: dwell in 10 ms units (3..100)
 *   5  R: firmware version
 *   6  R: frames transmitted, LE32 (6..9)
 *  10  R: channel currently on the air
 *  11  R: band actually applied by the radio (may lag a refused switch)
 *  12  R: last esp_err_t low byte
 *  13  R: deauth+disassoc count, LE16 (13..14)
 *  15  R: heartbeat, bumps on every ping command
 *
 * Writes are [reg, value] pairs. Writes of a single byte only move the write
 * pointer's start register, which lets the master batch consecutive registers.
 * Reads are always the full 16-byte map starting at register 0.
 */
static uint8_t s_regs[LINK_REG_COUNT];
static uint8_t s_shadow[LINK_REG_COUNT];

static i2c_slave_dev_handle_t s_slave;

typedef struct {
    uint8_t len;
    uint8_t data[8];
} link_msg_t;

typedef struct {
    bool tx_request;
    link_msg_t msg;
} link_event_t;

static QueueHandle_t s_events;

static bool is_writable(uint8_t reg)
{
    return reg >= 1 && reg <= 4;
}

static void update_read_regs(void)
{
    jammer_stats_t st = jammer_get_stats();

    s_shadow[0] = st.running ? 1 : 0;
    if (!st.running && st.last_err) {
        s_shadow[0] = 2;
    }
    s_shadow[1] = s_regs[1];
    s_shadow[2] = s_regs[2];
    s_shadow[3] = s_regs[3];
    s_shadow[4] = s_regs[4];
    s_shadow[5] = LINK_VERSION;
    s_shadow[6] = (uint8_t)(st.frames & 0xFF);
    s_shadow[7] = (uint8_t)((st.frames >> 8) & 0xFF);
    s_shadow[8] = (uint8_t)((st.frames >> 16) & 0xFF);
    s_shadow[9] = (uint8_t)((st.frames >> 24) & 0xFF);
    s_shadow[10] = st.channel;
    s_shadow[11] = st.band;
    s_shadow[12] = st.last_err;
    s_shadow[13] = (uint8_t)(st.deauths & 0xFF);
    s_shadow[14] = (uint8_t)((st.deauths >> 8) & 0xFF);
    s_shadow[15] = s_regs[15];
}

static void apply_command(uint8_t cmd)
{
    switch (cmd) {
    case 1: {
        jammer_cfg_t cfg = {
            .band = (uint8_t)(s_regs[1] ? JAMMER_BAND_5G : JAMMER_BAND_2G),
            .mode = (uint8_t)(s_regs[2] > JAMMER_MODE_MAX ? JAMMER_MODE_MAX : s_regs[2]),
            .channel = s_regs[3],
            .hop_ms = (uint16_t)((s_regs[4] ? s_regs[4] : JAM_DEFAULT_HOP_MS / 10) * 10),
        };
        esp_err_t err = jammer_start(&cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "start refused: %s", esp_err_to_name(err));
            update_read_regs();
            s_shadow[12] = (uint8_t)err;
        }
        break;
    }
    case 2:
        jammer_stop();
        break;
    case 3:
        s_regs[15]++;
        break;
    default:
        break;
    }
}

static void handle_write(const link_msg_t *msg)
{
    if (msg->len == 0) {
        return;
    }
    uint8_t reg = msg->data[0];
    for (uint8_t i = 1; i < msg->len; i++) {
        if (is_writable(reg)) {
            s_regs[reg] = msg->data[i];
        }
        if (reg == 0) {
            apply_command(msg->data[i]);
        }
        reg++;
        if (reg >= LINK_REG_COUNT) {
            break;
        }
    }
}

/* First-contact logging: proves the master's wire is live without flooding the
 * monitor once the UI polls at 4 Hz. */
static uint32_t s_reads;
static uint32_t s_writes;

static void link_task(void *arg)
{
    (void)arg;
    link_event_t evt;
    while (1) {
        if (xQueueReceive(s_events, &evt, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (evt.tx_request) {
            if (s_reads < 3 || (s_reads % 200) == 0) {
                ESP_LOGI(TAG, "master read #%lu", (unsigned long)(s_reads + 1));
            }
            s_reads++;
            update_read_regs();
            uint32_t written = 0;
            /* Runs in task context by design: i2c_slave_write takes the driver lock. */
            esp_err_t err = i2c_slave_write(s_slave, s_shadow, LINK_REG_COUNT, &written, 100);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "read reply failed: %s", esp_err_to_name(err));
            }
        } else {
            if (s_writes < 8) {
                ESP_LOGI(TAG, "master write #%lu: reg %u len %u",
                         (unsigned long)(s_writes + 1), evt.msg.len ? evt.msg.data[0] : 0,
                         (unsigned)evt.msg.len);
            }
            s_writes++;
            handle_write(&evt.msg);
        }
    }
}

static bool IRAM_ATTR on_receive(i2c_slave_dev_handle_t handle,
                                const i2c_slave_rx_done_event_data_t *evt, void *arg)
{
    (void)handle;
    (void)arg;
    BaseType_t woken = pdFALSE;
    link_event_t item = {.tx_request = false};
    size_t n = evt->length;
    if (n > sizeof(item.msg.data)) {
        n = sizeof(item.msg.data);
    }
    item.msg.len = (uint8_t)n;
    if (n) {
        memcpy(item.msg.data, evt->buffer, n);
    }
    xQueueSendFromISR(s_events, &item, &woken);
    return woken == pdTRUE;
}

static bool IRAM_ATTR on_request(i2c_slave_dev_handle_t handle,
                                const i2c_slave_request_event_data_t *evt, void *arg)
{
    (void)handle;
    (void)evt;
    (void)arg;
    BaseType_t woken = pdFALSE;
    link_event_t item = {.tx_request = true};
    xQueueSendFromISR(s_events, &item, &woken);
    return woken == pdTRUE;
}

esp_err_t i2c_link_init(void)
{
    s_events = xQueueCreate(8, sizeof(link_event_t));
    ESP_RETURN_ON_FALSE(s_events, ESP_ERR_NO_MEM, TAG, "queue");

    /* I2C slave driver version 2 (forced in sdkconfig.defaults): it exposes
     * on_receive/on_request and auto-arms the receive path, so the flags and
     * the addr_bit_len field below are the v2 names. 7-bit addressing. */
    i2c_slave_config_t cfg = {0};
    cfg.i2c_port = LINK_I2C_PORT;
    cfg.sda_io_num = LINK_SDA_GPIO;
    cfg.scl_io_num = LINK_SCL_GPIO;
    cfg.clk_source = I2C_CLK_SRC_DEFAULT;
    cfg.send_buf_depth = 32;
    cfg.receive_buf_depth = 16;
    cfg.slave_addr = LINK_I2C_ADDR;
    cfg.addr_bit_len = I2C_ADDR_BIT_LEN_7;
    cfg.intr_priority = 0;

    ESP_RETURN_ON_ERROR(i2c_new_slave_device(&cfg, &s_slave), TAG, "device");

    i2c_slave_event_callbacks_t cbs = {0};
    cbs.on_request = on_request;
    cbs.on_receive = on_receive;
    ESP_RETURN_ON_ERROR(i2c_slave_register_event_callbacks(s_slave, &cbs, NULL), TAG,
                        "callbacks");

    s_regs[1] = JAM_DEFAULT_BAND;
    s_regs[2] = JAM_DEFAULT_MODE;
    s_regs[3] = JAM_DEFAULT_CHANNEL;
    s_regs[4] = JAM_DEFAULT_HOP_MS / 10;
    s_regs[5] = LINK_VERSION;
    update_read_regs();

    if (xTaskCreate(link_task, "link", 4096, NULL, 6, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "slave 0x%02X on SDA %d / SCL %d", LINK_I2C_ADDR, LINK_SDA_GPIO,
             LINK_SCL_GPIO);
    return ESP_OK;
}
