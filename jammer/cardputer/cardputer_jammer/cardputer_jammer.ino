/*
 * cardputer_jammer — Cardputer as I2C master, ESP32-C5 as the dual-band
 * 802.11 jammer slave.
 *
 * Board:  M5Stack Cardputer (ESP32-S3)
 * FQBN:   esp32:esp32:m5stack_cardputer   (or m5stack:esp32:m5stack_cardputer)
 * Libs:   M5Cardputer (pulls M5Unified + M5GFX)
 *
 * Wiring, Grove PORT.A on the Cardputer -> ESP32-C5 DevKitC header:
 *   black  GND  -> GND        (mandatory, the bus floats without it)
 *   red    5V   -> 5V
 *   yellow G2   -> C5 GPIO4   (SDA)
 *   white  G1   -> C5 GPIO5   (SCL)
 *
 * Keys:
 *   1  jam 2.4 GHz       2  jam 5 GHz
 *   m  cycle mode        c  cycle channel (0 = hop the band)
 *   r  resync            s / space  stop
 */

#include <M5Cardputer.h>
#include <Wire.h>

/* M5Unified opens the internal bus on Wire (GPIO 8/9); PORT.A is a second
 * controller here so the two never fight over pins 1/2. */
#define BUS Wire1

static const uint8_t  kAddr      = 0x42;
static const uint8_t  kRegCmd    = 0x00;
static const uint8_t  kRegBand   = 0x01;
static const uint8_t  kRegMode   = 0x02;
static const uint8_t  kRegChan   = 0x03;
static const uint8_t  kRegHop    = 0x04;
static const uint8_t  kMapLen    = 16;
static const uint16_t kDwellMs   = 120;

static const uint8_t kCh2g[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
static const uint8_t kCh5g[] = {36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108,
                                112, 116, 120, 124, 128, 132, 136, 140, 144,
                                149, 153, 157, 161, 165};

static void syncStatus(void);

static uint8_t  g_band   = 0;   /* 0 = 2.4 GHz, 1 = 5 GHz */
static uint8_t  g_mode   = 2;   /* 0 beacon, 1 deauth, 2 mixed */
static uint8_t  g_chan   = 0;   /* 0 = hop */
static uint8_t  g_status = 0;
static uint8_t  g_airCh  = 0;
static uint8_t  g_airBand = 0;
static uint8_t  g_err    = 0;
static uint8_t  g_ver    = 0;
static uint32_t g_frames = 0;
static uint16_t g_deauths = 0;
static bool     g_link   = false;

static const char *modeName(uint8_t m)
{
    switch (m) {
    case 0: return "BEACON";
    case 1: return "DEAUTH";
    default: return "MIXED";
    }
}

static const char *statusName(uint8_t s)
{
    switch (s) {
    case 1: return "RUNNING";
    case 2: return "FAULT";
    default: return "IDLE";
    }
}

static bool writeReg(uint8_t reg, uint8_t val)
{
    BUS.beginTransmission(kAddr);
    BUS.write(reg);
    BUS.write(val);
    return BUS.endTransmission() == 0;
}

static bool readMap(uint8_t *out, uint8_t len)
{
    if (BUS.requestFrom((int)kAddr, (int)len) != len) {
        return false;
    }
    for (uint8_t i = 0; i < len; i++) {
        out[i] = (uint8_t)BUS.read();
    }
    return true;
}

static void applyRemoteConfig(void)
{
    writeReg(kRegBand, g_band);
    writeReg(kRegMode, g_mode);
    writeReg(kRegChan, g_chan);
    writeReg(kRegHop, (uint8_t)(kDwellMs / 10));
}

static void startJam(void)
{
    applyRemoteConfig();
    writeReg(kRegCmd, 1);
    syncStatus();
}

static void stopJam(void)
{
    writeReg(kRegCmd, 2);
    syncStatus();
}

static void syncStatus(void)
{
    uint8_t m[kMapLen];
    if (!readMap(m, sizeof(m))) {
        g_link = false;
        return;
    }
    g_link    = true;
    g_status  = m[0];
    g_ver     = m[5];
    g_frames  = (uint32_t)m[6] | ((uint32_t)m[7] << 8) | ((uint32_t)m[8] << 16) |
                ((uint32_t)m[9] << 24);
    g_airCh   = m[10];
    g_airBand = m[11];
    g_err     = m[12];
    g_deauths = (uint16_t)(m[13] | (uint16_t)(m[14] << 8));
}

static void cycleChannel(void)
{
    if (g_band == 0) {
        const uint8_t n = sizeof(kCh2g) / sizeof(kCh2g[0]);
        int idx = 0;
        for (uint8_t i = 0; i < n; i++) {
            if (kCh2g[i] == g_chan) {
                idx = i + 1;
                break;
            }
        }
        g_chan = (idx >= n) ? 0 : kCh2g[idx];
    } else {
        const uint8_t n = sizeof(kCh5g) / sizeof(kCh5g[0]);
        int idx = 0;
        for (uint8_t i = 0; i < n; i++) {
            if (kCh5g[i] == g_chan) {
                idx = i + 1;
                break;
            }
        }
        g_chan = (idx >= n) ? 0 : kCh5g[idx];
    }
}

static void draw(void)
{
    auto &d = M5Cardputer.Display;
    d.fillScreen(TFT_BLACK);
    d.setTextColor(TFT_GREEN, TFT_BLACK);
    d.setTextSize(1);
    d.setCursor(4, 4);
    d.print("C5 JAMMER LINK  v");
    d.printf("%02X", g_ver);
    if (!g_link) {
        d.setTextColor(TFT_RED, TFT_BLACK);
        d.setCursor(150, 4);
        d.print("NO C5");
    }

    d.setTextColor(TFT_WHITE, TFT_BLACK);
    d.setCursor(4, 22);
    d.printf("BAND %s  MODE %s", g_band ? "5 GHz" : "2.4 GHz", modeName(g_mode));

    d.setCursor(4, 38);
    if (g_chan == 0) {
        d.print("CH   HOP");
    } else {
        d.printf("CH   %u", g_chan);
    }
    d.setCursor(120, 38);
    d.printf("AIR %u", g_airCh);

    d.setCursor(4, 54);
    if (g_status == 1) {
        d.setTextColor(TFT_GREEN, TFT_BLACK);
    } else if (g_status == 2) {
        d.setTextColor(TFT_RED, TFT_BLACK);
    } else {
        d.setTextColor(TFT_YELLOW, TFT_BLACK);
    }
    d.printf("STATE %s", statusName(g_status));

    d.setTextColor(TFT_WHITE, TFT_BLACK);
    d.setCursor(4, 70);
    d.printf("FRAMES %lu", (unsigned long)g_frames);
    d.setCursor(4, 86);
    d.printf("DEAUTH %u   ERR %02X", g_deauths, g_err);

    d.setTextColor(TFT_DARKGREY, TFT_BLACK);
    d.setCursor(4, 110);
    d.print("1:2.4 2:5G m:mode c:ch r:sync s:stop");
}

static void handleKey(char c)
{
    switch (c) {
    case '1':
        g_band = 0;
        g_chan = 0;
        startJam();
        break;
    case '2':
        g_band = 1;
        g_chan = 0;
        startJam();
        break;
    case 'm':
        g_mode = (uint8_t)((g_mode + 1) % 3);
        applyRemoteConfig();
        break;
    case 'c':
        cycleChannel();
        applyRemoteConfig();
        break;
    case 'r':
        syncStatus();
        break;
    case 's':
        stopJam();
        break;
    default:
        return;
    }
    draw();
}

void setup(void)
{
    Serial.begin(115200);
    M5Cardputer.begin();
    M5Cardputer.Display.setRotation(1);
    M5Cardputer.Display.setBrightness(120);

    BUS.begin(2, 1, 100000);
    BUS.setTimeOut(60);

    delay(80);
    syncStatus();
    draw();
}

void loop(void)
{
    M5Cardputer.update();

    if (M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed()) {
        auto ks = M5Cardputer.Keyboard.keysState();
        for (auto c : ks.word) {
            handleKey(c);
        }
        if (ks.space) {
            handleKey('s');
        }
        if (ks.enter) {
            startJam();
        }
    }

    static uint32_t last = 0;
    if (millis() - last > 500) {
        last = millis();
        syncStatus();
        draw();
    }
    delay(15);
}
