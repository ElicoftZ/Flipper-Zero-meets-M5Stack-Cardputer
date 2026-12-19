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

## 3. Meshtasic (Meshtastic node, colour UI)

**Path:** `Main menu → Meshtasic` — `applications/main/lora/application.fam`
(appid `meshtasic`, entry `meshtastic_app`, own glyph `A_Lora_14`).

**Colour screen** (`lora_ui.c`, `lora_gfx.c`). Meshtasic is the only app that
paints the 240x135 ST7789 directly: it takes the panel through
`gui_direct_draw_acquire()` (the 128x64 Flipper canvas stays suspended while
the app runs), paints each frame as 16-row RGB565 stripes in one DMA buffer
(`lora_ui_draw()`) and pushes each stripe with `esp_lcd_panel_draw_bitmap()`
under `furi_hal_spi_bus_lock()`. `lora_gfx.c` holds the 5x7 pixel font,
boxes, bubbles and clipped text helpers; the green-accent palette lives in
`lora_gfx.h`. Every screen has an 18 px header (title, battery shell +
percentage from `furi_hal_power_get_pct()`, `+` while charging) and a 12 px
key-hint footer.

**Screens** (`lora_ui.c`). Menu: `Chat`, `Node info`, `Monitor`, `Settings`,
`About`; the radio-starting rows show `No LoRa radio` if the SX1262 probe
fails. Chat: frequency/channel strip, own bubbles in the accent colour with
`ack` / `nak N` once answered, and received bubbles with sender name, hops
(`hop_start - hop_limit`), RSSI/SNR and word-wrapped text; Up/Down scroll back
through the log, Enter or any typed letter opens the text field. Node info:
own NodeInfo card (long name, short name, node id, TX count) and the
heard-nodes list with name, hops, RSSI/SNR and age
(`lora_app_peer_snapshot()`); OK sends now, and NodeInfo is broadcast every
30 s (`LORA_BEACON_MS`) while the radio is up. Monitor: radio state, big
RSSI/SNR, signal bar, RX/TX/RLY/FRN/CRC/FAIL counters and the last packet
port/length. Settings: node name, short name, region, channel, mesh relay and
Phone BLE (toggles the Meshtastic Phone API transport on and off while the app
is open). About shows the version card.

**Keys** (`lora_ui_input()`, subscribed to `RECORD_INPUT_EVENTS`). The
Cardputer arrows (`InputKeyUp/Down/Left/Right`), Enter (`InputKeyOk`) and
Back/Del (`InputKeyBack`) drive every screen; printable characters arrive as
`InputTypeText` with the ASCII code in `InputEvent.key`. In the text field a
character appends, Back/Del deletes, hold Back cancels and Enter sends the
chat message or saves the setting.

**Settings** (`lora_app.c`, `lora_settings.c`) are persisted to
`/ext/apps_data/meshtasic/config.txt`: `name`, `short`, `region` (US/EU),
`freq` (US 906.875 MHz / EU 869.525 MHz), `channel` (LongFast), `mesh` (relay),
`ble` (Phone BLE) and `node` (node id). The LongFast PHY is fixed: SF11/BW250/
CR4/5, preamble 16, sync 0x2B, 22 dBm (`lora_radio.c`).

**What it does.** Meshtastic wire format from meshtastic/firmware: the
16-byte unencrypted PacketHeader (to, from, id, flags with hop limit/ACK/MQTT/
hop start, channel hash, next hop, relay node) followed by the AES-128-CTR
Data protobuf with the default LongFast PSK (`AQ==`, `lora_proto.c`). Decodes
text messages (`TEXT_MESSAGE_APP`, portnum 1), NodeInfo (`NODEINFO_APP`, 4),
Position (`POSITION_APP`, 3, lat/lon) and Routing (`ROUTING_APP`, 5), and
sends our own text and NodeInfo broadcasts with node id, long/short names
and hardware model (112 on Cardputer ADV, 42 otherwise). The node database
keeps every heard node's id, long/short names, last heard, hops, RSSI/SNR and
position (`lora_app_remember_node()`, capped by `LORA_PEER_COUNT`). Mesh relay
is a setting: heard frames addressed to others are rebroadcast with
`hop_limit - 1`, our relay byte and a deterministic jitter, skipping our own
echo and duplicate `(from, id)` pairs so no packet loops back into the radio;
foreign frames are counted for the monitor (`lora_radio.c`). A `want_ack`
packet addressed to us gets a ROUTING ACK (error NONE) with its request id
repeated across the dedupe gate; a `want_response` request gets a NO_RESPONSE
routing error (NodeInfo requests get our NodeInfo instead); an undecodable
`want_ack` packet addressed to us gets NO_CHANNEL. Received ACKs/routing
errors and implicit ACKs (hearing a neighbour rebroadcast one of our frames)
match our pending send ids and mark the own chat bubble `ack` / `nak N`.
NodeInfo is broadcast on radio start and every 30 s while the radio is up.
Leaving Chat/Node info/Monitor stops the radio, so settings changes apply on
the next radio start.

**Phone BLE** (`lora_ble.c`, `lora_ble.h`). With Phone BLE on, Meshtasic
brings up the NimBLE host through `furi_ble_stack_start()` and advertises the
Meshtastic service UUID `6ba1b218-15a8-461f-9fa8-5dcae273eafd` plus Battery
Service `0x180F` (Just Works, `NO_PIN`, preferred ATT MTU 517). The GATT
service exposes ToRadio (`f75c76d2-129e-4dad-a1dd-7866124401e7`, write),
FromRadio (`2c55e69e-4993-11ed-b878-0242ac120002`, read) and FromNum
(`ed9da18c-a800-4f66-a670-aa7547e34453`, read + notify), one raw protobuf per
GATT value. The phone handshake is handled on the NimBLE host task: heartbeat
pushes a `QueueStatus`, `want_config_id` starts a FromRadio stream in the
Meshtastic order (`my_info`, device UI config, own `node_info`, `metadata`,
8 primary-channel slots, Config device/power/network/display/lora/bluetooth/
security/sessionkey/device_ui, 8 module configs, other known nodes, then
`config_complete_id` with the phone's nonce); nonces 69420 and 69421 skip or
only send the node DB. FromRadio returns 0 bytes when the stream and queue are
empty. A ToRadio TEXT_MESSAGE_APP packet becomes a mesh text sent through
`lora_radio_send_text_to()` (broadcast or unicast, with ACK request) from the
app thread on its tick; the radio is brought up on demand through
`lora_app_request_radio()`. Received text, NodeInfo and Position frames and
learned node names are queued to the phone as FromRadio MeshPacket/NodeInfo
messages, and `lora_ble_stop()` tears the transport down on app exit or when
Phone BLE is switched off. The setting is persisted as `ble` and starts BLE at
app open only when on.

**Limits.** One SX1262 owner: `lora_radio_start()` fails when the probe does
not answer, and the app reports `No LoRa radio` instead of pretending. Chat is
broadcast-only and the PacketHeader is unencrypted (the Data payload is
AES-CTR). The colour UI assumes the 240x135 ST7789 panel; the rest of the
firmware keeps its Flipper 1-bit canvas and orange theme.

**RAM gate.** Before opening, Meshtasic stops WiFi and suspends the BLE stack
(`bt_suspend_for_heavy_app()`), so neither holds RAM while the app is up; BLE
is resumed after exit. With the stacks' RAM freed, the app refuses to open
with a `Meshtasic Unavailable` dialog when internal heap is below 36 KB free
or the largest block is below 12 KB (`LORA_APP_MIN_FREE_INTERNAL` /
`LORA_APP_MIN_LARGEST_INTERNAL`). Starting the radio re-checks 16 KB free /
8 KB largest and shows `Not enough RAM` on the colour notice if the heap has
drained (`LORA_RADIO_MIN_FREE_INTERNAL` / `LORA_RADIO_MIN_LARGEST_INTERNAL`).
Message, peer and input tables are fixed-size (`LORA_LOG_COUNT`,
`LORA_PEER_COUNT`, `LORA_INPUT_MAX`); the whole app is heap-allocated at
open and freed on exit (radio, tables, UI, queue), with no static buffers.
The Phone BLE transport checks its own gate before starting (`48 KB` free / `12 KB`
largest internal, `LORA_BLE_MIN_FREE_INTERNAL` / `LORA_BLE_MIN_LARGEST_INTERNAL`)
and shows a `Phone BLE` notice when Bluetooth RAM was released for Wi-Fi, the
heap is short, or the stack fails to start; it stays down and the app keeps
running. BLE and the SX1262 share the app's one radio: Wi-Fi and the btshim
serial stack are suspended for the whole Meshtasic session, and the BLE transport
is stopped before the app exits and `bt_resume_after_heavy_app()` restores the
serial stack.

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
`waiting for fix`, `fix locked`. When no receiver answers, the reason row
(`furi_hal_gps_error()`) shows `no NMEA on Cap/Grove` and `check module/cable`.
OK re-runs the bring-up, so a unit plugged in
after the screen opened is picked up without restarting the app
(`gps_app.c:122-133`, footer `OK retry  BACK exit` at `:119`).

**Receiver selection** (`components/furi_hal/furi_hal_gps.c:340-410`):

| Fitted | Pins | Baud tried | Detected by |
|---|---|---|---|
| Cap LoRa GNSS (ATGM336H) | RX 15 / TX 13 | 115200 then 9600 | runtime NMEA probe on the header pair |
| Grove GNSS unit (ATGM336H/AT6668) or custom Grove GPS | RX 2 / TX 1 | 9600 then 115200 | runtime NMEA probe on the Grove pair |

Pin and baud constants live in
`components/furi_hal/boards/board_m5stack_cardputer_adv.h:161-179`. The SX1262
answer only chooses which pin pair is probed first (`furi_hal_subghz_is_lora()`
in `gps_candidate_ports()`); both pairs and both baud rates are still probed,
so a Cap LoRa GNSS on the header pins is found even when the SX1262 probe did
not answer, and a Grove receiver works beside a LoRa cap. Each attempt is a
bounded 1 s probe for a checksum-valid RMC/GGA sentence; silence fails the
init instead of starting a worker on a dead line (`gps_probe_receiver()`).
Release parks the Grove pins again so IR/NFC can claim them
(`gps_release_pins()`). The running receiver is reported to the M5UnitUnified
registry as `FuriHalM5UnitGps` (`furi_hal_m5unit_report()`), refreshed every
5 s while NMEA arrives.

**Limits.** Both receivers share one UART (`BOARD_PIN_GPS_UART 1`,
board header `:179`): only one pair is probed at a time and only the first
receiver that answers NMEA is used — the two cannot be read at the same time
(board header `:166-174`). When no receiver answers on either pair, the screen
shows `no GPS unit` with the reason row `no NMEA on Cap/Grove` and
`check module/cable`; OK re-probes. No fix means no coordinates
(`furi_hal_gps.h`).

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

## 10. Python app (embedded MicroPython, colour UI)

**Path:** `Main menu → Python` — `applications/main/python_app/application.fam`
(appid `python_app`, entry `python_app`, glyph `A_Python_14`).

**What it does.** Lists `.py` files in `/ext/python` and runs the selected one.
Up/Down select, OK runs, Back exits; the empty list says `No .py files` and
`put scripts in /ext/python`. Run screen:
`python_ui.c`, `python_runtime.c`, `python_runtime.h`, `python_app.c`.

**Colour screen** (`python_ui.c`, `python_gfx.c`). The app takes the 240x135
ST7789 through `gui_direct_draw_acquire()` (the 128x64 Flipper canvas stays
suspended while it runs), paints 16-row RGB565 stripes in one DMA buffer and
pushes each stripe with `esp_lcd_panel_draw_bitmap()` under
`furi_hal_spi_bus_lock()`. Header carries the file name and state
(`running` / `done` / `error` / `stopped`); the console wraps and scrolls
`print()` output and tracebacks.

**Liveness.** A top sweep under the header and a left-edge pip move while the
worker state is `running`; they stop on done/error/stopped and freeze in place
if the app thread itself hangs.

**MicroPython** (`components/micropython_embed/`, `tools/micropython_embed.sh`).
The embed port is vendored as generated C sources with `mpconfigport.h`
(compiler, GC, floats, `math`, `sys`; no threads, radios, VFS or hardware
modules). `tools/micropython_embed.sh` builds `mpy-cross` and the embed port
once (`bash tools/micropython_embed.sh`) and copies the generated sources
into the component; the committed output keeps normal CMake/IDF builds
self-contained. `python_runtime.c` supplies the
stdout HAL hook so every print lands in the colour console instead of UART0.

**RAM gate.** Like Meshtasic, opening stops WiFi and calls
`bt_suspend_for_heavy_app()` so neither stack holds RAM; BLE/WiFi are restored
after exit. The app refuses to open with a `Python Unavailable` dialog when
internal heap is below 96 KB free or 56 KB largest, allocates a 48 KB
MicroPython heap, a 12 KB worker stack and a 16 KB source cap, and frees
everything on exit.

**Limits.** Single-file pure Python, no stdin, no `open()`/VFS, no `machine`,
`network` or Bluetooth modules; scripts are capped at 16 KB. A dead or missing
MicroPython core still opens the app and prints `MicroPython core not built` in
the console instead of breaking the firmware build.

---

## 11. Hardware limits that shape the features

| Limit | Effect | Where |
|---|---|---|
| Cap LoRa has no OOK modulator and no constant carrier | `AM270`/`AM650` show `unsupported on Cap LoRa` in Radio Settings; the jammer's `CW` refuses with `no OOK on Cap LoRa` | `subghz_lora.h:11-14`, `scenes/subghz_scene_receiver_config.c:205-217`, `subghz_jammer.c:679-683` |
| Cap LoRa also speaks GFSK, so an AM preset can only become a narrow FSK link | the preset row says so instead of promising an OOK waveform | `scenes/subghz_scene_receiver_config.c:205-216` |
| Grove GPS unit owns GPIO1/GPIO2 while it runs | IR RX (GPIO1) and the Grove I2C bus (NFC cap) are unavailable until `furi_hal_gps_deinit()` parks the pins | board header `:166-174`, `furi_hal_gps.c:314-321`, `furi_hal_infrared.c:37-42` |
| Cap LoRa GNSS and Grove GPS share one UART | they cannot run together: the SX1262 probe decides, the Grove port is only the fallback | board header `:158-179`, `furi_hal_gps.c:290-312` |
| No PSRAM | no SD `.fap` execution, BLE and Wi-Fi cannot coexist, spam keeps the BLE stack up between attacks | `docs/AI_HANDOFF.md:82-98`, `ble_spam_hal.c:38-45` |
