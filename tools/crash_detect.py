#!/usr/bin/env python3
"""Content-aware crash detector for BX_VGA_RGB (settled-frame) captures.

Why this exists
---------------
The reproduction campaign scored a run as "no crash" by looking for a *change*
in the frame hash against a known BSOD hash.  A Windows bugcheck whose stop
code differs from the reference has a different hash, so a real 0xA at 839 s
was scored clean and was only found by eyeballing the last frame.  Hash equality
is evidence of *a specific* bugcheck, not of "not a bugcheck".

This detector inspects the frame CONTENT:
  * a Windows bugcheck screen is a dominant blue field (B > R and B > G by a
    wide margin) - measured on the reference, 97.6% of pixels are BGR #923D00;
  * it has light text (white-ish pixels spread over many rows);
  * and it CHANGED AND THEN STOPPED CHANGING: the last changed frame is much
    older than the end of the run (the spinner animates, a bugcheck does not).

Verdicts
  CRASH   - known BSOD hash (raw or PNG), OR blue + settled (the campaign's
            0xA case), with text reported as supporting evidence;
  CLEAN   - frames were still changing at the end, or no dominant blue field;
  UNKNOWN - no readable frame / no timing evidence.

Always saves the last frame as <run>/last_frame.bin and .png, so "what was on
screen at the end" is never lost again.

Usage
  python tools/crash_detect.py --run symbols\\kd\\shell3 [--json] [--line]
  python tools/crash_detect.py --tag par_a1 [--json] [--line]     # = symbols/kd/par_a1
  python tools/crash_detect.py --raw x.bin --png x.png [--wall 900]
Exit: 0 clean, 1 crash, 2 unknown/error.  This is a detector, not a test:
symbols/kd and bochstest are shared, so it only reads them and writes
last_frame.* inside the run directory it was given.  --tag exists so a
per-instance (parallel-rig) artefact directory can be scored without knowing
the workspace layout at the call site.
"""
import argparse
import csv
import glob
import json
import os
import struct
import sys
import zlib

try:
    import numpy as np
except ImportError:  # pragma: no cover
    print("crash_detect: numpy is required (the bundled runtime has it)", file=sys.stderr)
    sys.exit(2)

# Reference bugchecks already proven byte-identical in this workspace.
#   raw: symbols/kd/campaign/... and symbols/kd/gb_ctl1_bsod/...
#   png: symbols/kd/campaign/shell3_bsod_0xD1_CI.png
KNOWN_RAW = {
    "A0A9053212B43B4606FB78EE385105235786C83660C3F85857EBDBEBFDFED091":
        "0xD1 DRIVER_IRQL_NOT_LESS_OR_EQUAL / CI.dll (campaign shell3)",
}
KNOWN_PNG = {
    "EE53853C9BB2B02C52EDD6E777DC38777B989D221F014534105FB78447488622":
        "0xD1 CI.dll (campaign shell3_bsod_0xD1_CI.png)",
}

# Tunables, all measured on the reference frames.
BLUE_MIN_FRAC = 0.60       # reference bugcheck: 0.976; spinner-over-logo: ~0.97 too
WHITE_TEXT_FRAC = 0.005    # reference bugcheck: 0.0123; spinner: 0.0018
SETTLE_MIN_S = 45.0        # 0xA at 839 s in a 900 s run settled for 61 s


def sha256_file(path):
    h = __import__("hashlib").sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest().upper()


def write_png(path, width, height, bgrx):
    """BGRX -> RGB PNG, same layout convention as tools/raw2png.py."""
    rgb = bgrx[:, :, [2, 1, 0]]
    raw = b"".join(b"\x00" + rgb[y].tobytes() for y in range(height))

    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr)
                + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


def parse_geom(text, default=(1280, 800, 32)):
    # "1280x800x32,0xC0000000"
    try:
        dims = text.split(",")[0].split("x")
        return int(dims[0]), int(dims[1]), int(dims[2])
    except Exception:
        return default


def frame_stats(bgrx):
    """Blue-dominant fraction, light-text fraction and text row spread."""
    b = bgrx[:, :, 0].astype(np.int16)
    g = bgrx[:, :, 1].astype(np.int16)
    r = bgrx[:, :, 2].astype(np.int16)
    blue = (b >= 100) & (b > r + 60) & (b > g + 30)
    white = (r > 190) & (g > 190) & (b > 190)
    rows = np.nonzero(white.sum(axis=1) > 8)[0]
    return {
        "blue_frac": float(blue.mean()),
        "white_frac": float(white.mean()),
        "text_rows": int(rows.size),
        "text_row_min": int(rows.min()) if rows.size else None,
        "text_row_max": int(rows.max()) if rows.size else None,
        "text_present": bool(white.mean() >= WHITE_TEXT_FRAC
                             and rows.size >= 2
                             and (rows.max() - rows.min()) >= 30),
        "mean_rgb": [round(float(r.mean()), 2), round(float(g.mean()), 2),
                     round(float(b.mean()), 2)],
    }


def read_frame(path, geom):
    w, h, bpp = geom
    n = bpp // 8
    data = np.fromfile(path, dtype=np.uint8)
    need = w * h * n
    if data.size < need:
        return None
    return data[:need].reshape(h, w, n)


def load_run(run_dir):
    """Return (frames, meta, geom) from a capture directory."""
    meta = {}
    meta_path = os.path.join(run_dir, "vgacap_%s.meta.txt"
                             % os.path.basename(run_dir.rstrip("\\/")))
    if not os.path.exists(meta_path):
        cands = glob.glob(os.path.join(run_dir, "vgacap_*.meta.txt"))
        meta_path = cands[0] if cands else None
    if meta_path and os.path.exists(meta_path):
        with open(meta_path, encoding="utf-8", errors="replace") as f:
            for line in f:
                if "=" in line:
                    k, v = line.split("=", 1)
                    meta[k.strip()] = v.strip()
    geom = parse_geom(meta.get("geom", "")) if meta else (1280, 800, 32)
    csvs = sorted(glob.glob(os.path.join(run_dir, "frames_*.csv")))
    frames = []
    if csvs:
        with open(csvs[0], encoding="utf-8", errors="replace") as f:
            frames = list(csv.DictReader(f))
    return frames, meta, geom


def detect(run_dir=None, raw_path=None, png_path=None, wall_s=None):
    out = {
        "run": run_dir or "",
        "raw": raw_path or "",
        "png": png_path or "",
        "known_reference": None,
        "frames": 0,
        "last_frame_s": None,
        "run_wall_s": wall_s,
        "settled_s": None,
        "geom": None,
        "stats": None,
        "last_frame_bin": None,
        "last_frame_png": None,
        "reasons": [],
        "verdict": "UNKNOWN",
    }
    if run_dir:
        frames, meta, geom = load_run(run_dir)
        out["geom"] = list(geom)
        out["frames"] = len(frames)
        if meta.get("wall_s"):
            try:
                out["run_wall_s"] = float(meta["wall_s"])
            except ValueError:
                pass
        last_raw = None
        if frames:
            last = frames[-1]
            out["last_frame_s"] = float(last["wall_s"])
            cand = (last.get("raw_file") or "").strip()
            out["raw"] = os.path.join(run_dir, "raw", cand) if cand else ""
            out["png"] = os.path.join(run_dir, (last.get("png_file") or "").strip())
            if cand and os.path.exists(out["raw"]):
                last_raw = out["raw"]
            else:
                #
                # A malformed final-frame row must not disable scoring.  The
                # runner used to emit `...,frame_082_777s_final,.bin` for the
                # always-kept final frame (a bare `$base + ".bin"` inside the
                # array literal landed the ".bin" in the png column), so the
                # raw name was truncated and the file "did not exist" - which
                # forced a manual `crash_detect.py --raw`.  Fall through to the
                # newest raw/*.bin instead and record why.
                #
                out["reasons"].append(
                    "frames_*.csv last row has no usable raw_file (%r): "
                    "scoring the newest raw/*.bin instead" % cand)
            hashes = {r["raw_sha256"].upper(): r for r in frames}
            if hashes:
                known = [KNOWN_RAW[h] for h in hashes if h in KNOWN_RAW]
                if known:
                    out["known_reference"] = known[0]
                    out["reasons"].append("known BSOD raw hash appears in this run")
            png_hashes = {r["png_sha256"].upper() for r in frames}
            knownp = [KNOWN_PNG[h] for h in png_hashes if h in KNOWN_PNG]
            if knownp:
                out["known_reference"] = out["known_reference"] or knownp[0]
                if "known BSOD raw hash appears in this run" not in out["reasons"]:
                    out["reasons"].append("known BSOD PNG hash appears in this run")
        if last_raw is None:
            bins = sorted(glob.glob(os.path.join(run_dir, "raw", "*.bin")),
                          key=os.path.getmtime)
            if not bins:
                #
                # A hand-copied evidence directory (e.g. symbols/kd/gb_ctl1_bsod)
                # has the frame at the top level, no frames_*.csv.  It has no
                # run clock, so settle cannot be computed - the known-hash and
                # blue+text paths still classify it.
                #
                bins = sorted(glob.glob(os.path.join(run_dir, "*.bin")),
                              key=os.path.getmtime)
            if bins:
                last_raw = bins[-1]
                out["raw"] = last_raw
                if not frames:
                    out["reasons"].append(
                        "no frames_*.csv: treating the newest *.bin as the last frame")
        if not frames:
            for p in sorted(glob.glob(os.path.join(run_dir, "*.png"))):
                h = sha256_file(p)
                if h in KNOWN_PNG:
                    out["known_reference"] = KNOWN_PNG[h]
                    out["reasons"].append("known BSOD PNG hash: %s" % os.path.basename(p))
                    break
        if last_raw is None:
            out["reasons"].append("no frames in this run directory")
            return finalize(out)
        # always keep the last frame, whatever the verdict
        try:
            arr = read_frame(last_raw, geom)
            if arr is not None:
                dst_bin = os.path.join(run_dir, "last_frame.bin")
                with open(dst_bin, "wb") as f:
                    f.write(arr.tobytes())
                out["last_frame_bin"] = dst_bin
                dst_png = os.path.join(run_dir, "last_frame.png")
                write_png(dst_png, geom[0], geom[1],
                          arr[:, :, :3] if arr.shape[2] >= 3 else arr)
                out["last_frame_png"] = dst_png
                out["stats"] = frame_stats(arr)
        except Exception as e:  # pragma: no cover
            out["reasons"].append("could not read/save the last frame: %r" % (e,))
        if out["run_wall_s"] is not None and out["last_frame_s"] is not None:
            out["settled_s"] = round(out["run_wall_s"] - out["last_frame_s"], 1)
    else:
        if raw_path:
            # geom unknown: derive rows if a meta sits next to it, else 1280x800x32
            geom = (1280, 800, 32)
            for cand in glob.glob(os.path.join(os.path.dirname(raw_path), "vgacap_*.meta.txt")):
                with open(cand, encoding="utf-8", errors="replace") as f:
                    for line in f:
                        if line.startswith("geom"):
                            geom = parse_geom(line.split("=", 1)[1].strip())
            out["geom"] = list(geom)
            arr = read_frame(raw_path, geom)
            if arr is None:
                out["reasons"].append("raw file shorter than the geometry")
                return finalize(out)
            out["stats"] = frame_stats(arr)
            out["last_frame_bin"] = raw_path
        if png_path and os.path.exists(png_path):
            h = sha256_file(png_path)
            if h in KNOWN_PNG:
                out["known_reference"] = KNOWN_PNG[h]
                out["reasons"].append("known BSOD PNG hash")
    if out["raw"] and os.path.exists(out["raw"]):
        h = sha256_file(out["raw"])
        if h in KNOWN_RAW:
            out["known_reference"] = KNOWN_RAW[h]
            out["reasons"].append("known BSOD raw hash")
    return finalize(out)


def finalize(out):
    st = out["stats"]
    if out["known_reference"]:
        out["verdict"] = "CRASH"
        out["confidence"] = "high (known reference frame)"
        return out
    if st is None:
        out["reasons"].append("no frame content to inspect")
        out["verdict"] = "UNKNOWN"
        out["confidence"] = "none"
        return out
    blue = st["blue_frac"] >= BLUE_MIN_FRAC
    settled = out["settled_s"] is not None and out["settled_s"] >= SETTLE_MIN_S
    text = st["text_present"]
    if blue:
        out["reasons"].append("dominant blue field (%.1f%% of pixels)" % (100 * st["blue_frac"]))
    else:
        out["reasons"].append("no dominant blue field (%.1f%%)" % (100 * st["blue_frac"]))
    if out["settled_s"] is not None:
        out["reasons"].append("last changed frame %.1fs before the run ended"
                              % out["settled_s"])
    if blue and settled:
        out["verdict"] = "CRASH"
        out["confidence"] = "high" if text else "medium (blue and settled, no text)"
        out["reasons"].append("blue screen changed and then stopped changing")
        if text:
            out["reasons"].append("light text over %d rows" % st["text_rows"])
        return out
    if blue and text and out["settled_s"] is None:
        # No timing evidence (bare frame): a blue field with light text is the
        # bugcheck signature; report it but do not claim a high confidence.
        out["verdict"] = "CRASH"
        out["confidence"] = "medium (blue + text, no run timing)"
        out["reasons"].append("blue field with light text, no run wall clock")
        return out
    out["verdict"] = "CLEAN"
    out["confidence"] = "high"
    if out["settled_s"] is not None and out["settled_s"] < SETTLE_MIN_S:
        out["reasons"].append("the screen was still changing at the end")
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--run", help="capture directory (frames_*.csv + raw/ + meta)")
    ap.add_argument("--tag", help="rig tag: score <root>/symbols/kd/<tag>")
    ap.add_argument("--root", help="workspace root (default: parent of tools/)")
    ap.add_argument("--raw", help="single raw BGRX frame")
    ap.add_argument("--png", help="single PNG frame (hash check only)")
    ap.add_argument("--wall", type=float, help="run wall seconds (with --raw)")
    ap.add_argument("--json", action="store_true", help="machine-readable output")
    ap.add_argument("--line", action="store_true", help="one-line verdict")
    a = ap.parse_args()
    if a.tag and not a.run:
        root = a.root or os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        a.run = os.path.join(root, "symbols", "kd", a.tag)
        if not os.path.isdir(a.run):
            ap.error("no artefact directory for tag '%s' (%s)" % (a.tag, a.run))
    if not a.run and not a.raw and not a.png:
        ap.error("need --run, --tag or --raw/--png")
    r = detect(a.run, a.raw, a.png, a.wall)
    if a.json:
        print(json.dumps(r, indent=2, sort_keys=True))
    elif a.line:
        print("%s %s: %s | %s" % (r["verdict"], r["confidence"],
                                  r["run"] or r["raw"], "; ".join(r["reasons"])))
    else:
        print("=== crash_detect: %s ===" % (r["run"] or r["raw"]))
        print("verdict    : %s (%s)" % (r["verdict"], r["confidence"]))
        if r["known_reference"]:
            print("reference  : %s" % r["known_reference"])
        if r["stats"]:
            s = r["stats"]
            print("blue       : %.1f%%   white: %.2f%%   text rows: %d"
                  % (100 * s["blue_frac"], 100 * s["white_frac"], s["text_rows"]))
        if r["settled_s"] is not None:
            print("settled    : %.1fs (last frame %.1fs, run %.1fs)"
                  % (r["settled_s"], r["last_frame_s"], r["run_wall_s"]))
        print("last frame : %s" % (r["last_frame_bin"] or "-"))
        for reason in r["reasons"]:
            print("  - %s" % reason)
    return 0 if r["verdict"] == "CLEAN" else (1 if r["verdict"] == "CRASH" else 2)


if __name__ == "__main__":
    sys.exit(main())
