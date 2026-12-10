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
    "only draw rows whose first character is not a space" bug skipped them,
    so a page that paints only its headings must fail this count);
  * the blue key-hint band (0x0000A0) is present.

Usage:

    python tools/diag_visibility_check.py frame.bin --width 1024 --height 768

Exit code 0 = the diagnostics page is on the menu's surface, 1 = it is not
(the frame looks like the menu, or the page is blank).

SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
SPDX-License-Identifier: BSD-2-Clause-Patent
"""

from __future__ import annotations

import argparse
import struct
import sys

HEADER_BAND = 0x8B1A1A
KEY_BAND = 0x0000A0


def load_frame(path, width, height):
    with open(path, "rb") as handle:
        data = handle.read()
    expected = width * height * 4
    if len(data) != expected:
        raise SystemExit("frame is %d bytes, expected %d (%dx%d x32)"
                         % (len(data), expected, width, height))
    return data


def pixel(data, width, x, y):
    offset = (y * width + x) * 4
    value = struct.unpack_from("<I", data, offset)[0]
    return value & 0xFFFFFF


def row_has_text(data, width, height, y):
    """TRUE when the row holds at least one pixel that is neither black nor a
    band colour (i.e. something was drawn on it)."""
    count = 0
    for x in range(0, width, 2):
        value = pixel(data, width, x, y)
        if value not in (0x000000, HEADER_BAND, KEY_BAND):
            count += 1
    return count


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("frame", help="raw 0x00RRGGBB frame from the Bochs RAM camera")
    parser.add_argument("--width", type=int, default=1024)
    parser.add_argument("--height", type=int, default=768)
    parser.add_argument("--min-text-rows", type=int, default=5,
                        help="rows with text the page must show (default 5)")
    parser.add_argument("--expect", choices=("diag", "menu"), default="diag",
                        help="'diag' asserts the [D] page; 'menu' only asserts "
                             "the frame is not the diagnostics page (the A/B baseline)")
    args = parser.parse_args()

    data = load_frame(args.frame, args.width, args.height)

    header = pixel(data, args.width, 2, 2)
    band = pixel(data, args.width, args.width // 2, 410)  # key band, 25-row layout
    text_rows = [y for y in range(0, args.height, 4) if row_has_text(data, args.width, args.height, y) > 2]

    print("frame      : %s (%dx%d)" % (args.frame, args.width, args.height))
    print("header band: 0x%06X (diag band 0x%06X)" % (header, HEADER_BAND))
    print("key band   : 0x%06X (diag band 0x%06X)" % (band, KEY_BAND))
    print("text rows  : %d" % len(text_rows))

    if args.expect == "menu":
        #
        # A/B baseline: the frame must NOT be the diagnostics page.  The menu
        # has no red header band; if it does, the "before" arm failed to
        # reproduce the defect and the comparison proves nothing.
        #
        if header == HEADER_BAND:
            print("FAIL: this frame IS the diagnostics page; not a 'before' frame")
            return 1
        print("PASS: no diagnostics header band; this is the menu/surface baseline")
        return 0

    failures = []
    if header != HEADER_BAND:
        failures.append("the diagnostics header band (0x%06X) is not on this surface"
                        % HEADER_BAND)
    if len(text_rows) < args.min_text_rows:
        failures.append("only %d rows carry text (need >= %d): the page is blank "
                        "or only its unindented headings were drawn"
                        % (len(text_rows), args.min_text_rows))
    if band != KEY_BAND:
        failures.append("the key-hint band (0x%06X) is missing" % KEY_BAND)

    if failures:
        for line in failures:
            print("FAIL: " + line)
        return 1

    print("PASS: the [D] page is painted on the menu's own framebuffer")
    return 0


if __name__ == "__main__":
    sys.exit(main())
