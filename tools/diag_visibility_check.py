#!/usr/bin/env python3
"""Assert that the [D] diagnostics page reached the surface the MENU uses.

The `diagauto` Bochs arm opens the `D` screen with no keyboard and asserts the
COM1 marker stream (`diag-screen line=...`, `diag-autotest PASS`).  Those
markers prove the SCREEN MODEL was built and paged; they do not prove the
pixels were painted where the operator is looking.  The page used to call
Sse42HvBootGfxEnd() first and paint the 80x25 text buffer, so on a board whose
menu is drawn on the VBE framebuffer every row went to a buffer nothing
scanned out - and the arm still passed.

This check reads the framebuffer the menu paints on (a test build's
SSE42HV_BOOTMENU_SCREENSHOT copy, captured by Bochs' BX_VGA_RGB/BX_VGA_GEOM
camera at 0x20000000) and asserts the page's own marks are present:

  * the header band InstallPaintGfx() fills across the top is 0x8B1A1A;
  * the header text row is not blank;
  * body rows carry text (the [D] page is mostly indented lines: the
    "only draw rows whose first character is a space" bug skipped them,
    so a page that paints only its headings must fail this count);
  * the blue key-hint band (0x0000A0) is present at the row the page's own
    layout derives for THIS frame height.

Every coordinate is derived, not hard-coded.  The painter in
`hw/release/bootmenu/Sse42HvBootMenu.c` (`InstallPaintGfx`, and the constants
it shares with the menu) lays the 25-row page out as:

    Top          = 6
    Scale16      = min(height * 65536 / (44 * 21), 0x9999)
    Line         = ceil(21 * Scale16 / 65536), at least 8
    header       = rows 0 .. (2 * Line + Top - 1)
    page row r   = rows (Top + r * Line) .. (Top + (r + 1) * Line - 1)
    key band     = page row 22 (ROW_STATUS), filled from (Top + 22 * Line - 1)
    key centre   = Top + 22 * Line + Line / 2 - 1

The 21 is the HelvB14 body cell height (`Sse42HvBootGfx.h`), 44 is the
rows-per-screen denominator in `BootMenuBodyScale()`, 0x9999 is
`SSE42HV_BOOT_SCALE_MIN`, and 22 is `ROW_STATUS`.  The old version sampled
`width // 2, 410`, the 1024x768 key band's centre.  At 800x600 the same page
puts the band at rows 313..326, so the hard-coded row read black and reported
"the key-hint band is missing" - a geometry artefact, not a missing band.

The key band is therefore checked twice: against the coordinate the frame
height derives, and against the colour actually present.  If it is not where
the layout says, the failure names the frame resolution and both coordinates
(the derived one and the nearest blue run found), so it cannot be misread as
"the band is missing" when the check looked in the wrong row.

Usage:

    python tools/diag_visibility_check.py frame.bin --width 1024 --height 768
    python tools/diag_visibility_check.py frame.bin --width 800 --height 600
    python tools/diag_visibility_check.py menu-frame.bin --expect menu

Exit code 0 = the diagnostics page is on the menu's surface, 1 = it is not
(the frame looks like the menu, or the page is blank).

SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
SPDX-License-Identifier: BSD-2-Clause-Patent
"""

from __future__ import annotations

import argparse
import struct
import sys
from dataclasses import dataclass

HEADER_BAND = 0x8B1A1A
KEY_BAND = 0x0000A0
BLACK = 0x000000

#
# The page's own layout constants (see the module docstring).  Keep these in
# step with hw/release/bootmenu if the painter changes; the check asserts the
# same arithmetic the painter performs, not a captured row number.
#
PAGE_TOP = 6                 # InstallPaintGfx(): Top = 6
PAGE_ROWS = 25               # MENU_ROWS
KEY_ROW = 22                 # ROW_STATUS = ROW_KEYS + 2
HEADER_ROWS = 2              # header fill height = 2 * Line + Top
BODY_CELL_HEIGHT = 21        # HelvB14 cell height (Sse42HvBootGfx.h)
SCALE_DENOMINATOR = 44 * BODY_CELL_HEIGHT   # BootMenuBodyScale(): height / 44 / cell
SCALE_MIN = 0x00009999       # SSE42HV_BOOT_SCALE_MIN
MIN_LINE_HEIGHT = 8          # InstallPaintGfx(): if (Line < 8) Line = 8;
BAND_SAMPLE_STEP = 4         # pixel every 4 columns is enough for a band
BAND_FRACTION = 0.5          # a "band row" is >= 50% the band colour
TEXT_SAMPLE_STEP = 2


@dataclass(frozen=True)
class Layout:
    width: int
    height: int
    scale16: int
    line: int
    top: int
    header_first: int
    header_last: int
    key_first: int
    key_last: int

    @property
    def key_centre(self) -> int:
        return self.key_first + self.line // 2

    @property
    def scale(self) -> float:
        return self.scale16 / 65536.0


def derive_layout(width: int, height: int) -> Layout:
    """Reproduce InstallPaintGfx()'s geometry for a `height`-pixel mode."""
    scale16 = (height << 16) // SCALE_DENOMINATOR
    if scale16 < SCALE_MIN:
        scale16 = SCALE_MIN

    line = (BODY_CELL_HEIGHT * scale16 + 0xFFFF) >> 16
    if line < MIN_LINE_HEIGHT:
        line = MIN_LINE_HEIGHT

    top = PAGE_TOP
    if (top + PAGE_ROWS * line) > height:
        line = (height - top) // PAGE_ROWS
        if line < MIN_LINE_HEIGHT:
            line = MIN_LINE_HEIGHT

    header_last = min(height, top + HEADER_ROWS * line) - 1
    key_first = min(height - 1, top + KEY_ROW * line - 1)
    key_last = min(height - 1, key_first + line - 1)
    return Layout(width, height, scale16, line, top,
                  0, header_last, key_first, key_last)


def load_frame(path: str, width: int, height: int) -> bytes:
    with open(path, "rb") as handle:
        data = handle.read()
    expected = width * height * 4
    if len(data) != expected:
        raise SystemExit("frame %s is %d bytes, expected %d (%dx%d x32); "
                         "check --width/--height against the mode the capture "
                         "reported" % (path, len(data), expected, width, height))
    return data


def pixel(data: bytes, width: int, x: int, y: int) -> int:
    offset = (y * width + x) * 4
    value = struct.unpack_from("<I", data, offset)[0]
    return value & 0xFFFFFF


def row_fraction(data: bytes, width: int, y: int, colour: int) -> float:
    """Fraction of sampled pixels in row `y` that are exactly `colour`."""
    samples = 0
    matches = 0
    for x in range(0, width, BAND_SAMPLE_STEP):
        samples += 1
        if pixel(data, width, x, y) == colour:
            matches += 1
    return matches / samples if samples else 0.0


def band_rows(data: bytes, width: int, height: int, colour: int,
              first: int, last: int) -> list:
    """Rows in [first, last] that are at least half `colour`."""
    first = max(0, first)
    last = min(height - 1, last)
    return [y for y in range(first, last + 1)
            if row_fraction(data, width, y, colour) >= BAND_FRACTION]


def text_ink(data: bytes, width: int, y: int) -> int:
    """Sampled pixels in row `y` that are neither black nor a band colour."""
    count = 0
    for x in range(0, width, TEXT_SAMPLE_STEP):
        value = pixel(data, width, x, y)
        if value not in (BLACK, HEADER_BAND, KEY_BAND):
            count += 1
    return count


def page_row_has_text(data: bytes, layout: Layout, row: int) -> bool:
    y0 = layout.top + row * layout.line
    y1 = min(layout.height, y0 + layout.line)
    for y in range(y0, y1):
        if text_ink(data, layout.width, y) > 2:
            return True
    return False


def scanline_rows_with_text(data: bytes, layout: Layout) -> int:
    return sum(1 for y in range(0, layout.height, 4)
               if text_ink(data, layout.width, y) > 2)


def describe_rows(rows: list) -> str:
    return ", ".join("y=%d" % y for y in rows)


def check_frame(data: bytes, width: int, height: int, expect: str,
                min_text_rows: int) -> int:
    layout = derive_layout(width, height)

    header_row = min(2, height - 1)
    header_fraction = row_fraction(data, width, header_row, HEADER_BAND)
    header_ok = header_fraction >= BAND_FRACTION

    key_expected = band_rows(data, width, height, KEY_BAND,
                             layout.key_first, layout.key_last)
    key_ok = len(key_expected) >= max(1, layout.line // 2)
    key_nearest = [] if key_ok else band_rows(data, width, height, KEY_BAND,
                                              0, height - 1)

    text_rows = sum(1 for row in range(PAGE_ROWS)
                    if page_row_has_text(data, layout, row))
    text_ok = text_rows >= min_text_rows

    print("frame      : (%dx%d)" % (width, height))
    print("layout     : body scale=%.3f (%d/65536), line=%d px, page top=%d, "
          "header rows 0..%d, key row %d -> rows %d..%d (centre y=%d)"
          % (layout.scale, layout.scale16, layout.line, layout.top,
             layout.header_last, KEY_ROW, layout.key_first, layout.key_last,
             layout.key_centre))
    print("header band: 0x%06X on %d/%d samples of row %d (expected 0x%06X)"
          % (pixel(data, width, min(2, width - 1), header_row),
             0 if header_fraction == 0 else int(round(header_fraction * len(range(0, width, BAND_SAMPLE_STEP)))),
             len(range(0, width, BAND_SAMPLE_STEP)), header_row, HEADER_BAND))
    if key_ok:
        print("key band   : 0x%06X on rows %s (derived rows %d..%d, centre %d)"
              % (KEY_BAND, describe_rows(key_expected), layout.key_first,
                 layout.key_last, layout.key_centre))
    elif key_nearest:
        print("key band   : 0x%06X found only on rows %s, NOT the derived "
              "rows %d..%d (centre %d)"
              % (KEY_BAND, describe_rows(key_nearest), layout.key_first,
                 layout.key_last, layout.key_centre))
    else:
        print("key band   : no 0x%06X band anywhere (derived rows %d..%d, "
              "centre %d)" % (KEY_BAND, layout.key_first, layout.key_last,
                              layout.key_centre))
    print("text rows  : %d of %d page rows carry text (%d sampled scanlines)"
          % (text_rows, PAGE_ROWS, scanline_rows_with_text(data, layout)))

    if expect == "menu":
        #
        # A/B baseline: the frame must NOT be the diagnostics page.  The menu
        # has no red header band; if it does, the "before" arm failed to
        # reproduce the defect and the comparison proves nothing.
        #
        if header_ok:
            print("FAIL: this %dx%d frame IS the diagnostics page (0x%06X "
                  "across the derived header rows 0..%d); not a 'before' "
                  "frame" % (width, height, HEADER_BAND, layout.header_last))
            return 1
        print("PASS: no diagnostics header band at %dx%d; this is the "
              "menu/surface baseline" % (width, height))
        return 0

    failures = []
    if not header_ok:
        failures.append(
            "the diagnostics header band (0x%06X) is not across the top of "
            "this %dx%d frame: the page's layout derives header rows 0..%d "
            "(body line height %d px, page top %d), and row %d is only %.0f%% "
            "the band colour"
            % (HEADER_BAND, width, height, layout.header_last, layout.line,
               layout.top, header_row, header_fraction * 100.0))
    if not text_ok:
        failures.append(
            "only %d of %d page rows carry text at %dx%d (need >= %d): the "
            "page's layout derives body line height %d px and page top %d, so "
            "the page is blank or only its unindented headings were drawn"
            % (text_rows, PAGE_ROWS, width, height, min_text_rows,
               layout.line, layout.top))
    if not key_ok:
        message = (
            "the key-hint band (0x%06X) is missing at the coordinate this "
            "%dx%d frame derives: body line height %d px (scale %.3f), key "
            "row %d -> rows %d..%d (centre y=%d)"
            % (KEY_BAND, width, height, layout.line, layout.scale, KEY_ROW,
               layout.key_first, layout.key_last, layout.key_centre))
        if key_nearest:
            message += ("; the nearest 0x%06X band is at %s, so this is a "
                        "position mismatch, not a missing band"
                        % (KEY_BAND, describe_rows(key_nearest)))
        else:
            message += ("; no 0x%06X band was found on any row of the frame, "
                        "so the page really did not paint one" % KEY_BAND)
        failures.append(message)

    if failures:
        for line in failures:
            print("FAIL: " + line)
        return 1

    print("PASS: the [D] page is painted on the menu's own framebuffer "
          "(geometry derived for %dx%d)" % (width, height))
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("frame",
                        help="raw 0x00RRGGBB frame from the Bochs RAM camera")
    parser.add_argument("--width", type=int, default=1024)
    parser.add_argument("--height", type=int, default=768)
    parser.add_argument("--min-text-rows", type=int, default=5,
                        help="page rows with text the page must show "
                             "(default 5)")
    parser.add_argument("--expect", choices=("diag", "menu"), default="diag",
                        help="'diag' asserts the [D] page; 'menu' only "
                             "asserts the frame is not the diagnostics page "
                             "(the A/B baseline)")
    args = parser.parse_args()

    data = load_frame(args.frame, args.width, args.height)
    return check_frame(data, args.width, args.height, args.expect,
                       args.min_text_rows)


if __name__ == "__main__":
    sys.exit(main())
