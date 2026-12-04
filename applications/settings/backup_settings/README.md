# Backup Settings

Adapted on 2026-11-14 from
[ElicoftZ/Momuntum_Flipper_For_T_Embed](https://github.com/ElicoftZ/Momuntum_Flipper_For_T_Embed/tree/main/applications/settings/backup_settings),
revision `cddaca59bce98af5b66686726e86dc1409c5e7c9`.

The upstream repository is distributed under GPL version 3; see `LICENSE`.
This port keeps the upstream attribution and licence.

## What is backed up

- All blobs in the NVS namespace `saved_struct` (most settings are stored here,
  not as files). Each blob becomes `SD:/backup/nvs/<key>.bin`.
- `.momentum_settings.txt`, `.mainmenu_apps.txt` and `.nrf24jam.cfg` from the
  internal filesystem, copied to `SD:/backup/`.

NVS blobs are limited to 4096 bytes. A larger blob is reported as skipped and
the backup is marked incomplete; it is never silently ignored. Real files are
streamed with a 256-byte buffer, so their size does not consume proportional
RAM.

## Restore rules

- A missing NVS key is restored from the backup.
- An existing opaque setting is preserved; no field-level overwrite is
  attempted without a conflict rule.
- Dolphin XP and daily counters are merged monotonically, never rolled
  backwards. Dolphin mood/preferences stay local.
- Existing real files are preserved; the backup only fills missing files.
- A restore never deletes backup files.

SD writes use `temp file -> read-back verification -> rename`, keeping the
previous file as `.old` until the replacement is in place. A failed backup run
therefore does not destroy an older valid backup. Restore validates all NVS
backup entry names and sizes before writing anything; read/write/commit errors
are reported and mark the run failed.

After a restore that changes Dolphin state, the running Dolphin service reloads
the merged NVS blob so postponing the reboot cannot let stale in-memory XP
overwrite it. Other services read their settings at start-up, so the result
screen offers a reboot.

## Controls

Up/Down selects, Enter (OK) confirms, Esc (Back) exits. On the result screen,
Enter reboots when a restore needs it; Back returns to the menu.
