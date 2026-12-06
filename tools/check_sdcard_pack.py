#!/usr/bin/env python3
"""Validate the SD card starter pack before it is zipped.

The firmware reads the pack straight off the card, so a typo or a missing frame
is invisible until the animation fails on-device. This checks the two structures
that have silently broken before:

  sd_card_build/dolphin/<name>/meta.txt   idle animations
  sdcard/asset_packs/<pack>/Anims/        user-selectable asset packs

Rules enforced:
  * every animation directory has meta.txt with Width/Height and a frame count
  * frame_N.bm (or the PNG fallback frame_N.png) exists for every declared frame
  * .bm is at most 1 + ceil(width/8) * height bytes
  * .png dimensions match the declared Width/Height (IHDR read, no Pillow)
  * manifest.txt only names directories that exist

Exit code 1 on any error so CI stops before publishing a broken pack.
"""

import os
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DOLPHIN_DIR = os.path.join(ROOT, "sd_card_build", "dolphin")
PACKS_DIR = os.path.join(ROOT, "sdcard", "asset_packs")

REQUIRED_DIRS = [
    "apps",
    "apps_data",
    "badusb",
    "ble",
    "dolphin",
    "infrared",
    "lfrfid",
    "macro",
    "nfc",
    "subghz",
    "u2f",
    "wifi",
]

errors = []
warnings = []


def read_meta(path):
    meta = {}
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        for line in handle:
            if ":" not in line:
                continue
            key, value = line.split(":", 1)
            meta[key.strip().lower()] = value.strip()
    return meta


def png_size(path):
    """Return (width, height) from the IHDR chunk."""
    with open(path, "rb") as handle:
        header = handle.read(24)
    if len(header) < 24 or header[:8] != b"\x89PNG\r\n\x1a\n":
        return None
    width, height = struct.unpack(">II", header[16:24])
    return width, height


def check_animation(directory, label):
    meta_path = os.path.join(directory, "meta.txt")
    if not os.path.isfile(meta_path):
        errors.append("%s: missing meta.txt" % label)
        return 0

    meta = read_meta(meta_path)
    try:
        width = int(meta.get("width", "0"))
        height = int(meta.get("height", "0"))
    except ValueError:
        errors.append("%s: Width/Height are not integers" % label)
        return 0

    if width <= 0 or height <= 0:
        errors.append("%s: Width/Height missing in meta.txt" % label)
        return 0

    try:
        passive = int(meta.get("passive frames", "0"))
        active = int(meta.get("active frames", "0"))
    except ValueError:
        errors.append("%s: passive/active frame count is not an integer" % label)
        return 0

    order_raw = meta.get("frames order", "")
    try:
        order = [int(item) for item in order_raw.split()]
    except ValueError:
        errors.append("%s: Frames order has a non-integer entry" % label)
        return 0

    if not order:
        errors.append("%s: Frames order is empty" % label)
        return 0

    # Frames order indexes the frame files; it may repeat an index, and
    # passive + active is the length of the order, not the file count.
    if passive + active != len(order):
        errors.append(
            "%s: %u passive + %u active != %u order entries"
            % (label, passive, active, len(order))
        )

    required = sorted(set(order))
    if required[0] < 0:
        errors.append("%s: negative frame index" % label)
        return 0

    max_bm = 1 + ((width + 7) // 8) * height
    found = 0
    for index in required:
        bm = os.path.join(directory, "frame_%d.bm" % index)
        png = os.path.join(directory, "frame_%d.png" % index)
        if os.path.isfile(bm):
            size = os.path.getsize(bm)
            if size < 1 or size > max_bm:
                errors.append(
                    "%s/frame_%d.bm: %u bytes, max %u for %ux%u"
                    % (label, index, size, max_bm, width, height)
                )
            else:
                found += 1
        elif os.path.isfile(png):
            dims = png_size(png)
            if dims is None:
                errors.append("%s/frame_%d.png: not a PNG" % (label, index))
            elif dims != (width, height):
                errors.append(
                    "%s/frame_%d.png: %ux%u, meta says %ux%u"
                    % (label, index, dims[0], dims[1], width, height)
                )
            else:
                found += 1
        else:
            errors.append("%s/frame_%d: no .bm or .png" % (label, index))

    return found


def check_tree(root, label_prefix):
    total_animations = 0
    total_frames = 0
    if not os.path.isdir(root):
        errors.append("%s: directory missing" % label_prefix)
        return 0, 0

    for name in sorted(os.listdir(root)):
        directory = os.path.join(root, name)
        if not os.path.isdir(directory):
            continue
        total_animations += 1
        total_frames += check_animation(directory, "%s/%s" % (label_prefix, name))

    return total_animations, total_frames


def check_manifest(pack_dir):
    manifest = os.path.join(pack_dir, "Anims", "manifest.txt")
    if not os.path.isfile(manifest):
        errors.append("%s: Anims/manifest.txt missing" % os.path.basename(pack_dir))
        return

    names = []
    in_header = True
    with open(manifest, "r", encoding="utf-8", errors="replace") as handle:
        for line in handle:
            if ":" not in line:
                continue
            key, value = line.split(":", 1)
            key = key.strip().lower()
            if key == "name":
                names.append(value.strip())

    if not names:
        errors.append("%s: manifest lists no animations" % os.path.basename(pack_dir))
        return

    anims_dir = os.path.join(pack_dir, "Anims")
    on_disk = {
        entry for entry in os.listdir(anims_dir) if os.path.isdir(os.path.join(anims_dir, entry))
    }
    for name in names:
        if name not in on_disk:
            errors.append("%s: manifest names missing folder '%s'" % (os.path.basename(pack_dir), name))
    for name in sorted(on_disk - set(names)):
        warnings.append(
            "%s: folder '%s' is not listed in manifest.txt (unreachable)"
            % (os.path.basename(pack_dir), name)
        )


def main():
    for name in REQUIRED_DIRS:
        path = os.path.join(ROOT, "sd_card_build", name)
        if not os.path.isdir(path):
            errors.append("sd_card_build/%s: required directory missing" % name)

    anims, frames = check_tree(DOLPHIN_DIR, "dolphin")

    packs = 0
    if os.path.isdir(PACKS_DIR):
        for pack in sorted(os.listdir(PACKS_DIR)):
            pack_dir = os.path.join(PACKS_DIR, pack)
            if not os.path.isdir(pack_dir):
                continue
            packs += 1
            check_manifest(pack_dir)
            pack_anims, pack_frames = check_tree(
                os.path.join(pack_dir, "Anims"), "asset_packs/%s/Anims" % pack
            )
            anims += pack_anims
            frames += pack_frames
    else:
        warnings.append("sdcard/asset_packs missing: the zip will ship without asset packs")

    for message in warnings:
        print("warning: %s" % message)
    for message in errors:
        print("error: %s" % message)

    print(
        "checked %u animations (%u frames) across %u asset packs"
        % (anims, frames, packs)
    )
    if errors:
        print("%u error(s)" % len(errors))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
