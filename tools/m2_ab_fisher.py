#!/usr/bin/env python3
"""JOB 2 A/B scoring: exact counts per arm + Fisher's exact test.

Arms (see bochstest/par/specs/m2_ab_n4.json):
    base  A1 off, A2 off
    a1    A1 on,  A2 off
    a2    A1 off, A2 on
    both  A1 on,  A2 on

Each run is scored by tools/crash_detect.py (content-aware) and the verdict is
recorded in symbols/kd/<tag>/RESULT.json -> frames.crash_verdict.  A run counts
as a CRASH iff that verdict is CRASH; CLEAN and UNKNOWN are both "no crash
observed" (UNKNOWN is reported separately so a run that produced no readable
frame cannot silently look like a pass).

Fisher's exact test is computed exactly with integer factorials (the tables are
tiny), two-sided by summing the probability of every table at least as extreme,
plus the one-sided p for "this arm crashes less often than the baseline".

Exit code: 0 always (this is a scoring report, not a gate).
"""
import json
import math
import os
import sys

ROOT = r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
ARMS = ["base", "a1", "a2", "both"]
LABEL = {
    "base": "A1 off, A2 off (baseline)",
    "a1":   "A1 on,  A2 off",
    "a2":   "A1 off, A2 on",
    "both": "A1 on,  A2 on  (shipped)",
}


def read_run(tag):
    p = os.path.join(ROOT, "symbols", "kd", tag, "RESULT.json")
    if not os.path.exists(p):
        return None
    with open(p, encoding="utf-8", errors="replace") as f:
        j = json.load(f)
    fr = j.get("frames") or {}
    return {
        "tag": tag,
        "verdict": fr.get("crash_verdict") or "?",
        "crash_line": fr.get("crash_line") or "",
        "exit": j.get("bochs_exit"),
        "wall_s": j.get("wall_s"),
        "stop": j.get("stop_reason"),
        "distinct": fr.get("distinct"),
        "cpus": (j.get("guest") or {}).get("cpus_detected"),
        "exits": (j.get("guest") or {}).get("exit_count"),
    }


def fisher_two_sided(a, b, c, d):
    """Exact two-sided Fisher for [[a,b],[c,d]]; returns (p_two, p_one_less)."""
    n = a + b + c + d
    r1, r2 = a + b, c + d
    c1, c2 = a + c, b + d
    def p_of(x):
        # x = top-left count; y is determined
        y = r1 - x
        z = c1 - x
        w = r2 - z
        if min(x, y, z, w) < 0:
            return 0.0
        return (math.comb(r1, x) * math.comb(r2, z)) / math.comb(n, c1)
    p_obs = p_of(a)
    p_two = 0.0
    p_less = 0.0
    for x in range(0, min(r1, c1) + 1):
        p = p_of(x)
        if p <= p_obs * (1 + 1e-9):
            p_two += p
        if x <= a:
            p_less += p
    return p_two, p_less


def main():
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 4
    rows = {a: [] for a in ARMS}
    for a in ARMS:
        for i in range(1, n + 1):
            r = read_run("m2%s%d" % (a, i))
            if r:
                rows[a].append(r)

    print("=== per-run verdicts (crash_detect, content-aware) ===")
    print("%-6s %-7s %-8s %-8s %-7s %6s %5s %6s  %s" %
          ("arm", "tag", "verdict", "stop", "bochs", "wall", "cpus", "exits", "crash_line"))
    for a in ARMS:
        for r in rows[a]:
            print("%-6s %-7s %-8s %-8s %-7s %6s %5s %6s  %s" %
                  (a, r["tag"], r["verdict"], r["stop"], r["exit"], r["wall_s"],
                   r["cpus"], r["exits"], (r["crash_line"] or "")[:90]))
        if not rows[a]:
            print("%-6s (no runs found)" % a)
    print()

    def counts(a):
        v = [r["verdict"] for r in rows[a]]
        return v.count("CRASH"), v.count("CLEAN"), v.count("UNKNOWN"), len(v)

    print("=== counts ===")
    print("%-6s %-30s %6s %6s %7s %5s" % ("arm", "", "CRASH", "CLEAN", "UNKNOWN", "N"))
    for a in ARMS:
        c, cl, u, tot = counts(a)
        print("%-6s %-30s %6d %6d %7d %5d" % (a, LABEL[a], c, cl, u, tot))
    print()

    cb, _, _, nb = counts("base")
    print("=== Fisher exact test vs baseline (two-sided; one-sided for 'fewer crashes') ===")
    print("%-6s %14s %14s %12s %12s" % ("arm", "table", "p (two-sided)", "p (one-sided)", "note"))
    for a in ARMS:
        if a == "base":
            continue
        ca, _, _, na = counts(a)
        # table: [[crashes_arm, clean_arm],[crashes_base, clean_base]]
        b_ok = nb - cb
        a_ok = na - ca
        p2, p1 = fisher_two_sided(ca, a_ok, cb, b_ok)
        note = ""
        if na == 0 or nb == 0:
            note = "no data"
        elif min(ca + a_ok, cb + b_ok) == 0:
            note = "empty arm"
        print("%-6s %14s %14.4f %12.4f %12s" %
              (a, "%d/%d vs %d/%d" % (ca, ca + a_ok, cb, cb + b_ok), p2, p1, note))
    print()
    print("NOTE: N=%d per arm.  With baseline at %d/%d, only a very large effect can" % (n, cb, nb))
    print("      reach p<0.05; 4 vs 4 has very little power.  Treat any p as")
    print("      descriptive, not as a significance claim.")
    return 0


if __name__ == '__main__':
    sys.exit(main())
