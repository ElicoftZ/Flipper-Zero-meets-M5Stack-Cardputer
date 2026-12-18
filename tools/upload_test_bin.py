#!/usr/bin/env python3
"""Upload the merged test image to the private Flipper-Test repo.

Only run this when Olivia says "upload to Flipper-Test". The script therefore
needs --yes, and it refuses if the target repo is not private, so a bench image
can never land in a public repo by accident.

    python tools/upload_test_bin.py            # dry run: prints, uploads nothing
    python tools/upload_test_bin.py --yes      # uploads

The image becomes a *release asset* on a `test-YYYYMMDD-HHMM` tag, with its size
and sha256 in the release body, so whoever flashes it can verify the download.
"""

import argparse
import datetime
import hashlib
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_BIN = REPO_ROOT / "Flipper-cardputer_adv-merged.bin"
DEFAULT_REPO = "ElicoftZ/Flipper-Test"
DEFAULT_NOTES = REPO_ROOT / "docs" / "RELEASE_NOTES.md"


def gh(*args: str) -> str:
    proc = subprocess.run(
        ["gh", *args], cwd=REPO_ROOT, text=True, capture_output=True
    )
    if proc.returncode != 0:
        detail = proc.stderr.strip() or proc.stdout.strip()
        sys.exit(f"gh {' '.join(args)} failed: {detail}")
    return proc.stdout


def sha256_of(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def read_issue_list(notes: Path) -> list[str]:
    """The '### Known issues' bullets of the *first* version section, if any."""
    if not notes.exists():
        return []
    lines = notes.read_text(encoding="utf-8").splitlines()
    bullets: list[str] = []
    in_section = False
    for line in lines:
        if line.startswith("## "):
            if in_section:
                break
            continue
        if line.lower().startswith("### known"):
            in_section = True
            continue
        if in_section and line.lower().startswith("### "):
            break
        if in_section and line.strip().startswith(("-", "*")):
            bullets.append(line.strip().lstrip("-* "))
    return bullets


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", type=Path, default=DEFAULT_BIN)
    parser.add_argument("--repo", default=DEFAULT_REPO)
    parser.add_argument("--tag", default=None, help="default: test-YYYYMMDD-HHMM")
    parser.add_argument("--notes", type=Path, default=DEFAULT_NOTES)
    parser.add_argument(
        "--yes",
        action="store_true",
        help="required to upload; without it this is a dry run",
    )
    args = parser.parse_args()

    image = args.bin if args.bin.is_absolute() else REPO_ROOT / args.bin
    if not image.is_file():
        sys.exit(f"no image at {image}: build one first")
    size = image.stat().st_size
    if size == 0:
        sys.exit(f"{image} is empty")

    visibility = gh("repo", "view", args.repo, "--json", "isPrivate", "-q", ".isPrivate").strip()
    if visibility != "true":
        sys.exit(f"{args.repo} is not private (isPrivate={visibility!r}): refusing to upload")

    digest = sha256_of(image)
    tag = args.tag or datetime.datetime.now().strftime("test-%Y%m%d-%H%M")
    title = f"Test build {tag}"
    body = [
        f"Bench image `{image.name}`",
        f"{size} bytes",
        f"sha256 `{digest}`",
        "",
        "Not a release: flashed from the bench, only when requested.",
    ]
    known = read_issue_list(args.notes)
    if known:
        body.append("")
        body.append("**Known issues**")
        body.extend(f"- {item}" for item in known)

    print(f"repo   : {args.repo} (private)")
    print(f"image  : {image} ({size} bytes)")
    print(f"sha256 : {digest}")
    print(f"tag    : {tag}")

    if not args.yes:
        print("[dry run] no --yes, so nothing is uploaded. add --yes when Olivia says so.")
        return

    existing = subprocess.run(
        ["gh", "release", "view", tag, "--repo", args.repo],
        cwd=REPO_ROOT,
        capture_output=True,
        text=True,
    )
    if existing.returncode == 0:
        gh("release", "upload", tag, str(image), "--repo", args.repo, "--clobber")
    else:
        gh(
            "release",
            "create",
            tag,
            str(image),
            "--repo",
            args.repo,
            "--title",
            title,
            "--notes",
            "\n".join(body),
        )

    shown = gh("release", "view", tag, "--repo", args.repo, "--json", "assets", "-q", ".assets[].name")
    assets = [line for line in shown.splitlines() if line.strip()]
    if image.name not in assets:
        sys.exit(f"upload finished but {image.name} is not among the assets: {assets}")
    print(f"uploaded {image.name} to {args.repo} release {tag}")


if __name__ == "__main__":
    main()
