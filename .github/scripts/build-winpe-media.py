#!/usr/bin/env python3
"""Assemble the WinPE arm's boot disk (FAT32 + MBR) from a `copype` media tree.

This is the CI counterpart of `tools/mk_winpe_usb.py`: that script reads a
WinPE ISO, this one reads the directory `copype amd64 <dir>` produces (the ADK
is installed on the runner, so no ISO is needed and no ISO is built).

Layout, and why each path is here:

    \\EFI\\BOOT\\BOOTX64.EFI            the Windows Boot Manager as an EFI
                                        application (PE subsystem 10 - the only
                                        form EDK2's BDS expands for a short-form
                                        boot option)
    \\EFI\\MICROSOFT\\BOOT\\BOOTMGFW.EFI  the same image under the long name
                                        bootmgfw.efi, the path BCD itself refers
                                        to
    \\EFI\\MICROSOFT\\BOOT\\BCD          the *UEFI* boot configuration (loader
                                        \\windows\\system32\\boot\\winload.efi)
    \\BOOT\\BCD                          the PCAT/BIOS configuration bootmgr
                                        also probes; kept so the media is a
                                        faithful WinPE medium
    \\BOOT\\BOOT.SDI                     the RAM-disk SDI container winload
                                        needs for the WIM
    \\BOOT\\FONTS\\*                     boot UI fonts
    \\SOURCES\\BOOT.WIM                the WinPE image itself

The two BCD files are NOT the same file on this media and must not be swapped:
putting the PCAT BCD in the EFI location makes the UEFI boot manager start the
*BIOS* OS loader (winload.exe), which then calls a null BIOS gate and dies in
the real-mode IVT.  That misconfiguration cost this project a whole round
(hw/docs/project/WINPE_BOOT_STATE.md, "blocker 2 is a rig misconfiguration"),
so this script refuses to build an image whose two BCDs are byte-identical.

Nothing here is Windows payload that ships: the script reads the media tree the
runner just built from the ADK and writes a disk image into the job's temporary
directory.  The workflow deletes both before the job ends (docs/CI.md).

Usage:
    python .github/scripts/build-winpe-media.py \
        --media C:/w/WinPE_amd64/media --out C:/w/winpe/winpe.img
"""
import argparse
import hashlib
import os
import subprocess
import sys

# Files copied verbatim from the media tree, as (path inside the media,
# path inside the FAT image).  Ordered so the log reads like the boot order.
FILES = [
    ("BOOT/BOOT.SDI", "BOOT/BOOT.SDI"),
    ("BOOTMGR.EFI", "BOOTMGR.EFI"),
    ("SOURCES/BOOT.WIM", "SOURCES/BOOT.WIM"),
]
# bootmgfw.efi is byte-identical to EFI/BOOT/BOOTX64.EFI on this media; the
# BCD's loader path uses the long name, so both must exist.
COPY_OF_BOOTX64 = ("EFI/MICROSOFT/BOOT/BOOTMGFW.EFI", "EFI/BOOT/BOOTX64.EFI")
# Directories copied recursively, as (media dir, image dir).
TREES = [
    ("BOOT/FONTS", "BOOT/FONTS"),
]


def find(root, rel):
    """Case-insensitive lookup of a media path (copype preserves the ISO case)."""
    cur = root
    for part in rel.split("/"):
        if not os.path.isdir(cur) and part not in ("", "."):
            return None
        entries = os.listdir(cur)
        match = [e for e in entries if e.upper() == part.upper()]
        if not match:
            return None
        cur = os.path.join(cur, match[0])
    return cur


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest().upper()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--media", required=True, help="copype media directory")
    ap.add_argument("--out", required=True, help="FAT32 image to write")
    ap.add_argument("--size-mb", type=int, default=512)
    ap.add_argument("--chs", default="1044,16,63",
                    help="cylinders,heads,spt - the geometry the bochsrc declares")
    args = ap.parse_args()

    media = os.path.abspath(args.media)
    if not os.path.isdir(media):
        raise SystemExit("no such media directory: " + media)

    specs = []
    total = 0

    def add(rel_src, dst, data=None):
        nonlocal total
        if data is None:
            src = find(media, rel_src)
            if src is None or not os.path.isfile(src):
                raise SystemExit("missing from the copype media: " + rel_src)
            data = open(src, "rb").read()
        specs.append("%s=%s" % (dst, _write_temp(dst, data)))
        total += len(data)
        print("  %-38s %10d B" % (dst, len(data)))
        return data

    def _write_temp(name, data):
        # mkfat32.py takes host paths, so stage each blob under the output dir.
        base = os.path.dirname(os.path.abspath(args.out))
        work = os.path.join(base, ".media-blobs")
        os.makedirs(work, exist_ok=True)
        path = os.path.join(work, name.replace("/", "_"))
        with open(path, "wb") as f:
            f.write(data)
        return path

    bootx64 = add("EFI/BOOT/BOOTX64.EFI", "EFI/BOOT/BOOTX64.EFI")
    add(None, COPY_OF_BOOTX64[0], data=bootx64)

    bcd_efi = open(find(media, "EFI/MICROSOFT/BOOT/BCD"), "rb").read()
    bcd_bios = open(find(media, "BOOT/BCD"), "rb").read()
    if bcd_efi == bcd_bios:
        raise SystemExit(
            "the EFI and PCAT BCD are byte-identical - this is the "
            "WINPE_BOOT_STATE.md blocker-2 misconfiguration; refusing to build "
            "an image that would start the BIOS OS loader under UEFI")
    print("  EFI BCD sha256 %s" % hashlib.sha256(bcd_efi).hexdigest().upper())
    print("  PCAT BCD sha256 %s" % hashlib.sha256(bcd_bios).hexdigest().upper())
    add(None, "EFI/MICROSOFT/BOOT/BCD", data=bcd_efi)
    add(None, "BOOT/BCD", data=bcd_bios)

    for rel_src, rel_dst in FILES:
        add(rel_src, rel_dst)

    for media_dir, image_dir in TREES:
        src_dir = find(media, media_dir)
        if src_dir is None:
            # The Boot Manager cannot draw its menu without the boot fonts and
            # in that state it never reaches ExitBootServices inside a sane
            # budget (measured: no EBS in 1800 s without them, EBS at 598 s
            # with them).  A missing font directory is a media build failure
            # with a name, never a silent skip that shows up as a 35-minute
            # timeout much later.
            raise SystemExit("missing from the copype media: " + media_dir +
                             " (the boot manager needs it; refusing to build a media that cannot draw its menu)")
        names = [n for n in sorted(os.listdir(src_dir)) if os.path.isfile(os.path.join(src_dir, n))]
        if not names:
            raise SystemExit("the media has an empty " + media_dir)
        for name in names:
            add(media_dir + "/" + name, image_dir + "/" + name)
        print("  %s: %d file(s), %.1f KB" % (
            image_dir, len(names),
            sum(os.path.getsize(os.path.join(src_dir, n)) for n in names) / 1024.0))

    print("payload: %.1f MB  volume: %d MB" % (total / 1048576.0, args.size_mb))
    if total > (args.size_mb - 16) * 1048576:
        raise SystemExit("volume too small for the payload")

    mkfat32 = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                           "..", "..", "tools", "mkfat32.py")
    cmd = [sys.executable, os.path.abspath(mkfat32), args.out,
           "--size-mb", str(args.size_mb), "--mbr"] + specs
    print("running mkfat32.py ...")
    if subprocess.call(cmd) != 0:
        raise SystemExit("mkfat32 failed")

    # Bochs takes the flat disk size from the bochsrc geometry and refuses a
    # file of any other length, so pad to exactly C*H*S*512.
    cyl, heads, spt = (int(x) for x in args.chs.split(","))
    want = cyl * heads * spt * 512
    with open(args.out, "r+b") as f:
        f.seek(0, 2)
        have = f.tell()
        if have < want:
            f.write(b"\x00" * (want - have))
        elif have > want:
            raise SystemExit("image %d B is larger than geometry %d B" % (have, want))
    print("wrote %s  %d B  sha256=%s  (geometry %d/%d/%d)"
          % (args.out, os.path.getsize(args.out), sha256(args.out), cyl, heads, spt))


if __name__ == "__main__":
    main()
