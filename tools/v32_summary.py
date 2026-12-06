#!/usr/bin/env python3
"""Summarise one v32 Windows/rig run for the audit report.

Usage: python tools/v32_summary.py <tag> [--rig]
Reads symbols/kd/<tag>/ (vga runs) or symbols/kd/v32_<tag>/ + bochstest logs (rigs).
Prints: crash verdict, COM2 size, exit-reason line, reason-1 evidence, EFER-field
failure lines, CR3 trace lines, ROOT-IF-SET, KAT counts.
"""
import glob
import os
import re
import sys

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def find_logs(tag, rig):
    out = []
    if rig:
        cands = [
            os.path.join(root, 'bochstest', 'com2_v32_' + tag + '.out'),
            os.path.join(root, 'symbols', 'kd', 'v32_' + tag, 'com2_v32_' + tag + '.out'),
        ]
        for p in cands:
            if os.path.isfile(p):
                out.append(p)
        if not out:
            for p in glob.glob(os.path.join(root, 'bochstest', 'com2_v32_*_' + tag + '.out')):
                out.append(p)
    else:
        out += glob.glob(os.path.join(root, 'symbols', 'kd', tag, 'com2*.out'))
        out += glob.glob(os.path.join(root, 'bochstest', 'com2_w_' + tag + '.out'))
    return sorted(set(out))


def count(path, pat):
    n = 0
    last = ''
    rx = re.compile(pat)
    with open(path, 'r', errors='replace') as f:
        for line in f:
            if rx.search(line):
                n += 1
                last = line.strip()
    return n, last


def main():
    tag = sys.argv[1]
    rig = '--rig' in sys.argv
    print('tag:', tag, '(rig)' if rig else '(windows)')
    if not rig:
        metas = glob.glob(os.path.join(root, 'symbols', 'kd', tag, 'vgacap_*.meta.txt'))
        if metas:
            txt = open(metas[0], errors='replace').read()
            for key in ('wall_s', 'stopReason', 'frames', 'writes', 'lastWriteAge_s',
                        'crash_verdict', 'loadfile', 'image'):
                m = re.search(r'^' + key + r'\s*=\s*(.+)$', txt, re.M)
                if m:
                    print(f'  {key}: {m.group(1).strip()}')
    logs = find_logs(tag, rig)
    if not logs:
        print('  no COM2 log found')
        return
    path = logs[0]
    size = os.path.getsize(path)
    print(f'  com2: {path}  {size:,} B  (serial time @115200 ~ {size*10/115200:.1f}s)')
    n, last = count(path, r'exits=')
    if n:
        print(f'  heartbeats: {n}  last: {last}')
    for label, pat in [
        ('reason-1 exit evidence', r'ext-intr raw|injecting vector|window pending'),
        ('EFER-field VMWRITE failures', r'VMWRITE field=0x2806'),
        ('CR3 trace lines', r'CR3[w|r] #'),
        ('ROOT-IF-SET', r'ROOT-IF-SET'),
        ('VM86 arming ON', r'VM86 interrupt arming ON'),
        ('VM86 arming OFF', r'VM86 interrupt arming OFF'),
        ('KAT PASS', r'\[KAT\] PASS'),
        ('KAT FAIL', r'\[KAT\] FAIL'),
        ('VM-entry failure', r'VM-entry failure'),
        ('triple fault', r'GUEST TRIPLE FAULT'),
    ]:
        n, last = count(path, pat)
        print(f'  {label}: {n}' + (f'   last: {last[:140]}' if n and label in
                                   ('reason-1 exit evidence', 'ROOT-IF-SET',
                                    'VM86 arming ON', 'VM86 arming OFF') else ''))


if __name__ == '__main__':
    main()
