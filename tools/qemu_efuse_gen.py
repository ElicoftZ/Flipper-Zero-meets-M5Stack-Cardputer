"""Extract the esp32s3 default eFuse blob straight out of IDF's qemu_ext.py.

QEMU's nvram.esp32c3.efuse device (the one IDF wires up for -M esp32s3) reads a
256-byte raw eFuse image.  IDF ships a known-good one inline in qemu_ext.py;
this dumps it byte-exact so probes use the same revision/MAC/calibration the
idf.py qemu task would hand the machine.
"""
import binascii
import pathlib
import re
import sys

IDF = pathlib.Path(r"D:\Espressif\frameworks\esp-idf-v5.4.1")
SRC = IDF / "tools" / "idf_py_actions" / "qemu_ext.py"


def main() -> int:
    out = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else pathlib.Path("qemu_probe/efuse_idf_default.bin")
    src = SRC.read_text(encoding="utf-8")
    start = src.index("'esp32s3': QemuTarget")
    end = src.index("class QemuTaskRunOptions")
    blob = "".join(re.findall(r"'([0-9a-f]{40,})'", src[start:end]))
    data = binascii.unhexlify(blob)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(data)
    words = [int.from_bytes(data[i * 4:i * 4 + 4], "little") for i in range(8)]
    print(f"wrote {out} ({len(data)} bytes)")
    print("blk0 words:", " ".join(f"{w:08x}" for w in words))
    # ESP32-S3: BLK_VERSION_MINOR = W0[114:116], MAJOR = W0[117:120]
    minor = (words[0] >> 18) & 0x7
    major = (words[0] >> 21) & 0x7
    print(f"chip revision from efuse: v{major}.{minor}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
