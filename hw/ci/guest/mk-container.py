#!/usr/bin/env python3
"""Build the 'SSE4' container the CI guest loader (harness/SelfTest.c) reads.

Layout (little-endian, 16-byte header):

    'SSE4' | hv_size | kernel_size | initrd_size | <hv> <kernel> <initrd>

The CI Linux arms pass hv_size = 0: the hypervisor driver is already embedded
in the firmware volume, so the container carries only the kernel and the
initramfs.  SelfTest explicitly supports that case (it is the same "baseline,
no hypervisor" arm the local rigs use).

The same layout is what tools/mk_container.py writes in the development
workspace, so a container produced by either script can be fed to the same
loader.

Usage:
    python3 hw/ci/guest/mk-container.py --kernel bzImage --initrd initrd.gz OUT.bin
"""

import argparse
import struct
import sys

MAGIC = b"SSE4"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("output")
    parser.add_argument("--kernel", required=True)
    parser.add_argument("--initrd", required=True)
    parser.add_argument("--hypervisor", default="")
    args = parser.parse_args()

    with open(args.kernel, "rb") as handle:
        kernel = handle.read()
    with open(args.initrd, "rb") as handle:
        initrd = handle.read()
    if args.hypervisor:
        with open(args.hypervisor, "rb") as handle:
            hypervisor = handle.read()
    else:
        hypervisor = b""

    if not kernel:
        raise SystemExit("empty kernel image")
    if not initrd:
        raise SystemExit("empty initramfs")
    #
    # The kernel decides "this is a compressed initramfs" from the first two
    # bytes.  Prove the stream here, at the one point every container passes
    # through, instead of discovering it in the guest as
    # "Initramfs unpacking failed: invalid magic at start of compressed archive".
    # A host-side text pipeline (PowerShell 5.1's `>` re-encodes a native
    # command's stdout as UTF-16LE) turns 1f 8b into ff fe 1f 00 and every
    # invalid UTF-8 byte into U+FFFD: a 2.4 KiB gzip becomes a 4.8 KiB
    # non-archive that no later stage can recognise.  Measured on the AMD-V
    # arm's guest-normal-1cpu.bin; the Intel containers, built through a
    # binary-safe path, carried 1f 8b.
    #
    if initrd[:2] != b"\x1f\x8b":
        raise SystemExit(
            "initramfs is not a gzip stream (first bytes %s, expected 1f8b); "
            "it was produced through a text-mode pipeline"
            % initrd[:4].hex()
        )
    if kernel[:4] != b"\x7fELF":
        raise SystemExit(
            "kernel is not a raw ELF vmlinux (first bytes %s)"
            % kernel[:4].hex()
        )

    with open(args.output, "wb") as handle:
        handle.write(MAGIC)
        handle.write(struct.pack("<III", len(hypervisor), len(kernel), len(initrd)))
        handle.write(hypervisor)
        handle.write(kernel)
        handle.write(initrd)

    total = 16 + len(hypervisor) + len(kernel) + len(initrd)
    print(
        "container: hv=%d kernel=%d initrd=%d total=%d -> %s"
        % (len(hypervisor), len(kernel), len(initrd), total, args.output)
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
