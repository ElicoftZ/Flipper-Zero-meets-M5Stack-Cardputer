# Releasing

There is no web flasher and no CI workflow any more. Releases are made from the
bench: build locally, tag, push, then publish a GitHub release with the five
assets below. Discord and Flipper-Test are opt-in only.

## 1. Bump the version

`components/toolbox/version.c` carries the firmware version; `README.md` carries
the current release link and asset names. Bump both together, then:

```powershell
git add <real source changes>
git commit -m "release: v2.0-beta.4"
```

## 2. Write the notes before the tag

`docs/RELEASE_NOTES.md` must contain the section the Discord script reads. Start it
with the version, exactly as it will be tagged:

```markdown
## 2.0-beta.4

### New features
- ...

### Fixed
- NFC: a refused MIFARE key no longer stops the crack while the tag is on the coil.
- Sub-GHz: `Pwr` now changes the PA level and the reach estimate with it.
- Languages: English / 中文 / Русский / Deutsch, with real umlaut glyphs.

### Known issues
- NFC crack on a PN532 still costs one HLTA per refused key (35 ms each).
```

Every bullet becomes a line in the Discord message. Nothing else in the file is read.
The same file is the GitHub release body; strip the top `# Release notes` and
`## <version>` headings when publishing so the release starts with the summary.

## 3. Build and package the five assets

Build the application for the target board (see the README for the ESP-IDF setup):

```powershell
idf.py -B build_release -DFLIPPER_BOARD=m5stack_cardputer_adv -DGUI_STATUS_STRIP=ON ^
  "-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.m5stack_cardputer_adv" build
```

The release publishes five assets:

| Asset | Flash offset / use |
|---|---|
| `Flipper-cardputer_adv-bootloader.bin` | `0x0` |
| `Flipper-cardputer_adv-partition-table.bin` | `0x8000` |
| `Flipper-cardputer_adv-app.bin` | `0x10000` |
| `Flipper-cardputer_adv-merged.bin` | single image at `0x0` |
| `Flipper-cardputer_adv-sdcard.zip` | extract to the SD card root |

Build the merged image with the build's flash settings:

Build the updater app for the 500 KB `updater` (ota_0) slot and merge it into
the single image at `0x630000`:

```powershell
idf.py -B build_updater -C updater set-target esp32s3
idf.py -B build_updater -C updater build
python -m esptool --chip esp32s3 merge_bin ^
  -o Flipper-cardputer_adv-merged.bin ^
  --flash_mode dio --flash_freq 80m --flash_size 8MB ^
  0x0 build_release/bootloader/bootloader.bin ^
  0x8000 build_release/partition_table/partition-table.bin ^
  0x10000 build_release/furi_esp32.bin ^
  0x630000 build_updater/firmware_updater.bin
python tools/make_sdcard_zip.py Flipper-cardputer_adv-sdcard.zip
```

## 4. Tag, push, and publish the GitHub release

```powershell
git tag -a v2.0-beta.4 -m "v2.0-beta.4"
git push origin Main
git push origin v2.0-beta.4
gh release create v2.0-beta.4 --title "V2.0 Beta 4" --notes-file <body.md> ^
  Flipper-cardputer_adv-bootloader.bin ^
  Flipper-cardputer_adv-partition-table.bin ^
  Flipper-cardputer_adv-app.bin ^
  Flipper-cardputer_adv-merged.bin ^
  Flipper-cardputer_adv-sdcard.zip
```

Push the tag **before** creating the release so the tag and asset links resolve.

## 5. Optional: post to Discord

Only run this when the user explicitly asks for a Discord post. Set the webhook once
per shell (it is not committed, ever); put the URL in `tools/webhook.txt` (one line,
gitignored) or `DISCORD_WEBHOOK_URL`.

```powershell
python tools/release_notify.py --version 2.0-beta.4 --repo ElicoftZ/Flipper-Zero-meets-M5Stack-Cardputer
```

Dry run first if the wording matters — it prints the embed and posts nothing:

```powershell
python tools/release_notify.py --version 2.0-beta.4 --repo ElicoftZ/Flipper-Zero-meets-M5Stack-Cardputer --dry-run
```

### What the message contains

- **The title** `Flipper on Cardputer v2.0-beta.4`, linked to the release page
  `https://github.com/<repo>/releases/tag/v2.0-beta.4`.
- **Fixed** — every bullet under `### Fixed`.
- **Known issues** — every bullet under `### Known issues`.
- Flipper orange (`0xFDA0`) as the embed colour.

### Fail-closed behaviour

- No `## <version>` section → the script exits and posts nothing.
- No bullets under either heading → exits, posts nothing.
- Description over the Discord cap (4000 chars) → exits and tells you to shorten
  the notes, rather than truncating them silently.
- Webhook rejected or unreachable → exits with Discord's code and the first 200
  characters of its response.
- `DISCORD_WEBHOOK_URL` missing → exits unless `--dry-run`.

## Test builds → `Flipper-Test` (private, on request only)

`Flipper-Test` is a private repo for bench images that are **not** releases. Nothing
is uploaded there unless the user explicitly says "upload to Flipper-Test" — the tool
refuses without `--yes`, and it refuses a target repo that is not private, so a test
image cannot land in a public repo by accident.

```powershell
# dry run: prints the tag, size and sha256, uploads nothing
python tools/upload_test_bin.py

# the actual upload, only on request
python tools/upload_test_bin.py --yes
```

The image becomes a release asset on a `test-YYYYMMDD-HHMM` tag in
`ElicoftZ/Flipper-Test`, with the size and sha256 in the body so the download can
be verified. Re-uploading to an existing tag replaces the asset (`--clobber`), which
is how a rebuilt image is refreshed instead of piling up tags.

## If CI is ever wanted again

The workflow was removed with the web flasher; a backup sits at
`%TEMP%\opencode\workflow-backup\build.yml`. It built both Cardputer variants and
uploaded the merged images as artifacts — that was the thing feeding the web flasher,
which is why it went with it. Restoring it is `git checkout` of that file, or a fresh
workflow that only builds and never publishes pages.
