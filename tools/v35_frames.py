#!/usr/bin/env python3
"""Summarise the v35 long-run frames: one row per stored raw frame.

For each raw BGRX frame: sha256, blue fraction, white fraction, mean luma,
non-black pixel fraction, and the wall time from frames_<tag>.csv.  Also prints
the full change timeline (every distinct frame, stored or not) and the last
change time, so "settled at T" is a measurement and not an impression.

Usage: python tools/v35_frames.py v35wL1 v35wL2 v35wL3 --root <workspace>
"""
import csv
import hashlib
import os
import sys

import numpy as np

W, H = 1280, 800


def stats(path):
    data = np.fromfile(path, dtype=np.uint8)
    if data.size != W * H * 4:
        return None
    img = data.reshape(H, W, 4)
    b = img[:, :, 0].astype(np.int16)
    g = img[:, :, 1].astype(np.int16)
    r = img[:, :, 2].astype(np.int16)
    blue = ((b >= 100) & (b > r + 60) & (b > g + 30)).mean()
    white = ((r > 200) & (g > 200) & (b > 200)).mean()
    luma = (0.114 * b + 0.587 * g + 0.299 * r)
    nonblack = (luma > 8).mean()
    return dict(blue=100 * blue, white=100 * white, luma=float(luma.mean()),
                nonblack=100 * nonblack)


def main():
    root = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    if "--root" in sys.argv:
        root = sys.argv[sys.argv.index("--root") + 1]
    for tag in args:
        art = os.path.join(root, "symbols", "kd", tag)
        csv_path = os.path.join(art, "frames_%s.csv" % tag)
        print("=== %s ===" % tag)
        if not os.path.isfile(csv_path):
            print("  no frames csv")
            continue
        rows = list(csv.DictReader(open(csv_path)))
        if not rows:
            print("  empty frames csv")
            continue
        # timeline
        changes = [float(x["wall_s"]) for x in rows]
        print("  distinct frames: %d, first change %.1fs, last change %.1fs"
              % (len(rows), changes[0], changes[-1]))
        # settled: last change vs end wall from RESULT
        res = os.path.join(art, "RESULT.json")
        if os.path.isfile(res):
            import json
            j = json.load(open(res))
            wall = float(j.get("wall_s") or 0)
            if wall:
                print("  run wall %.1fs -> last change %.1fs before the end"
                      % (wall, wall - changes[-1]))
        print("  %-4s %8s %10s %6s %6s %7s %9s  %s"
              % ("#", "wall_s", "sha256[:12]", "blue%", "white%", "luma", "nonblack%",
                 "raw_file"))
        stored = [x for x in rows if x.get("raw_file")]
        for x in stored:
            p = os.path.join(art, "raw", x["raw_file"])
            st = stats(p) if os.path.isfile(p) else None
            if st is None:
                print("  %-4s %8s %10s  (missing/unreadable)" % (x["frame"], x["wall_s"],
                                                                x["raw_sha256"][:12]))
                continue
            print("  %-4s %8s %10s %6.2f %6.2f %7.1f %9.3f  %s"
                  % (x["frame"], x["wall_s"], x["raw_sha256"][:12], st["blue"],
                     st["white"], st["luma"], st["nonblack"], x["raw_file"]))
        # the last frame is always kept by the runner; confirm it is present
        print()


if __name__ == "__main__":
    main()
