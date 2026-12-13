#!/usr/bin/env python3
"""SPDX / licence gate (CI, see docs/CI.md).

The driver is not under a single licence (LICENSE is the map), so a missing
SPDX header is not cosmetic: a source file without one has no declared
licence and cannot be redistributed knowingly.  This gate asserts:

  * LICENSE, LICENSE-Sse42HvDxe and NOTICE exist;
  * every C / assembly / header file that is part of the driver (the
    repository root, Sse42HvSerialLib, and the module trees under hw/ that the
    driver is built from: vmx, emu, cpuid, s3, guest, platform, gfx) carries an
    ``SPDX-License-Identifier`` line;
  * the two generated KAT headers that are known NOT to carry one are still
    named in the NOTICE open item - so if someone removes the exception from
    the notice, CI stops accepting the files as an exception.

The exclusion list is intentionally explicit and short.  Adding a file to it
requires updating NOTICE as well.
"""

import os
import sys

# These two are generated from Bochs oracle output and are derivative works of
# Bochs (LGPL).  NOTICE records them as an open item: they should be marked
# LGPL-2.1-or-later with a Bochs attribution before publication, a decision
# the author has not taken, so they carry no SPDX header today.
EXCLUDED = [
    "hw/emu/EmulatorKATPcmpxstr.h",
    "hw/emu/EmulatorKATSse41.h",
]

REQUIRED_FILES = [
    "LICENSE",
    "LICENSE-Sse42HvDxe",
    "NOTICE",
]

SOURCE_SUFFIXES = (".c", ".h", ".S")

# The driver's sources are flat at the repository root plus the module trees
# the 2026-12-12 reorganisation created.  hw/svm/ is deliberately absent: the
# AMD-V back-end is another task's area and this gate has never covered it.
SOURCE_DIRS = (
    "",
    "Sse42HvSerialLib",
    "hw/vmx",
    "hw/emu",
    "hw/cpuid",
    "hw/s3",
    "hw/guest",
    "hw/platform",
    "hw/gfx",
)


def main():
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    errors = []

    for name in REQUIRED_FILES:
        if not os.path.isfile(os.path.join(root, name)):
            errors.append("missing required licence file: %s" % name)

    sources = []
    for sub in SOURCE_DIRS:
        directory = os.path.join(root, *sub.split("/")) if sub else root
        if not os.path.isdir(directory):
            continue
        for name in sorted(os.listdir(directory)):
            path = os.path.join(directory, name)
            if os.path.isfile(path) and name.endswith(SOURCE_SUFFIXES):
                sources.append((os.path.relpath(path, root).replace("\\", "/"), path))

    checked = 0
    for relative, path in sources:
        if relative in EXCLUDED:
            continue
        with open(path, "r", encoding="utf-8-sig", errors="replace") as handle:
            text = handle.read()
        if "SPDX-License-Identifier" not in text:
            errors.append("no SPDX-License-Identifier: %s" % relative)
        checked += 1

    notice_path = os.path.join(root, "NOTICE")
    notice = ""
    if os.path.isfile(notice_path):
        with open(notice_path, "r", encoding="utf-8-sig", errors="replace") as handle:
            notice = handle.read()

    for name in EXCLUDED:
        if name not in notice:
            errors.append("NOTICE no longer records the SPDX exception for %s" % name)
        if not os.path.isfile(os.path.join(root, name)):
            errors.append("excluded file disappeared: %s (update this gate)" % name)

    print("driver sources checked : %d" % checked)
    print("documented exceptions  : %s" % ", ".join(EXCLUDED))
    print("required licence files : %s" % ", ".join(REQUIRED_FILES))

    if errors:
        print("\nSPDX / LICENCE CHECK FAILED")
        for message in errors:
            print("  " + message)
        return 1

    print("\nSPDX / LICENCE CHECK: clean")
    return 0


if __name__ == "__main__":
    sys.exit(main())
