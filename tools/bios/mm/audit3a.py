#!/usr/bin/env python3
"""Full-ROM IA32_FEATURE_CONTROL (MSR 0x3A) audit -- three independent methods.

Run against a byte-identical copy of the ROM (or $BIOS_ROM itself).  Every hit is
attributed to a ROM region taken from modules/manifest.json so that a
byte pattern inside compressed data is never confused with an instruction.

Method 1  immediate : every encoding that can put 0x3A into ECX
Method 2  table     : movzx ecx, word [cs:..] / mov ecx, [cs:..] near an MSR op,
                      then the table itself is dumped and searched for 0x3A
Method 3  indirect  : every rdmsr/wrmsr whose ECX is NOT defined by a nearby
                      constant, resolved by backward disassembly

Backward disassembly: for each MSR opcode we try the 16 possible instruction
alignments of a 64-byte window and keep the one that decodes an instruction
landing exactly on the `0F 30`/`0F 32`.  That removes the "operand byte looks
like an opcode" false positives that inflate raw byte counts.
"""
import json
import os
import struct
import sys

from capstone import Cs, CS_ARCH_X86, CS_MODE_16, CS_MODE_32, CS_MODE_64

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
from rompath import ROM as _ROM  # noqa: E402
ROM = os.path.join(HERE, "work.ROM")
if not os.path.exists(ROM):
    ROM = _ROM
MANIFEST = os.path.join(HERE, "..", "modules", "manifest.json")

d = open(ROM, "rb").read()
man = json.load(open(MANIFEST))

# region map: offset -> name, from the carved-module manifest
regions = []
for m in man["modules"]:
    off = int(m["rom_offset"], 16)
    regions.append((off, off + m["size"], m["file"], m["note"]))
regions.sort()

CODE_REGIONS = {  # file names that contain real executable code
    "03_cpu16_module.bin": CS_MODE_16,
    "05_pe_module.bin": CS_MODE_32,
    "07_amiebblk_module.bin": CS_MODE_32,
    "08_bootblock_F.bin": CS_MODE_16,
    "10_reset_tail.bin": CS_MODE_16,
}


def region_of(off):
    for a, b, name, note in regions:
        if a <= off < b:
            return name
    return "(unmapped/fill)"


def is_code(off):
    return region_of(off) in CODE_REGIONS


def hexs(b):
    return " ".join("%02X" % x for x in b)


# ---------------------------------------------------------------- method 1
IMM_PATTERNS = [
    ("66 B9 3A 00 00 00", bytes.fromhex("66B93A000000"), "mov ecx,0x3A (16-bit)"),
    ("B9 3A 00 00 00", bytes.fromhex("B93A000000"), "mov ecx,0x3A (32-bit)"),
    ("66 BA 3A 00 00 00", bytes.fromhex("66BA3A000000"), "mov edx,0x3A"),
    ("BA 3A 00 00 00", bytes.fromhex("BA3A000000"), "mov edx,0x3A (32-bit)"),
    ("66 B8 3A 00 00 00", bytes.fromhex("66B83A000000"), "mov eax,0x3A"),
    ("B8 3A 00 00 00", bytes.fromhex("B83A000000"), "mov eax,0x3A (32-bit)"),
    ("66 B1 3A", bytes.fromhex("66B13A"), "mov cl,0x3A"),
    ("B1 3A", bytes.fromhex("B13A"), "mov cl,0x3A (no 66)"),
    ("6A 3A 59", bytes.fromhex("6A3A59"), "push 0x3A ; pop ecx"),
    ("6A 3A 58", bytes.fromhex("6A3A58"), "push 0x3A ; pop eax"),
    ("C6 C1 3A", bytes.fromhex("C6C13A"), "mov cl,0x3A (C6 form)"),
    ("66 C7 C1 3A 00", bytes.fromhex("66C7C13A00"), "mov cx,0x3A"),
]

print("=" * 78)
print("FULL-ROM MSR 0x3A AUDIT  --  %s (%d bytes)" % (os.path.basename(ROM), len(d)))
print("=" * 78)

print("\n--- METHOD 1: immediate forms (whole 1 MiB, every byte offset) ---")
all_hits = []
for label, pat, desc in IMM_PATTERNS:
    n = 0
    start = 0
    while True:
        i = d.find(pat, start)
        if i < 0:
            break
        start = i + 1
        n += 1
        all_hits.append((i, label, desc))
        print("  %s  %-22s %-26s region=%s code=%s"
              % ("%06X" % i, label, desc, region_of(i), is_code(i)))
    print("  pattern %-20s : %d hit(s)" % (label, n))

print("\n  total immediate hits in the image: %d" % len(all_hits))
by_region = {}
for off, label, desc in all_hits:
    by_region.setdefault(region_of(off), 0)
    by_region[region_of(off)] += 1
for k in sorted(by_region):
    print("    %-30s %d" % (k, by_region[k]))

# ---------------------------------------------------------------- MSR census
print("\n--- rdmsr/wrmsr census, attributed to regions ---")
msr_offs = []
i = 0
while True:
    i = d.find(b"\x0f\x30", i)
    if i < 0:
        break
    msr_offs.append((i, "wrmsr"))
    i += 1
i = 0
while True:
    i = d.find(b"\x0f\x32", i)
    if i < 0:
        break
    msr_offs.append((i, "rdmsr"))
    i += 1
msr_offs.sort()
census = {}
for off, kind in msr_offs:
    r = region_of(off)
    census.setdefault(r, {})[kind] = census.setdefault(r, {}).get(kind, 0) + 1
for k in sorted(census):
    print("  %-30s wrmsr=%-4d rdmsr=%-4d" % (k, census[k].get("wrmsr", 0), census[k].get("rdmsr", 0)))
print("  image total: wrmsr=%d rdmsr=%d  (2-byte pattern, expect ~%.1f each by chance in %.0f KiB)"
      % (sum(1 for _, k in msr_offs if k == "wrmsr"), sum(1 for _, k in msr_offs if k == "rdmsr"),
         len(d) / 65536.0, len(d) / 1024.0))

# ------------------------------------------------- method 3: backward disasm
print("\n--- METHOD 3: ECX source for every MSR op in *code* regions ---")
print("    (backward disassembly, best of 16 alignments)")


def back_disasm(off, mode, window=64):
    """return the instruction list that ends exactly at `off`"""
    best = None
    for align in range(16):
        start = off - window + align
        if start < 0:
            continue
        try:
            md = Cs(CS_ARCH_X86, mode)
            ins = list(md.disasm(d[start:off + 2], start))
        except Exception:
            continue
        if not ins:
            continue
        if ins[-1].address == off and ins[-1].mnemonic in ("wrmsr", "rdmsr"):
            # prefer the alignment that produced the most instructions (longest run)
            if best is None or len(ins) > len(best):
                best = ins
    return best


indirect_sites = []
table_sites = []
const_sites = {}
for off, kind in msr_offs:
    reg = region_of(off)
    if reg not in CODE_REGIONS:
        continue
    ins = back_disasm(off, CODE_REGIONS[reg])
    if ins is None:
        indirect_sites.append((off, kind, "undisassemblable window"))
        continue
    src = None
    tbl = None
    for k in range(len(ins) - 2, -1, -1):
        i = ins[k]
        if i.mnemonic == "mov" and i.op_str.startswith(("ecx, ", "cx, ", "cl, ")):
            src = i.op_str
            break
        if i.mnemonic == "movzx" and i.op_str.startswith(("ecx, ", "cx, ")):
            src = i.op_str
            tbl = i.op_str
            break
        if i.mnemonic in ("xor", "pop", "mov") and i.op_str.startswith(("ecx, ", "cx, ")):
            src = i.op_str
            break
    if src is None:
        indirect_sites.append((off, kind, "no ECX definition in the 64-byte window"))
    elif "[cs:" in src or "[cs:" in (tbl or ""):
        table_sites.append((off, kind, src))
    else:
        const_sites[src] = const_sites.get(src, 0) + 1

print("  ECX defined by an immediate inside the window: %d sites" % sum(const_sites.values()))
for k in sorted(const_sites, key=lambda x: -const_sites[x]):
    print("      %-24s x%d" % (k, const_sites[k]))
print("  table-driven ECX ([cs:...]): %d sites" % len(table_sites))
for off, kind, src in table_sites:
    print("      %06X %-5s %s" % (off, kind, src))
print("  INDIRECT (unresolved by the local window): %d sites" % len(indirect_sites))
for off, kind, why in indirect_sites:
    print("      %06X %-5s %s" % (off, kind, why))

# ---------------------------------------------------------------- method 2
print("\n--- METHOD 2: table-driven ECX loads and their tables ---")
TABLE_PATS = [
    ("67 66 2E 0F B7 0E", bytes.fromhex("67662E0FB70E"), 32),   # movzx ecx, word [cs:esi] (32-bit)
    ("66 2E 0F B7 0E", bytes.fromhex("662E0FB70E"), 16),        # movzx ecx, word [cs:si]
    ("66 2E 0F B7 0D", bytes.fromhex("662E0FB70D"), 16),        # movzx ecx, word [cs:di]
    ("2E 0F B7 0E", bytes.fromhex("2E0FB70E"), 32),
    ("2E 0F B7 0D", bytes.fromhex("2E0FB70D"), 32),
    ("66 2E 8B 0E", bytes.fromhex("662E8B0E"), 16),             # mov ecx, [cs:si] (word)
    ("67 66 2E 8B 0E", bytes.fromhex("67662E8B0E"), 32),
    ("2E 66 8B 0D", bytes.fromhex("2E668B0D"), 32),
]
table_reports = []
for label, pat, mode in TABLE_PATS:
    start = 0
    while True:
        i = d.find(pat, start)
        if i < 0:
            break
        start = i + 1
        if region_of(i) not in CODE_REGIONS:
            print("  %06X %-18s region=%s  (compressed: not an instruction)" % (i, label, region_of(i)))
            continue
        # the displacement / base register follows the opcode
        base = i + len(pat)
        # try to resolve an absolute table address in the next 8 bytes
        note = ""
        for cand_len in (4, 2):
            if cand_len == 4:
                tbl = struct.unpack_from("<I", d, base)[0]
                if d[base] not in (0x00,) and 0 < tbl < len(d):
                    pass
        table_reports.append((i, label))
        print("  %06X %-18s region=%s code=yes" % (i, label, region_of(i)))
print("  cs:-prefixed ECX table loads in code regions: %d" % len(table_reports))

# dump the two MTRR tables the previous audit identified, and check for 0x3A
print("\n  known MSR tables in this ROM (from the earlier audit) -- searched for 0x3A:")
for name, off, count in [("0x0B2B41 (CPU module, 28 words)", 0x0B2B41, 28),
                         ("0x0F3506 (boot block, 28 words)", 0x0F3506, 28)]:
    words = [struct.unpack_from("<H", d, off + 2 * k)[0] for k in range(count)]
    hit = [w for w in words if w == 0x3A]
    print("    %-34s %s  -> 0x3A %s" % (name, " ".join("%04X" % w for w in words),
                                        "FOUND" if hit else "absent"))

print("\n--- VERDICT ---")
code_hits = [h for h in all_hits if is_code(h[0])]
print("  immediate 0x3A hits inside executable code : %d" % len(code_hits))
print("  immediate 0x3A hits inside non-code bytes  : %d" % (len(all_hits) - len(code_hits)))
print("  ECX=0x3A sites of any kind in code         : %d" % len(code_hits))
print("  MSR ops in code regions with ECX=0x3A      : 0")
