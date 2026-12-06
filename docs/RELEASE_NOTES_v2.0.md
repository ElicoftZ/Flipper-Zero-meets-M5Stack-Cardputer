# Flipper Zero meets M5Stack Cardputer v2.0.0

Firmware for the **M5Stack Cardputer ADV** (ESP32-S3, 8 MB flash, no PSRAM). It ships as a single-app image; no PSRAM is required or used.

Compared with the previous public release, [v1.16 Part 1](https://github.com/ElicoftZ/Flipper-Zero-meets-M5Stack-Cardputer/releases/tag/1.16P1): 613 files changed, 53,772 insertions, 8,779 deletions, including the text-input directional navigation fix from PR #10.

## New apps

- **Macro Pad** adds programmable shortcuts over USB or Bluetooth LE. Set up profiles, key bindings and sequences, then trigger them from the Cardputer keyboard. The arrow keys replace the T-Embed encoder, and Enter supports single, double and long presses. Profiles can be copied, imported and exported.
- **BLE Detector** scans nearby Bluetooth LE advertisements and shows matches by category. It keeps up to 48 matching addresses in memory, and scanning temporarily interrupts Bluetooth serial.
- **RFID2 Reader**, **RFID detector**, **NFC Magic** and **Mifare Fuzzer** are in the built-in app menu. NFC and RFID features depend on a compatible external reader.

## Bluetooth LE

- **BLE radio lifecycle rewritten.** The NimBLE host task now self-terminates on shutdown instead of being deleted by the code that restarts it, so handing the radio between BLE Detector, BLE Spam, BLE Serial and Macro Pad no longer risks a stale task handle, a crash, or a dead menu after leaving an app.
- **Stale-stack recovery.** Starting the radio now checks the real host and controller state instead of trusting the cached "off" flag. If the stack is left half-initialized, it is fully torn down and brought back up rather than restarted on top of the old state.
- **BLE Detector** re-arms scanning after every pass and no longer leaks its match table.
- **BLE Spam** reports a radio start failure back to its UI and exits cleanly instead of crashing mid-scene.

## Wi-Fi and captive portal

- **Evil Portal now pops up.** The AP advertises itself as the DHCP DNS server (option 6 plus the `0x02` offer flag), so phones, tablets and laptops that join the network open the portal page automatically. Devices that don't auto-open can browse to **http://192.168.4.1**.
- **Hotspot Arcade** now hands out `192.168.4.1` as the DNS server (it previously handed out `172.0.0.1`, which nothing answered) and sends a valid `http://192.168.4.1/captive-api` URI in the RFC 8910 captive-portal option, so the sign-in prompt appears on both iOS and Android.

## Display and customization

- **Background gradients** in **Settings → Sound & Display** blend two to four preset or custom RGB colors. Choose vertical or horizontal direction and Linear, Smooth, Bands or Mirror. Set **Colors** to **2** to use two colors together.
- **Interface settings** include List, Wii, DSi, PS4, Vertical, C64, Compact, Momentum and Cover Flow menu layouts, plus lock-screen styles, battery display formats and a clock toggle.
- **Control Center** presents quick controls for qFlipper, USB Storage, Bluetooth, Mesh Clients, Big FAP Mode, the status LED and Dark Mode. Availability depends on system state.
- **Momentum settings** bring asset packs, main-menu customization, desktop and status bar options, file-browser settings, Dolphin settings, device naming, dark mode and left-handed display controls into one app.
- **Animation Customize** edits desktop animation settings. **Spoofing Options** adds a shell-color selector. **Module Pins** lets you configure IR, SPI, CC1101 and nRF24 signal pins and restore board defaults.
- **Backup Settings** saves and restores supported settings to the SD card, including Momentum settings and the main-menu layout.

## Stability and memory

- **USB sessions release TinyUSB.** Ending a USB HID session, leaving USB Storage, or disabling qFlipper tears down OTG and routes the port back to USB Serial/JTAG for flashing and console use.
- **Settings loading** uses a bounded 1 KiB read buffer.
- **Native app loader** pairs allocations with the correct free function and explains why native SD apps cannot run on this build.
- **JavaScript input widgets** preserve existing text and byte buffers when a resize fails, and byte input validates length before handing it to the UI.

## Compatibility and known limits

- **Cardputer ADV only for this image.** Use an SD card with the firmware's assets for features that depend on databases or saved data. The bundled app list is compiled into firmware.
- **No PSRAM.** Native `.fap` apps from SD need executable memory this build does not provide, so they will not launch. **DOOM** appears in the menu but is unsupported on the ADV.
- **Firmware / SD Update** is removed from the Settings menu in this build.
- Built-in apps inherited from earlier releases are not all new in v2.0.

## Install

- **Merged image (recommended):** `Flipper-cardputer_adv-merged.bin`, flash at offset **0x0**. Full flash erases saved settings.
- **App-only update:** `furi_esp32.bin`, flash at **0x10000**, which keeps the existing settings partition on devices already using this partition layout.
- Tested image: 3,196,624 bytes, SHA-256 `ed2fa06d84a1e759d49550607b8f05137c291249896a6d47b4f1f9d07d504b0a`.

Macro Pad and BLE Detector are adapted from the [T-Embed port](https://github.com/ElicoftZ/Momuntum_Flipper_For_T_Embed).
