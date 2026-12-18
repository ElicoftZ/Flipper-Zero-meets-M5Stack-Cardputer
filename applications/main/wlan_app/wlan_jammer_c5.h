#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <boards/board.h>
#include <driver/i2c.h>

/*
 * I2C master link to the external ESP32-C5 jammer (jammer/c5).
 *
 * Bus = the EXTERNAL Grove connector, never the internal keyboard bus:
 *   SDA = BOARD_PIN_QWIIC_SDA (GPIO2, yellow)
 *   SCL = BOARD_PIN_QWIIC_SCL (GPIO1, white)
 *   GND = black, 5V = red. Common ground with the C5 is mandatory.
 *
 * This firmware runs the LEGACY ESP-IDF I2C driver everywhere (keyboard,
 * power, touch, NFC/Grove). The legacy driver and driver_ng cannot share a
 * port - installing a driver_ng bus aborts the firmware with
 * "CONFLICT! driver_ng is not allowed to be used with this old driver".
 * Everything here is the legacy API for that reason.
 */
#ifdef BOARD_NFC_I2C_PORT
#define WJ_C5_I2C_PORT BOARD_NFC_I2C_PORT
#else
#define WJ_C5_I2C_PORT I2C_NUM_1
#endif

#ifdef BOARD_PIN_QWIIC_SDA
#define WJ_C5_SDA_GPIO BOARD_PIN_QWIIC_SDA
#else
#define WJ_C5_SDA_GPIO 2
#endif

#ifdef BOARD_PIN_QWIIC_SCL
#define WJ_C5_SCL_GPIO BOARD_PIN_QWIIC_SCL
#else
#define WJ_C5_SCL_GPIO 1
#endif

#define WJ_C5_ADDR       0x42
#define WJ_C5_HZ         100000
#define WJ_C5_TIMEOUT_MS 50

/* Register map, mirrored by the C5 (jammer/c5/main/i2c_link.c).
 * LINK_VERSION 0x13 added mode 5 (all-band, frame-count sweep) and retargeted
 * modes 3/4 to DSSS parks; the register count is unchanged. */
#define WJ_C5_REG_COUNT  16
#define WJ_C5_VERSION    0x13

/* reg 2 (mode) values, mirrored by jammer/c5/main/jammer.h. */
#define WJ_C5_BAND_24      0
#define WJ_C5_BAND_5G      1
#define WJ_C5_MODE_BEACON  0
#define WJ_C5_MODE_DEAUTH  1
#define WJ_C5_MODE_MIXED   2
/* WIDE: DSSS park on ch1/ch6/ch11 (~22 MHz lobes, >=300 ms each). It is a
 * wide park, NOT an HT40 pair: the C5 has no HT40. */
#define WJ_C5_MODE_WIDE    3
/* BLE: park on ch1/ch6/ch13 (covering adv 37/38/39), then the data grid. */
#define WJ_C5_MODE_BLE     4
/* ALLBAND: every channel of the band, visited by frame count instead of a
 * dwell timer. The fastest full-band revisit the C5 can do. */
#define WJ_C5_MODE_ALLBAND 5

#define WJ_C5_REG_CMD       0
#define WJ_C5_REG_BAND      1
#define WJ_C5_REG_MODE      2
#define WJ_C5_REG_CHANNEL   3
#define WJ_C5_REG_HOP       4
#define WJ_C5_REG_VERSION   5
#define WJ_C5_REG_FRAMES    6
#define WJ_C5_REG_LIVE_CH   10
#define WJ_C5_REG_LIVE_BAND 11
#define WJ_C5_REG_ERROR     12
#define WJ_C5_REG_DEAUTHS   13
#define WJ_C5_REG_HEARTBEAT 15

#define WJ_C5_SCAN_MAX_ACK 8

/* Everything the link knows about itself, for the on-screen diagnostics. */
typedef struct {
    bool bus_ok;      /* Grove master driver installed, pins routed to I2C */
    bool present;     /* the register map answered with WJ_C5_VERSION */
    bool scanned;     /* a full bus scan has run since the last init */
    uint8_t version;  /* register 5 of the C5 */
    uint8_t ack_count;              /* devices that ACKed during the scan */
    uint8_t ack_addr[WJ_C5_SCAN_MAX_ACK];
    uint8_t last_error;             /* low byte of the last esp_err_t */
} WlanJammerC5Info;

/* Installs (or adopts) the Grove bus. Safe to call on every probe. */
bool wj_c5_init(void);
void wj_c5_deinit(void);

/* Full map read. Zeroes the buffer on failure so no stale map is ever
 * mistaken for a live C5. */
bool wj_c5_read(uint8_t out[WJ_C5_REG_COUNT]);
bool wj_c5_write(uint8_t reg, uint8_t value);

/* Reclaims the bus, scans 0x08..0x77, then reads the register map.
 * Fills info, never blocks longer than ~0.5 s with nothing on the bus. */
void wj_c5_probe(WlanJammerC5Info* info);
