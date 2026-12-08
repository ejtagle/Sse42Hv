#!/usr/bin/env python3
"""Read or rewrite one file inside a GPT disk's ESP, without rebuilding the disk.

This is the host-side negative-case tool for the install feature's verify path:
it rewrites one ESP file with bytes of the SAME size, so a verifier that only
checks presence (or only checks the size) cannot notice.  It is also the way to
simulate what a Windows feature update or a boot-repair tool does to
`\\EFI\\BOOT\\BOOTX64.EFI`: replace the contents, keep the name and the size.

What it writes, and what it does not:

  * it parses the GPT from the image bytes and finds the single ESP type-GUID
    entry (the same rule stage 1 and the installer use);
  * it parses that ESP's FAT32 BPB, root directory and cluster chain;
  * a replacement must be exactly as large as the file it replaces, so the FAT
    directory entry and the cluster chain are untouched - the tool writes only
    the file's data bytes, in place, and then reads them back;
  * it never touches LBA 0, the GPT headers/entries, the ESP boot sector, the
    FAT, or any other file.

No proprietary content is involved: the caller supplies the bytes (the CI
negative case derives them from the image's own file and flips one byte).

Usage:
    python3 hw/install/patch_espfile.py --image out/gpt/target.img \\
        --path 'EFI/BOOT/BOOTX64.EFI' --read-to out/gpt/bootx64.efi

    python3 hw/install/patch_espfile.py --image out/gpt/target.img \\
        --path 'EFI/BOOT/BOOTX64.EFI' --replace-with out/gpt/bootx64-same-size.efi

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

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "hw", "release"))

import verify_bootusb  # noqa: E402  (the independent FAT32/GPT reader)

ESP_TYPE_GUID = bytes.fromhex("28732ac11ff8d211ba4b00a0c93ec93b")
BPS = 512


class PatchError(Exception):
    """The request cannot be performed on this image."""


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def find_esp(image: verify_bootusb.Image) -> int:
    """The ESP's first LBA, from the primary GPT (header CRC and entries CRC)."""
    header = image.sector(1)
    if header[0:8] != b"EFI PART":
        raise PatchError("no GPT header at LBA 1")
    header_size = struct.unpack_from("<I", header, 12)[0]
    stored = struct.unpack_from("<I", header, 16)[0]
    probe = bytearray(header[:header_size])
    struct.pack_into("<I", probe, 16, 0)
    if (binascii.crc32(bytes(probe)) & 0xFFFFFFFF) != stored:
        raise PatchError("GPT header CRC32 is wrong")
    entries_lba = struct.unpack_from("<Q", header, 72)[0]
    count = struct.unpack_from("<I", header, 80)[0]
    size = struct.unpack_from("<I", header, 84)[0]
    if size != 128 or count == 0 or count > 128:
        raise PatchError("GPT partition array is %d x %d bytes" % (count, size))
    entries = image.sector(entries_lba, (count * size + BPS - 1) // BPS)
    if (binascii.crc32(entries[: count * size]) & 0xFFFFFFFF) != struct.unpack_from("<I", header, 88)[0]:
        raise PatchError("GPT partition array CRC32 is wrong")

    found = None
    for index in range(count):
        entry = entries[index * size:(index + 1) * size]
        if entry[0:16] == ESP_TYPE_GUID:
            if found is not None:
                raise PatchError("more than one ESP type-GUID entry: ambiguous")
            found = struct.unpack_from("<Q", entry, 32)[0]
    if found is None:
        raise PatchError("no EFI System Partition (type C12A7328-F81F-11D2-BA4B-00A0C93EC93B)")
    return found


def open_esp(image_path: str):
    image = verify_bootusb.Image(image_path)
    esp_start = find_esp(image)
    return verify_bootusb.Fat32(image, esp_start)


def find_file(fat, path: str):
    wanted = path.replace("\\", "/").strip("/").upper()
    for entry in fat.walk(fat.root_cluster):
        if entry["path"].upper() == wanted:
            return entry
    raise PatchError("no %s on the ESP" % path)


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--image", required=True, help="raw GPT disk image")
    parser.add_argument("--path", required=True, help="file path on the ESP, e.g. EFI/BOOT/BOOTX64.EFI")
    parser.add_argument("--read-to", default="", help="extract the file's current bytes here")
    parser.add_argument("--replace-with", default="", help="rewrite the file in place with this file's bytes")
    parser.add_argument("--json", default="", help="write a small JSON report here")
    args = parser.parse_args(argv)

    if bool(args.read_to) == bool(args.replace_with):
        parser.error("give exactly one of --read-to or --replace-with")

    try:
        fat = open_esp(args.image)
        entry = find_file(fat, args.path)
        current = fat.read_file(entry["cluster"], entry["size"])

        report = {
            "image": os.path.abspath(args.image),
            "path": entry["path"],
            "size": entry["size"],
            "cluster": entry["cluster"],
            "before_sha256": sha256_bytes(current),
        }

        if args.read_to:
            with open(args.read_to, "wb") as handle:
                handle.write(current)
            report["read_to"] = os.path.abspath(args.read_to)
            print("read %s: %d B sha256=%s -> %s"
                  % (entry["path"], len(current), report["before_sha256"], args.read_to))
        else:
            with open(args.replace_with, "rb") as handle:
                replacement = handle.read()
            if len(replacement) != len(current):
                raise PatchError(
                    "--replace-with is %d bytes but %s is %d: this tool requires the same "
                    "size, so it changes only the file's data (the FAT entry and cluster "
                    "chain are left alone)" % (len(replacement), entry["path"], len(current))
                )
            if replacement == current:
                raise PatchError("--replace-with is byte-identical to %s; that is not a negative case"
                                 % entry["path"])

            chain = fat.chain(entry["cluster"])
            needed = max(1, (len(replacement) + fat.spc * BPS - 1) // (fat.spc * BPS))
            if len(chain) != needed:
                raise PatchError("file needs %d clusters but its chain has %d" % (needed, len(chain)))

            offset = 0
            with open(args.image, "r+b") as handle:
                for cluster in chain:
                    chunk = replacement[offset:offset + fat.spc * BPS]
                    handle.seek(fat.cluster_lba(cluster) * BPS)
                    handle.write(chunk)
                    offset += len(chunk)
                    if offset >= len(replacement):
                        break
                handle.flush()
                os.fsync(handle.fileno())

            #
            # Read the whole thing back through a fresh parse of the image: the
            # proof is the bytes, not the write call.
            #
            fat_after = open_esp(args.image)
            entry_after = find_file(fat_after, args.path)
            after = fat_after.read_file(entry_after["cluster"], entry_after["size"])
            if after != replacement:
                raise PatchError("read-back mismatch after the rewrite")

            report["after_sha256"] = sha256_bytes(after)
            report["replacement"] = os.path.abspath(args.replace_with)
            print("rewrote %s: %d B same-size, sha256 %s -> %s"
                  % (entry["path"], len(after), report["before_sha256"], report["after_sha256"]))

        report["ok"] = True
        if args.json:
            with open(args.json, "w", encoding="utf-8") as handle:
                json.dump(report, handle, indent=2)
                handle.write("\n")
        return 0
    except (PatchError, verify_bootusb.VerifyError, OSError) as error:
        print("patch_espfile: ERROR: %s" % error, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
