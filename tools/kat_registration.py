#!/usr/bin/env python3
"""KAT registration audit: is every Kat*() test that is DEFINED also CALLED?

An unregistered KAT is worse than a failing one - it silently reports green.
So: collect every `STATIC VOID KatXxx (` definition in EmulatorKAT.c, collect
every `KatXxx ();` call inside EmulatorKAT(), and report the difference.

A defined-but-uncalled function is only a PROBLEM if its body reports a
KAT_PASS/KAT_FAIL result (i.e. it is a test).  A helper that reports nothing is
fine and is listed separately.

This is the check CI runs on every push (see .github/workflows/verify.yml and
docs/CI.md).  The file it audits defaults to the EmulatorKAT.c next to this
script's parent directory, so a fresh checkout needs no arguments; pass a path
to audit another tree.

The number of KAT_PASS call sites printed here is a LOWER BOUND on the runtime
"[KAT] === Summary: N passed ===" total: four tests are table-driven and emit
one PASS per row, so the run-time total is higher than the static site count
(171 vs the 167 sites at the time of writing).  The rig uses the site count as
the floor it asserts against instead of hard-coding a total that goes stale.
"""
import os
import re
import sys

DEFAULT_PATH = os.path.normpath(
    os.path.join(os.path.dirname(os.path.abspath(__file__)), os.pardir,
                 'EmulatorKAT.c'))

DEF = re.compile(r'^STATIC\s+VOID\s+(Kat\w+)\s*\(', re.M)
CALL = re.compile(r'^\s+(Kat\w+)\s*\(\s*\)\s*;', re.M)
PASS = re.compile(r'\bKAT_(?:PASS|FAIL)\s*\(\s*(\w+)')


def body_of(text, start):
    """Brace-match the function body starting at the first '{' after start."""
    i = text.index('{', start)
    depth = 0
    for j in range(i, len(text)):
        if text[j] == '{':
            depth += 1
        elif text[j] == '}':
            depth -= 1
            if depth == 0:
                return text[i:j + 1]
    raise ValueError('unbalanced')


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_PATH
    text = open(path, encoding='utf-8', errors='replace').read()
    defs = [(m.group(1), m.end()) for m in DEF.finditer(text)]
    names = [n for n, _ in defs]

    entry = re.search(r'EFI_STATUS\s+EmulatorKAT\s*\(', text)
    if entry is None:
        print('*** EmulatorKAT() definition not found in %s' % path)
        return 1
    # Slice from the definition to the summary line: the runner is a flat list
    # of calls, and brace matching is fooled by '{' / '}' inside DEBUG format
    # strings.  Everything between the two is the registered set.
    summary = text.index('[KAT] === Summary')
    runner = text[entry.start():summary]
    registered = set(CALL.findall(runner))

    print('definitions            : %d (%d unique)' % (len(names), len(set(names))))
    print('calls in the KAT runner: %d (unique tests)' % len(registered))
    print('KAT_PASS sites in file  : %d (runtime total is >= this; table-driven '
          'tests add one row each)' % len(re.findall(r'\bKAT_PASS\s*\(', text)))

    dupes = sorted({n for n in names if names.count(n) > 1})
    never = [(n, pos) for n, pos in defs if n not in registered]
    ghosts = sorted(registered - set(names))

    tests, helpers = [], []
    for n, pos in never:
        b = body_of(text, pos)
        (tests if PASS.search(b) else helpers).append(n)

    if dupes:
        print('DUPLICATE definitions  : %s' % ', '.join(dupes))
    if ghosts:
        print('CALLED BUT NOT DEFINED : %s' % ', '.join(ghosts))
    if helpers:
        print('uncalled helpers (no result reported, harmless): %s'
              % ', '.join(sorted(helpers)))
    if tests:
        print('*** UNREGISTERED TESTS : %s' % ', '.join(sorted(tests)))

    # Result labels: a label legitimately appears twice inside ONE test (the
    # KAT_PASS and the KAT_FAIL branch name it).  What must not happen is two
    # different tests owning the same label.
    owner = {}
    per_func = {}
    for n, pos in defs:
        b = body_of(text, pos)
        labs = set(l for l in PASS.findall(b) if l != 'name')
        per_func[n] = labs
        for l in labs:
            owner.setdefault(l, set()).add(n)
    shared = {l: f for l, f in owner.items() if len(f) > 1}
    all_labels = set(owner)
    print('distinct result labels       : %d' % len(all_labels))
    print('tests reporting >=1 label    : %d' % sum(1 for v in per_func.values() if v))
    if shared:
        for l, f in sorted(shared.items()):
            print('LABEL OWNED BY >1 TEST       : %s -> %s' % (l, ', '.join(sorted(f))))

    ok = not tests and not ghosts and not dupes and not shared
    print('REGISTRATION AUDIT:', 'clean' if ok else 'PROBLEMS ABOVE')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
