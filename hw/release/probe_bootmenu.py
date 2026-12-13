#!/usr/bin/env python3
"""Boot the release-candidate boot image as the boot medium, with a payload disk.

This is the arm the boot matrix was missing.  The *bytes* the release gate
publishes (`Sse42Hv_BootUSB.img`: SeaBIOS MBR/VBR -> patched DUET -> the boot
manager -> `Sse42HvDxe.efi`) are the **BIOS boot disk**.  A second ATA disk
carries the payload the boot manager is supposed to find, enumerate, select
(the 10 s timeout is enough: no key injection is needed) and `LoadImage` +
`StartImage`:

  * `--mode linux` - `\\EFI\\BOOT\\BOOTX64.EFI` on the payload disk is
    `harness/SelfTest.efi`, the same CI loader the OVMF Linux arms use.  It
    reads the `'SSE4'` container (kernel + initrd) through the emulator's
    `BX_LOADFILE` test hook, calls `ExitBootServices` - where the hypervisor,
    already loaded by the boot menu, *must* VMLAUNCH the BSP - and enters the
    kernel through the x86 boot protocol;
  * `--mode winpe` - the payload disk is the WinPE media the `winpe` workflow
    assembles in its own job (never uploaded): `\\EFI\\BOOT\\BOOTX64.EFI` is
    the Windows Boot Manager.  The boot manager is started by this project's
    menu, so the Windows OS loader's own `ExitBootServices` is the only thing
    that can fire the deferred VMLAUNCH.

Ordering fact this arm exists to prove: the driver is loaded by the *menu*, not
by firmware BDS, so no firmware calls `ExitBootServices` for it.  The
`exit-summary why=ebs` line on COM2 can only come from the payload's own
`ExitBootServices`.  If the menu, the enumeration, the handoff or the VMLAUNCH
fails, the arm names the step that failed in a public annotation.

Both serial ports are captured: COM1 carries the boot manager's
`SSE42HV-BOOTMENU:` marker stream, the loader/selftest and the kernel console;
COM2 carries DUET's console echo and the driver's debug log.

The VGA text screen is always captured (`BX_VGA_DUMP`).  A framebuffer capture
(`BX_VGA_RGB` + `BX_VGA_GEOM`) is taken when `--vga-geom` is given, converted to
PNG with `tools/raw2png.py` - that is how the WinPE console screenshot is
published.  In a text-mode menu run the RGB hook has nothing to read, which is
why the text dump is the menu's own evidence.

This script never asserts a boot it did not observe: every `--require` is a
regex on the capture and a missing marker is a failure.

SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
SPDX-License-Identifier: BSD-2-Clause-Patent
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time

BOOTMENU_MARKER = "SSE42HV-BOOTMENU:"


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def read_text(path):
    """Read a capture that Bochs still has open for writing.

    Bochs' serial device opens the capture lazily and flushes every byte, but
    it keeps the handle open until the process exits.  On Windows a naive
    open() is denied while the writer holds the handle, so retry and fall back
    to a shared open.
    """
    for _ in range(6):
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as handle:
                return handle.read()
        except OSError:
            try:
                fd = os.open(path, os.O_RDONLY)
                try:
                    with os.fdopen(fd, "r", encoding="utf-8", errors="replace") as handle:
                        return handle.read()
                except Exception:
                    os.close(fd)
            except OSError:
                pass
            time.sleep(0.2)
    return ""


def build_bochsrc(args):
    lines = [
        "megs: %d" % args.mem_mb,
        'romimage: file="%s", address=%s' % (args.bios, args.bios_addr),
        'vgaromimage: file="%s"' % args.vgarom,
        "cpu: count=%d, model=core2_penryn_t9600, ips=%d" % (args.cpus, args.ips),
        "display_library: nogui",
        "vga: extension=vbe",
        # DUET is a legacy-BIOS firmware: no fw_cfg, no ACPI tables of its own
        # (the driver's S3 policy pass reports it refused, which is correct).
        "fw_cfg: enabled=0",
        "port_e9_hack: enabled=1",
        "ata0: enabled=1, ioaddr1=0x1f0, ioaddr2=0x3f0, irq=14",
        "ata1: enabled=1, ioaddr1=0x170, ioaddr2=0x370, irq=15",
        # The release-candidate image is the BIOS boot disk (drive 0x80).
        'ata0-master: type=disk, mode=flat, path="%s"' % args.rc_image,
        "ata0-slave: type=none",
        # The payload the boot manager must enumerate.  It has to be on the
        # secondary channel: measured, DUET's AtaBus exposes the primary
        # master and the secondary master, not the primary slave, and the
        # primary master is the boot disk itself.
        'ata1-master: type=disk, mode=flat, path="%s"' % args.payload_image,
        "ata1-slave: type=none",
        # No USB lines at all.  This arm boots the image through SeaBIOS as an
        # ATA disk; the image's USB path is the release gate's arm.  Writing
        # "usb_ohci: enabled=0" would be fatal on a Bochs built without USB
        # (the directive does not exist and the bochsrc parser panics), which
        # is exactly the build the Linux rig uses.
        "boot: disk",
        'com1: enabled=1, mode=file, dev="%s"' % args.com1,
        'com2: enabled=1, mode=file, dev="%s"' % args.com2,
        'log: "%s"' % args.log,
        "panic: action=report",
        "error: action=report",
        "clock: sync=none, time0=local",
    ]
    return "\n".join(lines) + "\n"


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--bochs", required=True)
    parser.add_argument("--bios", required=True, help="SeaBIOS rom image")
    parser.add_argument("--bios-addr", default="",
                        help="romimage address; default 4 GiB - ROM size")
    parser.add_argument("--vgarom", required=True)
    parser.add_argument("--rc-image", required=True,
                        help="the release-candidate boot image (BIOS boot disk)")
    parser.add_argument("--payload-image", required=True,
                        help="second disk carrying \\EFI\\BOOT\\BOOTX64.EFI")
    parser.add_argument("--payload-layout", default="",
                        help="layout JSON from mk_payload_disk.py (provenance)")
    parser.add_argument("--container", default="",
                        help="'SSE4' container exported as BX_LOADFILE (linux mode)")
    parser.add_argument("--mode", choices=("linux", "winpe"), default="linux")
    parser.add_argument("--cpus", type=int, default=1)
    parser.add_argument("--mem-mb", type=int, default=1024)
    parser.add_argument("--ips", type=int, default=1000000000)
    parser.add_argument("--seconds", type=int, default=900, help="hard timeout")
    parser.add_argument("--boot-deadline", type=int, default=240,
                        help="fail fast if no SSE42HV-BOOTMENU marker by then")
    parser.add_argument("--stop-marker", default="",
                        help="regex that ends the boot early (COM1 or COM2)")
    parser.add_argument("--out-dir", required=True)
    parser.add_argument("--tag", default="bootmenu")
    parser.add_argument("--require", action="append", default=[],
                        help="regex that must appear in COM1")
    parser.add_argument("--require-com2", action="append", default=[],
                        help="regex that must appear in COM2")
    parser.add_argument("--forbid", action="append", default=[],
                        help="regex that must NOT appear in COM1 or COM2")
    parser.add_argument("--vga-geom", default="",
                        help="framebuffer geometry, e.g. 1280x800x32,0xC0000000")
    parser.add_argument("--vga-rgb", default="",
                        help="raw framebuffer capture path (default out-dir/frame_<tag>.bin)")
    parser.add_argument("--png", default="", help="PNG to write from the RGB capture")
    parser.add_argument("--raw2png", default="", help="tools/raw2png.py path")
    args = parser.parse_args(argv)

    if args.mode == "linux" and not args.container:
        raise SystemExit("--mode linux needs --container (the kernel/initrd container)")
    for name in ("rc_image", "payload_image", "bochs", "bios", "vgarom"):
        value = getattr(args, name)
        if not os.path.isfile(value):
            raise SystemExit("missing %s: %s" % (name.replace("_", " "), value))
    if args.container and not os.path.isfile(args.container):
        raise SystemExit("missing container: " + args.container)

    if os.path.abspath(args.rc_image) == os.path.abspath(args.payload_image):
        raise SystemExit("the payload disk is the boot image itself - not a second disk")

    args.rc_image = os.path.abspath(args.rc_image)
    args.payload_image = os.path.abspath(args.payload_image)
    args.bios = os.path.abspath(args.bios)
    args.vgarom = os.path.abspath(args.vgarom)
    args.bochs = os.path.abspath(args.bochs)

    bios_bytes = os.path.getsize(args.bios)
    if args.bios_addr:
        bios_addr = args.bios_addr
    else:
        if bios_bytes & (bios_bytes - 1) or bios_bytes < 0x10000:
            raise SystemExit("--bios %r is %d bytes, not a power-of-two ROM" % (args.bios, bios_bytes))
        bios_addr = "0x%08x" % (0x100000000 - bios_bytes)
    args.bios_addr = bios_addr

    os.makedirs(args.out_dir, exist_ok=True)
    args.com1 = os.path.join(args.out_dir, "com1_%s.out" % args.tag)
    args.com2 = os.path.join(args.out_dir, "com2_%s.out" % args.tag)
    args.log = os.path.join(args.out_dir, "bochs_%s.log" % args.tag)
    vga_text = os.path.join(args.out_dir, "vga_%s.txt" % args.tag)
    cfg = os.path.join(args.out_dir, "bochsrc_%s.txt" % args.tag)
    stdout = os.path.join(args.out_dir, "stdout_%s.txt" % args.tag)
    stderr = os.path.join(args.out_dir, "stderr_%s.txt" % args.tag)
    if not args.vga_rgb:
        args.vga_rgb = os.path.join(args.out_dir, "frame_%s.bin" % args.tag)
    if not args.png:
        args.png = os.path.join(args.out_dir, "frame_%s.png" % args.tag)

    for path in (args.com1, args.com2, args.log, vga_text, args.vga_rgb,
                 args.png, cfg, stdout, stderr):
        try:
            os.remove(path)
        except OSError:
            pass
    for image in (args.rc_image, args.payload_image):
        for suffix in (".lock",):
            try:
                os.remove(image + suffix)
            except OSError:
                pass

    with open(cfg, "w", encoding="ascii") as handle:
        handle.write(build_bochsrc(args))

    env = dict(os.environ)
    env["BX_VGA_DUMP"] = vga_text
    if args.vga_geom:
        env["BX_VGA_RGB"] = args.vga_rgb
        env["BX_VGA_GEOM"] = args.vga_geom
    else:
        env.pop("BX_VGA_RGB", None)
        env.pop("BX_VGA_GEOM", None)
    if args.container:
        env["BX_LOADFILE"] = os.path.abspath(args.container)
    else:
        env.pop("BX_LOADFILE", None)

    print("=== probe_bootmenu %s mode=%s ===" % (args.tag, args.mode))
    print("boot image : %s  (%d bytes sha256=%s)"
          % (os.path.basename(args.rc_image), os.path.getsize(args.rc_image),
             sha256(args.rc_image)))
    print("payload    : %s  (%d bytes sha256=%s)"
          % (os.path.basename(args.payload_image), os.path.getsize(args.payload_image),
             sha256(args.payload_image)))
    if args.container:
        print("container  : %s  (%d bytes sha256=%s)"
              % (os.path.basename(args.container), os.path.getsize(args.container),
                 sha256(args.container)))
    print(open(cfg, "r", encoding="ascii").read())

    started = time.time()
    best_screen = ""
    best_score = -1
    stop_reason = "timeout"
    # When each required marker first appeared.  The arm's cost is dominated by
    # this probe's budget and it stops on a timeout, so the number a reviewer
    # needs is "the last required marker arrived at t", which the log did not
    # carry before: it only said stop=timeout.  Recorded for every --require and
    # --require-com2 pattern (no assertion is added or weakened: the same
    # patterns are still checked against the final captures below).
    marker_times = {}
    required = [("com1", p) for p in args.require] + [("com2", p) for p in args.require_com2]
    with open(stdout, "w", encoding="utf-8") as out_handle, open(stderr, "w", encoding="utf-8") as err_handle:
        process = subprocess.Popen([args.bochs, "-q", "-unlock", "-f", cfg],
                                   stdout=out_handle, stderr=err_handle, env=env)
        try:
            while time.time() - started < args.seconds:
                if process.poll() is not None:
                    stop_reason = "process-exited"
                    break
                com1_now = read_text(args.com1)
                com2_now = read_text(args.com2)
                elapsed = round(time.time() - started, 1)
                for channel, pattern in required:
                    if pattern in marker_times:
                        continue
                    haystack = com1_now if channel == "com1" else com2_now
                    if re.search(pattern, haystack):
                        marker_times[pattern] = elapsed
                snapshot = read_text(vga_text)
                if snapshot and not args.vga_geom:
                    score = sum(1 for ch in snapshot if ch not in (" ", "\n", "\r", "\0"))
                    if score > best_score:
                        best_score = score
                        best_screen = snapshot
                if args.stop_marker and (re.search(args.stop_marker, com1_now)
                                         or re.search(args.stop_marker, com2_now)):
                    stop_reason = "stop-marker"
                    # The screen is repainted while the guest settles; give the
                    # framebuffer hook (1 Hz) one more chance to write the
                    # frame the arm is about to publish.
                    time.sleep(2.0)
                    break
                if (args.boot_deadline and (time.time() - started) >= args.boot_deadline
                        and BOOTMENU_MARKER not in com1_now and BOOTMENU_MARKER not in com2_now):
                    stop_reason = "no-boot-marker"
                    break
                time.sleep(0.5)
        finally:
            if process.poll() is None:
                process.kill()
            try:
                process.wait(timeout=20)
            except subprocess.TimeoutExpired:
                pass

    wall = round(time.time() - started, 1)
    com1 = read_text(args.com1)
    com2 = read_text(args.com2)
    log = read_text(args.log)

    # The text screen: keep the most informative snapshot when the RGB hook is
    # off, otherwise the live file is what the menu last painted.
    if not args.vga_geom:
        screen = read_text(vga_text)
        if best_score > 0 and len(best_screen) >= len(screen):
            screen = best_screen
        if screen:
            with open(os.path.join(args.out_dir, "vga_best_%s.txt" % args.tag),
                      "w", encoding="ascii", errors="replace") as handle:
                handle.write(screen)
    else:
        screen = ""

    png_made = ""
    rgb_bytes = 0
    if args.vga_geom and os.path.isfile(args.vga_rgb):
        rgb_bytes = os.path.getsize(args.vga_rgb)
        # BX_VGA_RGB rewrites the file every ~1 s; a copy made while it is
        # being written can be short.  Take a stable copy.
        stable = args.vga_rgb + ".stable"
        for _ in range(20):
            before = os.path.getsize(args.vga_rgb)
            time.sleep(0.3)
            after = os.path.getsize(args.vga_rgb)
            if before == after and before > 0:
                shutil.copyfile(args.vga_rgb, stable)
                break
        else:
            shutil.copyfile(args.vga_rgb, stable)
        try:
            m = re.match(r"(\d+)x(\d+)x(\d+)", args.vga_geom)
            if not m:
                raise ValueError(args.vga_geom)
            width, height, bpp = m.group(1), m.group(2), m.group(3)
            raw2png = args.raw2png or os.path.join(
                os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools", "raw2png.py")
            subprocess.check_call([sys.executable, os.path.abspath(raw2png),
                                   stable, args.png, width, height, bpp])
            png_made = args.png
            print("framebuffer: %s (%d bytes) -> %s (%dx%dx%s)"
                  % (os.path.basename(stable), rgb_bytes, os.path.basename(args.png),
                     width, height, bpp))
        except Exception as exc:  # noqa: BLE001 - reporting, not control flow
            print("framebuffer conversion failed: %s" % exc)
        finally:
            try:
                os.remove(stable)
            except OSError:
                pass

    failures = []
    if stop_reason == "process-exited" and process.returncode not in (0, None):
        failures.append("bochs exited with %r before the stop marker" % process.returncode)
    if stop_reason == "no-boot-marker":
        tail = " / ".join(line for line in com1.splitlines() if line.strip())[-400:]
        failures.append(
            "no %s marker within %d s: SeaBIOS never booted the release image "
            "(bios %s, %d bytes, romimage %s); COM1 %d bytes%s"
            % (BOOTMENU_MARKER, args.boot_deadline, os.path.basename(args.bios),
               bios_bytes, args.bios_addr, len(com1),
               (": " + repr(tail)) if tail else " (nothing)"))
    if BOOTMENU_MARKER not in com1 and BOOTMENU_MARKER not in com2:
        failures.append("the boot manager never printed its SSE42HV-BOOTMENU: marker stream")
    for pattern in args.require:
        if not re.search(pattern, com1):
            failures.append("COM1 is missing required %r" % pattern)
    for pattern in args.require_com2:
        if not re.search(pattern, com2):
            failures.append("COM2 is missing required %r" % pattern)
    for pattern in args.forbid:
        if re.search(pattern, com1):
            failures.append("COM1 contains forbidden %r" % pattern)
        if re.search(pattern, com2):
            failures.append("COM2 contains forbidden %r" % pattern)
    if re.search(r">>PANIC<<", log):
        for line in log.splitlines():
            if ">>PANIC<<" in line:
                failures.append("bochs log: " + line.strip())
    if args.vga_geom and png_made:
        if rgb_bytes < 1024:
            failures.append("the framebuffer capture is only %d bytes - no VBE mode was set"
                            % rgb_bytes)

    markers = [line for line in com1.splitlines() if BOOTMENU_MARKER in line]
    payload_layout = None
    if args.payload_layout and os.path.isfile(args.payload_layout):
        try:
            with open(args.payload_layout, "r", encoding="utf-8") as handle:
                payload_layout = json.load(handle)
        except (OSError, ValueError) as exc:
            failures.append("the payload layout JSON could not be read: %s" % exc)
    if payload_layout is not None:
        actual = sha256(args.payload_image)
        if payload_layout.get("image_sha256") and payload_layout["image_sha256"] != actual:
            failures.append(
                "the payload disk is not the one mk_payload_disk.py wrote: layout "
                "sha256 %s, file sha256 %s" % (payload_layout["image_sha256"], actual))
    result = {
        "tag": args.tag,
        "mode": args.mode,
        "rc_image": args.rc_image,
        "rc_image_bytes": os.path.getsize(args.rc_image),
        "rc_image_sha256": sha256(args.rc_image),
        "payload_image": args.payload_image,
        "payload_image_bytes": os.path.getsize(args.payload_image),
        "payload_image_sha256": sha256(args.payload_image),
        "payload_layout": payload_layout,
        "container": os.path.abspath(args.container) if args.container else None,
        "bochs": args.bochs,
        "bios": args.bios,
        "bios_bytes": bios_bytes,
        "bios_sha256": sha256(args.bios),
        "bios_addr": args.bios_addr,
        "cpus": args.cpus,
        "mem_mb": args.mem_mb,
        "vga_geom": args.vga_geom or None,
        "framebuffer_bytes": rgb_bytes,
        "png": png_made or None,
        "bochsrc": cfg,
        "wall_s": wall,
        "stop_reason": stop_reason,
        "marker_times_s": marker_times,
        "required_markers_complete_s": (max(marker_times.values()) if marker_times else None),
        "com1_bytes": len(com1),
        "com2_bytes": len(com2),
        "markers": markers,
        "failures": failures,
        "pass": not failures,
    }
    with open(os.path.join(args.out_dir, "RESULT_%s.json" % args.tag),
              "w", encoding="utf-8") as handle:
        json.dump(result, handle, indent=2)
        handle.write("\n")

    print("--- %d boot-menu markers ---" % len(markers))
    for line in markers[:40]:
        print("  " + line)
    print("--- COM2 tail ---")
    for line in com2.splitlines()[-15:]:
        print("  " + line.replace("\0", ""))
    print("wall=%ss stop=%s com1=%d bytes com2=%d bytes"
          % (wall, stop_reason, len(com1), len(com2)))
    if marker_times:
        complete = max(marker_times.values())
        print("required markers complete at %ss (budget %ss, %ss after the last one)"
              % (complete, args.seconds, round(args.seconds - complete, 1)))
        for pattern, when in sorted(marker_times.items(), key=lambda kv: kv[1]):
            print("  +%7.1fs  %s" % (when, pattern))
    else:
        print("required markers: none matched")

    if failures:
        print("PROBE %s: FAIL" % args.tag)
        for failure in failures:
            print("  - " + failure)

        def annotate(title, message):
            text = re.sub(r"[\r\n]+", " ", message)[:1800]
            print("::error title=%s::%s" % (title, text))

        annotate("BOOTMENU %s FAIL" % args.tag, " | ".join(failures))
        tail = [line for line in com1.splitlines() if line.strip()][-4:]
        if tail:
            annotate("BOOTMENU %s COM1 tail" % args.tag, " / ".join(tail))
        else:
            annotate("BOOTMENU %s COM1 tail" % args.tag,
                     "COM1 is empty (%d bytes); BIOS=%s %d bytes at %s"
                     % (len(com1), os.path.basename(args.bios), bios_bytes, args.bios_addr))
        return 1

    print("PROBE %s: PASS" % args.tag)
    return 0


if __name__ == "__main__":
    sys.exit(main())
