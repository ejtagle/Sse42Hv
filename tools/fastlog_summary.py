#!/usr/bin/env python3
"""Summarise the fast-log-transport runs from symbols/kd/<tag>/RESULT.json.

Usage:
    python tools/fastlog_summary.py [--tags t1,t2,...] [--csv out.csv]
"""
import argparse
import glob
import json
import os
import sys


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--root', default=os.path.join(os.path.dirname(__file__), '..', 'symbols', 'kd'))
    ap.add_argument('--tags', default='')
    ap.add_argument('--csv', default='')
    args = ap.parse_args()

    if args.tags:
        tags = [t.strip() for t in args.tags.split(',') if t.strip()]
    else:
        tags = [os.path.basename(p) for p in glob.glob(os.path.join(args.root, 'fl_*'))]

    rows = []
    for tag in sorted(tags):
        p = os.path.join(args.root, tag, 'RESULT.json')
        if not os.path.exists(p):
            rows.append({'tag': tag, 'note': 'no RESULT.json'})
            continue
        with open(p, encoding='utf-8') as f:
            r = json.load(f)
        g = r.get('guest', {})
        rows.append({
            'tag': tag,
            'mode': r.get('mode'),
            'transport': r.get('inputs', {}).get('transport'),
            'stop': r.get('stop_reason'),
            'wall_s': r.get('wall_s'),
            'guest_uptime_s': g.get('guest_uptime_s'),
            'com2_bytes': g.get('com2_bytes'),
            'ring_bytes': g.get('ring_bytes'),
            'ring_drop_lines': g.get('ring_drop_lines'),
            'ring_skip_lines': g.get('ring_skip_lines'),
            'ring_active': g.get('ring_active'),
            'run_init': g.get('run_init'),
            'wake_ok': g.get('s3init_wake_ok'),
            'kat': f"{g.get('kat_pass')}/{g.get('kat_fail')}",
            'exit_count': g.get('exit_count'),
            'crash': r.get('frames', {}).get('crash_verdict'),
            'contended': r.get('contended'),
            'ring_sha': g.get('ring_sha256', '')[:16],
            'com2_sha': g.get('com2_sha256', '')[:16],
        })

    cols = ['tag', 'mode', 'transport', 'stop', 'wall_s', 'guest_uptime_s', 'com2_bytes', 'ring_bytes',
            'ring_drop_lines', 'ring_skip_lines', 'ring_active', 'run_init', 'wake_ok', 'kat',
            'exit_count', 'crash', 'contended', 'ring_sha', 'com2_sha']
    if args.csv:
        import csv
        with open(args.csv, 'w', newline='', encoding='utf-8') as f:
            w = csv.DictWriter(f, fieldnames=cols, extrasaction='ignore')
            w.writeheader()
            w.writerows(rows)
    for r in rows:
        print('  '.join(f"{c}={r.get(c)}" for c in cols if c in r))
    return 0


if __name__ == '__main__':
    sys.exit(main())
