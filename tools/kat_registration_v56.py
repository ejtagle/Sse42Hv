#!/usr/bin/env python3
"""KAT registration audit: is every Kat*() test that is DEFINED also CALLED?

An unregistered KAT is worse than a failing one - it silently reports green.
So: collect every `STATIC VOID KatXxx (` definition in EmulatorKAT.c, collect
every `KatXxx ();` call inside the entry point, and report the difference.

A defined-but-uncalled function is only a PROBLEM if its body reports a
KAT_PASS/KAT_FAIL result (i.e. it is a test).  A helper that reports nothing is
fine and is listed separately.

Also reports the number of distinct KAT_PASS labels, which is what the runtime
"[KAT] === Summary: N passed ===" total is built from - so the expected total
is one more than ... no, exactly this count, plus the PCMPxSTRx rows are one
label per group.
"""
import re
import sys

PATH = r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe_v56\EmulatorKAT.c"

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
    text = open(PATH, encoding='utf-8', errors='replace').read()
    defs = [(m.group(1), m.end()) for m in DEF.finditer(text)]
    names = [n for n, _ in defs]
    calls = CALL.findall(text)

    summary = text.index('[KAT] === Summary')
    body = text[text.rindex('VOID', 0, summary):summary]
    registered = set(CALL.findall(body))

    print('definitions            : %d (%d unique)' % (len(names), len(set(names))))
    print('calls in the KAT runner: %d (%d unique)' % (len(registered), len(registered)))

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

