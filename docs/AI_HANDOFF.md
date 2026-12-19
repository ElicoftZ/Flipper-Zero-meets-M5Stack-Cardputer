# AI handoff: Cardputer ADV firmware

How the system actually works, and the traps that have cost the most time.
Read `AGENTS.md` first; this file assumes it.

## Target

M5Stack Cardputer ADV, ESP32-S3FN8: 8 MB flash, 512 KB SRAM, **NO PSRAM**.
Usable internal heap is roughly 200 KB — the rest is firmware, system tasks and
the radio stacks. Nearly every design decision below exists because of that
ceiling.

Two consequences that shape all debugging:

- **There is no readable serial log.** `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y` is
  contested by TinyUSB after boot, so `COM3`/`COM6` read 0 bytes and `FURI_LOG`
  is invisible. Anything the user must know has to appear **on the screen**.
  That is why the BLE Detector prints `no heap: …` with real numbers, why the
  NFC read popup counts elapsed time, and why the radio handover shows timings.
- **No SD card in normal use.** `/int` is aliased to `/ext/.int` (the SD card) by
  `applications/services/storage/storage_processing.c`, so state written there
  silently vanishes on an SD-less device. Momentum's settings hit exactly this
  and now mirror to NVS.

## Build and flash

- Build: `cmd //c "C:\Users\Eli\Downloads\flipper\build_stream_run.cmd"`, output
  `build_cardputer_adv/furi_esp32.bin`; it must end `Project build complete`.
- **One build at a time.** A second `ninja` in the same directory corrupts the
  tree; this has already happened once.
- **ESP-IDF lives on `D:\Espressif`** (installed there to keep C: free):
  framework `D:\Espressif\frameworks\esp-idf-v5.4.1`, tools
  `D:\Espressif\tools\idf-python\3.11.2` and `...\idf-git\2.44.0\cmd`.
  `build_stream_run.cmd` already points there; do not restore the old `C:`
  paths or the build silently looks uninstalled.
- Merge + flash with the idf python env (system Python is incompatible):
  `D:/Espressif/python_env/idf5.4_py3.11_env/Scripts/python.exe -m esptool
  --chip esp32s3 merge_bin …` then `write_flash … 0x0 <merged>.bin`.
- **COM3 wedges when the device idles**: `PermissionError(13, 'a device attached
  to the system is not functioning')` or `No serial data received`. The firmware's
  USB CDC stopped servicing the port; there is no software fix. Ask the user to
  hold **G0/BOOT**, tap **RESET**, release. Only the user can do that.
- Verify a file with its *real* compile command before building. `-fsyntax-only`
  is insufficient: `-Werror=format-truncation` only fires under `-Os`, and three
  agents passed syntax-only checks and then failed the real build. Harness:
  `D:/Espressif/python_env/idf5.4_py3.11_env/Scripts/python.exe
  C:/Users/Eli/AppData/Local/Temp/tucheck.py <files…>`; rebuild
  `compile_commands.json` (`idf.py … reconfigure build`) if it is older than the
  edits. The harness tokenizes quoted defines itself — `shlex(posix=False)`
  mangles `-DBOARD_INCLUDE="…"` and produces false board-header failures.
- `.fam` manifests are **Python**: use `#` comments, never `/* */`.
- `fam_config.py` must stay consistent: an appid in `APPS` with no manifest, or a
  manifest appid missing from `APPS`, both fail configure.

## Menu and app registry

`tools/fam/generate.py` builds the menu from `MENUEXTERNAL` apps only
(`FLIPPER_EXTERNAL_APPS`). `INTERNALIZED_EXTERNAL_TYPES = (EXTERNAL,
MENUEXTERNAL, EXTSETTINGS)` are still compiled into the internal registry and
launchable by appid — so changing an app from `MENUEXTERNAL` to `EXTERNAL`
**hides it without deleting it**. That is how the NFC family was merged into one
entry and how Hotspot Arcade is parked. `icon=` must name a firmware `Icon`
symbol. Two apps pointing at the same symbol render two identical menu tiles,
so each visible app gets its own glyph: `A_Wifi_14` is WiFi,
`A_Wardriving_14` (in `applications/main/wardriving/wardriving_icon.c`) is
Wardriving, and `A_Doom_14`/`A_Recorder_14`/`A_Mp3_14` (in
`components/assets/app_icons_extra.c`) replace the `A_Plugins_14` copies that
made Doom, Recorder and the Applications tile look identical. ESP-Now's manifest
uses `A_SubGHzRemote_14` (Sub-GHz Toolkit owns `A_Sub1ghz_14`) and MP3 Player
uses `A_Mp3_14`, but neither `esp_now` nor `mp3_player` is in `fam_config.APPS`
on this board, so those two entries are latent until the apps are re-added. New
symbols must be declared in `components/assets/assets_icons.h`:
`compile_icons.py` treats anything declared there as global and will not
generate it from a PNG (the custom file must also be listed in
`components/assets/CMakeLists.txt`).

The Language app is `SETTINGS`-typed now
(`applications/main/language/application.fam`), so it is listed under Settings
instead of the primary menu. It stays compiled and launchable by appid for the
first-boot prompt in `desktop_scene_main.c`.

## No FAP is ever run from the SD card

External FAPs cannot run on this board: with no PSRAM the ELF loader would have
to map the app into executable internal RAM, which the firmware, radio stacks
and GUI have already consumed. Launching one crashes. So the loader refuses
instead of trying:

* `components/loader/loader.c` → `loader_do_start_by_name()` is the single
  funnel for every path-based launch (Archive, favourites, RPC, JS). Anything
  ending in `.fap` is rejected with `LoaderStatusErrorInternal` and the message
  "SD apps are disabled"; `loader_start_external_fap()` was deleted so no code
  path can map a FAP any more. Built-in apps start by *name*, not by path, so
  they are unaffected.
* `applications/main/nfc/helpers/nfc_supported_cards.c` →
  `nfc_supported_cards_get_plugin()` returns `NULL` without loading: those
  "supported card" databases are FAP plugins mapped from
  `apps_data/nfc/plugins`. Callers already treat `NULL` as "no extra info".

`applications/services/loader/loader.c` is **dead code in this tree** —
`components/loader/loader.c` is the one that compiles. Edit the component copy
(`grep -c loader_start_external_app` on both to confirm).

## Radios: BLE ↔ WiFi handover

BLE and WiFi cannot coexist here (BLE holds ~64–68 KB). The handover is: stop the
BT stack → tear the controller down so its RAM returns → bring WiFi up → on exit,
tear WiFi down and restore BT.

There is **no WiFi soft reset and no `esp_restart` on switch**: `deinit()` is
reversible, so the RAM is borrowed per session. The one-way
`esp_bt_controller_mem_release()` exists only as the `ESP_NO_MEM` fallback and
latches BLE off until reboot, so it must never be taken speculatively.

Latency work already landed (`components/btshim/btshim.c`,
`applications/main/wlan_app/wlan_hal.c`):

- Blind `furi_delay_ms(50/20/20/100)` settle sleeps replaced by bounded status
  polling (`bt_radio_teardown`, `bt_wait_radio_idle`). The teardown cap is a
  **total** deadline (`bt_remaining_ms`); it used to be per step, so five
  sequential 1000 ms waits could burn ~5 s on the app thread.
- BT restore on WiFi exit is **async** (`bt_start_stack_async`), so the UI returns
  immediately; callers that genuinely need BT use the sync API and queue behind
  it on the same FIFO.
- Two real bugs fixed: `esp_bt_controller_deinit()` was unreachable because the
  guard compared `== IDLE` after `disable()` yields INITED; and opening WiFi with
  BT on and backing out lost Bluetooth because only `wlan_hal_start()` recorded
  `s_bt_was_on`.
- Heap gates before any bring-up are mandatory: an OOM inside IDF aborts the
  device. Refusals are always on screen, never silent.

## Bluetooth host: NimBLE

The port runs **NimBLE**, not Bluedroid (`CONFIG_BT_NIMBLE_ENABLED=y`, all four
roles, `MAX_CONNECTIONS=1`, `ATT_PREFERRED_MTU=489`). This replaced Bluedroid to
cut both RAM and bring-up time.

- Keep the host selection in `sdkconfig.defaults.m5stack_cardputer_adv`, not only
  in the generated `sdkconfig`: defaults are what a clean build re-derives, and
  without the explicit NimBLE block it silently reselects Bluedroid and the
  NimBLE-only sources stop compiling.
- `nimble_port_deinit()` performs host deinit **and** controller `disable()` +
  `deinit()` unconditionally, so `furi_ble_stack_stop()` is the RAM-returning
  teardown WiFi depends on. There is no status guard to get wrong.
- Lifecycle is single-source: every BLE app takes the radio via `bt_stop_stack`
  then `furi_ble_stack_start(hooks)`, and returns it via `bt_radio_teardown()`
  (= `furi_ble_stack_stop`) then `bt_start_stack`, which re-registers the serial
  profile's services. No file mixes hosts.
- NimBLE differences that bite: addresses are LSB-first (Bluedroid was MSB-first)
  and 128-bit UUIDs are MSB-first (Bluedroid was LE). `ble_spam/ble_types_compat.h`
  keeps the app-facing format so call sites did not change.
- NimBLE's bond store uses a different NVS layout than Bluedroid: **phones must
  re-pair once** after this change. That is expected, not a regression.

## WiFi: Evil Portal captive-portal popup

The OS raises its sign-in sheet only if its probe reaches *our* server and gets a
redirect. Four independent things were breaking that:

1. DNS in bridge/forward mode proxied every query upstream, including the probe
   hosts — the phone reached the real server through NAT, got a genuine `204`, and
   concluded "online". Probe hosts (Android/Chrome, iOS `captive.apple.com` +
   `www.apple.com`, Windows NCSI, Firefox, Ubuntu, GNOME, Huawei) are never
   forwarded and always resolve to the AP.
2. The Apple handler served Apple's literal `Success` body as soon as the bridge
   was up, which tells iOS the network is fine and closes the CNA. Gated on
   `s_cred_count > 0`.
3. DHCP **option 6** (DNS) was never advertised, so clients kept their old
   resolver. It now points at the AP.
4. There was no `/captive-api` and option 114 pointed at the HTML page. RFC 8908
   requires `application/captive+json` there; answering with HTML makes the OS
   discard the captive-API mechanism entirely. `/captive-api` now exists and
   option 114 points at it. `max_uri_handlers` is 22 because 19 of 20 slots were
   already used and a failed registration silently degrades a probe to the
   catch-all HTML.

## Hotspot Arcade (hidden from the menu)

Port of `tarikbc/hotspot-arcade`: WiFi AP + captive portal + 20 browser games,
phone as controller. Embedded gzip bundle, hand-rolled HTTP and RFC 6455
WebSocket (no Arduino/AsyncWebServer here).

Why it did not run, in the order the fixes landed:

- The engine reserved `sizeof(Engine)` + 40 KB at startup and the 8 pack arrays
  were compiled in (29,896 B struct), so a session demanded ~70 KB free *before*
  `esp_wifi_init` — hence `no heap: wifi`. Packs are now heap arrays loaded lazily
  per selected game; `sizeof(Engine)` is 4,256 B and the gate needs 19,616 B.
- Init order was backwards: the engine allocated first, fragmenting the heap
  before WiFi needed a large contiguous block. WiFi comes up **first** now.
- `send_all()` treated `EAGAIN` on a non-blocking socket as fatal, truncating the
  63 KB bundle mid-download so no phone could load the page.
- WebSocket frames capped at 512 B dropped 6+ player lobbies; now 2048 B with
  RFC 6455 fragmentation.
- No server-side ping while an idle reaper ejected players after 20 s — browsers
  never ping. Server pings every 5 s.
- Frames were written from both the net task and the GUI thread with no lock;
  now serialised by a FreeRTOS TX mutex.

The dashboard shows `h:<free>/<largest>` so a refusal is diagnosable on-device.

**Known gap** vs the embedded reference port (`esp32/hotspot-arcade-fw/*.ino`
upstream): upstream identifies a phone by **MAC** (DHCP lease then ARP) so a
reconnect reclaims the same player. This port has no peer identity, so a phone
that sleeps and reconnects becomes a ghost player.

## Momentum

`lib/momentum/settings.c` mirrors `MomentumSettings` into NVS (namespace
`momentum`, 88-byte blob, magic + version + size gated) because the file path
lives on SD; the file stays authoritative when a card is present. The header
shows `Momentum 1.4.3`, which is the only way to confirm the running build
without serial.

Momentum is the single owner of the duplicated preferences. Its Interface page
carries menu style, lockscreen, battery icon, show clock, left-handed, time format
and device name, so the copies were removed from the app-level settings:

- `desktop_settings` no longer shows Battery View, Show Clock or Change Flipper
  Name. PIN Setup, auto-lock, USB disarm, Happy Mode, Hold OK, Control Center,
  Edit Control Center (the six Momentum tile slots replaced/reordered in a
  working copy, with a live tile-grid preview where OK cycles the selected
  slot; Save commits it to `DesktopSettings.control_center_custom` /
  `control_center_layout` and Cancel restores the previous layout; the Control
  Center loads the saved layout instead of the fixed tile list) and the
  favorite/DummyMode key rows stay.
- `system_settings` no longer shows Time Format, Hand Orient or Language. Units,
  Date Format, log options, Debug, Heap Trace, Sleep Method and File Naming stay.
- `interface_settings` is parked as `EXTERNAL` (still compiled, not listed) —
  every row it offered is a Momentum row. Revert is the one-line `apptype` change
  back to `SETTINGS`.

Dead-toggle rule: a row that saves and does nothing is a bug. Wire it to a
consumer or remove it. Live rows are listed above; `desktop_settings`'s old six
dead rows (`sort_dirs_first`, `show_hidden_files`, `show_internal_tab`,
`browser_path_mode`, `popup_overlay`, `file_naming_prefix_after`) remain in the
struct/NVS but are no longer exposed.

## BLE Detector

Static 48-entry table replaced by a heap table doubling to a 256 ceiling, with a
free-heap reserve and throttled growth. A refused growth reports
`DetectorLimitHeap` vs `DetectorLimitCeiling` instead of silently freezing the
count — the user's symptom was a list that stopped at ~42 with no explanation.

At the ceiling the oldest `last_seen` row is reclaimed instead of rejecting new
devices: resolvable private addresses rotate every ~15 min, so a fixed table
silently fills with dead MACs and stops tracking the room.

The scan is **continuous with duplicate filtering off**, and the write rate is
bounded per address (1 s). The earlier scheme filtered duplicates and re-armed
every 10 s, which made every RSSI up to 10 s stale and issued three blocking HCI
commands per re-arm on the GUI thread (2 s timeout each).

Results are sorted nearest-first; the selection is keyed by address + type, not a
row index, so a re-sort cannot move the cursor to another device.

A refused scan start no longer latches an error: `EBUSY`/`EPREEMPTED` are
retried on the next tick, a hard failure self-heals at the retry interval, OK
forces an immediate retry, and the header shows the NimBLE rc (`ERR-12`)
because the serial log is unreadable on this board.

## Wardriving

Launch used to bring WiFi and Sub-GHz up on the way in, while Bluedroid still
held its reserved RAM. `esp_wifi_init` aborts inside ESP-IDF when the internal
heap cannot supply one large block, and the 6 KB worker stack left no margin for
the IDF call chain. Launch is now inert and the handover happens on record:

- `wardriving_app()` allocates the view plus an idle worker that only waits for
  `start_req`; entry touches no radio and cannot abort in IDF.
- OK posts `start_req`. The worker captures the BT state, runs `bt_stop_stack`,
  `bt_radio_teardown(1000)`, gates at 48 KB free / 24 KB largest internal, then
  `wd_wifi_up()` (compact static/dynamic buffers) and lazily brings up Sub-GHz.
- Any failure (gate, `esp_wifi_init/start`, SD open) tears the partial bring-up
  down, restores BT with `bt_start_stack_async()` and puts the reason on screen
  for ~3 s: `RAM xx/yy KB low`, `WiFi start failed`, `SD write failed`.
- Stop/BACK closes both CSVs and destroys the STA netif + default event loop the
  app created (ownership-guarded exactly like `wlan_hal`), then restores BT.
- BLE discovery never runs while WiFi is up: the two stacks cannot coexist here.

The worker stack is 12 KB (the port's WiFi worker uses a 16 KB static task);
never shrink it back to 6 KB. The gate uses `MALLOC_CAP_INTERNAL` — external
RAM does not exist on this board, so a total-free number without the largest
block is not enough.

### Radio modules

Each radio has exactly one owner file so a missing Sub-GHz module can no longer
abort a WiFi session (the old combined `wd_radio_up()` path is gone):

- `wardriving_radio.h` — `WdRadio`, `WD_RADIO_*` bits, and one
  `present/start/stop/tick` set per radio. `present()` is a cheap probe and
  must never bring a radio up.
- `wardriving_radio_wifi.c` — BT→WiFi handover, heap gate, `esp_wifi_scan`.
  **Every `esp_netif`/`esp_event`/`esp_wifi` call runs on a dedicated 6 KB
  FreeRTOS task ("WdWifi"), never on the FuriThread worker.** Those APIs reach
  lwIP sockets, which need the pthread TLS only real `xTaskCreate` tasks have;
  calling them from a FuriThread crashes inside `pthread_getspecific` (same
  reason `wlan_mitm_server.c` and `nrf24_wifi_scan.c` dispatch). `start()`
  spawns the task and waits on a binary semaphore (15 s); the task does the
  init, then a scan/wait loop until `stop`; the task itself does the
  `esp_wifi_stop`/`esp_wifi_deinit`/netif+loop teardown and only then signals
  done (12 s timeout). `tick()` is a no-op on purpose — never move scanning
  back onto the worker.
- `wardriving_radio_ble.c` — NimBLE discovery; stopping hands BT back unless
  WiFi owns the shared radio.
- `wardriving_radio_subghz.c` — CC1101. Probes `furi_hal_subghz_is_connected()`
  first and only calls `subghz_devices_init()` when the registry is not already
  valid, so the old double-init `furi_check` path is gone. It never calls
  `subghz_devices_begin()` for the internal device either: that interconnect
  has `begin == NULL`, so begin always reports the radio missing even when the
  hardware is present (the SubGHz app skips begin for internal too).
- `wardriving_app.c` — UI, worker, CSV logs and session policy only.

### XP and status LED

- Each radio that actually comes up awards its Dolphin deed **once per
  session**, in `wd_radio_start_one()` — not per hit: a scan can return 32 APs
  and firing a deed for each floods the dolphin queue. Wi-Fi →
  `DolphinDeedWifiScan`, BLE → `DolphinDeedBleScan`, Sub-GHz →
  `DolphinDeedSubGhzReceiverInfo`; dolphin's per-app daily limit caps them.
  `app->deed_awarded` is a bitmask reset in `wd_session_stop()`, so a new
  session earns again but an All-mode slice rotation does not re-award.
- The WS2812 ring shows the session state: **blue** = Wi-Fi, **magenta** = BLE,
  **green** = Sub-GHz, **off** = not recording (in All mode it follows the live
  slice). It is written with `furi_hal_light_set_rgb_all()` directly, not via
  notification color sequences — those are gated on the user's Status LED
  setting, which defaults off, and would make the indicator invisible. If the
  user does enable Status LED, its 1 s tick wins over this indicator; that is
  acceptable and needs no code.

LEFT/RIGHT (idle only) cycle `All / WiFi / BLE / Sub`, shown in the header.

**One radio per session — Sub-GHz is never paired with WiFi or BLE:**

- `WiFi` → Wi-Fi session.
- `BLE` → BLE session.
- `Sub` → Sub-GHz session.
- `All` → **time-sliced**: Wi-Fi for `WD_SLICE_MS` (3 s), then BLE for 3 s,
  then Sub-GHz for 3 s, repeating. Only one radio is ever up; each slice
  boundary runs the full teardown of the previous radio before the next
  bring-up, so the 2.4 GHz stacks still never overlap and the heap gates keep
  working. The header shows `ALL WIFI|BLE|SUB REC` for the live slice. A slice
  that fails (no CC1101, Wi-Fi won't start) is reported and skipped — the
  rotation continues instead of aborting.

The screen only ever describes the radio that is actually recording
(`WIFI n APs` / `BLE n devices` / `SUB-GHZ n hits` + freq/RSSI); idle shows
`one radio at a time` instead of counters. The `_sg.csv` side file is created
only in Sub mode, so a WiFi or BLE session leaves no empty Sub-GHz log. A mode
whose radio is missing refuses to start with a reason (`Sub-GHz radio absent`)
rather than silently recording something else.

## NRF 2.4 GHz

The app has a pre-existing jammer plus a **receive-only** "Jam Sentinel" that
sweeps all 126 channels using the nRF24 RPD bit (register 0x09, ~-64 dBm), 140 µs
dwell, 16 channels per SPI acquire, with baseline calibration and per-channel
hit-rate. Do not add transmit paths to it.

## Outstanding work

1. Build and flash, then verify on hardware: Language gone from the main menu
   (now in Settings), distinct Wardriving/WiFi tiles, no
   Momentum-duplicated rows in Settings, NFC tap, radio handover banner timings,
   and **BLE re-pairing** (expected once after the NimBLE switch).
2. Wardriving on hardware: launch must sit IDLE and not touch radios; OK starts
   recording, BACK exits cleanly and Bluetooth comes back asynchronously. If the
   screen says `RAM .. KB low`, the gate worked and the BLE-restore budget is the
   thing to trim next. A start-time crash was the FuriThread/WiFi-TLS problem
   above. Per-mode check: `All`/`WiFi` show `WIFI n APs` and never a Sub-GHz
   line, `BLE` shows `BLE n devices`, `Sub` shows `SUB-GHZ n hits` with a live
   frequency, and only the Sub session writes `_sg.csv`.
3. Highest NimBLE runtime risks to watch: spam's per-packet `ble_hs_id_set_rnd`
   rotation while advertising; chameleon's CCCD discovery range.
4. Hotspot Arcade: reconnect dedupe by MAC, then re-test that it opens reliably;
   unhide it from the menu only once it does.
5. Wardriving BLE mode now lives behind the `wardriving_radio_ble.c` module.
   It cannot run while WiFi is up; All mode falls back to BLE only when WiFi
   cannot start. Wigle BT rows still go to the WiFi CSV (`...,BT`) rather than
   the SG log; split them into a BT section if the analyzers need it.
