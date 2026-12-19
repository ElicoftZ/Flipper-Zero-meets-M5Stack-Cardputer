# Flipper Zero meets M5Stack Cardputer

A port of the [Flipper Zero](https://flipperzero.one/) firmware to the **M5Stack Cardputer** and **M5Stack Cardputer ADV**. This project brings the Flipper Zero UI, services, and application framework to affordable ESP32-S3 hardware.

## Feature request

Fill the form in [https://tally.so/r/Z92aMz]

## Progress: 
**V2.0:** ![Progress](https://progress-bar.xyz/91)

 - Current Version: 
v2.0 Beta 4 on GitHub
https://github.com/ElicoftZ/Flipper-Zero-meets-M5Stack-Cardputer/releases/tag/v2.0-beta.4

## Discord [NEW SERVER IN LINK] 

Join the [Flipper Zero meets Cardputer Adv - Discord](https://discord.gg/FYBMDFmWRQ) [NEW&FIXED] for support, releases, and announcements.
to get updates 
## Supported Hardware

![M5Stack Cardputer](docs/img/pic1.png)

| Feature | M5Stack Cardputer (Standard) | M5Stack Cardputer ADV |
|---|---|---|
| **MCU** | ESP32-S3 (8 MB Flash, No PSRAM) | ESP32-S3 (8 MB Flash, No PSRAM) |
| **Display** | ST7789V2 240×135 RGB565 | ST7789V2 240×135 RGB565 |
| **Keyboard** | 56-key matrix via 74HC138 | 56-key matrix via TCA8418 (I2C) |
| **Sub-GHz (CC1101)** | — | Yes (SPI3 shared with SD) |
| **Cap LoRa (SX1262)** | — | Yes (SPI3: LoRa 915/868/433.920 MHz, GFSK, GNSS ATGM336H) |
| **GNSS** | — | Cap LoRa GNSS (G15/G13, 115200) or Grove unit (G2/G1, 9600) |
| **NRF24 (2.4 GHz)** | — | Yes (CE=4, CSN=6) |
| **Infrared (IR)** | TX (GPIO 44) | TX (GPIO 44) + RX (GPIO 1) |
| **Audio** | NS4168 I2S Speaker Amp | ES8311 I2S Codec (I2C) |
| **IMU (Motion)** | — | BMI270 (I2C) |
| **RGB LED** | — | WS2812 (GPIO 21) |
| **SD Card Slot** | Yes (SPI3) | Yes (SPI3) |

> Build target `m5stack_cardputer` is supported by both build scripts.


![M5Stack Cardputer Side](docs/img/pic2.png)

---
# **Frequent Question**
## Can i run flipper zero without SD card?
- Anwser: No, SD card is required to work properly
- Set up **[SD Card](https://github.com/ElicoftZ/Flipper-Zero-meets-M5Stack-Cardputer#setup-sd-card)**
## Where to get the files?
 - Answer:
 ![SD Card](docs/img/pic4.png)
## There is Custom Qflipper?
- Answer: Yes, But its just UI tweak.  You can use standard Qflipper. 
link: [QPuter](https://github.com/Adam-neeeds-help/QPuter) Thanks to Adam for make custom Qflipper.
---

## Navigation Key Mapping

The physical keyboard is fully mapped to navigate the Flipper Zero UI:

| Flipper Key | Cardputer Key |
|---|---|
| **Up** | `↑` (Fn + `;` keycap) |
| **Down** | `↓` (Fn + `.` keycap) |
| **Left** | `←` (Fn + `,` keycap) |
| **Right** | `→` (Fn + `/` keycap) |
| **OK** | `Enter` |
| **Back** | `Backspace` or `Esc` (`\`` keycap) |

*Full keyboard typing (printable ASCII characters) is supported in text fields.*

---
## Apps

### 📡 Wireless / RF

#### Sub-GHz
External CC1101 receiver/transmitter for 433–868 MHz signals.
- Receive & decode
- Read RAW: capture unknown waveforms to `.sub` files for later analysis
- Frequency analyzer with sweep & live RSSI
- Hopper: scan all preset bands during receive
- Transmit saved files; manual signal creation (frequency, modulation, protocol, key/serial/counter)
- Brute force / sub-brute attack with manufacturer dictionary
- Playlist for sequential transmit
- **TPMS decoding** — tire-pressure sensors: Schrader GG4, Citroën, Ford, Renault, Toyota (PMV107J) and a generic decoder; dedicated info view with editable sensor data
- **LoRa** *(Cap LoRa / SX1262)* — raw LoRa PHY: 915 / 868 / 433.920 MHz, SF7–12, BW 125/250/500 kHz, CR 4/5–4/8, preamble 8/12/16, CRC on/off, sync 0x12/0x34 and PWR −9/+5/+14/+22 dBm. **RANGE** presets Short/Medium/Long/Max (plus `custom`) and a link-budget reach row marked `est`. OK sends a 16-byte frame, a long OK opens a single 5 s RX window (RSSI/SNR + hex head). Raw PHY only — no LoRaWAN join, no encryption
- **Jammer** — one channel at a time over 300–348 / 387–464 / 779–928 MHz or all three, strategies CW / Flood / Sweep, and a **PWR** field (−9/+5/+14/+22 dBm on the SX1262, −15/0/7/12 dBm on the CC1101) shown next to its own reach `est` and the measured hop rate
- **Limitation:** OOK presets show `unsupported on Cap LoRa` on that radio, and the jammer's `CW` refuses with `no OOK on Cap LoRa` — the SX1262 has no OOK modulator and no constant carrier
- **Limitation:** AES-encrypted manufacturer keystores (`keeloq_mfcodes`, `nice_flor_s`, `alutech_at_4n`) are not decryptable on this port — only the plain-text `keeloq_mfcodes_user` works for Keeloq decoding.

#### Sub-GHz Remote
Multi-button remote layouts that batch saved `.sub` files. Map Up/Down/Left/Right/OK to individual transmit signals; switch between persistent remote profiles.

#### WiFi
Full WiFi pentest toolkit.
- **Scanner** — SSID, BSSID, channel, RSSI, auth mode
- **Connect** — auto-detect WPA/WPA2/WPA3, password input or saved password lookup (`/ext/wifi/<ssid>.txt`)
- **Deauther** — SSID-mode (single AP) or Channel-mode (all on channel)
- **Sniffer** — capture packets to PCAP
- **Handshake capture** — record EAPOL 4-way handshakes, optionally with deauth trigger
- **AirSnitch** — auto-bruteforce target with password list
- **Beacon Spam** — Funny SSIDs / Rickroll / Random / Custom
- **Network Scan / Port Scan** — host discovery + 19 common-port probe on the connected network
- **Web Crawler** — domain-based web crawler
- **Evil Portal** — captive portal with credential harvesting
  - Built-in templates: Google login, Router firmware update
  - Custom templates from `/ext/wifi/evil_portal/login_template/*.html` and `/ext/wifi/evil_portal/router_template/*.html` (filename = template name in dropdown)
  - Marker substitution: `%ERROR%`, `%SSID_OPTIONS%` (live AP scan)
  - Router-style verify flow: dropdown of real SSIDs, live WLAN re-auth check, captured-credentials screen on success, retry with error banner on fail
  - Pause/Resume of the AP from the run screen
  - Captured creds saved to `/ext/wifi/evil_portal/<ssid>_creds.csv`
  - **Internet bridge** *(new)* — optional STA uplink with NAPT + DNS forwarding so victims get real internet behind the portal; iOS captive-portal "Success" handling; uplink SSID/password configured in-app

#### GPS
- **GPS** — receiver status screen: fix state (`starting...`, `no GPS unit`, `receiver silent`, `waiting for fix`, `fix locked`), satellites, HDOP, altitude and both coordinates. Auto-detects at runtime across both UART pin pairs: Cap LoRa GNSS (G15/G13 @ 115200) or a Grove GNSS/custom GPS unit (G2/G1 @ 9600 or 115200); no receiver shows `no NMEA on Cap/Grove` and `check module/cable`. **OK** re-probes for a unit plugged in after the screen opened, **BACK** exits
- **Limits:** one receiver at a time — the Cap LoRa GNSS and any Grove GPS unit share one UART and are probed in turn, never read together. While a Grove GPS runs it owns GPIO1/GPIO2, so IR RX and the Grove I2C bus (NFC) are offline until it is released

#### Wardriving
- **Wardriving** — `Main menu → Wardriving`: Wi-Fi APs, BLE devices and Sub-GHz hits, each row stamped with the GNSS fix. Modes All / WiFi / BLE / Sub-GHz (Left/Right), **OK** start/stop, **BACK** exits. `All` time-slices the radios for 3 s each and never runs two at once. WiGLE 1.6 CSV in `/ext/wardriving/wr_<YYYYMMDD>_<HHMMSS>.csv`, plus `_sg.csv` in Sub-GHz mode
- **WiFi → Wardriving** — WiGLE 1.4 CSV, a GPX 1.1 track, KML 2.2 placemarks and a JSON session summary in `/ext/apps_data/wlan/wardrive_<base>.*`. Without a fix the position columns are 0 and GPX/KML get no waypoints

#### Mesh / Buddy *(ESP-NOW)*
Pair cheap headless ESP32 boards (**buddies**) to the T-Embed (**master**) over ESP-NOW to offload WiFi capture and run remote actions.
- Buddy discovery, pair/remove and live status from the lock menu → **Mesh Clients**
- **Device Identify** — make a paired buddy blink to locate it
- **WiFi handshake capture** — buddy passively captures EAPOL handshakes on a chosen channel (1–13)
- **Store-and-forward** — the buddy holds each complete handshake (M1–M4 + beacon) durably (RAM + NVS) per BSSID and delivers it as one acknowledged unit, surviving master absence and buddy reboots
- One `.pcap` per network written to `/ext/wifi/buddy_<name>_<ssid>.pcap`; "Handshake received" overlay on all mesh views
- Buddy firmware ships in this repo under [`buddy_firmware/`](buddy_firmware/) (standalone headless ESP-IDF project)

#### Bluetooth
- **BLE Spam** — `Main menu → Bluetooth → Spam`. Attacks: Apple Device Popup, Apple Action Modal, Apple NotYourDevice, Google FastPair (455+ models), MS SwiftPair, Samsung Buds, Samsung Watch, Xiaomi QuickConnect, Pair Spam (normal / Rickroll / Custom), Google Sink, Kitchen Sink (all brands) and Apple All-In-One. Kitchen Sink is the default pick and, like Apple All-In-One, starts at **50 ms** per packet; the speed ladder is 50–500 ms (Up/Down). The first packet is sent before the spam thread starts, so the screen is live immediately
- **BLE Walk** — passive scanner with GATT service/characteristic inspection
- **BLE Clone** *(dev)* — replicate active BLE advertisements
- **FindMy** — emulate Apple AirTag, Samsung SmartTag, Tile beacons (clone or generate keypairs)
- **HID** *(see below)* — keyboard/mouse/media remote over BLE
- **Bad USB** — via USB or BLE

#### NRF24 *(2.4 GHz, external nRF24L01)*
- **Spectrum analyzer** — live 2.4 GHz channel activity
- **Jammer** *(rewritten)* — one engine with switchable channel sources (Protocol / Manual / WiFi / Activity scan), strategies (CW / Flood / Turbo) and presets; configuration persists per source
- **MouseJacker** — inject keystrokes into vulnerable wireless mice/keyboards
- Also available as a FAP (`nRF24_jammer`)

#### Infrared
RMT-based TX + RX.
- Learn signals (auto-decoded or raw)
- Browse, edit, and send saved remotes
- Universal remotes: TV, AC, audio, projectors, fans, LED controllers (databases on SD)
- Brute force category-based databases
- Configurable IR pin and 5 V GPIO power
- Protocols: NEC, NEC42, Samsung32, RC5/RC5X, RC6, SIRC 12/15/20, Kaseikyo, RCA, Pioneer

### 🪪 NFC

#### NFC *(Grove unit: PN532 / WS1850S / ST25R3916)*
- Read, save, emulate, write NFC cards/tags
- **Hot-pluggable** — the app opens without the Grove unit and shows `not attached / plug the unit into Grove`; it starts scanning when one answers
- **Read watchdog** — the `Don't move` popup counts elapsed time and ends the wait after 20 s, frees the poller and drops back to Detect instead of hanging
- **Stage-named failures** — Detect and the dictionary attack name the activation step that stopped answering (`no tag / no ATQA`, `no UID / ATQA ok / no SDD`, `no SAK / UID ok / no SELECT`), and the dictionary attack shows one `Crack stopped` screen with a **Retry** button
- Manual card generation (custom UID/ATQA/SAK)
- Mifare Classic dictionary attack (system + user dictionaries)
- Mifare Ultralight-C dictionary unlock
- ISO15693 SLIX unlock with manual or stored DEF key
- FeliCa system info, MIFARE DESFire app inspection, EMV transaction history
- 14 supported protocols: ISO14443-3A/3B/4A/4B, ISO15693-3, FeliCa, MIFARE Classic/Ultralight/Plus/DESFire, SLIX, ST25TB, NTAG4xx, Type-4
- 30+ supported card auto-parsers (Charlie Card, Clipper, EMV, Gallagher, HID, Opal, Skylanders, Troika, …)

### ⌨️ HID / USB

#### Bad USB
HID payload runner for Ducky-script (`.txt`) files from `/ext/badusb/`.
- 16+ Ducky commands (DELAY, STRING, REPEAT, HOLD/RELEASE, MEDIA keys, mouse, ALT-CHAR/ALT-STRING, SYSRQ)
- Layouts under `/ext/badusb/assets/layouts/*.kl` (~30 included)
- Configurable USB VID/PID + device name
- BLE bonding with custom MAC and PIN-verify pairing
- Mouse movement, scroll, button emulation; per-character typing delay
- **Transport:** USB OTG (TinyUSB) on T-Embed, BLE on Waveshare

### 🛠 System / Tools

#### Python
Run `.py` files from `/ext/python` on the colour 240x135 screen with embedded MicroPython.
- **Main menu → Python**; Up/Down pick a script, **OK** runs it, **BACK** exits.
- The top sweep and left-edge pip move while the script runs; they stop on `done` / `error` / `stopped` and freeze if the app hangs.
- `print()` output and tracebacks scroll in the colour console; **UP/DOWN** scroll, **BACK** stops a running script, then returns to the list.
- RAM-gated like Meshtasic (WiFi/BLE stopped while it runs); scripts are single-file pure Python up to 16 KB, with no stdin, file I/O or hardware modules.
- First build only: run `bash tools/micropython_embed.sh` once to fill `components/micropython_embed`, then rebuild.

#### Lock Menu / System Toggles
The desktop lock menu doubles as the central system control panel (board-dependent, scrollable):
- **qFlipper** — enable the qFlipper desktop bridge (VID/PID spoof + CDC RPC) so the official qFlipper app can connect *(USB-OTG boards)*
- **USB Storage** — expose the SD card as a USB mass-storage device *(USB-OTG boards)*
- **Bluetooth** — toggle BLE on/off
- **Mesh Clients** — buddy discovery & control *(see Mesh / Buddy above)*
- **BIG FAP Mode** — Forces disable Bluetooth and Wifi to give enough Sram to run FAP
#### Archive
SD-card file browser with tabs per media type: Favorites, Sub-GHz, NFC, LF-RFID, Infrared, iButton, Bad USB, U2F, Apps, Internal, Browser. Pin/unpin favorites; copy, paste, rename, delete, create folder.

#### Crash record
A panic is captured before the chip reboots: reason, fault PC, exception cause, app/thread and up to 8 backtrace PCs go into the `crashlog` partition, the next boot mirrors them to `/ext/crashlog.txt`, adds one line to the diag ring and shows a **CRASH** screen (**OK** clear, **ESC** keep, auto-dismiss after 30 s).
- Symbolise the record with `python tools/decode_backtrace.py /ext/crashlog.txt`, from the partition (`esptool.py read_flash 0x620000 0x1000 crashlog.bin` then `--dump`), or from hand-copied PCs

### ⚙ Settings & General
Bluetooth, backlight, clock, dolphin/passport, expansion port, input, notification, power, storage, system info, factory reset. Animated dolphin desktop on idle. File-pack manifest at `/ext/Manifest` (qFlipper-style asset list — its presence suppresses the "No DB" boot animation).

The Dolphin Passport shows the device name. Change it in **Momentum → Misc → Device Name**. Firmware actions that count as deeds award XP, which determines level, and can improve mood. The **Dolphin Sad Timer** controls how quickly mood declines with inactivity. **Momentum → Dolphin** shows the current level, XP and mood and lets you adjust XP and mood.

On Cardputer ADV, press **G0** on the desktop to lock it. Press **G0** again to unlock or open the credential prompt. Any keyboard key still wakes the display from light sleep, and a G0 press used to wake the display leaves the lock state as it was. In **Settings → Desktop**, choose a password or a 4–10 digit PIN. Type either one on the keyboard and press **Enter**. Credential protection starts off. **Momentum → Interface → Lockscreen** provides **Lock On Boot**.

Enter a new password or PIN twice, write down the recovery code, then choose **Yes** to save. If you forget the credential, hold **G0** on the lock screen and enter the three letters and three digits. A correct recovery code unlocks the desktop and removes the credential. After 10 incorrect recovery attempts, use the regular password or PIN. For a credential set by an older build, change it in Desktop settings to generate a recovery code.

The welcome tour plays once on the first desktop boot, even without an SD card. Press **Enter** or **Right** to advance, **Left** to go back, or **Back** to skip. Replay it without rebooting from **Momentum → Misc → Show Momentum Intro**. In the Momentum Control Center grid, hold **Enter** on the brightness icon to open **Sound & Display**. To customize the six Control Center tiles, open **Settings → Desktop → Edit Control Center**: pick a tile, set it to any control (or None), or move/swap it to another slot; **Preview** shows the live customized grid (OK cycles the selected slot, arrows move the selection, Back returns to editing), then **Save layout** commits it or **Cancel** restores the previous layout. The saved layout loads in the Control Center instead of the fixed tile list, and **Use fixed layout** restores the default in the editor.

To change the desktop animation, place a pack in `asset_packs/<pack>/Anims` on the SD card, then select it in **Momentum → Interface → Graphics → Asset Pack** and exit to apply it. The included [Cardputer Night pack](sdcard/asset_packs/Cardputer_Night/Anims) contains two example animations, one with compiled `.bm` frames and the other with 1-bit `.png` frames.

---

## How to Flash

### Flash the Merged Binary Directly

After building, a single merged binary is automatically generated in the project root:

```powershell
# Flash the merged binary (using esptool)
esptool.py --chip esp32s3 -b 460800 write_flash 0x0 Flipper-cardputer_adv-merged.bin
```

---

## Setup SD Card

Most applications require database and asset files on an SD card. 
1. Format a MicroSD card to **FAT32**.
2. Download the SD card files from the releases section or use the starter files:
   [Flipper-cardputer_adv-sdcard.zip](https://github.com/ElicoftZ/Flipper-Zero-meets-M5Stack-Cardputer/releases/download/v2.0-beta.4/Flipper-cardputer_adv-sdcard.zip)
3. Extract the contents directly to the root of the MicroSD card **OR** sdcard folder in root and place inside of **sdcard** folder [Must put folder name sdcard] and insert it into your Cardputer.


![SD Folder](docs/img/pic3.png)
---

## Building from Source

### Prerequisites

1. Install **[ESP-IDF v5.4.1](https://docs.espressif.com/projects/esp-idf/en/v5.4.1/esp32s3/get-started/)**.
2. Source the ESP-IDF export script:
   * **Linux/macOS**: `source ~/esp/esp-idf/export.sh`
   * **Windows (Standard CMD)**: `C:\Espressif\frameworks\esp-idf-v5.4.1\export.bat`

### Building on Windows (Recommended Wrapper)

We provide a custom script `build_adv.bat` in the root folder that configures your ESP-IDF python environments and triggers the build:

```powershell
# Run the bat script directly
.\build_adv.bat
```

Or you can use `winbuild.py` manually:

```powershell
# Build Cardputer ADV (Default)
python winbuild.py build --board cardputer_adv

# Build Standard Cardputer
python winbuild.py build --board cardputer
```

### Building on Linux / macOS

```bash
# Build Cardputer ADV
./build.sh --board cardputer_adv --build-only

# Build Standard Cardputer
./build.sh --board cardputer --build-only
```

The merged image is written automatically (`Flipper-<board>-merged.bin`); no manual
`esptool merge_bin` step is needed.

No firmware binary or SD archive is committed to this repository. Each release
publishes five assets on the GitHub Releases page:

| Asset | Use |
|---|---|
| `Flipper-cardputer_adv-bootloader.bin` | manual flash at `0x0` |
| `Flipper-cardputer_adv-partition-table.bin` | manual flash at `0x8000` |
| `Flipper-cardputer_adv-app.bin` | manual flash at `0x10000` |
| `Flipper-cardputer_adv-merged.bin` | single-image flash at `0x0` |
| `Flipper-cardputer_adv-sdcard.zip` | extract to the SD card root |

Nothing is published to Pages and no firmware is served from the repository: the
GitHub release assets are the only download location.

---

## How to Install (Step-by-Step)

### Step 1: Flash the Firmware
You can flash the pre-compiled merged binary directly to your Cardputer:
1. Connect your M5Stack Cardputer to your PC using a USB-C cable.
2. Download `Flipper-cardputer_adv-merged.bin` from the latest GitHub release
   (or build it yourself).
3. Use `esptool.py` to write the image directly to the flash offset `0x0`:
   ```powershell
   esptool.py --chip esp32s3 -b 460800 write_flash 0x0 Flipper-cardputer_adv-merged.bin
   ```
   To flash the three parts separately, write `Flipper-cardputer_adv-bootloader.bin`
   at `0x0`, `Flipper-cardputer_adv-partition-table.bin` at `0x8000`, and
   `Flipper-cardputer_adv-app.bin` at `0x10000`.
   *(Alternatively, you can use the Espressif GUI Flash Download Tool).*

### Step 2: Prepare the MicroSD Card
The firmware requires specific asset files to run Flipper Zero apps:
1. Format a MicroSD card to **FAT32**.
2. Download **`Flipper-cardputer_adv-sdcard.zip`** from the same GitHub release.
   It is generated from `sd_card_build/` plus `sdcard/asset_packs/` by
   `tools/make_sdcard_zip.py`, so it matches the source tree.
3. Extract the ZIP contents directly to the root directory of your MicroSD card.
4. Insert the card into your Cardputer's SD slot.

### Step 3: Boot Up
1. Toggle the power switch on the Cardputer to turn it on.
2. The Flipper home screen will load, showing your digital pet on the desktop!

---

## Star History

<a href="https://www.star-history.com/?repos=elicoftz%2Fflipper-zero-meets-m5stack-cardputer&type=date&legend=top-left">
 <picture>
   <source media="(prefers-color-scheme: dark)" srcset="https://api.star-history.com/chart?repos=elicoftz/flipper-zero-meets-m5stack-cardputer&type=date&theme=dark&legend=top-left" />
   <source media="(prefers-color-scheme: light)" srcset="https://api.star-history.com/chart?repos=elicoftz/flipper-zero-meets-m5stack-cardputer&type=date&legend=top-left" />
   <img alt="Star History Chart" src="https://api.star-history.com/chart?repos=elicoftz/flipper-zero-meets-m5stack-cardputer&type=date&legend=top-left" />
 </picture>
</a>

-----


## Credits

* **[Next-Flip](https://github.com/Next-Flip/Momentum-Firmware)
* **[Sor3nt](https://github.com/Sor3nt/Flipper-Zero-ESP32-Port)** for the original Flipper Zero port for ESP32.
* **[0xhalloween](https://github.com/0xhalloween/Flipper-Zero-ESP32-ADV)** for adding the M5Stack Cardputer support.
* **Flipper Devices Inc.** for the original firmware and application framework.

For the full attribution list — project lineage, ported projects, per-app authors and
every bundled third-party library with its license — see **[CREDITS.md](CREDITS.md)**.


