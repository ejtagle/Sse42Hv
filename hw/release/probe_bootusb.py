#!/usr/bin/env python3
"""Boot a Sse42Hv_BootUSB image in Bochs and assert what the operator would see.

Two transports are supported, and the release gate runs BOTH:

  --mode usb   the image is attached as a USB mass-storage device on an OHCI
               controller, which is how the target board's AMI BIOS exposes a
               stick (its own USB stack owns the controller before any UEFI
               firmware runs), and it is the path hw/duet/scripts/run_csm_probe.ps1
               proved for the DUET/CSM image.  This build of Bochs must have
               BX_SUPPORT_USB_OHCI compiled in (hw/bochs/config.h, the
               committed bochs-3.1-usb-uhci-ehci-ohci.exe, or a
               --enable-usb-ohci configure on Linux).

  --mode ata   the image is attached as a plain ATA disk.  Cheaper, and it
               isolates "the image's own boot chain is broken" from "the USB
               path is broken".

The firmware is SeaBIOS (bios/SeaBIOS/bios.bin-1.16.0 in the Bochs tree, or
the distribution's /usr/share/seabios/bios.bin) - the image is a legacy-BIOS
image, so OVMF would prove nothing about it.

The probe waits for a stop marker on COM1 instead of burning the whole
timeout, then kills Bochs, and asserts the markers the release notes quote:
the boot-manager banner, the driver's ACTIVE status, the enumerated media and
(per arm) either the "no bootable media" diagnosis or a booted payload.  It
also captures the 0xB8000 text screen through the BX_VGA_DUMP hook the Bochs
patches add, so the report can show the actual menu.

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

COM1_MARKERS = "SSE42HV-BOOTMENU:"


def read_text(path: str) -> str:
    for _ in range(10):
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as handle:
                return handle.read()
        except OSError:
            time.sleep(0.2)
    return ""


def build_bochsrc(args) -> str:
    lines = [
        "megs: %d" % args.mem_mb,
        'romimage: file="%s", address=%s' % (args.bios, args.bios_addr),
        'vgaromimage: file="%s"' % args.vgarom,
        "cpu: count=1, model=%s, ips=%d" % (args.cpu_model, args.ips),
        "display_library: nogui",
        "vga: extension=vbe",
        "fw_cfg: enabled=%d" % (1 if getattr(args, "fw_cfg", False) else 0),
        "port_e9_hack: enabled=1",
    ]
    #
    # The PCI line is opt-in and verbatim, because the interesting PCI
    # configurations are a small matrix and each one is evidence:
    #
    #   --pci "pci: enabled=1, chipset=i440fx"                  ISA VGA, boots
    #   --pci "pci: enabled=1, chipset=i440fx, slot1=pcivga"    triple faults
    #
    # See hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md: a PCI VGA device is
    # what makes DUET's BiosVideoThunkDxe bind and call INT 10h into the VGA
    # option ROM, and that thunk's return path is what faults.  The default
    # (no line) is the release gate's configuration and is unchanged.
    #
    if args.pci:
        lines.append(args.pci)
    lines += [
        "ata0: enabled=1, ioaddr1=0x1f0, ioaddr2=0x3f0, irq=14",
        "ata1: enabled=1, ioaddr1=0x170, ioaddr2=0x370, irq=15",
    ]

    if args.mode == "ata":
        lines += [
            "ata0-master: type=disk, mode=flat, path=\"%s\"" % args.image,
            "ata0-slave: type=none",
            "ata1-master: %s" % (
                "type=disk, mode=flat, path=\"%s\"" % args.second_image
                if args.second_image else "type=none"),
            "ata1-slave: type=none",
        ]
    else:
        # No ATA disk at all: the only bootable devices are the emulated
        # sticks, so a passing run cannot be the ATA path in disguise.
        lines += [
            "ata0-master: type=none",
            "ata0-slave: type=none",
            "ata1-master: type=none",
            "ata1-slave: type=none",
        ]
        if args.usb_hc == "ohci":
            lines += [
                "usb_ohci: enabled=1",
                'usb_ohci: port%d=disk, options%d="path:%s, proto:bbb"'
                % (args.usb_port, args.usb_port, args.image),
            ]
            if args.second_image:
                lines += [
                    'usb_ohci: port%d=disk, options%d="path:%s, proto:bbb"'
                    % (args.usb_port + 1, args.usb_port + 1, args.second_image),
                ]
        elif args.usb_hc == "uhci":
            lines += [
                "usb_uhci: enabled=1",
                'usb_uhci: port%d=disk, options%d="path:%s, proto:bbb, speed:full"'
                % (args.usb_port, args.usb_port, args.image),
            ]
            if args.second_image:
                lines += [
                    'usb_uhci: port%d=disk, options%d="path:%s, proto:bbb, speed:full"'
                    % (args.usb_port + 1, args.usb_port + 1, args.second_image),
                ]
        elif args.usb_hc == "ehci":
            lines += [
                "usb_ehci: enabled=1",
                'usb_ehci: port%d=disk, options%d="path:%s, proto:bbb, speed:high"'
                % (args.usb_port, args.usb_port, args.image),
            ]
            if args.second_image:
                lines += [
                    'usb_ehci: port%d=disk, options%d="path:%s, proto:bbb, speed:high"'
                    % (args.usb_port + 1, args.usb_port + 1, args.second_image),
                ]
        else:
            raise SystemExit("unknown --usb-hc %r" % args.usb_hc)

    #
    # The enable-virtualization arms need a persistent CMOS and the env-gated
    # FEATURE_CONTROL POST model.  Both are opt-in so every existing arm's
    # machine is unchanged.
    #
    if getattr(args, "cmos_image", ""):
        lines.append('cmosimage: file="%s", rtc_init=image' % args.cmos_image)
    lines += [
        "boot: cdrom, disk, floppy",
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
    parser.add_argument("--bochs", required=True, help="bochs executable")
    parser.add_argument("--bios", required=True, help="SeaBIOS rom image")
    parser.add_argument("--bios-addr", default="",
                        help="romimage address; default is 4 GiB - the ROM size, "
                             "which is where a SeaBIOS image must be mapped "
                             "(256 KiB -> 0xfffc0000, 512 KiB -> 0xfff80000)")
    parser.add_argument("--vgarom", required=True, help="VGABIOS image")
    parser.add_argument("--pci", default="",
                        help="verbatim bochsrc PCI line, e.g. "
                             "'pci: enabled=1, chipset=i440fx' (ISA VGA) or "
                             "'pci: enabled=1, chipset=i440fx, slot1=pcivga' "
                             "(the BIOS/VGA topology that triple faults, see "
                             "hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md).  "
                             "Default: no line, the release gate's config.")
    parser.add_argument("--image", required=True, help="the .img to boot (never modified)")
    parser.add_argument("--second-image", default="",
                        help="second disk for the two-drive arm: ata1-master in "
                             "--mode ata, the next OHCI/UHCI/EHCI port in --mode usb.  "
                             "The menu must list a volume from both disks, which is "
                             "what proves the INT13 enumeration is not hard-coded to "
                             "drive 0x80.")
    parser.add_argument("--mode", choices=("usb", "ata"), default="usb")
    parser.add_argument("--usb-hc", choices=("ohci", "uhci", "ehci"), default="ohci")
    parser.add_argument("--usb-port", type=int, default=1)
    parser.add_argument("--seconds", type=int, default=240, help="hard timeout")
    parser.add_argument("--boot-deadline", type=int, default=90,
                        help="fail fast when the firmware has produced no "
                             "SSE42HV-BOOTMENU marker by this many seconds")
    parser.add_argument("--mem-mb", type=int, default=1024)
    parser.add_argument("--ips", type=int, default=200000000)
    parser.add_argument("--cpu-model", default="core2_penryn_t9600",
                        help="Bochs cpudb model.  The board-target default is "
                             "core2_penryn_t9600; the Merom arm runs the same "
                             "image with core2_duo_merom_t7700, which has no "
                             "SSE4.1/SSE4.2/POPCNT/XSAVE (hw/bochs/README.md).")
    parser.add_argument("--out-dir", required=True)
    parser.add_argument("--tag", default="probe")
    parser.add_argument("--cmos-image", default="",
                        help="cmosimage path: a 256-byte NVRAM image Bochs "
                             "loads and writes back (the [V] arms)")
    parser.add_argument("--fw-cfg", action="store_true",
                        help="enable fw_cfg: SeaBIOS then calls Bochs' "
                             "allowVmxForFirmware(), which is where the "
                             "BX_FEATURE_CONTROL POST model lives")
    parser.add_argument("--env", action="append", default=[],
                        help="KEY=VALUE exported to the Bochs process "
                             "(BX_ICH7_SPI=1, BX_ICH7_SPI_FLASH=..., "
                             "BX_FEATURE_CONTROL=locked|unlocked)")
    parser.add_argument("--stop-marker", default=r"SSE42HV-BOOTMENU: (boot returned|no bootable media)")
    parser.add_argument("--require", action="append", default=[],
                        help="regex that must appear in the COM1 capture")
    parser.add_argument("--require-screen", action="append", default=[],
                        help="regex that must appear in the 0xB8000 text dump")
    parser.add_argument("--forbid", action="append", default=[],
                        help="regex that must NOT appear in the COM1 capture")
    args = parser.parse_args(argv)

    #
    # The firmware address is a property of the image, not a constant: a ROM is
    # mapped so that it ends at 4 GiB.  The old default (0xfffc0000) silently
    # assumed a 256 KiB SeaBIOS; a distro that ships 128 KiB or 512 KiB then
    # boots nothing and the arm looks like a hung image instead of a wrong
    # mapping.  Derive it and record it.
    #
    bios_bytes = os.path.getsize(args.bios)
    with open(args.bios, "rb") as bios_handle:
        bios_sha256 = hashlib.sha256(bios_handle.read()).hexdigest()
    if args.bios_addr:
        bios_addr = args.bios_addr
    else:
        bios_addr = "0x%08x" % (0x100000000 - bios_bytes)
        if bios_bytes & (bios_bytes - 1) or bios_bytes < 0x10000:
            raise SystemExit("--bios %r is %d bytes, not a power-of-two ROM "
                             "image; pass --bios-addr explicitly" % (args.bios, bios_bytes))
    args.bios_addr = bios_addr

    args.image = os.path.abspath(args.image)
    if args.second_image:
        args.second_image = os.path.abspath(args.second_image)
        if not os.path.isfile(args.second_image):
            raise SystemExit("--second-image %r does not exist" % args.second_image)

    os.makedirs(args.out_dir, exist_ok=True)
    args.com1 = os.path.join(args.out_dir, "com1_%s.out" % args.tag)
    args.com2 = os.path.join(args.out_dir, "com2_%s.out" % args.tag)
    args.log = os.path.join(args.out_dir, "bochs_%s.log" % args.tag)
    vga = os.path.join(args.out_dir, "vga_%s.txt" % args.tag)
    cfg = os.path.join(args.out_dir, "bochsrc_%s.txt" % args.tag)
    stdout = os.path.join(args.out_dir, "stdout_%s.txt" % args.tag)
    stderr = os.path.join(args.out_dir, "stderr_%s.txt" % args.tag)

    for path in (args.com1, args.com2, args.log, vga, stdout, stderr):
        try:
            os.remove(path)
        except OSError:
            pass

    with open(cfg, "w", encoding="ascii") as handle:
        handle.write(build_bochsrc(args))

    # Bochs refuses to open an image that has a stale .lock next to it.
    for suffix in ("", ".lock"):
        try:
            os.remove(args.image + suffix if suffix else args.image + ".lock")
        except OSError:
            pass
    if args.second_image:
        try:
            os.remove(args.second_image + ".lock")
        except OSError:
            pass

    env = dict(os.environ)
    for assignment in getattr(args, "env", []):
        if "=" not in assignment:
            raise SystemExit("--env needs KEY=VALUE, got %r" % assignment)
        key, value = assignment.split("=", 1)
        env[key] = value
    env["BX_VGA_DUMP"] = vga
    env.pop("BX_VGA_RGB", None)
    env.pop("BX_VGA_GEOM", None)

    print("=== bochs %s mode=%s model=%s image=%s ===" % (
        args.tag, args.mode, args.cpu_model, os.path.basename(args.image)))
    print(open(cfg, "r", encoding="ascii").read())

    started = time.time()
    best_screen = ""
    best_score = -1
    with open(stdout, "w", encoding="utf-8") as out_handle, open(stderr, "w", encoding="utf-8") as err_handle:
        process = subprocess.Popen(
            [args.bochs, "-q", "-f", cfg],
            stdout=out_handle,
            stderr=err_handle,
            env=env,
        )
        stop_reason = "timeout"
        try:
            while time.time() - started < args.seconds:
                if process.poll() is not None:
                    stop_reason = "process-exited"
                    break
                #
                # BX_VGA_DUMP rewrites the 0xB8000 text snapshot whenever the
                # VGA model sees a text update, so a later graphics mode (or a
                # console that repaints) can erase the screen we want.  Sample
                # it and keep the most informative snapshot, the same way
                # hw/duet/scripts/run_csm_probe.ps1 does.
                #
                snapshot = read_text(vga)
                if snapshot:
                    score = sum(1 for ch in snapshot if ch not in (" ", "\n", "\r"))
                    if score > best_score:
                        best_score = score
                        best_screen = snapshot
                com1_now = read_text(args.com1)
                if args.stop_marker and re.search(args.stop_marker, com1_now):
                    stop_reason = "stop-marker"
                    time.sleep(1.0)
                    break
                #
                # Fail fast when the firmware never even starts the image: a
                # 240 s silent timeout says nothing, while "no boot-menu marker
                # after 90 s" names the stage that is broken (firmware/ROM
                # mapping/transport) instead of the image's own assertions.
                #
                if (args.boot_deadline and (time.time() - started) >= args.boot_deadline
                        and COM1_MARKERS not in com1_now):
                    stop_reason = "no-boot-marker"
                    break
                time.sleep(0.25)
        finally:
            if process.poll() is None:
                process.kill()
            try:
                process.wait(timeout=15)
            except subprocess.TimeoutExpired:
                pass

    wall = round(time.time() - started, 1)
    com1 = read_text(args.com1)
    com2 = read_text(args.com2)
    screen = read_text(vga)
    if best_score > 0 and len(best_screen) >= len(screen):
        screen = best_screen
    if best_screen:
        with open(os.path.join(args.out_dir, "vga_best_%s.txt" % args.tag), "w", encoding="ascii", errors="replace") as handle:
            handle.write(best_screen)
    bochs_log = read_text(args.log)

    failures = []
    if stop_reason == "process-exited" and process.returncode not in (0, None):
        failures.append("bochs exited with %r before the stop marker" % process.returncode)
    if stop_reason == "no-boot-marker":
        #
        # Nothing of the image ran.  Name the invocation inputs, because that is
        # what is in scope here: firmware image and its mapping, the transport,
        # and what COM1 actually carried.  Without this the job only said
        # "process completed with exit code 1".
        #
        tail = " / ".join(line for line in com1.splitlines() if line.strip())[-400:]
        failures.append(
            "the firmware produced no %s marker within %d s (BIOS %s, %d bytes, "
            "sha256 %s, romimage at %s, mode=%s hc=%s); COM1 carried %d bytes%s"
            % (COM1_MARKERS, args.boot_deadline, os.path.basename(args.bios),
               bios_bytes, bios_sha256, args.bios_addr, args.mode, args.usb_hc,
               len(com1), (": " + repr(tail)) if tail else " (nothing)"))
    for pattern in args.require:
        if not re.search(pattern, com1):
            failures.append("COM1 is missing required %r" % pattern)
    for pattern in args.require_screen:
        if not re.search(pattern, screen):
            failures.append("the text screen is missing required %r" % pattern)
    for pattern in args.forbid:
        if re.search(pattern, com1):
            failures.append("COM1 contains forbidden %r" % pattern)
        if re.search(pattern, screen):
            failures.append("the text screen contains forbidden %r" % pattern)

    markers = [line for line in com1.splitlines() if COM1_MARKERS in line]

    result = {
        "tag": args.tag,
        "mode": args.mode,
        "cpu_model": args.cpu_model,
        "usb_hc": args.usb_hc if args.mode == "usb" else None,
        "image": args.image,
        "image_bytes": os.path.getsize(args.image),
        "bochs": os.path.abspath(args.bochs),
        "bios": os.path.abspath(args.bios),
        "bios_bytes": bios_bytes,
        "bios_sha256": bios_sha256,
        "bios_addr": args.bios_addr,
        "bochsrc": os.path.abspath(cfg),
        "wall_s": wall,
        "stop_reason": stop_reason,
        "com1_bytes": len(com1),
        "screen_bytes": len(screen),
        "markers": markers,
        "failures": failures,
        "pass": not failures,
    }
    with open(os.path.join(args.out_dir, "RESULT_%s.json" % args.tag), "w", encoding="utf-8") as handle:
        json.dump(result, handle, indent=2)
        handle.write("\n")

    print("--- COM1 markers (%d) ---" % len(markers))
    for line in markers:
        print("  " + line)
    print("--- 0xB8000 text screen ---")
    print(screen)
    print("--- end of screen ---")
    print("wall=%ss stop=%s com1=%d bytes screen=%d bytes" % (wall, stop_reason, len(com1), len(screen)))

    if bochs_log:
        for line in bochs_log.splitlines():
            if "PANIC" in line or "ERROR" in line:
                failures.append("bochs log: " + line)
        if failures != result["failures"]:
            result["failures"] = failures
            result["pass"] = not failures
            with open(os.path.join(args.out_dir, "RESULT_%s.json" % args.tag), "w", encoding="utf-8") as handle:
                json.dump(result, handle, indent=2)
                handle.write("\n")

    if failures:
        print("PROBE %s: FAIL" % args.tag)
        for failure in failures:
            print("  - " + failure)
        #
        # GitHub only keeps the job log behind a login; annotations are public
        # and are the trace the next reader of a red run actually sees.  Emit
        # the failure and the COM1 tail as annotations, one line each, with the
        # newlines GitHub needs escaped.
        #
        def annotate(title, message):
            text = re.sub(r"[\r\n]+", " ", message)[:1800]
            print("::error title=%s::%s" % (title, text))

        annotate("PROBE %s FAIL" % args.tag, " | ".join(failures))
        tail_lines = [line for line in com1.splitlines() if line.strip()][-4:]
        if tail_lines:
            annotate("PROBE %s COM1 tail" % args.tag, " / ".join(tail_lines))
        else:
            annotate("PROBE %s COM1 tail" % args.tag,
                     "COM1 is empty (%d bytes); BIOS=%s bytes sha256=%s at %s"
                     % (len(com1), bios_bytes, bios_sha256, args.bios_addr))
        return 1

    print("PROBE %s: PASS" % args.tag)
    return 0


if __name__ == "__main__":
    sys.exit(main())
