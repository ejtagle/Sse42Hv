#!/usr/bin/env python3
"""Static invariant for harness/SelfTest.c: the ELF entry translation.

Why this exists
---------------
A Linux x86-64 vmlinux is linked with ``ENTRY(phys_startup_64)`` and
``phys_startup_64 = ABSOLUTE(startup_64 - __START_KERNEL_map)``, so its ELF
``e_entry`` is a PHYSICAL address.  The CI kernel logs
``[SELFTEST] vmlinux: entry=0x0000000010000000`` with
CONFIG_PHYSICAL_START=0x10000000.

The loader used to subtract the kernel map base (0xFFFFFFFF80000000) from
whatever e_entry held.  On the real vmlinux that turned 0x10000000 into
0x90000000 - an address no PT_LOAD segment covers and outside the guest's RAM -
so the BSP jumped into nothing and the driver reported
``GUEST TRIPLE FAULT ... VMCS rip=0x90000000`` with no kernel instruction ever
executed.

This check fails the (required) verify gate if that shape comes back:
  * the translation must go through ElfEntryToPhysical();
  * the jump and boot_params.code32_start must use its output, not e_entry;
  * the entry must be required to be inside a loaded PT_LOAD segment;
  * the loader must run its own vector self-test at entry;
  * no raw ``e_entry - kernel map base`` expression may reappear.

SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
SPDX-License-Identifier: BSD-2-Clause-Patent
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

SELF_TEST = Path("harness/SelfTest.c")


def fail(message: str) -> int:
    print("loader_entry_check: FAIL: " + message)
    return 1


def main() -> int:
    if not SELF_TEST.is_file():
        return fail("%s is missing" % SELF_TEST)
    text = SELF_TEST.read_text(encoding="utf-8", errors="replace")
    problems = []

    # 1) The helper exists and accepts a physical entry unchanged.
    if "ElfEntryToPhysical (" not in text:
        problems.append("ElfEntryToPhysical() is gone: the entry is no longer translated in one place")
    if "KERNEL_MAP_BASE" not in text:
        problems.append("KERNEL_MAP_BASE is gone: the kernel-map base is being spelled inline again")

    # 2) The BSP entry must come from the validation, not from e_entry.
    boot = text.find("BootVmlinux (")
    jump = None
    if boot >= 0:
        jump = re.search(r"AsmJumpKernel64\s*\(\s*([^,]+),", text[boot:])
    if not jump:
        problems.append("AsmJumpKernel64() call inside BootVmlinux() not found")
    elif "PhysEntry" not in jump.group(1):
        problems.append("AsmJumpKernel64() is passed %r, not the validated physical entry"
                        % jump.group(1).strip())

    code32 = re.search(r"BP_CODE32_START\)\s*=\s*([^;]+);", text[boot:] if boot >= 0 else text)
    if not code32:
        problems.append("boot_params.code32_start assignment not found")
    elif "PhysEntry" not in code32.group(1):
        problems.append("boot_params.code32_start is %r, not the validated physical entry"
                        % code32.group(1).strip())

    # 3) The entry must be covered by a segment that was actually loaded.
    if "is not covered by any PT_LOAD segment" not in text:
        problems.append("the PT_LOAD coverage check is gone: a jump into unmapped "
                        "memory would be silent again")

    # 4) The vector self-test must run at loader entry (it catches exactly the
    #    0x10000000 -> 0x90000000 regression at boot, on COM1).
    if "ElfEntrySelfTest (" not in text:
        problems.append("ElfEntrySelfTest() is gone")
    if not re.search(r"\(VOID\)\s*ElfEntrySelfTest\s*\(\s*\)\s*;", text):
        problems.append("ElfEntrySelfTest() is not called from SelfTestEntry()")
    if "0x0000000010000000ULL, TRUE,  0x0000000010000000ULL" not in text:
        problems.append("the physical-entry vector (0x10000000 stays 0x10000000) "
                        "was removed from the self-test")

    # 5) The historical bug: subtracting the kernel-map base from e_entry
    #    outside the helper that is allowed to do it.
    helper = re.search(r"ElfEntryToPhysical\s*\(\s*IN\s+UINT64.*?\n\}\n", text, re.S)
    scan = text
    if helper:
        scan = text[:helper.start()] + text[helper.end():]
    else:
        problems.append("cannot isolate ElfEntryToPhysical() to audit the offset")
    for match in re.finditer(r"Entry\s*-\s*(?:0xFFFFFFFF80000000ULL|KERNEL_MAP_BASE)", scan):
        line = text.count("\n", 0, match.start()) + 1
        problems.append("e_entry is offset by the kernel map base again at line %d" % line)

    if problems:
        for problem in problems:
            print("loader_entry_check: FAIL: " + problem)
        print("See docs/CI.md (the Linux guest arms) - a physical e_entry must "
              "reach the CPU unchanged.")
        return 1

    print("loader_entry_check: OK - e_entry is translated once, validated "
          "against the loaded segments, self-tested at entry, and the jump and "
          "code32_start both use the validated physical address")
    return 0


if __name__ == "__main__":
    sys.exit(main())
