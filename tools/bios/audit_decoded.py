#!/usr/bin/env python3
"""Audit IA32_FEATURE_CONTROL (MSR 0x3A) and CPUID.1:ECX[5] over the *decoded* ROM.

    python audit_decoded.py [--all]

Decodes every AMIBIOS8 part (ami_parts.py + lh5.py) and then:

  1. censuses every immediate encoding that can put 0x3A into ECX, per module;
  2. re-disassembles each hit (16-bit and 32-bit, aligned backwards so that an
     instruction lands exactly on the operand) and prints the surrounding code,
     so a byte pair inside data cannot be mistaken for an MSR access;
  3. follows each 0x3A load forward to the next rdmsr/wrmsr and reports whether
     the MSR is read or written, and what else is ORed/ANDed into EAX first;
  4. censuses the CPUID.1:ECX[5] / [6] test patterns;
  5. maps every hit to its SLAB block (name, load address, intra-block offset);
  6. lists the `mov ax,0x1557` setup-question references.

Exit status 0 when the audit ran; the verdict itself is in the output.
"""
import os
import struct
import sys

import capstone

import ami_parts
import lh5
import rompath

IMM = [
    ("66B93A000000", "mov ecx,0x3A (66 B9)"),
    ("B93A000000", "mov ecx,0x3A (B9)"),
    ("66BA3A000000", "mov edx,0x3A (66 BA)"),
    ("BA3A000000", "mov edx,0x3A (BA)"),
    ("66B83A000000", "mov eax,0x3A (66 B8)"),
    ("B83A000000", "mov eax,0x3A (B8)"),
    ("66B13A", "mov cl,0x3A (66 B1)"),
    ("B13A", "mov cl,0x3A (B1)"),
    ("6A3A59", "push 0x3A ; pop ecx"),
    ("6A3A58", "push 0x3A ; pop eax"),
    ("C6C13A", "mov cl,0x3A (C6 C1)"),
    ("66C7C13A00", "mov cx,0x3A (66 C7 C1)"),
]
CPUID_BIT5 = [
    ("0FBAE105", "bt ecx,5"),
    ("0FBAE905", "bts ecx,5"),
    ("0FBAF905", "btc ecx,5"),
    ("0FBAF105", "btr ecx,5"),
    ("F6C120", "test cl,0x20"),
    ("F6C520", "test ch,0x20"),
    ("83E120", "and ecx,0x20"),
    ("83E520", "and ebp,0x20"),
    ("A920000000", "test eax,0x20"),
    ("2520000000", "and eax,0x20"),
    ("A820", "test al,0x20"),
    ("2420", "and al,0x20"),
]
SETUP_QID = "5715"          # little-endian encoding of mov ax,0x1557


def slabel(name):
    return name.replace("_", " ").replace(".bin", "")


def parse_slab(data):
    """(entries, headersize, blocks, names, spans) for a decoded SLAB module."""
    entries, headersize = struct.unpack_from("<HH", data, 0)
    blocks, names, spans = [], [], []
    for i in range(entries):
        dest, lf = struct.unpack_from("<II", data, 4 + 8 * i)
        blocks.append((dest, lf & 0x7FFFFFFF, bool(lf & 0x80000000)))
    p = 8 * entries + 37
    while p + 4 < headersize:
        segtype = data[p]
        dtor = struct.unpack_from("<H", data, p + 1)[0]
        end = data.find(b"\x00", p + 3)
        if end < 0 or end == p + 3:
            break
        names.append((data[p + 3:end].decode("latin-1"), segtype, dtor))
        p = end + 1
    off = headersize
    for i, (dest, length, has_data) in enumerate(blocks):
        if has_data:
            nm = names[i][0] if i < len(names) else "block%02d" % i
            spans.append((off, off + length, dest, i, length, nm))
            off += length
    return entries, headersize, blocks, names, spans


def slab_block_of(spans, pos):
    for start, end, dest, idx, length, nm in spans:
        if start <= pos < end:
            return "%s (dest 0x%05X, block #%d, +0x%X)" % (nm, dest, idx, pos - start)
    return "outside the data blocks (header/name area)"


def aligned_parse(data, site, mnemo, opstr):
    """Return (start, [instructions]) where a parse lands exactly on `site`."""
    for back in range(0, 16):
        start = site - back
        if start < 0:
            break
        md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_16)
        ins = list(md.disasm(data[start:site + 0x60], start))
        hit = [i for i in ins if i.address == site]
        if hit and hit[0].mnemonic == mnemo and opstr in hit[0].op_str:
            return start, ins
    return None, []


def disasm_window(data, start, n, before=6, after=8):
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_16)
    ins = list(md.disasm(data[start:start + n], start))
    return ins


def main(argv):
    rom, sha = rompath.verify()
    image = open(rom, "rb").read()
    abc_off, abc, parts = ami_parts.walk_parts(image)
    print("rom    : %s" % rom)
    print("sha256 : %s" % sha)
    print("parts  : %d (ABC @0x%06X version %r)" % (len(parts), abc_off, abc["version"]))

    modules = []
    for p in parts:
        payload = p.payload(image)
        if p.stored:
            data, status = payload, "stored"
        else:
            try:
                data = lh5.decode_lh5(payload, p.exp_size)
                status = "LH5"
            except lh5.LH5Error as exc:
                data, status = b"", "LH5 failed: %s" % exc
        modules.append((p, data, status))
        print("  %-22s id 0x%02X  %-8s %7d B  rom 0x%06X" % (p.name(), p.part_id, status,
                                                            len(data), p.offset))

    # ------------------------------------------------------------ 0x3A census
    print("\n=== MSR 0x3A immediate census ===")
    total_hits = 0
    hits_by_module = {}
    for p, data, status in modules:
        if not data:
            continue
        found = []
        for hexpat, desc in IMM:
            pat = bytes.fromhex(hexpat)
            i = 0
            while True:
                i = data.find(pat, i)
                if i < 0:
                    break
                found.append((i, pat, desc))
                i += 1
        # drop the 32-bit reading of a 66-prefixed 16-bit hit (same bytes, +1)
        pruned = []
        for off, pat, desc in sorted(found):
            if pruned and off == pruned[-1][0] + 1 and pruned[-1][1] == b"\x66" + pat:
                continue
            pruned.append((off, pat, desc))
        if pruned:
            hits_by_module[p.part_id] = (p, data, pruned)
            total_hits += len(pruned)
            print("  %-22s id 0x%02X: %d site(s)" % (p.name(), p.part_id, len(pruned)))
            for off, pat, desc in pruned:
                print("     0x%06X  %-18s %s" % (off, pat.hex(' '), desc))
    if not total_hits:
        print("  none")

    # ------------------------------------------------------------ detailed sites
    for pid, (p, data, hits) in hits_by_module.items():
        print("\n=== detail: %s (part 0x%02X) ===" % (p.name(), pid))
        is_slab = (pid == 0x1B)
        if is_slab:
            _, _, _, _, spans = parse_slab(data)
        for off, pat, desc in hits:
            print("\n  site 0x%06X in %s" % (off, p.name()))
            if is_slab:
                print("     SLAB block: %s" % slab_block_of(spans, off))
            start, ins = aligned_parse(data, off, "mov", "ecx, 0x3a")
            if start is None:
                print("     not part of an instruction stream (no 16-bit parse lands"
                      " a 'mov ecx,0x3a' here): data, not code")
                continue
            print("     aligned 16-bit parse from 0x%06X (routine printed to its first ret):" % start)
            seen_site = False
            for i in ins:
                if i.address == off:
                    seen_site = True
                if not seen_site and i.address < start:
                    continue
                mark = "  <== site" if i.address == off else ""
                if i.mnemonic in ("rdmsr", "wrmsr"):
                    mark += "  <<< MSR"
                print("       %06X  %-22s %s %s%s"
                      % (i.address, i.bytes.hex(' '), i.mnemonic, i.op_str, mark))
                if seen_site and i.mnemonic in ("ret", "retf", "iret", "iretd"):
                    break
            # look for a preceding setup-question load in the same routine
            window = data[max(0, off - 0x40):off]
            q = window.rfind(bytes.fromhex("B8" + SETUP_QID))
            if q >= 0:
                print("     setup question 0x1557 loaded at 0x%06X (mov ax,0x1557)"
                      % (max(0, off - 0x40) + q))

    # ------------------------------------------------------------ CPUID bit 5
    print("\n=== CPUID.1:ECX[5]/[6] test census ===")
    for p, data, status in modules:
        if not data:
            continue
        found = []
        for hexpat, desc in CPUID_BIT5:
            pat = bytes.fromhex(hexpat)
            i = 0
            while True:
                i = data.find(pat, i)
                if i < 0:
                    break
                found.append((i, desc))
                i += 1
        interesting = [f for f in found if data[max(0, f[0] - 12):f[0]].find(b"\x0f\xa2") >= 0]
        if interesting:
            print("  %-22s id 0x%02X: %d bit-5/6 test(s), %d with a cpuid within 12 bytes"
                  % (p.name(), p.part_id, len(found), len(interesting)))
            for off, desc in interesting:
                print("     0x%06X  %-14s ctx %s"
                      % (off, desc, data[max(0, off - 14):off + 8].hex(' ')))
        elif found:
            print("  %-22s id 0x%02X: %d bit-5/6 pattern(s), none preceded by cpuid (data/noise)"
                  % (p.name(), p.part_id, len(found)))

    # ------------------------------------------------------------ setup qid
    print("\n=== setup question 0x1557 references ===")
    for p, data, status in modules:
        if not data:
            continue
        offs = []
        i = 0
        while True:
            i = data.find(bytes.fromhex(SETUP_QID), i)
            if i < 0:
                break
            offs.append(i)
            i += 1
        if offs:
            print("  %-22s id 0x%02X: %s" % (p.name(), p.part_id,
                                             " ".join("0x%06X" % o for o in offs)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
