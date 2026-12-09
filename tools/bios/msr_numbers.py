#!/usr/bin/env python3
"""For each rdmsr/wrmsr, work out which MSR number is in ECX by looking back
   for the most recent `mov ecx, imm32` (B9 imm32 / 66 B9 imm32) or
   `mov ecx, [mem]` / `mov cl, imm8`."""
import re, collections

from rompath import ROM  # noqa: E402  (see rompath.py)
d = open(ROM,'rb').read()

def findall(pat):
    out=[]; i=0
    while True:
        i = d.find(pat, i)
        if i<0: break
        out.append(i); i+=1
    return out

sites = sorted([(o,'rdmsr') for o in findall(b'\x0f\x32')] + [(o,'wrmsr') for o in findall(b'\x0f\x30')])

# simple backwards scan for the nearest mov-ecx encoding
def guess_ecx(off, back=64):
    lo = max(0, off-back)
    seg = d[lo:off]
    best = None
    for i in range(len(seg)-1, -1, -1):
        # 66 B9 imm32  (16-bit operand-size override, 32-bit imm)
        if seg[i] == 0xB9 and i >= 1 and seg[i-1] == 0x66:
            if i+5 <= len(seg):
                imm = int.from_bytes(seg[i+1:i+5],'little')
                best = ('mov ecx,0x%X' % imm, '66B9@+%d' % (i-1)); break
        if seg[i] == 0xB9 and not (i >= 1 and seg[i-1] == 0x66):
            if i+5 <= len(seg):
                imm = int.from_bytes(seg[i+1:i+5],'little')
                if imm < 0x10000:
                    best = ('mov ecx,0x%X(32b)' % imm, 'B9@+%d' % i); break
        if seg[i] == 0xB1 and i+1 < len(seg):
            best = ('mov cl,0x%02X' % seg[i+1], 'B1@+%d' % i); break
        if seg[i] == 0x0D and i >= 1 and seg[i-1] == 0x8B:
            best = ('mov ecx,[mem]', '8B0D@+%d' % (i-1)); break
        if seg[i] == 0x0E and i >= 1 and seg[i-1] == 0x8B:
            best = ('mov ecx,[mem]', '8B0E@+%d' % (i-1)); break
        if seg[i] == 0x8B and i+1 < len(seg) and seg[i+1] in (0x0D,0x0E):
            best = ('mov ecx,[mem]', '8B??@+%d' % i); break
    return best

# Which MSR numbers are actually used?
counts = collections.Counter()
detail = collections.defaultdict(list)
for off,k in sites:
    g = guess_ecx(off)
    key = g[0] if g else '(unknown)'
    counts[key] += 1
    detail[key].append((off,k,g[1] if g else ''))

print("=== MSR numbers found near access sites (whole ROM) ===")
for k,v in counts.most_common():
    print("  %-24s %d" % (k, v))

print()
print("=== ---- any 0x3A ? ---- ===")
for k in counts:
    if '0x3A' in k.upper():
        print("  HIT", k, counts[k])
        for off,kind,ev in detail[k]:
            print("    %06X %s  (%s)" % (off,kind,ev))

print()
print("=== per-bank listing of (site, kind, ecx guess) ===")
for b in sorted(set(o>>16 for o,_ in sites)):
    print(" --- bank %05X ---" % b)
    for off,k in sites:
        if off>>16 != b: continue
        g = guess_ecx(off)
        print("   %06X %-5s  %s" % (off, k, g[0] if g else '?'))
