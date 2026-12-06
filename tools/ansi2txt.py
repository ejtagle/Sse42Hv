#!/usr/bin/env python3
"""Reduce a captured serial terminal stream (ANSI/VT100) to plain text.

TerminalDxe on OVMF drives the 80x25 console with cursor-positioning escapes, so
the raw capture is one giant line of `ESC[r;cH` + text.  This rebuilds a
screens-worth-of-text view: cursor moves update a virtual 80x25 (or given) grid,
and the final screen is printed, followed by a de-duplicated list of all text
written (in order), which is what a human wants when asking "what did it say".

Usage: ansi2txt.py raw.out [--cols 80] [--rows 25] [--screen] [--lines]
"""
import re
import sys

CSI = re.compile(r"\x1b\[([0-9;?]*)([A-Za-z=])")


def parse(data, cols=80, rows=25):
    screen = [[" "] * cols for _ in range(rows)]
    row = col = 0
    plain = []
    i = 0
    while i < len(data):
        ch = data[i]
        if ch == "\x1b":
            m = CSI.match(data, i)
            if m:
                params, cmd = m.group(1), m.group(2)
                if cmd == "H":
                    parts = [p for p in params.split(";") if p != ""]
                    r = int(parts[0]) if len(parts) > 0 else 1
                    c = int(parts[1]) if len(parts) > 1 else 1
                    row = max(0, min(rows - 1, r - 1))
                    col = max(0, min(cols - 1, c - 1))
                elif cmd == "J":
                    screen = [[" "] * cols for _ in range(rows)]
                    row = col = 0
                i = m.end()
                continue
            i += 1
            continue
        if ch == "\r":
            col = 0
            i += 1
            continue
        if ch == "\n":
            row = min(rows - 1, row + 1)
            plain.append("\n")
            i += 1
            continue
        if ch == "\x08":
            col = max(0, col - 1)
            i += 1
            continue
        if ch >= " ":
            screen[row][col] = ch
            plain.append(ch)
            col += 1
            if col >= cols:
                col = 0
                row = min(rows - 1, row + 1)
        i += 1
    return screen, "".join(plain)


def main():
    path = sys.argv[1]
    cols, rows = 80, 25
    for i, a in enumerate(sys.argv):
        if a == "--cols":
            cols = int(sys.argv[i + 1])
        if a == "--rows":
            rows = int(sys.argv[i + 1])
    data = open(path, "rb").read().decode("latin-1")
    screen, plain = parse(data, cols, rows)
    if "--screen" in sys.argv:
        print("+" + "-" * cols + "+")
        for line in screen:
            print("|" + "".join(line) + "|")
        print("+" + "-" * cols + "+")
    if "--lines" in sys.argv:
        # collapse the progress-bar redraw noise: keep lines with a letter and
        # at least 4 consecutive printable chars, deduplicated in order
        seen = []
        cur = ""
        for ch in plain:
            if ch == "\n":
                s = " ".join(cur.split())
                if len(s) >= 4 and any(c.isalnum() for c in s) and s not in seen:
                    seen.append(s)
                cur = ""
            elif ch >= " ":
                cur += ch
        s = " ".join(cur.split())
        if len(s) >= 4 and s not in seen:
            seen.append(s)
        for s in seen:
            print(s)


if __name__ == "__main__":
    main()
