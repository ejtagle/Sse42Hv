#!/usr/bin/env python3
"""Score a whole capture campaign with the content-aware crash detector.

This replaces the old "crash = frame hash changed" automation.  Every run
directory is classified by tools/crash_detect.py (known BSOD hashes + dominant
blue field + "changed and then stopped changing"), and every run's last frame is
materialised as <run>/last_frame.bin/.png, so a run can never again be scored
clean purely because its bugcheck hash was new.

Usage
  python tools/campaign_score.py --glob "symbols/kd/v31w*"
  python tools/campaign_score.py symbols/kd/shell3 symbols/kd/ab_a2
  python tools/campaign_score.py --glob "symbols/kd/v31w*" --json > score.json

Exit: 0 if no CRASH (or all CLEAN/UNKNOWN), 1 if any CRASH.
"""
import argparse
import glob
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import crash_detect  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dirs", nargs="*", help="capture run directories")
    ap.add_argument("--glob", action="append", default=[],
                    help="glob of run directories (can repeat)")
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()

    targets = list(a.dirs)
    for pat in a.glob:
        targets.extend(sorted(p for p in glob.glob(pat) if os.path.isdir(p)))
    # de-dupe, keep order
    seen = set()
    targets = [t for t in targets if not (t in seen or seen.add(t))]
    if not targets:
        ap.error("no run directories (give paths or --glob)")

    rows = []
    for t in targets:
        r = crash_detect.detect(run_dir=t)
        rows.append({
            "tag": os.path.basename(os.path.normpath(t)),
            "dir": t,
            "verdict": r["verdict"],
            "confidence": r["confidence"],
            "blue_frac": (r["stats"] or {}).get("blue_frac"),
            "settled_s": r["settled_s"],
            "known_reference": r["known_reference"],
            "reasons": r["reasons"],
            "last_frame_bin": r["last_frame_bin"],
            "last_frame_png": r["last_frame_png"],
        })

    if a.json:
        print(json.dumps(rows, indent=2, sort_keys=True))
    else:
        print("%-24s %-8s %-34s %-6s %-9s %s"
              % ("tag", "verdict", "confidence", "blue%", "settled_s", "reason"))
        for r in rows:
            blue = "-" if r["blue_frac"] is None else "%.0f%%" % (100 * r["blue_frac"])
            settled = "-" if r["settled_s"] is None else "%.0f" % r["settled_s"]
            reason = "; ".join(r["reasons"][:2])
            print("%-24s %-8s %-34s %-6s %-9s %s"
                  % (r["tag"], r["verdict"], r["confidence"][:34], blue, settled, reason))

    crashes = [r for r in rows if r["verdict"] == "CRASH"]
    print("\n%d run(s): %d CRASH, %d CLEAN, %d UNKNOWN"
          % (len(rows), len(crashes),
             sum(1 for r in rows if r["verdict"] == "CLEAN"),
             sum(1 for r in rows if r["verdict"] == "UNKNOWN")))
    return 1 if crashes else 0


if __name__ == "__main__":
    sys.exit(main())
