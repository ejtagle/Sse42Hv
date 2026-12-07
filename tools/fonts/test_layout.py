#!/usr/bin/env python3
"""test_layout.py - the boot menu's text must be laid out proportionally.

This is a HOST unit test for the layout rule the firmware uses.  It reads the
committed GfxPack blobs with the independent Python reader in
tools/fonts/gfxpack.py, applies the same pitch rule the firmware calls
(hw/fonts/gfxdecode/gfxdecode.c: GfxFontAdvancePixels) and the same 16.16
rounding the boot menu uses (hw/release/bootmenu/Sse42HvBootGfx.c:
Sse42HvBootGfxTextWidth), and requires:

    width("iiii") < width("WWWW")   with at least a 25% margin,

for the face the boot menu actually selects as its body face.

The ISO body face is the interesting case: its source .FON is fixed-pitch, so
every one of its stored advance bytes is the nominal 6-px cell.  The old
consumer used that byte and got 24 px for both strings - uniform spacing, the
reported defect.  GfxFontAdvancePixels() detects that face (all advances equal)
and advances by the glyph's own bitmap width + 1, which gives 8 vs 24 px at
1.0x.  The negative control below measures the old rule explicitly.

It also guards the consumer source: both Sse42HvBootGfxTextWidth() and
Sse42HvBootGfxDrawText() must advance through GfxFontAdvancePixels(), so a
future edit cannot quietly go back to a constant advance.

Run from the repository root:
    python tools/fonts/test_layout.py
SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
SPDX-License-Identifier: BSD-2-Clause-Patent
"""

import importlib.util
import os
import re
import sys

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
GFXPACK_PY = os.path.join(REPO, "tools", "fonts", "gfxpack.py")
BOOTGFX_C = os.path.join(REPO, "hw", "release", "bootmenu", "Sse42HvBootGfx.c")
GFXDECODE_C = os.path.join(REPO, "hw", "fonts", "gfxdecode", "gfxdecode.c")
GFXDECODE_H = os.path.join(REPO, "hw", "fonts", "gfxdecode", "gfxdecode.h")
DATA = os.path.join(REPO, "hw", "fonts", "data")

FAILURES = []


def load_gfxpack():
    spec = importlib.util.spec_from_file_location("gfxpack", GFXPACK_PY)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(condition, message):
    if condition:
        print("PASS  %s" % message)
    else:
        FAILURES.append(message)
        print("FAIL  %s" % message)


def load_face(gfxpack, header):
    """Decode a face and classify it exactly as GfxFontParse() does."""
    data = gfxpack.read_header_bytes(os.path.join(DATA, header))
    font = gfxpack.blob_decode(data)
    proportional = bool(font["prop"]) or font["fixed"] == 0
    advances = set(glyph["advance"] for glyph in font["glyphs"].values())
    font["proportional"] = proportional
    font["nominal"] = proportional and len(advances) == 1
    return font


def glyph_is_blank(glyph):
    return not any(bit for row in glyph["bits"] for bit in row)


def advance_pixels(font, glyph):
    """Mirror of GfxFontAdvancePixels() in hw/fonts/gfxdecode/gfxdecode.c."""
    if not font["proportional"]:
        return font["fixed"]
    if glyph["advance"] == 0:
        if glyph_is_blank(glyph):
            return (font["height"] + 1) // 2
        return glyph["w"] + 1
    if font["nominal"]:
        return glyph["advance"] if glyph_is_blank(glyph) else glyph["w"] + 1
    return glyph["advance"]


def stored_advance_pixels(font, glyph):
    """The pre-fix rule: always trust the stored byte (for the control)."""
    if not font["proportional"]:
        return font["fixed"]
    return glyph["advance"] if glyph["advance"] != 0 else glyph["w"] + 1


def text_width(font, text, scale16, rule=advance_pixels):
    """Mirror of Sse42HvBootGfxTextWidth() in Sse42HvBootGfx.c."""
    width = 0
    for ch in text:
        glyph = font["glyphs"].get(ord(ch))
        if glyph is None:
            width += (font["fixed"] * scale16 + 0x8000) >> 16
            continue
        width += (rule(font, glyph) * scale16 + 0x8000) >> 16
    return width


def menu_body_scale(screen_height, cell_height):
    """Mirror of PaintGfxMenu()'s body scale, which uses the cell height."""
    return (screen_height << 16) // 44 // cell_height


def face_symbol_from_source(which):
    source = open(BOOTGFX_C, encoding="utf-8").read()
    match = re.search(
        r"GfxFontParse\s*\(\s*&%s\s*,\s*(\w+)\s*," % which, source)
    if not match:
        sys.exit("test_layout.py: cannot find GfxFontParse(&%s, ...) in %s"
                 % (which, BOOTGFX_C))
    return match.group(1)


def function_body(source, name):
    """Extract the body of a top-level C function by brace matching."""
    match = re.search(r"^%s\s*\(\s*$" % re.escape(name), source, re.MULTILINE)
    if not match:
        return None
    start = source.find("{", match.end())
    if start < 0:
        return None
    depth = 0
    for index in range(start, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[start:index + 1]
    return None


def main():
    gfxpack = load_gfxpack()

    #
    # 1. The face the boot menu selects for body text, straight from the source.
    #
    symbol = face_symbol_from_source("mBodyFace")
    face = next((f for f in gfxpack.FACES if f["symbol"] == symbol), None)
    if face is None:
        sys.exit("test_layout.py: %s is not a committed face" % symbol)
    font = load_face(gfxpack, face["header"])
    print("body face: %s (%s, %dx%d, proportional=%s, nominal-advance=%s)"
          % (face["id"], face["header"], 6, font["height"],
             font["proportional"], font["nominal"]))
    check(font["proportional"], "body face is tagged proportional")

    #
    # 2. The pitch rule must produce more than one effective advance, even
    #    when every stored advance is the same nominal cell.
    #
    stored = sorted(set(glyph["advance"] for code, glyph in font["glyphs"].items()
                        if 0x20 <= code < 0x7F))
    effective = sorted(set(advance_pixels(font, glyph)
                           for code, glyph in font["glyphs"].items()
                           if 0x20 <= code < 0x7F))
    print("body stored advances:    %s" % stored)
    print("body effective advances: %s" % effective)
    check(len(effective) >= 2,
          "the pitch rule produces more than one advance (%d distinct)"
          % len(effective))
    if font["nominal"]:
        check(len(stored) == 1,
              "the ISO body stores one nominal cell (%d) and the rule recovers "
              "the glyph widths" % stored[0])

    #
    # 2b. Word spaces must keep a real width.  Width + 1 on a blank glyph is
    #     2 px and collapses the gaps between words; the captured defect showed
    #     "software-emulatedSSE4.2" with no space at all.
    #
    body_space = font["glyphs"].get(0x20)
    body_space_advance = advance_pixels(font, body_space) if body_space else 0
    print("body space advance: %d font px" % body_space_advance)
    check(body_space_advance >= 4,
          "the body word space is a real space (%d px, not Width+1=2)"
          % body_space_advance)
    check(text_width(font, "a b", 0x10000) - text_width(font, "ab", 0x10000) ==
          body_space_advance,
          "the measured \"a b\" - \"ab\" width equals the space advance")

    title_symbol = face_symbol_from_source("mTitleFace")
    title = next(f for f in gfxpack.FACES if f["symbol"] == title_symbol)
    title_font = load_face(gfxpack, title["header"])
    title_space = title_font["glyphs"].get(0x20)
    title_space_advance = (advance_pixels(title_font, title_space)
                           if title_space else 0)
    print("title face: %s, space advance %d font px"
          % (title["id"], title_space_advance))
    check(title_space_advance >= 4,
          "the title word space is a real space (%d px, not 2)"
          % title_space_advance)

    #
    # 3. The required measurement: "iiii" vs "WWWW", at 1.0x and at the real
    #    1024x768 / 800x600 menu body scales.
    #
    scales = [
        ("1.0x", 0x10000),
        ("1024x768 menu", menu_body_scale(768, font["height"])),
        ("800x600 menu", menu_body_scale(600, font["height"])),
    ]
    for label, scale16 in scales:
        narrow = text_width(font, "iiii", scale16)
        wide = text_width(font, "WWWW", scale16)
        print("widths  %-14s iiii=%d px  WWWW=%d px  (scale=%.4f)"
              % (label + ":", narrow, wide, scale16 / 65536.0))
        check(narrow < wide,
              "%s: \"iiii\" (%d px) is strictly narrower than \"WWWW\" (%d px)"
              % (label, narrow, wide))
        check(narrow * 5 <= wide * 4,
              "%s: the margin is at least 25%% (5*%d=%d <= 4*%d=%d)"
              % (label, narrow, narrow * 5, wide, wide * 4))

    #
    # 4. Consumer source guard: both the measuring helper and the pen loop must
    #    advance through the shared rule, not a constant.
    #
    source = open(BOOTGFX_C, encoding="utf-8").read()
    for function in ("Sse42HvBootGfxTextWidth", "Sse42HvBootGfxDrawText"):
        body = function_body(source, function)
        check(body is not None, "%s() found in the renderer" % function)
        if body:
            check("GfxFontAdvancePixels (" in body,
                  "%s() advances through GfxFontAdvancePixels()" % function)

    check("GfxFontAdvancePixels (" in open(GFXDECODE_H, encoding="utf-8").read(),
          "gfxdecode.h declares the shared pitch rule")
    check("GfxFontAdvancePixels (" in open(GFXDECODE_C, encoding="utf-8").read(),
          "gfxdecode.c defines the shared pitch rule")
    check("NominalAdvance" in open(GFXDECODE_H, encoding="utf-8").read(),
          "gfxdecode.h documents the nominal-advance case")

    #
    # 5. Negative control: the pre-fix rule.  On the same ISO body face it
    #    advances by the stored 6-px cell for every glyph and gives 24 vs 24 -
    #    exactly the uniform spacing the reported capture showed.
    #
    old_narrow = text_width(font, "iiii", 0x10000, stored_advance_pixels)
    old_wide = text_width(font, "WWWW", 0x10000, stored_advance_pixels)
    print("negative control: store-the-byte rule iiii=%d px WWWW=%d px"
          % (old_narrow, old_wide))
    check(old_narrow == old_wide,
          "the pre-fix rule is uniform (24 vs 24) and would fail this test")

    print()
    if FAILURES:
        print("test_layout: FAILED (%d check(s))" % len(FAILURES))
        for failure in FAILURES:
            print("  - %s" % failure)
        return 1
    print("test_layout: PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
