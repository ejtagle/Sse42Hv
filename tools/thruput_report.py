#!/usr/bin/env python3
"""Turn a thruput marker capture into the exit-path cost table.

Input: the CSV written by tools/thruput_markers.ps1 (`host_ms<TAB>line`), i.e.
the host wall time at which each `[THRU] ...` serial line arrived, plus the
run's own log lines for the guest-tsc values.

Output:
  * primitive unit costs (host microseconds per call) from the CAL loops;
  * the per-phase PCMPISTRI storm wall time and the per-exit host cost;
  * per-exit primitive counts and tsc section shares from the OPS/SECT lines.

Usage:
    python tools/thruput_report.py <markers.csv> [--log <com2.out>]
"""
import argparse
import re
import sys


def load_markers(path):
    rows = []
    with open(path, 'r', errors='replace') as f:
        for line in f:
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
            rows.append((ms, parts[1]))
    return rows


def parse_thru(rows):
    """Split the marker stream into CAL items and storm phases in arrival order."""
    cal = []      # (index, name, t_start_ms, t_end_ms)
    storm = []    # (index, name, t_start_ms, t_end_ms, guest_ticks)
    open_cal = {}
    open_storm = {}
    for ms, text in rows:
        m = re.search(r'\[THRU\]\s*(.*)$', text)
        if not m:
            continue
        payload = m.group(1).strip()
        if not payload:
            continue
        parts = payload.split(None, 1)
        tag = parts[0]
        rest = parts[1].strip() if len(parts) > 1 else ''
        mc = re.fullmatch(r'C(\d+)', tag)
        if mc:
            open_cal[int(mc.group(1))] = (ms, rest)
            continue
        mc = re.fullmatch(r'c(\d+)', tag)
        if mc:
            i = int(mc.group(1))
            if i in open_cal:
                t0, name = open_cal.pop(i)
                cal.append((i, name, t0, ms))
            continue
        mp = re.fullmatch(r'P(\d+)', tag)
        if mp:
            open_storm[int(mp.group(1))] = (ms, rest, None)
            continue
        md = re.fullmatch(r'D(\d+)', tag)
        if md:
            i = int(md.group(1))
            ticks = None
            mt = re.search(r't=(\d+)', rest)
            if mt:
                ticks = int(mt.group(1))
            if i in open_storm:
                t0, name, _ = open_storm.pop(i)
                storm.append((i, name, t0, ms, ticks))
            continue
    return cal, storm


def fmt_us(x):
    return f'{x:9.2f}'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('markers')
    ap.add_argument('--log', default=None,
                    help='COM2 capture, for the OPS/SECT/COUNT lines')
    ap.add_argument('--count', type=int, default=None,
                    help='exits per storm phase (default: parse STORMSTART)')
    args = ap.parse_args()

    rows = load_markers(args.markers)
    cal, storm = parse_thru(rows)

    text = ''
    if args.log:
        with open(args.log, 'r', errors='replace') as f:
            text = f.read()

    count = args.count
    if count is None:
        m = re.search(r'STORMSTART count=(\d+)', text or '')
        if m:
            count = int(m.group(1))

    # marker (serial line) cost: the median of the "no loop" CAL intervals.
    line_costs = []
    for i, name, t0, t1 in cal:
        if name.startswith('null'):
            line_costs.append(t1 - t0)
    for i, name, t0, t1, ticks in storm:
        if name == 'null':
            line_costs.append(t1 - t0)
    line_costs.sort()
    line_us = (line_costs[len(line_costs) // 2] * 1000.0) if line_costs else 0.0
    print(f'# serial marker line cost (median of the null phases): {line_us:.1f} us')
    print()

    if cal:
        print('# primitive calibration (host wall time per call, marker cost removed)')
        print('#   loop                 iters         ms        us/call')
        iters_re = re.compile(r'C\d+\s+\S+')
        for i, name, t0, t1 in cal:
            if name.startswith('null'):
                print(f'#   {name:<18} {"-":>10} {t1 - t0:10.2f} {fmt_us(max(0.0, (t1 - t0) * 1000 - line_us))}')
                continue
            # iterations come from the driver's table; the caller passes them
            n = CAL_ITERS.get(name)
            us = max(0.0, (t1 - t0) * 1000.0 - line_us)
            per = (us / n) if n else 0.0
            print(f'#   {name:<18} {n if n else "-":>10} {t1 - t0:10.2f} {fmt_us(per)}'
                  + (f'   ({per * 1000:.0f} ns)' if n else ''))
        print()

    if storm:
        print('# PCMPISTRI exit storm phases (host wall time)')
        print('#  phase        exits        ms      us/exit    guest-ticks/exit')
        base_us_per_exit = None
        for i, name, t0, t1, ticks in storm:
            ms = t1 - t0
            us = max(0.0, ms * 1000.0 - line_us)
            if name == 'null':
                print(f'  {i:>2} {name:<10} {0:>8} {ms:10.2f} {fmt_us(0.0)}')
                continue
            per = (us / count) if count else 0.0
            tpe = (ticks / count) if (count and ticks) else 0
            print(f'  {i:>2} {name:<10} {count:>8} {ms:10.2f} {fmt_us(per)} {tpe:14.0f}')
            if name == 'base':
                base_us_per_exit = per
        if base_us_per_exit:
            print()
            print(f'# base: {base_us_per_exit:.2f} us host per exit')
            for i, name, t0, t1, ticks in storm:
                if name in ('null', 'base'):
                    continue
                us = max(0.0, (t1 - t0) * 1000.0 - line_us)
                per = (us / count) if count else 0.0
                print(f'# ablation {name:<8}: {per:8.2f} us/exit  '
                      f'-> saves {base_us_per_exit - per:8.2f} us/exit '
                      f'({(base_us_per_exit - per) / base_us_per_exit * 100:5.1f}%)')

    # OPS / SECT / BASE lines
    if text:
        for key in ('COUNT', 'BASE', 'OPS', 'SECT'):
            for line in text.splitlines():
                if f'[THRU] {key}' in line:
                    print()
                    print('# ' + line.strip())
                    break


# Iteration counts are the driver's mCalItems table (VmxBench.c).  Keep in
# sync when changing the driver.
CAL_ITERS = {
    'tsc': 1000000,
    'cpuid1': 200000,
    'cpuid0b': 200000,
    'rdmsr_gs': 200000,
    'vmread': 200000,
    'vmwrite': 200000,
    'vmxread': 200000,
    'vmxwrite': 200000,
    'cpuindex': 200000,
    'gueststate': 200000,
    'fxsave': 200000,
    'fxrestore': 200000,
    'emustream': 50000,
    'fetch': 50000,
    'dataread': 50000,
}


if __name__ == '__main__':
    main()
