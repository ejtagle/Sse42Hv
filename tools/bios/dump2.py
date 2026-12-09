#!/usr/bin/env python3
import math, collections
from rompath import ROM  # noqa: E402  (see rompath.py)
d = open(ROM,'rb').read()

def hd(off, n):
    print("--- %06X ---" % off)
    for r in range(0, n, 16):
        chunk = d[off+r:off+r+16]
        print("  %06X  %-47s  %s" % (off+r, ' '.join('%02x'%c for c in chunk),
              ''.join(chr(c) if 32<=c<127 else '.' for c in chunk)))

hd(0x00000, 0x200)
hd(0x1FF00, 0x100)
hd(0x20000, 0x100)
hd(0x7FF00, 0x100)
hd(0xB0000, 0x100)
hd(0xB7F00, 0x100)
hd(0xC0000, 0x100)

print()
print("=== entropy in 0x200-byte blocks around transitions ===")
def H(b):
    if not b: return 0
    c=collections.Counter(b); n=len(b)
    return -sum((v/n)*math.log2(v/n) for v in c.values())
for start,end,step in [(0x00000,0x1000,0x200),(0x1F000,0x22000,0x200),(0x7F000,0x81000,0x800),(0xAF000,0xC2000,0x400)]:
    for o in range(start,end,step):
        print("  %06X H=%.2f" % (o, H(d[o:o+step])))
    print()
