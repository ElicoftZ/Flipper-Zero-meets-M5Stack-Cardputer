#!/usr/bin/env python3
"""
Decode the firmware diagnostic ring dumped from flash.

components/furi_hal/furi_hal_diag.c appends 64-byte NUL-terminated text records
to the last flash page (0x7FF000 on the Cardputer ADV, 4 KiB). The page survives
reboots and wraps when full, so a dump is a whole history, not a fresh log.

Usage:
    python tools/diag_decode.py diag.bin
    python tools/diag_decode.py diag.bin diag2.bin diag3.bin
    python tools/diag_decode.py diag.bin --grep NFC
    python tools/diag_decode.py diag.bin --boots

Dumping the page over the ROM port (esptool, no firmware build needed):
    esptool.py --chip esp32s3 --port COM5 read_flash 0x7FF000 0x1000 diag.bin
    esptool.py --chip esp32s3 --port COM5 read_flash 0x7FE000 0x1000 diag_ctrl.bin

`--boots` groups the records per boot by the "BOOT up rst=" marker. Records
before the first marker are the tail of a ring that wrapped inside an earlier
boot, so they are printed under "(carry-over)".
"""

import argparse
import sys

RECORD_SIZE = 64
PAGE_SIZE = 4096


def read_records(path):
    with open(path, "rb") as f:
        data = f.read(PAGE_SIZE)
    records = []
    for off in range(0, len(data) - RECORD_SIZE + 1, RECORD_SIZE):
        raw = data[off:off + RECORD_SIZE]
        # A page that has never been written reads as 0xFF; a partially written
        # slot ends at the first NUL. Anything non-printable is junk from a torn
        # write, so keep it visible but quoted.
        if raw[0] == 0xFF or raw[0] == 0x00:
            break
        text = raw.split(b"\x00", 1)[0]
        editable = text.decode("ascii", errors="backslashreplace")
        records.append((off // RECORD_SIZE, editable))
    return records


def print_boots(records):
    boot = None
    carry = []
    for index, text in records:
        if text.startswith("BOOT up rst="):
            if boot is not None:
                print_session(boot)
            boot = (text, [])
        elif boot is None:
            carry.append((index, text))
        else:
            boot[1].append((index, text))
    if carry:
        print_session(("(carry-over: ring wrapped before this marker)", []), carry)
    if boot is not None:
        print_session(boot)


def print_session(boot, records=None):
    marker, body = boot
    if records is not None:
        body = records
    print(f"== {marker}")
    for index, text in body:
        print(f"  {index:3d}  {text}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("dump", nargs="+", help="raw 4 KiB dump of the diag page")
    parser.add_argument("--grep", metavar="PREFIX", help="only records containing this substring")
    parser.add_argument("--boots", action="store_true", help="group the records per boot")
    args = parser.parse_args()

    for path in args.dump:
        records = read_records(path)
        if args.grep:
            needle = args.grep
            records = [(i, t) for i, t in records if needle in t]
        print(f"## {path}: {len(records)} records")
        if args.boots:
            print_boots(records)
        else:
            for index, text in records:
                print(f"{index:3d}  {text}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
