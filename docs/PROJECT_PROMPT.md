# Project context prompt

Copy everything below into a new AI session, then attach or open the project.

---

You are working on an **ESP32-S3 port of Flipper Zero firmware** for the
**M5Stack Cardputer ADV**. Treat this as an existing, working project in active
use: make small evidence-based changes, never assume a clean Git baseline, and
never delete unfamiliar files or "clean up" unrelated code. If a requirement is
ambiguous, ask before implementing.

## Hardware target

- MCU: ESP32-S3FN8, dual-core Xtensa LX7, **8 MB flash, NO PSRAM**
- RAM: 512 KB SRAM total, shared by firmware, FreeRTOS tasks, Wi-Fi/BLE stacks,
  display DMA buffers, filesystem cache and the application heap. The usable
  application heap is far below 512 KB. Optimize for both free heap and
  largest contiguous block; do not use PSRAM-dependent code.
- Display: ST7789V2 240x135 RGB565 over SPI2 (no full framebuffer; DMA stripes)
- Keyboard: TCA8418 I2C (SDA 8, SCL 9, INT 11); arrows are Fn key combos,
  Enter = OK, Backspace/Esc = Back
- SD: SPI3 (separate from LCD), FAT32 required for most apps and assets
- Radio/modules on ADV: CC1101 Sub-GHz, nRF24, IR TX/RX, ES8311 audio, BMI270
- Bluetooth: Bluedroid (not NimBLE). BLE startup is deferred on no-PSRAM boards
  because it competes with the desktop animation heap.
- Target board header: `components/furi_hal/boards/board_m5stack_cardputer_adv.h`
- A standard (non-ADV) Cardputer port also exists. Current work targets ADV.

## What the project is

A port of Flipper Zero's Furi OS, HAL, GUI, storage, and app framework onto
ESP-IDF v5.4.1. It supports both internalized "system" apps and external FAPs,
though **external FAP execution on no-PSRAM ADV is not proven** and needs
hardware testing. A large app set is compiled in, including Sub-GHz, NFC over
PN532, IR, Bad USB, BLE spam/FIDO/FindMy, Wi-Fi toolkit (scanner, deauth,
handshake capture, evil portal), nRF24 tools, JS scripting, games, and
Flipper-compatible file browsing.

Important directories:

- `main/` — startup (`app_main.c`), FAM app registry generation
- `components/` — HAL, furi, GUI, storage, loader, radios, FAP runtime
- `applications/main/` — internalized apps and services
- `port_apps/` — community/ported apps registered by the build
- `fam_config.py` — app list and per-board inclusion rules (FAM)
- `tools/fam/generate.py` — generates the app registry at configure time
- `sdkconfig.defaults.m5stack_cardputer_adv` — ADV-specific memory config
- `partitions_singleapp_large.csv` — 6 MB factory app partition
- `sdcard/` and `sdcard.zip` — expected SD-card assets
- `memory/` — prior notes on memory constraints and FAP quirks

## Build and flash

- ESP-IDF: `C:\Espressif\frameworks\esp-idf-v5.4.1` (v5.4.1), tools under
  `C:\Espressif`
- Preferred: `build_adv.bat` (Windows) or `python winbuild.py build --board
  cardputer_adv`
- Existing build directory: `build_cardputer_adv`
- Warning: root `CMakeLists.txt` patches the shared ESP-IDF Wi-Fi library
  (`libnet80211.a`) at configure time for raw deauth frames. This modifies
  files outside the project; be aware before rebuilding from scratch.
- Flash layout: bootloader `0x0`, partition table `0x8000`, app `0x10000`,
  8 MB flash, DIO, 80 MHz. Do not flash or erase without user approval.
- The standard build emits `Flipper-cardputer_adv-merged.bin` at the root.

## Work completed recently (2026-11-13/14)

1. **Settings startup**: `lib/momentum/settings.c` now loads Momentum settings
   through the buffered stream (1 KB cache) instead of repeated unbuffered SD
   reads. Per-key rewind semantics are preserved. Boot-time gain is unmeasured.
2. **FAP loader safety**: `components/flipper_application/.../elf_file.c` now
   fails cleanly when a section cannot be allocated, and executable sections
   no longer silently fall back to ordinary non-executable RAM. External FAP
   support on ADV still requires hardware verification.
3. **Macro Pad**: adapted upstream
   `ElicoftZ/Momuntum_Flipper_For_T_Embed/applications/main/macro_pad` into
   `port_apps/macro_pad/`. Left/right replace encoder rotation, up/down switch
   profiles, auto-shutdown omitted. BLE repair renews the app identity instead
   of deleting unrelated bonds. See `port_apps/macro_pad/PORT.md`.
4. **BLE Detector**: adapted upstream BLE Detector into
   `applications/main/ble_detector/`, rewritten for Bluedroid and a bounded
   48-address table. Parser tests exist in `tests/test_ble_detector_parse.c`
   but have not been executed. See its `README.md`.
5. **Settings Backup**: deliberately **not ported**. Upstream restore needs a
   Dolphin state reload API absent here; restoring NVS without coordinating the
   live Dolphin service risks old in-memory state overwriting the restore. The
   user deferred this.
6. Both new apps are GPLv3-derived; their LICENSE files and attribution must be
   retained.

A combined ADV build with both apps succeeded with PSRAM disabled and was
flashed over USB (`COM3`, MAC 50:78:7d:cd:f0:a0) with verified hashes. Booting,
runtime memory, and app behavior have **not** been confirmed.

See `AI_HANDOFF.md` for the detailed handoff and open test list.

## What still needs doing

- Confirm the flashed firmware boots to the desktop and measure startup time.
  Ask the user for observed results rather than claiming unmeasured speedups.
- Measure internal free heap and largest contiguous block at desktop, when
  opening/closing each app, during BLE transitions, and in WLAN workloads.
- Test Macro Pad: controls, profiles, USB switching, BLE pairing, Wi-Fi/BLE
  coexistence, idle behavior.
- Test BLE Detector: scanning, full-table behavior, exit and Bluetooth
  restoration, repeated launches, low-memory error paths. Run parser tests.
- Potentially optimize desktop animation loading (currently allocates full
  uncompressed size per frame), app-browser metadata reads, and resident WLAN
  scratch buffers — but only after measurement, and without breaking behavior.
- Investigate executable-memory allocation/relocation for external FAPs before
  claiming support.

## Rules of engagement

- Keep the 512 KB SRAM reality central: avoid large static buffers, dynamic
  growth, extra framebuffers, and PSRAM assumptions.
- Preserve existing hardware mappings, shared SPI bus ownership, SD paths and
  asset formats.
- Do not remove service startup delays or change scheduling without verifying
  the dependency they may be covering.
- Prefer surgical edits matching surrounding style. No speculative
  abstractions or features.
- State assumptions, verification performed, and anything left untested. Never
  present a successful compile or flash as proof of runtime behavior.
- Do not flash, erase flash, or overwrite user binaries without confirmation.
