"""Display reference diff: does the port's screen look like a real Flipper?

Renders the same 128x64 canvas twice and diffs the two:

  * the original:  the firmware's own u8g2 engine with the real font tables
                   (components/u8g2/u8g2_fonts.c) and the real icon assets
                   (components/assets/assets_icons.c), drawn by the same
                   coordinates the view code uses
  * the port:      those frames pushed through a line-by-line model of
                   components/furi_hal/furi_hal_display.c - coverage_build(),
                   the y_col_w fold, cov >> 8, AA_SHARP / AA_SNAP, the RGB565
                   blend and the per-layout geometry

Two host binaries do the work; this script builds them, runs them and hands the
markdown back:

  tools/display_reference_render.c   -> tools/display_ref_host/render.exe
  tools/display_reference_diff.c     -> tools/display_ref_host/diff.exe

Usage:
    python tools/display_reference_diff.py             # build, render, print summary
    python tools/display_reference_diff.py --md        # ... and rewrite the doc
    python tools/display_reference_diff.py --no-build  # score existing frames
    python tools/display_reference_diff.py --frames DIR --png DIR --doc PATH

Needs MSVC (Visual Studio 2022 Build Tools, vcvars64.bat). No other dependency:
the PNG writer and the deflate pass are inside diff.exe, so there is no zlib, no
PIL and no numpy.
"""

import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)

RENDER_SRC = os.path.join(HERE, "display_reference_render.c")
DIFF_SRC = os.path.join(HERE, "display_reference_diff.c")
HOST_DIR = os.path.join(HERE, "display_ref_host")
FRAMES_DIR = os.path.join(HOST_DIR, "out")
OBJ_DIR = os.path.join(HOST_DIR, "obj")

VCVARS = [
    r"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
    r"C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
    r"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat",
    r"C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat",
    r"C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat",
]

# u8g2 translation units this tree vendors. u8g2_kerning.c and u8x8_capture.c
# are not vendored, so display_ref_host/u8g2_stubs.c supplies their symbols.
U8G2_SOURCES = [
    "u8g2_fonts.c",
    "u8g2_setup.c",
    "u8g2_font.c",
    "u8g2_hvline.c",
    "u8g2_ll_hvline.c",
    "u8g2_buffer.c",
    "u8g2_intersection.c",
    "u8g2_box.c",
    "u8g2_circle.c",
    "u8g2_line.c",
    "u8g2_bitmap.c",
    "u8g2_d_memory.c",
    "u8x8_setup.c",
    "u8x8_cad.c",
    "u8x8_display.c",
    "u8x8_byte.c",
    "u8x8_gpio.c",
    "u8x8_8x8.c",
]

INCLUDES = [
    HOST_DIR,  # stub furi.h / icon.h / icon_i.h
    os.path.join(REPO, "components", "gui"),
    os.path.join(REPO, "components", "assets"),
    os.path.join(REPO, "components", "heatshrink"),
    os.path.join(REPO, "components", "u8g2"),
]


def find_vcvars():
    for path in VCVARS:
        if os.path.isfile(path):
            return path
    return None


def msvc_env():
    """Run vcvars64.bat once and lift the environment it sets into os.environ.

    `set` after the call prints the whole environment, so cl and link resolve
    without a shell: every later command is a plain argv list, which keeps paths
    with spaces intact.
    """
    vcvars = find_vcvars()
    if not vcvars:
        raise SystemExit(
            "no vcvars64.bat found - install Visual Studio 2022 Build Tools, or run "
            "tools/display_ref_host/build.bat after calling it yourself"
        )
    proc = subprocess.run(
        'call "%s" >nul 2>&1 && set' % vcvars,
        shell=True,
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        raise SystemExit("vcvars64.bat failed:\n%s%s" % (proc.stdout, proc.stderr))
    env = dict(os.environ)
    # Windows environment names are case-insensitive but a dict is not, and the
    # batch file prints "Path" where this process may hold "PATH". Update the
    # existing spelling instead of adding a second entry.
    spelling = {name.upper(): name for name in env}
    for line in proc.stdout.splitlines():
        if "=" not in line:
            continue
        key, value = line.split("=", 1)
        env[spelling.get(key.upper(), key)] = value
    return env


def build():
    env = msvc_env()
    os.makedirs(OBJ_DIR, exist_ok=True)
    os.makedirs(FRAMES_DIR, exist_ok=True)
    for name in os.listdir(OBJ_DIR):
        try:
            os.remove(os.path.join(OBJ_DIR, name))
        except OSError:
            pass

    flags = ["/nologo", "/W4", "/O2", "/D_CRT_SECURE_NO_WARNINGS"]
    for path in INCLUDES:
        flags.append("/I" + path)

    sources = [RENDER_SRC, os.path.join(HOST_DIR, "u8g2_stubs.c")]
    sources += [os.path.join(REPO, "components", "u8g2", name) for name in U8G2_SOURCES]
    sources.append(os.path.join(REPO, "components", "heatshrink", "heatshrink_decoder.c"))
    sources.append(os.path.join(REPO, "components", "assets", "assets_icons.c"))

    def compile_(srcs, exe):
        # cwd is the object directory, so cl writes the .obj files there.
        subprocess.run(
            ["cl"] + flags + srcs + ["/Fe" + exe], cwd=OBJ_DIR, env=env, check=True
        )

    compile_(sources, os.path.join(HOST_DIR, "render.exe"))
    compile_([DIFF_SRC], os.path.join(HOST_DIR, "diff.exe"))
    print("built render.exe and diff.exe in tools/display_ref_host/")


def render(frames_dir):
    exe = os.path.join(HOST_DIR, "render.exe")
    if not os.path.isfile(exe):
        raise SystemExit("missing %s - run without --no-build first" % exe)
    os.makedirs(frames_dir, exist_ok=True)
    subprocess.run([exe, frames_dir], check=True)


def diff(frames_dir, png_dir, doc_path):
    exe = os.path.join(HOST_DIR, "diff.exe")
    if not os.path.isfile(exe):
        raise SystemExit("missing %s - run without --no-build first" % exe)
    os.makedirs(png_dir, exist_ok=True)
    cmd = [exe, "--frames", frames_dir, "--png", png_dir]
    if doc_path:
        cmd += ["--md", doc_path]
    subprocess.run(cmd, check=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--md", action="store_true", help="rewrite docs/DISPLAY_REFERENCE_DIFF.md")
    ap.add_argument("--doc", default=os.path.join(REPO, "docs", "DISPLAY_REFERENCE_DIFF.md"))
    ap.add_argument("--png", default=os.path.join(REPO, "docs", "img", "display_ref"))
    ap.add_argument("--frames", default=FRAMES_DIR)
    ap.add_argument("--no-build", action="store_true", help="skip the MSVC compile step")
    ap.add_argument("--no-render", action="store_true", help="reuse the existing frame buffers")
    args = ap.parse_args()

    if not args.no_build:
        build()
    if not args.no_render:
        render(args.frames)
    diff(args.frames, args.png, args.doc if args.md else None)

    if args.md:
        print("doc: %s" % args.doc)
    print("images: %s" % args.png)


if __name__ == "__main__":
    main()
