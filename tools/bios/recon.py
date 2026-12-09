#!/usr/bin/env python3
"""Basic recon on the P5G41T-M LX 1101 ROM."""
import sys, os, math, hashlib, struct, collections

from rompath import ROM  # noqa: E402  (see rompath.py)

def entropy(b):
    if not b: return 0.0
    c = collections.Counter(b)
    n = len(b)
    return -sum((v/n)*math.log2(v/n) for v in c.values())

def main():
    d = open(ROM,'rb').read()
    print("size=%d sha256=%s" % (len(d), hashlib.sha256(d).hexdigest()))
    print("\n== entropy per 64 KiB ==")
    for i in range(0, len(d), 0x10000):
        blk = d[i:i+0x10000]
        print("  %05X  H=%.2f  nonzero=%d" % (i, entropy(blk), sum(1 for x in blk if x)))

    print("\n== 4 KiB page map (H = high entropy >7.5, . = zeros, # = code/data) ==")
    for i in range(0, len(d), 0x10000):
        row = []
        for j in range(0, 0x10000, 0x1000):
            blk = d[i+j:i+j+0x1000]
            h = entropy(blk)
            if not any(blk): row.append('.')
            elif h > 7.5: row.append('H')
            elif h > 6.5: row.append('h')
            elif h > 4.0: row.append('#')
            else: row.append('o')
        print("  %05X  %s" % (i, ''.join(row)))

    print("\n== interesting opcode counts (whole ROM) ==")
    pats = {
        'rdmsr 0F32': b'\x0f\x32',
        'wrmsr 0F30': b'\x0f\x30',
        'mov ecx,imm32 66B9': b'\x66\xb9',
        'B9 (mov ecx,imm32 in 32b)': b'\xb9',
        'cpuid 0FA2': b'\x0f\xa2',
        'in/out': b'\xec',
    }
    for k,v in pats.items():
        print("  %-28s %d" % (k, d.count(v)))

    print("\n== where are the rdmsr/wrmsr opcodes (by 64K bank) ==")
    banks_r = collections.Counter(); banks_w = collections.Counter()
    i = 0
    while True:
        i = d.find(b'\x0f\x32', i)
        if i < 0: break
        banks_r[i>>16] += 1; i += 1
    i = 0
    while True:
        i = d.find(b'\x0f\x30', i)
        if i < 0: break
        banks_w[i>>16] += 1; i += 1
    for b in sorted(set(list(banks_r)+list(banks_w))):
        print("  bank %05X0000  rdmsr=%d wrmsr=%d" % (b, banks_r[b], banks_w[b]))

    print("\n== signature hunt ==")
    for s in [b'AMIBIOSC', b'AMIBIOS', b'ASUSTEK', b'1101', b'$MODULE', b'AMIMOD', b'AMIBCP',
              b'_ASUS_', b'ASUS', b'P5G41', b'VT-x', b'Virtualization', b'_FVH', b'PE32',
              b'\x5a\xa5', b'MMIO', b'ACPI', b'AMI ', b'American Megatrends', b'Copyright']:
        offs = []
        i = 0
        while True:
            i = d.find(s, i)
            if i < 0: break
            offs.append(i); i += 1
            if len(offs) > 20: break
        if offs:
            print("  %-22r n=%-4d %s" % (s, len(offs), ' '.join('%06X' % o for o in offs[:20])))

    print("\n== 0xF0000-EFFFF region: 16-bit code density / FF filler ==")
    for i in range(0xE0000, 0x100000, 0x1000):
        blk = d[i:i+0x1000]
        nz = sum(1 for x in blk if x)
        ff = blk.count(0xff)
        print("  %06X  nonZero=%4d  0xFF=%4d  H=%.2f  first16=%s" % (i, nz, ff, entropy(blk), blk[:16].hex()))

if __name__ == '__main__':
    main()
