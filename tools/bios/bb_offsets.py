#!/usr/bin/env python3
"""Enumerate mov r32,imm32 in the boot block whose immediate looks like a file offset."""
from rompath import ROM  # noqa: E402  (see rompath.py)
d = open(ROM,'rb').read()

CODE = [(0xF0000,0xF7000),(0xFC000,0xFD000)]
REGS = {0xb8:'eax',0xb9:'ecx',0xba:'edx',0xbb:'ebx',0xbc:'esp',0xbd:'ebp',0xbe:'esi',0xbf:'edi'}

print("=== 66 Bx imm32 (mov r32,imm32) with imm < 0x100000 in F-bank code ===")
for a,b in CODE:
    for o in range(a,b-6):
        if d[o]==0x66 and d[o+1] in REGS:
            v = int.from_bytes(d[o+2:o+6],'little')
            if 0x100 <= v < 0x100000:
                print("  %06X  mov %s, 0x%X   (%s)" % (o, REGS[d[o+1]], v, ' '.join('%02x'%c for c in d[max(a,o-6):o+12])))

print()
print("=== 32-bit imm loads into esi/edi anywhere in uncompressed region that land in a bank we know ===")
for a,b in [(0xB0000,0xD0000),(0xE0000,0x100000)]:
    for o in range(a,b-6):
        if d[o]==0x66 and d[o+1] in (0xbe,0xbf,0xb8,0xbb):
            v = int.from_bytes(d[o+2:o+6],'little')
            if 0x1000 <= v < 0x100000 and (v % 0x1000) < 0x100:
                print("  %06X  mov %s, 0x%X  ctx %s" % (o, REGS[d[o+1]], v, ' '.join('%02x'%c for c in d[o:o+10])))

print()
print("=== boundary dumps ===")
def hd(off,n,label):
    print("--- %s  %06X ---" % (label,off))
    for r in range(0,n,16):
        c=d[off+r:off+r+16]
        print("  %06X  %-47s  %s" % (off+r,' '.join('%02x'%x for x in c),''.join(chr(x) if 32<=x<127 else '.' for x in c)))
hd(0xF6F80,0x100,'before blob')
hd(0xFBFA0,0x100,'after blob')
