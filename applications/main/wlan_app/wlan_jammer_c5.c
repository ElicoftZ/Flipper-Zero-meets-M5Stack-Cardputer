#include "wlan_jammer_c5.h"

#include <string.h>

#include <furi.h>

/* True while the Grove bus is usable. */
static bool s_bus_ready = false;
/* True only when THIS module installed the driver; an adopted bus that the NFC
 * HAL or the M5Unit probe owns is never torn down by us. */
static bool s_bus_owned = false;

static void wj_c5_apply_config(void) {
    i2c_config_t conf = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = WJ_C5_SDA_GPIO,
        .scl_io_num = WJ_C5_SCL_GPIO,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = WJ_C5_HZ,
    };
    i2c_param_config(WJ_C5_I2C_PORT, &conf);
}

bool wj_c5_init(void) {
    if(s_bus_ready) return true;

    i2c_config_t conf = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = WJ_C5_SDA_GPIO,
        .scl_io_num = WJ_C5_SCL_GPIO,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = WJ_C5_HZ,
    };

    /* An install failure means another owner already holds the port: adopt it.
     * param_config is applied either way because the M5Unit IR probe re-muxes
     * G1/G2 to plain GPIO when no unit answers, which silently kills the bus
     * for everyone until it is routed back. */
    s_bus_owned = (i2c_driver_install(WJ_C5_I2C_PORT, conf.mode, 0, 0, 0) == ESP_OK);

    esp_err_t err = i2c_param_config(WJ_C5_I2C_PORT, &conf);
    if(err != ESP_OK) {
        if(s_bus_owned) {
            i2c_driver_delete(WJ_C5_I2C_PORT);
            s_bus_owned = false;
        }
        return false;
    }

    s_bus_ready = true;
    return true;
}

void wj_c5_deinit(void) {
    if(s_bus_ready && s_bus_owned) {
        i2c_driver_delete(WJ_C5_I2C_PORT);
    }
    s_bus_ready = false;
    s_bus_owned = false;
}

/* Re-routes the Grove pins back to the I2C peripheral after anything else on
 * the firmware re-used them. */
static void wj_c5_recover(void) {
    if(!s_bus_ready) {
        (void)wj_c5_init();
        return;
    }
    wj_c5_apply_config();
}

bool wj_c5_read(uint8_t out[WJ_C5_REG_COUNT]) {
    if(!out) return false;
    if(!s_bus_ready && !wj_c5_init()) return false;

    /* The C5 answers any read with its full 16-byte shadow map from reg 0. */
    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (uint8_t)((WJ_C5_ADDR << 1) | I2C_MASTER_READ), true);
    i2c_master_read(cmd, out, WJ_C5_REG_COUNT, I2C_MASTER_LAST_NACK);
    i2c_master_stop(cmd);

    esp_err_t err = i2c_master_cmd_begin(WJ_C5_I2C_PORT, cmd, pdMS_TO_TICKS(WJ_C5_TIMEOUT_MS));
    i2c_cmd_link_delete(cmd);

    if(err != ESP_OK) {
        /* Never leave a half-filled map behind for the caller to read. */
        memset(out, 0, WJ_C5_REG_COUNT);
        wj_c5_recover();
        return false;
    }
    return true;
}

bool wj_c5_write(uint8_t reg, uint8_t value) {
    if(!s_bus_ready && !wj_c5_init()) return false;

    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (uint8_t)((WJ_C5_ADDR << 1) | I2C_MASTER_WRITE), true);
    i2c_master_write_byte(cmd, reg, true);
    i2c_master_write_byte(cmd, value, true);
    i2c_master_stop(cmd);

    esp_err_t err = i2c_master_cmd_begin(WJ_C5_I2C_PORT, cmd, pdMS_TO_TICKS(WJ_C5_TIMEOUT_MS));
    i2c_cmd_link_delete(cmd);

    if(err != ESP_OK) {
        wj_c5_recover();
        return false;
    }
    return true;
}

/* Address-only transaction: a device that ACKs shows up here even when it does
 * not speak the C5 register map. Short timeout because an empty bus answers
 * every probe with a timeout. */
static esp_err_t wj_c5_ping_addr(uint8_t addr) {
    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (uint8_t)((addr << 1) | I2C_MASTER_WRITE), true);
    i2c_master_stop(cmd);
    esp_err_t err = i2c_master_cmd_begin(WJ_C5_I2C_PORT, cmd, pdMS_TO_TICKS(4));
    i2c_cmd_link_delete(cmd);
    return err;
}

static void wj_c5_scan(WlanJammerC5Info* info) {
    info->ack_count = 0;
    info->scanned = true;

    for(uint16_t addr = 0x08; addr <= 0x77; addr++) {
        if(wj_c5_ping_addr((uint8_t)addr) != ESP_OK) continue;
        if(info->ack_count < WJ_C5_SCAN_MAX_ACK) {
            info->ack_addr[info->ack_count] = (uint8_t)addr;
        }
        info->ack_count++;
    }
}

void wj_c5_probe(WlanJammerC5Info* info) {
    if(!info) return;

    memset(info, 0, sizeof(WlanJammerC5Info));
    info->bus_ok = wj_c5_init();
    if(!info->bus_ok) {
        info->last_error = 2;
        return;
    }

    wj_c5_scan(info);

    uint8_t map[WJ_C5_REG_COUNT];
    if(wj_c5_read(map)) {
        info->version = map[WJ_C5_REG_VERSION];
        info->present = (info->version == WJ_C5_VERSION);
    } else {
        info->last_error = 1;
    }
}
