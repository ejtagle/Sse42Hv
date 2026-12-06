"""Assemble a Clover EFI (legacy BIOS) test disk with the current harness.

Chain: SeaBIOS -> boot0af (MBR) -> boot1f32 (VBR) -> \\boot (boot7)
       -> CloverEFI -> EFI/CLOVER/drivers/UEFI/SelfTest.efi (our harness)
       -> container at 0x20000000 (Bochs BX_LOADFILE) -> Sse42HvDxe + Linux.

Geometry is exact: 640 cylinders * 16 heads * 63 sectors = 320 MB, the size
Clover's INT 13h code expects, and every CHS field (MBR partition entry and
FAT32 BPB) agrees with it.  Both FATs are written by mkfat32's flush_fat().
"""
import pathlib
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).parent))
from mkfat32 import Fat32  # noqa: E402

ROOT = pathlib.Path(r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace")
CLOVER = ROOT / "clover_src" / "CloverV2-5176" / "CloverV2"
OUT = ROOT / "bochstest" / "clover_test2.img"
HARNESS = ROOT / "edkenv" / "edk2" / "Build" / "OvmfX64" / "DEBUG_CLANGPDB" / "X64" / "SelfTest.efi"
BEACON = ROOT / "edkenv" / "edk2" / "Build" / "Sse42HvTest" / "DEBUG_CLANGPDB" / "X64" / "Sse42TestApp.efi"

CYL, HEADS, SPT = 640, 16, 63
TOTAL_SECTORS = CYL * HEADS * SPT          # 645120 sectors = 330,301,440 bytes
PART_LBA = 2048


def chs(lba):
    """LBA -> (cylinder, head, sector) for the disk's own geometry."""
    s = lba % SPT + 1
    h = (lba // SPT) % HEADS
    c = lba // (SPT * HEADS)
    if c > 1023:
        return (0xFE, 0xFF, 0xFF)          # CHS overflow marker, LBA still valid
    return (c, h, s)


def chs_bytes(lba):
    c, h, s = chs(lba)
    return bytes([h & 0xFF, ((c >> 2) & 0xC0) | (s & 0x3F), c & 0xFF])


files = {}
efi_root = CLOVER / "EFI"
for p in efi_root.rglob("*"):
    if p.is_file():
        files[f"EFI/{p.relative_to(efi_root).as_posix()}"] = p.read_bytes()

if "EFI/CLOVER/config.plist" not in files:
    sample = efi_root / "CLOVER" / "config-sample.plist"
    if sample.exists():
        files["EFI/CLOVER/config.plist"] = sample.read_bytes()

# stage 2 loader must be named "BOOT" at the volume root (FAT is case-insensitive)
files["boot"] = (CLOVER / "Bootloaders" / "x64" / "boot7").read_bytes()

# our harness as a UEFI driver; every folder name Clover generations use
assert HARNESS.exists(), HARNESS
hv = HARNESS.read_bytes()
for d in ("drivers/UEFI", "drivers64UEFI", "drivers64", "drivers/BIOS"):
    files[f"EFI/CLOVER/{d}/SelfTest.efi"] = hv
if BEACON.exists():
    files["EFI/CLOVER/drivers/UEFI/Sse42TestApp.efi"] = BEACON.read_bytes()

print(f"tree: {len(files)} files, {sum(len(v) for v in files.values()):,} bytes")

fs = Fat32(0, base=PART_LBA * 512, spc=8, total_sectors=TOTAL_SECTORS - PART_LBA)
fs.make_tree(files)
fs.flush_fat()

base = PART_LBA * 512
fs.boot_sector(base)
struct.pack_into("<I", fs.img, base + 28, PART_LBA)          # hidden sectors

# VBR: boot1f32 code with our BPB fields preserved
b1 = bytearray((CLOVER / "BootSectors" / "boot1f32").read_bytes()[:512])
b1[3:90] = bytes(fs.img[base + 3:base + 90])
b1[510:512] = b"\x55\xAA"
fs.img[base:base + 512] = bytes(b1)

# MBR: boot0af code + one FAT32-LBA partition with real CHS values
mbr = bytearray(512)
b0 = (CLOVER / "BootSectors" / "boot0af").read_bytes()[:446]
mbr[0:len(b0)] = b0
e = 446
mbr[e] = 0x80
mbr[e + 1:e + 4] = chs_bytes(PART_LBA)
mbr[e + 4] = 0x0C
mbr[e + 5:e + 8] = chs_bytes(PART_LBA + fs.total - 1)
struct.pack_into("<I", mbr, e + 8, PART_LBA)
struct.pack_into("<I", mbr, e + 12, fs.total)
mbr[510:512] = b"\x55\xAA"
fs.img[0:512] = mbr

out = bytes(fs.img[:PART_LBA * 512]) + bytes(fs.img[PART_LBA * 512:PART_LBA * 512 + fs.total * 512])
OUT.write_bytes(out)
print(f"wrote {OUT} ({len(out):,} bytes = {len(out)//512} sectors, geometry {CYL}/{HEADS}/{SPT})")
print(f"partition lba={PART_LBA} sectors={fs.total} end_lba={PART_LBA + fs.total - 1}")
print("MBR part0 start CHS", chs(PART_LBA), "end CHS", chs(PART_LBA + fs.total - 1))
