#!/usr/bin/env python3
"""Mechanical merge audit (content-level, position-independent).

For every file both sides touched, compare

    diff(base -> branchA)   with   diff(branchB -> merged)

as multisets of added ('+') and removed ('-') lines, hunk headers aside.  Also
the mirror image, diff(base -> branchB) vs diff(branchA -> merged), so a lost
change on either side shows up.  Position-only differences (a hunk that moved)
do not count; a line that is missing, duplicated or altered does.

Run it from the merged working tree: "merged" is the working tree, so branchA
and branchB must be the two parents' *pre-merge* tips.

Default arguments reproduce the first merge this tool was written for
(sse41-full into master).  Pass --base/--a/--b for another merge:

    python tools/merge_audit.py --base 47a7ba4 \
        --a v32-interrupts --b v33-nmi-tsc

With --a/--b given, the file list defaults to every file either side touched
(union), not just the overlap: a file only one side touched must still come out
of the merge byte-identical in content.

Exit code 0 iff every difference is empty, else 1 with the offending lines.
"""
import argparse
import collections
import subprocess
import sys

DEFAULT_BASE = '1a750d0'
DEFAULT_A = 'c4b73d3'          # sse41-full tip
DEFAULT_B = '20bd9cc'          # master tip before that merge
DEFAULT_FILES = ['Cpuid.c', 'Emulator.c', 'Emulator.h', 'EmulatorKAT.c',
                 'VmxExit.c', 'Xsave.c']


def git(*args):
    return subprocess.run(('git',) + args, capture_output=True, text=True,
                          check=True).stdout


def sides(diff_text):
    added = collections.Counter()
    removed = collections.Counter()
    for line in diff_text.splitlines():
        if line.startswith('+++') or line.startswith('---'):
            continue
        if line.startswith('+'):
            added[line[1:]] += 1
        elif line.startswith('-'):
            removed[line[1:]] += 1
    return added, removed


def audit(label, left, right, ok):
    addL, remL = sides(git('diff', '-U0', *left))
    addR, remR = sides(git('diff', '-U0', *right))
    bad = False
    for what, l, r in (('+', addL, addR), ('-', remL, remR)):
        missing = l - r            # in the left diff, not in the right one
        extra = r - l
        if missing or extra:
            bad = True
            print(f'  [{what}] {label}: MISSING from merged-side diff: '
                  f'{sum(missing.values())} line(s); UNEXPECTED: '
                  f'{sum(extra.values())} line(s)')
            for line, n in sorted(missing.items()):
                print(f'        missing  x{n}: {line[:160]}')
            for line, n in sorted(extra.items()):
                print(f'        extra    x{n}: {line[:160]}')
    if not bad:
        print(f'  [OK]  {label}: added/removed line sets identical '
              f'({sum(addL.values())} +, {sum(remL.values())} -)')
    return ok and not bad


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--base', default=DEFAULT_BASE)
    p.add_argument('--a', default=DEFAULT_A)
    p.add_argument('--b', default=DEFAULT_B)
    p.add_argument('--files', nargs='*', default=None,
                   help='files to audit (default: union of the two diffstats)')
    args = p.parse_args()

    files = args.files
    if files is None:
        if (args.base, args.a, args.b) == (DEFAULT_BASE, DEFAULT_A, DEFAULT_B):
            files = DEFAULT_FILES
        else:
            touched = set(git('diff', '--name-only', args.base + '..' + args.a)
                          .split())
            touched |= set(git('diff', '--name-only',
                               args.base + '..' + args.b).split())
            files = sorted(touched)
            print('auditing %d file(s) touched by either side: %s'
                  % (len(files), ', '.join(files)))
            print()

    ok = True
    for f in files:
        print(f'== {f} ==')
        ok = audit(f'base->A  vs B->merged  ({f})',
                   (args.base, args.a, '--', f), (args.b, '--', f), ok)
        ok = audit(f'base->B  vs A->merged  ({f})',
                   (args.base, args.b, '--', f), (args.a, '--', f), ok)
    print()
    for f in files:
        try:
            text = open(f, encoding='utf-8', errors='replace').read()
        except OSError:
            continue
        for marker in ('<<<<<<< ', '>>>>>>> ', '\n=======\n'):
            if marker in text:
                print(f'CONFLICT MARKER LEFT IN {f}: {marker!r}')
                ok = False
    print('AUDIT RESULT:', 'clean' if ok else 'differences reported above')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
