#!/usr/bin/env python3
"""v46 (audit A): prove the S3 park stub's port-0x92 bytes in the BUILT image.

The stub only executes on an AP (needs 2 vCPUs and S3TestArm), and its fault
mode is "machine resets inside 16-bit code before any log line".  So the
verification for finding A is a disassembly of the bytes that are actually in
the PE image, not a runtime observation.

What this does:
  1. locate S3ParkStubTemplate / S3ParkStubTemplateEnd in the linker .map,
  2. map their RVAs to file offsets through the PE section table,
  3. extract the template and disassemble the 16-bit entry stage with ndisasm,
  4. assert the required sequence:
         E4 92        inb  $0x92,%al
         A8 02        testb $0x02,%al
         75 xx        jnz  after          (skip the write when A20 is already on)
         24 FC        andb $0xFC,%al      (clear FAST RESET and A20)
         0C 02        orb  $0x02,%al      (enable A20)
         E6 92        outb %al,$0x92
     and that no `orb $0x02` occurs before the 0xFC mask.

Usage:
  python tools/v46_stub_proof.py --efi bochstest/Sse42HvDxe_v46_s3test.efi \
      --map  edkenv/edk2/Build/Sse42HvV46/RELEASE_CLANGPDB/X64/Sse42HvDxe.map \
      --out  symbols/kd/v46a_stub
"""
import argparse
import os
import re
import struct
import subprocess
import sys

NDISASM = r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\tools\nasm-3.02\ndisasm.exe"


def parse_map(path):
    syms = {}
    with open(path, "r", errors="replace") as f:
        for line in f:
            m = re.match(r"^\s*([0-9a-fA-F]{8})\s+[0-9a-fA-F]+\s+\d+\s+(\S+)\s*$", line)
            if m:
                rva = int(m.group(1), 16)
                name = m.group(2)
                if name not in syms:
                    syms[name] = rva
    return syms


def pe_sections(path):
    with open(path, "rb") as f:
        data = f.read()
    if data[:2] != b"MZ":
        raise SystemExit("not a PE image")
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    if data[e_lfanew:e_lfanew + 4] != b"PE\0\0":
        raise SystemExit("missing PE signature")
    coff = e_lfanew + 4
    num_sections = struct.unpack_from("<H", data, coff + 2)[0]
    opt_size = struct.unpack_from("<H", data, coff + 16)[0]
    sec_off = coff + 20 + opt_size
    secs = []
    for i in range(num_sections):
        o = sec_off + i * 40
        name = data[o:o + 8].rstrip(b"\0").decode("ascii", "replace")
        vsize, vaddr, rawsize, rawptr = struct.unpack_from("<IIII", data, o + 8)
        secs.append((name, vaddr, vsize, rawptr, rawsize))
    return data, secs


def rva_to_off(secs, rva):
    for name, vaddr, vsize, rawptr, rawsize in secs:
        if vaddr <= rva < vaddr + max(vsize, rawsize):
            return rawptr + (rva - vaddr)
    raise SystemExit("RVA 0x%x not in any section" % rva)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--efi", required=True)
    ap.add_argument("--map", default="")
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    os.makedirs(args.out, exist_ok=True)
    data, secs = pe_sections(args.efi)

    #
    # Preferred: the linker map gives the exact RVAs.  Fallback (a map is
    # overwritten by the next profile's build): find the stub by its entry
    # signature `cli; mov ax,cs; mov ds,ax; in al,0x92` inside .text and derive
    # the RVA from the section table.  The bytes are what matters; the map only
    # makes the report prettier.
    #
    start = entry64 = end = None
    if args.map:
        syms = parse_map(args.map)
        if all(k in syms for k in ("S3ParkStubTemplate", "S3ParkStubTemplateEnd",
                                   "S3ParkStubEntry64")):
            start = syms["S3ParkStubTemplate"]
            end = syms["S3ParkStubTemplateEnd"]
            entry64 = syms["S3ParkStubEntry64"]
    if start is None:
        sig = bytes([0xFA, 0x8C, 0xC8, 0x8E, 0xD8, 0xE4, 0x92])
        off = data.find(sig)
        if off < 0:
            raise SystemExit("park-stub signature not found in the image")
        for name, vaddr, vsize, rawptr, rawsize in secs:
            if rawptr <= off < rawptr + rawsize:
                start = vaddr + (off - rawptr)
                break
        if start is None:
            raise SystemExit("stub offset is not inside a PE section")
        # The template ends at the data-block end (0x18e after the entry).
        end = start + 0x18E
        entry64 = start + 0x57          # 32-bit far-jump tail offset
    if not (start < entry64 < end):
        raise SystemExit("inconsistent stub symbol RVAs")

    off = rva_to_off(secs, start)
    length = end - start
    stub = data[off:off + length]
    if len(stub) != length:
        raise SystemExit("short read: %d of %d" % (len(stub), length))

    open(os.path.join(args.out, "park_stub.bin"), "wb").write(stub)
    disasm = subprocess.run(
        [NDISASM, "-b", "16", "-o", "0x%x" % (start & 0xFFFF),
         os.path.join(args.out, "park_stub.bin")],
        capture_output=True, text=True)
    text = disasm.stdout
    open(os.path.join(args.out, "park_stub_16.asm"), "w").write(text)

    # The 16-bit entry stage ends at the 32-bit far jump into the 64-bit entry.
    offs = {k: stub.find(bytes(p)) for k, p in {
        "inb92": (0xE4, 0x92), "test2": (0xA8, 0x02),
        "andFC": (0x24, 0xFC), "orb2": (0x0C, 0x02), "out92": (0xE6, 0x92),
    }.items()}
    checks = []
    checks.append(("inb 0x92 present", offs["inb92"] >= 0))
    checks.append(("testb $0x02 present after inb", offs["test2"] > offs["inb92"] >= 0))
    checks.append(("andb $0xFC present", offs["andFC"] > offs["test2"]))
    checks.append(("orb $0x02 after the mask", offs["orb2"] > offs["andFC"]))
    checks.append(("outb 0x92 after the set", offs["out92"] > offs["orb2"]))
    # jnz immediately after `test al,2`: 75 rel8
    jnz_ok = False
    if offs["test2"] >= 0 and offs["test2"] + 2 < len(stub):
        jnz_ok = stub[offs["test2"] + 2] == 0x75
    checks.append(("jnz follows the bit-1 test", jnz_ok))
    # No orb $0x02 between inb and the mask (the old reset bug).
    early_orb = any(stub[i] == 0x0C and stub[i + 1] == 0x02
                    for i in range(offs["inb92"] + 2, max(offs["andFC"], 0)))
    checks.append(("no orb $0x02 before the 0xFC mask", not early_orb))
    # Code must still fit the documented 0x100-byte code window.
    checks.append(("entry64 below 0x100", (entry64 - start) < 0x100))

    lines = ["v46 finding A: S3 park stub port-0x92 byte proof",
             "efi   = %s" % args.efi,
             "map   = %s" % args.map,
             "sym   = S3ParkStubTemplate RVA 0x%x, Entry64 RVA 0x%x, End RVA 0x%x"
             % (start, entry64, end),
             "len   = %d bytes (code window 0x100)" % length,
             "offsets: " + ", ".join("%s=%s" % (k, ("0x%x" % v) if v >= 0 else "MISSING")
                                     for k, v in offs.items()),
             "bytes: " + stub[:offs["out92"] + 2].hex(" "),
             ""]
    ok = True
    for name, good in checks:
        lines.append(("PASS  " if good else "FAIL  ") + name)
        ok = ok and good
    lines.append("")
    lines.append("16-bit disassembly of the entry stage:")
    lines.append(text)
    lines.append("RESULT: " + ("PASS" if ok else "FAIL"))
    report = "\n".join(lines)
    open(os.path.join(args.out, "stub_proof.txt"), "w").write(report)
    print(report)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
