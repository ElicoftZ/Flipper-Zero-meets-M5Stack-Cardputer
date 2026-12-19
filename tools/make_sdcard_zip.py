#!/usr/bin/env python3
"""Build the deterministic sdcard.zip starter pack.

Content is assembled from the two checked-in sources so a release never needs a
manual copy step:

  sd_card_build/          -> /            (stale files.txt dropped)
  sdcard/asset_packs/     -> /asset_packs (Cardputer Night animations)

Entry timestamps are fixed and ordering is stable, so the same sources produce
the same byte-for-byte zip in CI and locally.
"""

import argparse
import os
import sys
import zipfile

STALE_ROOT_FILES = {"files.txt"} # Manifest and version.txt are still using and referenced by the Flipper Zero firmware, so they are not stale.
IGNORED_NAMES = {".DS_Store", "Thumbs.db"}
FIXED_DATE = (2025, 1, 1, 0, 0, 0)


def collect(root, prefix="", skip_root_files=()):
    entries = []
    root = os.path.abspath(root)
    for current, dirs, names in os.walk(root):
        dirs[:] = sorted(d for d in dirs if d not in (".git", "__pycache__"))
        for name in sorted(names):
            if name in IGNORED_NAMES:
                continue
            path = os.path.join(current, name)
            rel = os.path.relpath(path, root).replace(os.sep, "/")
            if not prefix and rel in skip_root_files:
                continue
            if prefix:
                rel = prefix + "/" + rel
            entries.append((rel, path))
    return entries


def build_zip(repo_root, output):
    sources = [
        (os.path.join(repo_root, "sd_card_build"), "", STALE_ROOT_FILES),
        (os.path.join(repo_root, "sdcard", "asset_packs"), "asset_packs", ()),
    ]
    entries = []
    for root, prefix, skip in sources:
        if not os.path.isdir(root):
            sys.exit("missing source directory: %s" % root)
        entries.extend(collect(root, prefix, skip))

    seen = set()
    for rel, _path in entries:
        if rel in seen:
            sys.exit("duplicate zip path: %s" % rel)
        seen.add(rel)

    with zipfile.ZipFile(output, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for rel, path in entries:
            info = zipfile.ZipInfo(rel, date_time=FIXED_DATE)
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            with open(path, "rb") as handle:
                archive.writestr(info, handle.read())

    print("%s: %d files, %d bytes" % (output, len(entries), os.path.getsize(output)))


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("output", nargs="?", default="sdcard.zip")
    parser.add_argument("--repo-root", default=os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    args = parser.parse_args()
    build_zip(args.repo_root, args.output)


if __name__ == "__main__":
    main()
