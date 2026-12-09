#!/usr/bin/env python3
"""Scan for MZ (DOS EXE) headers - AMIBIOS8 module images appear to be MZ wrapped."""
from rompath import ROM  # noqa: E402  (see rompath.py)
d = open(ROM,'rb').read()

print("=== all 'MZ' occurrences with decoded DOS header ===")
i=0
hits=[]
while True:
    i = d.find(b'\x4d\x5a', i)
    if i<0: break
    if i+0x1C <= len(d):
        e_cblp   = int.from_bytes(d[i+2:i+4],'little')
        e_cp     = int.from_bytes(d[i+4:i+6],'little')
        e_crlc   = int.from_bytes(d[i+6:i+8],'little')
        e_cparhdr= int.from_bytes(d[i+8:i+10],'little')
        e_minalloc=int.from_bytes(d[i+0x0A:i+0x0C],'little')
        e_maxalloc=int.from_bytes(d[i+0x0C:i+0x0E],'little')
        e_ss     = int.from_bytes(d[i+0x0E:i+0x10],'little')
        e_sp     = int.from_bytes(d[i+0x10:i+0x12],'little')
        e_ip     = int.from_bytes(d[i+0x14:i+0x16],'little')
        e_cs     = int.from_bytes(d[i+0x16:i+0x18],'little')
        e_lfarlc = int.from_bytes(d[i+0x18:i+0x1A],'little')
        ok = (1 <= e_cparhdr <= 0x40) and (e_lfarlc in (0x1C,0x1E,0x40,0x3C,0,0x20))
        hits.append((i, ok, e_cblp,e_cp,e_crlc,e_cparhdr,e_minalloc,e_maxalloc,e_ss,e_sp,e_ip,e_cs,e_lfarlc))
    i+=1
for h in hits:
    i,ok = h[0],h[1]
    mark = 'OK ' if ok else '   '
    print("  %s %06X  cblp=%04X cp=%04X crlc=%04X cparhdr=%04X min=%04X max=%04X ss=%04X sp=%04X ip=%04X cs=%04X lfarlc=%04X" % (
        mark, i, h[2],h[3],h[4],h[5],h[6],h[7],h[8],h[9],h[10],h[11],h[12]))
print()
print("  total MZ = %d, plausible = %d" % (len(hits), sum(1 for h in hits if h[1])))

print()
print("=== 0xE002C MZ: header dump + code at image+0x40 ===")
b = 0xE002C
for r in range(0, 0x40, 16):
    chunk = d[b+r:b+r+16]
    print("  %06X  %-47s  %s" % (b+r, ' '.join('%02x'%c for c in chunk),
          ''.join(chr(c) if 32<=c<127 else '.' for c in chunk)))
