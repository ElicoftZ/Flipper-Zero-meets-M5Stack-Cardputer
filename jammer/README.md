# ESP32-C5 dual-band jammer + Cardputer master

Two firmwares over one 4-wire I2C link.

```
Cardputer (ESP32-S3, I2C master)  --Grove I2C-->  ESP32-C5 (I2C slave, radio)
   display + keyboard                               2.4 / 5 GHz 802.11 TX
```

## In-firmware app — `applications/main/wifi_jammer`

The Cardputer firmware in this repo now ships a **WiFi Jammer** app in its menu
(`fam_config.py` gained a `wifi_jammer` entry). It picks where the traffic comes
from:

| Source | Radio | Band |
|--------|-------|------|
| `Cardputer S3` | ESP32-S3, local `esp_wifi` | 2.4 GHz only |
| `ESP32-C5` | external board over Grove I2C | 2.4 and 5 GHz |

The C5 entry is a **locked** submenu item — the lock shows until the register
probe gets a valid `0x12` version byte from `0x42` on the Grove bus. While it is
locked, OK does nothing but show `C5 not connected / Grove SDA2/SCL1 -> C5
SDA4/SCL5`, and the band item is locked for the S3 source too ("S3 radio is 2.4
GHz only"). The app re-probes at 4 Hz, so plugging the C5 in unlocks the source
live; unplugging it while selected drops back to S3 and stops the run.

Menu: source, band, mode (beacon / deauth / mixed), channel (`HOP` or fixed),
`Start jamming`. The run screen shows state, mode, configured and live channel,
frame count, C5 version and the last error byte. Back = stop, and leaving by any
route stops the radio.

```bash
cmd //c jammer/build_fw.bat build      # build_cardputer_adv, D: install paths
```

Verified: the whole firmware configures and links with the app in the generated
registry (`{.app = wifi_jammer_app, .name = "WiFi Jammer", ...}`), all seven
objects compile warning-free, `furi_esp32.bin` 3,376,240 bytes.

## Hardware

| Grove PORT.A (Cardputer) | Wire   | ESP32-C5 DevKitC-1 |
|--------------------------|--------|--------------------|
| GND                      | black  | GND                |
| 5V                       | red    | 5V                 |
| GPIO2                    | yellow | GPIO4 (SDA)        |
| GPIO1                    | white  | GPIO5 (SCL)        |

Common ground is not optional: without it every read comes back `0xFF` and the
link reports `NO C5`. Both boards are 3.3 V logic. The Grove port carries 10 kΩ
pull-ups on G1/G2; a short jumper run works as-is, a long one wants 4.7 kΩ to
3.3 V on the C5 side. TX bursts pull ~350 mA peak, so power the C5 from USB
rather than from the Cardputer battery rail.

## Firmware A — `c5/` (jammer)

ESP-IDF v5.4.1 or newer. v5.4.1 carries C5 support behind `--preview` (v0.1
silicon) and already has `WIFI_BAND_MODE_*`; v5.5.1+ is the production v1.0
support. Verified building on v5.4.1 with `CONFIG_SOC_WIFI_SUPPORT_5G=y` and the
I2C slave v2 driver.

```bash
# Windows, from bash (build_c5.bat clears MSYSTEM, which ESP-IDF refuses):
cd jammer
cmd //c build_c5.bat --preview set-target esp32c5
cmd //c build_c5.bat --preview build
cmd //c build_c5.bat --preview -p COM5 flash monitor
```

`build_c5.bat` hard-codes the install paths (`D:\Espressif\frameworks\esp-idf-v5.4.1`,
the idf5.4 python env, the riscv32 toolchain, `ESP_ROM_ELF_DIR`). Edit the four
variables at the top for a different install. On Linux/macOS the normal
`idf.py set-target esp32c5 build flash` works.

ESP32-C5 is flagged **preview** in IDF v5.4.1 — that is the v0.1 silicon support,
not the mass-production v1.0 support that landed in v5.5.1. It builds here
(791,104-byte image, 5 GHz and the I2C slave v2 driver both compiled in), but if
your C5 is a production chip and esptool refuses the revision or the image
resets in a loop, install v5.5.2+ and build with that instead.

What it does:

- Wi-Fi driver in STA mode, no AP configured, promiscuous RX enabled with a
  filter that drops every received frame, power save off, HT20.
- `esp_wifi_set_band_mode()` switches the radio between `WIFI_BAND_MODE_2G_ONLY`
  and `WIFI_BAND_MODE_5G_ONLY`. The C5 is single-band per radio — it never
  transmits on both bands at once, so a "dual-band jammer" is a band-hopper,
  not a simultaneous one.
- `esp_wifi_set_channel()` walks the band; `esp_wifi_80211_tx()` blasts frames.
  The API takes beacon, probe request/response, action and non-QoS data frames
  only — no encrypted or QoS frames, which is all this needs.
- Modes: beacon flood (random BSSID + random SSID per frame, DS param set to
  the live channel), deauth/disassoc flood (broadcast, spoofed BSSID, reason 7
  and 8), and mixed.

5 GHz channel set is UNII-1..UNII-3 including the DFS range 52–144. Regulatory
domain on the C5 devkit is `WORLD` by default; DFS channels are transmitted
without CAC, which is what a jamming loop wants and what a normal AP is not
allowed to do.

### I2C register map (slave address `0x42`)

Writes are `[reg, value]`. Reads are always the full 16-byte map from register 0.

| Reg | W (master → C5) | R (C5 → master) |
|-----|-----------------|-----------------|
| 0 | command: 1 start, 2 stop, 3 ping | status: 0 idle, 1 running, 2 faulted |
| 1 | band: 0 = 2.4 GHz, 1 = 5 GHz | configured band |
| 2 | mode: 0 beacon, 1 deauth, 2 mixed | configured mode |
| 3 | channel: 0 = hop band, else fixed | configured channel |
| 4 | dwell in 10 ms units (3..100) | configured dwell |
| 5 | — | firmware version (`0x12`) |
| 6..9 | — | frames transmitted, LE32 |
| 10 | — | channel currently on the air |
| 11 | — | band actually applied by the radio |
| 12 | — | last `esp_err_t` low byte |
| 13..14 | — | deauth + disassoc count, LE16 |
| 15 | — | heartbeat, bumps on ping |

`i2c_link.c` answers read requests from a task (the driver requires
`i2c_slave_write` outside ISR context) using the `on_request`/`on_receive`
callbacks, so the master can clock-stretch while the shadow map refreshes.
Those two callback names come from I2C slave driver **v2**, which
`sdkconfig.defaults` forces on with `CONFIG_I2C_ENABLE_SLAVE_DRIVER_VERSION_2`;
under the v1 driver the callback is called `on_recv_done` and the receive path
is not auto-armed.

## Firmware B — `cardputer/` (master + UI)

Arduino core for ESP32 (3.x), library `M5Cardputer`.

```bash
arduino-cli core install esp32:esp32
arduino-cli lib install M5Cardputer
cd jammer/cardputer/cardputer_jammer
arduino-cli compile --fqbn esp32:esp32:m5stack_cardputer .
arduino-cli upload -p COM4 --fqbn esp32:esp32:m5stack_cardputer .
```

The sketch drives the external bus on `Wire1` at 100 kHz so it never collides
with M5Unified's internal bus on `Wire`.

| Key | Action |
|-----|--------|
| `1` | jam 2.4 GHz (start) |
| `2` | jam 5 GHz (start) |
| `m` | cycle beacon / deauth / mixed |
| `c` | cycle channel, wraps to HOP (whole band) |
| `r` | resync register map |
| `s` or space | stop |

Screen shows band, mode, configured channel, live air channel, state, frame
count, deauth count and the last error byte. `NO C5` means the slave never
answered — check ground, then SDA/SCL swap.

## Tuning

- 2.4 GHz: dwell 80–120 ms per channel covers 1–13 in ~1.6 s. Higher dwell
  concentrates air time on one AP you care about; lower spread means clients
  re-associate between passes.
- 5 GHz: dwell 100–150 ms. 25 channels is a long sweep; fix the channel on the
  AP you want if the target is known.
- Frames per burst is `FRAMES_PER_BURST` in `jammer.c` (6 today). Raising it
  pushes more frames per channel dwell at the cost of yield time; drop it if
  the IDLE task starves and the watchdog bites.
- `en_sys_seq` on `esp_wifi_80211_tx()` is `true` for deauth/disassoc so the
  driver stamps sequence numbers, `false` for beacons where the frame carries
  its own.
