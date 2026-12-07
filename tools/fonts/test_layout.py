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

The body face is the HelvB14 BDF import.  A BDF carries a real per-glyph
DWIDTH, so its stored advances differ where the design does ('i' 5 px, 'W' 17
px at 1.0x) and the decoder's NominalAdvance fallback must NOT engage; the
measured widths are 20 vs 68 px at 1.0x.

The negative control stays on the legacy ISO 6x10 face that was body text
before this round: its source .FON is fixed-pitch, so every stored advance is
the nominal 6-px cell.  The new pitch rule recovers 8 vs 24 px from it, and the
old store-the-byte rule gives 24 vs 24 - the uniform spacing the earlier
capture showed.  That keeps both paths covered even though the menu no longer
draws with that face.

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


def menu_scale(screen_height, cell_height, divisor):
    """Mirror of BootMenuBodyScale()/BootMenuTitleScale(): height/divisor/cell,
    floored at SSE42HV_BOOT_SCALE_MIN (0x9999 = 0.6)."""
    scale = (screen_height << 16) // divisor // cell_height
    return max(scale, 0x9999)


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


def face_by_id(gfxpack, face_id):
    face = next((f for f in gfxpack.FACES if f["id"] == face_id), None)
    if face is None:
        sys.exit("test_layout.py: %s is not a committed face" % face_id)
    return face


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
    print("body face: %s (%s, cell %d px, ascent %d, proportional=%s, "
          "nominal-advance=%s)"
          % (face["id"], face["header"], font["height"], font["ascent"],
             font["proportional"], font["nominal"]))
    check(face["id"] == "HelvB14", "the body face is the HelvB14 BDF import")
    check(font["proportional"], "body face is tagged proportional")
    check(not font["nominal"],
          "the BDF body face is NOT a nominal-cell face (its DWIDTHs vary, so "
          "the fallback must not engage)")

    #
    # 2. The pitch rule must produce more than one effective advance.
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
    check(len(stored) >= 2,
          "the BDF body stores real per-glyph DWIDTHs (%d distinct)" % len(stored))

    body_i = font["glyphs"].get(0x69)
    body_w = font["glyphs"].get(0x57)
    check(body_i is not None and body_w is not None,
          "the body face contains 'i' and 'W'")
    if body_i and body_w:
        i_advance = advance_pixels(font, body_i)
        w_advance = advance_pixels(font, body_w)
        print("body advances at 1.0x:   'i'=%d px  'W'=%d px  (stored %d / %d)"
              % (i_advance, w_advance, body_i["advance"], body_w["advance"]))
        check(i_advance == 5 and w_advance == 17,
              "measured advances are 'i'=5 px and 'W'=17 px at 1.0x")
        check(i_advance * 3 <= w_advance,
              "the wide glyph is at least 3x the narrow one")

    #
    # 2b. Word spaces must keep a real width.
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
    check(title["id"] == "HelvB24", "the title face is the HelvB24 BDF import")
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
    #    1024x768 / 800x600 menu body scales (the scale the firmware derives
    #    from the mode height and the parsed cell height, floor 0.6).
    #
    scales = [
        ("1.0x", 0x10000),
        ("1024x768 menu", menu_scale(768, font["height"], 44)),
        ("800x600 menu", menu_scale(600, font["height"], 44)),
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
    # 5. Negative control on the legacy ISO face: the pre-fix rule advances by
    #    the stored 6-px cell for every glyph and gives 24 vs 24 - exactly the
    #    uniform spacing the earlier capture showed.  The current rule recovers
    #    8 vs 24 from the same bytes, so the nominal-cell path stays covered.
    #
    iso = load_face(gfxpack, face_by_id(gfxpack, "ISO6x10Prop")["header"])
    check(iso["nominal"], "the legacy ISO face is classified NominalAdvance")
    old_narrow = text_width(iso, "iiii", 0x10000, stored_advance_pixels)
    old_wide = text_width(iso, "WWWW", 0x10000, stored_advance_pixels)
    new_narrow = text_width(iso, "iiii", 0x10000)
    new_wide = text_width(iso, "WWWW", 0x10000)
    print("negative control: store-the-byte rule iiii=%d px WWWW=%d px"
          % (old_narrow, old_wide))
    print("nominal-cell rule on the same ISO face: iiii=%d px WWWW=%d px"
          % (new_narrow, new_wide))
    check(old_narrow == old_wide,
          "the pre-fix rule is uniform (%d vs %d) and would fail this test"
          % (old_narrow, old_wide))
    check(new_narrow < new_wide,
          "the nominal-cell rule still lays the ISO face out proportionally")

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
