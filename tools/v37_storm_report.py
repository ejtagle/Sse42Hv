#!/usr/bin/env python3
"""Turn a [THRU] marker capture into per-phase host microseconds per exit.

The par-rig watcher (tools/thruput_markers.ps1) records the host wall time at
which every `[THRU]` line arrives on COM2.  Between the `P<n> <name>` marker and
the `D<n>` marker of the same phase is that phase's storm plus one serial line
(the `null` phase measures the line itself).  Count comes from the image's
PcdSse42HvExitBenchCount, passed with --count.

Usage:
    python tools/v37_storm_report.py tmp/v37s2_prod_markers.csv --count 20000
    ... [--log bochstest/par/com2_v37s2_prod.out]   # also print BASE/OPS/SECT
"""
import argparse
import re
import sys


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('csv')
    ap.add_argument('--count', type=int, default=20000)
    ap.add_argument('--log', default='')
    args = ap.parse_args()

    p_ms = {}
    d_ms = {}
    names = {}
    for line in open(args.csv, encoding='utf-8', errors='replace'):
        line = line.rstrip('\n')
        if not line or line.startswith('#'):
            continue
        parts = line.split('\t', 1)
        if len(parts) != 2:
            continue
        try:
            ms = float(parts[0])
        except ValueError:
            continue
        m = re.search(r'\[THRU\] P(\d+) (\w+)', parts[1])
        if m:
            p_ms[int(m.group(1))] = ms
            names[int(m.group(1))] = m.group(2)
        m = re.search(r'\[THRU\] D(\d+)', parts[1])
        if m:
            d_ms[int(m.group(1))] = ms

    if not p_ms:
        print(f'{args.csv}: no phases found')
        return 1

    print(f'{"phase":10s} {"host_ms":>10s} {"us/exit":>9s}')
    base = None
    for i in sorted(p_ms):
        if i not in d_ms:
            continue
        us = (d_ms[i] - p_ms[i]) * 1000.0 / args.count
        print(f'{names[i]:10s} {d_ms[i] - p_ms[i]:10.1f} {us:9.1f}')
        if names[i] == 'base2':
            base = us
    if base is not None:
        print(f'\nbase2 (hot steady state) = {base:.1f} us/exit')
        nc = [i for i in names if names[i] == 'nocache']
        if nc and nc[0] in p_ms and nc[0] in d_ms:
            ncus = (d_ms[nc[0]] - p_ms[nc[0]]) * 1000.0 / args.count
            print(f'cache saving (nocache - base2) = {ncus - base:.1f} us/exit')

    if args.log:
        print('\n-- counters --')
        for line in open(args.log, encoding='utf-8', errors='replace'):
            if re.search(r'\[THRU\] (BASE|OPS|SECT|STORMDONE)|fetch cache: (ENABLED|DISABLED)', line):
                print(line.rstrip())
    return 0


if __name__ == '__main__':
    sys.exit(main())
