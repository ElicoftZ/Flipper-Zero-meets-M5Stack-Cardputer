# Feature set

What this tree actually does today, with the file and line that implements each
claim. Verified against the working tree on 2026-12-10; line numbers move with the
code, so the symbol or function name quoted next to each number is the stable
reference.

---

## 1. Sub-GHz → LoRa (raw LoRa PHY)

**Path:** `Main menu → Sub-GHz → LoRa` — the row is added in
`applications/main/subghz/scenes/subghz_scene_start.c:40`, and the scene is
entered at `:112-115`.

**What it does.** Transmits and receives a raw LoRa packet on the SX1262 in the
M5Stack Cap LoRa. It is a raw PHY, not LoRaWAN: no MAC, no join, no encryption,
explicit header only (`subghz_lora.c:526-529`).

**Settings** (Up/Down picks the field, Left/Right changes it —
`views/subghz_lora.c:86-88`):

| Row | Values | Implementation |
|---|---|---|
| frequency | 915.000 / 868.000 / 433.920 MHz | `subghz_lora.c:30` |
| RANGE | Short / Medium / Long / Max / custom | `subghz_lora.c:137` |
| SF | SF7 … SF12 | `subghz_lora.c:31` |
| BW | 125 / 250 / 500 kHz | `subghz_lora.c:32-37` |
| CR | CR4/5 … CR4/8 | `subghz_lora.c:39` |
| PRE | 8 / 12 / 16 | `subghz_lora.c:40` |
| CRC | 0 / 1 | `subghz_lora.c:41` |
| PWR | −9 / +5 / +14 / +22 dBm | `subghz_lora.c:42` |
| SW | 0x12 private / 0x34 public | `subghz_lora.c:43-46` |

Sync-word values are `SUBGHZ_SX1262_LORA_SYNC_PRIVATE 0x12` /
`..._PUBLIC 0x34` (`lib/subghz/devices/sx1262_int/sx1262_int_interconnect.h:37-38`).

**RANGE presets** (`subghz_lora.c:137-142`) set SF, BW and PWR in one pick:

| Preset | SF | BW | PWR | LDRO |
|---|---|---|---|---|
| Short | 7 | 500 kHz | +5 dBm | off |
| Medium | 9 | 250 kHz | +14 dBm | off |
| Long | 11 | 125 kHz | +14 dBm | on |
| Max | 12 | 125 kHz | +22 dBm | on |

Picking a preset applies all three (`subghz_lora.c:866-883`); editing SF, BW or
PWR by hand renames the row to `custom` and stepping out of it resumes at Short
or Max (`:867-876`, `:893`). LDRO is not a field: the driver turns it on when a
symbol lasts more than 16 ms, so the frequency row prints `LDRO` for Long and Max
only (`subghz_lora.c:148-152`, `:296`; `views/subghz_lora.c:43-46`).

**`est` reach row.** `RNG [Long] 7.5km est` is formatted at
`subghz_lora.c:238-256`, from the SX1262 sensitivity corners
(`:76-83`) and the log-distance model documented at `:85-110`
(table at `:113`, lookup at `:154-160`). Metres below 1 km print whole, km are
rounded down so the row never claims more reach than the model does
(`:162-176`). The row is explicitly a plan, not a measurement (`:101-106`).

**TX.** OK short sends one fixed 16-byte frame
`[sequence]["FLIPPER-LORA"][freq>>16][0xAA][0x55]` (`subghz_lora.c:465-477`;
fixed length `SUBGHZ_LORA_TX_PAYLOAD 16` at `subghz_lora.h:61`). Every transmit
is gated by `furi_hal_subghz_is_tx_allowed()` (`subghz_lora.c:662`). The status
row is `txN rxN -87dB+2 l16` (`:329-347`).

**RX.** OK long arms a single bounded window of `SUBGHZ_LORA_RX_WINDOW_MS 5000`
(`subghz_lora.h:62`); a packet inside it shows RSSI/SNR and the first 6 payload
bytes (`views/subghz_lora.c:68-83`), and at the deadline the radio parks itself
and the row says `rx window ended` (`subghz_lora.c:744-758`).

**Limits and refusals** (all shown on the notice row, `!` marks a refusal —
`views/subghz_lora.c:73-84`): `SF5-6 not offered` (`subghz_lora.c:819`),
`narrow BW not offered` (`:834`), `BW max 500` (`:838`), `max 255 bytes`
(`:659`), `TX not allowed here` (`:663`), `LoRa setup failed` (`:610`),
`Cap LoRa did not answer` (`:581`).

---

## 2. Sub-GHz → Jammer (PWR field + reach `est`)

**Path:** `Main menu → Sub-GHz → Jammer` — row at
`applications/main/subghz/scenes/subghz_scene_start.c:34`, scene entered at
`:107-111`.

**Controls** (`views/subghz_jammer.c:124-150`): OK starts/stops, Left cycles
Band, Right cycles Pwr, Up/Down cycles the strategy, Back exits.

**Bands** (`subghz_jammer.c:30-34`, enum `subghz_jammer.h:58-63`):

| Band | Range | Step | Channels |
|---|---|---|---|
| 300-348 | 300–348 MHz | 500 kHz | 97 |
| 387-464 | 387–464 MHz | 500 kHz | 155 |
| 779-928 | 779–928 MHz | 1 MHz | 150 |
| 300-928 (All) | the three concatenated | — | 402 steps |

Each step is inside the window `furi_hal_subghz_is_tx_allowed()` accepts
(`subghz_jammer.c:20-22`).

**Strategies** (`subghz_jammer.h:66-71`): `CW` (continuous carrier, needs an OOK
radio), `FLOOD` (burst noise per channel), `SWEEP` (shortest dwell, every
channel). Nominal dwell is 150 / 40 / 3 ms (`subghz_jammer.h:54-56`); the view
prints the measured hop rate, never a bandwidth claim (`views/subghz_jammer.c:102-117`).

**PWR field.** Right steps four levels; the label is what the fitted radio
actually puts out: `+22 / +14 / +5 / −9 dBm` on the SX1262, `12 / 7 / 0 / −15 dBm`
on the CC1101 PATABLE (`subghz_jammer.c:159-170`, PA index at `:146-157`). It is
applied by `jam_load_preset` (`:345-364`) and published to the screen on every
config change (`:514-541`).

**Reach `est`.** The row right of PWR is the same log-distance estimate, using
the sensitivity of the modulation the strategy emits: OOK −108 dBm, GFSK
−114 dBm (`subghz_jammer.c:195-214`), PL(1 m) per band top edge (`:216-230`),
table (`:253`), lookup (`:264-271`) and the `est` suffix (`:276-296`). It is
drawn at `views/subghz_jammer.c:91-98`.

**Limits.** One radio, one channel at a time; the plan track shows the walked
plan, never a wider bandwidth (`views/subghz_jammer.c:10-35`). `CW` refuses with
`no OOK on Cap LoRa` when the radio cannot make an unmodulated carrier
(`subghz_jammer.c:679-683`); the SX1262 falls back to one buffered packet per
channel instead of an async bit stream (`:458-472`). A radio that stops answering
ends the run with `radio not answering` (`:684`), an empty plan with
`empty band plan` (`:654`), and a missing module with `no Sub-GHz radio` (`:597`).

---

## 3. LoRa app (mesh chat, beacon, monitor)

**Path:** `Main menu → LoRa` — `applications/main/lora/application.fam` (appid
`lora`, own glyph `A_Lora_14`).

**Menu** (`lora_app.c:568-580`): `Chat`, `Beacon`, `Monitor`, `Settings`,
`About`; the `Chat`/`Beacon`/`Monitor` rows start the radio first
(`:408-437`).

**Settings** (`lora_app.c:600-620`) are persisted to
`/ext/apps_data/lora/config.txt` (`lora_settings.c:16`, `:292-336`): five
presets (`lora_settings.c:55-61`), frequency list (`:63-73`), SF/BW/CR, power,
preamble, sync word, CRC, node id and callsign (`:303-326`). Defaults are
`US 906.875 SF11/BW250/CR4/5/+22 dBm/16 preamble/sync 0x2B` — the documented
Meshtastic LONG_FAST PHY (`lora_settings.c:52-61`, `:75-91`).

**What it does.** Native SX1262 mesh: a 30 s auto-beacon on the Beacon screen
(`LORA_BEACON_MS 30000` at `lora_app.h:19`, timer at `lora_app.c:530-540`),
chat to broadcast (`lora_app.c:227-251`), and a monitor that logs peers with
RSSI/SNR. Frames carry version 1, a packet id, a TTL of 3 and a relay flag
(`lora_proto.h:13-33`); mesh relay is a setting (`lora_app.c:472-473`) and
relays jitter deterministically from the packet id (`lora_radio.c:108-132`).
Payload ceiling is 200 bytes (`lora_proto.h:31`).

**Limits.** One SX1262 owner: `lora_radio_start()` fails when the probe does not
answer (`lora_radio.c:228-271`), and the app reports `No LoRa radio` instead of
pretending. Chat is broadcast-only (`LORA_PROTO_BROADCAST`, `lora_proto.h:32`) and the
header is unencrypted by design (`lora_proto.h:21-23`).

---

## 4. Bluetooth → Spam

**Path:** `Main menu → Bluetooth → Spam → <attack>` — `Spam` row at
`applications/main/ble_spam/scenes/scene_main.c:26`, attack list at
`scene_spam_menu.c:3-18`.

**Attacks** (`scene_spam_menu.c:3-18`, enum `ble_spam_app.h:15-37`): Apple
Device Popup, Apple Action Modal, Apple NotYourDevice, Google FastPair, MS
SwiftPair, Samsung Buds, Samsung Watch, Xiaomi QuickConnect, Pair Spam, Pair Spam
(Rickroll), Pair Spam (Custom), Google Sink, Kitchen Sink (all), Apple All-In-One.
Kitchen Sink is listed first as the default pick and Apple All-In-One second; the
rest follow the enum order (`scene_spam_menu.c:28-47`). Pair Spam (Custom) opens
a text input instead of the running scene (`:59-61`).

**Speed ladder** (`scene_running.c:113`): 50 / 100 / 150 / 200 / 300 / 500 ms,
changed with Up/Down while running (`:428-443`).

**50 ms fast modes.** Kitchen Sink and Apple All-In-One start at the fastest
step, 50 ms, not 100: one packet costs five synchronous HCI commands plus two
fixed 2 ms sleeps, and the controller only repeats a payload every 20-40 ms
(`SPAM_ADV_ITVL_MIN/MAX` at `ble_spam_hal.c:52-53`), so anything faster can
replace the previous payload between advertising events and the counter would climb
while nothing left the antenna (`scene_running.c:354-369`). At 100 ms a full
Kitchen Sink family rotation is longer than the target's scan window
(`scene_running.c:361-364`).

**Fast start.** The first packet is sent inside `on_enter`, before the spam
thread and the 250 ms UI tick, so the very first frame already shows
`spamming` with the payload name and the first advertisement is already on air
(`scene_running.c:384-389`).

**Limits.** The BLE stack stays up across the spam section and only advertising
stops between attacks; a full teardown happens when leaving the section, because
each controller init/deinit cycle leaks ~13–20 KB (`ble_spam_hal.c:38-45`,
`:200-215`). Spam advertises connectable and immediately drops any inbound link
so a single connection slot is never left occupied (`ble_spam_hal.c:82-96`).

---

## 5. GPS

**Path:** `Main menu → GPS` — `applications/main/gps/application.fam` (appid
`gps`, glyph `A_Gps_14`).

**What it does.** Reads NMEA from the fitted receiver and shows fix state,
satellites, HDOP, altitude and both coordinates. States are explicit
(`gps_app.c:90-101`): `starting...`, `no GPS unit`, `receiver silent`,
`waiting for fix`, `fix locked`. OK re-runs the bring-up, so a unit plugged in
after the screen opened is picked up without restarting the app
(`gps_app.c:122-133`, footer `OK retry  BACK exit` at `:119`).

**Receiver selection** (`components/furi_hal/furi_hal_gps.c:290-312`):

| Fitted | Pins | Baud | Detected by |
|---|---|---|---|
| Cap LoRa GNSS (ATGM336H) | RX 15 / TX 13 | 115200 | SX1262 probe answering |
| Grove GNSS unit (ATGM336H/AT6668) | RX 2 / TX 1 | 9600 | fallback when the probe answers nothing |

Pin and baud constants live in
`components/furi_hal/boards/board_m5stack_cardputer_adv.h:161-179`. Bring-up is a
bounded 1 s probe for the first NMEA byte; silence fails the init instead of
starting a worker on a dead line (`furi_hal_gps.c:340-402`, probe at `:326-336`).
Release parks the Grove pins again so IR/NFC can claim them
(`furi_hal_gps.c:314-321`).

**Limits.** Both receivers share one UART (`BOARD_PIN_GPS_UART 1`,
board header `:179`): the Cap LoRa pair wins when the SX1262 answered, otherwise
the Grove port is used — the two cannot be read at the same time
(board header `:166-174`, selection `furi_hal_gps.c:295-304`). No fix means no
coordinates (`furi_hal_gps.h:10-22`).

---

## 6. Wardriving app (one radio at a time)

**Path:** `Main menu → Wardriving` — `applications/main/wardriving/application.fam`
(appid `wardriving`, own glyph `A_Wardriving_14`).

**What it does.** Records Wi-Fi APs, BLE devices and Sub-GHz hits, stamped with
the GNSS fix. Modes are `All` / `WiFi` / `BLE` / `Sub-GHz`
(`wardriving_i.h:24-30`); `All` time-slices the radios Wi-Fi → BLE → Sub-GHz for
3 s each (`WD_SLICE_MS 3000`, `wardriving_i.h:21-22`) and only one radio is ever
up (`wardriving_app.c:585-643`).

**Controls** (`wardriving_app.c:585-674`): OK start/stop, Back exits,
Left/Right change mode while idle. The header shows `WARDRIVING` plus
`ALL <radio> REC` or the active mode, and the rows describe only the radio that
owns the session (`WIFI n APs` / `BLE n devices` / `SUB-GHZ n hits`).

**Files** (`WD_DIR "/ext/wardriving"`, `wardriving_i.h:14`):
`/ext/wardriving/wr_YYYYMMDD_HHMMSS.csv` in WiGLE 1.6 format
(`wardriving_app.c:153-185`) and, only in Sub-GHz mode,
`/ext/wardriving/wr_..._sg.csv` with `timestamp,freq_hz,rssi,latitude,longitude`
(`:186-198`). The screen shows the open file name (`:645-651`).

**Limits.** One radio per session; a missing CC1101 refuses with
`Sub-GHz absent` (`wardriving_app.c:445`) and a radio that will not start ends
the mode instead of silently recording something else (`:419`, `:450`). Launch is
inert: the worker waits for `start_req`, so entering the app touches no radio
(`wardriving_app.c:457-484`).

---

## 7. Wi-Fi app → Wardriving (CSV, GPX, KML, JSON)

**Path:** `Main menu → WiFi → Wardriving` — row at
`applications/main/wlan_app/scenes/scene_main.c:80`, scene
`scenes/scene_wardriving.c`.

**What it does.** Logs Wi-Fi APs with the GNSS fix in four files under
`WLAN_WARDRIVE_DIR` = `/ext/apps_data/wlan` (`wlan_wardrive.h:8-10`):

| File | Content | Implementation |
|---|---|---|
| `wardrive_<base>.csv` | WiGLE 1.4, `...,WIFI` rows | `wlan_wardrive.c:445-462`, `:464-493` |
| `wardrive_<base>.gpx` | GPX 1.1 track + one waypoint per sighting | `wlan_wardrive.c:499-527`, `:536-575`, `:615-646` |
| `wardrive_<base>.kml` | KML 2.2 placemark per sighting | `wlan_wardrive.c:652-671`, `:674-708`, `:711-740` |
| `wardrive_<base>.json` | session summary: start/end, `ap_rows`, `unique_bssid`, `distance_m`, `max_rssi`, `satellites`, `gps_unit`, file names | `wlan_wardrive.c:804-869` |

**Limits.** Without a fix the four position columns are 0 and GPX/KML get no
waypoints (`wlan_wardrive.c:764-768`). CSV, GPX and KML failure is fatal; the
summary JSON is the only file whose failure is ignored because the data is already
in the other three (`wlan_wardrive.c:861-862`). The GNSS unit is the same
`furi_hal_gps` receiver as section 5.

---

## 8. NFC — read and crack screens

**What it does.** Both the read popup and the MIFARE Classic dictionary attack
say *which* activation step stopped answering instead of running forever.

**Read screen** (`applications/main/nfc/helpers/protocol_support/nfc_protocol_support.c:386-403`):
a 500 ms counter under the `Don't move` header, so a stalled read is visibly
alive, plus a watchdog that ends the wait after `NFC_READ_TIMEOUT_MS 20000`,
frees the poller and drops back to Detect with an error tone instead of hanging
(`:400`, `:628-670`). `Card lost` / read-failed text stays 2.5 s
(`NFC_READ_FAIL_SHOW_MS 2500`, `:401-403`).

**Detect screen** (`scenes/nfc_scene_detect.c:102`, `:146`) probes the tag once
and prints the stage hint from `nfc_diag_stage_hint()`
(`helpers/nfc_diag.c:237-252`): `no carrier re-plug the unit`, `no tag no ATQA`,
`no UID ATQA ok no SDD`, `no SAK UID ok no SELECT`, `tag ok reading`.

**Crack (dictionary attack) screen**
(`scenes/nfc_scene_mf_classic_dict_attack.c:382-411`): one defined `Crack
stopped` screen with the stage that stopped answering, the probe run once outside
any retry loop (`:389`), a `Retry` button (`:404-409`), and a specific hint when
the tag answered a full activation right after the stop — the card slipped off the
coil (`:391-397`).

**Probe** (`helpers/nfc_diag.h:6-19`, `helpers/nfc_diag.c:199-224`): repeats
field-on, REQA, anticollision (SDD) and SELECT inside the app, bounds the pass to
three frames plus one carrier command, uses no allocation, and drops the carrier
on the way out so the PICC is back in IDLE for the scan that follows
(`nfc_diag.h:43-47`).

**Limit.** There is no readable serial log on this board, so all of this is on
screen or in the diag ring (`docs/AI_HANDOFF.md:15-19`).

---

## 9. Crash record

**What it does.** A panic is recorded before the chip reboots, then shown on the
next boot, written to the SD card and summarised into the diag ring.

**Storage.** A `crashlog` data partition (subtype `0x99`, 4 KB) at `0x620000`
in `partitions_singleapp_large.csv:11-15`, next to IDF's own `coredump`
(`:8-10`). The record holds magic `CRSH`, version 1, checksum, fault PC,
EXCVADDR, exception, core, uptime, reset reason, up to 8 backtrace PCs, ELF SHA
prefix, reason, appid and thread name (`components/crashlog/crashlog.h:9-39`,
`:30-38`, `:50-51`).

**Capture.** A wrapped `esp_panic_handler` hook copies the record into the
partition allocation-free, and a shutdown handler marks a graceful restart
(`crashlog.h:11-16`, `crashlog.c:193-259`). `crashlog_init()` is the first call
in `app_main()` (`main/app_main.c:125-129`).

**Boot screen.** `crashlog_boot_check()` runs once the GUI and storage services
are up (`main/app_main.c:182-185`, `crashlog.c:555`): it mirrors the record to
`/ext/crashlog.txt` (`CRASHLOG_SD_PATH`, `crashlog.c:46`, `:336-341`), appends
one summary line to the diag ring (`:377-382`), and shows a screen with the
reason, appid/thread and up to 8 PCs, footer `OK clear  ESC keep`
(`crashlog.c:388-443`), auto-dismissed after 30 s (`CRASHLOG_UI_TIMEOUT_MS`,
`:44-45`, `:456-476`).

**Symbolising.** `tools/decode_backtrace.py` turns the recorded PCs into
`function + file:line` with the matching ELF: from `/ext/crashlog.txt`, from the
partition (`--dump crashlog.bin`) or from hand-copied PCs (`tools/decode_backtrace.py:1-30`).

**Limit.** The record only exists for a panic after `crashlog_init()` and only
survives as a panic record; a boot with no record still reports the reset reason
as `CRASH <reason> (lost)` (`crashlog.c:388-411`).

---

## 10. Hardware limits that shape the features

| Limit | Effect | Where |
|---|---|---|
| Cap LoRa has no OOK modulator and no constant carrier | `AM270`/`AM650` show `unsupported on Cap LoRa` in Radio Settings; the jammer's `CW` refuses with `no OOK on Cap LoRa` | `subghz_lora.h:11-14`, `scenes/subghz_scene_receiver_config.c:205-217`, `subghz_jammer.c:679-683` |
| Cap LoRa also speaks GFSK, so an AM preset can only become a narrow FSK link | the preset row says so instead of promising an OOK waveform | `scenes/subghz_scene_receiver_config.c:205-216` |
| Grove GPS unit owns GPIO1/GPIO2 while it runs | IR RX (GPIO1) and the Grove I2C bus (NFC cap) are unavailable until `furi_hal_gps_deinit()` parks the pins | board header `:166-174`, `furi_hal_gps.c:314-321`, `furi_hal_infrared.c:37-42` |
| Cap LoRa GNSS and Grove GPS share one UART | they cannot run together: the SX1262 probe decides, the Grove port is only the fallback | board header `:158-179`, `furi_hal_gps.c:290-312` |
| No PSRAM | no SD `.fap` execution, BLE and Wi-Fi cannot coexist, spam keeps the BLE stack up between attacks | `docs/AI_HANDOFF.md:82-98`, `ble_spam_hal.c:38-45` |
