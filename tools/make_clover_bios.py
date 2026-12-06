"""Assemble a Clover EFI (legacy BIOS) test disk with the current harness.

Chain: SeaBIOS -> boot0af (MBR) -> boot1f32 (VBR) -> \\BOOT (boot7)
       -> CloverEFI -> EFI/CLOVER/drivers/UEFI/SelfTest.efi (our harness)
       -> container at 0x20000000 (Bochs BX_LOADFILE) -> Sse42HvDxe + Linux.

Geometry is exact: 640 cylinders * 16 heads * 63 sectors = 645,120 sectors
(330,301,440 bytes).  The FAT32 volume starts at LBA 2048 and is exactly
643,072 sectors, so MBR + partition fill the disk to the last sector, and every
CHS field (MBR partition entry, FAT32 BPB) agrees with that geometry.
"""
import pathlib
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).parent))
from mkfat32 import Fat32  # noqa: E402

ROOT = pathlib.Path(r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace")
CLOVER = ROOT / "clover_src" / "CloverV2-5176" / "CloverV2"
OUT = ROOT / "bochstest" / "clover_bios.img"
HARNESS = ROOT / "edkenv" / "edk2" / "Build" / "OvmfX64" / "DEBUG_CLANGPDB" / "X64" / "SelfTest.efi"
APP = ROOT / "edkenv" / "edk2" / "Build" / "Sse42HvTest" / "DEBUG_CLANGPDB" / "X64" / "Sse42TestApp.efi"

CYL, HEADS, SPT = 640, 16, 63
TOTAL_SECTORS = CYL * HEADS * SPT
PART_LBA = 2048
VOLUME_SECTORS = TOTAL_SECTORS - PART_LBA


def chs_bytes(lba):
    s = lba % SPT + 1
    h = (lba // SPT) % HEADS
    c = lba // (SPT * HEADS)
    if c > 1023:
        return bytes([0xFE, 0xFF, 0xFF])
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

files["BOOT"] = (CLOVER / "Bootloaders" / "x64" / "boot7").read_bytes()

assert HARNESS.exists(), HARNESS
hv = HARNESS.read_bytes()
for d in ("drivers/BIOS",):
    files[f"EFI/CLOVER/{d}/SelfTest.efi"] = hv
if APP.exists():
    files["EFI/CLOVER/tools/Sse42TestApp.efi"] = APP.read_bytes()

print(f"tree: {len(files)} files, {sum(len(v) for v in files.values()):,} bytes")

# FAT32 volume, standalone (its own sector 0 = the VBR), then prepend the MBR area
fs = Fat32(0, base=0, spc=8, total_sectors=VOLUME_SECTORS)
fs.make_tree(files)
fs.flush_fat()
fs.boot_sector(0)
struct.pack_into("<I", fs.img, 28, PART_LBA)          # hidden sectors = partition offset
vol = bytes(fs.img)
assert len(vol) == VOLUME_SECTORS * 512, (len(vol), VOLUME_SECTORS * 512)

# VBR: boot1f32 boot code, our BPB, 55AA
vbr = bytearray((CLOVER / "BootSectors" / "boot1f32").read_bytes()[:512])
vbr[3:90] = vol[3:90]
vbr[510:512] = b"\x55\xAA"

img = bytearray(TOTAL_SECTORS * 512)
img[PART_LBA * 512:] = vol
img[PART_LBA * 512:PART_LBA * 512 + 512] = vbr

# MBR: boot0af code + one active FAT32-LBA partition with real CHS values
mbr = bytearray(512)
b0 = (CLOVER / "BootSectors" / "boot0af").read_bytes()[:446]
mbr[0:len(b0)] = b0
e = 446
mbr[e] = 0x80
mbr[e + 1:e + 4] = chs_bytes(PART_LBA)
mbr[e + 4] = 0x0C
mbr[e + 5:e + 8] = chs_bytes(TOTAL_SECTORS - 1)
struct.pack_into("<I", mbr, e + 8, PART_LBA)
struct.pack_into("<I", mbr, e + 12, VOLUME_SECTORS)
mbr[510:512] = b"\x55\xAA"
img[0:512] = mbr

OUT.write_bytes(bytes(img))
print(f"wrote {OUT} ({len(img):,} bytes = {len(img)//512} sectors, {CYL}/{HEADS}/{SPT})")
print(f"partition: lba={PART_LBA} count={VOLUME_SECTORS} end={TOTAL_SECTORS-1}")
print("MBR CHS start", list(chs_bytes(PART_LBA)), "end", list(chs_bytes(TOTAL_SECTORS - 1)))
bpb = struct.unpack_from("<HH", vol, 24)
print("BPB spt/heads:", bpb, " TotSec32:", struct.unpack_from("<I", vol, 32)[0],
      " hidden:", struct.unpack_from("<I", vol, 28)[0])
