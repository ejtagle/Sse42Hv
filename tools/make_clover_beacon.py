"""Assemble a Clover BIOS-boot disk: boot0 in the MBR, boot1f32 in the VBR,
boot7 at the volume root, the EFI/CLOVER tree, and Sse42HvDxe in drivers/UEFI."""
import pathlib
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).parent))
from mkfat32 import Fat32   # noqa: E402

ROOT = pathlib.Path(r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace")
CLOVER = ROOT / "clover_src" / "CloverV2-5176" / "CloverV2"
OUT = ROOT / "bochstest" / "clover.img"
DRIVER = ROOT / "out" / "Sse42HvDxe_RELEASE.efi"
APP = ROOT / "edkenv" / "edk2" / "Build" / "Sse42HvTest" / "DEBUG_CLANGPDB" / "X64" / "Sse42TestApp.efi"
SIZE_MB = 320
TOTAL_SECTORS = 640 * 16 * 63     # 320 MB, exact CHS
PART_LBA = 2048

BEACON = ROOT / "edkenv" / "edk2" / "Build" / "Sse42Hv" / "RELEASE_CLANGPDB" / "X64" / "DriverBeacon.efi"
files = {}
# Clover's EFI tree
efi_root = CLOVER / "EFI"
for p in efi_root.rglob("*"):
    if p.is_file():
        rel = p.relative_to(efi_root).as_posix()
        files[f"EFI/{rel}"] = p.read_bytes()

# Clover wants config.plist; the release ships config-sample.plist
if "EFI/CLOVER/config.plist" not in files and "EFI/CLOVER/config-sample.plist" not in files:
    sample = efi_root / "CLOVER" / "config-sample.plist"
    if sample.exists():
        files["EFI/CLOVER/config.plist"] = sample.read_bytes()

# stage 2 loader
files["boot"] = (CLOVER / "Bootloaders" / "x64" / "boot6").read_bytes()

# our hypervisor driver
files["EFI/CLOVER/drivers/UEFI/Sse42HvDxe.efi"] = DRIVER.read_bytes()
files["EFI/CLOVER/drivers/BIOS/Sse42HvDxe.efi"] = DRIVER.read_bytes()
files["EFI/CLOVER/misc/.keep"] = b""

if BEACON.exists():
    files["EFI/CLOVER/drivers/UEFI/DriverBeacon.efi"] = BEACON.read_bytes()
    files["EFI/CLOVER/drivers/BIOS/DriverBeacon.efi"] = BEACON.read_bytes()

# optional test application (also reachable as a Clover tool entry)
if APP.exists():
    files["EFI/CLOVER/tools/Sse42TestApp.efi"] = APP.read_bytes()
    files["EFI/BOOT/BOOTX64.EFI"] = APP.read_bytes()

# Clover generations disagree on the driver folder name:
#   master source : \EFI\CLOVER\drivers64 (CloverEFI) / drivers64UEFI (real UEFI)
#   r5176 release : \EFI\CLOVER\drivers\BIOS / drivers\UEFI
# Populate every candidate so the test does not depend on which one is right.
for _dir in ("drivers64", "drivers64UEFI", "drivers/BIOS", "drivers/UEFI"):
    files[f"EFI/CLOVER/{_dir}/Sse42HvDxe.efi"] = DRIVER.read_bytes()
if 'BEACON' in globals() and BEACON.exists():
    for _dir in ("drivers64", "drivers64UEFI", "drivers/BIOS", "drivers/UEFI"):
        files[f"EFI/CLOVER/{_dir}/DriverBeacon.efi"] = BEACON.read_bytes()
BA = ROOT / "edkenv" / "edk2" / "Build" / "Sse42Hv" / "RELEASE_CLANGPDB" / "X64" / "BeaconApp.efi"
if BA.exists():
    files["EFI/CLOVER/CLOVERX64.efi"] = BA.read_bytes()
    print("CLOVERX64.efi replaced by BeaconApp")
print(f"tree: {len(files)} files, {sum(len(v) for v in files.values()):,} bytes")
fs = Fat32(SIZE_MB, base=PART_LBA * 512, spc=8, total_sectors=TOTAL_SECTORS)
fs.make_tree(files)
fs.flush_fat()

base = PART_LBA * 512
fs.boot_sector(base)

# boot1f32 into the VBR, keeping our BPB
b1 = bytearray((CLOVER / "BootSectors" / "boot1f32").read_bytes()[:512])
while len(b1) < 512:
    b1.append(0)
ours = bytes(fs.img[base:base + 512])
b1[3:90] = ours[3:90]
b1[510:512] = b"\x55\xAA"
fs.img[base:base + 512] = bytes(b1)

# boot0af into the MBR (440 bytes only)
mbr = bytearray(512)
b0 = (CLOVER / "BootSectors" / "boot0af").read_bytes()[:446]
mbr[0:len(b0)] = b0
e = 446
mbr[e] = 0x80
mbr[e + 1:e + 4] = bytes([0xFE, 0xFF, 0xFF])
mbr[e + 4] = 0x0C                      # FAT32 LBA
mbr[e + 5:e + 8] = bytes([0xFE, 0xFF, 0xFF])
struct.pack_into("<I", mbr, e + 8, PART_LBA)
struct.pack_into("<I", mbr, e + 12, fs.total)
mbr[510:512] = b"\x55\xAA"
fs.img[0:512] = mbr
struct.pack_into("<I", fs.img, base + 28, PART_LBA)

out = bytes(fs.img[:512]) + bytes(fs.img[512:base]) + bytes(fs.img[base:base + fs.total * 512])
OUT.write_bytes(out)
print(f"wrote {OUT} ({len(out):,} bytes)")
