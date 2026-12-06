#!/usr/bin/env python3
"""Temporarily strip the MERGE NOTE block from VmxExit.c so merge_audit.py can
show what the merge itself changed (it should be exactly one `}`: the brace
that closes the v32 block once the v33 block follows it).  Restores on demand.

    python tmp/note_strip.py strip
    python tmp/note_audit.ps1 ...   (run the audit)
    python tmp/note_strip.py restore
"""
import io
import os
import shutil
import sys

PATH = r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe-m2\VmxExit.c"
BAK = r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\tmp\VmxExit.noted.c"

BEGIN = "    // ---------------------------------------------------------------------"
END = "    //\r\n"


def read():
    with io.open(PATH, "r", encoding="utf-8", newline="") as f:
        return f.read()


def write(t):
    with io.open(PATH, "w", encoding="utf-8", newline="") as f:
        f.write(t)


def strip():
    if not os.path.exists(BAK):
        shutil.copyfile(PATH, BAK)
    t = read()
    nl = "\r\n" if "\r\n" in t else "\n"
    lines = t.splitlines(keepends=True)
    # find the note: starts at the 2nd BEGIN (the 1st is inside nothing else)
    starts = [i for i, l in enumerate(lines) if l.rstrip("\r\n") == BEGIN.rstrip("\r\n")]
    # the note is delimited by two identical separator lines; it ends with a
    # single `    //` line, followed by one blank line.
    assert len(starts) == 2, starts
    a = starts[0]
    b = None
    for i in range(starts[1] + 1, len(lines)):
        if lines[i].rstrip("\r\n") == "    //":
            b = i
            break
    assert b is not None and b - a > 10, (a, b)
    # drop the note lines (no blank line follows it: the v33 comment starts
    # on the next line)
    out = "".join(lines[:a] + lines[b + 1:])
    write(out)
    print("stripped %d note lines (%d..%d)" % (b - a + 1, a + 1, b + 1))


def restore():
    if not os.path.exists(BAK):
        raise SystemExit("nothing to restore")
    shutil.copyfile(BAK, PATH)
    os.remove(BAK)
    print("restored")


if __name__ == "__main__":
    {"strip": strip, "restore": restore}[sys.argv[1]]()
