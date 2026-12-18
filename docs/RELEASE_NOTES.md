# Release notes

## 2.0-beta.4

**V2.0 Beta 4 — M5Stack Cardputer ADV**

### New features

- **BLE Spam at 100 ms** — the default payload rotation is 100 ms, with the controller repeating each payload at its 20 ms advertising interval on all three channels and the radio prewarmed from the spam menu. The Apple continuity sink rotates one device through Device → Action → NotYourDevice instead of repeating a single prompt.
- **Four-language UI** — English, 中文, Русский and Deutsch, with the vendored Latin-1 fonts for the German umlauts. Each language has a key-identical table, and an unknown NVS value fails closed to English.
- **Full-panel display** — the 128x64 UI now fills the 240x135 ST7789V2 panel (`DISPLAY_FILL_PANEL 1`) instead of leaving 4 px side margins and top/bottom bars. Set it to 0 to restore the old letterbox.
- **GPS and Wardriving** — a GPS status screen with fix state, satellites, HDOP, altitude and coordinates, supporting the Grove GNSS on GPIO2/1 at 9600 or the Cap LoRa ATGM336H on GPIO15/13 at 115200. Wardriving logs Wi-Fi/BLE and Sub-GHz hits to WiGLE-compatible CSV files under `/ext/wardriving` on the SD card.
- **Sub-GHz LoRa** — SX1262 LoRa on 915/868/433.920 MHz, SF7-12, BW 125/250/500, coding rate, preamble, CRC and sync, with `RNG` presets and an estimated-reach row.
- **Sub-GHz jammer** — a `Pwr` field with an honest reach estimate per radio; `TX not allowed here` is refused before the PA is keyed.
- **NFC crack reliability** — a refused MIFARE key no longer ends the crack; the crack screen probes once; the poller handle is cleared on every free.
- **WLAN tools** — Wi-Fi jammer and wardriving scenes, with a live credential view and a port scanner. The WLAN wardriving scene writes WiGLE 1.4 CSV, a GPX 1.1 track, KML 2.2 placemarks and a JSON session summary under `/ext/apps_data/wlan`.
- **Crash record** — a panic writes a bounded record to flash; the next boot shows the reason and up to eight PCs, and `tools/decode_backtrace.py` names the line.
- **QEMU display target** — the display HAL can be built for QEMU so UI work does not need hardware.

### Fixed

- **Long-idle freeze** — the first ADC conversion after a light-sleep exit could spin forever inside `portENTER_CRITICAL` when the SAR oneshot done bit was missed, stopping the tick, GUI and input with no reset. The power path now leaves the ADC alone for a 2 s settle window, latches the backlight pad OFF during the halt, writes `RESUME stage=wake` as the first post-halt record, and keeps the panel wake path fail-closed.
- **GPS wrong coordinates or silent receiver** — the NMEA field reader advanced its cursor while the RMC/GGA parsers also passed increasing field indices, so each read skipped further ahead than intended: RMC compared the longitude against the fix-status flag and GGA ran off the end of the sentence, dropping valid fixes. The parsers now read fields in order, validate latitude/longitude ranges, and GGA can publish coordinates before the next RMC. The bring-up probe now requires a valid checksummed NMEA sentence instead of any byte, and retries the other supported baud once.
- **Display wake** — the panel is fully re-initialised and repainted before the backlight is restored; a failed drain keeps the panel dark instead of painting into a stranded esp_lcd slot.
- **Languages** — the Russian and German tables are merged on top of the upstream Chinese update and survive later locale PRs.
- **NFC and Sub-GHz** — the short-frame WUPA and `InDeselect` handling keep the tag on the coil, and the LoRa/jammer reach estimates now follow the PA setting.

### Downloads

| Asset | Flash offset / use |
|---|---|
| `Flipper-cardputer_adv-bootloader.bin` | `0x0` |
| `Flipper-cardputer_adv-partition-table.bin` | `0x8000` |
| `Flipper-cardputer_adv-app.bin` | `0x10000` |
| `Flipper-cardputer_adv-merged.bin` | single image at `0x0` |
| `Flipper-cardputer_adv-sdcard.zip` | extract to the SD card root |

```powershell
# merged image
esptool.py --chip esp32s3 -b 460800 write_flash 0x0 Flipper-cardputer_adv-merged.bin

# or the three parts
esptool.py --chip esp32s3 -b 460800 write_flash \
  0x0    Flipper-cardputer_adv-bootloader.bin \
  0x8000 Flipper-cardputer_adv-partition-table.bin \
  0x10000 Flipper-cardputer_adv-app.bin
```

### Known issues

- Sub-GHz on the Cap LoRa cannot transmit OOK or a constant carrier, so `AM270`/`AM650` and the CW jammer report `unsupported on Cap LoRa`.
- The Grove GPS owns GPIO1/GPIO2 while it runs, so IR receive and the Grove NFC cap are offline until the GPS HAL is released.
- BLE Spam on the pair-prompt families stays connectable (Fast Pair needs it), so a phone can hold the single connection slot and refuse the advertisement.
- NFC on a PN532 still costs one HLTA (35 ms) per refused key before the wake, because the protocol layer halts the card itself.
- While light-sleeping, a key press wakes the device; plugging USB is detected on the next wake rather than waking the CPU itself.