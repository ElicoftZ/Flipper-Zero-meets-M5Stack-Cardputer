# Credits & Third-Party Attributions

This firmware is not written from scratch. It is a derivative work built by grafting
several upstream projects together, and it bundles third-party libraries whose
licenses require attribution. Everything below is attributed to its actual upstream
source; if you reuse this tree, keep these notices.

The authoritative license text always lives in the upstream repository — follow the
links rather than relying on the summaries here.

---

## Project lineage (the foundation)

This repository is a **graft**: M5Stack Cardputer / Cardputer-ADV hardware support from
0xhalloween was merged onto the Sor3nt ESP32 port of the Flipper Zero firmware.

| Project | Author | Role | License |
|---|---|---|---|
| [Flipper Zero firmware](https://github.com/flipperdevices/flipperzero-firmware) | Flipper Devices Inc. | The original firmware, application framework, GUI, and every Flipper app in this tree | GPL-3.0 |
| [Flipper-Zero-ESP32-Port](https://github.com/Sor3nt/Flipper-Zero-ESP32-Port) | [Sor3nt](https://github.com/Sor3nt) | **The foundation of this port** — Flipper Zero firmware ported to ESP32. The loader, `flipper_application`, HAL structure and ESP-IDF integration all originate here | see upstream |
| [Flipper-Zero-ESP32-ADV](https://github.com/0xhalloween/Flipper-Zero-ESP32-ADV) | [0xhalloween](https://github.com/0xhalloween) | **The Cardputer ADV bridge** — M5Stack Cardputer and Cardputer-ADV board support grafted onto the Sor3nt base | see upstream |
| [M5Stack](https://github.com/m5stack) | M5Stack Technology Co Ltd | Cardputer ADV hardware, pinouts, panel/keyboard/IMU documentation and reference drivers | MIT (per-component) |

Without Sor3nt's port there would be no ESP32 Flipper at all, and without
0xhalloween's bridge there would be no Cardputer ADV support to graft onto it.

---

## Ported into this tree

| Project | Author | License |
|---|---|---|
| [Hotspot Arcade](https://github.com/tarikbc/hotspot-arcade) | Tarik Caramanico ([@tarikbc](https://github.com/tarikbc)) | **MIT** — Copyright (c) 2026 Tarik Caramanico |
| [M5UnitUnified](https://github.com/m5stack/M5UnitUnified) | M5Stack Technology Co Ltd | **MIT** — Copyright (c) 2024 M5Stack Technology CO LTD |

Both are MIT, so the copyright notice above must be retained in any redistribution.

---

## App authors

Credits as declared by each app's own manifest (`fap_author`), which is the project's
own record of authorship:

* **SkorP** — RFID detector (`nfc_rfid_detector`)
* **@gid9798 and @xMasterX** — SubGHz / related apps
* **@kala13x** — apps carrying that attribution
* **@MatthewKuKanich**, **@Willzvul**, **@Ka3u6y6a**, **@spheeere98**, **@Sil333033** — per their manifests
* **Alexander Kopachov (@akopachov)**, **Alex Stoyanov**, **Bob Matcuk**, **W0rthlessS0ul**, **cyanic**, **vh8t** — per their manifests

The desktop, lock menu, notification, momentum settings and animation systems derive
from the **Momentum** firmware lineage. Several apps are conventional ports of
community Flipper apps; where an app's manifest names an author, that author is the
credit.

---

## Bundled third-party libraries

| Library | Author | License |
|---|---|---|
| [ESP-IDF](https://github.com/espressif/esp-idf) | Espressif Systems | Apache-2.0 |
| [TinyUSB](https://github.com/hathach/tinyusb) | Ha Thach (tinyusb.org) | MIT — LICENSE vendored under `managed_components/espressif__tinyusb/` |
| [u8g2](https://github.com/olikraus/u8g2) | Oliver Kraus (olikraus@gmail.com) | BSD-2-Clause — Copyright (c) 2016 olikraus@gmail.com |
| [mbedTLS](https://github.com/Mbed-TLS/mbedtls) | The Mbed TLS Contributors | Apache-2.0 |
| [mJS](https://github.com/cesanta/mjs) | Cesanta Software | see upstream |
| [nanopb](https://github.com/nanopb/nanopb) | Petteri Aimonen | zlib-style — see upstream |
| [protobuf-c](https://github.com/protobuf-c/protobuf-c) | Dave Benson and contributors | BSD-2-Clause — see upstream |
| [heatshrink](https://github.com/atomicobject/heatshrink) | Atomic Object | ISC — see upstream |

Where a license file is not vendored into `components/`, the upstream repository is
the authoritative source and its copyright notice still applies.

---

## Note on this repository's license

The upstream Flipper Zero firmware is **GPL-3.0**, and this tree is a derivative of it,
so distributed binaries are subject to GPL-3.0: the corresponding source must be made
available.

**This repository currently has no top-level `LICENSE` file.** If you distribute builds,
add the GPL-3.0 text and keep the notices above intact — that is a requirement of the
upstream license, not a courtesy.
