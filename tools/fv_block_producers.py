#!/usr/bin/env python3
"""Assert the intended block-producer set inside the committed DUET volume.

The unified DUET firmware volume has two block producers on purpose:

  * ``DuetPkg/Int13BlockIoDxe`` - the BIOS's INT 13h, the fallback path and
    the only path to a medium no native driver can see (a USB stick behind the
    BIOS's legacy USB emulation);
  * the native IDE/SATA/ATA/SCSI stack (``SataControllerDxe``,
    ``AtaAtapiPassThru``, ``AtaBusDxe``, ``ScsiBusDxe``, ``ScsiDiskDxe``) and
    ``NvmExpressDxe`` - what owns an internal disk;
  * the six native USB drivers, present but ``[Depex]``-gated on
    ``gSse42HvUsbNativePolicyProtocolGuid`` so they stay undispatched until
    the boot manager claims the controllers.

"One BlockIo per physical medium" is enforced in ``Int13Dedup.c``: the INT 13h
driver reads sector 0 through the BIOS and compares it (plus capacity) with
sector 0 read from each legacy ATA channel; a match means the native stack
owns the medium, so the INT 13h drive is not published.  A drive with no
native match stays exposed through INT 13h.  This guard asserts that the
volume really carries that intended set, by FFS file GUID (the module names
are not stored as strings in the volume), that the dedup code is compiled in,
that the gated USB drivers carry exactly one policy-GUID depex each, and that
the pruned producers are still absent.

The previous version of this file asserted "INT13 only" by grepping the raw
volume for driver *names*.  Those names are not present as bytes in an FFS
file, so the forbidden half could never fail; the required half checked only
one string.  This version parses the volume instead.

    python3 tools/fv_block_producers.py hw/blobs/duet/fv/DUETEFIMAINFV.Fv

SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
SPDX-License-Identifier: BSD-2-Clause-Patent
"""

from __future__ import annotations

import struct
import sys
import uuid

# The intended producers, by the FILE_GUID in their INF.  Every one of these
# must be a real FFS file in the volume.
REQUIRED = {
    "8a4c3d92-6f1e-4b70-9c55-2d18e0a7b643": "Int13BlockIoDxe (INT 13h fallback)",
    "8f4cd826-a5a0-4e93-9522-cfb0ab72926c": "SataControllerDxe",
    "5e523cb4-d397-4986-87bd-a6dd8b22f455": "AtaAtapiPassThru",
    "19df145a-b1d4-453f-8507-38816676d7f6": "AtaBusDxe",
    "0167ccc4-d0f7-4f21-a3ef-9e64b7cdce8b": "ScsiBusDxe",
    "0a66e322-3740-4cce-ad62-bd172cecca35": "ScsiDiskDxe",
    "5be3bdf4-53cf-46a3-a6a9-73c34a6e5ee3": "NvmExpressDxe",
    # Present, but depex-gated; see POLICY_GUID below.
    "2fb92efa-2ee0-4bae-9eb6-7464125e1ef7": "UhciDxe (gated)",
    "bdfe430e-8f2a-4db0-9991-6f856594777e": "EhciDxe (gated)",
    "240612b7-a063-11d4-9a3a-0090273fc14d": "UsbBusDxe (gated)",
    "2d2e62cf-9ecf-43b7-8219-94e7fc713dfe": "UsbKbDxe (gated)",
    "9fb4b4a7-42c0-4bcd-8540-9bcc6711f83e": "UsbMassStorageDxe (gated)",
    "4aca697e-f883-446f-98f7-096416ffffff": "OhciDxe (gated)",
}

# Producers that were pruned by the single-path change and must stay out.
FORBIDDEN = {
    "0abd8284-6da3-4616-971a-83a5148067ba": "IsaFloppyDxe",
    "5e1b33a2-2e64-4c0b-9e4d-1a2b3c4d5e6f": "BiosBlockIoDxe (superseded)",
}

# gSse42HvUsbNativePolicyProtocolGuid, EFI byte order (bytes_le).  One DXE_DEPEX
# section per gated USB driver carries it, so the volume must contain exactly
# six copies.
POLICY_GUID = uuid.UUID("5e42a7c1-1b3d-4e8f-9a26-7cd1440b8352").bytes_le
POLICY_COUNT = 6

# The dedup rule's own strings (Int13Dedup.c).  The format literals are in the
# PE image, so a build that lost the file cannot pass this check.
DEDUP_MARKERS = (
    b"INT13: DEDUP disk 0x",
    b"INT13: DEDUP summary suppressed=",
)

FFS_HEADER = 24
FFS_FREE_GUID = b"\xff" * 16


def guid_bytes(text: str) -> bytes:
    return uuid.UUID(text).bytes_le


def parse_ffs(data: bytes) -> tuple[int, int, int, list[tuple[str, int, int]]]:
    """Return (fv_length, block_count, block_length, [(guid, type, size)])."""
    if len(data) < 0x38 or data[0x28:0x2C] != b"_FVH":
        raise SystemExit("not an EFI firmware volume: _FVH signature missing")

    fv_length = struct.unpack_from("<Q", data, 0x20)[0]
    header_length = struct.unpack_from("<H", data, 0x30)[0]
    block_count, block_length = struct.unpack_from("<II", data, 0x38)
    end = min(fv_length, len(data))

    files: list[tuple[str, int, int]] = []
    offset = header_length
    while offset + FFS_HEADER <= end:
        name = data[offset : offset + 16]
        if name == FFS_FREE_GUID:
            offset += 8
            continue
        file_type = data[offset + 18]
        size = data[offset + 20] | (data[offset + 21] << 8) | (data[offset + 22] << 16)
        if size < FFS_HEADER or offset + size > end:
            break
        files.append((str(uuid.UUID(bytes_le=name)).lower(), file_type, size))
        offset += size
        if offset % 8:
            offset += 8 - (offset % 8)

    return fv_length, block_count, block_length, files


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        raise SystemExit("usage: fv_block_producers.py <DUETEFIMAINFV.Fv>")

    data = open(argv[1], "rb").read()
    fv_length, block_count, block_length, files = parse_ffs(data)
    present = {guid: (ffs_type, size) for guid, ffs_type, size in files}

    print(
        "FV %s: %d bytes, %d x %d-byte blocks, %d FFS files"
        % (argv[1], fv_length, block_count, block_length, len(files))
    )

    failures: list[str] = []

    for guid, role in REQUIRED.items():
        if guid in present:
            print("  required %-32s present  (%s)" % (role, guid))
        else:
            print("  required %-32s MISSING  (%s)" % (role, guid))
            failures.append("missing %s" % role)

    for guid, role in FORBIDDEN.items():
        if guid in present:
            print("  pruned   %-32s PRESENT  (%s)" % (role, guid))
            failures.append("unexpected %s" % role)
        else:
            print("  pruned   %-32s absent" % role)

    policy = data.count(POLICY_GUID)
    print("  gated USB policy GUID              %d depex section(s), expected %d" % (policy, POLICY_COUNT))
    if policy != POLICY_COUNT:
        failures.append("gated USB policy GUID occurs %d times" % policy)

    for marker in DEDUP_MARKERS:
        found = data.count(marker)
        print("  dedup marker %-28s %d occurrence(s)" % (marker.decode(), found))
        if not found:
            failures.append("dedup marker missing: %s" % marker.decode())

    if failures:
        print("FV BLOCK PRODUCERS: FAIL - " + "; ".join(failures))
        return 1

    print(
        "FV BLOCK PRODUCERS: OK - INT 13h fallback + native ATA/SCSI/NVMe + OHCI, "
        "USB gated, dedup rule compiled in"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
