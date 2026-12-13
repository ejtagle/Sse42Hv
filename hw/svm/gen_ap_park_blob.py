#!/usr/bin/env python3
"""Generate hw/svm/SvmApParkBlob.h from hw/svm/SvmApPark.nasm.

The AP park stub is real-mode and 32-bit code that has to run *below 1 MiB*,
where the SIPI vector can reach it, while the driver is a 64-bit image above
1 MiB.  edk2 cannot easily build a second-mode code section into a PE/COFF
driver, so the stub is assembled as a flat binary and shipped as a byte array;
the C side copies it to a reserved page below 1 MiB and patches the fields
whose values are only known at run time (the page's segment, the 32-bit
far-jump target, the stack pointer, the parameter table and the GDT base).

This script is the reproducible link between the NASM source and the header.
It parses NASM's listing for the labels/instructions whose *offsets* the C
side needs, so a layout edit in the .nasm that moves a patch field either
still matches (labels are symbolic) or fails loudly here (a missing pattern).

Usage:
    python hw/svm/gen_ap_park_blob.py \
        --nasm /path/to/nasm \
        --source hw/svm/SvmApPark.nasm \
        --out hw/svm/SvmApParkBlob.h
"""

import argparse
import os
import re
import subprocess
import sys
import tempfile


ADDR_RE = re.compile(r"^\s*\d+\s+([0-9A-F]{8})\s")


def parse_listing(path):
    """Return (entries, labels) where entries is [(offset, text)] and labels
    maps a label name to the offset of the first instruction after it."""
    entries = []
    labels = {}
    pending_label = None
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            m = ADDR_RE.match(line)
            if m:
                off = int(m.group(1), 16)
                entries.append((off, line))
                if pending_label is not None:
                    labels[pending_label] = off
                    pending_label = None
                continue
            stripped = re.sub(r"^\s*\d+\s+", "", line).rstrip()
            lm = re.match(r"^([A-Za-z_][A-Za-z0-9_.]*):\s*$", stripped)
            if lm:
                pending_label = lm.group(1)
    return entries, labels


def find_offset(entries, needle, start=0):
    for off, line in entries:
        if off >= start and needle in line:
            return off
    raise SystemExit("pattern not found in listing: %r" % needle)


def label_offset(labels, name):
    if name not in labels:
        raise SystemExit("label not found in listing: %r" % name)
    return labels[name]


def emit_array(name, data, out):
    out.write("static CONST UINT8 %s[] = {\n" % name)
    for i in range(0, len(data), 12):
        chunk = data[i:i + 12]
        out.write("  " + ", ".join("0x%02X" % b for b in chunk) + ",\n")
    out.write("};\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--nasm", required=True)
    ap.add_argument("--source", required=True)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    tmpdir = tempfile.mkdtemp(prefix="svm-ap-park-")
    bin_path = os.path.join(tmpdir, "SvmApPark.bin")
    lst_path = os.path.join(tmpdir, "SvmApPark.lst")
    try:
        subprocess.check_call([
            args.nasm, "-f", "bin", args.source,
            "-o", bin_path, "-l", lst_path,
        ])
        with open(bin_path, "rb") as f:
            blob = f.read()
        entries, labels = parse_listing(lst_path)

        canary_start = label_offset(labels, "canary_start")
        pm_entry = label_offset(labels, "pm_entry")
        gdt = label_offset(labels, "gdt")
        table = label_offset(labels, "table")
        host64 = label_offset(labels, "host64_entry")

        # Patch fields in the main (first) page.
        tramp_seg = find_offset(entries, "mov ax, 0x0000") + 1
        pm_far = label_offset(labels, "pm_far_off")
        pm_esp = find_offset(entries, "mov esp, 0x00000800") + 1
        table_base = find_offset(entries, "mov esi, 0x00000440") + 1
        table_count = find_offset(entries, "mov ecx, 16") + 1
        gdtdesc_base = label_offset(labels, "gdtdesc_base")
        run_far = label_offset(labels, "run_far_off")
        canary_seg = find_offset(entries, "mov ax, 0x0000",
                                 start=canary_start) + 1 - canary_start

        # Every patch field must be inside the page it patches.
        main_len = canary_start
        canary_len = 0x1000
        if all(a < b for a, b in ((pm_entry, host64), (host64, gdt),
                                  (gdt, table))):
            pass
        else:
            raise SystemExit("stub layout out of order: pm_entry=0x%X "
                             "host64=0x%X gdt=0x%X table=0x%X" %
                             (pm_entry, host64, gdt, table))
        for name, off in (("tramp_seg", tramp_seg), ("pm_far", pm_far),
                          ("pm_esp", pm_esp), ("table_base", table_base),
                          ("table_count", table_count),
                          ("gdtdesc_base", gdtdesc_base),
                          ("run_far", run_far), ("host64", host64)):
            if not 0 <= off < main_len:
                raise SystemExit("%s offset 0x%X outside main page 0x%X" %
                                 (name, off, main_len))
        if not 0 <= canary_seg < canary_len:
            raise SystemExit("canary_seg offset outside canary page")
        if len(blob) != canary_start + canary_len:
            raise SystemExit("unexpected blob size 0x%X (canary_start=0x%X)" %
                             (len(blob), canary_start))

        main_bytes = blob[:main_len]
        canary_bytes = blob[canary_start:canary_start + canary_len]

        with open(args.out, "w", encoding="utf-8", newline="\n") as out:
            out.write("// GENERATED FILE - do not edit.\n")
            out.write("// Emitted by hw/svm/gen_ap_park_blob.py from "
                      "hw/svm/SvmApPark.nasm.\n")
            out.write("//\n")
            out.write("// Byte layout of the two below-1-MiB pages the AP park "
                      "path copies\n")
            out.write("// at driver init.  Every OFF_* value is a byte offset "
                      "into the page\n")
            out.write("// named by its prefix; the C side patches those "
                      "fields with the\n")
            out.write("// run-time physical address of the page.\n\n")
            out.write("#ifndef SVM_AP_PARK_BLOB_H_\n")
            out.write("#define SVM_AP_PARK_BLOB_H_\n\n")
            out.write("#define SVM_AP_PARK_MAIN_SIZE      0x%X\n" % main_len)
            out.write("#define SVM_AP_PARK_CANARY_SIZE    0x%X\n" %
                      canary_len)
            out.write("#define SVM_AP_PARK_OFF_PM_ENTRY   0x%X\n" % pm_entry)
            out.write("#define SVM_AP_PARK_OFF_GDT        0x%X\n" % gdt)
            out.write("#define SVM_AP_PARK_OFF_TABLE      0x%X\n" % table)
            out.write("#define SVM_AP_PARK_OFF_TRAMP_SEG  0x%X\n" %
                      tramp_seg)
            out.write("#define SVM_AP_PARK_OFF_PM_FAR     0x%X\n" % pm_far)
            out.write("#define SVM_AP_PARK_OFF_PM_ESP     0x%X\n" % pm_esp)
            out.write("#define SVM_AP_PARK_OFF_TABLE_BASE 0x%X\n" %
                      table_base)
            out.write("#define SVM_AP_PARK_OFF_TABLE_COUNT 0x%X\n" %
                      table_count)
            out.write("#define SVM_AP_PARK_OFF_GDTDESC_BASE 0x%X\n" %
                      gdtdesc_base)
            out.write("#define SVM_AP_PARK_OFF_RUN_FAR    0x%X\n" % run_far)
            out.write("#define SVM_AP_PARK_OFF_HOST64     0x%X\n" % host64)
            out.write("#define SVM_AP_PARK_OFF_CANARY_SEG 0x%X\n" %
                      canary_seg)
            out.write("#define SVM_AP_PARK_OFF_CANARY_COUNTER 0x100\n\n")
            emit_array("mSvmApParkMain", main_bytes, out)
            out.write("\n")
            emit_array("mSvmApParkCanary", canary_bytes, out)
            out.write("\n#endif // SVM_AP_PARK_BLOB_H_\n")
        print("wrote %s (main=0x%X canary=0x%X)" %
              (args.out, main_len, canary_len))
    finally:
        for path in (bin_path, lst_path):
            try:
                os.unlink(path)
            except OSError:
                pass
        try:
            os.rmdir(tmpdir)
        except OSError:
            pass


if __name__ == "__main__":
    sys.exit(main())
