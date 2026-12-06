#!/usr/bin/env python3
"""Summarize the A/B campaign records (symbols/kd/ab_*/RUN.txt).

Prints one table row per run plus per-arm counts.  Reads only the RUN.txt files;
all values come from bochstest/ab_run.ps1, which parses the KD events and COM2.
"""
import glob
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def parse_run(path):
    d = {}
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = re.match(r"^([a-z_0-9]+)\s*=\s*(.*)$", line.rstrip("\n"))
            if m:
                d[m.group(1)] = m.group(2).strip()
    d["_dir"] = os.path.dirname(path)
    return d


def main():
    pats = sys.argv[1:] or ["ab_a*", "ab_b*"]
    rows = []
    for pat in pats:
        for d in sorted(glob.glob(os.path.join(ROOT, "symbols", "kd", pat))):
            p = os.path.join(d, "RUN.txt")
            if os.path.isfile(p):
                rows.append(parse_run(p))
    if not rows:
        print("no RUN.txt files found")
        return 1
    cols = ["tag", "wall_s", "bochs_stop", "kd_attach_s", "exit_count", "bugcheck_code",
            "bc_p1", "bc_p2", "self_trigger", "kat", "verdict"]
    widths = {c: max(len(c), *(len(str(r.get(c, ""))) for r in rows)) for c in cols}
    print("  ".join(c.ljust(widths[c]) for c in cols))
    for r in rows:
        print("  ".join(str(r.get(c, "")).ljust(widths[c]) for c in cols))
    print()
    for arm in sorted({r["tag"].split("_")[1][0] if "_" in r["tag"] else "?" for r in rows}):
        sel = [r for r in rows if ("_%s" % arm) in r["tag"]]
        n = len(sel)
        bc = [r for r in sel if r.get("bugcheck_code")]
        codes = {}
        for r in bc:
            codes[r["bugcheck_code"]] = codes.get(r["bugcheck_code"], 0) + 1
        trig = sum(int(r.get("self_trigger") or 0) for r in sel)
        print("arm %s: N=%d  bugchecks=%d %s  self_trigger_lines=%d" %
              (arm, n, len(bc), codes or "{}", trig))
    return 0


if __name__ == "__main__":
    sys.exit(main())
