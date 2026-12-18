"""Repair the app image header for production ESP32-C5 silicon (rev v1.0).

ESP-IDF v5.4.1 only ships C5 preview support, so it stamps
max_chip_rev_full = 0.99 into the app image header. A production C5 (rev
v1.0) then refuses to boot it:

    E boot_comm: Image requires chip rev <= v0.99, but chip is v1.0

This raises the ceiling to v1.0 and recomputes the SHA256 the bootloader
appends and verifies. Run it on a freshly built c5_jammer.bin, before
merge_bin.

Usage:  python patch_chip_rev.py build/c5_jammer.bin [rev_hex]
        (rev_hex defaults to 100 = v1.0)
"""

import hashlib
import sys

HDR_MAX_REV_OFF = 0x11  # esp_image_header_t.max_chip_rev_full, 2 bytes LE
HASH_LEN = 32


def patch(path: str, target_rev: int) -> None:
    data = bytearray(open(path, "rb").read())

    if data[0] != 0xE9:
        raise SystemExit(f"{path}: not an ESP image (magic 0x{data[0]:02x})")
    if data[0x17] != 1:
        raise SystemExit(f"{path}: image has no appended SHA256, refusing")

    current = int.from_bytes(data[HDR_MAX_REV_OFF : HDR_MAX_REV_OFF + 2], "little")
    print(f"max_chip_rev_full: v{current >> 8}.{current & 0xFF:02d} -> "
          f"v{target_rev >> 8}.{target_rev & 0xFF:02d}")

    data[HDR_MAX_REV_OFF : HDR_MAX_REV_OFF + 2] = target_rev.to_bytes(2, "little")

    # Appended SHA256 covers every byte before the digest itself.
    digest = hashlib.sha256(data[:-HASH_LEN]).digest()
    data[-HASH_LEN:] = digest

    open(path, "wb").write(data)
    print(f"{path}: header patched, SHA256 {digest.hex()[:16]}... re-appended")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    rev = int(sys.argv[2], 16) if len(sys.argv) > 2 else 0x0100
    patch(sys.argv[1], rev)
