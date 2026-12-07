#!/usr/bin/env python3
"""Build the second disk of the boot-menu matrix: a FAT32 volume with one loader.

The release candidate (`Sse42Hv_BootUSB.img`, built by `mk_bootusb.py`) is the
*boot medium*: SeaBIOS boots it, DUET's BDS starts the boot manager, the boot
manager loads `Sse42HvDxe.efi` and then enumerates every
`EFI_SIMPLE_FILE_SYSTEM_PROTOCOL` volume on the machine.  This script builds the
volume the menu is supposed to find: an MBR + FAT32 disk whose
`\\EFI\\BOOT\\BOOTX64.EFI` is the payload the arm boots (a Linux loader for the
per-push arm, the WinPE boot manager for the nightly one).

Why a separate script instead of `tools/mkfat32.py` directly:

  * `mkfat32.py` sizes the FAT volume from `--size-mb` and then writes a
    partition entry that starts at LBA 2048, so the partition ends one MiB past
    the end of the file it wrote.  DUET's `PartitionDxe` rejects that partition
    and the menu reports no second volume - measured on the local rig, and the
    reason this script pads the image so the partition ends exactly at the disk
    end.  A payload disk that is silently invisible is the failure mode this
    script exists to prevent;
  * the boot loader must really be a PE image (DUET's `LoadImage` refuses
    anything else with `EFI_UNSUPPORTED`), and a raw `vmlinux` or a shell
    script must fail here rather than in the emulator;
  * the volume gets a real label, so the menu's `volume N label=...` line names
    the payload disk instead of a leftover default.

Nothing proprietary is written here: the caller passes a file the job built on
the runner (a CI loader, or the WinPE media the WinPE workflow assembles and
deletes in the same job).  The image is never uploaded by the WinPE arm.

Usage:
    python3 hw/release/mk_payload_disk.py \
        --out out/payload-linux.img \
        --label LINPAY \
        --file 'EFI/BOOT/BOOTX64.EFI=out/ci-rig/SelfTest.efi'
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import struct
import subprocess
import sys
import tempfile

PART_LBA = 2048
PE_MACHINE_X64 = 0x8664
PE_SUBSYSTEM_EFI_APPLICATION = 10
PE_SUBSYSTEM_EFI_BOOT_DRIVER = 11
PE_SUBSYSTEM_EFI_RUNTIME_DRIVER = 12


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def pe_subsystem(path):
    """Return (machine, subsystem) for a PE32/PE32+ file, or None."""
    with open(path, "rb") as handle:
        head = handle.read(0x200)
        if len(head) < 0x40 or head[:2] != b"MZ":
            return None
        pe = struct.unpack_from("<I", head, 0x3C)[0]
        if pe + 0x40 > len(head):
            handle.seek(pe)
            head2 = handle.read(0x40)
            if len(head2) < 0x40:
                return None
            if head2[:4] != b"PE\0\0":
                return None
            machine = struct.unpack_from("<H", head2, 4)[0]
            # PE32: optional header magic at +24, subsystem at +24+68; PE32+:
            # subsystem at +24+68 as well (the field is in the same place in
            # both optional-header layouts).
            subsystem = struct.unpack_from("<H", head2, 24 + 68)[0]
            return machine, subsystem
        if head[pe:pe + 4] != b"PE\0\0":
            return None
        machine = struct.unpack_from("<H", head, pe + 4)[0]
        subsystem = struct.unpack_from("<H", head, pe + 24 + 68)[0]
        return machine, subsystem


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--out", required=True, help="image to write")
    parser.add_argument("--file", action="append", default=[],
                        help="DEST=SRC inside the volume (repeatable)")
    parser.add_argument("--label", default="PAYLOAD", help="FAT volume label (11 chars max)")
    parser.add_argument("--size-mb", type=int, default=258,
                        help="volume size; the image is padded to PART_LBA + this")
    parser.add_argument("--spc", type=int, default=8, help="sectors per cluster")
    parser.add_argument("--allow-non-pe", action="store_true",
                        help="do not require the BOOTX64.EFI payload to be a PE image")
    parser.add_argument("--json", default="", help="write a layout JSON here")
    args = parser.parse_args(argv)

    if not args.file:
        raise SystemExit("at least one --file DEST=SRC is required")
    out = os.path.abspath(args.out)
    os.makedirs(os.path.dirname(out) or ".", exist_ok=True)

    specs = []
    files = []
    for spec in args.file:
        if "=" not in spec:
            raise SystemExit("bad --file %r: expected DEST=SRC" % spec)
        dest, src = spec.split("=", 1)
        dest = dest.strip("/")
        src = os.path.abspath(src)
        if not os.path.isfile(src) or os.path.getsize(src) == 0:
            raise SystemExit("payload file is missing or empty: " + src)
        if dest.upper() == "EFI/BOOT/BOOTX64.EFI" and not args.allow_non_pe:
            ident = pe_subsystem(src)
            if ident is None:
                raise SystemExit(
                    "%s is not a PE image; DUET's LoadImage would return "
                    "EFI_UNSUPPORTED and the menu would print 'Boot failed'" % src)
            machine, subsystem = ident
            if machine != PE_MACHINE_X64:
                raise SystemExit("%s is a PE for machine 0x%04x, not x86-64" % (src, machine))
            if subsystem not in (PE_SUBSYSTEM_EFI_APPLICATION,
                                 PE_SUBSYSTEM_EFI_BOOT_DRIVER,
                                 PE_SUBSYSTEM_EFI_RUNTIME_DRIVER):
                raise SystemExit(
                    "%s is a PE with subsystem %d, not an EFI image" % (src, subsystem))
            print("payload PE: machine=0x%04x subsystem=%d" % (machine, subsystem))
        specs.append("%s=%s" % (dest, src))
        files.append({"path": dest, "source": src, "bytes": os.path.getsize(src),
                      "sha256": sha256(src)})

    raw = out + ".unpadded"
    mkfat32 = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                           "..", "..", "tools", "mkfat32.py")
    cmd = [sys.executable, os.path.abspath(mkfat32), raw,
           "--size-mb", str(args.size_mb), "--spc", str(args.spc),
           "--label", args.label, "--mbr"] + specs
    print("running:", " ".join(cmd))
    if subprocess.call(cmd) != 0:
        raise SystemExit("mkfat32.py failed")

    with open(raw, "rb") as handle:
        head = handle.read(512)
        handle.seek(0, 2)
        produced = handle.tell()
    mbr_sig = struct.unpack_from("<H", head, 510)[0]
    if mbr_sig != 0xAA55:
        raise SystemExit("mkfat32.py wrote no MBR signature (0x%04x)" % mbr_sig)
    boot_flag = head[446]
    part_type = head[450]
    start_lba, sectors = struct.unpack_from("<II", head, 454)
    if boot_flag != 0x80 or part_type not in (0x0B, 0x0C):
        raise SystemExit("unexpected MBR partition: boot=0x%02x type=0x%02x"
                         % (boot_flag, part_type))
    if start_lba < PART_LBA:
        raise SystemExit("partition start LBA %d is not aligned" % start_lba)
    end = (start_lba + sectors) * 512
    if end < produced:
        raise SystemExit("partition end %d is inside the %d-byte file - refusing" % (end, produced))
    pad = end - produced
    if pad > 16 * 1024 * 1024:
        raise SystemExit("would pad %d bytes, more than the 16 MiB sanity limit" % pad)
    with open(raw, "rb") as handle, open(out, "wb") as target:
        while True:
            chunk = handle.read(1 << 20)
            if not chunk:
                break
            target.write(chunk)
        if pad:
            target.write(b"\0" * pad)
    os.remove(raw)

    # Re-read what was written and prove the partition is inside the disk.
    written = os.path.getsize(out)
    with open(out, "rb") as handle:
        head = handle.read(512)
    start_lba, sectors = struct.unpack_from("<II", head, 454)
    end = (start_lba + sectors) * 512
    if end != written:
        raise SystemExit("padded image ends at %d but the partition ends at %d" % (written, end))

    layout = {
        "image": out,
        "image_bytes": written,
        "image_sha256": sha256(out),
        "label": args.label,
        "bytes_per_sector": 512,
        "sectors_per_cluster": args.spc,
        "cluster_bytes": 512 * args.spc,
        "part_start_lba": start_lba,
        "part_sectors": sectors,
        "part_end_lba": start_lba + sectors,
        "files": files,
    }
    if args.json:
        with open(args.json, "w", encoding="utf-8") as handle:
            json.dump(layout, handle, indent=2)
            handle.write("\n")
    print("payload disk: %s  %d bytes  label=%r  part LBA %d+%d  sha256=%s"
          % (os.path.basename(out), written, args.label, start_lba, sectors,
             layout["image_sha256"]))
    for entry in files:
        print("  %-32s %10d B  %s" % (entry["path"], entry["bytes"], entry["sha256"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
