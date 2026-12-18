#!/usr/bin/env python3
"""Compile just the Sub-GHz LoRa translation units, out of the real build.

The build directory keeps the exact command line for every object, so this quick
check uses the same compiler, the same flags and the same include paths as
`idf.py build`: only the output step is dropped (`-fsyntax-only`). Windows caps
a command line at 32 KiB and these ones are longer, so the flags go through a
GCC response file.
"""
import json
import os
import shlex
import subprocess
import sys
import tempfile

TARGETS = (
    "applications\\main\\subghz\\subghz_lora.c",
    "applications\\main\\subghz\\scenes\\subghz_scene_lora.c",
    "applications\\main\\subghz\\views\\subghz_lora.c",
    "lib\\subghz\\devices\\sx1262_int\\sx1262_int_interconnect.c",
)

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build_wr")
DB = os.path.join(BUILD, "compile_commands.json")

with open(DB, "r", encoding="utf-8") as handle:
    entries = json.load(handle)


def drop_output(argv):
    """Remove `-o <obj>` and the `-c` switch, keep the source, add -fsyntax-only."""
    out = []
    index = 0
    while index < len(argv):
        if argv[index] == "-o" and index + 1 < len(argv):
            index += 2
            continue
        if argv[index] == "-c":
            index += 1
            continue
        out.append(argv[index])
        index += 1
    return out + ["-fsyntax-only"]


failed = 0
seen = 0
for target in TARGETS:
    hits = [e for e in entries if e["file"].replace("/", "\\").endswith(target)]
    if not hits:
        print("MISSING from compile_commands.json: %s" % target)
        failed += 1
        continue
    for entry in hits:
        argv = shlex.split(entry["command"], posix=False)
        argv = [a[1:-1] if len(a) > 1 and a[0] == a[-1] == '"' else a for a in argv]
        argv = drop_output(argv)

        handle = tempfile.NamedTemporaryFile("w", suffix=".rsp", delete=False)
        for arg in argv[1:]:
            # GCC eats a backslash as an escape inside a response file, so hand
            # it forward slashes for the path arguments. The -D values keep
            # their backslashes: they are the escaped quotes, not separators.
            if arg.startswith("-I") or arg.endswith(".c"):
                arg = arg.replace("\\", "/")
            handle.write('"%s"\n' % arg)
        handle.close()

        label = os.path.relpath(entry["file"], ROOT)
        result = subprocess.run(
            [argv[0], "@" + handle.name], cwd=entry["directory"], capture_output=True, text=True
        )
        if result.stdout.strip():
            print(result.stdout.strip())
        if result.stderr.strip():
            print(result.stderr.strip())
        print("%s %s" % ("OK  " if result.returncode == 0 else "FAIL", label))
        if result.returncode != 0:
            failed += 1
        seen += 1
        os.unlink(handle.name)

print("checked %d translation unit(s), %d failure(s)" % (seen, failed))
sys.exit(1 if failed else 0)
