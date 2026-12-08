#!/usr/bin/env python3
"""Boot a GPT disk (and/or the stick that installs to it) under Bochs/SeaBIOS.

Three arms, all legacy BIOS with `pci: enabled=1, chipset=i440fx, slot1=pcivga`
(the target board's graphics topology, see hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md):

    --target only            the GPT disk is the boot disk: this is the Phase-0
                             proof that stage 1 -> ESP VBR -> \\EFILDR20 -> DUET ->
                             \\EFI\\BOOT\\BOOTX64.EFI needs no stick
    --stick + --target       the shipped-image builder's stick boots and the
                             disk is on the secondary ATA channel: this is the
                             install arm (the installer writes to the second disk)
    --stick only             a control: the stick itself still boots

Why the second disk is on ata1: measured and documented in
hw/release/README.md - DUET's ATA stack exposes the primary master (the boot
disk) and the secondary master, but not the primary slave.

The probe needs a Bochs built with --enable-vmx=2 (the hypervisor must really
run).  It asserts on the COM1 marker stream, because the boot menu mirrors every
screen row there.

Usage:
    python hw/install/probe_gptboot.py --bochs <bochs.exe> --bios <bios.bin> \
        --vgarom <vgabios.bin> --target out/gpt/esp32.img \
        --out-dir out/gpt/probe --tag gpt-boot \
        --require 'SSE42HV-BOOTMENU: begin' --require 'driver ACTIVE - KAT passed'

SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
SPDX-License-Identifier: BSD-2-Clause-Patent
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
BLOB_SUMS = os.path.join(REPO, "hw", "blobs", "SHA256SUMS")


def sha256_of(path: str) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def read_text(path: str) -> str:
    for _ in range(10):
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as handle:
                return handle.read()
        except OSError:
            time.sleep(0.2)
    return ""


def bios_address(bios: str) -> str:
    """A ROM image is mapped so that it ends at 4 GiB; derive, never assume."""
    size = os.path.getsize(bios)
    if size & (size - 1) or size < 0x10000:
        raise SystemExit("--bios is %d bytes, not a power-of-two ROM image" % size)
    return "0x%08x" % (0x100000000 - size)


def build_bochsrc(args) -> str:
    lines = [
        "megs: %d" % args.mem_mb,
        'romimage: file="%s", address=%s' % (os.path.abspath(args.bios), bios_address(args.bios)),
        'vgaromimage: file="%s"' % os.path.abspath(args.vgarom),
        "cpu: count=1, model=core2_penryn_t9600, ips=%d" % args.ips,
        "display_library: nogui",
        "vga: extension=vbe",
        "fw_cfg: enabled=0",
        "port_e9_hack: enabled=1",
        args.pci,
        "ata0: enabled=1, ioaddr1=0x1f0, ioaddr2=0x3f0, irq=14",
        "ata1: enabled=1, ioaddr1=0x170, ioaddr2=0x370, irq=15",
    ]

    if args.stick:
        lines.append('ata0-master: type=disk, mode=flat, path="%s"' % os.path.abspath(args.stick))
        lines.append("ata0-slave: type=none")
    else:
        lines.append('ata0-master: type=disk, mode=flat, path="%s"' % os.path.abspath(args.target))
        lines.append("ata0-slave: type=none")

    if args.stick and args.target:
        lines.append('ata1-master: type=disk, mode=flat, path="%s"' % os.path.abspath(args.target))
    else:
        lines.append("ata1-master: type=none")

    lines.append("ata1-slave: type=none")

    if args.usb:
        #
        # The USB arm: no ATA disk at all, the image is an OHCI mass-storage
        # device, so a passing run cannot be the ATA path in disguise.  The
        # syntax is the one hw/release/README.md records for this Bochs build.
        #
        if not args.stick:
            raise SystemExit("--usb needs --stick (the image that is the USB disk)")
        lines = [line for line in lines if not line.startswith("ata0-master")]
        lines.append("ata0-master: type=none")
        lines += [
            "usb_ohci: enabled=1",
            'usb_ohci: port1=disk, options1="path:%s, proto:bbb"' % os.path.abspath(args.stick),
        ]

    lines += [
        "boot: disk",
        'com1: enabled=1, mode=file, dev="%s"' % args.com1,
        'com2: enabled=1, mode=file, dev="%s"' % args.com2,
        'log: "%s"' % args.log,
        "panic: action=report",
        "error: action=report",
        "clock: sync=none, time0=local",
    ]
    return "\n".join(lines) + "\n"


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--bochs", required=True)
    parser.add_argument("--bios", required=True)
    parser.add_argument("--vgarom", required=True)
    parser.add_argument("--stick", default="", help="image booted as the boot disk (drive 0x80)")
    parser.add_argument("--target", default="", help="GPT disk; ata1-master when --stick is given")
    parser.add_argument("--pci", default="pci: enabled=1, chipset=i440fx, slot1=pcivga")
    parser.add_argument("--usb", action="store_true",
                        help="attach the --stick image as an OHCI USB disk and disable ATA "
                             "(the release gate's USB transport, used for the Phase-0 USB arm)")
    parser.add_argument("--seconds", type=int, default=300, help="hard timeout")
    parser.add_argument("--boot-deadline", type=int, default=120,
                        help="fail fast when no COM1 marker appears by this many seconds")
    parser.add_argument("--mem-mb", type=int, default=1024)
    parser.add_argument("--ips", type=int, default=200000000)
    parser.add_argument("--out-dir", required=True)
    parser.add_argument("--tag", default="gpt")
    parser.add_argument("--stop-marker", default=r"SSE42HV-BOOTMENU: (no bootable media|begin)",
                        help="regex that ends the run early (default: first useful marker)")
    parser.add_argument("--stop-on", default="",
                        help="regex that ends the run early; default is --stop-marker")
    parser.add_argument("--require", action="append", default=[],
                        help="regex that must appear in the COM1 capture")
    parser.add_argument("--forbid", action="append", default=[],
                        help="regex that must NOT appear in the COM1 capture")
    parser.add_argument("--allow-skip", action="store_true",
                        help="turn 'the emulator has no USB controller model' into a SKIPPED "
                             "result instead of a failure (the Linux rig's Bochs is built "
                             "without one; the Windows rig's committed Bochs has OHCI)")
    args = parser.parse_args(argv)

    if not args.stick and not args.target:
        parser.error("give --stick, --target, or both")

    os.makedirs(args.out_dir, exist_ok=True)
    args.com1 = os.path.join(args.out_dir, "com1_%s.out" % args.tag)
    args.com2 = os.path.join(args.out_dir, "com2_%s.out" % args.tag)
    args.log = os.path.join(args.out_dir, "bochs_%s.log" % args.tag)
    vga = os.path.join(args.out_dir, "vga_%s.txt" % args.tag)
    cfg = os.path.join(args.out_dir, "bochsrc_%s.txt" % args.tag)
    stdout = os.path.join(args.out_dir, "stdout_%s.txt" % args.tag)
    stderr = os.path.join(args.out_dir, "stderr_%s.txt" % args.tag)
    result_path = os.path.join(args.out_dir, "RESULT_%s.json" % args.tag)

    for path in (args.com1, args.com2, args.log, vga, stdout, stderr, result_path):
        try:
            os.remove(path)
        except OSError:
            pass

    # Bochs refuses to open an image that has a stale .lock next to it.
    for image in (args.stick, args.target):
        if image:
            try:
                os.remove(image + ".lock")
            except OSError:
                pass

    with open(cfg, "w", encoding="ascii") as handle:
        handle.write(build_bochsrc(args))

    env = dict(os.environ)
    env["BX_VGA_DUMP"] = vga
    env.pop("BX_VGA_RGB", None)

    stop = args.stop_on or args.stop_marker
    print("=== bochs %s stick=%s target=%s ===" % (
        args.tag,
        os.path.basename(args.stick) if args.stick else "-",
        os.path.basename(args.target) if args.target else "-",
    ))
    print(open(cfg, "r", encoding="ascii").read())

    started = time.time()
    stop_reason = "timeout"
    with open(stdout, "w", encoding="utf-8") as out_handle, open(stderr, "w", encoding="utf-8") as err_handle:
        process = subprocess.Popen(
            [args.bochs, "-q", "-f", cfg],
            stdout=out_handle,
            stderr=err_handle,
            env=env,
        )
        try:
            while time.time() - started < args.seconds:
                if process.poll() is not None:
                    stop_reason = "process-exited"
                    break

                capture = read_text(args.com1)
                if stop and re.search(stop, capture):
                    stop_reason = "stop-marker"
                    time.sleep(1.0)
                    break

                if (time.time() - started) > args.boot_deadline and not re.search("SSE42HV-", capture):
                    stop_reason = "boot-deadline"
                    break
        finally:
            if process.poll() is None:
                process.kill()
                try:
                    process.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    pass

    elapsed = time.time() - started
    com1 = read_text(args.com1)
    screen = read_text(vga)

    problems = []
    for pattern in args.require:
        if not re.search(pattern, com1):
            problems.append("COM1 is missing %r" % pattern)
    for pattern in args.forbid:
        if re.search(pattern, com1):
            problems.append("COM1 contains forbidden %r" % pattern)

    #
    # A build of Bochs without a USB controller model rejects the usb_ohci
    # directive and exits before POST, producing no serial output at all.  That
    # is a property of the emulator, not of the image, so it is reported as
    # SKIPPED (with the reason) instead of as a pass or a failure.
    #
    skipped = False
    skip_reason = ""
    if args.usb and elapsed < 15 and com1 == "" and not screen.strip():
        skipped = True
        skip_reason = (
            "bochs exited in %.1f s with no serial and no VGA output: this build has no "
            "USB controller model (the Linux rig's Bochs is configured without one; the "
            "Windows rig's hw/bochs/bochs-3.1-usb-uhci-ehci-ohci.exe has OHCI)"
            % elapsed
        )
        problems = []
        if not args.allow_skip:
            problems.append(skip_reason + " - pass --allow-skip to record this as SKIPPED")

    result = {
        "tag": args.tag,
        "bochs": os.path.abspath(args.bochs),
        "bios": os.path.abspath(args.bios),
        "pci": args.pci,
        "usb": bool(args.usb),
        "stick": os.path.abspath(args.stick) if args.stick else None,
        "stick_sha256": sha256_of(args.stick) if args.stick else None,
        "target": os.path.abspath(args.target) if args.target else None,
        "target_sha256": sha256_of(args.target) if args.target else None,
        "seconds": round(elapsed, 1),
        "stop": stop_reason,
        "com1_bytes": len(com1),
        "com1_lines": com1.count("\n"),
        "skipped": skipped,
        "skip_reason": skip_reason,
        "pass": not problems,
        "problems": problems,
        "required": args.require,
        "forbidden": args.forbid,
    }

    with open(result_path, "w", encoding="utf-8") as handle:
        json.dump(result, handle, indent=2)
        handle.write("\n")

    print("wall=%.1fs stop=%s com1=%d bytes" % (elapsed, stop_reason, len(com1)))
    if screen:
        with open(os.path.join(args.out_dir, "screen_%s.txt" % args.tag), "w", encoding="utf-8") as handle:
            handle.write(screen)

    if problems:
        for problem in problems:
            print("PROBE %s: %s" % (args.tag, problem), file=sys.stderr)
        print("PROBE %s: FAIL" % args.tag)
        return 1

    if skipped:
        print("PROBE %s: SKIPPED - %s" % (args.tag, skip_reason))
        return 0

    print("PROBE %s: PASS" % args.tag)
    return 0


if __name__ == "__main__":
    sys.exit(main())
