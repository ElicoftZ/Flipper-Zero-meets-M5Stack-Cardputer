#!/usr/bin/env python3
"""Carve a GUI frame out of the QEMU flash image.

components/furi_hal/furi_hal_display_qemu.c mirrors each committed frame into
the top of the emulated flash (above every partition, or into a "spiffs"
partition when the layout has one) as:

    offset 0  u32  magic 'QMPM'
    offset 4  u32  frame counter (little-endian)
    offset 8  P6 PPM  ("P6\\n<w> <h>\\n255\\n" + RGB888 pixels)

Because the counter changes every frame, a torn read is detectable: read the
image twice and only accept a frame whose counter is identical in both reads.

    python tools/qemu_capture.py build_qemu/qemu_flash.bin frame.ppm

The flash image is whatever file `idf.py qemu` maps with -drive; it is normally
build_<board>/qemu_flash.bin (or the .bin handed to qemu-system-xtensa).
"""

import sys
import time

MAGIC = b"QMPM"
SEQ_LEN = 8


def read_frame(image: bytes):
    """Return (seq, ppm_bytes) for the last complete frame, or (None, None)."""
    start = image.rfind(MAGIC)
    if start < 0:
        return None, None
    seq = int.from_bytes(image[start + 4 : start + 8], "little")
    body = image[start + SEQ_LEN :]
    if not body.startswith(b"P6\n"):
        return None, None

    # P6 header: "P6\n<w> <h>\n255\n".
    try:
        parts = body.split(b"\n", 3)
        if len(parts) < 4 or parts[2].strip() != b"255":
            return None, None
        w, h = (int(x) for x in parts[1].split())
        end = len(parts[0]) + len(parts[1]) + len(parts[2]) + 3
        expected = end + w * h * 3
    except (ValueError, IndexError):
        return None, None
    if len(body) < expected:
        return None, None
    return seq, body[:expected]


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__)
        return 2

    path, out = sys.argv[1], sys.argv[2]

    # Two reads: the guest may be mid-frame when the host looks.
    prev = None
    for _ in range(40):
        with open(path, "rb") as f:
            image = f.read()
        seq, ppm = read_frame(image)
        if seq is not None and ppm is not None:
            if prev is not None and prev[0] == seq:
                with open(out, "wb") as f:
                    f.write(ppm)
                print(f"frame {seq} -> {out} ({len(ppm)} bytes)")
                return 0
            prev = (seq, ppm)
        time.sleep(0.1)

    print("no complete frame found (is the QEMU run committing frames?)")
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
