#!/usr/bin/env python3
"""Scan uncompressed code regions for dwords in the 4GB-16MB..4GB range (ROM window)
   and for segment bases pointing at the compressed image."""
from rompath import ROM  # noqa: E402  (see rompath.py)
d = open(ROM,'rb').read()
REG = [(0xB0000,0xC0000),(0xC0000,0xD0000),(0xE0000,0xF0000),(0xF0000,0x100000)]

print("=== dwords in 0xFFF00000..0xFFFFFFFF inside uncompressed code ===")
seen=set()
for a,b in REG:
    for o in range(a, b-3):
        v = int.from_bytes(d[o:o+4],'little')
        if 0xFFF00000 <= v <= 0xFFFFFFFF:
            key=(v,)
            ctx = ' '.join('%02x'%c for c in d[max(a,o-8):o+8])
            print("  %06X  0x%08X   ctx: %s" % (o, v, ctx))

print()
print("=== dwords in 0x00000000..0x00100000 that look like segment bases for the image ===")
for a,b in REG:
    for o in range(a, b-3):
        v = int.from_bytes(d[o:o+4],'little')
        if 0x00010000 <= v <= 0x000FFFFF and (v & 0xFFF) == 0:
            print("  %06X  0x%08X" % (o, v))

print()
print("=== 'FF F0' style high words near mov reg,imm32 (66 B8..66 BF, BE/BF) ===")
pats = [b'\x66\xbe', b'\x66\xbf', b'\x66\xb8', b'\x66\xb9', b'\x66\xba', b'\x66\xbb']
for a,b in REG:
    for o in range(a, b-6):
        if d[o:o+2] in pats:
            v = int.from_bytes(d[o+2:o+6],'little')
            if v >= 0xFF000000:
                print("  %06X  %s  0x%08X" % (o, d[o:o+2].hex(), v))
