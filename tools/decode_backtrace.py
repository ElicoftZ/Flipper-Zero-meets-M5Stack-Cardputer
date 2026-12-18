#!/usr/bin/env python3
"""
Symbolise the backtrace that components/crashlog saved from a panic.

A panic used to leave nothing behind on the Cardputer-ADV: the USB-Serial-JTAG
console is gone by the time the chip reboots. components/crashlog now writes a
136-byte record (reason, exception cause, app/thread, up to 8 PCs) into the
`crashlog` partition at 0x620000, mirrors it to /ext/crashlog.txt on the SD card
and shows it on the next boot.

This tool turns those PCs into `function + file:line` with the ELF that was
running, using xtensa-esp32s3-elf-addr2line.

Usage, from the repository root:

    # 1. The SD card copy (no flashing, no esptool): pull /ext/crashlog.txt off
    #    the card and decode it.
    python tools/decode_backtrace.py crashlog.txt

    # 2. The partition itself, straight off the device over the ROM port.
    esptool.py --chip esp32s3 --port COM5 read_flash 0x620000 0x1000 crashlog.bin
    python tools/decode_backtrace.py --dump crashlog.bin

    # 3. A hand-copied PC list (e.g. from the boot screen or a log line).
    python tools/decode_backtrace.py 0x4213eba0 0x42234e44

    # 4. A different ELF (another build directory).
    python tools/decode_backtrace.py crashlog.txt --elf build_cardputer_adv/furi_esp32.elf

The record format is documented in components/crashlog/crashlog.h; the binary
layout below must stay in sync with CrashLogRecord.
"""

import argparse
import glob
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys

RECORD_MAGIC = 0x48535243  # "CRSH"
RECORD_VERSION = 1
RECORD_SIZE = 140
RECORD_FORMAT = "<IHHIIIIIIIBBHI24s16s24s8I"
RECORD_PCS_OFFSET = 17  # index of pcs[0] in the unpacked tuple
CHECKSUM_OFFSET = 12  # checksum covers data[CHECKSUM_OFFSET:RECORD_SIZE]

# Partition offset of the `crashlog` entry, used only for the hint printed with
# a decoded record. Read from the CSV when it is available.
DEFAULT_CRASHLOG_OFFSET = 0x620000

EXCEPTIONS = {
    0: "Debug",
    1: "IntWDT",
    2: "TaskWDT",
    3: "Abort",
    4: "Fault",
}

# esp_reset_reason_t, in declaration order (esp_system.h).
RESET_REASONS = {
    0: "UNKNOWN",
    1: "POWERON",
    2: "EXT",
    3: "SW",
    4: "PANIC",
    5: "INT_WDT",
    6: "TASK_WDT",
    7: "WDT",
    8: "DEEPSLEEP",
    9: "BROWNOUT",
    10: "SDIO",
    11: "USB",
    12: "JTAG",
    13: "EFUSE",
    14: "PWR_GLITCH",
    15: "CPU_LOCKUP",
}

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_ELF = os.path.join("build_wr", "furi_esp32.elf")


def checksum(data):
    """Mirror of crashlog_checksum(): hash = hash * 31 + byte, from fault_pc on."""
    value = 0
    for byte in data[CHECKSUM_OFFSET:RECORD_SIZE]:
        value = (value * 31 + byte) & 0xFFFFFFFF
    return value


def decode_text(text):
    """Parse the key=value form written by crashlog_format_text()."""
    fields = {}
    pcs = []
    for line in text.splitlines():
        line = line.strip()
        if not line or "=" not in line:
            continue
        key, value = line.split("=", 1)
        match = re.fullmatch(r"pc(\d+)", key)
        if match:
            pcs.append((int(match.group(1)), int(value, 16)))
        else:
            fields[key] = value
    pcs.sort()
    fields["pcs"] = [pc for _, pc in pcs]
    return fields


def decode_dump(data):
    """Parse the packed CrashLogRecord read from the crashlog partition."""
    if len(data) < RECORD_SIZE:
        raise SystemExit(
            "dump is shorter than one record (%u < %u bytes)" % (len(data), RECORD_SIZE))

    unpacked = struct.unpack(RECORD_FORMAT, data[:RECORD_SIZE])
    magic, version, size, stored = unpacked[0:4]
    fault_pc, excvaddr, exception = unpacked[4:7]
    core, uptime, reset_reason = unpacked[7:10]
    pc_count, _has_record, exccause, elf_sha0 = unpacked[10:14]
    reason, appid, thread = unpacked[14:17]

    if magic != RECORD_MAGIC:
        raise SystemExit(
            "no crash record at this offset (magic=0x%08x, expected 0x%08x); is this the "
            "start of the crashlog partition?" % (magic, RECORD_MAGIC))
    if version != RECORD_VERSION or size != RECORD_SIZE:
        raise SystemExit("record version/size mismatch (v%u, %u bytes)" % (version, size))
    if stored != checksum(data):
        raise SystemExit(
            "record checksum 0x%08x does not match 0x%08x" % (stored, checksum(data)))

    pcs = list(unpacked[RECORD_PCS_OFFSET:RECORD_PCS_OFFSET + 8])[:pc_count]

    return {
        "record": "1",
        "reason": reason.split(b"\x00", 1)[0].decode("ascii", "replace"),
        "exception": EXCEPTIONS.get(exception, "Unknown(%u)" % exception),
        "exccause": str(exccause),
        "core": str(core),
        "appid": appid.split(b"\x00", 1)[0].decode("ascii", "replace"),
        "thread": thread.split(b"\x00", 1)[0].decode("ascii", "replace"),
        "uptime_ms": str(uptime),
        "reset_at_crash": RESET_REASONS.get(reset_reason, str(reset_reason)),
        "fault": "0x%08x" % fault_pc,
        "excvaddr": "0x%08x" % excvaddr,
        "pc_count": str(pc_count),
        "elf_sha": struct.pack("<I", elf_sha0).decode("ascii", "replace"),
        "pcs": pcs,
    }


def load_input(path):
    with open(path, "rb") as handle:
        data = handle.read()
    if data[:4] == struct.pack("<I", RECORD_MAGIC):
        return decode_dump(data)
    return decode_text(data.decode("ascii", "replace"))


def find_addr2line(explicit, target):
    if explicit:
        return explicit

    name = "%s-addr2line" % target
    # The IDF-pinned toolchain first: it is the one that produced the ELF.
    roots = []
    if os.environ.get("IDF_TOOLS_PATH"):
        roots.append(os.environ["IDF_TOOLS_PATH"])
    roots.append(os.path.expanduser("~/.espressif"))
    if os.name == "nt":
        roots.append("C:/Espressif")
        roots.append("D:/Espressif")
        roots.append(os.path.expanduser("~/AppData/Local/Espressif"))

    pattern = os.path.join("tools", "xtensa-esp-elf", "*", "xtensa-esp-elf", "bin", name + "*")
    for root in roots:
        # normpath: os.path.join("D:/Espressif", "tools\\...") confuses glob.
        for candidate in sorted(glob.glob(os.path.normpath(os.path.join(root, pattern))),
                                reverse=True):
            if os.path.isfile(candidate):
                return candidate

    return shutil.which(name) or shutil.which(name + ".exe")


def shorten(path):
    """Make addr2line's absolute path repo-relative so a paste stays readable."""
    if not path:
        return path
    normalised = os.path.abspath(path.replace("\\", "/"))
    root = os.path.abspath(REPO_ROOT)
    if normalised.lower().startswith(root.lower()):
        return os.path.relpath(normalised, root).replace("\\", "/")
    return path


def symbolise(addr2line, elf, pcs):
    if not pcs:
        return []
    command = [addr2line, "-pfC", "-e", elf] + ["0x%08x" % pc for pc in pcs]
    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode != 0:
        # Never lose the PC list: that is the part a human cannot compute.
        print(
            "warning: addr2line returned %u (%s); printing the PCs unread"
            % (result.returncode, result.stderr.strip() or "no stderr"),
            file=sys.stderr)
        return [(pc, "??", "(addr2line failed)") for pc in pcs]

    # -p prints exactly one line per address: "func at file:line" or "?? ??:0".
    lines = [line for line in result.stdout.splitlines() if line.strip()]
    symbols = []
    for index, pc in enumerate(pcs):
        text = lines[index] if index < len(lines) else "?? ??:0"
        if " at " in text:
            function, location = text.split(" at ", 1)
        else:
            function, location = text, "??:0"
        location = shorten(location)
        if function == "??" or location.startswith("??"):
            symbols.append((pc, "??", "(no line info: ROM, or not in this ELF)"))
        else:
            symbols.append((pc, function, location))
    return symbols


def image_sha_prefix(elf):
    """First 4 hex digits of the ELF's SHA256: what crashlog stores as elf_sha."""
    try:
        with open(elf, "rb") as handle:
            return hashlib.sha256(handle.read()).hexdigest()[:4]
    except OSError:
        return None


def print_record(fields):
    if fields.get("record") == "none" or not fields.get("pcs"):
        print("crashlog: no record (%s)" % fields.get("reason", "no panic captured"))
        return

    appid = fields.get("appid", "?")
    thread = fields.get("thread", "?")
    exception = fields.get("exception", "?")
    reason = fields.get("reason", "?")
    print(
        "crashlog: %s (%s) app=%s thread=%s exccause=%s core=%s uptime=%sms"
        % (reason, exception, appid, thread, fields.get("exccause", "?"),
           fields.get("core", "?"), fields.get("uptime_ms", "?")))
    print(
        "          fault=%s excvaddr=%s reset_at_crash=%s pcs=%s elf_sha=%s"
        % (fields.get("fault", "?"), fields.get("excvaddr", "?"),
           fields.get("reset_at_crash", "?"), len(fields["pcs"]),
           fields.get("elf_sha", "?")))


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument(
        "input", nargs="*", help="crashlog.txt, a 4 KiB crashlog partition dump, or hex PCs")
    parser.add_argument("--dump", metavar="FILE", help="raw dump of the crashlog partition")
    parser.add_argument(
        "--elf", default=DEFAULT_ELF, help="ELF of the crashed build (default: %s)" % DEFAULT_ELF)
    parser.add_argument(
        "--target",
        default="xtensa-esp32s3-elf",
        help="toolchain prefix (default: xtensa-esp32s3-elf)")
    parser.add_argument("--addr2line", help="path to <target>-addr2line")
    parser.add_argument(
        "--raw", action="store_true", help="print the raw addr2line lines instead of the table")
    args = parser.parse_args()

    fields = {}
    pcs = []
    sources = []

    if args.dump:
        fields = decode_dump(open(args.dump, "rb").read())
        pcs = list(fields["pcs"])
        sources.append(args.dump)

    for item in args.input:
        if os.path.isfile(item):
            parsed = load_input(item)
            sources.append(item)
            if not fields:
                fields = parsed
            pcs.extend(parsed["pcs"])
        else:
            try:
                pcs.append(int(item, 16) if item.lower().startswith("0x") else int(item, 0))
            except ValueError:
                raise SystemExit("not a file and not a hex PC: %r" % item)

    # Duplicates are what the record already has (pcs[0] == fault), keep order.
    seen = set()
    unique_pcs = []
    for pc in pcs:
        if pc in seen:
            continue
        seen.add(pc)
        unique_pcs.append(pc)
    pcs = unique_pcs

    if not pcs:
        if fields and fields.get("record") == "none":
            print_record(fields)
            print(
                "\nthe record says no panic was captured: the device rebooted cleanly "
                "(or the crash could not write the record).")
            return 0
        raise SystemExit("no PCs to decode: pass a crashlog.txt, --dump, or hex addresses")

    elf = args.elf
    if not os.path.isfile(elf):
        raise SystemExit(
            "ELF not found: %s\nBuild it first: idf.py -B build_wr "
            "-DFLIPPER_BOARD=m5stack_cardputer_adv -DGUI_STATUS_STRIP=ON "
            "-DSDKCONFIG_DEFAULTS=\"sdkconfig.defaults;"
            "sdkconfig.defaults.m5stack_cardputer_adv\" build" % elf)

    addr2line = find_addr2line(args.addr2line, args.target)
    if not addr2line:
        raise SystemExit(
            "cannot find %s-addr2line\n"
            "Run the build/export script once (export.bat / export.sh) or pass --addr2line." %
            args.target)

    if fields:
        print_record(fields)
    if sources:
        print("          source=%s elf=%s" % (", ".join(sources), elf))

    recorded_sha = (fields.get("elf_sha") or "").strip("\x00 ") if fields else ""
    built_sha = image_sha_prefix(elf)
    if recorded_sha and built_sha and recorded_sha != built_sha:
        print(
            "warning: the record came from a different build (record elf_sha=%s, this ELF is "
            "%s): the PCs below belong to the old image. Flashing an app does not erase the "
            "crashlog partition; clear it on the boot screen (OK) to stop the mismatch."
            % (recorded_sha, built_sha),
            file=sys.stderr)

    symbols = symbolise(addr2line, elf, pcs)
    if args.raw:
        for pc, function, location in symbols:
            print("0x%08x %s at %s" % (pc, function, location))
    else:
        for index, (pc, function, location) in enumerate(symbols):
            print("  #%-2u 0x%08x  %s at %s" % (index, pc, function, location))

    if not args.raw and symbols:
        pc, function, location = symbols[0]
        if fields:
            print(
                "\npaste: %s app=%s pc0=%s at %s"
                % (fields.get("reason", "?"), fields.get("appid", "?"), function, location))
        else:
            print("\npaste: pc0=%s at %s" % (function, location))
        print(
            "dump the partition: esptool.py --chip esp32s3 --port COM5 read_flash 0x%06x 0x1000 "
            "crashlog.bin" % DEFAULT_CRASHLOG_OFFSET)
    return 0


if __name__ == "__main__":
    sys.exit(main())
