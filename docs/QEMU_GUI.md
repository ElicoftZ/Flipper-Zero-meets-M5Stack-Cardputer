# Running the Cardputer ADV firmware under QEMU and capturing the GUI

`tools/qemu_screenshot.ps1` builds the QEMU variant, boots it in `qemu-system-xtensa`,
snapshots every frame the display sink writes, and saves them as numbered PNGs in
`docs/qemu_screenshots/`. No phone photo, no mock-up — the pixels come out of the
firmware's own display commit path.

The sink is `components/furi_hal/furi_hal_display_qemu.c` (header
`furi_hal_display_qemu.h`, compiled only when `CONFIG_FLIPPER_QEMU_DISPLAY` is set,
which `sdkconfig.qemu` does). It is what this script reads.

## Prerequisites

1. ESP-IDF 5.4.1 with its toolchain at `D:\Espressif` (`IDF_TOOLS_PATH=D:\Espressif`,
   `IDF_PATH=D:\Espressif\frameworks\esp-idf-v5.4.1`).
2. The Espressif QEMU build for Xtensa. `--non-interactive` goes **before** the
   subcommand:

   ```
   D:\Espressif\tools\idf-python\3.11.2\python.exe ^
     D:\Espressif\frameworks\esp-idf-v5.4.1\tools\idf_tools.py --non-interactive install qemu-xtensa
   ```

   It lands in
   `D:\Espressif\tools\qemu-xtensa\esp_develop_9.0.0_20240606\qemu\bin\qemu-system-xtensa.exe`
   (verified: `QEMU emulator version 9.0.0 (esp_develop_9.0.0_20240606)`).
3. **There is no usable `python` on PATH.** The Microsoft Store alias exits 1, and
   `export.bat` shells out to `python` — when that fails, the whole tool PATH (QEMU
   included) never gets exported. The script prepends the absolute interpreters before
   calling `export.bat`:

   ```
   set PATH=D:\Espressif\python_env\idf5.4_py3.11_env\Scripts;D:\Espressif\tools\idf-python\3.11.2;%PATH%
   call D:\Espressif\frameworks\esp-idf-v5.4.1\export.bat
   ```

   Use the same absolute interpreter anywhere else you shell out (`idf_tools.py`,
   `esptool`, helper scripts).
4. Nothing else: for an 8 MB image the sink puts its capture window in the free tail
   above every partition — see [Frame output](#frame-output-the-flash-window).

## The exact commands

The script runs these two batches, each in a fresh `cmd.exe` with the environment above.

Build (once, ~minutes):

```
idf.py -B build_qemu -DFLIPPER_BOARD=m5stack_cardputer_adv ^
       -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.m5stack_cardputer_adv;sdkconfig.qemu" build
```

Run:

```
idf.py -B build_qemu qemu
```

`idf.py qemu` finds the binary with `shutil.which('qemu-system-xtensa')` — i.e. from
PATH, which `export.bat` sets. It then merges the app into
`build_qemu/qemu_flash.bin` (via `esptool merge_bin`, filling to the 8 MB flash size),
writes `build_qemu/qemu_efuse.bin`, and launches:

```
qemu-system-xtensa -M esp32s3
    -drive file=build_qemu/qemu_flash.bin,if=mtd,format=raw
    -drive file=build_qemu/qemu_efuse.bin,if=none,format=raw,id=efuse
    -global driver=nvram.esp32c3.efuse,property=drive,value=efuse
    -global driver=timer.esp32s3.timg,property=wdt_disable,value=true
    -nic user,model=open_eth
    -nographic
    -serial mon:stdio
```

Extra flags go through `--qemu-extra-args "<flags>"`, exposed as `-QemuExtraArgs`,
appended verbatim. `idf.py` splits that string on spaces, so keep paths space-free.
**The sink needs no extra flag**: the frame lands in the flash image QEMU already
opens, so the plain `idf.py qemu` is the whole run step.

## Using the script

```powershell
# full run: build, boot, 45 s window, PNGs
powershell -NoProfile -ExecutionPolicy Bypass -File tools\qemu_screenshot.ps1

# shorter window, keep the raw frames
powershell -NoProfile -ExecutionPolicy Bypass -File tools\qemu_screenshot.ps1 -RunSeconds 20 -KeepPpm

# firmware already built, artefacts already on disk
powershell -NoProfile -ExecutionPolicy Bypass -File tools\qemu_screenshot.ps1 -NoBuild -NoQemu

# print the two commands without touching anything
powershell -NoProfile -ExecutionPolicy Bypass -File tools\qemu_screenshot.ps1 -DryRun
```

| Parameter | Default | Meaning |
| --- | --- | --- |
| `-RunSeconds` (alias `-TimeoutSeconds`) | 45 | seconds QEMU runs after `qemu-system-xtensa` appears, not from command start |
| `-SampleMs` | 400 | poll interval while QEMU runs |
| `-MaxFrames` | 240 | ceiling on captured frames |
| `-BuildDir` | `build_qemu` | separate from the hardware build dirs on purpose |
| `-OutputDir` | `docs/qemu_screenshots` | where `frame_NNNN.png` lands |
| `-FramePath` | auto | file or directory to watch instead of auto-discovery |
| `-QemuExtraArgs` | empty | passed to `idf.py qemu --qemu-extra-args` |
| `-Rgb565ByteOrder` | `le` | `be` if a raw RGB565 frame comes out colour-swapped |
| `-ForceRgb565` | off | treat every block as 2 bytes/pixel |
| `-KeepPpm` | off | keep `build_qemu/qemu_screenshot_ppm/frame_NNNN.ppm` |
| `-SyncReplay` | off | copy `tools/qemu_input.txt` to `targets/<board>/qemu_input.txt` before the build |
| `-NoBuild` / `-NoQemu` | off | skip a stage |
| `-DryRun` | off | print commands, exit |

## Frame output: the flash window

The sink picks its target in this order, per frame, exactly one of them:

1. **A writable filesystem path** — `/sdcard/qemu_frame.ppm`, `/sd/qemu_frame.ppm`,
   `/qemu_frame.ppm`, `/spiffs/qemu_frame.ppm`, `/littlefs/qemu_frame.ppm`
   (or `FURI_HAL_DISPLAY_QEMU_PATH` if the build defines it). QEMU models neither SD
   nor a mountable filesystem, so in practice this probe fails.
2. **A raw flash window**: the `spiffs` data partition when the layout has one and it
   is large enough, otherwise the top of the flash, rounded down to a 4 KB sector and
   only used when it sits above every partition. Those writes go through
   `esp_flash_erase_region` / `esp_flash_write`, which QEMU turns into writes to the
   `-drive ... if=mtd` image — i.e. into `build_qemu/qemu_flash.bin` on the host.

For a 240x135 frame the image is 97223 bytes, so the erase window is `0x18000` and,
on the 8 MB image this board builds (`nvs`/`phy_init`/`factory` ending at `0x610000`),
the window is **`0x7E8000`..`0x800000`**. The sink logs the address it picked:

```
I (1234) DisplayQemu: sink 240 x 135 ready (fb 64800 B, image 97223 B, flash 0x007e8000)
```

The image written there is:

```
+0    "QMPM"                 4 bytes, magic
+4    frame counter          uint32, little-endian, incremented per flush
+8    "P6\n240 135\n255\n"   ASCII PPM header (15 bytes)
+23   240 * 135 * 3 bytes    RGB888 raster, row-major, top-down
```

The sink expands native RGB565 with bit replication (`v << 3 | v >> 2`,
`v << 2 | v >> 4`), so the raster is the driver's real output — the same words the
SPI path would hand the ST7789.

## How the frames are found and converted

Every `-SampleMs` the script polls:

* `build_qemu/qemu_frames/`, `build_qemu/frames/`, `build_qemu/display/`
* `qemu_frames/` at the repo root
* any `*.ppm` in `build_qemu/`
* `qemu_flash.bin`, `*.img`, `*.raw` in `build_qemu/` — the flash image is the real
  carrier here

Each candidate (up to 64 MB) is scanned for embedded `P6` blocks, so a `.ppm` works
as-is and an 8 MB flash image yields the one block at the capture window. When a block
is preceded by `QMPM`, the frame counter at `+4` is read twice — once from the
snapshot and once again straight from disk — and a block whose counter moved is
dropped, because the guest erases the window before every write.

Accepted layouts: `P6` RGB888 (3 bytes/pixel, the sink's format), `P6` RGB565
(2 bytes/pixel) when the next block header sits exactly that far away or the payload
length matches exactly, and 16-bit samples (6 bytes/pixel) when `maxval > 255`.
Override with `-ForceRgb565` / `-Rgb565ByteOrder`.

Each accepted frame is re-encoded as a canonical `P6` PPM in
`build_qemu/qemu_screenshot_ppm/frame_NNNN.ppm` (kept with `-KeepPpm`), identical
consecutive frames collapse to one, and PNG conversion is `System.Drawing` only:
24bpp `Bitmap`, `LockBits`, a per-row BGR copy (Formats24bpp is B,G,R in memory, the
PPM is R,G,B), `Marshal.Copy`, `Bitmap.Save(..., Png)`. No ImageMagick, no ffmpeg.

## Reading the screenshots

* `frame_0001` is the earliest captured frame — usually boot or the desktop; the last
  number is the last distinct screen before QEMU was killed.
* A screen that is empty/black except the status bar is not a capture bug: it is a
  screen waiting on a peripheral QEMU does not model.
* Colours are the driver's own RGB565 output from `BOARD_LCD_FG_COLOR` /
  `BOARD_LCD_BG_COLOR`, with the canvas aspect-fit scaled and centred on the
  240x135 panel.
  If a frame looks byte-swapped, re-run with `-Rgb565ByteOrder be`.

## The input replay script

The replay is **compiled into the image**, not read from disk at runtime:
`components/input/CMakeLists.txt` embeds `targets/<board>/qemu_input.txt` with
`EMBED_FILES` whenever `CONFIG_FLIPPER_QEMU` is set and that file exists. So the file
that actually runs is `targets/m5stack_cardputer_adv/qemu_input.txt`. The script keeps
its worked example in `tools/qemu_input.txt` and:

* warns when the two differ, and
* copies it across when you pass `-SyncReplay` (before the build, so it is embedded).

Format, one event per line:

```
<delay_ms> <key> <press|release>
```

* `<delay_ms>` — wait before this event, measured from the previous one, so a press
  and its release carry the hold time between them
* `<key>` — `up` `down` `left` `right` `ok` `back`, or `text:<char>` for the keyboard
  (exactly one character after `text:`)
* `<press|release>` — a press publishes `InputTypePress`; a release publishes
  `InputTypeShort` then `InputTypeRelease` (a hold past the 500 ms long-press
  threshold gives `InputTypeLong` instead). `#` starts a comment line, blank lines are
  skipped, hard cap 512 events. Parsed once at boot by the `QemuInput` task.

`tools/qemu_input.txt` — boot to the desktop, open the main menu, step to Sub-GHz,
open it, then back out:

```
8000 ok press          # desktop -> main menu (DesktopMainEventOpenMenu)
120  ok release
700  down press        # Archive is index 0, Sub-GHz is index 1
120  down release
600  ok press          # open Sub-GHz
120  ok release
7000 back press        # Sub-GHz -> menu
120  back release
1500 back press        # menu -> desktop
120  back release
```

Every navigation step above is from the firmware, not a guess:

* A short `OK` on the desktop opens the loader menu
  (`applications/services/desktop/views/desktop_view_main.c`).
* `loader_menu_build_menu()` in `applications/services/loader/loader_menu.c` adds
  `Archive` first, then `FLIPPER_APPS[]`, and the generated
  `build_*/generated/applications.c` puts `Sub-GHz` at index 1.
* The default `menu_style` is `MenuStyleList` (`lib/momentum/settings_core.h`), and
  `menu_process_down()` in `components/gui/modules/menu.c` steps **one** item per press
  in that style. `right` is style-dependent (`C64` steps 5, `Compact` steps 8), so
  `down` is the portable move.

The checked-in `targets/m5stack_cardputer_adv/qemu_input.txt` currently walks with
eight `down` presses, which lands on index 8 with this menu; use `-SyncReplay` to put
the one-step script in place.

## What is emulated, and what is not

Emulated: ESP32-S3 CPU, RAM, SPI flash (`-drive ... if=mtd`, i.e. `qemu_flash.bin`),
UART0 on stdio, the eFuse image, one timer with the watchdog disabled, and an
`open_eth` NIC.

Not emulated — there is no model for any of these:

* **ST7789V2 LCD / SPI2 / DMA** — the display sink stands in for the panel writes and
  produces the PPM instead; that PPM is what this script captures.
* **Keyboard** (TCA8418 on the ADV, 74HC138 matrix on the standard) — the QEMU input
  task replays `qemu_input.txt` onto the same pubsub the driver publishes to.
* **SD card** — no SDMMC/SPI SD host, so anything that lists or reads the SD card
  shows the empty state, and the sink's filesystem probe never succeeds.
* **WiFi and BLE** — no radio, no controller; those apps fail soft or sit on their
  scanning screens.
* **Sub-GHz / NFC / IR / RFID front ends** — CC1101, SX1262 (Cap LoRa), ST25R3916,
  IR receiver and the RFID analog chain are all absent, and so is the GNSS UART.
* **Power management** — no BQ25896/BQ27220, no gauge, no battery.

## Known limits

* **Timing and animation are wrong.** QEMU runs the guest CPU against a virtual timer,
  so boot duration, animations and any `furi_delay` sequence are not real time. The
  screens are correct; the pacing is not.
* **Frames are sampled, not recorded.** `-SampleMs` (default 400 ms) decides which
  states get caught; a fast transition can be missed. Raise `-MaxFrames` and lower
  `-SampleMs` to catch more.
* **A frame rate that costs flash.** Every completed frame erases and rewrites a
  `0x18000` window, so a busy animation thrashes flash and the captured sequence is
  sparser than the UI's real frame rate.
* **Peripheral-dependent screens are empty.** Anything drawing from a sensor, radio,
  SD card or battery renders its shell and no data. That is the firmware being honest,
  not a capture failure.
* **Colours are the driver's own output.** This is the real RGB565 pixel pipeline,
  byte order and scaling included, so a colour bug shows up here exactly as on the
  panel.
* **`flash 0x00000000` in the log means no capture window.** Either the layout leaves
  no free tail above the partitions or the image is too small; the sink then has only
  the filesystem path, which QEMU cannot provide. The script prints the sink's log
  line when nothing was captured.
* **The capture window is the emulator's runtime.** If the firmware crashes or hangs
  before the replay reaches a screen, no later frames exist. `build_qemu/qemu_screenshot_run.log`
  is the UART0 console — read it.
* **No `-graphics`.** `idf.py qemu -g` opens an SDL window that shows nothing for this
  board (no display device); the script runs `-nographic` on purpose.
* **One QEMU at a time.** The script kills only `qemu-system-xtensa` processes that
  appeared after it started. A stray instance holds `build_qemu/qemu_flash.bin` — kill
  it by hand before re-running.