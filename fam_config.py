import os

MANIFEST_ROOTS = [
    "components",
    "applications",
    "applications_user",
    "port_apps",
]

APP_SOURCE_OVERRIDES = {
    "desktop": "applications",
    "storage": "applications",
}

APPS = [
    "input",
    "notification",
    "gui",
    "dialogs",
    "locale",
    "cli",
    "cli_vcp",
    "storage",
    "storage_start",
    "power",
    "power_start",
    "power_settings",
    "loader",
    "loader_start",
    "namechanger_srv",
    "spoofing_settings",
    "notification_settings",
    "interface_settings",
    "momentum_app",
    "python_app",
    "desktop",
    "archive",
    "about",
    "firmware_update",
    "backup_settings",
    "module_pins_settings",
    "animation_customize",
    "bt_settings",
    "clock",
    "bad_usb",
    # "usb_killer",  # temporarily disabled: HID report storm caused host instability
    "subghz",
    "cli_subghz",
    "subghz_load_dangerous_settings",
    "passport",
    "nfc",
    "nfc_tools",
    "infrared",
    "lfrfid",
    "wlan",
    "language",
    "wardriving",
    "hotspot_arcade",
    "nrf24",
    "ble_spam",
    "ble_detector",
    "js_app",
    "js_event_loop",
    "js_gui",
    "js_gui__loading",
    "js_gui__empty_screen",
    "js_gui__submenu",
    "js_gui__text_input",
    "js_gui__number_input",
    "js_gui__button_panel",
    "js_gui__popup",
    "js_gui__button_menu",
    "js_gui__menu",
    "js_gui__vi_list",
    "js_gui__byte_input",
    "js_gui__text_box",
    "js_gui__dialog",
    "js_gui__file_picker",
    "js_gui__widget",
    "js_gui__icon",
    "js_notification",
    "js_math",
    "js_storage",
    "js_subghz",
    "js_infrared",
    "js_blebeacon",
    # js_serial, js_gpio, js_i2c, js_spi excluded - need HAL porting
    "key_copier",
    "asteroids",
    "blackjack",
    "blackjack_split",
    "dice_app",
    "doom_fap",
    "qrcode",
    "xyz_vh8t_slots",
    "flipper_xremote",
    "rgb_led",
    "game15",
    "fz_nrf24_jammer",
    "flipper_pong",
    "proto_pirate",
    "recorder",
    "snake20",
    "tamagotchi_p1",
    "tetris",
    "texas_holdem",
    "weather_station",
    "zerofido",
    "findmy",
    "totp",
    "rfid2_reader",
    "nfc_rfid_detector",
    "mifare_fuzzer",
    "nfc_magic",
]

# Boards without NFC / IR hardware – exclude the corresponding apps
_board = os.environ.get("FLIPPER_BOARD", "")
if _board == "m5stack_cardputer_adv":
    APPS.append("desktop_settings")
    APPS.append("macro_pad")
    # Meshtasic (Meshtastic node) on the SX1262. Only the ADV board exposes the
    # Cap LoRa pins (BOARD_PIN_LORA_NSS and friends), so it is not built
    # elsewhere.
    APPS.append("meshtasic")
    # Grove / Cap-LoRa GNSS status screen. furi_hal_gps drives UART1:
    # Grove unit on GPIO2 (RX) / GPIO1 (TX) at 9600, or the Cap LoRa
    # ATGM336H on GPIO15 / GPIO13 at 115200 when the cap is fitted.
    APPS.append("gps")
    # RocketGod's SubGHz Toolkit: read-only protocol inspection and KeeLoq key
    # export. Embedded because this board has no SD card in normal use.
    APPS.append("subghz_toolkit")
_boards_without_nfc = set()
_boards_without_ir = set()
# Neither Cardputer has an RDM6300/RFID front-end (BOARD_HAS_RFID=0).
_boards_without_lfrfid = {"m5stack_cardputer", "m5stack_cardputer_adv"}

# Wolf3D shares Doom's requirements (PSRAM, ST7789 320xN, I2S speaker).
# Both Cardputer boards are excluded (no PSRAM / PSRAM disabled).
_boards_without_wolf3d = {"m5stack_cardputer", "m5stack_cardputer_adv"}

if _board in _boards_without_nfc:
    APPS = [a for a in APPS if a not in ("nfc", "nfc_tools")]

if _board in _boards_without_lfrfid:
    APPS = [a for a in APPS if a != "lfrfid"]

# m5stack_cardputer (standard) has no CC1101 (BOARD_HAS_SUBGHZ=0) → excluded.
# m5stack_cardputer_adv ships SubGHz (BOARD_HAS_SUBGHZ=1) → NOT excluded.
_boards_without_subghz = {"m5stack_cardputer"}

# NRF24 plugs into the slot. Standard Cardputer has none
# (BOARD_HAS_NRF24=0); Cardputer-ADV does (BOARD_HAS_NRF24=1) → NOT excluded.
_boards_without_nrf24 = {"m5stack_cardputer"}

if _board in _boards_without_ir:
    APPS = [a for a in APPS if a not in ("infrared", "js_infrared")]

if _board in _boards_without_subghz:
    APPS = [a for a in APPS if a not in ("subghz", "cli_subghz", "subghz_load_dangerous_settings", "js_subghz")]

if _board in _boards_without_nrf24:
    APPS = [a for a in APPS if a != "nrf24"]

# NOTE: cli_vcp and dolphin look like easy RAM wins (~4KB stack each) but both
# are hard-wired into the desktop service: desktop.c calls cli_vcp_enable/disable
# directly (USB-Storage/qFlipper toggles) and lists "dolphin" in its `requires`
# while opening RECORD_DOLPHIN. Dropping either breaks the link / hangs the UI,
# so they stay. The real RAM wins are BLE-off (~68KB) + smaller WiFi buffers.

# qFlipper and USB-Storage live in the desktop lock menu
# (applications/services/desktop) which gates them itself.
# The build is single-boot (partitions_singleapp_large.csv); the Control Center
# "Switch to Bruce" tile was removed together with the dual-boot layout.

if _board in _boards_without_wolf3d:
    APPS = [a for a in APPS if a != "wolf3d"]

# ---- Optional custom-build app selection -------------------------------
# FLIPPER_APPS="subghz,nfc,..." restricts the image to the listed optional
# apps. Dependencies are pulled in automatically and required services always
# stay, so the image still boots. Unset keeps the full reviewed profile.
_selected_env = os.environ.get("FLIPPER_APPS", "").strip()
if _selected_env:
    import re as _re

    def _catalog_optional():
        try:
            _path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "webflasher", "catalog.mjs")
            _text = open(_path, encoding="utf-8").read()
        except OSError:
            return {}
        _block = _text.split("export const optionalApps", 1)[1].split("export const requiredComponents", 1)[0]
        _apps = {}
        for _line in _block.splitlines():
            _m = _re.search(r'id:\s*"([^"]+)"', _line)
            if not _m:
                continue
            _req = _re.search(r"requires:\s*\[([^\]]*)\]", _line)
            _apps[_m.group(1)] = _re.findall(r'"([^"]+)"', _req.group(1)) if _req else []
        return _apps

    # The web flasher catalogue was scrapped. Without it there is nothing to
    # validate FLIPPER_APPS against, so a selected app that is not in this board's
    # own APPS list is reported instead of the build aborting on a missing file.
    _optional = _catalog_optional()
    if not _optional:
        _optional = {}
    _wanted = {a.strip() for a in _selected_env.split(",") if a.strip()}
    _unavailable = _wanted - set(APPS)
    if _unavailable:
        raise SystemExit("FLIPPER_APPS app(s) not in this board profile: " + ", ".join(sorted(_unavailable)))
    _queue = list(_wanted)
    while _queue:
        for _dep in _optional.get(_queue.pop(), []):
            if _dep not in _wanted:
                _wanted.add(_dep)
                _queue.append(_dep)
    _required = set(APPS) - set(_optional)
    APPS = [a for a in APPS if a in _required or a in _wanted]

EXTRA_EXT_APPS = []
TARGET_HW = 32
AUTORUN_APP = ""
