#!/usr/bin/env python3
"""Kernel symbol resolver for the Bochs S3 debugging work.

Uses C:\\Users\\ejtagle\\Downloads\\System.map (link-time addresses) and
vmlinux (with DWARF) so every address seen in a log or a debugger dump is
named before it is reasoned about.

Subcommands:
  sym   <addr>[,<addr>...]        name each address (accepts 0x prefix, 'link'
                                  addresses when -s/--slide is given)
  near  <hexbytepattern> [n]      find byte pattern in .text, name each hit
  dis   <addr> [len]              disassemble vmlinux at a link address
  stack <file-of-qwords> [n]      scan values, name the plausible return addrs

--slide 0x... (default 0) is added to link addresses / subtracted from runtime
addresses automatically: an address >= 0xffffffff80000000 is treated as runtime
and the slide is subtracted; use --noslide to force link interpretation.
"""
import bisect
import json
import os
import re
import subprocess
import sys

MAP = r"C:\Users\ejtagle\Downloads\System.map"
VMLINUX = r"C:\Users\ejtagle\Downloads\vmlinux"
OBJDUMP = r"C:\Program Files\LLVM\bin\llvm-objdump.exe"

# vmlinux: .text vma 0xffffffff81000000 file offset 0x01000000 (from objdump -h)
TEXT_VMA = 0xFFFFFFFF81000000
TEXT_OFF = 0x01000000


def load_map():
    syms = []
    with open(MAP, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            p = line.split()
            if len(p) < 3:
                continue
            try:
                a = int(p[0], 16)
            except ValueError:
                continue
            syms.append((a, p[2], p[1]))
    syms.sort()
    addrs = [s[0] for s in syms]
    return syms, addrs


SYMS, ADDRS = load_map()


def norm(addr, slide=0, noslide=False):
    """Return the link-time address for a possibly-slid runtime address."""
    if noslide:
        return addr
    if addr >= 0xFFFFFFFF80000000 and slide:
        return addr - slide
    return addr


def name(addr, slide=0, noslide=False):
    link = norm(addr, slide, noslide)
    i = bisect.bisect_right(ADDRS, link) - 1
    if i < 0:
        return None
    a, nm, typ = SYMS[i]
    if link - a > 0x8000:      # too far: probably not inside this symbol
        return (nm, link - a, typ, a, False)
    return (nm, link - a, typ, a, True)


def fmt(addr, slide=0, noslide=False):
    r = name(addr, slide, noslide)
    if r is None:
        return f"{addr:#018x}  <no symbol>"
    nm, off, typ, base, ok = r
    tag = "" if ok else "  (nearest, >32K away)"
    return f"{addr:#018x}  {nm}+{off:#x} [{typ}]{tag}"


def find_pattern(pat):
    """pat: hex string like 'FA F0 80 66'. Returns list of link vaddrs."""
    data = open(VMLINUX, "rb").read()
    needle = bytes(int(x, 16) for x in pat.replace(",", " ").split())
    hits = []
    start = 0
    while True:
        i = data.find(needle, start)
        if i < 0:
            break
        if TEXT_OFF <= i < TEXT_OFF + 0x1000000 + 0x1000000:
            hits.append((i - TEXT_OFF) + TEXT_VMA)
        start = i + 1
        if len(hits) > 400:
            break
    return hits


def dis(addr, length=64):
    out = subprocess.run(
        [OBJDUMP, "-d", "--no-show-raw-insn", f"--start-address={addr:#x}",
         f"--stop-address={addr + length:#x}", VMLINUX],
        capture_output=True, text=True, errors="replace")
    return out.stdout


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    cmd = sys.argv[1]
    slide = 0
    args = []
    for a in sys.argv[2:]:
        if a.startswith("--slide="):
            slide = int(a.split("=")[1], 16)
        else:
            args.append(a)
    if cmd == "sym":
        for a in args[0].split(","):
            print(fmt(int(a, 16), slide))
    elif cmd == "near":
        n = int(args[1]) if len(args) > 1 else 8
        for h in find_pattern(args[0])[:n]:
            print(f"{h:#018x}  {fmt(h)[19:]}")
    elif cmd == "dis":
        start = int(args[0], 16)
        ln = int(args[1], 0) if len(args) > 1 else 64
        print(fmt(start))
        print(dis(start, ln))
    elif cmd == "stack":
        vals = []
        with open(args[0]) as f:
            for line in f:
                for tok in re.findall(r"(?:0x)?[0-9A-Fa-f]{8,16}", line):
                    vals.append(int(tok, 16))
        for v in vals:
            if slide and 0xFFFFFFFF80000000 <= v < 0xFFFFFFFFC0000000:
                r = name(v, slide)
                if r and r[4]:
                    print(f"  {v:#018x}  {r[0]}+{r[1]:#x}")
    else:
        raise SystemExit(__doc__)


if __name__ == "__main__":
    main()
