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


def _read_shared_windows(path: str) -> str:
    """Read a file Bochs is still writing, on Windows.

    Bochs opens the serial capture lazily and denies sharing; a plain
    open()/read()/close() from the probe takes the file exclusively for the
    instant it reads, and if the guest writes in that window Bochs reports
    "Could not open ... to write com1 output" and that capture stays empty
    forever.  CreateFileW with FILE_SHARE_READ|FILE_SHARE_WRITE is the
    read side that never blocks the writer.
    """
    import ctypes
    from ctypes import wintypes

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.CreateFileW.restype = wintypes.HANDLE
    handle = kernel32.CreateFileW(
        path,
        0x80000000,  # GENERIC_READ
        0x00000001 | 0x00000002,  # FILE_SHARE_READ | FILE_SHARE_WRITE
        None,
        3,  # OPEN_EXISTING
        0,
        None,
    )
    if handle == wintypes.HANDLE(-1).value:
        return ""
    try:
        data = bytearray()
        buffer = ctypes.create_string_buffer(1 << 16)
        read = wintypes.DWORD(0)
        while kernel32.ReadFile(handle, buffer, len(buffer), ctypes.byref(read), None):
            if read.value == 0:
                break
            data += buffer.raw[: read.value]
        return data.decode("utf-8", "replace")
    finally:
        kernel32.CloseHandle(handle)


def read_text(path: str) -> str:
    if os.name == "nt":
        return _read_shared_windows(path)

    for _ in range(10):
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as handle:
                return handle.read()
        except OSError:
            time.sleep(0.2)
    return ""


def read_text_now(path: str) -> str:
    """Non-blocking read for the poll loop: the log/serial file may not exist yet."""
    if os.name == "nt":
        return _read_shared_windows(path)

    try:
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
            return handle.read()
    except OSError:
        return ""


# A Bochs built without a USB host controller does not compile in the
# `usb_ohci` bochsrc option at all, so the parser reports it as an unknown
# directive.  With `panic: action=report` it logs the line and keeps running,
# which means "no serial output" alone is not evidence: the *line* is.
USB_REJECTED_RE = re.compile(
    r"usb_(?:uhci|ohci|ehci)[^\n]{0,120}(?:not understood|unknown|not compiled)"
    r"|(?:unknown (?:directive|option)|not compiled in)[^\n]{0,120}usb_(?:uhci|ohci|ehci)"
    r"|USB support:\s*no\b",
    re.IGNORECASE,
)


def tail_lines(text: str, count: int = 20) -> list:
    lines = text.rstrip("\n").splitlines()
    return lines[-count:]


def matching_line(regex, text: str) -> str:
    """The full line the regex matched, for a reason that can be read verbatim."""
    for line in text.splitlines():
        if regex.search(line):
            return line.strip()
    return regex.search(text).group(0).strip()


def usb_lines(text: str, count: int = 20) -> list:
    """The USB-specific lines Bochs wrote, for a failure that names the cause."""
    found = []
    for line in text.splitlines():
        if re.search(r"usb", line, re.IGNORECASE) and line not in found:
            found.append(line)
    return found[-count:]


def bios_address(bios: str) -> str:
    """A ROM image is mapped so that it ends at 4 GiB; derive, never assume."""
    size = os.path.getsize(bios)
    if size & (size - 1) or size < 0x10000:
        raise SystemExit("--bios is %d bytes, not a power-of-two ROM image" % size)
    return "0x%08x" % (0x100000000 - size)


def decode_keys(text: str) -> bytes:
    """--keys with the four escapes the hardware harness needs.

    The Bochs key-injection patch types printable ASCII, Enter (LF/CR), Tab,
    Backspace and Esc.  Anything else is ignored by the emulator, so the probe
    rejects it here instead of a run that silently types nothing.
    """
    out = bytearray()
    index = 0
    while index < len(text):
        char = text[index]
        if char == "\\" and index + 1 < len(text):
            nxt = text[index + 1]
            mapping = {"n": b"\n", "t": b"\t", "e": b"\x1b", "b": b"\x08", "\\": b"\\"}
            if nxt in mapping:
                out += mapping[nxt]
                index += 2
                continue
            raise SystemExit("--keys: unknown escape \\%s" % nxt)
        code = ord(char)
        if not (32 <= code < 127 or char in "\n\r\t"):
            raise SystemExit("--keys: %r cannot be typed by this emulator" % char)
        out += char.encode("ascii")
        index += 1
    return bytes(out)


def build_bochsrc(args) -> str:
    lines = [
        "megs: %d" % args.mem_mb,
        'romimage: file="%s", address=%s' % (os.path.abspath(args.bios), bios_address(args.bios)),
        'vgaromimage: file="%s"' % os.path.abspath(args.vgarom),
        "cpu: count=1, model=core2_penryn_t9600, ips=%d, cpuid_freq=ips" % args.ips,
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
                        help="turn a measured 'this Bochs has no USB controller model' result into "
                             "SKIPPED instead of a failure (for a local host whose Bochs is built without "
                             "one; the CI rig now builds UHCI/OHCI/EHCI and never passes this)")
    #
    # Keyboard injection: the patched Bochs types the bytes appended to
    # BX_KEYINJECT into the guest.  Append them only AFTER a COM1 marker, so the
    # keystrokes land on the screen that is waiting for them (the firmware would
    # swallow anything typed before the menu exists).  Escapes in --keys:
    # \n Enter, \t Tab, \e Esc, \b Backspace, \\ backslash.
    #
    parser.add_argument("--keys", default="",
                        help="bytes to type into the guest after --keys-after matches "
                             "(escapes: \\n \\t \\e \\b \\\\)")
    parser.add_argument("--keys-after", default="SSE42HV-BOOTMENU: begin",
                        help="COM1 marker that gates the key injection")
    parser.add_argument("--keys-delay", type=float, default=1.5,
                        help="seconds to wait after the marker before the first key")
    parser.add_argument("--keys-interval", type=float, default=0.7,
                        help="seconds between injected keys (the firmware's input buffer is small)")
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
    key_file = os.path.join(args.out_dir, "keys_%s.txt" % args.tag)

    for path in (args.com1, args.com2, args.log, vga, stdout, stderr, result_path, key_file):
        try:
            os.remove(path)
        except OSError:
            pass

    #
    # An emulator without the key-injection patch simply ignores BX_KEYINJECT;
    # that is not an error for a run that injects nothing.
    #
    keys = decode_keys(args.keys) if args.keys else b""
    if args.keys:
        with open(key_file, "wb") as handle:
            handle.write(b"")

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
    if keys:
        env["BX_KEYINJECT"] = key_file
    else:
        env.pop("BX_KEYINJECT", None)

    stop = args.stop_on or args.stop_marker
    print("=== bochs %s stick=%s target=%s ===" % (
        args.tag,
        os.path.basename(args.stick) if args.stick else "-",
        os.path.basename(args.target) if args.target else "-",
    ))
    if keys:
        print("keys: %r after %r (delay %.1fs, interval %.1fs)"
              % (keys, args.keys_after, args.keys_delay, args.keys_interval))
    print(open(cfg, "r", encoding="ascii").read())

    started = time.time()
    stop_reason = "timeout"
    keys_sent = 0
    keys_gate_at = None
    keys_next_at = None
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

                #
                # Type the --keys sequence one byte at a time, only after the
                # COM1 marker and with a gap between keys: the firmware's
                # keyboard buffer is small and a whole string appended at once
                # loses the tail (measured with the WinPE key injection).
                #
                if keys and (keys_sent < len(keys)):
                    now = time.time()
                    if keys_gate_at is None and re.search(args.keys_after, capture):
                        keys_gate_at = now + args.keys_delay
                        keys_next_at = keys_gate_at
                        print("keys: gate '%s' seen at %.1fs" % (args.keys_after, now - started))
                    if keys_next_at is not None and now >= keys_next_at:
                        with open(key_file, "ab") as handle:
                            handle.write(keys[keys_sent:keys_sent + 1])
                        keys_sent += 1
                        keys_next_at = now + args.keys_interval
                        print("keys: sent %r (%d/%d)" % (keys[keys_sent - 1:keys_sent], keys_sent, len(keys)))

                if stop and re.search(stop, capture):
                    stop_reason = "stop-marker"
                    time.sleep(1.0)
                    break

                # A Bochs built without OHCI keeps running after the parser
                # rejects the directive (panic: action=report only logs it), so
                # stop on the measured line instead of waiting out the timeout.
                if args.usb and USB_REJECTED_RE.search(read_text_now(args.log) + read_text_now(stderr)):
                    stop_reason = "usb-directive-rejected"
                    break

                if (time.time() - started) > args.boot_deadline and not re.search("SSE42HV-", capture):
                    stop_reason = "boot-deadline"
                    break

                time.sleep(0.25)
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
    stdout_text = read_text(stdout)
    stderr_text = read_text(stderr)
    log_text = read_text(args.log)
    bochs_exit = process.returncode
    emulator_text = stdout_text + "\n" + stderr_text + "\n" + log_text
    usb_rejected = USB_REJECTED_RE.search(emulator_text)

    problems = []
    for pattern in args.require:
        if not re.search(pattern, com1):
            problems.append("COM1 is missing %r" % pattern)
    for pattern in args.forbid:
        if re.search(pattern, com1):
            problems.append("COM1 contains forbidden %r" % pattern)
    if usb_rejected:
        problems.append("the emulator rejected USB: %s" % matching_line(USB_REJECTED_RE, emulator_text))

    #
    # A build of Bochs without a USB controller model rejects the usb_ohci
    # directive; the line above is the measurement.  A host whose Bochs has no
    # model can record that as SKIPPED - but only with --allow-skip, and only
    # on that measured line.  Silence is not evidence: the CI rig builds the
    # model and does not pass --allow-skip, so a silent early exit stays a
    # failure with its exit code and output state.
    #
    skipped = False
    skip_reason = ""
    no_output = args.usb and com1 == "" and not screen.strip()
    if no_output and usb_rejected:
        skipped = True
        skip_reason = (
            "this Bochs build has no USB controller model: the emulator rejected the "
            "usb_ohci directive (%s)" % matching_line(USB_REJECTED_RE, emulator_text)
        )
        problems = []
        if not args.allow_skip:
            problems.append(skip_reason + " - pass --allow-skip to record this as SKIPPED")
    elif no_output:
        problems.append(
            "bochs produced no COM1 and no VGA output (stop=%s, exit code %s); there is no "
            "measured USB-directive rejection, so this is a boot/emulator failure, not a "
            "missing USB model" % (stop_reason, bochs_exit)
        )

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
        "bochs_exit": bochs_exit,
        "com1_bytes": len(com1),
        "com1_lines": com1.count("\n"),
        "skipped": skipped,
        "skip_reason": skip_reason,
        "pass": not problems,
        "problems": problems,
        "required": args.require,
        "forbidden": args.forbid,
        "keys": args.keys,
        "keys_after": args.keys_after if keys else None,
        "keys_sent": keys_sent,
        "usb_evidence": usb_lines(emulator_text),
        "log_tail": tail_lines(log_text),
        "stderr_tail": tail_lines(stderr_text),
    }

    with open(result_path, "w", encoding="utf-8") as handle:
        json.dump(result, handle, indent=2)
        handle.write("\n")

    print("wall=%.1fs stop=%s exit=%s com1=%d bytes" % (
        elapsed, stop_reason, bochs_exit, len(com1)))
    if screen:
        with open(os.path.join(args.out_dir, "screen_%s.txt" % args.tag), "w", encoding="utf-8") as handle:
            handle.write(screen)

    if problems:
        for problem in problems:
            print("PROBE %s: %s" % (args.tag, problem), file=sys.stderr)
        for line in result["usb_evidence"]:
            print("PROBE %s: usb: %s" % (args.tag, line), file=sys.stderr)
        for line in tail_lines(log_text):
            print("PROBE %s: bochs log: %s" % (args.tag, line), file=sys.stderr)
        for line in tail_lines(stderr_text):
            print("PROBE %s: bochs stderr: %s" % (args.tag, line), file=sys.stderr)
        print("PROBE %s: FAIL" % args.tag)
        return 1

    if skipped:
        print("PROBE %s: SKIPPED - %s" % (args.tag, skip_reason))
        return 0

    print("PROBE %s: PASS" % args.tag)
    return 0


if __name__ == "__main__":
    sys.exit(main())
