# Cardputer-ADV Web Flasher

A browser-based flasher for the **M5Stack Cardputer-ADV** (ESP32-S3). No install —
it uses **Web Serial + esptool-js** to flash directly from a Chromium browser.

Flow: **Connect** → pick the serial port → choose **Current build** or **Stable** →
watch the log + progress bar → *"Flash successful"*.

- **Current build** pulls `firmware/Flipper-universal-merged.bin` from this same
  Pages site. The image is never committed: the deploy workflow downloads the ADV
  build artifact and stages it there, so flashing needs only github.io — not
  raw.githubusercontent.com, the GitHub API, or an account.
- **Local .bin** lets you pick a merged image already on this PC and flash it via
  the same flow — useful when GitHub is unreachable or you built the image
  yourself.
- **Stable** pulls the first `.bin` asset from the repo's **latest GitHub Release**.
  (If you haven't published a release yet, Stable shows a friendly "use Beta" message.)

## Plan a custom image

Open **Plan a custom image** before or after connecting. The catalog is generated
from the Cardputer-ADV app manifests (`fam_config.py` with
`FLIPPER_BOARD=m5stack_cardputer_adv`). It shows three separate groups:

- **Optional apps** — every selectable app in the reviewed profile. Sizes are KiB
  estimates from the reference `build_cardputer_adv` objects; missing measurements
  are labelled **Unknown** instead of being shown as zero.
- **Required components** — services/startup pieces that are always present. Their
  size stays in the baseline and they are not selectable.
- **Unavailable apps** — apps excluded from this board profile (for example
  125 kHz RFID and Wolf3D).

Totals use MiB and update as apps are toggled. The estimate starts at the exact
reference app-only size (`build_cardputer_adv/furi_esp32.bin`, 3,123,904 bytes).
Selecting every optional app reproduces that size. Dependencies inside the catalog
(for example XRemote → Infrared) are auto-selected and locked until the dependent
app is cleared.

The flash layouts come from the checked-in CSVs:

- `partitions_singleapp_large.csv` — factory app at `0x10000`, size `0x600000`.
- `partitions_dualboot_8mb.csv` — Flipper at `0x20000`/`0x330000`, second app at
  `0x350000`/`0x460000`.

The dual-boot view checks the selected Flipper estimate against the 3,264 KiB
primary slot. **Use verified Bruce 1.17 app-only size** fills the secondary slot
from `firmware_cardputer/Bruce-1.17-Cardputer-app.bin` (4,498,720 bytes): it fits
the 4,480 KiB slot with 86.7 KiB free, but this is a size check only — boot is not
verified. You can also choose any app-only `.bin`; the planner reports the file
name, whether it fits, and exactly how much it exceeds the slot when it does not.

**Check M5 Launcher dual-boot storage** adds a capacity view: M5 Launcher 3.0.0
(1,431,680 bytes, full image at `0x0`) + the selected firmware estimate + a second
firmware image (Bruce 1.17 app-only by default) against 8 MiB. This is separate
from the dual-boot partition layout; M5 Launcher replaces the partition table and
needs its own install layout. The checked-in `Launcher-3.0.0-Cardputer.bin` is a
full image, so it is not treated as an app-only slot image.

Use **Check a finished build** to validate an ESP32-S3 app image's header,
checksum and embedded digest when present, then compare its exact file size with
the chosen slot. A size/header check cannot establish that a particular device has
the matching partition table or that the app boots.

**Download build plan** exports the selection and slot sizes as JSON. The planner
runs locally in the browser and does not upload images or start a build.

## Build and download

The planner can submit the allowlisted selection to a build service. The browser
shows **queued**, **building**, **failed** or **ready**, then validates the returned
image before showing a **Download .bin** button:

- the service response must match the requested board, layout, sorted app IDs,
  pinned source revision and canonical `planHash`;
- the downloaded byte count must equal the service size and its SHA-256;
- app-only images are checked as ESP32-S3 app images and against the selected slot;
- merged images are checked for an 8 MiB flash fit, a matching partition table and
  a valid embedded app;
- app-only and merged downloads are labelled separately with their flash offsets.

Credentials stay on the server. The reference Worker and the full contract are in
[`build-service/`](build-service/README.md). This checkout has **no build service
configured**: `build-config.json` has an empty `buildServiceUrl` and
`sourceRevision`, so the UI shows a setup warning and never simulates a successful
build. To enable it, deploy the Worker, then set both values in
`webflasher/build-config.json` to the Worker URL and the exact pinned commit SHA.

GitHub Pages only serves the static UI. The build service is a separate Worker
(or equivalent runner) because Pages cannot run ESP-IDF builds or hold secrets.

## Custom builds on GitHub Actions

When the Worker isn't configured, the planner still produces a ready-to-run
GitHub Actions command for your current selection (the **Copy GitHub Actions
command** button on the build card).

- **Web UI:** repo → **Actions** → *Build Cardputer-ADV firmware* → **Run
  workflow** → set `apps` (comma-separated optional app IDs, empty = full
  profile) and optional `label`.
- **CLI:** `gh workflow run build.yml -f apps="subghz,nfc" -f label=my-build`
  (run it from the repo with `gh auth login`; dispatch requires write access).
- The workflow exports the selection as `FLIPPER_APPS`; `fam_config.py` keeps
  every required service, adds dependency apps (XRemote → Infrared, …) and
  rejects unknown or board-unavailable IDs before compiling.
- The artifact contains the flat staging files plus
  `<board>-merged.bin`, the full 8 MiB image at `0x0` for browser or
  `esptool` flashing.

The page is static, so it cannot start a private workflow itself. On a private
repo, the raw Beta URL and Pages site are not anonymously readable: dispatch the
workflow yourself, download the artifact while signed in, or attach the merged
image to a public Release.

## Requirements
- **Chrome or Edge on desktop** (Web Serial isn't in Firefox/Safari or mobile).
- Must be served over **HTTPS** (GitHub Pages is HTTPS) or `http://localhost`.

## Host it on GitHub Pages
This repo is ~500 MB, so the default "Deploy from a branch" mode fails at the deploy
step. Use the included Actions workflow (`.github/workflows/deploy-pages.yml`), which
publishes **only this folder**:

1. Repo → **Settings → Pages** → **Source: `GitHub Actions`** (NOT "Deploy from a branch").
2. Push to `Main` (or run the *Deploy web flasher to Pages* workflow manually from the
   Actions tab). It deploys in ~30 s.
3. Open the Pages URL (the flasher is at the site **root**):
   `https://<user>.github.io/Flipper-Zero-meets-M5Stack-Cardputer/`

## If you rename the default branch
The Beta/Stable URLs in `index.html` reference the `Main` branch and this repo. If
you rename the branch or move the repo, update the `REPO` / `BRANCH` constants at the
top of the `<script>` in `index.html`.

## Notes
- The Beta image is the full merged binary (bootloader + partition table + app),
  flashed at offset `0x0`.
- The Stable image is the latest release's first `.bin` asset, also flashed at `0x0`.
- A dual-boot build is app-only. Do not flash it at `0x0`; use the offset shown in
  the validated download card.
- Trouble connecting? Hold **G0/BOOT**, tap reset, release, then Connect.
