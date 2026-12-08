#!/usr/bin/env python3
"""Render an 80x25 VGA text-mode screen dump as a PNG.

The boot manager's install/verify screens and its 80x25 fallback run in VGA
text mode, so there is no framebuffer to photograph: the screen is 2,000 cells
of character + attribute at physical 0xB8000.  The capture rig reads those
4,000 bytes with the patched Bochs (`BX_VGA_RGB` + `BX_VGA_GEOM=80x25x16,0xB8000`
- the hook is a physical-memory read, so the file is the live text buffer, not
a redraw), and this tool decodes it into the picture the VGA adapter displays:

  * glyphs: the emulator's own text-mode font, `bx_vgafont` in Bochs'
    `gui/font/vga.bitmap.h` (8x16, one byte per scanline, bit 0 = leftmost
    pixel - the same table Bochs' rfb/sdl/win32 displays blit, after the bit
    reversal those displays do);
  * cells: VGA 80x25 mode 3 uses 9x16 cells (eight glyph columns plus the
    ninth gap column), so the full screen is 720x400, matching the adapter;
  * colours: the standard 16-entry VGA palette, foreground = attribute & 0x0F,
    background = (attribute >> 4) & 0x07; the blink bit is ignored because a
    still frame cannot show it;
  * scale: 2x by default (1440x800 for 80x25), nearest-neighbour.

This is a decoder of real emulated screen state, not a drawing: every cell in
the PNG comes from the run's dump, and the only choice made here is the font
and the integer scale.  The provenance note for each committed image states
that it is a rendered text-mode screen, not a framebuffer read.

Usage:
    python tools/text_screen_png.py screen.bin out.png [--scale 2]
        [--font <path to Bochs gui/font/vga.bitmap.h>]
        [--raw-dump <path to keep the 4,000-byte dump>]

The font defaults to ``../../edkenv/Bochs/bochs/gui/font/vga.bitmap.h`` relative
to the repository root (the workspace layout the capture script documents), and
can be overridden with ``--font`` or ``$BX_FONT_HEADER``.

SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
SPDX-License-Identifier: BSD-2-Clause-Patent
"""

from __future__ import annotations

import argparse
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from raw2png import write_png  # noqa: E402  (same directory, no package)

WIDTH = 80
HEIGHT = 25
CELL_BYTES = 2
# VGA 80x25 (mode 3) uses 9x16 character cells: eight glyph columns and the
# ninth gap column.  The 720x400 screen is this many pixels wide.
CELL_COLUMNS = 9

# The standard 16-colour VGA/CGA palette (6-bit DAC values expanded to 8 bits).
PALETTE = [
    (0x00, 0x00, 0x00),  # 0 black
    (0x00, 0x00, 0xAA),  # 1 blue
    (0x00, 0xAA, 0x00),  # 2 green
    (0x00, 0xAA, 0xAA),  # 3 cyan
    (0xAA, 0x00, 0x00),  # 4 red
    (0xAA, 0x00, 0xAA),  # 5 magenta
    (0xAA, 0x55, 0x00),  # 6 brown
    (0xAA, 0xAA, 0xAA),  # 7 light grey
    (0x55, 0x55, 0x55),  # 8 dark grey
    (0x55, 0x55, 0xFF),  # 9 bright blue
    (0x55, 0xFF, 0x55),  # 10 bright green
    (0x55, 0xFF, 0xFF),  # 11 bright cyan
    (0xFF, 0x55, 0x55),  # 12 bright red
    (0xFF, 0x55, 0xFF),  # 13 bright magenta
    (0xFF, 0xFF, 0x55),  # 14 yellow
    (0xFF, 0xFF, 0xFF),  # 15 white
]

FONT_DEFAULT = os.path.normpath(
    os.path.join(
        os.path.dirname(os.path.abspath(__file__)),
        "..", "..", "..", "edkenv", "Bochs", "bochs", "gui", "font",
        "vga.bitmap.h",
    )
)

ENTRY = re.compile(r"\{\{\s*((?:0x[0-9A-Fa-f]{2}\s*,\s*){15}0x[0-9A-Fa-f]{2})\s*\}\}")


def load_font(path: str) -> list[bytes]:
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        text = handle.read()
    rows = ENTRY.findall(text)
    if len(rows) != 256:
        raise SystemExit(
            "%s: expected 256 bx_vgafont entries, found %d" % (path, len(rows))
        )
    font = []
    for row in rows:
        values = [int(value, 16) for value in re.findall(r"0x([0-9A-Fa-f]{2})", row)]
        font.append(bytes(values))
    return font


def render(data: bytes, font: list[bytes], scale: int):
    if len(data) < WIDTH * HEIGHT * CELL_BYTES:
        raise SystemExit(
            "screen dump is %d bytes, expected %d (80x25 char+attr)"
            % (len(data), WIDTH * HEIGHT * CELL_BYTES)
        )

    rows = []
    for row in range(HEIGHT):
        # One scanline band of the text row: 16 glyph lines, each repeated
        # `scale` times vertically, with every pixel repeated horizontally.
        for line in range(16):
            pixels = bytearray()
            for col in range(WIDTH):
                offset = (row * WIDTH + col) * CELL_BYTES
                char = data[offset]
                attr = data[offset + 1]
                fg = PALETTE[attr & 0x0F]
                bg = PALETTE[(attr >> 4) & 0x07]
                bits = font[char][line]
                # Bochs' vga.bitmap.h stores the leftmost pixel in bit 0 (the
                # rfb/sdl displays reverse each byte before blitting), so walk
                # the bits low to high.
                for bit in range(8):
                    pixels.extend(fg if (bits >> bit) & 1 else bg)
                # The ninth VGA column is the inter-character gap.
                pixels.extend(bg)
            line_bytes = bytes(pixels)
            line_bytes = b"".join(
                line_bytes[offset:offset + 3] * scale
                for offset in range(0, len(line_bytes), 3)
            )
            for _ in range(scale):
                rows.append(line_bytes)

    return rows


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("screen", help="4,000-byte 0xB8000 dump")
    parser.add_argument("png", help="output PNG")
    parser.add_argument("--scale", type=int, default=2)
    parser.add_argument(
        "--font",
        default=os.environ.get("BX_FONT_HEADER", FONT_DEFAULT),
        help="Bochs gui/font/vga.bitmap.h",
    )
    parser.add_argument(
        "--raw-dump",
        default="",
        help="also save the 4,000-byte dump here (default: beside the PNG)",
    )
    args = parser.parse_args(argv)

    if args.scale < 1:
        raise SystemExit("--scale must be >= 1")
    if not os.path.isfile(args.font):
        raise SystemExit(
            "font header not found: %s (pass --font or set $BX_FONT_HEADER)"
            % args.font
        )

    with open(args.screen, "rb") as handle:
        data = handle.read()
    font = load_font(args.font)
    rows = render(data, font, args.scale)
    write_png(args.png, WIDTH * CELL_COLUMNS * args.scale, HEIGHT * 16 * args.scale, rows)

    raw = args.raw_dump or (os.path.splitext(args.png)[0] + ".text.bin")
    if os.path.normpath(raw) != os.path.normpath(args.screen):
        with open(raw, "wb") as handle:
            handle.write(data)

    print(
        "wrote %s (%dx%d, %dx glyphs, %d cells, from %d bytes)"
        % (
            args.png,
            WIDTH * CELL_COLUMNS * args.scale,
            HEIGHT * 16 * args.scale,
            args.scale,
            WIDTH * HEIGHT,
            len(data),
        )
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
