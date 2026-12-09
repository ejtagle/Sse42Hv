#!/usr/bin/env python3
"""Hunt for the warm-boot flag 0040:0072 == 0x1234 and BDA/CMOS shutdown tests."""
from rompath import ROM  # noqa: E402  (see rompath.py)
d = open(ROM,'rb').read()

def findall(pat):
    out=[]; i=0
    while True:
        i = d.find(pat, i)
        if i<0: break
        out.append(i); i+=1
    return out

def show(o, before=12, after=12):
    lo=max(0,o-before); hi=min(len(d),o+after)
    b=d[lo:hi]
    return ' '.join('%02x'%c for c in b)

REGIONS = [(0x00000,0x80000,'compressed'),(0xB0000,0x100000,'code/uncompressed')]

def region(o):
    for a,b,n in REGIONS:
        if a<=o<b: return n
    return '?'

print("=== '34 12' (imm16 0x1234) occurrences ===")
for o in findall(b'\x34\x12'):
    print("  %06X [%s]  %s" % (o, region(o), show(o)))
    print("        %s" % ''.join(chr(c) if 32<=c<127 else '.' for c in d[max(0,o-16):o+16]))

print()
print("=== BDA warm-boot area 0x0472/0x0470 references ===")
for pat,name in [(b'\x72\x04','addr 0472'), (b'\x70\x04','addr 0470'),
                 (b'\x73\x04','addr 0473'), (b'\x74\x04','addr 0474'),
                 (b'\x71\x04','addr 0471'), (b'\x6c\x04','addr 046c')]:
    offs = findall(pat)
    print("  %-12s n=%d  %s" % (name, len(offs), ' '.join('%06X'%o for o in offs[:40])))

print()
print("=== explicit C7 06 72 04 34 12 (mov word [0472],1234) ===")
for o in findall(b'\xc7\x06\x72\x04\x34\x12'):
    print("  %06X" % o)
print("=== 81 3E 72 04 34 12 (cmp word [0472],1234) ===")
for o in findall(b'\x81\x3e\x72\x04\x34\x12'):
    print("  %06X" % o)

print()
print("=== scans for 'warm'/'cold' textual markers ===")
for pat in [b'warm', b'WARM', b'cold', b'COLD', b'Cold', b'Warm',
            b'shutdown', b'Shutdown', b'boot mode', b'BootMode']:
    offs = findall(pat)
    print("  %-12r n=%d %s" % (pat, len(offs), ' '.join('%06X'%o for o in offs[:20])))

print()
print("=== CMOS port 0x70/0x71 immediate loads (out 0x70,imm / in al,0x71) ===")
for pat,name in [(b'\xe6\x70','out 0x70,al'), (b'\xe4\x71','in al,0x71'),
                 (b'\xb0\x0f\xe6\x70','mov al,0F; out 0x70'),
                 (b'\xe6\x72','out 0x72,al'), (b'\xe4\x73','in al,0x73')]:
    offs=[o for o in findall(pat) if region(o)=='code/uncompressed']
    print("  %-22s (uncompressed only) n=%d  %s" % (name, len(offs), ' '.join('%06X'%o for o in offs[:40])))
