#!/usr/bin/env python3
import re
from rompath import ROM  # noqa: E402  (see rompath.py)
d = open(ROM,'rb').read()

def findall(pat):
    out=[]; i=0
    while True:
        i = d.find(pat, i)
        if i<0: break
        out.append(i); i+=1
    return out

print("=== occurrences of 'jmp F000:0070'-style trampoline E9 C3 00 ===")
for o in findall(b'\xe9\xc3\x00'):
    print("  %06X   low16=%04X" % (o, o & 0xFFFF))

print()
print("=== far jump EA xx xx 00 F0 (jmp F000:xxxx) ===")
for o in findall(b'\xea'):
    if d[o+3:o+5] == b'\x00\xf0':
        off = int.from_bytes(d[o+1:o+3],'little')
        print("  %06X  jmp F000:%04X" % (o, off))

print()
print("=== dump 0xFF80..0x100000 tail ===")
for r in range(0xFF80, 0x10000, 16):
    o = 0xF0000 + r
    chunk = d[o:o+16]
    print("  %06X  %-47s  %s" % (o, ' '.join('%02x'%c for c in chunk),
          ''.join(chr(c) if 32<=c<127 else '.' for c in chunk)))

print()
print("=== byte-identity checks between candidate regions ===")
def cmp(a, b, n):
    x = d[a:a+n]; y = d[b:b+n]
    m = sum(1 for p,q in zip(x,y) if p==q)
    return m, len(x), (m/len(x) if x else 0)
tests = [
 ("B0000 vs F0BF0", 0xB0000, 0xF0BF0, 0x8000),
 ("C0000 vs E0000", 0xC0000, 0xE0000, 0x10000),
 ("C0000 vs F0000", 0xC0000, 0xF0000, 0x10000),
 ("E0000 vs F0000", 0xE0000, 0xF0000, 0x10000),
 ("B0000 vs F0000", 0xB0000, 0xF0000, 0x8000),
 ("B8000 vs E8000", 0xB8000, 0xE8000, 0x8000),
]
for name,a,b,n in tests:
    m,l,f = cmp(a,b,n)
    print("  %-20s matched %d/%d = %.1f%%" % (name, m, l, f*100))

# find best shift between B and F
print()
print("=== search best shift: d[0xB0000:0xB1000] vs d[0xF0000:0x100000] ===")
probe = d[0xB1000:0xB1400]
for sh in range(0, 0x10000-0x400):
    if d[0xF0000+sh:0xF0000+sh+0x400] == probe:
        print("  exact match at F%04X (shift 0x%X)" % (0xF0000+sh, sh))

print()
print("=== search exact match of d[0xC0100:0xC0500] in F bank ===")
probe = d[0xC0100:0xC0500]
found=False
for sh in range(0, 0x10000-0x400):
    if d[0xF0000+sh:0xF0000+sh+0x400] == probe:
        print("  exact match at F%04X" % (0xF0000+sh)); found=True
if not found: print("  none")
