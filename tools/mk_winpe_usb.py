#!/usr/bin/env python3
"""Build a WinPE USB (FAT32 + MBR) image from the WinPE ISO.

The UEFI way to boot WinPE from a disk is the "USB stick" layout: a FAT32
partition holding

    \\EFI\\BOOT\\BOOTX64.EFI     (the Windows Boot Manager, from the ISO)
    \\EFI\\MICROSOFT\\BOOT\\BCD  (long-name copy of \\BOOT\\BCD)
    \\BOOT\\BCD                  (fallback path bootmgr also probes)
    \\BOOT\\BOOT.SDI             (RAM-disk SDI container)
    \\BOOT\\FONTS\\*             (menu fonts)
    \\SOURCES\\BOOT.WIM         (the WinPE image)

which is exactly what `MakeWinPEMedia /UFD` produces.  It avoids depending on
the firmware's ISO9660/El Torito support: the firmware only needs a FAT driver.

Usage:
    python tools/mk_winpe_usb.py WinPE_25H2.iso out.img --size-mb 512
"""
import hashlib
import os
import struct
import subprocess
import sys
import tempfile

SECTOR = 2048
HERE = os.path.dirname(os.path.abspath(__file__))


class Iso:
    def __init__(self, path):
        self.fs = open(path, "rb")

    def sector(self, lba, count=1):
        self.fs.seek(lba * SECTOR)
        return self.fs.read(SECTOR * count)

    def parse(self, extent, size):
        data = self.sector(extent, (size + SECTOR - 1) // SECTOR)
        out = {}
        pos = 0
        while pos < len(data):
            ln = data[pos]
            if ln == 0:
                pos = ((pos // SECTOR) + 1) * SECTOR
                if pos >= len(data):
                    break
                continue
            rec = data[pos:pos + ln]
            if len(rec) < 33:
                break
            elba = struct.unpack_from("<I", rec, 2)[0]
            dl = struct.unpack_from("<I", rec, 10)[0]
            flags = rec[25]
            nl = rec[32]
            nm = rec[33:33 + nl].decode("latin-1")
            if nm not in ("\x00", "\x01"):
                out[nm.split(";")[0].upper()] = (elba, dl, flags)
            pos += ln
        return out

    def root(self):
        pvd = self.sector(16)
        assert pvd[1:6] == b"CD001", "not an ISO9660 primary volume"
        return self.parse(struct.unpack_from("<I", pvd, 158)[0],
                          struct.unpack_from("<I", pvd, 166)[0])

    def lookup(self, path):
        cur = self.root()
        e = None
        parts = path.split("/")
        for i, comp in enumerate(parts):
            e = cur.get(comp.upper())
            if e is None:
                # This media keeps the long names in its UDF bridge and leaves
                # the ISO9660 tree 8.3-truncated ("EFI/MICROSOF"), so accept a
                # unique prefix match for a component that does not match
                # exactly.  Ambiguous prefixes stay "not found" on purpose.
                cands = [k for k in cur if k.startswith(comp.upper()[:8])]
                if len(cands) == 1:
                    e = cur[cands[0]]
                else:
                    return None
            if i != len(parts) - 1:
                cur = self.parse(e[0], e[1])
        return e

    def read(self, path):
        e = self.lookup(path)
        if e is None:
            raise SystemExit("not in ISO: " + path)
        lba, size, _ = e
        return self.sector(lba, (size + SECTOR - 1) // SECTOR)[:size]

    def ls(self, path):
        e = self.lookup(path)
        if e is None:
            return []
        return sorted(self.parse(e[0], e[1]).items())

    def close(self):
        self.fs.close()


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    iso_path, out = sys.argv[1], sys.argv[2]
    size_mb = 512
    # Optional overrides for the two BCD stores (e.g. one patched offline by
    # tools/bcd_kd.py to enable kernel debugging); the ISO's copies are used
    # when they are not given.
    efi_bcd_override = None
    bios_bcd_override = None
    # Bochs takes the flat disk size from the bochsrc geometry and refuses a
    # file of any other length, so the image is padded to exactly C*H*S*512.
    # The FAT volume itself stays the 512 MiB partition at LBA 2048.
    chs = (1044, 16, 63)
    for i, a in enumerate(sys.argv):
        if a == "--size-mb":
            size_mb = int(sys.argv[i + 1])
        if a == "--chs":
            chs = tuple(int(x) for x in sys.argv[i + 1].split(","))
        if a == "--efi-bcd":
            efi_bcd_override = sys.argv[i + 1]
        if a == "--bios-bcd":
            bios_bcd_override = sys.argv[i + 1]

    iso = Iso(iso_path)
    work = tempfile.mkdtemp(prefix="winpe_usb_")
    specs = []

    def add(iso_path, fat_path, data=None):
        data = data if data is not None else iso.read(iso_path)
        dst = os.path.join(work, fat_path.replace("/", "_"))
        with open(dst, "wb") as f:
            f.write(data)
        specs.append("%s=%s" % (fat_path, dst))
        print("  %-36s %11d B" % (fat_path, len(data)))

    add("EFI/BOOT/BOOTX64.EFI", "EFI/BOOT/BOOTX64.EFI")
    # The ISO's EFI/BOOT/BOOTX64.EFI is the Windows Boot Manager built as an
    # EFI application (subsystem 10), the only form EDK2's BDS will expand and
    # load from a short-form boot option.  The ISO *root* BOOTMGR.EFI is
    # subsystem 16 (WINDOWS_BOOT_APPLICATION): BDS rejects it as a boot option
    # target, but the optical chain (cdboot) loads it, so keep it at the root.
    bm = iso.read("EFI/BOOT/BOOTX64.EFI")
    add(None, "EFI/MICROSOFT/BOOT/BOOTMGFW.EFI", bm)
    add("BOOTMGR.EFI", "BOOTMGR.EFI")
    # The media carries TWO boot configurations and they are NOT the same file:
    #   \BOOT\BCD                    -> loader \windows\system32\boot\winload.exe
    #                                   (the PCAT/BIOS OS loader, meant to be
    #                                   started by the BIOS boot manager)
    #   \EFI\Microsoft\Boot\BCD      -> loader \windows\system32\boot\winload.efi
    #                                   (the UEFI OS loader)
    # A UEFI boot manager reads the EFI one.  Putting the PCAT BCD in the EFI
    # location (as this script did until b3) makes the UEFI boot manager load
    # winload.exe, which then runs its BIOS firmware path with the BIOS-call
    # gate its real starter would have supplied - the gate is NULL, the loader
    # calls address 0, and the boot dies in the real-mode IVT.  That is a rig
    # misconfiguration, not a guest or hypervisor defect.
    bcd_bios = iso.read("BOOT/BCD")
    bcd_efi = iso.read("EFI/Microsoft/Boot/BCD")
    if bcd_efi == bcd_bios:
        raise SystemExit("EFI and PCAT BCD are identical - unexpected for this media")
    if efi_bcd_override:
        with open(efi_bcd_override, "rb") as f:
            bcd_efi = f.read()
        print("  EFI BCD overridden from %s (%d B, sha256 %s)"
              % (efi_bcd_override, len(bcd_efi),
                 hashlib.sha256(bcd_efi).hexdigest().upper()))
    if bios_bcd_override:
        with open(bios_bcd_override, "rb") as f:
            bcd_bios = f.read()
    add(None, "EFI/MICROSOFT/BOOT/BCD", bcd_efi)
    add(None, "BOOT/BCD", bcd_bios)
    add("BOOT/BOOT.SDI", "BOOT/BOOT.SDI")
    for name, _e in iso.ls("BOOT/FONTS"):
        add("BOOT/FONTS/" + name, "BOOT/FONTS/" + name)
    add("SOURCES/BOOT.WIM", "SOURCES/BOOT.WIM")
    iso.close()

    need = sum(os.path.getsize(s.split("=", 1)[1]) for s in specs)
    print("payload: %.1f MB  volume: %d MB" % (need / 1048576.0, size_mb))
    if need > (size_mb - 16) * 1048576:
        raise SystemExit("volume too small for the payload")

    cmd = [sys.executable, os.path.join(HERE, "mkfat32.py"), out,
           "--size-mb", str(size_mb), "--mbr"] + specs
    print("running mkfat32.py ...")
    rc = subprocess.call(cmd)
    if rc != 0:
        raise SystemExit("mkfat32 failed rc=%d" % rc)

    # Pad to the exact CHS geometry the bochsrc declares (the image is opened
    # with cylinders/heads/spt, so its length must be C*H*S*512).
    want = chs[0] * chs[1] * chs[2] * 512
    with open(out, "r+b") as f:
        f.seek(0, 2)
        have = f.tell()
        if have < want:
            f.write(b"\x00" * (want - have))
        elif have > want:
            raise SystemExit("image %d B is larger than geometry %d B" % (have, want))
    print("geometry: %d/%d/%d -> %d B" % (chs[0], chs[1], chs[2], want))
    h = hashlib.sha256(open(out, "rb").read()).hexdigest().upper()
    print("wrote %s  %d B  sha256=%s" % (out, os.path.getsize(out), h))


if __name__ == "__main__":
    main()
