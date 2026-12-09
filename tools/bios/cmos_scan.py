#!/usr/bin/env python3
"""Enumerate CMOS indices accessed in the uncompressed code, and any
   cold/warm-boot gating constructs."""
from rompath import ROM  # noqa: E402  (see rompath.py)
d = open(ROM,'rb').read()
REG = [(0xB0000,0xD0000,'B/C'),(0xE0000,0xF0000,'E'),(0xF0000,0x100000,'F'),
       (0xF7000,0xFC000,'(F blobs)')]
CODE = [(0xB0000,0xB8000,'B-code'),(0xC0000,0xD0000,'C'),(0xE0000,0xE9000,'E'),
        (0xF0000,0xF7000,'F-code'),(0xFC000,0xFD000,'F-tail')]

def inreg(o, regs):
    for a,b,n in regs:
        if a<=o<b: return True
    return False

print("=== 'mov al,imm8 ; out 0x70,al'  (CMOS index writes, port 0x70) ===")
import collections
cnt = collections.Counter()
for a,b,n in CODE:
    for o in range(a,b-3):
        if d[o]==0xB0 and d[o+2]==0xE6 and d[o+3] in (0x70,0x72):
            cnt[d[o+1]] += 1
            print("  %06X [%s]  index 0x%02X -> port 0x%02X" % (o,n,d[o+1],d[o+3]))
print()
print("  index histogram:", dict(sorted(cnt.items())))

print()
print("=== any reference to CMOS index 0x0F near a port write ===")
for a,b,n in CODE:
    for o in range(a,b-3):
        if d[o]==0xB0 and d[o+1]==0x0F and d[o+2]==0xE6:
            print("  %06X [%s] mov al,0x0F; out 0x%02X" % (o,n,d[o+3]))

print()
print("=== search for the digit-table 'warm' concept: 'mov al,0x0F; out 0x72' or 0x70 ===")
for pat,label in [(b'\xb0\x0f\xe6\x70','mov al,0F; out 70'),
                  (b'\xb0\x0f\xe6\x72','mov al,0F; out 72'),
                  (b'\xe6\x70','out 70,al'),
                  (b'\xe6\x72','out 72,al')]:
    offs=[o for o in range(len(d)-len(pat)) if d[o:o+len(pat)]==pat and inreg(o,CODE)]
    print("  %-22s n=%d" % (label, len(offs)))

print()
print("=== keyboard-controller reset / 0xFE port 0x64 (warm reset) ===")
for pat,label in [(b'\xe6\x64','out 0x64,al'),(b'\xb0\xfe\xe6\x64','mov al,FE; out 64')]:
    offs=[o for o in range(len(d)-len(pat)) if d[o:o+len(pat)]==pat and inreg(o,CODE)]
    print("  %-22s n=%d  %s" % (label,len(offs),' '.join('%06X'%o for o in offs[:20])))

print()
print("=== BDA 0x0472 / 0x0490 / 0x0472-equivalents: exact instruction forms ===")
forms = {
 'A1 72 04 (mov ax,[0472])': b'\xa1\x72\x04',
 'A3 72 04 (mov [0472],ax)': b'\xa3\x72\x04',
 '81 3E 72 04 (cmp [0472],imm16)': b'\x81\x3e\x72\x04',
 '39 06 72 04 (cmp [0472],ax)': b'\x39\x06\x72\x04',
 '3B 06 72 04 (cmp ax,[0472])': b'\x3b\x06\x72\x04',
 'C7 06 72 04 (mov [0472],imm16)': b'\xc7\x06\x72\x04',
 '8B 16 72 04 (mov dx,[0472])': b'\x8b\x16\x72\x04',
 'A1 70 04 (mov ax,[0470])': b'\xa1\x70\x04',
 'A1 74 04 (mov ax,[0474])': b'\xa1\x74\x04',
}
for k,v in forms.items():
    offs=[o for o in range(len(d)-len(v)) if d[o:o+len(v)]==v and inreg(o,CODE)]
    print("  %-34s n=%d  %s" % (k,len(offs),' '.join('%06X'%o for o in offs)))
