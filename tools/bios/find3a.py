#!/usr/bin/env python3
"""Search for the literal value 0x3A anywhere in the uncompressed regions
   (table entries, stack pushes, etc.) and dump the 22 'unknown-ECX' MSR sites."""
from rompath import ROM  # noqa: E402  (see rompath.py)
d = open(ROM,'rb').read()
REG = [(0xB0000,0xD0000,'B/C'),(0xE0000,0x100000,'E/F')]

def hexs(o, n, signed=False):
    return ' '.join('%02x'%c for c in d[o:o+n])

print("=== dword 0x0000003A in uncompressed regions ===")
n=0
for a,b,name in REG:
    for o in range(a,b-3):
        if d[o]==0x3a and d[o+1]==0 and d[o+2]==0 and d[o+3]==0:
            print("  %06X [%s]  -24..+12: %s" % (o,name,hexs(max(a,o-24),36))); n+=1
print("  count=%d" % n)

print()
print("=== word 0x003A in uncompressed regions (== 3A 00) ===")
n=0
for a,b,name in REG:
    for o in range(a,b-1):
        if d[o]==0x3a and d[o+1]==0:
            print("  %06X [%s]  -24..+12: %s" % (o,name,hexs(max(a,o-24),36))); n+=1
print("  count=%d" % n)

print()
print("=== the 'unknown ecx' MSR sites, full context ===")
import msr_numbers as m  # reuse
sites = sorted([(o,'rdmsr') for o in m.findall(b'\x0f\x32')] + [(o,'wrmsr') for o in m.findall(b'\x0f\x30')])
for off,k in sites:
    g = m.guess_ecx(off)
    if g: continue
    lo=max(0,off-72)
    print("  %06X %s  ctx(-72): %s" % (off,k,hexs(lo,off-lo)))
    print("        after: %s" % hexs(off,16))
