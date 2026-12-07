#!/usr/bin/env python3
"""Capture the boot manager's splash/support screen from a Bochs run.

The boot manager puts the release image on an ATA disk (the release gate's USB
transport is not needed for a screenshot), draws the graphical splash after the
driver has started and checked, and serves the support page on `S`.  This tool
runs that chain headlessly, watches the COM1 marker stream for the moment worth
photographing, and copies the `BX_VGA_RGB` framebuffer while it is on screen.
The `BX_VGA_RGB` hook rewrites the dump every ~1 s, so the tool waits for the
frame after the marker and copies it when its size is stable.

Usage (from the repository root, a built release image):

    python tools/capture_banner.py --bochs <bochs.exe> --bios <SeaBIOS> \
        --vgarom <VGABIOS> --image out/Sse42Hv_BootUSB.img \
        --out-dir out/capture --tag splash --mode splash \
        --geom 1024x768x32,0xC0000000 --raw2png <workspace>/tools/raw2png.py

Modes:
    splash  the identity splash (stops there)
    menu    the text menu after the splash
    panel   the support page: presses `s` as soon as the menu is up
    text    the no-GOP/no-VBE fallback: same run with `vga: extension=none`;
            captures the 0x8000 text screen and the support page text

BIOS note: the VBE INT 10h interface used by the boot manager is available
under Bochs's own BIOS (`bios/BIOS-bochs-latest`, which is what the V59
graphics-panic evidence used) and under the target board's AMI BIOS.  The
pinned SeaBIOS used by the release probe answers INT 10h but not VBE 4F00/4F03
in this configuration, so a SeaBIOS run exercises the 80x25 fallback instead
(that is the `text` mode proof).  Use `--bios bios/BIOS-bochs-latest
--bios-addr 0xfffe0000` for the graphical captures.

This is a test/evidence tool, not part of the image build.

SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
SPDX-License-Identifier: BSD-2-Clause-Patent
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import time

MARKER = "SSE42HV-BOOTMENU:"


def read_text(path: str) -> str:
    for _ in range(20):
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as handle:
                return handle.read()
        except OSError:
            time.sleep(0.1)
    return ""


def bochsrc(args) -> str:
    lines = [
        "megs: %d" % args.mem_mb,
        'romimage: file="%s", address=%s' % (args.bios, args.bios_addr),
        'vgaromimage: file="%s"' % args.vgarom,
        "cpu: count=1, model=core2_penryn_t9600, ips=%d" % args.ips,
        "display_library: nogui",
        #
        # PCI makes the Bochs VGA a PCI device, so its VBE linear framebuffer
        # is mapped in the physical address space and BX_VGA_RGB can read it
        # (the no-PCI ISA VGA reports 0xE0000000 through the VBE BIOS but the
        # memory system does not map it; measured: 3 MiB of 0xFF).
        #
        "pci: enabled=1, chipset=i440fx, slot1=pcivga" if not args.no_pci else "pci: enabled=0",
        # extension=none is the text-fallback proof: no VBE mode, no GOP under
        # DUET, so the menu must stay usable in 80x25.
        "vga: extension=%s" % ("none" if args.mode == "text" else "vbe"),
        "fw_cfg: enabled=%d" % (1 if args.uefi else 0),
        "port_e9_hack: enabled=1",
        "ata0: enabled=1, ioaddr1=0x1f0, ioaddr2=0x3f0, irq=14",
        'ata0-master: type=disk, mode=flat, path="%s"' % args.image,
        "ata0-slave: type=none",
        "ata1: enabled=1, ioaddr1=0x170, ioaddr2=0x370, irq=15",
        "ata1-master: type=none",
        "ata1-slave: type=none",
        "boot: disk",
        'com1: enabled=1, mode=file, dev="%s"' % args.com1,
        'com2: enabled=1, mode=file, dev="%s"' % args.com2,
        'log: "%s"' % args.log,
        "panic: action=report",
        "error: action=report",
        "clock: sync=none, time0=local",
    ]
    return "\n".join(lines) + "\n"


def wait_marker(args, patterns, deadline_s):
    """Poll COM1 until one of the regexes matches; return (match, com1)."""
    started = time.time()
    while time.time() - started < deadline_s:
        text = read_text(args.com1)
        for pattern in patterns:
            match = re.search(pattern, text)
            if match:
                return match, text
        time.sleep(0.2)
    return None, read_text(args.com1)


def copy_stable(path: str, expected: int, destination: str):
    """Copy a 1 Hz-rewritten framebuffer once its size has settled."""
    for _ in range(40):
        if not os.path.isfile(path):
            time.sleep(0.2)
            continue
        size_before = os.path.getsize(path)
        time.sleep(0.35)
        size_after = os.path.getsize(path)
        if size_before == size_after and size_before == expected:
            shutil.copyfile(path, destination)
            return True
        time.sleep(0.2)
    if os.path.isfile(path) and os.path.getsize(path) > 0:
        shutil.copyfile(path, destination)
        return True
    return False


def convert(args, raw: str, png: str):
    if not args.raw2png:
        return
    match = re.match(r"(\d+)x(\d+)x(\d+)", args.geom or "")
    if not match:
        print("capture: --raw2png needs --geom WxHxBPP")
        return
    width, height, bpp = (int(value) for value in match.groups())
    subprocess.run(
        [sys.executable, args.raw2png, raw, png, str(width), str(height), str(bpp)],
        check=False,
    )


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--bochs", required=True)
    parser.add_argument("--bios", required=True)
    parser.add_argument("--bios-addr", default="0xfffc0000")
    parser.add_argument("--vgarom", required=True)
    parser.add_argument("--image", required=True, help="the release .img")
    parser.add_argument("--out-dir", required=True)
    parser.add_argument("--tag", default="banner")
    parser.add_argument("--no-pci", action="store_true",
                        help="keep PCI off (the text-fallback run: PCI+DUET does not boot)")
    parser.add_argument("--uefi", action="store_true",
                        help="the image is a UEFI disk and the firmware is OVMF")
    parser.add_argument("--mode", choices=("splash", "menu", "panel", "text"),
                        default="splash")
    parser.add_argument("--geom", default="", help="WxHxBPP,0xLFB for BX_VGA_RGB")
    parser.add_argument("--raw2png", default="", help="workspace tools/raw2png.py")
    parser.add_argument("--seconds", type=int, default=180)
    parser.add_argument("--ips", type=int, default=400000000)
    parser.add_argument("--mem-mb", type=int, default=1024)
    args = parser.parse_args(argv)

    args.image = os.path.abspath(args.image)
    args.out_dir = os.path.abspath(args.out_dir)
    #
    # Bochs refuses to open a disk image while a stale .lock from a killed run
    # is next to it; the release probe removes it for the same reason.
    #
    for path in (args.image + ".lock",):
        try:
            os.remove(path)
        except OSError:
            pass
    os.makedirs(args.out_dir, exist_ok=True)
    args.com1 = os.path.join(args.out_dir, "com1_%s.out" % args.tag)
    args.com2 = os.path.join(args.out_dir, "com2_%s.out" % args.tag)
    args.log = os.path.join(args.out_dir, "bochs_%s.log" % args.tag)
    cfg = os.path.join(args.out_dir, "bochsrc_%s.txt" % args.tag)
    stdout = os.path.join(args.out_dir, "stdout_%s.txt" % args.tag)
    stderr = os.path.join(args.out_dir, "stderr_%s.txt" % args.tag)
    vga_text = os.path.join(args.out_dir, "vga_%s.txt" % args.tag)
    rgb = os.path.join(args.out_dir, "frame_%s.bin" % args.tag)
    png = os.path.join(args.out_dir, "%s_%s.png" % (args.mode, args.tag))
    keys = os.path.join(args.out_dir, "keys_%s.txt" % args.tag)
    for path in (args.com1, args.com2, args.log, vga_text, rgb, png, keys,
                 stdout, stderr):
        try:
            os.remove(path)
        except OSError:
            pass
    open(keys, "w", encoding="ascii").close()

    with open(cfg, "w", encoding="ascii") as handle:
        handle.write(bochsrc(args))

    env = dict(os.environ)
    env["BX_VGA_DUMP"] = vga_text
    env["BX_KEYINJECT"] = keys
    if args.mode != "text" and args.geom:
        match = re.match(r"(\d+)x(\d+)x(\d+)", args.geom)
        if not match:
            return int(bool(sys.stderr.write("capture: bad --geom\n")) or 2)
        width, height, bpp = (int(value) for value in match.groups())
        env["BX_VGA_RGB"] = rgb
        env["BX_VGA_GEOM"] = args.geom
        expected = width * height * (bpp // 8)
    else:
        env.pop("BX_VGA_RGB", None)
        env.pop("BX_VGA_GEOM", None)
        expected = 0

    print("=== capture %s mode=%s image=%s ===" % (args.tag, args.mode,
                                                   os.path.basename(args.image)))
    started = time.time()
    failures = []
    with open(stdout, "w", encoding="utf-8") as out_handle, \
            open(stderr, "w", encoding="utf-8") as err_handle:
        process = subprocess.Popen(
            [args.bochs, "-q", "-f", cfg],
            stdout=out_handle,
            stderr=err_handle,
            env=env,
        )
        try:
            match, _ = wait_marker(
                args, [r"SSE42HV-BOOTMENU: begin"], min(120, args.seconds))
            if not match:
                failures.append("no boot-menu begin marker")

            if args.mode == "splash":
                match, _ = wait_marker(args, [r"SSE42HV-BOOTMENU: splash begin"],
                                       args.seconds)
                if not match:
                    errors = [line for line in read_text(args.com1).splitlines()
                              if "splash skipped" in line or "skipped:" in line]
                    failures.append("no splash: " + (errors[-1] if errors else "unknown"))
                else:
                    time.sleep(1.3)
                    destination = os.path.join(args.out_dir, "splash_%s.bin" % args.tag)
                    if not copy_stable(rgb, expected, destination):
                        failures.append("no BX_VGA_RGB frame")
                    else:
                        time.sleep(0.2)
                        shutil.copyfile(vga_text, os.path.join(
                            args.out_dir, "splash_%s.vga.txt" % args.tag))
                        convert(args, destination, png)
                        print("splash frame: %s (%d B)" % (destination,
                                                           os.path.getsize(destination)))
            elif args.mode == "menu":
                wait_marker(args, [r"SSE42HV-BOOTMENU: splash end",
                                   r"SSE42HV-BOOTMENU: entries="], args.seconds)
                wait_marker(args, [r"SSE42HV-BOOTMENU: entries="], args.seconds)
                time.sleep(1.2)
                destination = os.path.join(args.out_dir, "menu_%s.bin" % args.tag)
                if not copy_stable(rgb, expected, destination):
                    failures.append("no BX_VGA_RGB frame")
                else:
                    convert(args, destination, png)
            else:
                wait_marker(args, [r"SSE42HV-BOOTMENU: entries="], args.seconds)
                with open(keys, "a", encoding="ascii") as handle:
                    handle.write("s")
                if args.mode == "panel":
                    match, _ = wait_marker(
                        args, [r"SSE42HV-BOOTMENU: support begin mode="], args.seconds)
                    if not match:
                        errors = [line for line in read_text(args.com1).splitlines()
                                  if "skipped:" in line]
                        failures.append("no graphical support page: " +
                                        (errors[-1] if errors else "unknown"))
                    else:
                        time.sleep(1.5)
                        destination = os.path.join(args.out_dir, "panel_%s.bin" % args.tag)
                        if not copy_stable(rgb, expected, destination):
                            failures.append("no BX_VGA_RGB frame")
                        else:
                            shutil.copyfile(vga_text, os.path.join(
                                args.out_dir, "panel_%s.vga.txt" % args.tag))
                            convert(args, destination, png)
                else:
                    match, _ = wait_marker(
                        args, [r"SSE42HV-BOOTMENU: support begin text-mode"], args.seconds)
                    if not match:
                        failures.append("no text-mode support page")
                    else:
                        time.sleep(0.4)
                        shutil.copyfile(vga_text, os.path.join(
                            args.out_dir, "text_support_%s.vga.txt" % args.tag))
                        print("text screen: %s" % vga_text)
        finally:
            if process.poll() is None:
                process.kill()
            try:
                process.wait(timeout=15)
            except subprocess.TimeoutExpired:
                pass

    com1 = read_text(args.com1)
    wall = round(time.time() - started, 1)
    print("wall=%ss com1=%d bytes" % (wall, len(com1)))
    for line in com1.splitlines():
        if MARKER in line:
            print("  " + line[:200])
    if failures:
        print("CAPTURE %s: FAIL" % args.tag)
        for failure in failures:
            print("  - " + failure)
        return 1
    print("CAPTURE %s: PASS (%s)" % (args.tag, os.path.basename(png)))
    return 0


if __name__ == "__main__":
    sys.exit(main())

