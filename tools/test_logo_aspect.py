#!/usr/bin/env python3
"""test_logo_aspect.py - the boot logo must stay circular.

Two independent checks, because the original defect was a pipeline bug that a
reviewer could not see in the generated file's dimensions (the old JPEG was a
perfect 256x256 square - it was the CIRCLE inside that had been squashed into
an ellipse by resizing a 1376x768 source straight to 256x256):

  1. ASSET: decode docs/logo/sse42hv-logo-256.jpg, threshold the gold emblem,
     find its bounding box and require |width - height| <= 2 pixels.  The same
     measurement is in tools/mk_logo.py's own post-save check; this test runs it
     against the COMMITTED file, so a re-generation that squashes it fails here
     even if the generator's check is bypassed.
  2. RENDERER: the source and destination are both square, and
     Sse42HvBootGfxDrawLogo() maps both axes through the same Size argument.
     The test parses the committed renderer and the generated header to prove
     there is no independent X/Y scaling (a square source into a square
     destination, drawn 1:1 in aspect).

Also checks that the committed C array is byte-identical to the committed JPEG
and that the header's WIDTH/HEIGHT/BYTES constants agree with both.

Run from the repository root:
    python tools/test_logo_aspect.py
SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
SPDX-License-Identifier: BSD-2-Clause-Patent
"""

import importlib.util
import os
import re
import sys

try:
    from PIL import Image
except ImportError:  # pragma: no cover - the workspace Python has Pillow
    sys.exit("test_logo_aspect.py: Pillow is required "
             "(pip install pillow, or use the bundled workspace Python)")

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MK_LOGO = os.path.join(REPO, "tools", "mk_logo.py")
JPEG = os.path.join(REPO, "docs", "logo", "sse42hv-logo-256.jpg")
HEADER = os.path.join(REPO, "hw", "release", "bootmenu", "Sse42HvLogoJpeg.h")
ARRAY = os.path.join(REPO, "hw", "release", "bootmenu", "Sse42HvLogoJpeg.c")
RENDERER = os.path.join(REPO, "hw", "release", "bootmenu", "Sse42HvBootGfx.c")

FAILURES = []


def load_mk_logo():
    spec = importlib.util.spec_from_file_location("mk_logo", MK_LOGO)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(condition, message):
    if condition:
        print("PASS  %s" % message)
    else:
        FAILURES.append(message)
        print("FAIL  %s" % message)


def header_constants():
    text = open(HEADER, encoding="utf-8").read()
    values = {}
    for name in ("WIDTH", "HEIGHT", "BYTES"):
        match = re.search(r"#define\s+SSE42HV_LOGO_JPEG_%s\s+(\d+)u" % name, text)
        if not match:
            sys.exit("test_logo_aspect.py: SSE42HV_LOGO_JPEG_%s is not defined" % name)
        values[name] = int(match.group(1))
    return values


def array_bytes():
    text = open(ARRAY, encoding="utf-8").read()
    start = text.find("{")
    end = text.find("}", start)
    if start < 0 or end < 0:
        sys.exit("test_logo_aspect.py: cannot find the C array initialiser")
    return bytes(int(value, 16)
                 for value in re.findall(r"0x([0-9A-Fa-f]{2})", text[start:end]))


def function_body(source, name):
    match = re.search(r"^%s\s*\(\s*$" % re.escape(name), source, re.MULTILINE)
    if not match:
        return None
    start = source.find("{", match.end())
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
    mk_logo = load_mk_logo()

    #
    # 1. The committed JPEG: square frame, circular emblem inside it.
    #
    image = Image.open(JPEG)
    constants = header_constants()
    print("asset   : %s %dx%d %d bytes"
          % (os.path.relpath(JPEG, REPO), image.size[0], image.size[1],
             os.path.getsize(JPEG)))
    print("header  : WIDTH=%d HEIGHT=%d BYTES=%d"
          % (constants["WIDTH"], constants["HEIGHT"], constants["BYTES"]))

    check(image.size[0] == image.size[1],
          "the JPEG frame is square (%dx%d)" % image.size)
    check(image.size[0] == constants["WIDTH"] and
          image.size[1] == constants["HEIGHT"],
          "the JPEG dimensions match the C header constants")
    check(constants["WIDTH"] == constants["HEIGHT"],
          "SSE42HV_LOGO_JPEG_WIDTH == SSE42HV_LOGO_JPEG_HEIGHT")
    check(constants["BYTES"] == os.path.getsize(JPEG),
          "SSE42HV_LOGO_JPEG_BYTES matches the JPEG file size")

    bbox = mk_logo.emblem_bbox(image)
    width = bbox[2] - bbox[0]
    height = bbox[3] - bbox[1]
    tolerance = mk_logo.CIRCULARITY_TOLERANCE
    print("emblem  : bbox (%d,%d)-(%d,%d) = %dx%d, |dw|=%d (tolerance %d)"
          % (bbox[0], bbox[1], bbox[2], bbox[3], width, height,
             abs(width - height), tolerance))
    check(abs(width - height) <= tolerance,
          "the emblem inside the committed JPEG is circular: %dx%d, |dw|=%d <= %d"
          % (width, height, abs(width - height), tolerance))
    check(width < image.size[0] and height < image.size[1],
          "the emblem is inside the frame, not clipped by it")

    #
    # 2. The C array the firmware links is exactly that JPEG.
    #
    raw = open(JPEG, "rb").read()
    committed = array_bytes()
    check(committed == raw,
          "Sse42HvLogoJpeg.c carries the committed JPEG byte for byte")

    #
    # 3. The renderer: one Size argument, square source, both axes through it.
    #
    source = open(RENDERER, encoding="utf-8").read()
    body = function_body(source, "Sse42HvBootGfxDrawLogo")
    check(body is not None, "Sse42HvBootGfxDrawLogo() found in the renderer")
    if body is not None:
        check(re.search(r"\bSy\b\s*=\s*\(UINT32\)\(\(\(UINT64\)Dy \* "
                        r"SSE42HV_LOGO_JPEG_HEIGHT\) / Size\)", body) is not None,
              "the vertical source coordinate is scaled by Size")
        check(re.search(r"\bSx\b\s*=\s*\(UINT32\)\(\(\(UINT64\)Dx \* "
                        r"SSE42HV_LOGO_JPEG_WIDTH\) / Size\)", body) is not None,
              "the horizontal source coordinate is scaled by Size")
        check("SizeX" not in body and "SizeY" not in body,
              "there is no independent X/Y scale variable in the logo blit")
        check(len(re.findall(r"\bSize\b", body)) >= 4,
              "the same Size drives both loops and both source mappings")

    print()
    if FAILURES:
        print("test_logo_aspect: FAILED (%d check(s))" % len(FAILURES))
        for failure in FAILURES:
            print("  - %s" % failure)
        return 1
    print("test_logo_aspect: PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
