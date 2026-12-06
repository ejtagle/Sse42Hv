#!/usr/bin/env python3
"""Compare a serial DEBUG log with a memory-ring DEBUG log.

The two transports carry the same DEBUG() bytes, so the interesting question
is whether the ring lost, tore, duplicated or reordered anything.  A strict
line-for-line comparison is NOT the right test: the hypervisor's own log
contains run-to-run varying values (arena/stack addresses, VM-exit counters)
and bursty repeated lines whose count depends on guest timing - two SERIAL
runs differ the same way, and the transport itself changes timing.  This tool
therefore reports several increasingly strict measures:

  exact          identical bytes after the transport banner
  class-set      the set of "message classes" (each line with every hex/decimal
                 number masked) is identical
  class-order    the *sequence* of message classes is identical
  lcs-ratio      difflib ratio over the masked line sequences
  gaps           host-emitted "[bx ring: ...]" loss markers (must be 0)
  missing        classes present in the serial log and absent from the ring
  extra          classes present in the ring log and absent from the serial log

With --baseline <serial2> the same numbers are computed for serial-vs-serial,
which is what the ring numbers should be judged against: the transport is
equivalent when its comparison is no worse than the serial-vs-serial run.

Usage:
    python tools/compare_ring_log.py serial.log ring.log [--baseline serial2.log] [--json out]
Exit 0 when the ring has no gap markers and no missing/extra message classes.
"""
import argparse
import difflib
import json
import re
import sys

BANNER = '[Sse42Hv] debug transport:'
RING_MARK = '[bx ring:'

# Mask everything that legitimately varies between runs: hex numbers, decimal
# numbers and the instruction-byte dumps.  The dumps are guest memory read at
# an address that depends on the VM86 CS base, so the same dump site can show
# different bytes on two boots (it is data, not a message identity).
RE_HEX = re.compile(r'0x[0-9A-Fa-f]+')
RE_DEC = re.compile(r'(?<![0-9A-Za-z_.])\d+(?![0-9A-Za-z_.])')
RE_DUMP = re.compile(r'^(.*?\bprev:) .*$')


def load(path, only_prefix=''):
    with open(path, 'rb') as f:
        raw = f.read()
    lines = raw.decode('utf-8', 'replace').splitlines()
    banners = [l for l in lines if l.startswith(BANNER)]
    gaps = [l for l in lines
            if l.startswith(RING_MARK) and 'guest re-armed' not in l and 'guest announced' not in l]
    body = [l for l in lines if not l.startswith(BANNER) and not l.startswith(RING_MARK)]
    if only_prefix:
        # Firmware debug output can share the same UART (OVMF writes its BdsDxe
        # text to 0x2F8 too); it is not part of the driver's DEBUG path and it
        # must not count as a ring/serial difference.
        body = [l for l in body if l.startswith(only_prefix)]
    return raw, body, banners, gaps


def mask(line):
    line = RE_DUMP.sub(r'\1 <bytes>', line)
    return RE_DEC.sub('<n>', RE_HEX.sub('<h>', line))


def classes(lines):
    out = []
    for l in lines:
        m = mask(l)
        if not out or out[-1] != m:
            out.append(m)          # collapse runs: burst counts are timing
    return out


def compare(a_lines, b_lines):
    ca, cb = classes(a_lines), classes(b_lines)
    sa, sb = set(ca), set(cb)
    matcher = difflib.SequenceMatcher(None, ca, cb, autojunk=False)
    return {
        'lines': [len(a_lines), len(b_lines)],
        'classes': [len(ca), len(cb)],
        'class_sets_equal': sa == sb,
        'class_sequence_equal': ca == cb,
        'lcs_ratio': round(matcher.ratio(), 4),
        'missing_in_second': sorted(sa - sb)[:10],
        'extra_in_second': sorted(sb - sa)[:10],
        'missing_count': len(sa - sb),
        'extra_count': len(sb - sa),
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('serial')
    ap.add_argument('ring')
    ap.add_argument('--baseline', default='', help='a second SERIAL log, for the natural-variance baseline')
    ap.add_argument('--only-prefix', default='', help='keep only body lines starting with this prefix')
    ap.add_argument('--json', default='')
    args = ap.parse_args()

    raw_s, s_body, s_ban, _ = load(args.serial, args.only_prefix)
    raw_r, r_body, r_ban, r_gaps = load(args.ring, args.only_prefix)
    s_sorted = sorted(s_body)
    r_sorted = sorted(r_body)

    out = {
        'serial': {'path': args.serial, 'bytes': len(raw_s), 'lines': len(s_body), 'banners': len(s_ban)},
        'ring': {'path': args.ring, 'bytes': len(raw_r), 'lines': len(r_body), 'banners': len(r_ban)},
        'exact_identical': s_body == r_body,
        'ring_gap_markers': len(r_gaps),
        'ring_gap_marker_lines': r_gaps[:8],
        'serial_vs_ring': compare(s_body, r_body),
    }
    verdict = True
    cmp = out['serial_vs_ring']
    if r_gaps:
        verdict = False
    if cmp['missing_count'] or cmp['extra_count']:
        verdict = False
    if args.baseline:
        raw_b, b_body, _, _ = load(args.baseline)
        base = compare(s_body, b_body)
        out['baseline'] = {'path': args.baseline, 'bytes': len(raw_b), 'lines': len(b_body)}
        out['serial_vs_serial'] = base
    out['verdict'] = 'EQUIVALENT' if verdict else 'DIFFERS'
    print(json.dumps(out, indent=2))
    if args.json:
        with open(args.json, 'w') as f:
            json.dump(out, f, indent=2)
    return 0 if verdict else 1


if __name__ == '__main__':
    sys.exit(main())
