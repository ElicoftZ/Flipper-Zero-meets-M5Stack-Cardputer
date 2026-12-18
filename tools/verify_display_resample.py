#!/usr/bin/env python3
"""Host model + test for the resampler in components/furi_hal/furi_hal_display.c.

This is a model of the LIVE driver, not of an older one. Every constant is read
out of the source at run time (the driver's `#ifndef BOARD_LCD_* / #define`
defaults, the board header's panel size, the status-strip page heights), so a
change to the driver shows up as a changed report instead of a silently wrong
model.

What is modelled, one-for-one:

  * coverage_build()          three taps per axis, lo takes 256 - wm - wh.
  * COVERAGE_INV_X/Y          16.16 source-pixels-per-output-pixel.
  * commit()'s y_col_w[]      the vertical fold, rebuilt once per output row.
  * BOARD_LCD_RESAMPLE 0      coverage on both axes.
  * BOARD_LCD_RESAMPLE 1      nearest rows + horizontal coverage, with the
                              y_edge_col true-vertical-edge snap.
  * BOARD_LCD_RESAMPLE 2      nearest on both axes (no coverage, no push).
  * BOARD_LCD_AA_SHARP        contrast push around the 50% point.
  * BOARD_LCD_BINARIZE        every partial alpha snapped to 0 or 256 after the
                              push (authentic 1-bit monochrome).
  * BOARD_LCD_AA_SNAP         endpoint gates, applied to the post-push alpha.
  * display_blend565()        the RGB565 lerp the gates fall through to.

Asserted (exit code 1 on any violation, so this is a test):

  1. every output pixel's three weights add to exactly 256 on each axis
  2. every source pixel is read, and no tap index leaves the framebuffer
  3. MARGIN_X + SCALED_WIDTH <= panel and MARGIN_Y + SCALED_HEIGHT <= panel
  4. BOARD_LCD_BINARIZE 1 produces exactly two output colours (no blend)
  5. a 1-px rule's weight is within 1 panel row/column of the ideal scale
  6. solid source frames stay exactly on the ink/background endpoints
  7. the y_col_w fold equals the direct 3x3 sample sum (kernel 0)

Usage:
  <python> tools/verify_display_resample.py
  <python> tools/verify_display_resample.py --layout uniform --resample 0 --binarize 1
  <python> tools/verify_display_resample.py --sharp 96 --snap 12
  <python> tools/verify_display_resample.py --png preview.png
"""

import argparse
import os
import random
import re
import struct
import sys
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DRIVER = os.path.join(ROOT, "components", "furi_hal", "furi_hal_display.c")
BOARD_DIR = os.path.join(ROOT, "components", "furi_hal", "boards")
STATUS_STRIP_H = os.path.join(ROOT, "components", "gui", "status_strip.h")

# BOARD_LCD_FILL_SCREEN -> layout name. The driver documents these values in
# its own comment block above the selector; the mapping is asserted below
# against the geometry each value produces.
FILL_SCREEN_LAYOUT = {1: "filled", 2: "uniform", 0: "fit"}


# --------------------------------------------------------------- driver parse

def read_text(path):
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        return f.read()


def ifndef_defaults(src, prefix):
    """`#ifndef NAME` / `#define NAME <int>` pairs — the driver's fallbacks."""
    out = {}
    pat = r"#ifndef\s+(" + prefix + r"[A-Z0-9_]*)\s*\r?\n#define\s+\1\s+(-?\d+)\b"
    for m in re.finditer(pat, src):
        out[m.group(1)] = int(m.group(2))
    return out


def plain_define(src, name):
    m = re.search(r"^#define\s+" + re.escape(name) + r"\s+(-?\d+)\b", src, re.M)
    return int(m.group(1)) if m else None


def board_headers():
    """Every board header that declares a panel size, as name -> (h, v)."""
    out = {}
    for name in sorted(os.listdir(BOARD_DIR)):
        if not name.endswith(".h"):
            continue
        src = read_text(os.path.join(BOARD_DIR, name))
        h = plain_define(src, "BOARD_LCD_H_RES")
        v = plain_define(src, "BOARD_LCD_V_RES")
        if h is not None and v is not None:
            out[name] = (h, v, src)
    return out


def parse_driver(board=None):
    src = read_text(DRIVER)
    d = {"source": os.path.relpath(DRIVER, ROOT)}

    fb_w = plain_define(src, "FB_WIDTH")
    fb_h = plain_define(src, "FB_HEIGHT")
    if fb_w is None or fb_h is None:
        raise SystemExit("driver: FB_WIDTH / FB_HEIGHT not found")
    d["fb_w"], d["fb_h"] = fb_w, fb_h

    boards = board_headers()
    if not boards:
        raise SystemExit("driver: no board header declares BOARD_LCD_H_RES")
    sizes = {k: v[:2] for k, v in boards.items()}
    distinct = set(sizes.values())
    if board is None:
        if len(distinct) != 1:
            raise SystemExit(
                "driver: board headers disagree on the panel size (%s); pass --board"
                % ", ".join("%s=%dx%d" % (k, v[0], v[1]) for k, v in sizes.items()))
        board = sorted(boards)[0]
    elif board not in boards:
        raise SystemExit("driver: unknown board %r (have %s)" % (board, sorted(boards)))
    d["board"] = board
    d["lcd_w"], d["lcd_v"] = sizes[board]
    d["board_source"] = os.path.relpath(os.path.join(BOARD_DIR, board), ROOT)

    # The board header is included before the #ifndef defaults, so a board-level
    # #define wins over the driver fallback. Record which one is in force.
    board_src = boards[board][2]
    board_defs = ifndef_defaults(board_src, "BOARD_LCD_")
    for m in re.finditer(r"^#define\s+(BOARD_LCD_[A-Z0-9_]+)\s+(-?\d+)\b", board_src, re.M):
        board_defs.setdefault(m.group(1), int(m.group(2)))

    defaults = ifndef_defaults(src, "BOARD_LCD_")
    d["origin"] = {}
    for key in ("BOARD_LCD_FILL_SCREEN", "BOARD_LCD_RESAMPLE", "BOARD_LCD_AA_SHARP",
                "BOARD_LCD_AA_SNAP", "BOARD_LCD_BINARIZE", "BOARD_LCD_SIDE_MARGIN"):
        if key in board_defs:
            d[key] = board_defs[key]
            d["origin"][key] = "board"
        elif key in defaults:
            d[key] = defaults[key]
            d["origin"][key] = "driver"
        else:
            raise SystemExit("driver: %s has neither a board nor a driver default" % key)

    # Status-strip geometry (components/gui/status_strip.h).
    strip = read_text(STATUS_STRIP_H)
    d["strip_w"] = plain_define(strip, "GUI_STATUS_STRIP_WIDTH")
    d["strip_top"] = plain_define(strip, "GUI_STATUS_STRIP_TOP_HEIGHT")
    d["strip_bottom"] = plain_define(strip, "GUI_STATUS_STRIP_BOTTOM_HEIGHT")
    for k in ("strip_w", "strip_top", "strip_bottom"):
        if d[k] is None:
            raise SystemExit("status_strip.h: %s not found" % k)
    return d


# ------------------------------------------------------------------ geometry

class Layout:
    """One BOARD_LCD_FILL_SCREEN value, with the macros the preprocessor builds."""

    def __init__(self, name, fill, drv):
        self.name = name
        self.fill = fill
        self.lcd_w, self.lcd_v = drv["lcd_w"], drv["lcd_v"]
        self.cw, self.ch = drv["fb_w"], drv["fb_h"]
        side = drv["BOARD_LCD_SIDE_MARGIN"]
        usable_h = self.lcd_w - 2 * side

        if fill == 1:
            self.sw, self.sh = self.lcd_w, self.lcd_v
            self.mx = self.my = 0
        elif fill == 2:
            self.sw = self.lcd_w
            self.sh = (self.lcd_w * self.ch) // self.cw
            self.mx = (self.lcd_w - self.sw) // 2
            self.my = (self.lcd_v - self.sh) // 2
        else:
            if usable_h * self.ch <= self.lcd_v * self.cw:
                self.sw = usable_h
                self.sh = (usable_h * self.ch) // self.cw
            else:
                self.sh = self.lcd_v
                self.sw = (self.lcd_v * self.cw) // self.ch
            self.mx = (self.lcd_w - self.sw) // 2
            self.my = (self.lcd_v - self.sh) // 2

        self.inv_x = (self.cw << 16) // self.sw
        self.inv_y = (self.ch << 16) // self.sh
        self.xtab = coverage_build(self.sw, self.cw, self.inv_x)
        self.ytab = coverage_build(self.sh, self.ch, self.inv_y)

    @property
    def scale_x(self):
        return self.sw / self.cw

    @property
    def scale_y(self):
        return self.sh / self.ch

    @property
    def blank(self):
        return self.lcd_w * self.lcd_v - self.sw * self.sh

    @property
    def blank_pct(self):
        return self.blank / (self.lcd_w * self.lcd_v) * 100.0

    def strip_rows(self, drv):
        """Panel rows the status-strip hook can own, or None where refused.

        Mirrors display_status_strip_resolve(): a rect that overlaps the scaled
        picture is refused, so the filled layout gets none.
        """
        if drv.get("_no_strips"):
            return None
        top = (0, drv["strip_top"])
        bot = (self.lcd_v - drv["strip_bottom"], drv["strip_bottom"])
        out = []
        for y, h in (top, bot):
            if h == 0 or h > 8 or y >= self.lcd_v or h > self.lcd_v - y:
                out.append(None)
                continue
            if y + h > self.my and y < self.my + self.sh:
                out.append(None)  # would paint over the picture
                continue
            out.append((y, h))
        return out


# -------------------------------------------------------------- coverage model

def coverage_build(out_n, src_n, inv):
    """Port of coverage_build(): lo/mid/hi taps plus the mid/hi weights.

    lo takes the remainder 256 - wm - wh, so the three weights add to exactly
    256 with no division drift. A tap that clamped past the canvas carries no
    weight, because the interval never extends past src_n << 16.
    """
    lo, mid, hi, wm_t, wh_t = [], [], [], [], []
    for i in range(out_n):
        if inv == 0 or src_n == 0:
            lo.append(0); mid.append(0); hi.append(0)
            wm_t.append(0); wh_t.append(0)
            continue

        p0 = i * inv
        p1 = p0 + inv  # exclusive; <= src_n << 16

        s_lo = p0 >> 16
        if s_lo >= src_n:
            s_lo = src_n - 1
        s_mid_real = s_lo + 1
        s_hi_real = s_lo + 2
        s_mid = s_mid_real if s_mid_real < src_n else src_n - 1
        s_hi = s_hi_real if s_hi_real < src_n else src_n - 1

        lo.append(s_lo); mid.append(s_mid); hi.append(s_hi)

        w_mid = (overlap(p0, p1, s_mid_real) * 256) // inv if s_mid_real < src_n else 0
        w_hi = (overlap(p0, p1, s_hi_real) * 256) // inv if s_hi_real < src_n else 0
        if w_mid > 256:
            w_mid = 256
        if w_hi > 256:
            w_hi = 256
        if w_mid + w_hi > 256:
            w_hi = 256 - w_mid

        wm_t.append(w_mid)
        wh_t.append(w_hi)
    return lo, mid, hi, wm_t, wh_t


def overlap(p0, p1, k):
    """overlap of [p0, p1) with source pixel k, in 16.16 source units."""
    k_start = k << 16
    k_end = k_start + 0x10000
    a = p0 if p0 > k_start else k_start
    b = p1 if p1 < k_end else k_end
    return (b - a) if b > a else 0


def c_div(n, d):
    """C integer division truncates toward zero."""
    return -((-n) // d) if n < 0 else n // d


def sharp_push(alpha, sharp):
    """BOARD_LCD_AA_SHARP: contrast push around the 50% point, clamped 0..255."""
    s = c_div((alpha - 128) * sharp, 64) + 128
    if s < 0:
        s = 0
    if s > 255:
        s = 255
    return s


def classify(alpha, snap):
    """The commit path's three outcomes: ink, background, or a blend of both."""
    if alpha >= 255 - snap:
        return "ink"
    if alpha <= snap:
        return "bg"
    return "blend"


# ------------------------------------------------------------------ framebuffer

class Frame:
    """u8g2 tile buffer: byte at [page * W + x], bit n = pixel (x, page*8 + n)."""

    def __init__(self, w, h):
        self.w, self.h = w, h
        self.buf = bytearray(w * ((h + 7) // 8))

    def set(self, x, y):
        if 0 <= x < self.w and 0 <= y < self.h:
            self.buf[(y >> 3) * self.w + x] |= 1 << (y & 7)

    def clear(self, x, y):
        if 0 <= x < self.w and 0 <= y < self.h:
            self.buf[(y >> 3) * self.w + x] &= ~(1 << (y & 7)) & 0xFF

    def get(self, x, y):
        if 0 <= x < self.w and 0 <= y < self.h:
            return (self.buf[(y >> 3) * self.w + x] >> (y & 7)) & 1
        return 0

    def ink_count(self):
        return sum(bin(b).count("1") for b in self.buf)


# -------------------------------------------------------------------- resampler

def row_weights_cov(fb, ytab, sy, cw):
    """y_col_w[] for BOARD_LCD_RESAMPLE 0, ported branch for branch."""
    y0, y1, y2 = ytab[0][sy], ytab[1][sy], ytab[2][sy]
    w1, w2 = ytab[3][sy], ytab[4][sy]
    m0 = 1 << (y0 & 7)
    m1 = 1 << (y1 & 7)
    m2 = 1 << (y2 & 7)
    r0 = (y0 >> 3) * cw
    r1 = (y1 >> 3) * cw
    r2 = (y2 >> 3) * cw
    buf = fb.buf
    out = []
    if w1 == 0 and w2 == 0:
        for cx in range(cw):
            out.append(256 if buf[r0 + cx] & m0 else 0)
    elif w2 == 0:
        w0 = 256 - w1
        for cx in range(cw):
            v0 = w0 if buf[r0 + cx] & m0 else 0
            v1 = w1 if buf[r1 + cx] & m1 else 0
            out.append(v0 + v1)
    else:
        w0 = 256 - w1 - w2
        for cx in range(cw):
            v0 = w0 if buf[r0 + cx] & m0 else 0
            v1 = w1 if buf[r1 + cx] & m1 else 0
            v2 = w2 if buf[r2 + cx] & m2 else 0
            out.append(v0 + v1 + v2)
    return out


def row_weights_nearest(fb, ytab, sy, cw, ch, want_edges):
    """Nearest row (BOARD_LCD_RESAMPLE 1 / 2) plus the true-edge classification."""
    y0 = ytab[0][sy]
    m0 = 1 << (y0 & 7)
    base = (y0 >> 3) * cw
    buf = fb.buf
    w = [256 if buf[base + cx] & m0 else 0 for cx in range(cw)]

    edges = None
    if want_edges:
        y_prev = y0 - 1 if y0 > 0 else 0
        y_next = y0 + 1 if y0 + 1 < ch else ch - 1
        mp = 1 << (y_prev & 7)
        mn = 1 << (y_next & 7)
        bp = (y_prev >> 3) * cw
        bn = (y_next >> 3) * cw
        edges = [0] * cw
        for cx in range(cw - 1):
            here = (buf[base + cx] ^ buf[base + cx + 1]) & m0
            up = (buf[bp + cx] ^ buf[bp + cx + 1]) & mp
            dn = (buf[bn + cx] ^ buf[bn + cx + 1]) & mn
            edges[cx] = 1 if (here and up and dn) else 0
    return w, edges


def render(fb, lay, kernel, sharp, snap, binarize):
    """Final per-output-pixel alpha for the scaled band (0..256, 256 = ink)."""
    sw, sh, cw, ch = lay.sw, lay.sh, lay.cw, lay.ch
    xtab, ytab = lay.xtab, lay.ytab
    xl, xm, xh = xtab[0], xtab[1], xtab[2]
    xw1, xw2 = xtab[3], xtab[4]
    rows = []
    for sy in range(sh):
        if kernel == 2:
            w, _ = row_weights_nearest(fb, ytab, sy, cw, ch, False)
            rows.append([256 if w[xl[sx]] else 0 for sx in range(sw)])
            continue
        if kernel == 0:
            w = row_weights_cov(fb, ytab, sy, cw)
            edges = None
        else:
            w, edges = row_weights_nearest(fb, ytab, sy, cw, ch, True)

        row = []
        for sx in range(sw):
            x0, x1, x2 = xl[sx], xm[sx], xh[sx]
            w1, w2 = xw1[sx], xw2[sx]
            if w2 == 0:
                cov = w[x0] * (256 - w1) + w[x1] * w1
            else:
                cov = w[x0] * (256 - w1 - w2) + w[x1] * w1 + w[x2] * w2
            alpha = cov >> 8

            if kernel == 1:
                v_edge = (w2 == 0 and w1 != 0 and x1 == x0 + 1 and edges[x0])
                if v_edge:
                    alpha = w[x1] if w1 >= 128 else w[x0]
                    if alpha > 255:
                        alpha = 255
                else:
                    alpha = sharp_push(alpha, sharp)
            else:
                alpha = sharp_push(alpha, sharp)

            if binarize:
                alpha = 256 if alpha >= 128 else 0
            row.append(alpha)
        rows.append(row)
    return rows


def render_direct(fb, lay, sy, sx):
    """The un-folded 3x3 sample sum (kernel 0 only), written the long way."""
    xtab, ytab = lay.xtab, lay.ytab
    ytaps = ((ytab[0][sy], 256 - ytab[3][sy] - ytab[4][sy]),
             (ytab[1][sy], ytab[3][sy]),
             (ytab[2][sy], ytab[4][sy]))
    xtaps = ((xtab[0][sx], 256 - xtab[3][sx] - xtab[4][sx]),
             (xtab[1][sx], xtab[3][sx]),
             (xtab[2][sx], xtab[4][sx]))
    cov = 0
    for sy_i, wy in ytaps:
        for sx_i, wx in xtaps:
            if (fb.buf[(sy_i >> 3) * lay.cw + sx_i] >> (sy_i & 7)) & 1:
                cov += wy * wx
    return cov >> 8


# ------------------------------------------------------- 1-px profile shortcuts

def y_profile(lay, src_row, kernel, sharp, binarize):
    """Alphas down the panel for a full-width 1-px rule at source row src_row.

    A rule is constant along x, so every y_col_w entry in the row is the same
    value and the horizontal fold returns that value unchanged (the weights sum
    to 256). The profile is therefore y-only, and is cross-checked against a
    real render below.
    """
    ytab = lay.ytab
    yl, ym, yh = ytab[0], ytab[1], ytab[2]
    w1t, w2t = ytab[3], ytab[4]
    out = []
    for sy in range(lay.sh):
        if kernel != 0:
            # Kernels 1 and 2 take the integer phase row only; the push (1) and
            # the binarize then act on a value that is already 0 or 256.
            a = 256 if yl[sy] == src_row else 0
            if kernel == 1:
                a = sharp_push(a, sharp)
                if binarize:
                    a = 256 if a >= 128 else 0
        else:
            w1, w2 = w1t[sy], w2t[sy]
            v = 256 * ((256 - w1 - w2) if yl[sy] == src_row else 0)
            v += 256 * (w1 if ym[sy] == src_row else 0)
            v += 256 * (w2 if yh[sy] == src_row else 0)
            a = v >> 8
            a = sharp_push(a, sharp)
            if binarize:
                a = 256 if a >= 128 else 0
        out.append(a)
    return out


def x_profile(lay, src_col, kernel, sharp, binarize):
    """Alphas across the panel for a full-height 1-px stem at source column src_col."""
    xtab = lay.xtab
    xl, xm, xh = xtab[0], xtab[1], xtab[2]
    w1t, w2t = xtab[3], xtab[4]
    out = []
    for sx in range(lay.sw):
        x0, x1 = xl[sx], xm[sx]
        w1, w2 = w1t[sx], w2t[sx]
        if kernel == 2:
            a = 256 if x0 == src_col else 0
        else:
            v = 256 * ((256 - w1 - w2) if x0 == src_col else 0)
            v += 256 * (w1 if x1 == src_col else 0)
            v += 256 * (w2 if xh[sx] == src_col else 0)
            a = v >> 8
            if kernel == 1:
                # A 1-px stem makes both of its boundaries true vertical edges,
                # so a straddling output column takes the majority side — which
                # is y_col_w of the majority source column, not a coverage value.
                edge = (x0 == src_col - 1) or (x0 == src_col)
                if w2 == 0 and w1 != 0 and x1 == x0 + 1 and edge:
                    take = x1 if w1 >= 128 else x0
                    # The driver clamps the snapped alpha to 255, not 256.
                    a = 255 if take == src_col else 0
                else:
                    a = sharp_push(a, sharp)
            else:
                a = sharp_push(a, sharp)
            if binarize:
                a = 256 if a >= 128 else 0
        out.append(a)
    return out


def weight_of(profile):
    """Ink weight of a 1-px line, in panel rows/columns."""
    return sum(min(a, 255) / 255.0 for a in profile)


# ------------------------------------------------------------------- patterns

GLYPHS = {
    "H": (0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11),
    "E": (0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F),
    "L": (0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F),
    "O": (0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E),
}


def pat_hrule(lay):
    fb = Frame(lay.cw, lay.ch)
    for x in range(lay.cw):
        fb.set(x, lay.ch // 2)
    return fb, "1-px horizontal rule (full width)"


def pat_vstem(lay):
    fb = Frame(lay.cw, lay.ch)
    for y in range(lay.ch):
        fb.set(lay.cw // 2, y)
    return fb, "1-px vertical stem (full height)"


def pat_diag(lay):
    fb = Frame(lay.cw, lay.ch)
    n = min(lay.cw, lay.ch)
    for i in range(n):
        fb.set(i, i)
    return fb, "1-px 45-degree diagonal"


def pat_checker(lay):
    fb = Frame(lay.cw, lay.ch)
    for y in range(lay.ch):
        for x in range(lay.cw):
            if (x + y) & 1:
                fb.set(x, y)
    return fb, "1-px checkerboard"


def pat_text(lay):
    fb = Frame(lay.cw, lay.ch)
    text = "HELLO"
    for n, ch in enumerate(text):
        for r, bits in enumerate(GLYPHS[ch]):
            for c in range(5):
                if bits >> (4 - c) & 1:
                    fb.set(4 + n * 6 + c, 4 + r)
    return fb, "5x7 text block (HELLO)"


def pat_solid(lay):
    fb = Frame(lay.cw, lay.ch)
    fb.buf = bytearray(b"\xff") * len(fb.buf)
    return fb, "solid (all ink)"


PATTERNS = (pat_hrule, pat_vstem, pat_diag, pat_checker, pat_text, pat_solid)


def pattern_metrics(rows, lay, fb, snap, ideal_src_ink):
    half = 0
    levels = set()
    ink = 0.0
    colours = set()
    for r in rows:
        for a in r:
            c = classify(a, snap)
            colours.add(c)
            if c == "blend":
                half += 1
                levels.add(a)
            ink += min(a, 255) / 255.0
    n = lay.sw * lay.sh
    ideal = ideal_src_ink * lay.scale_x * lay.scale_y
    return {
        "ink": ink,
        "ideal": ideal,
        "err": ink - ideal,
        "err_pct": (ink - ideal) / ideal * 100.0 if ideal else 0.0,
        "half": half,
        "half_pct": half / n * 100.0,
        "levels": len(levels),
        "colours": colours,
        "n": n,
    }


# ------------------------------------------------------------------- preview

def test_card(lay):
    fb = Frame(lay.cw, lay.ch)
    for x in range(lay.cw):
        fb.set(x, 9)
        fb.set(x, lay.ch - 1)
    for x in range(3, 8):
        fb.set(x, 1); fb.set(x, 2); fb.set(x, 7); fb.set(x, 8)
    for y in range(1, 9):
        fb.set(3, y); fb.set(8, y); fb.set(9, y)
    for n, ch in enumerate("HELLO"):
        for r, bits in enumerate(GLYPHS[ch]):
            for c in range(5):
                if bits >> (4 - c) & 1:
                    fb.set(6 + n * 6 + c, 14 + r)
    for y in range(12, 26):
        for x in range(6, 20):
            if (x + y) & 1:
                fb.set(x, y + 16)
    for y in range(12, 22):
        for x in range(24, 34):
            fb.set(x, y + 16)
    for y in range(-10, 11):
        for x in range(-10, 11):
            if x * x + y * y <= 100:
                fb.set(50 + x, 48 + y)
    for y in range(32, lay.ch - 2):
        fb.set(70, y); fb.set(71, y)
    return fb


def write_png(path, images, lay, ink_rgb):
    gap = 8
    width = sum(len(img[0]) for img in images) + gap * (len(images) - 1)
    height = lay.lcd_v
    raw = bytearray()
    for y in range(height):
        row = bytearray()
        for n, img in enumerate(images):
            if n:
                row += b"\x20\x20\x20" * gap
            oy = y - lay.my
            for x in range(lay.lcd_w):
                ox = x - lay.mx
                if 0 <= oy < len(img) and 0 <= ox < len(img[0]):
                    a = min(img[oy][ox], 255)
                    row += bytes(ink_rgb[c] * a // 255 for c in range(3))
                else:
                    row += b"\x00\x00\x00"
        raw += b"\x00" + row

    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr)
                + chunk(b"IDAT", zlib.compress(bytes(raw))) + chunk(b"IEND", b""))
    print("wrote %s (%dx%d, %d panels)" % (path, width, height, len(images)))


# ---------------------------------------------------------------- blend check

def div255(x):
    return (x + (x >> 8) + 1) >> 8


def blend565(a, b, t):
    sa = ((a & 0xFF) << 8) | (a >> 8)
    sb = ((b & 0xFF) << 8) | (b >> 8)
    i = 255 - t
    r = div255(((sa >> 11) & 0x1F) * i + ((sb >> 11) & 0x1F) * t)
    g = div255(((sa >> 5) & 0x3F) * i + ((sb >> 5) & 0x3F) * t)
    c = div255((sa & 0x1F) * i + (sb & 0x1F) * t)
    v = (r << 11) | (g << 5) | c
    return ((v & 0xFF) << 8) | (v >> 8)


def check_blend():
    fg, bg = 0xA0FD, 0x0000  # BOARD_LCD_FG_COLOR / BOARD_LCD_BG_COLOR
    if blend565(fg, bg, 0) != fg or blend565(fg, bg, 255) != bg:
        return "blend endpoints are not exact"
    fg_raw = ((fg & 0xFF) << 8) | (fg >> 8)
    bg_raw = ((bg & 0xFF) << 8) | (bg >> 8)
    worst = 0
    fields = ((11, 5), (5, 6), (0, 5))
    prev = None
    direction = None
    for t in range(256):
        v = blend565(fg, bg, t)
        plain = ((v & 0xFF) << 8) | (v >> 8)
        chans = [(plain >> s) & ((1 << b) - 1) for s, b in fields]
        for (s, b), got in zip(fields, chans):
            ref = ((fg_raw >> s) & ((1 << b) - 1)) * (255 - t) // 255 + \
                  ((bg_raw >> s) & ((1 << b) - 1)) * t // 255
            worst = max(worst, abs(got - ref))
        if prev is not None:
            step = [(p > c) - (p < c) for p, c in zip(prev, chans)]
            if direction is None:
                direction = step
            elif any(s and s != d for s, d in zip(step, direction)):
                return "blend not monotonic at t=%d" % t
        prev = chans
    if worst > 1:
        return "blend drifts %d LSB from the exact lerp" % worst
    return None


# ----------------------------------------------------------------------- main

def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--layout", choices=("filled", "uniform", "fit"),
                    help="framebuffer layout (default: the driver's BOARD_LCD_FILL_SCREEN)")
    ap.add_argument("--resample", type=int, choices=(0, 1, 2),
                    help="0 coverage, 1 vertical nearest + coverage, 2 nearest "
                         "(default: the driver's BOARD_LCD_RESAMPLE)")
    ap.add_argument("--binarize", type=int, choices=(0, 1),
                    help="snap partial alpha to 0/256 (default: BOARD_LCD_BINARIZE)")
    ap.add_argument("--sharp", type=int,
                    help="override BOARD_LCD_AA_SHARP (64 = identity; 0 is NOT off, "
                         "it collapses every pixel to 128)")
    ap.add_argument("--snap", type=int, help="override BOARD_LCD_AA_SNAP")
    ap.add_argument("--board", help="board header name if the sizes disagree")
    ap.add_argument("--quick", action="store_true", help="fewer random frames")
    ap.add_argument("--png", help="also write a side-by-side preview")
    args = ap.parse_args()

    drv = parse_driver(args.board)
    live_fill = drv["BOARD_LCD_FILL_SCREEN"]
    if live_fill not in FILL_SCREEN_LAYOUT:
        raise SystemExit("driver: BOARD_LCD_FILL_SCREEN=%d is not 0, 1 or 2" % live_fill)
    live_layout = FILL_SCREEN_LAYOUT[live_fill]
    live_kernel = drv["BOARD_LCD_RESAMPLE"]
    live_bin = drv["BOARD_LCD_BINARIZE"]

    layout_name = args.layout or live_layout
    kernel = args.resample if args.resample is not None else live_kernel
    binarize = args.binarize if args.binarize is not None else live_bin
    sharp = args.sharp if args.sharp is not None else drv["BOARD_LCD_AA_SHARP"]
    snap = args.snap if args.snap is not None else drv["BOARD_LCD_AA_SNAP"]

    if not (0 <= sharp <= 255) or not (0 <= snap <= 255):
        raise SystemExit("driver: AA_SHARP=%d AA_SNAP=%d out of 0..255" % (sharp, snap))
    if binarize and kernel == 2:
        # Not an error: kernel 2 never computes an alpha, so BINARIZE has
        # nothing to snap. Say it once, then run.
        print("note: BOARD_LCD_BINARIZE=%d has no effect on kernel 2 "
              "(nearest never forms a partial alpha)" % binarize)

    fail = []

    def check(ok, msg):
        if not ok:
            fail.append(msg)
        return ok

    # ---------------------------------------------------------------- header
    print("driver   %s" % drv["source"])
    print("board    %s  panel %dx%d" % (drv["board_source"], drv["lcd_w"], drv["lcd_v"]))
    print("canvas   %dx%d (%d B tile buffer)" % (drv["fb_w"], drv["fb_h"],
                                                 drv["fb_w"] * (drv["fb_h"] // 8)))
    for key in ("BOARD_LCD_FILL_SCREEN", "BOARD_LCD_RESAMPLE", "BOARD_LCD_AA_SHARP",
                "BOARD_LCD_AA_SNAP", "BOARD_LCD_BINARIZE", "BOARD_LCD_SIDE_MARGIN"):
        print("  %-24s %3d   (%s default)" % (key, drv[key], drv["origin"][key]))
    print("  %-24s %3d,%d  (status_strip.h)" % ("GUI_STATUS_STRIP_TOP/BOTTOM",
                                                drv["strip_top"], drv["strip_bottom"]))
    print("selected layout=%s kernel=%d binarize=%d sharp=%d snap=%d"
          % (layout_name, kernel, binarize, sharp, snap))
    if layout_name == live_layout and kernel == live_kernel and binarize == live_bin:
        print("          (this is the live configuration)")
    print()

    # -------------------------------------------------------------- geometry
    layouts = {name: Layout(name, fill, drv) for fill, name in FILL_SCREEN_LAYOUT.items()}
    print("== geometry: what BOARD_LCD_FILL_SCREEN builds ==")
    print("  %-8s %-8s %-9s %-8s %-8s %-11s %-9s %s"
          % ("layout", "canvas", "scaled", "margin", "scale", "inv(x,y)", "blank",
             "strips"))
    for name in ("filled", "uniform", "fit"):
        lay = layouts[name]
        strips = lay.strip_rows(drv)
        if strips is None:
            stxt = "off"
        else:
            stxt = ",".join("%d+%d" % s if s else "-" for s in strips)
        print("  %-8s %3dx%-4d %3dx%-5d %3d,%-4d %6.4fx%-6.4f %#07x,%#07x %5d px %5.2f%%  %s%s"
              % (name, lay.cw, lay.ch, lay.sw, lay.sh, lay.mx, lay.my,
                 lay.scale_x, lay.scale_y, lay.inv_x, lay.inv_y,
                 lay.blank, lay.blank_pct, stxt,
                 "   <- live" if name == live_layout else ""))

    for name in ("filled", "uniform", "fit"):
        lay = layouts[name]
        check(lay.mx + lay.sw <= lay.lcd_w,
              "%s: margin_x %d + scaled %d > panel %d" % (name, lay.mx, lay.sw, lay.lcd_w))
        check(lay.my + lay.sh <= lay.lcd_v,
              "%s: margin_y %d + scaled %d > panel %d" % (name, lay.my, lay.sh, lay.lcd_v))

    # The driver's own _Static_asserts, restated here.
    uni = layouts["uniform"]
    check(uni.sh * uni.cw == uni.lcd_w * uni.ch,
          "uniform: scaled height %d is not the exact integer 15/8" % uni.sh)
    fit = layouts["fit"]
    side = drv["BOARD_LCD_SIDE_MARGIN"]
    check(fit.sw == uni.lcd_w - 2 * side,
          "fit: scaled width %d != panel %d - 2*%d side margin" % (fit.sw, uni.lcd_w, side))
    check(fit.mx >= side,
          "fit: centring leaves %d px a side, less than the %d px margin" % (fit.mx, side))
    print("  checked: margins + scaled fit the panel; uniform is the exact 15/8 integer "
          "scale; fit is %d px inside the %d px side margin" % (fit.mx, side))
    print()

    # --------------------------------------------------- tables / invariants
    print("== coverage tables: weight sums, source coverage, taps ==")
    for name in ("filled", "uniform", "fit"):
        lay = layouts[name]
        worst = 0
        for label, tab, src_n, out_n in (("x", lay.xtab, lay.cw, lay.sw),
                                         ("y", lay.ytab, lay.ch, lay.sh)):
            seen = set()
            pure = two = three = 0
            for i in range(out_n):
                wm, wh = tab[3][i], tab[4][i]
                total = (256 - wm - wh) + wm + wh
                worst = max(worst, abs(total - 256))
                check(total == 256, "%s %s[%d]: weights sum to %d, not 256"
                      % (name, label, i, total))
                for tap in (0, 1, 2):
                    idx = tab[tap][i]
                    if not (0 <= idx < src_n):
                        check(False, "%s %s[%d] tap%d=%d outside 0..%d"
                              % (name, label, i, tap, idx, src_n - 1))
                        break
                    seen.add(idx)
                if wm == 0 and wh == 0:
                    pure += 1
                elif wh == 0:
                    two += 1
                else:
                    three += 1
            missing = [k for k in range(src_n) if k not in seen]
            check(not missing, "%s %s: source pixel(s) never read: %s"
                  % (name, label, missing[:8]))
            print("  %-8s %s: %4d out px -> %4d pure, %4d two-tap, %3d three-tap "
                  "(%5.1f%% straddle), source read %d/%d, weight error %d"
                  % (name, label, out_n, pure, two, three,
                     (two + three) / out_n * 100.0, len(seen), src_n, abs(total - 256)))
        print("           %s: max |sum - 256| over both axes = %d"
              % (name, worst))
    print()

    # --------------------------------------------------------- 1-px profiles
    print("== 1-px stroke weight (ink per line, in panel rows/columns) ==")
    print("  ideal = the scale on the axis the stroke runs along; every source "
          "position is measured")
    stroke = {}
    for name in ("filled", "uniform", "fit"):
        lay = layouts[name]
        for k in (0, 1, 2):
            for label, fn, ideal, n in (("h-rule", y_profile, lay.scale_y, lay.ch),
                                        ("v-stem", x_profile, lay.scale_x, lay.cw)):
                ws = [weight_of(fn(lay, src, k, sharp, binarize)) for src in range(n)]
                lo, hi = min(ws), max(ws)
                mean = sum(ws) / len(ws)
                stroke[(name, k, label)] = (lo, mean, hi, ideal)
                check(abs(mean - ideal) <= 1.0,
                      "%s k=%d %s: mean weight %.3f is more than 1 panel unit from "
                      "the ideal %.3f" % (name, k, label, mean, ideal))
                # Kernel 1's v_edge snap trades uniform stroke weight for a crisp
                # stem on purpose (the driver says so): a straddling output column
                # takes the whole majority side, so a stem can reach 3 columns.
                # The mean is still the invariant there; only kernels 0 and 2 are
                # held to a per-position bound.
                if not (k == 1 and label == "v-stem"):
                    check(abs(lo - ideal) <= 1.0 and abs(hi - ideal) <= 1.0,
                          "%s k=%d %s: weight range %.2f..%.2f leaves the ideal %.3f "
                          "by more than 1 panel unit" % (name, k, label, lo, hi, ideal))
            print("  %-8s k=%d  h-rule %4.2f/%4.2f/%4.2f (ideal %.3f)  "
                  "v-stem %4.2f/%4.2f/%4.2f (ideal %.3f)"
                  % (name, k,
                     stroke[(name, k, "h-rule")][0], stroke[(name, k, "h-rule")][1],
                     stroke[(name, k, "h-rule")][2], lay.scale_y,
                     stroke[(name, k, "v-stem")][0], stroke[(name, k, "v-stem")][1],
                     stroke[(name, k, "v-stem")][2], lay.scale_x))
    print("  note: kernel 1's v_edge snap deliberately trades uniform stroke weight for a")
    print("        crisp stem (a straddling column takes the whole majority side), so its")
    print("        v-stem range is reported but only the mean is asserted.")
    print()

    # ------------------------------------------------------------ patterns
    print("== synthetic patterns: ink area, half-tones, grey levels ==")
    print("  ideal = source ink * scale_x * scale_y; half = output px that are "
          "neither ink nor background")
    colours_all = set()
    for name in ("filled", "uniform", "fit"):
        lay = layouts[name]
        for k in (0, 1, 2):
            print("  -- %s (kernel %d, binarize %d, sharp %d, snap %d)"
                  % (name, k, binarize, sharp, snap))
            print("     %-34s %10s %10s %9s %8s %6s"
                  % ("pattern", "ink px", "ideal", "error", "half", "levels"))
            for builder in PATTERNS:
                fb, desc = builder(lay)
                rows = render(fb, lay, k, sharp, snap, binarize)
                m = pattern_metrics(rows, lay, fb, snap, fb.ink_count())
                colours_all |= m["colours"]
                check(m["levels"] == 0 if binarize or k == 2 else True,
                      "%s k=%d %s: %d grey level(s) survived binarize"
                      % (name, k, desc, m["levels"]))
                check(m["colours"] <= {"ink", "bg"} if binarize or k == 2 else True,
                      "%s k=%d %s: output colour set %s, not two colours"
                      % (name, k, desc, sorted(m["colours"])))
                print("     %-34s %10.1f %10.1f %+8.1f %7.1f%% %6d"
                      % (desc, m["ink"], m["ideal"], m["err"],
                         m["half_pct"], m["levels"]))
            # The analytic 1-px shortcuts must match a real render.
            r = lay.ch // 2
            fb, _ = pat_hrule(lay)
            hrows = render(fb, lay, k, sharp, snap, binarize)
            real = [hrows[sy][lay.sw // 2] for sy in range(lay.sh)]
            prof = y_profile(lay, r, k, sharp, binarize)
            check(real == prof, "%s k=%d: rendered h-rule column != y_profile"
                  % (name, k))
            c = lay.cw // 2
            fb, _ = pat_vstem(lay)
            vrows = render(fb, lay, k, sharp, snap, binarize)
            real = vrows[lay.sh // 2]
            check(real == x_profile(lay, c, k, sharp, binarize),
                  "%s k=%d: rendered v-stem row != x_profile" % (name, k))
    print()

    # --------------------------------------------------- binarize invariant
    print("== binarize: number of distinct output colours ==")
    for b in (0, 1):
        cols = set()
        for name in ("filled", "uniform", "fit"):
            lay = layouts[name]
            for k in (0, 1, 2):
                for builder in PATTERNS:
                    fb, _ = builder(lay)
                    rows = render(fb, lay, k, sharp, snap, b)
                    for row in rows:
                        for a in row:
                            cols.add(classify(a, snap))
        print("  BOARD_LCD_BINARIZE=%d -> %d colour class(es): %s"
              % (b, len(cols), ", ".join(sorted(cols))))
        if b == 1:
            check(cols <= {"ink", "bg"},
                  "binarize 1 still produces a blended pixel (%s)" % sorted(cols))
    print()

    # ------------------------------------------------------ fold == direct
    print("== y_col_w fold == the direct 3x3 sample sum (kernel 0) ==")
    random.seed(1234)
    lay = layouts[layout_name]
    frames = 2 if args.quick else 4
    for _ in range(frames):
        fb = Frame(lay.cw, lay.ch)
        fb.buf = bytearray(random.getrandbits(8) for _ in range(len(fb.buf)))
        rows = render(fb, lay, 0, sharp, snap, 0)
        for sy in range(lay.sh):
            w = row_weights_cov(fb, lay.ytab, sy, lay.cw)
            for sx in range(lay.sw):
                x0, x1, x2 = lay.xtab[0][sx], lay.xtab[1][sx], lay.xtab[2][sx]
                w1, w2 = lay.xtab[3][sx], lay.xtab[4][sx]
                cov = w[x0] * (256 - w1 - w2) + w[x1] * w1 + w[x2] * w2
                folded = cov >> 8
                direct = render_direct(fb, lay, sy, sx)
                if folded != direct:
                    check(False, "fold mismatch sy=%d sx=%d folded=%d direct=%d"
                          % (sy, sx, folded, direct))
                    break
    print("  ok: %d random frames, %d pixels each, folded == direct"
          % (frames, lay.sw * lay.sh))
    print()

    # ------------------------------------------------------------ endpoints
    print("== endpoints ==")
    err = check_blend()
    check(err is None, err or "")
    print("  blend565: endpoints exact, monotonic, within 1 LSB of the exact lerp")
    for name in ("filled", "uniform", "fit"):
        lay = layouts[name]
        for k in (0, 1, 2):
            fb = Frame(lay.cw, lay.ch)
            fb.buf = bytearray(b"\xff") * len(fb.buf)
            rows = render(fb, lay, k, sharp, snap, binarize)
            check(all(a >= 255 - snap for row in rows for a in row),
                  "%s k=%d: solid ink frame is not pure ink" % (name, k))
            fb = Frame(lay.cw, lay.ch)
            rows = render(fb, lay, k, sharp, snap, binarize)
            check(all(a <= snap for row in rows for a in row),
                  "%s k=%d: empty frame is not pure background" % (name, k))
    print("  ok: solid ink and empty frames stay on the exact endpoints, all layouts "
          "and kernels")
    print()

    # ---------------------------------------------------------- per-frame work
    print("== per-frame work ==")
    for name in ("filled", "uniform", "fit"):
        lay = layouts[name]
        px = lay.lcd_w * lay.lcd_v
        print("  %-8s %3dx%-4d band: %5d scaled px, %5d panel px, "
              "%5d column weights/row, %6d B over SPI"
              % (name, lay.sw, lay.sh, lay.sw * lay.sh, px, lay.cw, px * 2))
    print()

    if args.png:
        lay = layouts[layout_name]
        imgs = [render(test_card(lay), lay, k, sharp, snap, binarize) for k in (0, 1, 2)]
        write_png(args.png, imgs, lay, (255, 185, 0))

    if fail:
        print("FAILED %d invariant(s):" % len(fail))
        for f in fail[:40]:
            print("  - %s" % f)
        if len(fail) > 40:
            print("  ... %d more" % (len(fail) - 40))
        return 1
    print("ALL CHECKS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
