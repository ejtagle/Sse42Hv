"""Build the DUET USB image (MBR + single FAT32 partition, 4 KiB clusters).

Layout is fixed to the size that already booted from this board's AMI USB-HDD
emulation: 1,249,920 sectors (639,959,040 bytes), partition 1 at LBA 2048 with
1,247,872 sectors.  DUET's own MBR (Mbr.com) and FAT32 VBR (bs32.com, with the
RootEntCnt/FAT32 fix) are installed verbatim apart from the BPB graft and the
documented patch.
"""
import os
import struct
import sys

BPS = 512
SPC = 8                       # 4 KiB clusters
RSVD = 32
NFATS = 2
PART_START = 2048
TOTAL_SEC = 1249920
PART_SEC = TOTAL_SEC - PART_START
LABEL = b"SSE42HV    "
STARTUP_NSH = os.environ.get("DUET_STARTUP", "")
#
# Test-only: when set (e.g. "2"), add \NVTEST.RT with that target count.  NvTest
# then runs its ResetSystem() runtime-flush test; the shipped image leaves this
# unset and has no NvTest at all.
#
NVTEST_RT = os.environ.get("DUET_NVTEST_RT", "")

ROOT = r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
BOOT_BIN = os.path.join(ROOT, r"work\duet\edk2-201808\DuetPkg\BootSector\bin")
FV = os.environ.get("DUET_FV", os.path.join(ROOT, r"work\duet\edk2-201808\Build\DuetPkgX64\DEBUG_VS2015x86\FV"))
LAUNCHER = os.environ.get("DUET_LAUNCHER", os.path.join(ROOT, r"work\duet\edk2-201808\Build\DuetPkgX64\DEBUG_VS2015x86\X64\DuetPkg\Launcher\Launcher\DEBUG\Sse42HvLauncher.efi"))
DRIVER = os.environ.get("DUET_DRIVER", os.path.join(ROOT, r"bochstest\Sse42HvDxe_hw_hw.efi"))
WINPE = os.path.join(ROOT, r"work\duet\winpe")
OUT = os.environ.get("DUET_OUT", os.path.join(ROOT, r"out\Sse42Hv_DUET.img"))

#
# DUET's NV variable store lives in a single 16 KiB file in the ROOT directory
# of the boot volume, with an 8.3 name that the boot sector (bs32.com) scans
# for literally: "EFIVAR  BIN".  Start32 reads it into 0x15000 before DxeIpl
# builds the variable FV, and FSVariable writes it back through the FAT driver
# on every variable change.
#
# Preallocating it here (a) guarantees the loader finds a valid store on the
# very first boot, (b) fixes its cluster chain once and for all, so later
# in-place writes never touch FAT metadata and an interrupted write can never
# corrupt the filesystem.
#
NV_STORAGE_SIZE = 0x4000
NV_STORE_GUID = bytes.fromhex("1636cfdd7532644198b6fe85707ffe7d")
NV_STORE_FORMATTED = 0x5A
NV_STORE_HEALTHY = 0xFE


def empty_nv_store():
    """VARIABLE_STORE_HEADER + 0xFF body, byte-identical to what DUET formats."""
    import struct as _s
    hdr = NV_STORE_GUID + _s.pack("<IBBHI", NV_STORAGE_SIZE, NV_STORE_FORMATTED,
                                  NV_STORE_HEALTHY, 0, 0)
    assert len(hdr) == 28, len(hdr)
    return hdr + b"\xff" * (NV_STORAGE_SIZE - len(hdr))




def calc_geometry(total):
    fatsz = 1
    clusters = 0
    for _ in range(64):
        data = total - RSVD - NFATS * fatsz
        clusters = data // SPC
        need = ((clusters + 2) * 4 + BPS - 1) // BPS
        if need == fatsz:
            break
        fatsz = need
    data_start = RSVD + NFATS * fatsz
    clusters = (total - data_start) // SPC
    return fatsz, clusters, data_start


def chs(lba, heads=255, spt=63):
    c = lba // (heads * spt)
    r = lba % (heads * spt)
    h = r // spt
    s = r % spt + 1
    return bytes([(s & 0x3F) | ((c >> 2) & 0xC0), c & 0xFF, h & 0xFF])


def _split(name):
    return name.rsplit(".", 1) if "." in name else (name, "")


def _fits83(name):
    base, ext = _split(name)
    return 1 <= len(base) <= 8 and len(ext) <= 3


def _checksum(short11):
    s = 0
    for b in short11:
        s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
    return s


def _lfn_entries(name, short11):
    csum = _checksum(short11)
    units = [name.encode("utf-16-le")[i:i + 2] for i in range(0, len(name) * 2, 2)]
    if len(units) % 13:
        units.append(b"\x00\x00")
    while len(units) % 13:
        units.append(b"\xff\xff")
    out = []
    count = len(units) // 13
    for i in range(count, 0, -1):
        grp = units[(i - 1) * 13:i * 13]
        e = bytearray(32)
        e[0] = i | (0x40 if i == count else 0)
        e[1:11] = b"".join(grp[0:5])
        e[11] = 0x0F
        e[13] = csum
        e[14:26] = b"".join(grp[5:11])
        e[28:32] = b"".join(grp[11:13])
        out.append(bytes(e))
    return b"".join(out)


def short_name(name, used):
    base, ext = _split(name)
    if _fits83(name):
        cand = (base.upper().ljust(8) + ext.upper().ljust(3)).encode("ascii")
        if cand not in used:
            used.add(cand)
            return cand
    stem = "".join(ch for ch in base.upper() if ch not in " .")[:6] or "FILE"
    n = 1
    while True:
        cand = ((stem + "~" + str(n))[:8].ljust(8) + ext.upper()[:3].ljust(3)).encode("ascii")
        if cand not in used:
            used.add(cand)
            return cand
        n += 1


def dirent(name11, attr, cluster, size):
    return struct.pack(
        "<11sBBBHHHHHHHI", name11, attr, 0, 0, 0, 0, 0,
        (cluster >> 16) & 0xFFFF, 0, 0, cluster & 0xFFFF, size)


def entry(name, attr, cluster, size, used):
    short = short_name(name, used)
    base, ext = _split(name)
    compact = base.upper() + (("." + ext.upper()) if ext else "")
    out = b""
    if name != compact:
        out += _lfn_entries(name, short)
    out += dirent(short, attr, cluster, size)
    return out


class Fat32Image:
    def __init__(self, path, image_total, vol_total):
        self.path = path
        self.total = vol_total
        self.fatsz, self.clusters, self.data_start = calc_geometry(vol_total)
        assert self.clusters >= 65525, "not FAT32"
        assert self.data_start + self.clusters * SPC <= self.total
        self.fat = [0] * (self.clusters + 2)
        self.fat[0] = 0x0FFFFFF8
        self.fat[1] = 0x0FFFFFFF
        self.next_free = 2
        self.f = open(path, "wb")
        self.f.truncate(image_total * BPS)
        self.used_clusters = 0

    def alloc(self, count):
        first = self.next_free
        for i in range(count):
            c = self.next_free
            self.next_free += 1
            self.fat[c] = (c + 1) if i < count - 1 else 0x0FFFFFFF
        self.used_clusters += count
        return first

    def cluster_offset(self, c):
        return (PART_START + self.data_start + (c - 2) * SPC) * BPS

    def write_data(self, data, cluster):
        c = cluster
        pos = 0
        while pos < len(data):
            chunk = data[pos:pos + SPC * BPS]
            self.f.seek(self.cluster_offset(c))
            self.f.write(chunk)
            pos += len(chunk)
            c = self.fat[c]

    def add_file(self, data):
        count = max(1, (len(data) + SPC * BPS - 1) // (SPC * BPS))
        first = self.alloc(count)
        self.write_data(data, first)
        return first, len(data)

    def add_dir(self):
        return self.alloc(1)

    def boot_sector(self):
        bs = bytearray(BPS)
        bs[0:3] = b"\xEB\x58\x90"
        bs[3:11] = b"INTEL   "
        struct.pack_into("<H", bs, 11, BPS)
        bs[13] = SPC
        struct.pack_into("<H", bs, 14, RSVD)
        bs[16] = NFATS
        struct.pack_into("<H", bs, 17, 0)
        struct.pack_into("<H", bs, 19, 0)
        bs[21] = 0xF8
        struct.pack_into("<H", bs, 22, 0)
        struct.pack_into("<H", bs, 24, 63)
        struct.pack_into("<H", bs, 26, 255)
        struct.pack_into("<I", bs, 28, PART_START)
        struct.pack_into("<I", bs, 32, self.total)
        struct.pack_into("<I", bs, 36, self.fatsz)
        struct.pack_into("<H", bs, 40, 0)
        struct.pack_into("<H", bs, 42, 0)
        struct.pack_into("<I", bs, 44, 2)
        struct.pack_into("<H", bs, 48, 1)
        struct.pack_into("<H", bs, 50, 6)
        bs[64] = 0x80
        bs[66] = 0x29
        struct.pack_into("<I", bs, 67, 0x53534534)
        bs[71:82] = LABEL
        bs[82:90] = b"FAT32   "
        bs[510:512] = b"\x55\xAA"
        return bytes(bs)

    def write_meta(self, bs):
        base = PART_START * BPS
        self.f.seek(base)
        self.f.write(bs)
        self.f.seek(base + 6 * BPS)
        self.f.write(bs)
        fsinfo = bytearray(BPS)
        struct.pack_into("<I", fsinfo, 0, 0x41615252)
        struct.pack_into("<I", fsinfo, 484, 0x61417272)
        struct.pack_into("<I", fsinfo, 488, 0xFFFFFFFF)
        struct.pack_into("<I", fsinfo, 492, self.next_free)
        struct.pack_into("<I", fsinfo, 508, 0xAA550000)
        self.f.seek(base + 1 * BPS)
        self.f.write(fsinfo)
        self.f.seek(base + 7 * BPS)
        self.f.write(fsinfo)

    def write_fat(self):
        fat = bytearray((self.clusters + 2) * 4)
        for i, v in enumerate(self.fat):
            if v:
                struct.pack_into("<I", fat, i * 4, v & 0x0FFFFFFF)
        base = PART_START * BPS + RSVD * BPS
        for n in range(NFATS):
            self.f.seek(base + n * self.fatsz * BPS)
            self.f.write(fat)


def main():
    fatsz, clusters, data_start = calc_geometry(PART_SEC)
    print(f"partition {PART_SEC} sectors, FAT {fatsz} sectors, {clusters} clusters, data LBA {PART_START + data_start}")

    img = Fat32Image(OUT, TOTAL_SEC, PART_SEC)
    bs = img.boot_sector()

    root = img.alloc(1)
    assert root == 2

    def rd(p):
        with open(p, "rb") as f:
            return f.read()

    efildr = rd(os.path.join(FV, "EfiLdr20"))
    efildr_cl, efildr_len = img.add_file(efildr)
    drv = rd(DRIVER)
    drv_cl, drv_len = img.add_file(drv)
    lnch = rd(LAUNCHER)
    lnch_cl, lnch_len = img.add_file(lnch)
    efivar = empty_nv_store()
    efivar_cl, efivar_len = img.add_file(efivar)
    if NVTEST_RT:
        rt_cl, rt_len = img.add_file(NVTEST_RT.encode("ascii") + b"\r\n")

    d_efi = img.add_dir()
    d_boot = img.add_dir()       # EFI/BOOT
    d_ms = img.add_dir()         # EFI/MICROSOFT
    d_msboot = img.add_dir()     # EFI/MICROSOFT/BOOT
    d_src = img.add_dir()
    d_rootboot = img.add_dir()   # \BOOT

    bootmgfw = rd(os.path.join(WINPE, "EFI", "MICROSOFT", "BOOT", "BOOTMGFW.EFI"))
    bmg_cl, bmg_len = img.add_file(bootmgfw)
    bcd = rd(os.path.join(WINPE, "EFI", "MICROSOFT", "BOOT", "BCD"))
    bcd_cl, bcd_len = img.add_file(bcd)
    sdi = rd(os.path.join(WINPE, "BOOT", "BOOT.SDI"))
    sdi_cl, sdi_len = img.add_file(sdi)
    wim = rd(os.path.join(WINPE, "SOURCES", "BOOT.WIM"))
    wim_cl, wim_len = img.add_file(wim)

    used = set()
    root_entries = [dirent(LABEL, 0x08, 0, 0)]
    if STARTUP_NSH:
        sh = rd(STARTUP_NSH)
        sh_cl, sh_len = img.add_file(sh)
        root_entries.append(entry("startup.nsh", 0x20, sh_cl, sh_len, used))
    root_entries.append(entry("EFILDR20", 0x20, efildr_cl, efildr_len, used))
    root_entries.append(entry("EFIVAR.BIN", 0x20, efivar_cl, efivar_len, used))
    if NVTEST_RT:
        root_entries.append(entry("NVTEST.RT", 0x20, rt_cl, rt_len, used))
    root_entries.append(entry("Sse42HvDxe.efi", 0x20, drv_cl, drv_len, used))
    root_entries.append(entry("EFI", 0x10, d_efi, 0, used))
    root_entries.append(entry("SOURCES", 0x10, d_src, 0, used))
    root_entries.append(entry("BOOT", 0x10, d_rootboot, 0, used))
    img.write_data(b"".join(root_entries), root)

    used = set()
    efi_entries = [
        dirent(b".          ", 0x10, d_efi, 0),
        dirent(b"..         ", 0x10, 0, 0),
        entry("BOOT", 0x10, d_boot, 0, used),
        entry("Microsoft", 0x10, d_ms, 0, used),
    ]
    img.write_data(b"".join(efi_entries), d_efi)

    used = set()
    boot_entries = [
        dirent(b".          ", 0x10, d_boot, 0),
        dirent(b"..         ", 0x10, d_efi, 0),
        entry("BOOTX64.EFI", 0x20, lnch_cl, lnch_len, used),
    ]
    img.write_data(b"".join(boot_entries), d_boot)

    used = set()
    ms_entries = [
        dirent(b".          ", 0x10, d_ms, 0),
        dirent(b"..         ", 0x10, d_efi, 0),
        entry("BOOT", 0x10, d_msboot, 0, used),
    ]
    img.write_data(b"".join(ms_entries), d_ms)

    used = set()
    msboot_entries = [
        dirent(b".          ", 0x10, d_msboot, 0),
        dirent(b"..         ", 0x10, d_ms, 0),
        entry("bootmgfw.efi", 0x20, bmg_cl, bmg_len, used),
        entry("BCD", 0x20, bcd_cl, bcd_len, used),
    ]
    img.write_data(b"".join(msboot_entries), d_msboot)

    used = set()
    src_entries = [
        dirent(b".          ", 0x10, d_src, 0),
        dirent(b"..         ", 0x10, 0, 0),
        entry("BOOT.WIM", 0x20, wim_cl, wim_len, used),
    ]
    img.write_data(b"".join(src_entries), d_src)

    used = set()
    rootboot_entries = [
        dirent(b".          ", 0x10, d_rootboot, 0),
        dirent(b"..         ", 0x10, 0, 0),
        entry("BOOT.SDI", 0x20, sdi_cl, sdi_len, used),
    ]
    img.write_data(b"".join(rootboot_entries), d_rootboot)

    img.write_meta(bs)
    img.write_fat()

    mbr = bytearray(rd(os.path.join(BOOT_BIN, "Mbr.com")))
    assert len(mbr) == 512
    mbr[0x1B6] = 0x80
    mbr[0x1B7] = 0x00
    e = 0x1BE
    mbr[e] = 0x80
    mbr[e + 1:e + 4] = chs(PART_START)
    mbr[e + 4] = 0x0C
    mbr[e + 5:e + 8] = chs(PART_START + PART_SEC - 1)
    struct.pack_into("<I", mbr, e + 8, PART_START)
    struct.pack_into("<I", mbr, e + 12, PART_SEC)
    mbr[510:512] = b"\x55\xAA"
    img.f.seek(0)
    img.f.write(mbr)

    vbr = bytearray(rd(os.path.join(BOOT_BIN, "bs32.com")))
    assert len(vbr) == 512
    assert bytes(vbr[0x8C:0xA2]) == bytes.fromhex(
        "8B8E1100C1E1058BD981E3FF010F853C018BD9C1EB09"), "unexpected bs32 layout"
    vbr[3:90] = bs[3:90]
    vbr[0x8C:0xA2] = bytes.fromhex("8A8E0D0032EDC1E1098BD9C1EB09") + b"\x90" * 8
    vbr[0xB0:0xB2] = b"\x90\x90"
    struct.pack_into("<I", vbr, 0x1FA, 0)
    vbr[510:512] = b"\x55\xAA"
    img.f.seek(PART_START * BPS)
    img.f.write(vbr)

    img.f.flush()
    img.f.close()
    size = os.path.getsize(OUT)
    print(f"wrote {OUT}: {size:,} bytes, {img.used_clusters} clusters used")
    print(f"  EFILDR20 cluster={efildr_cl} len={efildr_len}")
    print(f"  EFIVAR.BIN cluster={efivar_cl} len={efivar_len} "
          f"LBA={PART_START + data_start + (efivar_cl - 2) * SPC}")
    print(f"  driver   cluster={drv_cl} len={drv_len}")
    print(f"  launcher cluster={lnch_cl} len={lnch_len}")
    print(f"  bootmgfw cluster={bmg_cl} len={bmg_len} BCD={bcd_len} SDI={sdi_len} WIM={wim_len}")


if __name__ == "__main__":
    main()






