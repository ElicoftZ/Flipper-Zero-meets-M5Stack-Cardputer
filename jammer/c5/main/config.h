#pragma once

/*
 * ESP32-C5 <-> M5Stack Cardputer I2C link.
 *
 * C5 runs the I2C *slave* peripheral, the Cardputer is the master.
 * Grove port on the Cardputer: SDA = GPIO2 (yellow), SCL = GPIO1 (white),
 * GND = black, 5V = red. Both boards are 3.3 V logic, common ground is
 * mandatory or the bus floats and every read returns 0xFF.
 *
 * These GPIOs are the C5-DevKitC-1 J1 header defaults; change them here if
 * your board wires the bus elsewhere. Avoid GPIO 27/28 (USB) and the strapping
 * pins 2/3/27 on the C5 devkit.
 */
#define LINK_I2C_PORT       0
#define LINK_SDA_GPIO       4
#define LINK_SCL_GPIO       5
#define LINK_I2C_ADDR       0x42   /* 7-bit address the Cardputer talks to */
#define LINK_BUS_HZ         100000 /* Cardputer master clock; slave follows */

#define LINK_REG_COUNT      16
/* 0x13: mode 5 (all-band) added; mode 3 is now the DSSS-wide park. */
#define LINK_VERSION        0x13

/* Traffic defaults applied at boot before the master writes anything. */
#define JAM_DEFAULT_BAND    0      /* 0 = 2.4 GHz, 1 = 5 GHz */
#define JAM_DEFAULT_MODE    2      /* 0 beacon, 1 deauth, 2 mixed */
#define JAM_DEFAULT_CHANNEL 0      /* 0 = hop the whole band */
#define JAM_DEFAULT_HOP_MS  120    /* dwell per channel */
#define JAM_MIN_HOP_MS      30
#define JAM_MAX_HOP_MS      1000

/*
 * 84 is the top of esp_wifi_set_max_tx_power's 0.25 dBm range [8, 84], which
 * the driver maps to country max_tx_power 20 dBm (80, 76 and 72 all land on the
 * same 20 dBm rung). Writing 84 pins the PA ceiling without leaving headroom
 * the radio would otherwise leave unused.
 */
#define JAM_TX_POWER        84

/*
 * Modern silicon validates the channel against the country entry, and the default
 * "01" world-safe entry only allows 1..11. Policy MANUAL with nchan 13 is what
 * makes esp_wifi_set_channel(12) and (13) succeed at all.
 */
#define JAM_COUNTRY_NCHAN   13
#define JAM_COUNTRY_POWER   80     /* 20 dBm ceiling in the country entry */
