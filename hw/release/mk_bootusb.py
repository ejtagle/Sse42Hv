#!/usr/bin/env python3
"""Build the generic legacy-BIOS USB boot image (MBR + one active FAT32 partition).

This is the committed, reproducible builder for the image the release workflow
publishes.  It is a deliberately narrow descendant of hw/duet/scripts/mkduet.py:
the same MBR (DuetPkg Mbr.com), the same patched FAT32 VBR (bs32-vbr-fix.com,
the RootEntCnt/FAT32 fix documented in hw/duet/README.md), the same 4 KiB
clusters and the same preallocated 16 KiB \\EFIVAR.BIN NV store - but with no
OS payload at all:

    \\EFILDR20              the patched DUET firmware (Efildr20)
    \\EFIVAR.BIN            DUET's NV variable store, preallocated and contiguous
    \\Sse42HvDxe.efi        the hypervisor
    \\EFI\\BOOT\\BOOTX64.EFI  the Sse42Hv Boot Manager

so the image contains only this project's code plus BSD-licensed DUET and is
freely redistributable.  It is DD-writable (Rufus "DD image" mode).

Sizing.  FAT32 is defined by the cluster count: a volume with fewer than 65525
clusters is a FAT16 volume, and Microsoft's FAT driver classifies it that way.
The cluster size cannot go below 2 KiB either: the driver's runtime NV flush
walks the \\EFIVAR.BIN chain into a fixed 8-entry array (NV_MAX_CHAIN in
hw/duet/patches/0001-duetpkg-fsvariable-runtime-nv-flush.patch), and a 16 KiB
store is exactly 8 clusters of 2 KiB or 4 clusters of 4 KiB.  4 KiB clusters
(the size the board-proven image uses) therefore put the minimum conformant
image at 65525 * 4 KiB ~= 268 MB; this builder emits exactly that minimum.

Usage:
    python3 hw/release/mk_bootusb.py \\
        --driver out/Sse42HvDxe_prod.efi \\
        --bootmenu out/Sse42HvBootMenu.efi \\
        --out out/Sse42Hv_BootUSB.img

    # the USB diagnostic image: one file to flash, boots straight into the
    # frozen UsbDiagDxe screen.  No hypervisor and no boot manager on it.
    python3 hw/release/mk_bootusb.py --diag \\
        --efildr out/usbdiag/Efildr20 \\
        --label USB-DIAG \\
        --out out/Sse42Hv_UsbDiag.img --json out/usbdiag_layout.json

SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
SPDX-License-Identifier: BSD-2-Clause-Patent
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import struct
import sys

BPS = 512
SECTORS_PER_CLUSTER = 8          # 4 KiB clusters: see the module docstring
RESERVED_SECTORS = 32
NUM_FATS = 2
PART_START = 2048                # 1 MiB alignment
DEFAULT_LABEL = "SSE42HV"
FAT32_MIN_CLUSTERS = 65525

NV_STORAGE_SIZE = 0x4000         # DUET's 16 KiB NV store (VariableStorage.h)
NV_STORE_GUID = bytes.fromhex("1636cfdd7532644198b6fe85707ffe7d")
NV_STORE_FORMATTED = 0x5A
NV_STORE_HEALTHY = 0xFE

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
EFILDR_DEFAULT = os.path.join(REPO, "hw", "blobs", "duet", "fv", "Efildr20")
MBR_DEFAULT = os.path.join(REPO, "hw", "blobs", "duet", "bootsector", "Mbr.com")
VBR_DEFAULT = os.path.join(REPO, "hw", "blobs", "duet", "bootsector", "bs32-vbr-fix.com")
BLOB_SUMS = os.path.join(REPO, "hw", "blobs", "SHA256SUMS")

# The bytes mkduet.py patches into the stock bs32.com.  bs32-vbr-fix.com is the
# already-patched blob, so the builder asserts them instead of writing them.
VBR_PATCH_8C = bytes.fromhex("8A8E0D0032EDC1E1098BD9C1EB09") + b"\x90" * 8
VBR_PATCH_B0 = b"\x90\x90"


class BuildError(Exception):
    """A build input is not what this builder requires."""


def sha256_of(path: str) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def read_file(path: str) -> bytes:
    with open(path, "rb") as handle:
        return handle.read()


def verify_blob(path: str, expected_rel: str) -> str:
    """Verify a committed blob against hw/blobs/SHA256SUMS.

    The DUET firmware volume and the DUET boot sectors are committed build
    products (see hw/blobs/README.md and MANIFEST.sha256).  Rebuilding the
    Efildr20 needs the edk2-stable201808 tree, Python 2.7, GenFds and VS2019, so
    the reproducible unit is the pinned blob: this check is what makes
    "the image contains the firmware built from hw/duet/patches" a verifiable
    statement rather than a claim.
    """
    wanted = os.path.normpath(expected_rel).replace("\\", "/")
    sums = {}
    with open(BLOB_SUMS, "r", encoding="utf-8") as handle:
        for line in handle:
            parts = line.split()
            if len(parts) == 2:
                sums[parts[1].replace("\\", "/")] = parts[0].lower()

    actual = sha256_of(path)
    expected = sums.get(wanted)
    if expected is None:
        raise BuildError("%s is not listed in hw/blobs/SHA256SUMS" % wanted)
    if actual != expected:
        raise BuildError(
            "%s sha256 %s does not match the pinned %s" % (wanted, actual, expected)
        )
    return actual


def empty_nv_store() -> bytes:
    """VARIABLE_STORE_HEADER + 0xFF body, byte-identical to what DUET formats."""
    header = NV_STORE_GUID + struct.pack(
        "<IBBHI", NV_STORAGE_SIZE, NV_STORE_FORMATTED, NV_STORE_HEALTHY, 0, 0
    )
    assert len(header) == 28, len(header)
    return header + b"\xff" * (NV_STORAGE_SIZE - len(header))


def calc_geometry(volume_sectors: int, spc: int):
    """FAT size and cluster count for a volume of volume_sectors sectors."""
    fat_sectors = 1
    for _ in range(64):
        data_sectors = volume_sectors - RESERVED_SECTORS - NUM_FATS * fat_sectors
        clusters = data_sectors // spc
        needed = ((clusters + 2) * 4 + BPS - 1) // BPS
        if needed == fat_sectors:
            break
        fat_sectors = needed
    data_start = RESERVED_SECTORS + NUM_FATS * fat_sectors
    clusters = (volume_sectors - data_start) // spc
    return fat_sectors, clusters, data_start


def minimum_volume_sectors(spc: int) -> int:
    """Smallest partition, in sectors, that is a conformant FAT32 volume."""
    volume = RESERVED_SECTORS + NUM_FATS * 1 + FAT32_MIN_CLUSTERS * spc
    for _ in range(64):
        fat_sectors, clusters, _ = calc_geometry(volume, spc)
        if clusters >= FAT32_MIN_CLUSTERS:
            # Try to give back whole clusters while staying conformant.
            excess = clusters - FAT32_MIN_CLUSTERS
            if excess > 0:
                volume -= excess * spc
                fat_sectors, clusters, _ = calc_geometry(volume, spc)
                if clusters < FAT32_MIN_CLUSTERS:
                    volume += excess * spc
            break
        volume += (FAT32_MIN_CLUSTERS - clusters) * spc
    fat_sectors, clusters, _ = calc_geometry(volume, spc)
    if clusters < FAT32_MIN_CLUSTERS:
        raise BuildError("cannot size a FAT32 volume with %d clusters" % clusters)
    return volume


def chs(lba: int, heads: int = 255, sectors: int = 63) -> bytes:
    cylinder = lba // (heads * sectors)
    remainder = lba % (heads * sectors)
    head = remainder // sectors
    sector = remainder % sectors + 1
    return bytes(
        [
            (sector & 0x3F) | ((cylinder >> 2) & 0xC0),
            cylinder & 0xFF,
            head & 0xFF,
        ]
    )


def _split(name: str):
    return name.rsplit(".", 1) if "." in name else (name, "")


def _fits_8_3(name: str) -> bool:
    base, ext = _split(name)
    return 1 <= len(base) <= 8 and len(ext) <= 3


def _lfn_checksum(short11: bytes) -> int:
    total = 0
    for byte in short11:
        total = (((total & 1) << 7) + (total >> 1) + byte) & 0xFF
    return total


def _lfn_entries(name: str, short11: bytes) -> bytes:
    checksum = _lfn_checksum(short11)
    units = [name.encode("utf-16-le")[i:i + 2] for i in range(0, len(name) * 2, 2)]
    if len(units) % 13:
        units.append(b"\x00\x00")
    while len(units) % 13:
        units.append(b"\xff\xff")
    out = []
    count = len(units) // 13
    for index in range(count, 0, -1):
        group = units[(index - 1) * 13:index * 13]
        entry = bytearray(32)
        entry[0] = index | (0x40 if index == count else 0)
        entry[1:11] = b"".join(group[0:5])
        entry[11] = 0x0F
        entry[13] = checksum
        entry[14:26] = b"".join(group[5:11])
        entry[28:32] = b"".join(group[11:13])
        out.append(bytes(entry))
    return b"".join(out)


def short_name(name: str, used: set) -> bytes:
    base, ext = _split(name)
    if _fits_8_3(name):
        candidate = (base.upper().ljust(8) + ext.upper().ljust(3)).encode("ascii")
        if candidate not in used:
            used.add(candidate)
            return candidate
    stem = "".join(ch for ch in base.upper() if ch not in " .")[:6] or "FILE"
    index = 1
    while True:
        candidate = ((stem + "~" + str(index))[:8].ljust(8) + ext.upper()[:3].ljust(3)).encode("ascii")
        if candidate not in used:
            used.add(candidate)
            return candidate
        index += 1


def dirent(name11: bytes, attr: int, cluster: int, size: int) -> bytes:
    return struct.pack(
        "<11sBBBHHHHHHHI",
        name11, attr, 0, 0, 0, 0, 0,
        (cluster >> 16) & 0xFFFF, 0, 0, cluster & 0xFFFF, size,
    )


def entry(name: str, attr: int, cluster: int, size: int, used: set) -> bytes:
    short = short_name(name, used)
    base, ext = _split(name)
    compact = base.upper() + (("." + ext.upper()) if ext else "")
    out = b""
    if name != compact:
        out += _lfn_entries(name, short)
    return out + dirent(short, attr, cluster, size)


class Fat32Image:
    """Bump-allocated FAT32 volume inside a raw MBR image."""

    def __init__(self, path: str, image_sectors: int, volume_sectors: int,
                 part_start: int, spc: int, label: str):
        self.path = path
        self.image_sectors = image_sectors
        self.volume_sectors = volume_sectors
        self.part_start = part_start
        self.spc = spc
        self.label = label.upper()[:11].ljust(11)
        self.fat_sectors, self.clusters, self.data_start = calc_geometry(volume_sectors, spc)
        if self.clusters < FAT32_MIN_CLUSTERS:
            raise BuildError(
                "volume has %d clusters; FAT32 needs >= %d"
                % (self.clusters, FAT32_MIN_CLUSTERS)
            )
        if self.data_start + self.clusters * spc > volume_sectors:
            raise BuildError("cluster geometry overruns the partition")
        self.fat = [0] * (self.clusters + 2)
        self.fat[0] = 0x0FFFFFF8
        self.fat[1] = 0x0FFFFFFF
        self.next_free = 2
        self.used_clusters = 0
        self.files = []
        self.handle = open(path, "wb")
        self.handle.truncate(image_sectors * BPS)

    def close(self):
        self.handle.close()

    def alloc(self, count: int) -> int:
        if self.next_free + count > self.clusters + 2:
            raise BuildError("out of clusters")
        first = self.next_free
        for index in range(count):
            cluster = self.next_free
            self.next_free += 1
            self.fat[cluster] = (cluster + 1) if index < count - 1 else 0x0FFFFFFF
        self.used_clusters += count
        return first

    def cluster_offset(self, cluster: int) -> int:
        return (self.part_start + self.data_start + (cluster - 2) * self.spc) * BPS

    def write_clusters(self, data: bytes, cluster: int):
        position = 0
        current = cluster
        while position < len(data):
            chunk = data[position:position + self.spc * BPS]
            self.handle.seek(self.cluster_offset(current))
            self.handle.write(chunk)
            position += len(chunk)
            current = self.fat[current] if current < len(self.fat) else 0x0FFFFFFF
            if current >= 0x0FFFFFF8:
                break

    def add_file(self, name: str, data: bytes, note: str = "") -> dict:
        count = max(1, (len(data) + self.spc * BPS - 1) // (self.spc * BPS))
        first = self.alloc(count)
        self.write_clusters(data, first)
        record = {
            "name": name,
            "first_cluster": first,
            "clusters": count,
            "size": len(data),
            "lba": self.part_start + self.data_start + (first - 2) * self.spc,
            "contiguous": True,
            "sha256": hashlib.sha256(data).hexdigest(),
            "note": note,
        }
        self.files.append(record)
        return record

    def add_directory(self, name: str) -> dict:
        first = self.alloc(1)
        record = {
            "name": name,
            "first_cluster": first,
            "clusters": 1,
            "size": 0,
            "lba": self.part_start + self.data_start + (first - 2) * self.spc,
            "contiguous": True,
            "note": "directory",
        }
        self.files.append(record)
        return record

    def boot_sector(self) -> bytes:
        sector = bytearray(BPS)
        sector[0:3] = b"\xEB\x58\x90"          # jmp short +0x5A; nop (as bs32.com)
        sector[3:11] = b"INTEL   "
        struct.pack_into("<H", sector, 11, BPS)
        sector[13] = self.spc
        struct.pack_into("<H", sector, 14, RESERVED_SECTORS)
        sector[16] = NUM_FATS
        struct.pack_into("<H", sector, 17, 0)
        struct.pack_into("<H", sector, 19, 0)
        sector[21] = 0xF8
        struct.pack_into("<H", sector, 22, 0)
        struct.pack_into("<H", sector, 24, 63)
        struct.pack_into("<H", sector, 26, 255)
        # BPB_HiddSec is the partition's REAL start LBA.  A boot sector that
        # reports anything else makes the FAT driver resolve every cluster to
        # the wrong absolute sector.
        struct.pack_into("<I", sector, 28, self.part_start)
        struct.pack_into("<I", sector, 32, self.volume_sectors)
        struct.pack_into("<I", sector, 36, self.fat_sectors)
        struct.pack_into("<H", sector, 40, 0)
        struct.pack_into("<H", sector, 42, 0)
        struct.pack_into("<I", sector, 44, 2)
        struct.pack_into("<H", sector, 48, 1)
        struct.pack_into("<H", sector, 50, 6)
        sector[64] = 0x80
        sector[66] = 0x29
        struct.pack_into("<I", sector, 67, 0x53534534)
        sector[71:82] = self.label.encode("ascii")
        sector[82:90] = b"FAT32   "
        sector[510:512] = b"\x55\xAA"
        return bytes(sector)

    def write_metadata(self, boot_sector: bytes, fsinfo_free_clusters: int):
        base = self.part_start * BPS
        self.handle.seek(base)
        self.handle.write(boot_sector)
        self.handle.seek(base + 6 * BPS)
        self.handle.write(boot_sector)

        fsinfo = bytearray(BPS)
        struct.pack_into("<I", fsinfo, 0, 0x41615252)
        struct.pack_into("<I", fsinfo, 484, 0x61417272)
        struct.pack_into("<I", fsinfo, 488, fsinfo_free_clusters)
        struct.pack_into("<I", fsinfo, 492, self.next_free)
        struct.pack_into("<I", fsinfo, 508, 0xAA550000)
        self.handle.seek(base + 1 * BPS)
        self.handle.write(fsinfo)
        self.handle.seek(base + 7 * BPS)
        self.handle.write(fsinfo)

    def write_fats(self):
        fat = bytearray((self.clusters + 2) * 4)
        for index, value in enumerate(self.fat):
            if value:
                struct.pack_into("<I", fat, index * 4, value & 0x0FFFFFFF)
        base = self.part_start * BPS + RESERVED_SECTORS * BPS
        for number in range(NUM_FATS):
            self.handle.seek(base + number * self.fat_sectors * BPS)
            self.handle.write(fat)


def build(args) -> dict:
    diag = bool(getattr(args, "diag", False))
    efildr_path = args.efildr
    if not os.path.isabs(efildr_path):
        efildr_path = os.path.abspath(efildr_path)
    if not os.path.isfile(efildr_path):
        raise BuildError("Efildr20 not found: %s" % efildr_path)
    if not diag:
        if not args.driver or not args.bootmenu:
            raise BuildError("--driver and --bootmenu are required unless --diag is given")
        for label, path in (("driver", args.driver), ("bootmenu", args.bootmenu)):
            if not os.path.isfile(path):
                raise BuildError("%s not found: %s" % (label, path))

    efildr = read_file(efildr_path)
    if not args.no_blob_check:
        if os.path.normcase(os.path.abspath(efildr_path)) == os.path.normcase(EFILDR_DEFAULT):
            verify_blob(efildr_path, "hw/blobs/duet/fv/Efildr20")
        else:
            print("note: %s is not the pinned blob; its sha256 is recorded in the manifest" % efildr_path)

    spc = args.cluster_sectors
    if spc < 1 or spc & (spc - 1):
        raise BuildError("--cluster-sectors must be a power of two")
    if spc * BPS < 2048:
        raise BuildError(
            "clusters below 2 KiB break the driver's NV-flush chain limit "
            "(NV_MAX_CHAIN = 8 for a 16 KiB store)"
        )

    if args.volume_sectors:
        volume_sectors = args.volume_sectors
    else:
        volume_sectors = minimum_volume_sectors(spc)

    part_start = args.part_start
    image_sectors = part_start + volume_sectors

    print(
        "geometry: %d sectors/cluster (%d B), partition LBA %d, %d sectors, "
        "image %d bytes (%.1f MiB)"
        % (spc, spc * BPS, part_start, volume_sectors, image_sectors * BPS,
           image_sectors * BPS / (1024.0 * 1024.0))
    )

    image = Fat32Image(
        args.out,
        image_sectors,
        volume_sectors,
        part_start,
        spc,
        args.label,
    )

    root = image.alloc(1)
    assert root == 2, root

    # Order matters for reviews, not for correctness: the NV store is
    # preallocated first so its chain is contiguous and fixed for the life of
    # the volume (the driver's runtime flush writes those LBAs directly).
    nv_record = image.add_file("EFIVAR.BIN", empty_nv_store(), "DUET NV variable store")
    efildr_record = image.add_file("EFILDR20", efildr, "patched DUET firmware volume")
    driver_record = None
    menu_record = None
    if not diag:
        driver_record = image.add_file("Sse42HvDxe.efi", read_file(args.driver), "hypervisor")
        menu_record = image.add_file("EFI/BOOT/BOOTX64.EFI", read_file(args.bootmenu), "boot manager")

    extras = []
    if diag and args.extra:
        raise BuildError("--diag images carry only EFILDR20 and EFIVAR.BIN; --extra is not allowed")
    for spec in args.extra:
        if "=" not in spec:
            raise BuildError("--extra needs DEST=SRC, got %r" % spec)
        dest, source = spec.split("=", 1)
        extras.append(image.add_file(dest.replace("\\", "/").lstrip("/"), read_file(source), "extra"))

    for record in image.files:
        if record["name"] == "EFIVAR.BIN":
            if record["clusters"] > 8:
                raise BuildError(
                    "EFIVAR.BIN needs %d clusters; the driver's chain limit is 8"
                    % record["clusters"]
                )

    used = set()
    root_entries = [dirent(image.label.encode("ascii"), 0x08, 0, 0)]
    root_entries.append(entry("EFILDR20", 0x20, efildr_record["first_cluster"], efildr_record["size"], used))
    root_entries.append(entry("EFIVAR.BIN", 0x20, nv_record["first_cluster"], nv_record["size"], used))
    if not diag:
        efi_dir = image.add_directory("EFI")
        boot_dir = image.add_directory("EFI/BOOT")
        root_entries.append(entry("Sse42HvDxe.efi", 0x20, driver_record["first_cluster"], driver_record["size"], used))
        root_entries.append(entry("EFI", 0x10, efi_dir["first_cluster"], 0, used))
        for record in extras:
            if "/" in record["name"]:
                continue
            root_entries.append(entry(record["name"], 0x20, record["first_cluster"], record["size"], used))
    image.write_clusters(b"".join(root_entries), root)

    if not diag:
        used = set()
        image.write_clusters(
            b"".join(
                [
                    dirent(b".          ", 0x10, efi_dir["first_cluster"], 0),
                    dirent(b"..         ", 0x10, 0, 0),
                    entry("BOOT", 0x10, boot_dir["first_cluster"], 0, used),
                ]
            ),
            efi_dir["first_cluster"],
        )

        used = set()
        image.write_clusters(
            b"".join(
                [
                    dirent(b".          ", 0x10, boot_dir["first_cluster"], 0),
                    dirent(b"..         ", 0x10, efi_dir["first_cluster"], 0),
                    entry("BOOTX64.EFI", 0x20, menu_record["first_cluster"], menu_record["size"], used),
                ]
            ),
            boot_dir["first_cluster"],
        )

    boot_sector = image.boot_sector()
    free_clusters = image.clusters - image.used_clusters
    image.write_metadata(boot_sector, free_clusters)
    image.write_fats()

    # MBR: DuetPkg's Mbr.com with the documented partition entry at 0x1BE.
    mbr = bytearray(read_file(args.mbr))
    if len(mbr) != BPS:
        raise BuildError("MBR template is not 512 bytes")
    # Re-assert the DUET signature block Mbr.com carries at 0x1B6 (mkduet.py
    # does the same; the bytes are already 0x80,0x00,'DUET' in the blob).
    mbr[0x1B6] = 0x80
    mbr[0x1B7] = 0x00
    offset = 0x1BE
    mbr[offset] = 0x80                                    # active
    mbr[offset + 1:offset + 4] = chs(part_start)
    mbr[offset + 4] = 0x0C                                # FAT32 LBA
    mbr[offset + 5:offset + 8] = chs(part_start + volume_sectors - 1)
    struct.pack_into("<I", mbr, offset + 8, part_start)
    struct.pack_into("<I", mbr, offset + 12, volume_sectors)
    mbr[510:512] = b"\x55\xAA"
    image.handle.seek(0)
    image.handle.write(mbr)

    # VBR: the already-patched bs32 blob with this volume's BPB grafted in.
    vbr = bytearray(read_file(args.vbr))
    if len(vbr) != BPS:
        raise BuildError("VBR template is not 512 bytes")
    if bytes(vbr[0x8C:0xA2]) != VBR_PATCH_8C or bytes(vbr[0xB0:0xB2]) != VBR_PATCH_B0:
        raise BuildError("VBR template is not the patched bs32-vbr-fix.com")
    vbr[3:90] = boot_sector[3:90]
    struct.pack_into("<I", vbr, 0x1FA, 0)
    vbr[510:512] = b"\x55\xAA"
    image.handle.seek(part_start * BPS)
    image.handle.write(vbr)

    image.handle.flush()
    image.handle.close()

    layout = {
        "image": os.path.abspath(args.out),
        "image_bytes": image_sectors * BPS,
        "image_sha256": None,
        "bytes_per_sector": BPS,
        "sectors_per_cluster": spc,
        "cluster_bytes": spc * BPS,
        "reserved_sectors": RESERVED_SECTORS,
        "num_fats": NUM_FATS,
        "fat_sectors": image.fat_sectors,
        "clusters": image.clusters,
        "used_clusters": image.used_clusters,
        "data_start_lba": part_start + image.data_start,
        "part_start_lba": part_start,
        "part_sectors": volume_sectors,
        "label": image.label,
        "files": image.files,
        "extras": [record["name"] for record in extras],
        "mode": "diag" if diag else "bootusb",
        "inputs": {
            "efildr": os.path.abspath(efildr_path),
            "efildr_sha256": hashlib.sha256(efildr).hexdigest(),
        },
    }

    if not diag:
        layout["inputs"].update(
            {
                "driver": os.path.abspath(args.driver),
                "driver_sha256": hashlib.sha256(read_file(args.driver)).hexdigest(),
                "bootmenu": os.path.abspath(args.bootmenu),
                "bootmenu_sha256": hashlib.sha256(read_file(args.bootmenu)).hexdigest(),
            }
        )

    layout["image_sha256"] = sha256_of(args.out)
    return layout


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--out", required=True, help="raw .img to write")
    parser.add_argument("--diag", action="store_true",
                        help="build the USB diagnostic image: EFILDR20 (the diagnostic DUET "
                             "volume) + EFIVAR.BIN only, no hypervisor and no boot manager")
    parser.add_argument("--driver", default=None, help="Sse42HvDxe.efi (prod profile)")
    parser.add_argument("--bootmenu", default=None, help="Sse42HvBootMenu.efi")
    parser.add_argument("--efildr", default=EFILDR_DEFAULT, help="patched DUET Efildr20")
    parser.add_argument("--mbr", default=MBR_DEFAULT, help="DuetPkg Mbr.com")
    parser.add_argument("--vbr", default=VBR_DEFAULT, help="patched bs32 VBR")
    parser.add_argument("--label", default=DEFAULT_LABEL, help="FAT volume label (<= 11 chars)")
    parser.add_argument("--cluster-sectors", type=int, default=SECTORS_PER_CLUSTER,
                        help="sectors per cluster (default 8 = 4 KiB)")
    parser.add_argument("--part-start", type=int, default=PART_START,
                        help="first sector of the partition (default 2048)")
    parser.add_argument("--volume-sectors", type=int, default=0,
                        help="partition size override (default: the FAT32 minimum)")
    parser.add_argument("--extra", action="append", default=[],
                        metavar="DEST=SRC",
                        help="add a file (probe images only; the release image has none)")
    parser.add_argument("--no-blob-check", action="store_true",
                        help="do not verify Efildr20 against hw/blobs/SHA256SUMS")
    parser.add_argument("--json", default="", help="write the layout manifest here")
    args = parser.parse_args(argv)

    try:
        layout = build(args)
    except BuildError as error:
        print("mk_bootusb: ERROR: %s" % error, file=sys.stderr)
        return 1

    print("wrote %s" % layout["image"])
    print("  bytes    %d (%.1f MiB)" % (layout["image_bytes"], layout["image_bytes"] / (1024.0 * 1024.0)))
    print("  sha256   %s" % layout["image_sha256"])
    print("  volume   label=%s clusters=%d used=%d (%d B/cluster)"
          % (layout["label"].strip(), layout["clusters"], layout["used_clusters"], layout["cluster_bytes"]))
    for record in layout["files"]:
        print("  file     %-22s cluster=%-6d size=%-8d lba=%d"
              % (record["name"], record["first_cluster"], record["size"], record["lba"]))

    if args.json:
        with open(args.json, "w", encoding="utf-8") as handle:
            json.dump(layout, handle, indent=2)
            handle.write("\n")
        print("manifest %s" % args.json)

    return 0


if __name__ == "__main__":
    sys.exit(main())
