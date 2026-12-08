#!/usr/bin/env python3
"""Dump regions + scan for AMI module headers (8-char names)."""
import re, struct, sys

from rompath import ROM  # noqa: E402  (see rompath.py)
d = open(ROM,'rb').read()

def hexdump(off, n, base=None):
    print("--- dump %06X len %d ---" % (off, n))
    for r in range(0, n, 16):
        chunk = d[off+r:off+r+16]
        hx = ' '.join('%02x'%c for c in chunk)
        asc = ''.join(chr(c) if 32<=c<127 else '.' for c in chunk)
        print("  %06X  %-47s  %s" % (off+r, hx, asc))

def hd_bytes(b, off0=0):
    for r in range(0, len(b), 16):
        chunk = b[r:r+16]
        hx = ' '.join('%02x'%c for c in chunk)
        asc = ''.join(chr(c) if 32<=c<127 else '.' for c in chunk)
        print("  %06X  %-47s  %s" % (off0+r, hx, asc))

print("=== head 0x00000 ===")
hexdump(0, 0x80)
print()
print("=== 0x0CC000 .. 0x0CC200 (ASUS/1101 strings) ===")
hexdump(0x0CC000, 0x140)
print()
print("=== 0x0CFE00..0x0D0400 (AMIBIOSC) ===")
hexdump(0x0CFE00, 0x100)
hexdump(0x0F0340, 0x120)
print()
print("=== 0x0F0000 start ===")
hexdump(0x0F0000, 0x80)
print()
print("=== 0x0FFF00..0x100000 (reset vector tail) ===")
hexdump(0xFFFF0, 0x10)
print()
print("=== 0x0E0000 AMIEBBLK ===")
hexdump(0x0E0000, 0x60)
print()
print("=== 0x0E7000 (FF-filler / table) ===")
hexdump(0x0E7000, 0x80)
print()
print("=== 0x0E8000 ===")
hexdump(0x0E8000, 0x80)

print()
print("=== scan: runs of >=6 printable-uppercase/digit/underscore, 8-aligned, followed by a plausible size dword ===")
pat = re.compile(rb'[A-Z0-9_]{8}')
hits = []
for m in pat.finditer(d):
    s = m.group()
    off = m.start()
    # require the 4 or 2 bytes after to be a plausible size
    hits.append((off, s))
# group consecutive: keep only where offset is 8-aligned or preceded by non-printable
cand = []
for off, s in hits:
    prev = d[off-1] if off else 0
    if not (0x20 <= prev < 0x7f):
        cand.append((off, s))
print("  candidates: %d" % len(cand))
for off, s in cand:
    tail = d[off+8:off+8+8]
    print("  %06X  %-8s  next8=%s" % (off, s.decode(), tail.hex()))
