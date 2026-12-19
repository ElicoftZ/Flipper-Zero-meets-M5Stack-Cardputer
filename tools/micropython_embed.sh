#!/usr/bin/env bash
# Build the MicroPython embed port once and copy its generated C sources into
# components/micropython_embed/.
#
# Run from git-bash / Linux / macOS. Needs git, make and a host C compiler
# (mpy-cross is a host tool). The firmware build itself stays CMake/IDF only.
#
# Usage: tools/micropython_embed.sh [tag]
#        MPY_TAG=v1.24.1 tools/micropython_embed.sh

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MPY_TAG="${1:-${MPY_TAG:-v1.24.1}}"
WORK="${MPY_WORK:-${TMPDIR:-/tmp}/micropython-embed-$MPY_TAG}"
OUT="$ROOT/components/micropython_embed"

if [ ! -d "$WORK/.git" ]; then
    echo "Cloning MicroPython $MPY_TAG into $WORK ..."
    git clone --depth 1 --branch "$MPY_TAG" https://github.com/micropython/micropython.git "$WORK"
fi

JOBS="$(nproc 2>/dev/null || echo 2)"
echo "Building mpy-cross ..."
make -C "$WORK/mpy-cross" -j"$JOBS"

BUILD_DIR="${WORK}-build"
rm -rf "$BUILD_DIR"
mkdir -p "$BUILD_DIR"
cp "$OUT/mpconfigport.h" "$BUILD_DIR/mpconfigport.h"

cat > "$BUILD_DIR/Makefile" <<EOF
MICROPYTHON_TOP := $WORK
MPY_CROSS := \$(MICROPYTHON_TOP)/mpy-cross/build/mpy-cross
include \$(MICROPYTHON_TOP)/ports/embed/embed.mk
EOF

echo "Generating embed-port sources ..."
make -C "$BUILD_DIR" -j"$JOBS"

if [ ! -d "$BUILD_DIR/micropython_embed/py" ]; then
    echo "Error: $BUILD_DIR/micropython_embed/py not found" >&2
    exit 1
fi

echo "Copying generated sources into $OUT ..."
cp -R "$BUILD_DIR/micropython_embed/." "$OUT/"

echo "Done. Rebuild firmware with:"
echo "  winbuild.py build --board cardputer_adv"
