#include "frames.h"

#include <string.h>

#include "esp_random.h"

#define FC_BEACON    0x0080
#define FC_DISASSOC  0x00A0
#define FC_DEAUTH    0x00C0

#define HDR_LEN      24
#define BEACON_FIXED 12
#define DEAUTH_LEN   (HDR_LEN + 2)

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

static void put_fc(uint8_t *buf, uint16_t fc)
{
    put_le16(buf, fc);
}

/* Sequence control: fragment bits are always zero, sequence counts modulo 4096. */
static void put_seq(uint8_t *buf, uint32_t seq)
{
    put_le16(buf + 22, (uint16_t)((seq & 0x0FFF) << 4));
}

/*
 * Locally administered, unicast MAC. The 0x02 bit keeps the address out of the
 * globally assigned space so nothing on the air claims a real vendor OUI.
 */
static void random_mac(uint8_t *mac)
{
    esp_fill_random(mac, 6);
    mac[0] = (uint8_t)((mac[0] | 0x02) & 0xFE);
}

static size_t write_ssid_ie(uint8_t *buf, size_t cap, size_t off)
{
    static const char charset[] =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.";
    uint32_t len = 1 + (esp_random() % 20);
    if (off + 2 + len > cap) {
        return 0;
    }
    buf[off++] = 0; /* SSID element id */
    buf[off++] = (uint8_t)len;
    for (uint32_t i = 0; i < len; i++) {
        buf[off++] = (uint8_t)charset[esp_random() % (sizeof(charset) - 1)];
    }
    return off;
}

int frame_beacon(uint8_t *buf, size_t cap, uint8_t channel, uint32_t seq)
{
    static const uint8_t rates[8] = {0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24};
    const size_t fixed_end = HDR_LEN + BEACON_FIXED;
    /* SSID IE worst case 2 + 20, rates IE 10, DS IE 3. */
    const size_t worst = fixed_end + 22 + 10 + 3;

    if (cap < worst) {
        return -1;
    }
    memset(buf, 0, fixed_end);

    put_fc(buf, FC_BEACON);
    memset(buf + 4, 0xFF, 6);   /* DA: broadcast */
    random_mac(buf + 10);       /* SA */
    memcpy(buf + 16, buf + 10, 6); /* BSSID == SA */
    put_seq(buf, seq);

    /* fixed parameters: timestamp stays zero, 100 TU interval */
    uint16_t capability = 0x0401; /* ESS + short slot time */
    if (channel >= 36) {
        capability |= 0x0100; /* spectrum management is mandatory on 5 GHz */
    }
    buf[32] = 100;
    buf[33] = 0;
    put_le16(buf + 34, capability);

    size_t off = fixed_end;
    off = write_ssid_ie(buf, cap, off);
    if (off == 0) {
        return -1;
    }

    if (off + 10 > cap) {
        return -1;
    }
    buf[off++] = 1; /* supported rates */
    buf[off++] = 8;
    memcpy(buf + off, rates, sizeof(rates));
    off += sizeof(rates);

    if (off + 3 > cap) {
        return -1;
    }
    buf[off++] = 3; /* DS parameter set */
    buf[off++] = 1;
    buf[off++] = channel;

    return (int)off;
}

int frame_deauth(uint8_t *buf, size_t cap, uint32_t seq)
{
    if (cap < DEAUTH_LEN) {
        return -1;
    }
    memset(buf, 0, DEAUTH_LEN);

    put_fc(buf, FC_DEAUTH);
    memset(buf + 4, 0xFF, 6);      /* DA: broadcast */
    random_mac(buf + 10);          /* SA: spoofed AP */
    memcpy(buf + 16, buf + 10, 6); /* BSSID */
    put_seq(buf, seq);

    buf[24] = 0x07; /* reason 7 */
    buf[25] = 0x00;
    return DEAUTH_LEN;
}

int frame_disassoc(uint8_t *buf, size_t cap, uint32_t seq)
{
    if (cap < DEAUTH_LEN) {
        return -1;
    }
    memset(buf, 0, DEAUTH_LEN);

    put_fc(buf, FC_DISASSOC);
    memset(buf + 4, 0xFF, 6);
    random_mac(buf + 10);
    memcpy(buf + 16, buf + 10, 6);
    put_seq(buf, seq);

    buf[24] = 0x08; /* reason 8 */
    buf[25] = 0x00;
    return DEAUTH_LEN;
}
