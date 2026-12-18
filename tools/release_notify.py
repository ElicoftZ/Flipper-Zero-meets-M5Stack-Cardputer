#!/usr/bin/env python3
"""Post a release to the Discord webhook.

Run this *after* the tag is pushed, so the link in the message resolves:

    python tools/release_notify.py --version 2.1.0 \
        --repo ElicoftZ/Flipper-Zero-meets-M5Stack-Cardputer

The webhook URL comes from DISCORD_WEBHOOK_URL (env) or --webhook. The message
carries the release link plus the three sections that matter: new features, what
was fixed, and what is still broken. Long lists are split across two embeds so
they stay inside Discord's per-embed and per-message caps.

Notes are read from docs/RELEASE_NOTES.md, which must start with the version:

    ## 2.1.0
    ### New features
    - ...
    ### Fixed
    - ...
    ### Known issues
    - ...
"""

import argparse
import json
import os
import re
import sys
import urllib.request
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_NOTES = REPO_ROOT / "docs" / "RELEASE_NOTES.md"
# Local, gitignored: one line, just the webhook URL, no quotes or trailing text.
# A visible filename on purpose - the dot-prefixed version was invisible in the
# editor, which is why Olivia could not find it.
WEBHOOK_FILE = REPO_ROOT / "tools" / "webhook.txt"
DISCORD_EMBED_LIMIT = 4000  # keep well under the 4096 embed description cap
DISCORD_TOTAL_LIMIT = 5800  # keep under the 6000 combined-embed cap


def read_webhook(cli_value: str | None) -> str | None:
    """CLI flag, then env var, then tools/webhook.txt — in that order."""
    for candidate in (
        cli_value,
        os.environ.get("DISCORD_WEBHOOK_URL"),
        WEBHOOK_FILE.read_text(encoding="utf-8").strip()
        if WEBHOOK_FILE.exists()
        else None,
    ):
        if not candidate:
            continue
        value = candidate.strip()
        if not value:
            continue
        # The file ships with a placeholder; posting it produced a raw
        # "unknown url type" traceback instead of telling Olivia what to do.
        if not value.startswith("https://"):
            sys.exit(
                f"{WEBHOOK_FILE} does not hold a webhook URL yet (found: {value!r}).\n"
                "Replace that whole line with your Discord webhook URL, e.g.\n"
                "  https://discord.com/api/webhooks/<id>/<token>"
            )
        return value
    return None


def parse_notes(path: Path, version: str) -> tuple[str, list[str], list[str], list[str]]:
    """Return (title, features, fixed, known) for this version, or fail closed."""
    if not path.exists():
        sys.exit(f"missing {path}: write the release notes before notifying")
    text = path.read_text(encoding="utf-8")

    block = None
    for match in re.finditer(r"^##\s+(\S+)\s*$", text, re.MULTILINE):
        if match.group(1) == version:
            start = match.end()
            nxt = re.search(r"^##\s", text[start:], re.MULTILINE)
            block = text[start : start + nxt.start()] if nxt else text[start:]
            break
    if block is None:
        sys.exit(f"no '## {version}' section in {path}")

    features: list[str] = []
    fixed: list[str] = []
    known: list[str] = []
    current = None
    for line in block.splitlines():
        heading = re.match(r"^###\s+(.+)$", line)
        if heading:
            name = heading.group(1).strip().lower()
            if name.startswith("new feature") or name.startswith("feature"):
                current = features
            elif name.startswith("fixed"):
                current = fixed
            elif "known" in name or "bug" in name:
                current = known
            else:
                current = None
            continue
        item = re.match(r"^\s*[-*]\s+(.+)$", line)
        if item and current is not None:
            current.append(item.group(1).strip())

    if not features and not fixed and not known:
        sys.exit(
            f"'## {version}' has no bullets under "
            "### New features / ### Fixed / ### Known issues"
        )
    return version, features, fixed, known


def bullet(lines: list[str]) -> str:
    if not lines:
        return "_nothing recorded_"
    return "\n".join(f"- {line}" for line in lines)


def build_payload(
    version: str, repo: str, features: list[str], fixed: list[str], known: list[str]
) -> dict:
    url = f"https://github.com/{repo}/releases/tag/v{version}"
    first = f"**Release v{version}**\n{url}"
    if features:
        first += f"\n\n**New features**\n{bullet(features)}"

    second_parts: list[str] = []
    if fixed:
        second_parts.append(f"**Fixed**\n{bullet(fixed)}")
    if known:
        second_parts.append(f"**Known issues**\n{bullet(known)}")
    second = "\n\n".join(second_parts)

    descriptions = [first] + ([second] if second else [])
    for description in descriptions:
        if len(description) > DISCORD_EMBED_LIMIT:
            sys.exit(
                f"a release-notes embed is {len(description)} chars, over the "
                f"{DISCORD_EMBED_LIMIT} per-embed cap: shorten docs/RELEASE_NOTES.md"
            )
    title = f"Flipper on Cardputer v{version}"
    total = len(title) + sum(len(description) for description in descriptions)
    if total > DISCORD_TOTAL_LIMIT:
        sys.exit(
            f"release notes total {total} chars, over the {DISCORD_TOTAL_LIMIT} "
            "combined-embed cap: shorten docs/RELEASE_NOTES.md"
        )

    embeds = [
        {
            "title": title,
            "url": url,
            "description": first,
            "color": 0xFDA0,  # Flipper orange
        }
    ]
    if second:
        embeds.append({"description": second, "color": 0xFDA0})  # Flipper orange
    return {"embeds": embeds}


def post(webhook: str, payload: dict) -> None:
    request = urllib.request.Request(
        webhook,
        data=json.dumps(payload).encode("utf-8"),
        headers={"Content-Type": "application/json", "User-Agent": "flipper-release"},
        method="POST",
    )
    try:
        with urllib.request.urlopen(request, timeout=15) as response:
            if response.status not in (200, 204):
                sys.exit(f"discord returned {response.status}")
    except urllib.error.HTTPError as error:
        body = error.read().decode("utf-8", "replace")[:200]
        sys.exit(f"discord rejected the webhook: {error.code} {body}")
    except urllib.error.URLError as error:
        sys.exit(f"cannot reach discord: {error.reason}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", required=True, help="e.g. 2.1.0 (tag becomes v2.1.0)")
    parser.add_argument("--repo", required=True, help="owner/name on GitHub")
    parser.add_argument("--notes", default=str(DEFAULT_NOTES), type=Path)
    parser.add_argument("--webhook", default=None, help="overrides tools/.webhook and the env var")
    parser.add_argument("--dry-run", action="store_true", help="print, do not post")
    # Never publish on Olivia's behalf. A webhook URL sitting in tools/webhook.txt
    # is not permission; only an explicit --yes in this invocation is.
    parser.add_argument(
        "--yes",
        action="store_true",
        help="required to actually post; without it this is a dry run",
    )
    args = parser.parse_args()

    if not args.yes:
        print("[dry run] no --yes, so nothing is posted. add --yes when you mean it.")
        args.dry_run = True

    webhook = None if args.dry_run else read_webhook(args.webhook)
    if not webhook and not args.dry_run:
        sys.exit(
            f"no webhook: put the URL on one line in {WEBHOOK_FILE} "
            "(gitignored), or set DISCORD_WEBHOOK_URL, or pass --webhook"
        )

    version, features, fixed, known = parse_notes(args.notes, args.version)
    payload = build_payload(version, args.repo, features, fixed, known)

    if args.dry_run:
        print(json.dumps(payload, indent=2))
        return

    post(webhook, payload)
    print(
        f"posted v{version}: {len(features)} features, "
        f"{len(fixed)} fixed, {len(known)} known issues"
    )


if __name__ == "__main__":
    main()
