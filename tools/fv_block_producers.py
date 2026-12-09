#!/usr/bin/env python3
"""Check that the committed DUET firmware volume has exactly one block producer.

The shipped firmware volume puts every storage device behind the BIOS's own
INT 13h (`DuetPkg/Int13BlockIoDxe`).  The native USB host-controller, USB
mass-storage, ATA/AHCI/SCSI and floppy drivers are deliberately absent: they
would (a) give the same physical disk a second EFI_BLOCK_IO handle and (b) let
a native USB binding clear the EHCI legacy (port-routing) bit that the BIOS's
INT 13h emulation needs - the path that booted the machine.

This check is a byte-presence guard in the same spirit as assert-banner.ps1: it
reads the committed FV and fails if a native block-driver string survives (a
re-add that nobody noticed), and it confirms the INT 13h driver is present.

    python tools/fv_block_producers.py hw/blobs/duet/fv/DUETEFIMAINFV.Fv

SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
SPDX-License-Identifier: BSD-2-Clause-Patent
"""

from __future__ import annotations

import sys

REQUIRED = (
    "INT13: disk 0x",              # the driver's own trace format string
)

FORBIDDEN = (
    "AtaAtapiPassThru",
    "AtaBus",
    "Ahci",
    "ScsiBus",
    "ScsiDisk",
    "UsbMassStorage",
    "Uhci",
    "Ehci",
    "Xhci",
)


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        raise SystemExit("usage: fv_block_producers.py <DUETEFIMAINFV.Fv>")

    data = open(argv[1], "rb").read()
    text = data.decode("latin-1")

    missing = [item for item in REQUIRED if item not in text]
    found = [item for item in FORBIDDEN if item in text]

    print("FV %s: %d bytes" % (argv[1], len(data)))
    for item in REQUIRED:
        print("  required %-20s %s" % (item, "present" if item not in missing else "MISSING"))
    for item in FORBIDDEN:
        print("  forbidden %-19s %s" % (item, "PRESENT" if item in found else "absent"))

    if missing or found:
        print("FV BLOCK PRODUCERS: FAIL - the single INT 13h path is not the only one")
        return 1

    print("FV BLOCK PRODUCERS: OK - Int13BlockIoDxe is the only block producer")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
