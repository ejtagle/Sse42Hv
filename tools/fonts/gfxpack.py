#!/usr/bin/env python3
"""gfxpack.py - regenerate and verify the GfxPack font blobs.

Two jobs, both host-side and both deterministic:

  import   Run the author's packer (hw/fonts/gfxpack, originally bmp_import) on
           the supplied font sources and rewrite the committed C headers in
           hw/fonts/data.  The packer is the authority: this script does not
           re-encode anything, it only wraps the packer's byte stream into the
           EDK2-style header the firmware includes.

  verify   The round trip.  For every face it
             1. parses the ORIGINAL .fon / u8glib .h source into glyph bitmaps
                (an implementation independent of the packer and the decoder),
             2. re-runs the packer and requires its output to be byte-identical
                to the committed header,
             3. runs gfxunpack-demo (which links the firmware's own decoder,
                hw/fonts/gfxdecode/gfxdecode.c) over the committed header and
                requires every glyph - advance, bounding box, offsets and every
                bitmap bit - to equal the source.

Usage:
  gfxpack.py import --packer <gfxpack.exe> [--out hw/fonts/data]
  gfxpack.py verify --packer <gfxpack.exe> --demo <gfxunpack-demo[.exe]>
  gfxpack.py spec   [--face ISO6x10]        # dump a face as the format doc does

Exit status is non-zero on any mismatch, so CI can gate on it.

This file is a development tool: it is never run by the firmware build, which
consumes the committed headers.
"""

import argparse
import hashlib
import os
import re
import subprocess
import sys
import tempfile

# ---------------------------------------------------------------------------
# The supplied faces: source file -> (header, C symbol, proportional)
#
# The historical source names are kept in "source" so a reader can trace the
# blob back to the author's original package (fonts/isofontpropinc.h etc. were
# the generated outputs there; here the generated headers are hw/fonts/data).
#
# The last two are THIRD-PARTY: Adobe/DEC X11 bitmap faces supplied as BDF
# (helvB14/helvB24, from x2go/vcxsrv 1.13.1.0, xorg-server/fonts.src).  They are
# packed by the same encoder through the BDF parser; the blob is a
# re-encoding of the same glyph bitmaps, not a modified font.  See
# docs/fonts/README.md section 9 and NOTICE for the exact licence text.
# ---------------------------------------------------------------------------
FACES = [
    {
        "id": "ISO6x10",
        "header": "Sse42HvFontIso6x10.h",
        "symbol": "mSse42HvFontIso6x10",
        "source": "ISO10646-1.fon",
        "kind": "fon",
        "proportional": False,
        "history": "isofontinc.h / marlin_iso_font",
        "description": "ISO 10646 6x10 fixed (the boot menu's fixed-pitch fallback)",
    },
    {
        "id": "ISO6x10Prop",
        "header": "Sse42HvFontIso6x10Prop.h",
        "symbol": "mSse42HvFontIso6x10Prop",
        "source": "ISO10646-1.fon",
        "kind": "fon",
        "proportional": True,
        "history": "isofontpropinc.h / marlin_iso_font_prop",
        "description": "ISO 10646 6x10 proportional (body text)",
    },
    {
        "id": "Marlin6x9",
        "header": "Sse42HvFontMarlin6x9.h",
        "symbol": "mSse42HvFontMarlin6x9",
        "source": "marlinfont.h",
        "kind": "u8g",
        "proportional": False,
        "history": "marlinfontinc.h / marlin_font",
        "description": "Marlin 6x9 fixed",
    },
    {
        "id": "Marlin6x9Prop",
        "header": "Sse42HvFontMarlin6x9Prop.h",
        "symbol": "mSse42HvFontMarlin6x9Prop",
        "source": "marlinfont.h",
        "kind": "u8g",
        "proportional": True,
        "history": "marlinfontpropinc.h / marlin_font_prop",
        "description": "Marlin 6x9 proportional (title / headings)",
    },
    {
        "id": "HelvB14",
        "header": "Sse42HvFontHelvB14.h",
        "symbol": "mSse42HvFontHelvB14",
        "source": "helvB14.bdf",
        "kind": "bdf",
        "proportional": True,
        "history": "none - Adobe Helvetica Bold, third-party X11 bitmap face",
        "description": "Helvetica Bold 14 BDF (helvB14.bdf) - the boot menu's body face",
    },
    {
        "id": "HelvB24",
        "header": "Sse42HvFontHelvB24.h",
        "symbol": "mSse42HvFontHelvB24",
        "source": "helvB24.bdf",
        "kind": "bdf",
        "proportional": True,
        "history": "none - Adobe Helvetica Bold, third-party X11 bitmap face",
        "description": "Helvetica Bold 24 BDF (helvB24.bdf) - the boot menu's title face",
    },
]

#
# Faces whose glyph data is not the author's: the generated header carries the
# upstream notice so the blob cannot be mistaken for BSD-licensed data.
#
THIRD_PARTY = {
    "HelvB14": "Adobe Helvetica Bold 14 BDF (helvB14.bdf)",
    "HelvB24": "Adobe Helvetica Bold 24 BDF (helvB24.bdf)",
}

THIRD_PARTY_NOTICE = """\
  THIRD-PARTY GLYPH DATA.  The bitmaps in this file are a re-encoding of
  {asset} as shipped in x2go/vcxsrv 1.13.1.0, xorg-server/fonts.src.
  Copyright 1984-1989, 1994 Adobe Systems Incorporated.
  Copyright 1988, 1994 Digital Equipment Corporation.
  Permission to use, copy, modify, distribute and sell this software and its
  documentation for any purpose and without fee is hereby granted, provided
  that the above copyright notices appear in all copies and that both those
  copyright notices and this permission notice appear in supporting
  documentation.  Adobe Systems and Digital Equipment Corporation make no
  representations about the suitability of this software for any purpose.
  It is provided "as is" without express or implied warranty.
  The face is NOT covered by the project's BSD-2-Clause-Patent licence or the
  Sse42Hv disclosure licence; see NOTICE and docs/fonts/README.md section 9.
  This project does not modify the font: the blob is the same glyph bitmaps in
  the GfxPack container (a format change, not an artistic change)."""


# ---------------------------------------------------------------------------
# Byte helpers
# ---------------------------------------------------------------------------
def u8(b, i):
    return b[i]


def le16(b, i):
    return b[i] | (b[i + 1] << 8)


def le32(b, i):
    return b[i] | (b[i + 1] << 8) | (b[i + 2] << 16) | (b[i + 3] << 24)


# ---------------------------------------------------------------------------
# Source parsers: these are the independent ground truth
# ---------------------------------------------------------------------------
FONTDIRENTRY_SIZE = 148


def parse_fon(path):
    """Parse a Windows .FON bitmap font the way hw/fonts/gfxpack/ImportFNT.cpp
    does, and return {'height','ascent','first','last','glyphs'} where each
    glyph is (advance, width, rows) with rows[y] a list of bool."""
    raw = open(path, "rb").read()

    base = None
    for off in range(0, len(raw) - FONTDIRENTRY_SIZE + 1):
        d = raw[off:off + FONTDIRENTRY_SIZE]
        version = le16(d, 0)
        if version not in (0x200, 0x300):
            continue
        if le32(d, 2) <= FONTDIRENTRY_SIZE:
            continue
        if d[80] > 1 or d[81] > 1 or d[82] > 1 or le16(d, 83) > 1000:
            continue
        if d[117] != 0 or any(d[132 + i] != 0 for i in range(4)):
            continue
        base = off
        break

    if base is None:
        raise SystemExit("%s: no FONTDIRENTRY found" % path)

    d = raw[base:base + FONTDIRENTRY_SIZE]
    height = le16(d, 88)
    ascent = le16(d, 74)
    first = d[95]
    last = d[96]
    version = le16(d, 0)
    if d[66] & 1:
        raise SystemExit("%s: vector FON not supported" % path)

    pos = base + FONTDIRENTRY_SIZE
    glyphs = {}
    for code in range(first, last + 1):
        if pos + 2 + (2 if version == 0x200 else 4) > len(raw):
            raise SystemExit("%s: character table truncated" % path)
        char_width = le16(raw, pos)
        pos += 2
        if version == 0x200:
            char_off = le16(raw, pos)
            pos += 2
        else:
            char_off = le32(raw, pos)
            pos += 4
        char_off += base

        data_len = height * ((char_width + 7) >> 3)
        data = raw[char_off:char_off + data_len]
        if len(data) != data_len:
            raise SystemExit("%s: glyph 0x%02X truncated" % (path, code))

        rows = [[False] * height for _ in range(char_width)]
        off = 0
        for start_x in range(0, char_width, 8):
            for y in range(height):
                byte = data[off]
                off += 1
                for x in range(start_x, min(start_x + 8, char_width)):
                    rows[x][y] = (byte & (0x80 >> (x & 7))) != 0
        glyphs[code] = (char_width, char_width, rows)

    return {"height": height, "ascent": ascent, "first": first, "last": last,
            "fixed_width": le16(d, 86), "glyphs": glyphs}


def parse_u8g(path):
    """Parse a u8glib v1 font header the way ImportU8GFNT.cpp does."""
    text = open(path, "r", errors="replace").read()
    #
    # u8glib font headers in the supplied package are written as bare decimal
    # byte lists (no braces, no 0x); others use 0x.  Accept both by taking
    # every integer token in the file.
    #
    raw = bytes(int(token, 0) & 0xFF
                for token in re.findall(r"0[xX][0-9a-fA-F]+|\d+", text))

    version = raw[0]
    width = raw[1]
    height = raw[2]
    start = raw[10]
    end = raw[11]
    ascent = raw[13]

    pos = 17
    glyphs = {}
    for code in range(start, end + 1):
        if pos >= len(raw):
            break
        if raw[pos] == 255:
            pos += 1
            w = h = 1
            x_off = y_off = 0
            data_size = 0
            rows = [[False] * h for _ in range(w)]
        else:
            if version in (0, 2):
                w = raw[pos]
                h = raw[pos + 1]
                data_size = raw[pos + 2]
                x_off = raw[pos + 4]
                y_off = raw[pos + 5]
                if x_off & 0x80:
                    x_off -= 256
                if y_off & 0x80:
                    y_off -= 256
                pos += 6
            else:
                w = raw[pos + 1] >> 4
                h = raw[pos + 1] & 0xF
                data_size = raw[pos + 2] & 0xF
                x_off = raw[pos] >> 4
                y_off = raw[pos] & 0xF
                if x_off & 8:
                    x_off -= 16
                if y_off & 8:
                    y_off -= 16
                y_off -= 2
                pos += 2

            rows = [[False] * h for _ in range(w)]
            gpos = pos
            for y in range(h):
                x = 0
                while x < w:
                    rows[x][y] = (raw[gpos] & (0x80 >> (x & 7))) != 0
                    x += 1
                    if not (x & 7):
                        gpos += 1
                if w & 7:
                    gpos += 1

        glyphs[code] = (w, h, rows, x_off, y_off)
        pos += data_size

    return {"height": height, "ascent": ascent, "first": start, "last": end,
            "glyphs": glyphs, "width": width, "fixed_width": width}


def parse_bdf(path):
    """Parse an Adobe BDF 2.1 bitmap font the way ImportBDF.cpp does.

    Returns the same shape parse_fon()/parse_u8g() do, with glyph entries
    (advance, width, height, rows, x_off, y_off) where rows[x][y] is one pixel.
    The C importer shifts a face whose left bearing is negative by the most
    negative bearing (the container's origin is unsigned); the returned
    x_off already carries that shift, exactly like the emitted blob.
    """
    lines = open(path, "r", errors="replace").read().splitlines()
    ascent = descent = None
    bbox = None
    raw = {}
    i = 0
    while i < len(lines):
        line = lines[i]
        if line.startswith("FONT_ASCENT"):
            ascent = int(line.split()[1])
        elif line.startswith("FONT_DESCENT"):
            descent = int(line.split()[1])
        elif line.startswith("FONTBOUNDINGBOX"):
            bbox = tuple(int(v) for v in line.split()[1:5])
        elif line.startswith("STARTCHAR"):
            glyph = {}
            i += 1
            while i < len(lines) and not lines[i].startswith("ENDCHAR"):
                fields = lines[i].split()
                if fields:
                    key = fields[0]
                    if key == "ENCODING":
                        glyph["enc"] = int(fields[1])
                    elif key == "DWIDTH":
                        glyph["dw"] = int(fields[1])
                    elif key == "BBX":
                        glyph["bbx"] = tuple(int(v) for v in fields[1:5])
                    elif key == "BITMAP":
                        height = glyph["bbx"][1]
                        glyph["rows"] = [lines[i + 1 + n].strip()
                                         for n in range(height)]
                        i += height
                i += 1
            if "enc" in glyph:
                raw[glyph["enc"]] = glyph
        i += 1

    if ascent is None or descent is None:
        raise SystemExit("%s: BDF without FONT_ASCENT/FONT_DESCENT" % path)
    if bbox is None:
        raise SystemExit("%s: BDF without FONTBOUNDINGBOX" % path)

    first, last = 32, 126

    def row_bits(glyph):
        """The BBX bitmap as rows[x][y], left-aligned MSB-first hex."""
        width, height = glyph["bbx"][0], glyph["bbx"][1]
        bits = [[False] * max(height, 1) for _ in range(max(width, 1))]
        for y in range(height):
            pattern = []
            for char in glyph.get("rows", [""] * height)[y]:
                value = int(char, 16)
                for bit in range(4):
                    pattern.append(bool(value & (8 >> bit)))
            for x in range(width):
                bits[x][y] = pattern[x] if x < len(pattern) else False
        return bits

    selected = {}
    for code in range(first, last + 1):
        glyph = raw.get(code)
        if glyph is None:
            raise SystemExit("%s: no glyph for character code %d" % (path, code))
        width, height = glyph["bbx"][0], glyph["bbx"][1]
        selected[code] = (glyph["dw"], max(width, 1), max(height, 1),
                          row_bits(glyph), glyph["bbx"][2], glyph["bbx"][3])

    # The cell covers the packed glyphs even when the declared ascent/descent is
    # tighter than a printable character's ink; the C importer does the same.
    max_top = max(y_off + h for (_a, _w, h, _r, _x, y_off)
                  in selected.values())
    max_descent = max(-y_off for (_a, _w, _h, _r, _x, y_off)
                      in selected.values())
    used_ascent = max(ascent, max_top)
    used_descent = max(descent, max_descent)
    height = used_ascent + used_descent

    if height < 1 or height > 255:
        raise SystemExit("%s: cell %d px does not fit the format's byte" % (path, height))

    min_x_off = min(x_off for (_a, _w, _h, _r, x_off, _y) in selected.values())
    min_x_off = min(min_x_off, 0)
    glyphs = {}
    for code, (advance, width, glyph_height, bits, x_off, y_off) in selected.items():
        glyphs[code] = (advance, width, glyph_height, bits,
                        x_off - min_x_off, y_off)

    return {"height": height, "ascent": used_ascent, "first": first,
            "last": last, "glyphs": glyphs, "width": bbox[0],
            "fixed_width": 0, "min_x_off": min_x_off}


def pix(rows, x, y):
    """Bitmap access that is safe for the 0x0 boxes u8glib uses for spaces."""
    if x < 0 or y < 0 or x >= len(rows) or y >= len(rows[x]):
        return False
    return rows[x][y]


def pixel_area(rows, w, h):
    """Reproduce getPixelArea() exactly: exclusive right/bottom."""
    end_y = h - 1
    while end_y >= 0:
        if any(pix(rows, x, end_y) for x in range(w)):
            break
        end_y -= 1
    end_y += 1

    start_y = 0
    while start_y < end_y:
        if any(pix(rows, x, start_y) for x in range(w)):
            break
        start_y += 1

    end_x = w - 1
    while end_x >= 0:
        if any(pix(rows, end_x, y) for y in range(start_y, end_y)):
            break
        end_x -= 1
    end_x += 1

    start_x = 0
    while start_x < end_x:
        if any(pix(rows, start_x, y) for y in range(start_y, end_y)):
            break
        start_x += 1

    if end_x - start_x == 0:
        end_x, start_x = 1, 0
    if end_y - start_y == 0:
        end_y, start_y = 1, 0
    return start_x, start_y, end_x, end_y


def expected_glyphs(face, src):
    """What the packer must have written for every character of this face.

    The advance compared is the one the blob stores (the format's per-glyph
    advance); the renderer, not the decoder, decides how a fixed-pitch face or
    a zero-advance blank glyph advances."""
    out = {}
    for code in range(src["first"], src["last"] + 1):
        if code not in src["glyphs"]:
            continue
        entry = src["glyphs"][code]
        if face["kind"] == "fon":
            advance, _width, rows = entry
            h = src["height"]
            w = len(rows)
            x_off = y_off = 0
            fnt_y = 0
        elif face["kind"] == "bdf":
            advance, w, h, rows, x_off, y_off = entry
            fnt_y = src["ascent"] - (h + y_off)
        else:
            w, h, rows, x_off, y_off = entry
            advance = w
            fnt_y = src["ascent"] - (h + y_off)

        x0, y0, x1, y1 = pixel_area(rows, w, h)
        gw = x1 - x0
        gh = y1 - y0

        if face["proportional"]:
            fnt_x = -x0 if face["kind"] == "fon" else (x_off - x0)
        else:
            fnt_x = 0 if face["kind"] == "fon" else x_off

        off_x = x0 + fnt_x
        off_y = y0 + fnt_y

        bits = []
        stride = (gw + 7) // 8
        for y in range(gh):
            row = [0] * stride
            for x in range(gw):
                if pix(rows, x0 + x, y0 + y):
                    row[x >> 3] |= 0x80 >> (x & 7)
            bits.append(row)

        out[code] = {
            "advance": advance,
            "w": gw, "h": gh,
            "ox": off_x, "oy": off_y,
            "bits": bits,
        }
    return out


# ---------------------------------------------------------------------------
# An independent GfxPack reader (cross-check + the format doc's worked example)
# ---------------------------------------------------------------------------
def blob_decode(data):
    """Decode a GfxPack font blob.  Independent of gfxdecode.c on purpose: the
    verifier compares the two, and a disagreement fails the round trip."""
    aa = data[0] & 0x80
    prop = data[0] & 0x40
    fixed = data[0] & 0x3F
    height = data[1]
    ascent = data[2]
    first = data[3]
    last = data[4]
    groups = (last - first) >> 4
    header = 5 + 2 * groups
    table = {}
    for g in range(groups):
        table[g + 1] = le16(data, 5 + 2 * g)

    def record(pos):
        advance = data[pos]
        pos += 1
        length = data[pos]
        pos += 1
        if length == 0xFF:
            length = 255 + le16(data, pos)
            pos += 2
        return advance, pos, length, pos + length

    def bitmap(pos, length):
        end = pos + length
        b = data[pos]
        pos += 1
        w = (b >> 4) + 1
        h = (b & 0x0F) + 1
        if w == 16:
            w += data[pos]
            pos += 1
            if w == 271:
                w += data[pos]
                pos += 1
        if h == 16:
            h += data[pos]
            pos += 1
        b = data[pos]
        pos += 1
        ox = b >> 4
        oy = b & 0x0F
        if ox == 15:
            ox += data[pos]
            pos += 1
            if ox == 270:
                ox += data[pos]
                pos += 1
        if oy == 15:
            oy += data[pos]
            pos += 1

        stride = (w + 7) // 8
        bits = [[0] * stride for _ in range(h)]
        for col in range(stride):
            rows = []
            while len(rows) < h:
                cmd = data[pos]
                pos += 1
                if cmd & 0x80 == 0:
                    count = 1 + (cmd & 0x7F)
                    rows.extend(data[pos:pos + count])
                    pos += count
                elif cmd & 0x40 == 0:
                    count = 1 + (cmd & 0x3F)
                    rows.extend([data[pos]] * count)
                    pos += 1
                else:
                    count = 1 + (cmd & 0x1F)
                    rows.extend([0xFF if cmd & 0x20 else 0x00] * count)
            assert len(rows) == h, (len(rows), h)
            for y in range(h):
                bits[y][col] = rows[y]
            #
            # The encoder fills the unused low bits of a partial column with 1s
            # (to exploit its RLE1 command) and the decoder ignores them; mask
            # them off so the comparison is about pixels, not padding.
            #
            if (col == stride - 1) and (w & 7):
                keep = 0xFF << (8 - (w & 7)) & 0xFF
                for y in range(h):
                    bits[y][col] &= keep
        assert pos == end, (pos, end)
        return {"w": w, "h": h, "ox": ox, "oy": oy, "bits": bits}

    glyphs = {}
    for code in range(first, last + 1):
        rel = code - first
        group = rel >> 4
        pos = header + table.get(group, 0)
        for _ in range(rel & 0x0F):
            _a, _p, _l, pos = record(pos)
        advance, p, length, _next = record(pos)
        glyph = bitmap(p, length)
        # the format stores the per-glyph advance verbatim; pitch is the renderer's rule
        glyphs[code] = dict(glyph, advance=advance)

    return {"aa": aa, "prop": prop, "fixed": fixed, "height": height,
            "ascent": ascent, "first": first, "last": last, "glyph_table": header,
            "glyphs": glyphs}


# ---------------------------------------------------------------------------
# Header emission / parsing
# ---------------------------------------------------------------------------
HEADER_TEMPLATE = """\
/** @file
  {description}

{generated_block}

{history_line}
{third_party}
  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_FONT_{guard}_H_
#define SSE42HV_FONT_{guard}_H_

#include <Uefi.h>

#define SSE42HV_FONT_{id_upper}_BYTES   {size}u

//
// The KAT constant: the whole-face hash the host reference decoder printed.
// A macro, not an extern const, because the boot manager's self-test table is
// a static initialiser and an extern const is not a constant expression in C.
//
#define SSE42HV_FONT_{id_upper}_HASH   0x{hash:08X}u

extern CONST UINT8  {symbol}[SSE42HV_FONT_{id_upper}_BYTES];

#endif // SSE42HV_FONT_{guard}_H_
"""

SOURCE_TEMPLATE = """\
/** @file
  {description}

  GENERATED by tools/fonts/gfxpack.py - do not edit by hand.
  Encoder: hw/fonts/gfxpack (the author's bmp_import); format:
  docs/FORMAT_gfxpack.md; decoder: hw/fonts/gfxdecode.
{third_party}
  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "{header}"

CONST UINT8  {symbol}[SSE42HV_FONT_{id_upper}_BYTES] = {{
{bytes}
}};
"""  # no trailing blank line: verify.yml's whitespace gate flags one at EOF


def wrap_bytes(data):
    lines = []
    for i in range(0, len(data), 16):
        lines.append("  " + " ".join("0x%02X," % b for b in data[i:i + 16]))
    return "\n".join(lines)


def face_provenance(face):
    if face["kind"] == "bdf":
        return ("  GENERATED by tools/fonts/gfxpack.py from the user-supplied %s\n"
                "  with gfxpack's BDF parser (hw/fonts/gfxpack/ImportBDF.cpp).  Do\n"
                "  not edit by hand: re-run the tool.  The format is\n"
                "  docs/FORMAT_gfxpack.md." % face["source"])
    return ("  GENERATED by tools/fonts/gfxpack.py from the author's %s with the\n"
            "  author's packer (hw/fonts/gfxpack, originally bmp_import).  Do not edit by\n"
            "  hand: re-run the tool.  The format is docs/FORMAT_gfxpack.md."
            % face["source"])


def face_history(face):
    if face["kind"] == "bdf":
        return "  Historical names: %s." % face["history"]
    return ("  Historical names: this face was %s in the author's package."
            % face["history"])


def face_third_party(face):
    asset = THIRD_PARTY.get(face["id"])
    if not asset:
        return ""
    return "\n" + THIRD_PARTY_NOTICE.format(asset=asset) + "\n"


def emit(face, data, hash_value, outdir):
    guard = re.sub(r"[^A-Za-z0-9]", "_", face["id"]).upper()
    header_path = os.path.join(outdir, face["header"])
    with open(header_path, "w", newline="\n") as f:
        f.write(HEADER_TEMPLATE.format(
            description=face["description"],
            generated_block=face_provenance(face),
            history_line=face_history(face),
            third_party=face_third_party(face),
            guard=guard,
            id_upper=face["id"].upper(),
            symbol=face["symbol"],
            size=len(data),
            hash=hash_value,
        ))

    source_path = os.path.join(outdir, face["header"].replace(".h", ".c"))
    with open(source_path, "w", newline="\n") as f:
        f.write(SOURCE_TEMPLATE.format(
            description=face["description"],
            third_party=face_third_party(face),
            header=face["header"],
            symbol=face["symbol"],
            id_upper=face["id"].upper(),
            bytes=wrap_bytes(data),
            hash=hash_value,
        ))
    return header_path, source_path


def blob_path(header_path):
    """The committed bytes are in the .c; the .h declares the size and hash.
    A packer output is a single .h that carries the array itself."""
    candidate = header_path[:-2] + ".c" if header_path.endswith(".h") else header_path
    return candidate if os.path.exists(candidate) else header_path


def read_header_bytes(path):
    text = open(blob_path(path), "r", errors="replace").read()
    start = text.index("{")
    end = text.index("}", start)
    return bytes(int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{1,2})",
                                                text[start + 1:end]))


# ---------------------------------------------------------------------------
# Commands
# ---------------------------------------------------------------------------
def pack_face(face, packer, srcdir, workdir):
    out = os.path.join(workdir, face["id"] + ".h")
    args = [packer, os.path.join(srcdir, face["source"]), out, face["symbol"]]
    if face["kind"] == "u8g":
        args.append("-f")
    if face["kind"] == "bdf":
        args.append("--bdf")
    if face["proportional"]:
        args.append("-p")
    result = subprocess.run(args, capture_output=True, text=True)
    if result.returncode != 0 or not os.path.exists(out):
        raise SystemExit("gfxpack failed for %s:\n%s\n%s"
                         % (face["id"], result.stdout, result.stderr))
    return read_header_bytes(out)


def cmd_import(args):
    changed = 0
    for face in FACES:
        data = pack_face(face, args.packer, args.sources, args.workdir)
        decoded = blob_decode(data)
        hash_value = fnv1a_glyph_hash(decoded)
        header, source = emit(face, data, hash_value, args.out)
        print("%-14s %5d bytes  sha256=%s  %s"
              % (face["id"], len(data),
                 hashlib.sha256(data).hexdigest().upper()[:16],
                 os.path.basename(header)))
        changed += 1
    print("%d face(s) written to %s" % (changed, args.out))


def fnv1a_glyph_hash(decoded):
    """Must equal GfxFontHash() in gfxdecode.c."""
    h = 2166136261
    for code in range(decoded["first"], decoded["last"] + 1):
        g = decoded["glyphs"][code]
        for b in (g["advance"], g["w"], g["h"], g["ox"], g["oy"]):
            h = ((h ^ b) * 16777619) & 0xFFFFFFFF
        for row in g["bits"]:
            for b in row:
                h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def cmd_verify(args):
    failures = []
    for face in FACES:
        header = os.path.join(args.data, face["header"])
        committed = read_header_bytes(header)

        # 1. The packer's output must be byte-identical to the committed blob.
        packed = pack_face(face, args.packer, args.sources, args.workdir)
        blob_equal = packed == committed

        # 2. The independent parser and the firmware decoder must agree.
        decoded = blob_decode(committed)
        expected = expected_glyphs(face, parse_source(face, args.sources))

        with tempfile.TemporaryDirectory(dir=args.workdir) as td:
            dump = os.path.join(td, "dump.txt")
            result = subprocess.run([args.demo, "dump-font", blob_path(header), dump],
                                    capture_output=True, text=True)
            if result.returncode != 0:
                raise SystemExit("gfxunpack-demo failed for %s:\n%s\n%s"
                                 % (face["id"], result.stdout, result.stderr))
            demo = parse_demo_dump(dump)

        glyph_diff = compare_glyphs(expected, decoded, demo)
        hash_ok = demo["hash"] == fnv1a_glyph_hash(decoded)

        ok = blob_equal and not glyph_diff and hash_ok
        print("%-14s blob=%-5s glyphs=%-26s hash=%s"
              % (face["id"],
                 "exact" if blob_equal else "DIFF",
                 "exact" if not glyph_diff else "DIFF(%d)" % len(glyph_diff),
                 "match" if hash_ok else "MISMATCH"))
        if not ok:
            for line in glyph_diff[:6]:
                print("    " + line)
            failures.append(face["id"])

    if failures:
        print("ROUND TRIP: FAILED (%s)" % ", ".join(failures))
        return 1
    print("ROUND TRIP: OK - %d faces, encoder output byte-identical, "
          "decoded glyphs pixel-identical to the sources" % len(FACES))
    return 0


def parse_source(face, srcdir):
    path = os.path.join(srcdir, face["source"])
    if face["kind"] == "fon":
        return parse_fon(path)
    if face["kind"] == "bdf":
        return parse_bdf(path)
    return parse_u8g(path)


def parse_demo_dump(path):
    out = {"glyphs": {}, "hash": None}
    for line in open(path, "r"):
        line = line.strip()
        if line.startswith("font "):
            for field in line.split()[1:]:
                key, value = field.split("=")
                if key == "hash":
                    out["hash"] = int(value, 16)
                else:
                    out[key] = int(value)
        elif line.startswith("glyph "):
            fields = line.split()
            code = int(fields[1])
            glyph = {}
            for field in fields[2:]:
                key, value = field.split("=")
                key = {"adv": "advance"}.get(key, key)
                glyph[key] = value.lower() if key == "bits" else int(value)
            out["glyphs"][code] = glyph
    return out


def bits_hex(rows):
    """The bitmap as the demo prints it: one hex pair per byte, row padded."""
    return "".join("%02x" % b for row in rows for b in row)


def compare_glyphs(expected, decoded, demo):
    """Every glyph, every field, three ways: source vs independent parser vs
    the firmware decoder.  A difference anywhere is a failure."""
    diffs = []
    for code, want in expected.items():
        have = decoded["glyphs"].get(code)
        shown = demo["glyphs"].get(code)
        if have is None or shown is None:
            diffs.append("0x%02X: missing (parser=%s firmware=%s)"
                         % (code, have is not None, shown is not None))
            continue

        want_metrics = (want["advance"], want["w"], want["h"], want["ox"], want["oy"])
        for theirs, name in ((have, "independent parser"), (shown, "firmware decoder")):
            got = (theirs["advance"], theirs["w"], theirs["h"],
                   theirs["ox"], theirs["oy"])
            if want_metrics != got:
                diffs.append("0x%02X: %s metrics source=%s decoded=%s"
                             % (code, name, want_metrics, got))

        want_bits = "".join("%02x" % b for row in want["bits"] for b in row)
        if want_bits != bits_hex(have["bits"]):
            diffs.append("0x%02X: independent parser bitmap != source" % code)
        if want_bits != shown["bits"]:
            diffs.append("0x%02X: firmware decoder bitmap != source" % code)
    return diffs


def cmd_spec(args):
    face = next(f for f in FACES if f["id"] == args.face)
    data = read_header_bytes(os.path.join(args.data, face["header"]))
    decoded = blob_decode(data)
    print("face %s: %d bytes, %d glyphs, height=%d ascent=%d first=%d last=%d "
          "prop=%d fixed=%d glyph_table=%d"
          % (face["id"], len(data), len(decoded["glyphs"]), decoded["height"],
             decoded["ascent"], decoded["first"], decoded["last"],
             decoded["prop"], decoded["fixed"], decoded["glyph_table"]))
    print("header bytes: " + " ".join("%02X" % b for b in data[:5 + 2 * ((decoded['last'] - decoded['first']) >> 4)]))
    for code in args.chars:
        g = decoded["glyphs"][code]
        print("0x%02X adv=%d box=%dx%d at (%d,%d)" %
              (code, g["advance"], g["w"], g["h"], g["ox"], g["oy"]))
        for row in g["bits"]:
            print("    " + " ".join("%02X" % b for b in row))


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=["import", "verify", "spec"])
    parser.add_argument("--packer", default="")
    parser.add_argument("--demo", default="")
    parser.add_argument("--sources", default="hw/fonts/gfxpack/fonts")
    parser.add_argument("--data", default="hw/fonts/data")
    parser.add_argument("--out", default="hw/fonts/data")
    parser.add_argument("--face", default="ISO6x10Prop")
    parser.add_argument("--chars", default="0x41,0x69")
    parser.add_argument("--workdir", default="tmp/gfxpack")
    args = parser.parse_args(argv)

    args.chars = [int(c, 0) for c in args.chars.split(",")]

    if args.command == "import" and not args.packer:
        parser.error("import needs --packer")
    if args.command == "verify" and (not args.packer or not args.demo):
        parser.error("verify needs --packer and --demo")

    if args.workdir is None:
        args.workdir = tempfile.mkdtemp(prefix="gfxpack-")
    os.makedirs(args.workdir, exist_ok=True)

    if args.command == "import":
        cmd_import(args)
        return 0
    if args.command == "verify":
        return cmd_verify(args)
    cmd_spec(args)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
