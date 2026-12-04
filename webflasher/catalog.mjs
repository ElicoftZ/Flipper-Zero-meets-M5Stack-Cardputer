// Cardputer-ADV app catalog.
//
// Source of truth:
//   fam_config.py (FLIPPER_BOARD=m5stack_cardputer_adv) + the App() manifests
//   under applications/, applications_user/ and port_apps/.
//
// Sizes are the flash-bearing sections (.text/.rodata/.data/.literal and
// friends) of each app's objects in the reference build_cardputer_adv tree,
// measured with xtensa-esp32s3-elf-size.  They are estimates: the linker adds
// alignment and shared code is not charged to a single app.
//
// referenceBytes is the exact size of the reference build's app-only image,
// build_cardputer_adv/furi_esp32.bin.  baseBytes keeps the required stack and
// every optional app that has no measured size in the baseline, so selecting
// all optional apps reproduces referenceBytes exactly.

export const referenceBytes = 3123904;

// Verified app-only sizes from checked-in binaries (not estimates).
export const knownFirmware = {
  bruceAppOnly: {
    name: "Bruce 1.17 (app-only)",
    bytes: 4498720,
    sha256: "e0b125f8c26c0ecc228ba41ef220f2aee9268ba9a281857ba2e652574562e21e",
    source: "firmware_cardputer/Bruce-1.17-Cardputer-app.bin",
    kind: "app",
  },
  bruceLauncher: {
    name: "Bruce 1.17 (M5Launcher image)",
    bytes: 4564256,
    sha256: "b5609a1f96b07a6de6c3402b4b932467d1147277b6bb1d587ae1780e3f3146c6",
    source: "firmware_cardputer/Bruce-1.17-Cardputer.bin",
    kind: "app",
  },
  launcher: {
    name: "M5 Launcher 3.0.0",
    bytes: 1431680,
    sha256: "de1f3f285f9873e4cc083c6e11281e610acfed4049e9b8381b2c752a4dc4adee",
    source: "firmware_cardputer/Launcher-3.0.0-Cardputer.bin",
    kind: "merged",
  },
  flipperAppOnly: {
    name: "Flipper Cardputer-ADV (app-only)",
    bytes: 3118448,
    sha256: "07af12c64f4b68b5c219d94c198147d27e86766955b80f259f48a055b4957476",
    source: "firmware_cardputer/Flipper-Cardputer-ADV-port.bin",
    kind: "app",
  },
};

// Layouts read from the checked-in partition CSVs.
//   single: partitions_singleapp_large.csv (factory @ 0x10000, 0x600000)
//   dual:   partitions_dualboot_8mb.csv  (ota_0 @ 0x20000/0x330000,
//                                          ota_1 @ 0x350000/0x460000)
export const layouts = {
  single: {
    id: "single",
    name: "Single firmware",
    flashBytes: 8 * 1024 * 1024,
    target: "primary",
    artifacts: ["merged", "app"],
    primary: { name: "Factory app", offset: 0x10000, limit: 0x600000, role: "app" },
  },
  dual: {
    id: "dual",
    name: "Dual boot · two app slots",
    flashBytes: 8 * 1024 * 1024,
    target: "primary",
    artifacts: ["app"],
    primary: { name: "Flipper (ota_0)", offset: 0x20000, limit: 0x330000, role: "app" },
    secondary: { name: "Second app (ota_1)", offset: 0x350000, limit: 0x460000, role: "app" },
  },
};

// M5 Launcher storage mode.  The launcher is a full image flashed at 0x0 and
// replaces the partition table, so this is a capacity check, not a slot layout.
export const launcher = {
  name: "M5 Launcher",
  flashBytes: 8 * 1024 * 1024,
  imageBytes: knownFirmware.launcher.bytes,
};

// User-facing, selectable apps from the reviewed Cardputer-ADV profile.
// `requires` only lists other optional apps; required services are implicit.
export const optionalApps = [
  { id: "about", name: "About", category: "Settings", bytes: null, requires: [] },
  { id: "animation_customize", name: "Animation Customize", category: "Settings", bytes: 2320, requires: [] },
  { id: "archive", name: "Archive", category: "System", bytes: null, requires: [] },
  { id: "asteroids", name: "Asteroids", category: "Games", bytes: 4468, requires: [] },
  { id: "backup_settings", name: "Backup Settings", category: "Settings", bytes: 7633, requires: [] },
  { id: "bad_usb", name: "Bad USB", category: "USB", bytes: 19248, requires: [] },
  { id: "blackjack", name: "Blackjack", category: "Games", bytes: 19398, requires: [] },
  { id: "blackjack_split", name: "Blackjack Split", category: "Games", bytes: 20122, requires: [] },
  { id: "ble_detector", name: "BLE Detector", category: "Bluetooth", bytes: 6294, requires: [] },
  { id: "ble_spam", name: "Bluetooth", category: "Bluetooth", bytes: 41149, requires: [] },
  { id: "bt_settings", name: "Bluetooth Settings", category: "Settings", bytes: null, requires: [] },
  { id: "clock", name: "Clock", category: "Tools", bytes: 1444, requires: [] },
  { id: "desktop_settings", name: "Desktop Settings", category: "Settings", bytes: null, requires: [] },
  { id: "dice_app", name: "Dice D&D", category: "Games", bytes: 10417, requires: [] },
  { id: "doom_fap", name: "DOOM", category: "Games", bytes: 21086, requires: [] },
  { id: "findmy", name: "FindMy Flipper", category: "Bluetooth", bytes: 8524, requires: [] },
  { id: "flipper_pong", name: "Pong", category: "Games", bytes: 1288, requires: [] },
  { id: "flipper_xremote", name: "XRemote", category: "Infrared", bytes: 34656, requires: ["infrared"] },
  { id: "fz_nrf24_jammer", name: "nRF24 Jammer", category: "GPIO", bytes: 24700, requires: [], note: "Requires the NRF24 module in the EXT port." },
  { id: "game15", name: "Game 15", category: "Games", bytes: 4070, requires: [] },
  { id: "hotspot_arcade", name: "Hotspot Arcade", category: "WiFi", bytes: 223651, requires: [] },
  { id: "infrared", name: "Infrared", category: "Infrared", bytes: 30309, requires: [], note: "Uses the built-in IR transceiver." },
  { id: "interface_settings", name: "Interface Settings", category: "Settings", bytes: 1337, requires: [] },
  { id: "key_copier", name: "Key Copier", category: "Tools", bytes: 10960, requires: [] },
  { id: "language", name: "Language", category: "Settings", bytes: null, requires: [] },
  { id: "macro_pad", name: "Macro Pad", category: "Tools", bytes: 24030, requires: [] },
  { id: "mifare_fuzzer", name: "Mifare Fuzzer", category: "NFC", bytes: 6198, requires: ["nfc"], note: "Requires NFC hardware; Cardputer-ADV has no built-in NFC." },
  { id: "module_pins_settings", name: "Module Pins", category: "Settings", bytes: 1301, requires: [] },
  { id: "momentum_app", name: "Momentum", category: "Settings", bytes: 15589, requires: [] },
  { id: "nfc", name: "NFC", category: "NFC", bytes: 100089, requires: [], note: "Requires NFC hardware; Cardputer-ADV has no built-in NFC." },
  { id: "nfc_magic", name: "NFC Magic", category: "NFC", bytes: 49086, requires: [], note: "Requires NFC hardware; Cardputer-ADV has no built-in NFC." },
  { id: "nfc_rfid_detector", name: "RFID Detector", category: "Tools", bytes: 2102, requires: [] },
  { id: "nfc_tools", name: "NFC Tools", category: "NFC", bytes: 700, requires: [], note: "Requires NFC hardware; Cardputer-ADV has no built-in NFC." },
  { id: "notification_settings", name: "Sound & Display", category: "Settings", bytes: 8111, requires: [] },
  { id: "nrf24", name: "NRF 2.4GHz", category: "GPIO", bytes: 32319, requires: [], note: "Requires the NRF24 module in the EXT port." },
  { id: "passport", name: "Passport", category: "Settings", bytes: 856, requires: [] },
  { id: "power_settings", name: "Power Settings", category: "Settings", bytes: 4313, requires: [] },
  { id: "proto_pirate", name: "ProtoPirate", category: "Sub-GHz", bytes: 111681, requires: [] },
  { id: "qrcode", name: "QR Code", category: "Tools", bytes: 9664, requires: [] },
  { id: "recorder", name: "Recorder", category: "Tools", bytes: 2353, requires: [] },
  { id: "rfid2_reader", name: "RFID2 Reader", category: "NFC", bytes: 2839, requires: [], note: "Works with the M5Stack Unit RFID2 (WS1850S, I2C)." },
  { id: "rgb_led", name: "RGB LED", category: "GPIO", bytes: 2290, requires: [] },
  { id: "snake20", name: "Snake 2.0", category: "Games", bytes: 4238, requires: [] },
  { id: "spoofing_settings", name: "Spoofing Options", category: "Settings", bytes: 1989, requires: [] },
  { id: "subghz", name: "Sub-GHz", category: "Sub-GHz", bytes: 116441, requires: [], note: "Uses the built-in CC1101." },
  { id: "subghz_toolkit", name: "SubGHz Toolkit", category: "Sub-GHz", bytes: 11048, requires: ["subghz"] },
  { id: "tamagotchi_p1", name: "Tamagotchi", category: "Games", bytes: 6035, requires: [] },
  { id: "tetris", name: "Tetris", category: "Games", bytes: 2611, requires: [] },
  { id: "texas_holdem", name: "Texas Hold’em", category: "Games", bytes: 1749, requires: [] },
  { id: "wardriving", name: "Wardriving", category: "WiFi", bytes: null, requires: [] },
  { id: "totp", name: "Authenticator", category: "Tools", bytes: 49769, requires: [] },
  { id: "weather_station", name: "Weather Station", category: "Sub-GHz", bytes: 45115, requires: [] },
  { id: "wlan", name: "WiFi", category: "WiFi", bytes: 143772, requires: [] },
  { id: "xyz_vh8t_slots", name: "Slots", category: "Games", bytes: 4588, requires: [] },
  { id: "zerofido", name: "ZeroFIDO", category: "Tools", bytes: 90316, requires: [] },
];

// Core stack from the same profile. These are always present and are not
// separately selectable; their sizes stay in baseBytes.
export const requiredComponents = [
  { id: "input", name: "Input service" },
  { id: "notification", name: "Notification service" },
  { id: "gui", name: "GUI service" },
  { id: "dialogs", name: "Dialogs service" },
  { id: "locale", name: "Locale service" },
  { id: "cli", name: "CLI startup" },
  { id: "cli_vcp", name: "CLI VCP service" },
  { id: "storage", name: "Storage service" },
  { id: "storage_start", name: "Storage startup" },
  { id: "power", name: "Power service" },
  { id: "power_start", name: "Power startup" },
  { id: "loader", name: "Loader service" },
  { id: "loader_start", name: "Loader startup" },
  { id: "namechanger_srv", name: "Name changer" },
  { id: "desktop", name: "Desktop service" },
  { id: "cli_subghz", name: "Sub-GHz CLI plugin" },
  { id: "subghz_load_dangerous_settings", name: "Sub-GHz frequency startup" },
  { id: "js_app", name: "JS Runner" },
  { id: "js_app_start", name: "JS Runner startup" },
  { id: "js_event_loop", name: "JS event loop" },
  { id: "js_gui", name: "JS GUI" },
  { id: "js_gui__button_menu", name: "JS GUI · button menu" },
  { id: "js_gui__button_panel", name: "JS GUI · button panel" },
  { id: "js_gui__byte_input", name: "JS GUI · byte input" },
  { id: "js_gui__dialog", name: "JS GUI · dialog" },
  { id: "js_gui__empty_screen", name: "JS GUI · empty screen" },
  { id: "js_gui__file_picker", name: "JS GUI · file picker" },
  { id: "js_gui__icon", name: "JS GUI · icon" },
  { id: "js_gui__loading", name: "JS GUI · loading" },
  { id: "js_gui__menu", name: "JS GUI · menu" },
  { id: "js_gui__number_input", name: "JS GUI · number input" },
  { id: "js_gui__popup", name: "JS GUI · popup" },
  { id: "js_gui__submenu", name: "JS GUI · submenu" },
  { id: "js_gui__text_box", name: "JS GUI · text box" },
  { id: "js_gui__text_input", name: "JS GUI · text input" },
  { id: "js_gui__vi_list", name: "JS GUI · variable list" },
  { id: "js_gui__widget", name: "JS GUI · widget" },
  { id: "js_infrared", name: "JS infrared" },
  { id: "js_math", name: "JS math" },
  { id: "js_notification", name: "JS notification" },
  { id: "js_storage", name: "JS storage" },
  { id: "js_subghz", name: "JS Sub-GHz" },
  { id: "js_blebeacon", name: "JS BLE beacon" },
];

export const unavailableApps = [
  { id: "lfrfid", name: "125 kHz RFID", reason: "Excluded from the Cardputer-ADV profile: no 125 kHz RFID front-end." },
  { id: "wolf3d", name: "Wolf3D", reason: "Excluded from the Cardputer-ADV profile: requires PSRAM." },
  { id: "debug_apps", name: "Debug & test apps", reason: "Excluded from the release build profile (applications/debug)." },
];

export const optionalById = new Map(optionalApps.map((app) => [app.id, app]));

const knownOptionalBytes = optionalApps.reduce(
  (total, app) => total + (app.bytes ?? 0),
  0,
);

// Everything that stays in every build: required components plus the optional
// apps whose size was not measured. Selecting every optional app therefore
// produces referenceBytes.
export const baseBytes = referenceBytes - knownOptionalBytes;
