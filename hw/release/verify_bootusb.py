#!/usr/bin/env python3
"""Structurally verify a Sse42Hv_BootUSB.img: MBR, partition, BPB, FAT, files.

This is an independent parser, not a wrapper around the builder: it re-derives
every fact from the image bytes and then compares them with the builder's
manifest (--layout).  What it proves:

  * the MBR signature, the single active partition entry, its type and its
    real start LBA;
  * the FAT32 VBR at the partition start: BPB geometry, BPB_HiddSec equal to
    the partition's real start LBA, the volume label, and 0x55AA;
  * the cluster count is a conformant FAT32 count, both FATs are identical and
    the FAT chain of every file is walkable;
  * the file set is exactly what the licence allows: the patched DUET
    firmware, DUET's NV store, the hypervisor and the boot manager (plus
    explicitly requested probe extras), with SHA256 hashes that match the
    builder's inputs;
  * \\EFIVAR.BIN is preallocated, contiguous, exactly 16 KiB and within the
    driver's 8-cluster NV-flush chain limit;
  * nothing else is on the volume - in particular no Microsoft payload.

Usage:
    python3 hw/release/verify_bootusb.py Sse42Hv_BootUSB.img \
        --layout bootusb_layout.json

SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
SPDX-License-Identifier: BSD-2-Clause-Patent
"""

from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys

BPS = 512
FAT32_MIN_CLUSTERS = 65525
NV_STORAGE_SIZE = 0x4000
NV_MAX_CHAIN = 8
EXPECTED_RELEASE_FILES = {
    "EFILDR20",
    "EFIVAR.BIN",
    "Sse42HvDxe.efi",
    "EFI/BOOT/BOOTX64.EFI",
}


class VerifyError(Exception):
    pass


def check(condition, message):
    if not condition:
        raise VerifyError(message)


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class Image:
    def __init__(self, path: str):
        with open(path, "rb") as handle:
            self.data = handle.read()
        self.path = path

    def sector(self, lba: int, count: int = 1) -> bytes:
        start = lba * BPS
        end = start + count * BPS
        check(end <= len(self.data), "read past the end of the image at LBA %d" % lba)
        return self.data[start:end]


class Fat32:
    def __init__(self, image: Image, part_start: int):
        self.image = image
        self.part_start = part_start
        self.vbr = image.sector(part_start)
        check(self.vbr[510] == 0x55 and self.vbr[511] == 0xAA, "VBR signature is not 0x55AA")
        self.bytes_per_sector = struct.unpack_from("<H", self.vbr, 11)[0]
        self.spc = self.vbr[13]
        self.reserved = struct.unpack_from("<H", self.vbr, 14)[0]
        self.num_fats = self.vbr[16]
        self.fat16_sectors = struct.unpack_from("<H", self.vbr, 22)[0]
        self.hidden = struct.unpack_from("<I", self.vbr, 28)[0]
        self.total_sectors = struct.unpack_from("<I", self.vbr, 32)[0]
        self.fat_sectors = struct.unpack_from("<I", self.vbr, 36)[0]
        self.root_cluster = struct.unpack_from("<I", self.vbr, 44)[0]
        self.label = self.vbr[71:82].decode("ascii", "replace")
        self.fs_type = self.vbr[82:90].decode("ascii", "replace")

        check(self.bytes_per_sector == BPS, "BPB bytes/sector is %d" % self.bytes_per_sector)
        check(self.spc > 0 and not (self.spc & (self.spc - 1)), "BPB sectors/cluster %d" % self.spc)
        check(self.reserved > 0, "BPB reserved sectors is 0")
        check(self.num_fats == 2, "BPB number of FATs is %d" % self.num_fats)
        check(self.fat16_sectors == 0, "BPB_FATSz16 is %d; not FAT32" % self.fat16_sectors)
        check(self.fat_sectors > 0, "BPB_FATSz32 is 0")
        check(self.root_cluster >= 2, "root cluster is %d" % self.root_cluster)
        check(self.fs_type == "FAT32   ", "BS_FilSysType is %r" % self.fs_type)

        self.data_start = self.reserved + self.num_fats * self.fat_sectors
        self.clusters = (self.total_sectors - self.data_start) // self.spc
        check(
            self.clusters >= FAT32_MIN_CLUSTERS,
            "volume has %d clusters; a FAT32 volume needs >= %d"
            % (self.clusters, FAT32_MIN_CLUSTERS),
        )

        self.fats = []
        for number in range(self.num_fats):
            lba = part_start + self.reserved + number * self.fat_sectors
            self.fats.append(image.sector(lba, self.fat_sectors))
        check(self.fats[0] == self.fats[1], "the two FATs differ")

    def fat_entry(self, cluster: int) -> int:
        offset = cluster * 4
        check(offset + 4 <= len(self.fats[0]), "FAT entry %d is past the FAT" % cluster)
        return struct.unpack_from("<I", self.fats[0], offset)[0] & 0x0FFFFFFF

    def chain(self, first: int, limit: int = 4096):
        out = []
        current = first
        while True:
            check(current >= 2, "chain reached cluster %d" % current)
            check(len(out) < limit, "chain longer than %d clusters" % limit)
            out.append(current)
            nxt = self.fat_entry(current)
            if nxt >= 0x0FFFFFF8:
                return out
            current = nxt

    def cluster_lba(self, cluster: int) -> int:
        return self.part_start + self.data_start + (cluster - 2) * self.spc

    def read_file(self, first: int, size: int) -> bytes:
        chain = self.chain(first)
        needed = max(1, (size + self.spc * BPS - 1) // (self.spc * BPS))
        check(len(chain) == needed, "file needs %d clusters but the chain has %d" % (needed, len(chain)))
        out = bytearray()
        for cluster in chain:
            out += self.image.sector(self.cluster_lba(cluster), self.spc)
        return bytes(out[:size])

    def directory(self, first: int):
        """Every 32-byte record of a directory, including LFN records."""
        entries = []
        for cluster in self.chain(first):
            data = self.image.sector(self.cluster_lba(cluster), self.spc)
            for offset in range(0, len(data), 32):
                record = data[offset:offset + 32]
                if len(record) < 32 or record[0] == 0x00:
                    return entries
                entries.append(record)
        return entries

    @staticmethod
    def short_name_of(record: bytes) -> str:
        raw = record[0:11]
        if raw[0] == 0x05:
            raw = b"\xE5" + raw[1:]
        base = raw[0:8].decode("ascii", "replace").rstrip()
        ext = raw[8:11].decode("ascii", "replace").rstrip()
        return base if not ext else base + "." + ext

    def walk(self, first: int, prefix: str = ""):
        """Yield every file record, resolving the long name when one exists."""
        long_parts = {}
        for record in self.directory(first):
            if record[0] == 0xE5:
                long_parts = {}
                continue
            attr = record[11]
            if attr == 0x0F:
                sequence = record[0] & 0x1F
                chars = record[1:11] + record[14:26] + record[28:32]
                long_parts[sequence] = chars.decode("utf-16-le", "replace")
                continue
            if record[0:11] in (b".          ", b"..         "):
                long_parts = {}
                continue

            if long_parts:
                name = "".join(long_parts[key] for key in sorted(long_parts))
                name = name.split("\x00")[0].replace("\uffff", "")
                long_parts = {}
            else:
                name = self.short_name_of(record)

            if attr & 0x08:
                continue                                    # volume label

            high = struct.unpack_from("<H", record, 20)[0]
            low = struct.unpack_from("<H", record, 26)[0]
            entry = {
                "name": name,
                "attr": attr,
                "cluster": (high << 16) | low,
                "size": struct.unpack_from("<I", record, 28)[0],
            }
            path = prefix + "/" + name if prefix else name
            if attr & 0x10:
                yield from self.walk(entry["cluster"], path)
            else:
                entry["path"] = path
                yield entry


def verify(image_path: str, layout_path: str = "", extra_names=()) -> dict:
    image = Image(image_path)
    size = len(image.data)
    check(size % BPS == 0, "image size %d is not a multiple of 512" % size)

    mbr = image.sector(0)
    check(mbr[510] == 0x55 and mbr[511] == 0xAA, "MBR signature is not 0x55AA")
    entries = []
    for index in range(4):
        offset = 0x1BE + index * 16
        status = mbr[offset]
        ptype = mbr[offset + 4]
        start = struct.unpack_from("<I", mbr, offset + 8)[0]
        count = struct.unpack_from("<I", mbr, offset + 12)[0]
        if ptype != 0 or count != 0:
            entries.append({"index": index, "status": status, "type": ptype, "start": start, "count": count})
    check(len(entries) == 1, "MBR has %d partition entries; expected exactly 1" % len(entries))
    part = entries[0]
    check(part["status"] == 0x80, "partition 1 is not active (status 0x%02X)" % part["status"])
    check(part["type"] == 0x0C, "partition 1 type is 0x%02X; expected 0x0C (FAT32 LBA)" % part["type"])
    check(part["start"] % 2048 == 0, "partition starts at LBA %d; not 1 MiB aligned" % part["start"])
    check(
        (part["start"] + part["count"]) * BPS == size,
        "partition [%d,%d) does not end at the end of the image"
        % (part["start"], part["start"] + part["count"]),
    )

    fat = Fat32(image, part["start"])
    check(
        fat.hidden == part["start"],
        "BPB_HiddSec is %d but the partition really starts at LBA %d"
        % (fat.hidden, part["start"]),
    )
    check(fat.total_sectors == part["count"], "BPB total sectors is not the partition size")
    check(fat.label.strip() != "", "the volume label is empty")
    check(fat.fat_entry(0) == 0x0FFFFFF8, "FAT[0] is not the FAT32 media entry")
    check(fat.fat_entry(1) == 0x0FFFFFFF, "FAT[1] is not the FAT32 EOC entry")

    files = {}
    for record in fat.walk(fat.root_cluster):
        files[record["path"]] = record

    expected = set(EXPECTED_RELEASE_FILES) | set(extra_names)
    check(
        set(files) == expected,
        "file set is %s; expected %s" % (sorted(files), sorted(expected)),
    )

    details = {}
    for path, record in files.items():
        data = fat.read_file(record["cluster"], record["size"])
        chain = fat.chain(record["cluster"])
        details[path] = {
            "size": record["size"],
            "clusters": len(chain),
            "first_cluster": record["cluster"],
            "lba": fat.cluster_lba(record["cluster"]),
            "sha256": sha256_bytes(data),
            "data": data,
        }

    nv = details["EFIVAR.BIN"]
    check(nv["size"] == NV_STORAGE_SIZE, "EFIVAR.BIN is %d bytes; expected %d" % (nv["size"], NV_STORAGE_SIZE))
    check(nv["clusters"] <= NV_MAX_CHAIN, "EFIVAR.BIN spans %d clusters; the driver's limit is %d"
          % (nv["clusters"], NV_MAX_CHAIN))
    check(
        all(chain == list(range(nv["first_cluster"], nv["first_cluster"] + nv["clusters"]))
            for chain in [fat.chain(files["EFIVAR.BIN"]["cluster"])]),
        "EFIVAR.BIN is not a contiguous cluster chain",
    )
    check(nv["data"][:4] != b"\xff\xff\xff\xff", "EFIVAR.BIN has an empty store header")
    check(len(nv["data"]) >= 28, "EFIVAR.BIN is too short to hold a store header")

    for path in ("Sse42HvDxe.efi", "EFI/BOOT/BOOTX64.EFI"):
        data = details[path]["data"]
        check(data[:2] == b"MZ", "%s is not a PE image (no MZ header)" % path)

    #
    # Efildr20 is DUET's combined EfiLdr + firmware volume, not a PE image: its
    # first bytes are the DUET header ("EB 58 90 INTEL").  The strong check is
    # the SHA256 against the pinned blob, which the manifest comparison does.
    #
    efildr = details["EFILDR20"]
    check(efildr["size"] == 487424, "EFILDR20 is %d bytes; the unified Efildr20 is 487424" % efildr["size"])
    check(efildr["data"][:3] == b"\xEB\x58\x90", "EFILDR20 does not start with the DUET header")

    summary = {
        "image": image_path,
        "image_bytes": size,
        "image_sha256": sha256_bytes(image.data),
        "part_start_lba": part["start"],
        "part_sectors": part["count"],
        "clusters": fat.clusters,
        "cluster_bytes": fat.spc * BPS,
        "fat_sectors": fat.fat_sectors,
        "label": fat.label.strip(),
        "files": {
            path: {
                "size": details[path]["size"],
                "clusters": details[path]["clusters"],
                "first_cluster": details[path]["first_cluster"],
                "lba": details[path]["lba"],
                "sha256": details[path]["sha256"],
            }
            for path in sorted(details)
        },
    }

    if layout_path:
        with open(layout_path, "r", encoding="utf-8") as handle:
            layout = json.load(handle)
        check(layout["image_bytes"] == size, "manifest image size %d != %d" % (layout["image_bytes"], size))
        check(layout["image_sha256"] == summary["image_sha256"], "manifest image sha256 != the built bytes")
        check(layout["part_start_lba"] == part["start"], "manifest partition start != MBR")
        check(layout["clusters"] == fat.clusters, "manifest cluster count != BPB")
        check(layout["cluster_bytes"] == fat.spc * BPS, "manifest cluster size != BPB")
        check(layout["label"] == fat.label, "manifest label != BPB label")
        by_name = {record["name"]: record for record in layout["files"]}
        for path, detail in summary["files"].items():
            record = by_name.get(path)
            check(record is not None, "manifest has no record for %s" % path)
            check(record["first_cluster"] == detail["first_cluster"], "manifest first cluster of %s" % path)
            check(record["size"] == detail["size"], "manifest size of %s" % path)
            check(record["lba"] == detail["lba"], "manifest LBA of %s" % path)
        check(
            by_name["EFI/BOOT/BOOTX64.EFI"]["sha256"] == summary["files"]["EFI/BOOT/BOOTX64.EFI"]["sha256"],
            "the BOOTX64.EFI on the volume is not the boot menu that was built",
        )
        if "efildr_sha256" in layout.get("inputs", {}):
            check(
                layout["inputs"]["efildr_sha256"] == summary["files"]["EFILDR20"]["sha256"],
                "EFILDR20 on the volume is not the pinned DUET firmware",
            )
        if "driver_sha256" in layout.get("inputs", {}):
            check(
                layout["inputs"]["driver_sha256"] == summary["files"]["Sse42HvDxe.efi"]["sha256"],
                "Sse42HvDxe.efi on the volume is not the driver that was built",
            )
        if "bootmenu_sha256" in layout.get("inputs", {}):
            check(
                layout["inputs"]["bootmenu_sha256"] == summary["files"]["EFI/BOOT/BOOTX64.EFI"]["sha256"],
                "EFI/BOOT/BOOTX64.EFI on the volume is not the boot menu that was built",
            )

    return summary


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description="structurally verify a Sse42Hv boot image")
    parser.add_argument("image")
    parser.add_argument("--layout", default="", help="manifest written by mk_bootusb.py")
    parser.add_argument("--expect-extra", action="append", default=[],
                        help="extra file the (probe) image is allowed to contain")
    parser.add_argument("--json", default="", help="write the verification summary here")
    args = parser.parse_args(argv)

    try:
        summary = verify(args.image, args.layout, args.expect_extra)
    except VerifyError as error:
        print("verify_bootusb: FAIL: %s" % error, file=sys.stderr)
        return 1

    print("verify_bootusb: PASS")
    print("  image    %s" % summary["image"])
    print("  bytes    %d" % summary["image_bytes"])
    print("  sha256   %s" % summary["image_sha256"])
    print("  mbr      active partition at LBA %d, %d sectors, type 0x0C"
          % (summary["part_start_lba"], summary["part_sectors"]))
    print("  bpb      %d clusters x %d B, label %r"
          % (summary["clusters"], summary["cluster_bytes"], summary["label"]))
    for path in sorted(summary["files"]):
        record = summary["files"][path]
        print("  file     %-22s %8d B  %d cluster(s)  cluster %-5d lba %-8d %s"
              % (path, record["size"], record["clusters"], record["first_cluster"],
                 record["lba"], record["sha256"][:16]))

    if args.json:
        with open(args.json, "w", encoding="utf-8") as handle:
            json.dump(summary, handle, indent=2)
            handle.write("\n")
        print("summary  %s" % args.json)

    return 0


if __name__ == "__main__":
    sys.exit(main())
