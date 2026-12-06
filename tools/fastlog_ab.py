#!/usr/bin/env python3
"""Score the fast-logger re-run of the v32 Windows A/B 'base' arm.

Reads symbols/kd/<tag>/RESULT.json for the ring arm (and optionally the
recorded serial arms) and reports the crash verdict, guest progress and a
Fisher exact test against the recorded arm.

The v32 A/B (docs/MERGE_V32_V33.md) recorded:
    base (A1 off, A2 off/noisy): 3 CRASH / 1 CLEAN  (N=4)
    a1   (A1 on,  A2 off)     : 0 CRASH / 4 CLEAN  (N=4)
    a2   (A1 off, A2 on)      : 0 CRASH / 4 CLEAN  (N=4)
    both                      : 0 CRASH / 4 CLEAN  (N=4)

Usage:
    python tools/fastlog_ab.py --ring-tags fl_ab_r1,fl_ab_r2,fl_ab_r3,fl_ab_r4
"""
import argparse
import json
import math
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RECORDED = {
    'base': (3, 4),
    'a1': (0, 4),
    'a2': (0, 4),
    'both': (0, 4),
}


def fisher_two_sided(a, b, c, d):
    """Fisher exact, two-sided, for [[a,b],[c,d]]."""
    n = a + b + c + d
    def p(a, b, c, d):
        return (math.comb(a + b, a) * math.comb(c + d, c)) / math.comb(n, a + c)
    r1, r2 = a + b, c + d
    c1 = a + c
    lo, hi = max(0, c1 - r2), min(r1, c1)
    p0 = p(a, b, c, d)
    return sum(p(x, r1 - x, c1 - x, r2 - (c1 - x))
               for x in range(lo, hi + 1)
               if p(x, r1 - x, c1 - x, r2 - (c1 - x)) <= p0 + 1e-12)


def load(tag):
    p = os.path.join(ROOT, 'symbols', 'kd', tag, 'RESULT.json')
    if not os.path.exists(p):
        return None
    with open(p, encoding='utf-8') as f:
        return json.load(f)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--ring-tags', required=True)
    ap.add_argument('--serial-tags', default='')
    ap.add_argument('--json', default='')
    args = ap.parse_args()

    ring_tags = [t for t in args.ring_tags.split(',') if t]
    rows = []
    for tag in ring_tags:
        r = load(tag)
        if r is None:
            rows.append({'tag': tag, 'missing': True})
            continue
        g = r.get('guest', {})
        f = r.get('frames', {})
        rows.append({
            'tag': tag,
            'crash': f.get('crash_verdict'),
            'crash_line': f.get('crash_line'),
            'wall_s': r.get('wall_s'),
            'stop_reason': r.get('stop_reason'),
            'exit_count': g.get('exit_count'),
            'ring_bytes': g.get('ring_bytes'),
            'com2_bytes': g.get('com2_bytes'),
            'ring_drops': g.get('ring_drop_lines'),
            'kat': f"{g.get('kat_pass')}/{g.get('kat_fail')}",
            'ring_active': g.get('ring_active'),
            'bochs_sha': r.get('inputs', {}).get('bochs_sha256', '')[:16],
            'efi_sha': r.get('inputs', {}).get('efi_sha256', '')[:16],
        })

    crashes = sum(1 for x in rows if x.get('crash') == 'CRASH')
    n = sum(1 for x in rows if x.get('crash') in ('CRASH', 'CLEAN'))
    print(f"ring arm: {crashes} CRASH / {n - crashes} CLEAN  (N={n})")
    for x in rows:
        print("  " + "  ".join(f"{k}={v}" for k, v in x.items() if k not in ('crash_line',)))
        if x.get('crash_line'):
            print(f"    {x['crash_line']}")

    base_c, base_n = RECORDED['base']
    if n:
        p2 = fisher_two_sided(crashes, n - crashes, base_c, base_n - base_c)
        print(f"\nvs recorded base arm ({base_c}/{base_n}): "
              f"ring {crashes}/{n} Fisher two-sided p={p2:.4f}")
        print("Interpretation: if ring is ~0/4 while base was 3/4, the noisy serial "
              "overhead was a confounder; if ring still crashes ~3/4, it was not.")

    if args.json:
        with open(args.json, 'w') as f:
            json.dump({'rows': rows, 'crashes': crashes, 'n': n}, f, indent=2)
    return 0


if __name__ == '__main__':
    sys.exit(main())
