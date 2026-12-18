# Display Test

Measuring patterns for the 128x64 -> 240x135 display path on the
m5stack_cardputer_adv (ST7789V2, 240x135). Every pixel is drawn on the normal
Flipper 128x64 canvas; the panel sees whatever the display HAL resamples it
into. Nothing is loaded from the file system, so the .fap runs straight off the
SD card with no assets to copy.

The first four patterns measure the **filled** layout (`BOARD_LCD_FILL_SCREEN 1`,
`SCALED_WIDTH 240`, `SCALED_HEIGHT 135`, `MARGIN_X 0`, `MARGIN_Y 0`), which is
the layout that looks wrong. They exist because of one asymmetry:

| Axis | Scale | Exact? | What that means |
|------|-------|--------|-----------------|
| X | 240/128 = 15/8 = 1.875 | yes | 8 source px is exactly 15 panel px, every source column lands on the same phase forever |
| Y | 135/64 = 2.109375 | no (period 135) | 8 source px is 16.875 panel px, so the vertical phase walks and only realigns every 135 panel rows |

So a 1-px horizontal rule cannot land on a whole number of panel rows. Every
rule covers 2.109 panel rows and *must be resampled identically*. That equality
is what the `rules` and `stems` patterns check, and it is the thing a phone
photo can actually show.

The app **cannot read the driver**. It has no channel to the resampler, the
layout, or the panel. Nothing here measures a panel pixel — the geometry is
labelled in *source canvas pixels* (what this file draws) and the expected panel
scale is written down as a manual expectation only. That is why pattern 1 is a
text screen that says so.

## Controls

- Any key: next pattern (nav keys and printable keyboard keys both advance).
- Hold Back (Del/Esc): exit.

## Patterns

Step 1 is the expectations screen, steps 2-5 are the measuring patterns, steps
6-14 are the original coverage/geometry set.

| Step | Pattern | Source geometry (what is drawn) | What it measures |
|------|---------|---------------------------------|------------------|
| 1 | `mode` | 8 lines of text | the expected layout, stated as a manual label |
| 2 | `rules` | frame; 1-px rules at y = 0,8,...,56; 1-px stems at x = 8,16,...,120; band number in the left column | vertical phase, rule thickness, per-axis cell shape |
| 3 | `stems` | 8 bands of 21 stroke-only 5x7 glyphs at 6-px pitch | stroke weight, counted in panel pixels |
| 4 | `axes` | 128-px horizontal at y=8; 64-px horizontal at y=24; 64-px vertical at x=112; 32x32 square at (68,30) | the 12.5% stretch, as a length ratio and as a shape |
| 5 | `ruler` | dots every 8 source px: 16 columns, 7 rows | exact scale on each axis, by counting dots |
| 6 | `frame` | 1-px border, 9x9 blocks flush in all four corners, ticks every 16 px on every edge | panel coverage, margins, clip |
| 7 | `circle` | centred ring r=28, full-width and full-height crosshair, centre dot | aspect ratio from a round shape |
| 8 | `grid` | 1-px lines on an 8-px pitch inside a 1-px border | stroke weight and phase without labels |
| 9 | `checker` | 64x32 1-px checkerboard at (32,16), framed | filter quality: stable grey vs crawling waves |
| 10 | `text` | 5x7 alphabet + digits in 3 rows, FontBigNumbers digits in 2 rows | orientation, mirroring, colour order |
| 11 | `fill-ink` | every canvas pixel set | full-panel coverage from 0,0 to 239,134 |
| 12 | `fill-background` | no canvas pixel set | full-panel clear |
| 13 | `fill-left` | left half set, right half clear | horizontal flush boundary |
| 14 | `fill-top` | top half set, bottom half clear | vertical flush boundary |

Steps 11-14 are the second screen: a fill cycle that alternates the two extreme
frames (and two split frames) so any pixel the commit fails to write stays
visible as a stale band.

## The two correct layouts

Every pattern has two "correct" answers, and they look different. Decide which
layout the firmware is actually running first, then judge the pattern against
that column.

- **FILLED** — `BOARD_LCD_FILL_SCREEN 1`. 240x135 with no bars. X 1.875,
  Y 2.109. Every source pixel is used; the cost is a 12.5% vertical stretch.
- **ASPECT-TRUE** — uniform 15/8 on both axes (`BOARD_LCD_FILL_SCREEN 2`).
  240x120 centred, 7 background rows above and 8 below. No stretch, visible
  bars. (Layout 0, the 232x116 aspect-fit inside the 4-px side margins, is a
  third answer: bars top/bottom *and* a 4-px margin each side.)

## Diagnosis table

| Pattern | Correct FILLED (240x135) | Correct ASPECT-TRUE (240x120) | Distinguishes |
|---------|--------------------------|-------------------------------|---------------|
| `rules` | All 8 rules identical: each one 2 solid panel rows plus the *same* faint remainder (= 2.109 px). Gaps identical between rules (~14.8 px of background). Stems exactly 15 panel px apart. Cells are 15 wide x 16.9 tall. Numbered bands agree with what you count. | Rules exactly 15 panel rows apart, alternating 2 and 1 rows of ink but in a fixed repeating cadence. Stems 15 px apart. Cells are 15 x 15 — square. | **vertical phase wrong** vs correct fill |
| `stems` | Every stem ~1.9 px wide (2 solid + faint edge), every bar ~2.1 px tall. Strokes are clearly *thinner* than the gaps. Glyph cell ~9.4 x 14.8 px. All 168 glyphs carry the same weight. | Stems and bars both 1.875 px. Glyph cell ~9.4 x 13.1 px: the same weight in both axes, glyphs squarer. | **AA too soft** and **glyph weight doubled** |
| `axes` | V64 (135 px) is visibly **12.5% longer** than H64 (120 px). The 32x32 square is a rectangle **taller than wide** (60 x 67.5). H128 spans the full 240. | V64 and H64 are **exactly equal** (both 120 px). The 32x32 square is a **true square** (60 x 60). | **the stretch itself is the only problem** vs everything else |
| `ruler` | 16 dots across and 7 down; centres 15 px apart across, 16.9 px apart down. The dot lattice is taller than wide. | 16 across, 7 down, centres 15 px apart on **both** axes: a square lattice. | exact per-axis scale |
| `frame` | Border flush at all four panel edges, no bar anywhere. Corner blocks fully visible, not clipped. Ticks 30 px apart across, 33.8 px apart down. | Border flush left and right; background bands of 7 rows above and 8 below the picture. Ticks 30 px apart on both axes. | layout, margin/coverage maths |
| `circle` | A **tall ellipse**: 2.109/1.875 = 1.125, i.e. 12.5% taller than wide. | A **round circle**. | the stretch, read from a shape instead of a length |
| `grid` | Tall cells (15 x 16.9), uniform 1-px stroke weight. | Square cells (15 x 15), uniform weight. | same as `rules`, without labels |
| `checker` | A stable grey field, fixed to the panel. It must **not** change when you press a key and come back. | A stable grey field of a slightly different texture (different tap geometry). | filter quality, not layout |
| `text` | Letters 12.5% taller than they are wide. Upright, not mirrored. | Letters at their designed 5x7 proportion. Upright, not mirrored. | orientation, colour order |
| `fill-ink` | The **whole panel** is ink, edge to edge, no bar. | A 240x120 ink field with a background band of 7 rows above it and 8 rows below. | layout probe: any bar here means the layout is not filled |
| `fill-background` | The whole panel is background. | The whole panel is background. | stale pixels |
| `fill-left` / `fill-top` | The split lands exactly on the panel half (120 and 67/68). Any stale band sits beside the boundary. | Same, but the vertical split sits inside the 120-row band, with the bars above/below it. | which region a partial flush dropped |

## Symptom -> cause

| What you see on the device | What it means |
|---------------------------|---------------|
| `rules`: some rules read 2 solid panel rows, neighbours read 3; gaps alternate 16 and 17 with no fixed cadence; numbered bands disagree with the count | **vertical phase wrong.** The per-row coverage tables do not agree with the panel row phase at 135/64. This is a scaler bug, not a layout choice. |
| `rules` / `grid`: every line is uniform, but each reads 3 rows of mid-grey instead of 2 solid rows; the `stems` glyphs bloom 1-2 px wider with soft edges; hard edges smear | **AA too soft.** Edge coverages are not being pushed to the endpoints. The scale is right, only the contrast push is weak. |
| `stems` / `text`: strokes read ~4 panel px with 1-px gaps; glyphs look bold; stroke width alternates 2 and 4 px from one stem to the next | **glyph weight doubled.** Source pixels are being splatted into whole panel pixels instead of blended by coverage (nearest-neighbour / one-tap). |
| Everything is uniform, crisp, correct stroke weight — but `axes` shows V64 longer than H64 and the 32x32 box taller than wide, and `circle` is an ellipse | **the stretch itself is the only problem.** The resampler is fine; the 135/64 vertical scale is the defect. No filter change fixes it — only the layout choice does. |
| `fill-*`: a bar or band survives from the previous frame | the commit does not repaint the whole panel. The split fills show which half and which edge. |
| `text` mirrored or upside down | MADCTL mirror/swap bits, not the app. Compare with the loader menu. |
| Background tinted, or ink/background reversed | `invert_color` or the RGB/BGR element order. The fill frames make this obvious. |
| A band on one side only, picture shifted off centre | the ST7789 gap is applied on one axis only (or 40/53 are swapped). The frame ticks are asymmetric in the same direction. |

Notes:

- In dark mode the canvas inverts ink and background at draw time, so
  `fill-ink` shows the theme's background colour and `fill-background` shows its
  ink colour. The geometry diagnostics are unaffected.
- `FontBigNumbers` in this firmware is a digits-only face, so the large font row
  carries digits only; the full alphabet is on the 5x7 rows above it.
- The HAL ships with `BOARD_LCD_AA_SHARP 96` and `BOARD_LCD_AA_SNAP 12`. At
  15/8 a 1-px edge can only take the seven levels k/8, so none of them is inside
  the snap window and a correct render leaves all seven alone: the "AA too soft"
  row above describes a build where the push is weaker than that, and it shows
  as edges that never reach full ink.
- The `stems` rows hold 5x7 glyphs made of straight strokes only, so there are
  no curves to blur and every lit pixel is a countable stem or bar.

## Build

The FAP build entry point is `buildFap.sh` at the repo root. It compiles this
directory directly and links against the firmware build dir; no CMakeLists and
no `fam_config.py` entry are needed for an SD-card FAP (the firmware build tree
is only involved for apps embedded into the image).

From Git Bash on Windows, with the ESP-IDF 5.4.1 toolchain available:

```bash
export IDF_PATH=/d/Espressif/frameworks/esp-idf-v5.4.1
export PATH="/d/Espressif/tools/xtensa-esp-elf/esp-14.2.0_20241119/xtensa-esp-elf/bin:$PATH"
bash buildFap.sh applications_user/display_test
```

Output: `build_cardputer_adv/fap/display_test.fap`.

## Install

Copy the .fap to the SD card:

```
/ext/apps/Tools/display_test.fap
```

On the card that is `apps/Tools/display_test.fap` from the SD root. Then open
Applications -> Tools -> Display Test on the device.
