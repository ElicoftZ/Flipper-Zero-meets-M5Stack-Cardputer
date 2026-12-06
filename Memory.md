# Project memory — Flipper Zero firmware port for M5Stack Cardputer ADV

Repo: `C:\Users\Eli\Downloads\flipper`, branch `Main`,
origin `ElicoftZ/Flipper-Zero-meets-M5Stack-Cardputer` (public).
Site: https://elicoftz.github.io/Flipper-Zero-meets-M5Stack-Cardputer/

## Hardware / toolchain facts

- M5 Cardputer ADV: ESP32-S3, 8 MB flash, **no PSRAM**, unicore FreeRTOS.
  Memory is the binding constraint everywhere (NFC worker stack 8 KB, BLE resident).
- ESP-IDF v5.4.1 at `D:\Espressif\frameworks\esp-idf-v5.4.1`, tools at `D:\Espressif`.
- Python is not on PATH. Use
  `D:\Espressif\python_env\idf5.4_py3.11_env\Scripts\python.exe` (has PyYAML/Pillow).
- Local builds: run from a **cmd** wrapper, not pwsh (`./build.sh` and
  `idf.py ... -DSDKCONFIG_DEFAULTS="a;b"` break in a pwsh pipeline and the
  Windows `;` separator is eaten). Wrapper pattern:
  `call D:\Espressif\frameworks\esp-idf-v5.4.1\export.bat` then
  `idf.py -B build_cardputer_adv -DIDF_TARGET=esp32s3 -DFLIPPER_BOARD=m5stack_cardputer_adv -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.m5stack_cardputer_adv" build`.
  (`build_cardputer` = standard Cardputer.)
- A stale root `sdkconfig` + stale build dir with another target gives
  `CMAKE_TOOLCHAIN_FILE 'toolchain-esp32s3' does not match ... 'esp32c6'`.
  Fix: delete `sdkconfig` and the build dir, pass `-DIDF_TARGET=esp32s3`.
- `CONFIG_NEWLIB_NANO_FORMAT=y`: there is **no C99 `z` length modifier**, so
  `%zu` prints literally as "zu". Use `%u` with a cast for `size_t` in UI strings.
- PN532 needs >= 5 ms bus-free time (tBuf) between commands; do not lower it.

## CI / release pipeline

- **Source-only repo (2026-12): no binaries are committed.** `Beta_Firmware/`,
  `sdcard.zip` and the FAPCompiler/FAPVerifier/FAPManager executables were **removed**
  (GPL distribution hygiene + repo size). Firmware and the SD pack are workflow artifacts
  only; do not add `.bin`, `.zip`, `.exe` back.
- `.github/workflows/build.yml`: builds `m5stack_cardputer` + `m5stack_cardputer_adv`,
  packages `artifact_staging/`, and (ADV only) runs `tools/make_sdcard_zip.py` into the
  artifact. There is no publish-back job any more.
- `.github/workflows/deploy-pages.yml` publishes `webflasher/` and downloads the ADV
  artifact from the newest successful build run (`workflow_run.id`, or the REST API on
  manual dispatch) to stage `/firmware/Flipper-universal-merged.bin`. It needs
  `permissions: actions: read` for the cross-run artifact download.
- **Key fact:** commits pushed with the workflow token (`GITHUB_TOKEN`) never trigger
  `push` workflows — not `paths`, not `[skip ci]`. That is why the Pages workflow also
  listens to `workflow_run: [completed]` of the build workflow (success only).
- **Repo layout:** root keeps only build entrypoints + `Memory.md`; human docs and images
  live in `docs/` (`docs/img/` for screenshots). `Memory.md` is AI-only context, never
  move it into `docs/`.
- Local `git push` of a workflow-only commit produced **no runs** (`head_sha` query
  `total_count=0`) — GitHub stops scheduling runs for pushes from this account. Workaround:
  `gh workflow run build.yml -R ... --ref Main`, or let the next code push carry the change.
- Bot commit message no longer contains `[skip ci]` (it would skip every workflow).
- Pushing fails as non-fast-forward after the bot commits Beta: always
  `git fetch origin && git rebase origin/Main` before `git push origin Main`.
- Required commit trailers (exact):
  `Co-authored-by: Codex <267193182+codex@users.noreply.github.com>`,
  `Co-authored-by: OpenCode <219766164+opencode-agent[bot]@users.noreply.github.com>`,
  `Co-authored-by: DeepSeek <noreply@deepseek.com>`,
  `Co-authored-by: GLM <service@zhipuai.cn>`.
- Credentials: `gh auth setup-git` (scopes include `workflow`). Do not commit build churn
  (`sdkconfig`, `dependencies.lock`, `build_*`, `build_wd2`).
- Device only boots a flashed image after a physical power cycle; esptool cannot leave
  ROM download mode.

## Web flasher

- `webflasher/index.html` loads the Beta image from `./firmware/Flipper-universal-merged.bin`
  (same origin, no CORS), with fallbacks to raw.githubusercontent and a Local `.bin` file picker.
- WASM on-device compiling ("flash from the phone without GitHub") is **not feasible**:
  no Xtensa GCC WASM port, and the build needs CMake/Ninja/Python subprocesses.

## Fixes already landed (do not regress)

- NimBLE HID: `esp_hid` needs `CONFIG_BT_NIMBLE_HID_SERVICE=y` in both board defaults,
  otherwise `esp_ble_hidd_dev_init` is undefined at link.
- `flipper_zero_rgb_led` must not include the never-generated `RGB_LED_icons.h`.
- CI installs Pillow before the icon generator step.
- NFC exit reboot: `mf_user_dict` was freed in three places (keys list, its `on_exit`,
  and the delete scene). The keys-list scene is now the sole owner, nulls the pointer
  after every free, and frees before re-allocating.
- `nfc_stop()` / `nfc_free()` no longer `furi_check(state == Running)`. They set
  `stop_requested`, abort a waiting listener, and join the worker (join is cheap when the
  thread never started: a fresh `FuriThread` is already `FuriThreadStateStopped`).
- NFC dict attack: per-attempt logs are `FURI_LOG_D` (the busy-wait ROM UART makes INFO
  logs cost ~87 us/char), and a failed native MF auth returns `MfClassicErrorAuth`
  immediately instead of attempting an impossible standard-auth fallback. A failed auth
  invalidates the cached PN532 target.
- `%zu` labels replaced with `%u` in `dict_attack.c` and the MFKey32 nonce lookup screen.

## Current state (as of commit 13a413a8)

- `5cd6f176` NFC fixes -> CI run `47477373736` success on both boards.
- `852645dd` Beta refresh -> live image **3,431,152 B, SHA-256
  `A6614F541BEB47F55186D8CAC130FCC355713D8AE7BC88C60CD02783FA52E6E4`**.
- `13a413a8` adds the `workflow_run` Pages trigger; verified live.
- Local ADV build of the NFC tree: exit 0.

## Deferred / known issues

- BLE auto-advertises "Flipper mob" at boot — unverified whether a user toggle exists.
- 12 px CJK submenu rows may clip on the 240x135 display.
- TEMP diagnostics not stripped: `bt_off_thread` / `BtOff` in `main/app_main.c`,
  loader START/FIND/HIT/THREAD/LAUNCH/RET logs, `components/furi_hal/furi_hal_diag.[ch]`,
  `build_cardputer_adv/diag.bin`, keyboard-bus sweep in
  `targets/m5stack_cardputer_adv/target_input.c` (~line 460).
- Doom / Wolf3D are unsupported by design on this SoC configuration.
- No manual on-device testing is available: verify from firmware-side evidence
  (CI logs, local build, esptool/artifact hashes), never by asking the user to test.
