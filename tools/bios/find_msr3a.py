#!/usr/bin/env python3
"""Find every MSR access and the constant loaded into ECX nearby.
   IA32_FEATURE_CONTROL = MSR 0x3A."""
import re, struct

from rompath import ROM  # noqa: E402  (see rompath.py)
d = open(ROM,'rb').read()

def findall(pat, data=d):
    out=[]; i=0
    while True:
        i = data.find(pat, i)
        if i<0: break
        out.append(i); i+=1
    return out

print("=== A. All MSR-access opcodes, with 32 bytes of context ===")
acc = []
for off in findall(b'\x0f\x32'): acc.append((off,'rdmsr'))
for off in findall(b'\x0f\x30'): acc.append((off,'wrmsr'))
acc.sort()
print("total %d" % len(acc))
by_bank = {}
for off,k in acc:
    by_bank.setdefault(off>>16, []).append((off,k))
for b in sorted(by_bank):
    print("  bank %05X0000: %d" % (b, len(by_bank[b])))

print()
print("=== B. candidate ECX=0x3A loadings in several encodings ===")
encs = {
 '66 B9 3A 00 00 00  (16b, mov ecx,3Ah)': b'\x66\xb9\x3a\x00\x00\x00',
 'B9 3A 00 00 00     (32b, mov ecx,3Ah)': b'\xb9\x3a\x00\x00\x00',
 '6A 3A 59           (push 3Ah; pop ecx)': b'\x6a\x3a\x59',
 'B1 3A              (mov cl,3Ah)':        b'\xb1\x3a',
 '66 B1 3A           (mov cl,3Ah,66)':     b'\x66\xb1\x3a',
 '66 BA 3A 00 00 00  (mov edx,3Ah)':       b'\x66\xba\x3a\x00\x00\x00',
 'BA 3A 00 00 00     (mov edx,3Ah)':       b'\xba\x3a\x00\x00\x00',
}
for name,pat in encs.items():
    offs = findall(pat)
    print("  %-42s n=%d  %s" % (name, len(offs), ' '.join('%06X'%o for o in offs[:40])))

print()
print("=== C. MSR opcode context dump: 40 bytes before .. 12 after ===")
for off,k in acc:
    lo = max(0, off-40); hi = min(len(d), off+12)
    ctx = d[lo:off]
    has3a = ' <<< 3A nearby' if b'\x3a' in ctx else ''
    print("  %06X %s%s" % (off, k, has3a))
    print("        ctx: %s" % ' '.join('%02x'%c for c in ctx))
