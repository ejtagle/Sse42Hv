#!/usr/bin/env python3
"""Prove tools/diag_visibility_check.py is geometry-independent.

The check used to sample the 1024x768 key-band row (410) for every frame.  On
an 800x600 frame the same page paints the band at rows 313..326, so the check
read black and reported a missing band that was really a wrong row.  This
self-test pins the fix with evidence that does not depend on a live rig for
every case:

  1. the committed 1024x768 `[D]` frame (docs/screenshots/diag-page-gfx-fixed.png)
     decodes to a raw frame and PASSes;
  2. a live 800x600 capture, when present (docs/screenshots/diag-page-gfx-800x600.png),
     PASSes at its own derived rows.  This is the frame the old check failed;
  3. an 800x600 frame synthesised from the committed 1024x768 frame by
     re-laying the page's 25 rows at the 800x600 derived heights PASSes;
  4. the same synthesis at 640x480 PASSes (the body-scale floor case);
  5. the committed "before" frame (the menu, no [D] page) PASSes with
     --expect menu;
  6. a frame with the key band moved to row 300 FAILs with a message naming
     the resolution, the derived rows and the row where the blue band really
     is - the defect this test exists to prevent from recurring.

The synthesis is deliberately layout-aware: it re-places each of the page's
25 row bands at `Top + row * Line` for the target height, rather than scaling
the whole bitmap.  That is what makes it a test of the derivation instead of a
test of image resampling.

Usage:

    python tools/diag_visibility_selftest.py
    python tools/diag_visibility_selftest.py --live-800 my-800x600.png

SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
SPDX-License-Identifier: BSD-2-Clause-Patent
"""

from __future__ import annotations

import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
CHECK = os.path.join(HERE, "diag_visibility_check.py")
FIXED_1024 = os.path.join(REPO, "docs", "screenshots", "diag-page-gfx-fixed.png")
BEFORE_1024 = os.path.join(REPO, "docs", "screenshots", "diag-page-gfx-before.png")
LIVE_800 = os.path.join(REPO, "docs", "screenshots", "diag-page-gfx-800x600.png")

sys.path.insert(0, HERE)
import diag_visibility_check as dvc  # noqa: E402  (lives beside this file)


# --------------------------------------------------------------------------
# PNG -> raw 0x00RRGGBB (BGRX, the BX_VGA_RGB byte order) without Pillow.
# --------------------------------------------------------------------------
def decode_png(path):
    data = open(path, "rb").read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise SystemExit("%s is not a PNG" % path)

    pos = 8
    width = height = depth = colour = None
    idat = bytearray()
    while pos + 8 <= len(data):
        length = struct.unpack(">I", data[pos:pos + 4])[0]
        tag = data[pos + 4:pos + 8]
        body = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if tag == b"IHDR":
            width, height, depth, colour, comp, filt, interlace = \
                struct.unpack(">IIBBBBB", body)
            if depth != 8 or colour not in (2, 6) or interlace != 0:
                raise SystemExit("%s: unsupported PNG (depth=%d colour=%d "
                                 "interlace=%d)" % (path, depth, colour,
                                                    interlace))
        elif tag == b"IDAT":
            idat.extend(body)
        elif tag == b"IEND":
            break

    if width is None:
        raise SystemExit("%s: no IHDR" % path)

    bpp = 4 if colour == 6 else 3
    raw = zlib.decompress(bytes(idat))
    stride = width * bpp
    previous = bytearray(stride)
    rows = bytearray()
    src = 0

    def paeth(a, b, c):
        p = a + b - c
        pa = abs(p - a)
        pb = abs(p - b)
        pc = abs(p - c)
        if pa <= pb and pa <= pc:
            return a
        if pb <= pc:
            return b
        return c

    for _ in range(height):
        ftype = raw[src]
        src += 1
        line = bytearray(raw[src:src + stride])
        src += stride
        for i in range(stride):
            left = line[i - bpp] if i >= bpp else 0
            up = previous[i]
            upleft = previous[i - bpp] if i >= bpp else 0
            if ftype == 0:
                pass
            elif ftype == 1:
                line[i] = (line[i] + left) & 0xFF
            elif ftype == 2:
                line[i] = (line[i] + up) & 0xFF
            elif ftype == 3:
                line[i] = (line[i] + ((left + up) >> 1)) & 0xFF
            elif ftype == 4:
                line[i] = (line[i] + paeth(left, up, upleft)) & 0xFF
            else:
                raise SystemExit("%s: bad PNG filter %d" % (path, ftype))
        rows.extend(line)
        previous = line

    # RGB reading of the scanlines; dvc.pixel() expects BGRX little-endian.
    out = bytearray(width * height * 4)
    if bpp == 3:
        out[0::4] = rows[2::3]
        out[1::4] = rows[1::3]
        out[2::4] = rows[0::3]
    else:
        out[0::4] = rows[2::4]
        out[1::4] = rows[1::4]
        out[2::4] = rows[0::4]
    out[3::4] = b"\x00" * (width * height)
    return bytes(out), width, height


# --------------------------------------------------------------------------
# Layout-aware synthesis: move each of the page's row bands to the target
# geometry instead of scaling the whole bitmap.
# --------------------------------------------------------------------------
def resample_band(src, sw, sy0, sy1, dst, dw, dy0, dy1):
    sh = sy1 - sy0
    dh = dy1 - dy0
    if sh <= 0 or dh <= 0:
        return
    for y in range(dy0, dy1):
        sy = sy0 + (y - dy0) * sh // dh
        src_row = sy * sw * 4
        dst_row = y * dw * 4
        for x in range(dw):
            sx = x * sw // dw
            src_off = src_row + sx * 4
            dst_off = dst_row + x * 4
            dst[dst_off:dst_off + 4] = src[src_off:src_off + 4]


def synthesise(src, sw, sh, dw, dh):
    src_layout = dvc.derive_layout(sw, sh)
    dst_layout = dvc.derive_layout(dw, dh)
    dst = bytearray(dw * dh * 4)          # black page

    # The red header band covers 0 .. 2*Line+Top-1; copy it first.
    resample_band(src, sw, 0, min(sh, src_layout.top + 2 * src_layout.line),
                  dst, dw, 0, min(dh, dst_layout.top + 2 * dst_layout.line))

    # Every page row is a separate band, at Top + row*Line in each geometry.
    # A filled row's fill starts one scanline above its text band
    # (InstallPaintGfx: Sse42HvBootGfxFill (0, (Y > 0) ? (Y - 1) : 0, ...));
    # the key band is the only filled body row on the [D] page.
    for row in range(dvc.PAGE_ROWS):
        sy0 = src_layout.top + row * src_layout.line
        dy0 = dst_layout.top + row * dst_layout.line
        if row == dvc.KEY_ROW:
            sy0 -= 1
            dy0 -= 1
        sy0 = max(0, sy0)
        dy0 = max(0, dy0)
        sy1 = min(sh, src_layout.top + row * src_layout.line + src_layout.line)
        dy1 = min(dh, dst_layout.top + row * dst_layout.line + dst_layout.line)
        if sy0 >= sh or dy0 >= dh:
            break
        resample_band(src, sw, sy0, sy1, dst, dw, dy0, dy1)
    return bytes(dst)


def shift_key_band(src, width, height, to_row):
    """Copy the frame but move its blue band to `to_row` (defect simulation)."""
    layout = dvc.derive_layout(width, height)
    dst = bytearray(src)
    band = [src[y * width * 4:(y + 1) * width * 4]
            for y in range(layout.key_first, layout.key_last + 1)]
    for y in range(layout.key_first, layout.key_last + 1):
        start = y * width * 4
        dst[start:start + width * 4] = b"\x00" * (width * 4)
    for i, line in enumerate(band):
        y = to_row + i
        start = y * width * 4
        dst[start:start + width * 4] = line
    return bytes(dst)


def write_frame(path, data):
    with open(path, "wb") as handle:
        handle.write(data)


def run_check(frame, width, height, expect="diag"):
    proc = subprocess.run(
        [sys.executable, CHECK, frame, "--width", str(width),
         "--height", str(height), "--expect", expect],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    return proc.returncode, proc.stdout


def require(condition, message, output=""):
    if not condition:
        print(output)
        raise SystemExit("SELFTEST FAIL: " + message)


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--fixed", default=FIXED_1024,
                        help="committed 1024x768 [D] frame (PNG)")
    parser.add_argument("--before", default=BEFORE_1024,
                        help="committed 1024x768 menu 'before' frame (PNG)")
    parser.add_argument("--live-800", default=LIVE_800,
                        help="live 800x600 [D] capture (PNG); skipped if absent")
    parser.add_argument("--keep", action="store_true",
                        help="keep the generated raw frames")
    args = parser.parse_args()

    work = tempfile.mkdtemp(prefix="diag-visibility-")
    results = []

    def check_raw(name, frame, width, height, expect="diag"):
        rc, out = run_check(frame, width, height, expect)
        print("--- %s (%dx%d, expect=%s) rc=%d" % (name, width, height,
                                                   expect, rc))
        print("\n".join("    " + line for line in out.splitlines()))
        return rc, out

    try:
        # 1. committed 1024x768 [D] page
        raw1024, w, h = decode_png(args.fixed)
        require((w, h) == (1024, 768), "committed frame is %dx%d, not 1024x768"
                % (w, h))
        frame1024 = os.path.join(work, "diag-1024x768.bin")
        write_frame(frame1024, raw1024)
        rc, out = check_raw("committed 1024x768", frame1024, 1024, 768)
        require(rc == 0, "committed 1024x768 frame failed", out)
        require("rows 401..418" in out and "centre y=410" in out,
                "1024x768 derived key rows were not 401..418/centre 410", out)
        results.append("committed 1024x768: PASS (derived key rows 401..418)")

        # 2. live 800x600 capture, if the evidence file exists
        if os.path.isfile(args.live_800):
            raw800, w, h = decode_png(args.live_800)
            require((w, h) == (800, 600), "live frame is %dx%d, not 800x600"
                    % (w, h))
            frame800 = os.path.join(work, "diag-800x600-live.bin")
            write_frame(frame800, raw800)
            rc, out = check_raw("live 800x600", frame800, 800, 600)
            require(rc == 0, "live 800x600 frame failed", out)
            require("rows 313..326" in out and "centre y=320" in out,
                    "800x600 derived key rows were not 313..326/centre 320",
                    out)
            results.append("live 800x600: PASS (derived key rows 313..326)")
        else:
            print("--- live 800x600: SKIPPED (no %s)" % args.live_800)
            results.append("live 800x600: SKIPPED (no capture)")

        # 3. synthesised 800x600 from the committed 1024x768 page
        frame800s = os.path.join(work, "diag-800x600-synth.bin")
        write_frame(frame800s, synthesise(raw1024, 1024, 768, 800, 600))
        rc, out = check_raw("synthesised 800x600", frame800s, 800, 600)
        require(rc == 0, "synthesised 800x600 frame failed", out)
        require("rows 313..326" in out,
                "synthesised 800x600 did not derive rows 313..326", out)
        results.append("synthesised 800x600: PASS (derived key rows 313..326)")

        # 4. synthesised 640x480 (body-scale floor)
        frame640 = os.path.join(work, "diag-640x480-synth.bin")
        write_frame(frame640, synthesise(raw1024, 1024, 768, 640, 480))
        rc, out = check_raw("synthesised 640x480", frame640, 640, 480)
        require(rc == 0, "synthesised 640x480 frame failed", out)
        require("rows 291..303" in out and "centre y=297" in out,
                "640x480 derived key rows were not 291..303/centre 297", out)
        results.append("synthesised 640x480: PASS (derived key rows 291..303)")

        # 5. the committed menu frame still passes the A/B baseline
        rawmenu, w, h = decode_png(args.before)
        framemenu = os.path.join(work, "menu-1024x768.bin")
        write_frame(framemenu, rawmenu)
        rc, out = check_raw("committed menu (--expect menu)", framemenu,
                            1024, 768, expect="menu")
        require(rc == 0, "committed menu frame failed the A/B baseline", out)
        results.append("committed menu, --expect menu: PASS")

        # 6. the old defect, re-created: blue band at the wrong row
        shifted = shift_key_band(raw1024, 1024, 768, 300)
        frameshift = os.path.join(work, "diag-1024x768-key-at-300.bin")
        write_frame(frameshift, shifted)
        rc, out = check_raw("key band moved to row 300", frameshift, 1024, 768)
        require(rc != 0, "a misplaced key band still passed", out)
        require("1024x768" in out and "rows 401..418" in out
                and "y=300" in out and "position mismatch" in out,
                "the failure did not name the resolution, the derived rows and "
                "the real band row", out)
        results.append("moved key band: FAIL as intended, message names "
                       "1024x768 / derived 401..418 / actual y=300")

        # 7. the same wrong-row defect at the live 800x600 geometry: row 410
        # is inside the 800x600 frame (the old check's hard-coded row) but is
        # not the band's derived home.  The message must say so at 800x600.
        shifted800 = shift_key_band(open(frame800s, "rb").read(), 800, 600, 410)
        frameshift800 = os.path.join(work, "diag-800x600-key-at-410.bin")
        write_frame(frameshift800, shifted800)
        rc, out = check_raw("800x600 key band moved to row 410", frameshift800,
                            800, 600)
        require(rc != 0, "a misplaced 800x600 key band still passed", out)
        require("800x600" in out and "rows 313..326" in out
                and "y=410" in out and "position mismatch" in out,
                "the 800x600 failure did not name the resolution, the derived "
                "rows and the real band row", out)
        results.append("800x600 moved key band: FAIL as intended, message "
                       "names 800x600 / derived 313..326 / actual y=410")

        print("\n=== SELFTEST PASS ===")
        for line in results:
            print("  " + line)
        return 0
    finally:
        if args.keep:
            print("raw frames kept in " + work)
        else:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
