#!/usr/bin/env python3
"""Build a GPT disk with an ESP that boots this project's chain without a stick.

This is the Phase-0 proving tool and the reference for what the firmware
installer (hw/install/Sse42HvInstall.c) does in the field.  It produces a raw
disk image that contains, and only contains:

    LBA 0                 protective MBR: stage 1 (hw/install/gptstage1.asm,
                          bytes 0..445) + ONE 0xEE entry + 0x55AA
    LBA 1                 GPT header (CRC32 over itself and over the entries)
    LBA 2..33             the 128-entry GPT partition array
    LBA 2048              the ESP: FAT32 (or FAT16), boot sector = DUET's bs32
                          with THIS volume's BPB and hidden-sector count grafted
                          in, and the boot files in its root directory
    last 33 sectors       the backup partition array and header

The boot chain it sets up is the shipped one:

    BIOS -> stage 1 -> ESP VBR (bs32) -> \\EFILDR20 -> DUET ->
    \\EFI\\BOOT\\BOOTX64.EFI (Sse42Hv Boot Manager) -> \\Sse42HvDxe.efi -> ...

Two facts about DUET's boot sector drive the file layout and are worth stating
here because they fail silently:

  * bs32 reads ONE CLUSTER of the root directory (patched from upstream, see
    hw/duet/README.md) and scans it for the 8.3 entries "EFILDR20" and
    "EFIVAR  BIN".  Both must therefore be in the first cluster of the root
    directory.  `EFIVAR.BIN` is additionally required to EXIST: bs32 only loads
    the loader after it has seen the NV store entry, so a volume with EFILDR20
    and no EFIVAR.BIN halts at "BErr!".
  * bs32 adds BPB_HiddSec (and the dword at 0x1FA, which this builder zeroes)
    to every LBA it computes, so the grafted BPB must describe the ESP's real
    position on the disk.

FAT16 is a separate story and the reason the installer refuses it: the only
FAT16 VBR in the DUET tree (DuetPkg/BootSector/bs16.asm) looks for a file
called EFILDR16, uses CHS reads only, and this project ships neither an
EFILDR16 image nor a FAT16-flavoured Efildr.  `--fat16` exists so that claim
can be MEASURED (see hw/install/README.md, "FAT16: measured, refused") rather
than asserted.

Usage:
    python hw/install/mkgptdisk.py --out out/gpt/esp32.img \
        --driver out/release-efi/Sse42HvDxe_prod.efi \
        --bootmenu out/bootusb/Sse42HvBootMenu.efi \
        --json out/gpt/esp32.json

    python hw/install/mkgptdisk.py --out out/gpt/esp16.img --fat16 ...
    python hw/install/mkgptdisk.py --verify out/gpt/esp32.img

SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
SPDX-License-Identifier: BSD-2-Clause-Patent
"""

from __future__ import annotations

import argparse
import binascii
import hashlib
import json
import os
import struct
import sys
import uuid

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "hw", "release"))

import mk_bootusb  # noqa: E402  (the FAT32 writer the release image uses)

BPS = 512
PART_START = 2048                       # 1 MiB alignment, as mk_bootusb.py
ESP_LAST_USABLE_RESERVE = 33            # backup entries (32) + backup header
INSTALL_CODE_AREA = 446                 # the protective MBR's code area

EFILDR_DEFAULT = os.path.join(REPO, "hw", "blobs", "duet", "fv", "Efildr20")
BS32_DEFAULT = os.path.join(REPO, "hw", "blobs", "duet", "bootsector", "bs32-vbr-fix.com")
BS16_DEFAULT = os.path.join(REPO, "hw", "blobs", "duet", "bootsector", "bs16.com")
STAGE1_HEADER = os.path.join(HERE, "Sse42HvGptStage1.h")

ESP_TYPE_GUID = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B")
# A dedicated SSE42HV partition type is NOT used by this release (stage 1
# searches the ESP type only).  The GUID is recorded so a future release cannot
# silently pick a different one.
SSE42HV_TYPE_GUID = uuid.UUID("5E42A0F1-3C7B-4D2A-9F60-8A1B7C4E9D31")

FAT16_MIN_CLUSTERS = 4085
FAT16_MAX_CLUSTERS = 65524
FAT32_MIN_CLUSTERS = 65525
MAX_ROOT_ENTRIES_FAT16 = 512
NV_STORAGE_SIZE = mk_bootusb.NV_STORAGE_SIZE


class DiskError(Exception):
    """The requested image cannot be built as specified."""


def sha256_of(path: str) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def read_file(path: str) -> bytes:
    with open(path, "rb") as handle:
        return handle.read()


def stage1_bytes() -> bytes:
    """The stage-1 code area, from the generated header (single source)."""
    text = read_file(STAGE1_HEADER).decode("utf-8")
    match = __import__("re").search(r"mSse42HvStage1\[[^\]]*\]\s*=\s*\{(.*?)\};", text, __import__("re").S)
    if not match:
        raise DiskError("%s has no mSse42HvStage1[] array" % STAGE1_HEADER)
    values = __import__("re").findall(r"0x([0-9A-Fa-f]{2})", match.group(1))
    image = bytes(int(value, 16) for value in values)
    if len(image) != 446:
        raise DiskError(
            "stage 1 is %d bytes; the protective MBR code area is 446 "
            "(run hw/install/mk_gptstage1.py)" % len(image)
        )
    return image


# ---------------------------------------------------------------------------
# FAT16 writer.
#
# A deliberately small sibling of mk_bootusb.Fat32Image: same interface for the
# file layout code below, but FAT16 defaults (16-bit FAT entries, a fixed root
# directory region, TotSec32 when the volume exceeds 65535 sectors).  It exists
# only so `--fat16` can be built and measured; the installer refuses FAT16
# volumes, and the reason is in the module docstring.
# ---------------------------------------------------------------------------
class Fat16Image:
    def __init__(self, path, image_sectors, volume_sectors, part_start, spc, label,
                 root_entries=MAX_ROOT_ENTRIES_FAT16, reserved=1, num_fats=2):
        self.path = path
        self.image_sectors = image_sectors
        self.volume_sectors = volume_sectors
        self.part_start = part_start
        self.spc = spc
        self.label = (label.upper()[:11]).ljust(11)
        self.root_entries = root_entries
        self.reserved = reserved
        self.num_fats = num_fats

        root_sectors = (root_entries * 32 + BPS - 1) // BPS
        fat_sectors = 1
        for _ in range(64):
            data_sectors = volume_sectors - reserved - num_fats * fat_sectors - root_sectors
            clusters = data_sectors // spc
            needed = ((clusters + 2) * 2 + BPS - 1) // BPS
            if needed == fat_sectors:
                break
            fat_sectors = needed
        self.fat_sectors = fat_sectors
        self.root_sectors = root_sectors
        self.root_lba = reserved + num_fats * fat_sectors
        self.data_lba = self.root_lba + root_sectors
        self.clusters = (volume_sectors - self.data_lba) // spc
        if not (FAT16_MIN_CLUSTERS <= self.clusters <= FAT16_MAX_CLUSTERS):
            raise DiskError(
                "FAT16 volume has %d clusters; FAT16 needs %d..%d"
                % (self.clusters, FAT16_MIN_CLUSTERS, FAT16_MAX_CLUSTERS)
            )

        self.fat = [0] * (self.clusters + 2)
        self.fat[0] = 0xFFF8
        self.fat[1] = 0xFFFF
        self.next_free = 2
        self.used_clusters = 0
        self.files = []
        self.handle = open(path, "wb")
        self.handle.truncate(image_sectors * BPS)

    def close(self):
        self.handle.close()

    def alloc(self, count):
        if self.next_free + count > self.clusters + 2:
            raise DiskError("out of clusters")
        first = self.next_free
        for index in range(count):
            cluster = self.next_free
            self.next_free += 1
            self.fat[cluster] = (cluster + 1) if index < count - 1 else 0xFFFF
        self.used_clusters += count
        return first

    def cluster_offset(self, cluster):
        return (self.part_start + self.data_lba + (cluster - 2) * self.spc) * BPS

    def write_clusters(self, data, cluster):
        position = 0
        current = cluster
        while position < len(data):
            chunk = data[position:position + self.spc * BPS]
            self.handle.seek(self.cluster_offset(current))
            self.handle.write(chunk)
            position += len(chunk)
            current = self.fat[current]
            if current >= 0xFFF8:
                break

    def add_file(self, name, data, note=""):
        count = max(1, (len(data) + self.spc * BPS - 1) // (self.spc * BPS))
        first = self.alloc(count)
        self.write_clusters(data, first)
        record = {
            "name": name,
            "first_cluster": first,
            "clusters": count,
            "size": len(data),
            "lba": self.part_start + self.data_lba + (first - 2) * self.spc,
            "contiguous": True,
            "sha256": hashlib.sha256(data).hexdigest(),
            "note": note,
        }
        self.files.append(record)
        return record

    def add_directory(self, name):
        first = self.alloc(1)
        record = {
            "name": name,
            "first_cluster": first,
            "clusters": 1,
            "size": 0,
            "lba": self.part_start + self.data_lba + (first - 2) * self.spc,
            "contiguous": True,
            "note": "directory",
        }
        self.files.append(record)
        return record

    def boot_sector(self):
        sector = bytearray(BPS)
        sector[0:3] = b"\xEB\x3C\x90"          # jmp short +0x3E (as bs16.com)
        sector[3:11] = b"INTEL   "
        struct.pack_into("<H", sector, 11, BPS)
        sector[13] = self.spc
        struct.pack_into("<H", sector, 14, self.reserved)
        sector[16] = self.num_fats
        struct.pack_into("<H", sector, 17, self.root_entries)
        if self.volume_sectors < 0x10000:
            struct.pack_into("<H", sector, 19, self.volume_sectors)
            struct.pack_into("<I", sector, 32, 0)
        else:
            struct.pack_into("<H", sector, 19, 0)
            struct.pack_into("<I", sector, 32, self.volume_sectors)
        sector[21] = 0xF8
        struct.pack_into("<H", sector, 22, self.fat_sectors)
        struct.pack_into("<H", sector, 24, 63)
        struct.pack_into("<H", sector, 26, 255)
        struct.pack_into("<I", sector, 28, self.part_start)   # BPB_HiddSec
        sector[36] = 0x80
        sector[38] = 0x29
        struct.pack_into("<I", sector, 39, 0x53534534)
        sector[43:54] = self.label.encode("ascii")
        sector[54:62] = b"FAT16   "
        sector[510:512] = b"\x55\xAA"
        return bytes(sector)

    def write_metadata(self, boot_sector, _free_clusters):
        base = self.part_start * BPS
        self.handle.seek(base)
        self.handle.write(boot_sector)

    def write_fats(self):
        fat = bytearray((self.clusters + 2) * 2)
        for index, value in enumerate(self.fat):
            if value:
                struct.pack_into("<H", fat, index * 2, value & 0xFFFF)
        base = self.part_start * BPS + self.reserved * BPS
        for number in range(self.num_fats):
            self.handle.seek(base + number * self.fat_sectors * BPS)
            self.handle.write(fat)


# ---------------------------------------------------------------------------
# GPT.
# ---------------------------------------------------------------------------
def make_gpt_header(my_lba, alternate_lba, first_usable, last_usable,
                    disk_guid, entry_lba, entries_crc):
    header = bytearray(BPS)
    header[0:8] = b"EFI PART"
    struct.pack_into("<I", header, 8, 0x00010000)        # revision 1.0
    struct.pack_into("<I", header, 12, 92)               # header size
    struct.pack_into("<I", header, 16, 0)                # header CRC (patched)
    struct.pack_into("<I", header, 20, 0)                # reserved
    struct.pack_into("<Q", header, 24, my_lba)
    struct.pack_into("<Q", header, 32, alternate_lba)
    struct.pack_into("<Q", header, 40, first_usable)
    struct.pack_into("<Q", header, 48, last_usable)
    header[56:72] = disk_guid.bytes_le
    struct.pack_into("<Q", header, 72, entry_lba)
    struct.pack_into("<I", header, 80, 128)              # entries
    struct.pack_into("<I", header, 84, 128)              # entry size
    struct.pack_into("<I", header, 88, entries_crc)
    struct.pack_into("<I", header, 16, binascii.crc32(bytes(header[:92])) & 0xFFFFFFFF)
    return bytes(header)


def make_entry(type_guid, unique_guid, first_lba, last_lba, name):
    entry = bytearray(128)
    entry[0:16] = type_guid.bytes_le
    entry[16:32] = unique_guid.bytes_le
    struct.pack_into("<Q", entry, 32, first_lba)
    struct.pack_into("<Q", entry, 40, last_lba)
    struct.pack_into("<Q", entry, 48, 0)
    encoded = name.encode("utf-16-le")[:72]
    entry[56:56 + len(encoded)] = encoded
    return bytes(entry)


def protective_mbr(stage1, disk_sectors):
    mbr = bytearray(BPS)
    mbr[0:446] = stage1
    offset = 446
    mbr[offset + 0] = 0x00                                  # not active
    mbr[offset + 1:offset + 4] = b"\x00\x02\x00"            # CHS 0/0/2
    mbr[offset + 4] = 0xEE                                  # GPT protective
    mbr[offset + 5:offset + 8] = b"\xFF\xFF\xFF"            # CHS max
    struct.pack_into("<I", mbr, offset + 8, 1)
    struct.pack_into("<I", mbr, offset + 12, min(disk_sectors - 1, 0xFFFFFFFF))
    mbr[510:512] = b"\x55\xAA"
    return bytes(mbr)


# ---------------------------------------------------------------------------
# Builder.
# ---------------------------------------------------------------------------
def build(args) -> dict:
    for label, path in (("driver", args.driver), ("bootmenu", args.bootmenu)):
        if not os.path.isfile(path):
            raise DiskError("%s not found: %s" % (label, path))

    stage1 = bytes(INSTALL_CODE_AREA) if args.zero_stage1 else stage1_bytes()
    efildr = read_file(args.efildr)
    if not args.no_blob_check and os.path.normcase(os.path.abspath(args.efildr)) == os.path.normcase(EFILDR_DEFAULT):
        mk_bootusb.verify_blob(args.efildr, "hw/blobs/duet/fv/Efildr20")

    spc = args.cluster_sectors
    if spc == 0:
        # Auto: the Windows ESP shape for FAT32 (1 KiB clusters), and the
        # smallest cluster size that keeps a 100 MB volume a FAT16 volume.
        spc = 8 if args.fat16 else 2
    if spc < 1 or spc & (spc - 1):
        raise DiskError("--cluster-sectors must be a power of two (or 0 for auto)")

    disk_sectors = args.disk_mb * 1024 * 1024 // BPS
    part_start = PART_START
    volume_sectors = args.esp_mb * 1024 * 1024 // BPS
    if part_start + volume_sectors + ESP_LAST_USABLE_RESERVE > disk_sectors:
        raise DiskError(
            "--disk-mb %d cannot hold a %d MiB ESP at LBA %d plus the backup GPT"
            % (args.disk_mb, args.esp_mb, part_start)
        )

    part_end = part_start + volume_sectors - 1
    image_sectors = disk_sectors
    fat16 = args.fat16

    if fat16:
        image = Fat16Image(args.out, image_sectors, volume_sectors, part_start, spc, args.label)
    else:
        if spc * BPS < 512:
            raise DiskError("cluster size must be at least 512 bytes")
        image = mk_bootusb.Fat32Image(args.out, image_sectors, volume_sectors,
                                      part_start, spc, args.label)

    root = image.alloc(1)
    if root != 2:
        raise DiskError("root directory did not get cluster 2")

    # The NV store first, so its chain is contiguous (the driver's runtime
    # flush walks it); then the loader, then the driver and the menu.
    nv_record = image.add_file("EFIVAR.BIN", mk_bootusb.empty_nv_store(), "DUET NV variable store")
    efildr_record = image.add_file(args.loader_name, efildr, "patched DUET firmware volume")
    driver_record = image.add_file("Sse42HvDxe.efi", read_file(args.driver), "hypervisor")
    menu_record = image.add_file("EFI/BOOT/BOOTX64.EFI", read_file(args.bootmenu), "boot manager")

    if nv_record["clusters"] > 8:
        print("note: EFIVAR.BIN needs %d clusters; the driver's runtime NV flush "
              "chain limit is 8, so the flush will safely disable on this volume"
              % nv_record["clusters"])

    efi_dir = image.add_directory("EFI")
    boot_dir = image.add_directory("EFI/BOOT")

    used = set()
    root_entries = [mk_bootusb.dirent(image.label.encode("ascii"), 0x08, 0, 0)]
    root_entries.append(mk_bootusb.entry(args.loader_name, 0x20,
                                         efildr_record["first_cluster"], efildr_record["size"], used))
    root_entries.append(mk_bootusb.entry("EFIVAR.BIN", 0x20,
                                         nv_record["first_cluster"], nv_record["size"], used))
    root_entries.append(mk_bootusb.entry("Sse42HvDxe.efi", 0x20,
                                         driver_record["first_cluster"], driver_record["size"], used))
    root_entries.append(mk_bootusb.entry("EFI", 0x10, efi_dir["first_cluster"], 0, used))
    image.write_clusters(b"".join(root_entries), root)

    used = set()
    image.write_clusters(
        b"".join([
            mk_bootusb.dirent(b".          ", 0x10, efi_dir["first_cluster"], 0),
            mk_bootusb.dirent(b"..         ", 0x10, 0, 0),
            mk_bootusb.entry("BOOT", 0x10, boot_dir["first_cluster"], 0, used),
        ]),
        efi_dir["first_cluster"],
    )

    used = set()
    image.write_clusters(
        b"".join([
            mk_bootusb.dirent(b".          ", 0x10, boot_dir["first_cluster"], 0),
            mk_bootusb.dirent(b"..         ", 0x10, efi_dir["first_cluster"], 0),
            mk_bootusb.entry("BOOTX64.EFI", 0x20, menu_record["first_cluster"], menu_record["size"], used),
        ]),
        boot_dir["first_cluster"],
    )

    boot_sector = image.boot_sector()
    image.write_metadata(boot_sector, image.clusters - image.used_clusters)
    image.write_fats()

    # ------------------------------------------------------------------
    # GPT: protective MBR (stage 1 in bytes 0..445), header, entries, backup.
    # ------------------------------------------------------------------
    disk_guid = uuid.UUID(bytes=hashlib.sha256(args.out.encode("utf-8")).digest()[:16])
    entries = bytearray(128 * 128)
    entries[0:128] = make_entry(
        ESP_TYPE_GUID,
        uuid.UUID("A1B2C3D4-5E6F-4A70-8B90-0C1D2E3F4A5B"),
        part_start, part_end, "EFI System Partition",
    )
    entries = bytes(entries)
    entries_crc = binascii.crc32(entries) & 0xFFFFFFFF

    last_lba = image_sectors - 1
    first_usable = 34
    last_usable = last_lba - 33
    header = make_gpt_header(1, last_lba, first_usable, last_usable,
                             disk_guid, 2, entries_crc)
    backup_header = make_gpt_header(last_lba, 1, first_usable, last_usable,
                                    disk_guid, last_lba - 32, entries_crc)

    handle = image.handle
    handle.seek(0)
    handle.write(protective_mbr(stage1, image_sectors))
    handle.seek(1 * BPS)
    handle.write(header)
    handle.seek(2 * BPS)
    handle.write(entries)
    handle.seek((last_lba - 32) * BPS)
    handle.write(entries)
    handle.seek(last_lba * BPS)
    handle.write(backup_header)

    # ------------------------------------------------------------------
    # The ESP's VBR: DUET's boot sector with THIS volume's BPB grafted in.
    # ------------------------------------------------------------------
    if fat16:
        vbr = bytearray(read_file(args.bs16))
        if len(vbr) != BPS:
            raise DiskError("bs16 blob is not 512 bytes")
        vbr[3:62] = boot_sector[3:62]      # FAT16 BPB + EBPB
        # bs16 searches for a file named EFILDR16; keeping the comparison
        # bytes intact is the point of the measurement, so they are untouched.
    else:
        vbr = bytearray(read_file(args.bs32))
        if len(vbr) != BPS:
            raise DiskError("bs32 blob is not 512 bytes")
        if bytes(vbr[0x8C:0xA2]) != mk_bootusb.VBR_PATCH_8C or bytes(vbr[0xB0:0xB2]) != mk_bootusb.VBR_PATCH_B0:
            raise DiskError("VBR template is not the patched bs32-vbr-fix.com")
        vbr[3:90] = boot_sector[3:90]
    struct.pack_into("<I", vbr, 0x1FA, 0)  # BPB_HiddSec is the only offset
    vbr[510:512] = b"\x55\xAA"
    handle.seek(part_start * BPS)
    handle.write(vbr)

    handle.flush()
    handle.close()

    layout = {
        "image": os.path.abspath(args.out),
        "image_bytes": image_sectors * BPS,
        "image_sha256": sha256_of(args.out),
        "mode": "gpt+esp",
        "fat": "fat16" if fat16 else "fat32",
        "bytes_per_sector": BPS,
        "disk_sectors": image_sectors,
        "part_start_lba": part_start,
        "part_sectors": volume_sectors,
        "sectors_per_cluster": spc,
        "cluster_bytes": spc * BPS,
        "clusters": image.clusters,
        "used_clusters": image.used_clusters,
        "label": image.label,
        "fat_sectors": image.fat_sectors,
        "root_first_cluster": root,
        "gpt": {
            "disk_guid": str(disk_guid),
            "header_lba": 1,
            "entries_lba": 2,
            "entries_crc32": entries_crc,
            "backup_entries_lba": last_lba - 32,
            "backup_header_lba": last_lba,
            "esp_type_guid": str(ESP_TYPE_GUID),
            "esp_first_lba": part_start,
            "esp_last_lba": part_end,
            "reserved_sse42hv_type_guid": str(SSE42HV_TYPE_GUID),
        },
        "stage1": {
            "size": len(stage1),
            "sha256": hashlib.sha256(stage1).hexdigest(),
            "loader_name": args.loader_name,
            "vbr": os.path.basename(args.bs16 if fat16 else args.bs32),
        },
        "files": image.files,
        "inputs": {
            "driver": os.path.abspath(args.driver),
            "driver_sha256": sha256_of(args.driver),
            "bootmenu": os.path.abspath(args.bootmenu),
            "bootmenu_sha256": sha256_of(args.bootmenu),
            "efildr": os.path.abspath(args.efildr),
            "efildr_sha256": hashlib.sha256(efildr).hexdigest(),
        },
    }
    return layout


# ---------------------------------------------------------------------------
# Independent re-parse: the structural proof that the image is what it claims.
# ---------------------------------------------------------------------------
def verify(path: str, require: str = "") -> dict:
    data = read_file(path)
    problems = []

    def need(condition, message):
        if not condition:
            problems.append(message)

    need(len(data) % BPS == 0, "image is not a whole number of 512-byte sectors")
    sectors = len(data) // BPS

    mbr = data[0:BPS]
    need(mbr[510:512] == b"\x55\xAA", "protective MBR signature missing")
    stage1 = stage1_bytes()
    if mbr[0:INSTALL_CODE_AREA] == stage1:
        stage1_state = "ours"
    elif mbr[0:INSTALL_CODE_AREA] == bytes(INSTALL_CODE_AREA):
        stage1_state = "zeroes"
    else:
        stage1_state = "foreign"
        problems.append("the MBR code area is neither stage 1 nor zeroes")

    if require == "installed":
        need(stage1_state == "ours", "stage 1 is not installed (state: %s)" % stage1_state)
    elif require == "absent":
        need(stage1_state != "ours", "stage 1 is still installed (state: %s)" % stage1_state)
    need(mbr[446] in (0x00, 0x80), "protective MBR entry boot flag is not 0x00/0x80")
    need(mbr[450] == 0xEE, "protective MBR entry type is not 0xEE")
    need(struct.unpack_from("<I", mbr, 454)[0] == 1,
         "protective MBR entry does not start at LBA 1")

    header = data[1 * BPS:2 * BPS]
    need(header[0:8] == b"EFI PART", "GPT header signature missing")
    stored_crc = struct.unpack_from("<I", header, 16)[0]
    probe = bytearray(header[:struct.unpack_from("<I", header, 12)[0]])
    struct.pack_into("<I", probe, 16, 0)
    need((binascii.crc32(bytes(probe)) & 0xFFFFFFFF) == stored_crc,
         "GPT header CRC32 is wrong")
    need(struct.unpack_from("<Q", header, 24)[0] == 1, "GPT MyLBA is not 1")
    entries_lba = struct.unpack_from("<Q", header, 72)[0]
    entry_count = struct.unpack_from("<I", header, 80)[0]
    entry_size = struct.unpack_from("<I", header, 84)[0]
    need(entry_size == 128, "SizeOfPartitionEntry is not 128")
    entries = data[entries_lba * BPS:(entries_lba + (entry_count * entry_size) // BPS) * BPS]
    need((binascii.crc32(entries) & 0xFFFFFFFF) == struct.unpack_from("<I", header, 88)[0],
         "GPT partition array CRC32 is wrong")

    esp = None
    for index in range(entry_count):
        entry = entries[index * entry_size:(index + 1) * entry_size]
        if entry[0:16] == ESP_TYPE_GUID.bytes_le:
            esp = {
                "index": index,
                "first_lba": struct.unpack_from("<Q", entry, 32)[0],
                "last_lba": struct.unpack_from("<Q", entry, 40)[0],
                "name": entry[56:128].decode("utf-16-le").rstrip("\x00"),
            }
            break
    need(esp is not None, "no EFI System Partition entry")

    backup_header = data[-BPS:]
    need(backup_header[0:8] == b"EFI PART", "backup GPT header signature missing")
    need(struct.unpack_from("<Q", backup_header, 24)[0] == sectors - 1,
         "backup GPT header MyLBA is not the last sector")

    esp_report = None
    if esp is not None:
        vbr = data[esp["first_lba"] * BPS:(esp["first_lba"] + 1) * BPS]
        need(vbr[510:512] == b"\x55\xAA", "ESP VBR signature missing")
        fat32 = vbr[82:90] == b"FAT32   "
        fat16 = vbr[54:62] == b"FAT16   "
        need(fat32 or fat16, "ESP VBR describes no FAT volume")
        hidden = struct.unpack_from("<I", vbr, 28)[0]
        need(hidden == esp["first_lba"],
             "ESP VBR BPB_HiddSec (%d) is not the partition's StartLBA (%d)"
             % (hidden, esp["first_lba"]))
        need(struct.unpack_from("<I", vbr, 0x1FA)[0] == 0,
             "ESP VBR LBA offset at 0x1FA is not zero")
        need(struct.unpack_from("<H", vbr, 11)[0] == BPS, "ESP BPB sector size is not 512")

        esp_report = {
            "index": esp["index"],
            "first_lba": esp["first_lba"],
            "last_lba": esp["last_lba"],
            "name": esp["name"],
            "fat": "fat32" if fat32 else "fat16",
            "vbr_hidden_sectors": hidden,
            "vbr_loader_hint": "EFILDR20" if fat32 else "EFILDR16",
        }

    result = {
        "image": os.path.abspath(path),
        "image_bytes": len(data),
        "sectors": sectors,
        "ok": not problems,
        "problems": problems,
        "stage1": stage1_state,
        "esp": esp_report,
    }
    return result


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--out", default="", help="raw .img to write")
    parser.add_argument("--verify", default="", help="re-parse an existing image and exit")
    parser.add_argument("--driver", default="", help="Sse42HvDxe.efi (prod profile)")
    parser.add_argument("--bootmenu", default="", help="Sse42HvBootMenu.efi")
    parser.add_argument("--efildr", default=EFILDR_DEFAULT, help="patched DUET Efildr20")
    parser.add_argument("--bs32", default=BS32_DEFAULT, help="patched bs32 VBR (FAT32)")
    parser.add_argument("--bs16", default=BS16_DEFAULT, help="DUET bs16 VBR (FAT16 probe only)")
    parser.add_argument("--loader-name", default="EFILDR20",
                        help="8.3 name the VBR looks for (EFILDR20 for bs32, EFILDR16 for bs16)")
    parser.add_argument("--fat16", action="store_true",
                        help="build a FAT16 ESP (a measurement; the installer refuses FAT16)")
    parser.add_argument("--zero-stage1", action="store_true",
                        help="leave the MBR code area as zeroes: an ESP that is ready but "
                             "has no stage 1, i.e. the installer's input image")
    parser.add_argument("--require", choices=("", "installed", "absent"), default="",
                        help="with --verify: fail unless stage 1 is installed / absent")
    parser.add_argument("--disk-mb", type=int, default=128, help="whole disk size (default 128)")
    parser.add_argument("--esp-mb", type=int, default=100, help="ESP size (default 100, as Windows)")
    parser.add_argument("--cluster-sectors", type=int, default=0,
                        help="sectors per cluster (0 = auto: 2 for FAT32, 8 for FAT16)")
    parser.add_argument("--label", default="SSE42HV", help="FAT volume label")
    parser.add_argument("--no-blob-check", action="store_true")
    parser.add_argument("--json", default="", help="write the layout manifest here")
    args = parser.parse_args(argv)

    if args.verify:
        try:
            result = verify(args.verify, args.require)
        except (DiskError, OSError) as error:
            print("mkgptdisk: ERROR: %s" % error, file=sys.stderr)
            return 1
        print(json.dumps(result, indent=2))
        if not result["ok"]:
            for problem in result["problems"]:
                print("mkgptdisk: %s" % problem, file=sys.stderr)
            return 1
        return 0

    if not args.out or not args.driver or not args.bootmenu:
        parser.error("--out, --driver and --bootmenu are required (or use --verify)")

    try:
        layout = build(args)
        structural = verify(args.out)
    except (DiskError, OSError) as error:
        print("mkgptdisk: ERROR: %s" % error, file=sys.stderr)
        return 1

    layout["verify"] = structural
    print("wrote %s" % layout["image"])
    print("  bytes   %d (%.1f MiB)" % (layout["image_bytes"], layout["image_bytes"] / (1024.0 * 1024.0)))
    print("  sha256  %s" % layout["image_sha256"])
    print("  gpt     disk %s, ESP %s LBA %d..%d (%s, %d B/cluster)"
          % (layout["gpt"]["disk_guid"],
             "fat16" if args.fat16 else "fat32",
             layout["part_start_lba"],
             layout["gpt"]["esp_last_lba"],
             layout["label"].strip(), layout["cluster_bytes"]))
    print("  stage1  %d bytes sha256 %s"
          % (layout["stage1"]["size"], layout["stage1"]["sha256"]))
    for record in layout["files"]:
        print("  file    %-16s cluster=%-5d size=%-8d lba=%d"
              % (record["name"], record["first_cluster"], record["size"], record["lba"]))
    print("  verify  %s" % ("OK" if structural["ok"] else "FAILED"))

    if args.json:
        with open(args.json, "w", encoding="utf-8") as handle:
            json.dump(layout, handle, indent=2)
            handle.write("\n")
        print("  manifest %s" % args.json)

    if not structural["ok"]:
        for problem in structural["problems"]:
            print("mkgptdisk: %s" % problem, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
