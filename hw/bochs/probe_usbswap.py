#!/usr/bin/env python3
r"""Measure what the boot menu's DEEP rescan sees after a USB disk's backing file
is swapped while the guest is running.

This is the experiment behind the harness's ``usbswap`` debugger command
(hw/bochs/patches/0007, documented in hw/bochs/README.md).  It is the one thing
a scripted boot could not do before: replace the contents of an
already-enumerated USB disk and then ask the menu what it can see.

The menu's R/Esc rescan used to re-run ``OpenVolumes()`` only: it re-read the
block device (the label followed the new image) but the firmware's mounted FAT
volume kept the root directory it read at mount time, so the entry list stayed
stale.  The rescan is now DEEP, in two ordered halves:

  1. ``ConnectAllDrivers()`` - ``ConnectController(handle, NULL, NULL, TRUE)``
     on every handle, what BDS does as "connect all".  This is the half that can
     bind a driver to a device the firmware had not enumerated (a hot-plugged
     port, firmware permitting).
  2. ``RemountVolumes()`` - ``DisconnectController()`` then
     ``ConnectController()`` on every block-backed volume, so EnhancedFatDxe's
     ``Stop()`` frees the cached ``FAT_VOLUME`` and ``Start()`` mounts it again
     from the medium.  This is the half that fixes same-device-new-contents.

The probe:

  1. boots the boot-menu image as an OHCI USB mass-storage disk
     (``usb_ohci`` + ``proto:bbb``, the transport of the green
     ``bootmenu-gpt`` USB arm) and waits for the menu's own marker stream to
     report the initial volume and entry list;
  2. stops the guest with the patch's ``BX_DBG_BREAK`` file trigger, which is
     portable (it needs neither SIGINT nor a console);
  3. sends ``usbswap <port> <other image>`` over the remote debugger channel
     and requires the reply to say the medium was replaced, so a failed swap
     cannot be mistaken for a rescan result.  If the controller has a bulk
     transfer in flight the command *queues* the request instead of swapping
     (the deferred packet's DMA buffer lives in the SCSI device a swap would
     destroy, and the debugger owns the CPU so the transfer cannot finish
     here): the probe then resumes the guest, waits for the menu's bypass scan
     to finish, breaks again and retries, at most ``--usbswap-retries`` times.
     That bound is the wait, and every retry is reported;
  4. resumes, presses ``r`` through ``BX_KEYINJECT`` and splits the COM1 marker
     stream at each ``rescan requested``.  By default it presses ``r`` twice:
     one pass is the contract, and the second pass shows it is bounded and
     repeatable;
  5. optionally presses Enter and requires the swapped-in payload to start,
     which proves the menu can still ``LoadImage()`` from the volume it just
     tore down and re-mounted - i.e. that re-mounting the BOOT volume is safe;
  6. compares the volume labels and entry lists before and after the rescan,
     checks the menu's own ``rescan remount`` / ``rescan connect-all`` /
     ``rescan done`` evidence, and reports exactly one verdict:

        deep-rescan     the label followed the new medium, the entry list
                        followed it, and the COM1 stream shows a successful
                        connect-all + remount with no refusal and no failure
        new-content     label and entries followed, but no remount evidence:
                        something re-read the file system without our mechanism
                        (diagnosable regression of the mechanism, not the goal)
        label-only      the old behaviour: the block device was re-read, the
                        mounted FAT volume was not
        remount-no-entries  the remount ran but the entry list did not follow
        entries-only    the entry list changed without the label or a remount
        old-content     neither followed
        volume-gone     the volume disappeared from the handle database
        no-rescan       the rescan marker never appeared

Exit code 0 only when the measured verdict is ``--expect`` (and the swap itself
succeeded); everything measured is written to ``RESULT_<tag>.json`` either way.
A run with ``--expect label-only`` on the deep-rescan build FAILS, by design:
that is how the harness proves the stale-entry behaviour is gone.

Usage:
    python3 hw/bochs/probe_usbswap.py --bochs bochs/bochs \
        --bios bochs/bios/SeaBIOS/bios.bin-1.16.0 \
        --vgarom bochs/bios/VGABIOS-lgpl/VGABIOS-lgpl-latest.bin \
        --image-a stick-a.img --label-a SSE42HV \
        --image-b stick-b.img --label-b SWAP2 \
        --out-dir out/usbswap --tag usbswap --expect deep \
        --new-entry '\shellx64.efi' --boot-entry

SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
SPDX-License-Identifier: BSD-2-Clause-Patent
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import socket
import subprocess
import sys
import threading
import time

BOOTMENU = "SSE42HV-BOOTMENU:"
PROMPT = re.compile(r"<bochs:\d+> ")

#: How many usbswap attempts the arm makes when the command reports that the
#: controller has a bulk transfer in flight.  Each attempt resumes the guest,
#: waits for the menu's own bypass scan to finish, and breaks again; the bound
#: is what turns "retry when the guest is idle" into a terminating arm.
USB_SWAP_RETRIES = 8

# The initial enumeration marker (no " after rescan" suffix): EnumerateEntries()
# has finished and RunMenu() is about to start its countdown.  At this point
# the menu has listed the volume/entries and the guest is idle, so the swap is
# safe and the 10 s countdown has not started yet.
READY_RE = re.compile(r"SSE42HV-BOOTMENU: entries=(\d+)\r?\n")
RESCAN_RE = re.compile(r"SSE42HV-BOOTMENU: rescan requested")
ENTRIES_AFTER_RE = re.compile(r"SSE42HV-BOOTMENU: entries=(\d+) after rescan")

#
# The menu's own evidence for the deep rescan, one line per volume plus two
# summary lines.  `%r` renders an EFI_STATUS as its symbolic name ("Success",
# "Access Denied", "Already Started", ...), and a FAT label may contain spaces
# ("SSE42HV hd0p1"), so the release field is anchored on " disconnect=".
#
CONNECT_ALL_RE = re.compile(
    r"rescan connect-all handles=(\d+) bound=(\d+) already=(\d+) "
    r"nodriver=(\d+) failed=(\d+)")
REMOUNT_RE = re.compile(
    r"rescan remount (\d+) label=(.+?) disconnect=(.+?) connect=([^\r\n]+?)\s*$",
    re.M)
REMOUNT_REFUSED_RE = re.compile(r"rescan remount (\d+) label=(.+?) refused")
RESCAN_DONE_RE = re.compile(
    r"rescan done volumes=(\d+) remounted=(\d+) refused=(\d+) failed=(\d+)")

VOLUME_RE = re.compile(r"SSE42HV-BOOTMENU: volume (\d+) label=(.+?) bytes=(\d+)")
ENTRY_RE = re.compile(
    r"SSE42HV-BOOTMENU: entry (\d+) volume=(.+?) path=(\S+) what=(.+?)\s*$")


def sha256_of(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def read_text(path):
    """Read a capture Bochs may still have open for writing."""
    for _ in range(6):
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as handle:
                return handle.read()
        except OSError:
            time.sleep(0.2)
    return ""


def bios_address(path):
    size = os.path.getsize(path)
    if size & (size - 1) or size < 0x10000:
        raise SystemExit("--bios is %d bytes, not a power-of-two ROM image" % size)
    return "0x%08x" % (0x100000000 - size)


def build_bochsrc(args):
    lines = [
        "megs: %d" % args.mem_mb,
        'romimage: file="%s", address=%s' % (os.path.abspath(args.bios),
                                             bios_address(args.bios)),
        'vgaromimage: file="%s"' % os.path.abspath(args.vgarom),
        "cpu: count=1, model=core2_penryn_t9600, ips=%d" % args.ips,
        "display_library: nogui",
        "vga: extension=vbe",
        "fw_cfg: enabled=0",
        "port_e9_hack: enabled=1",
        args.pci,
        "ata0: enabled=1, ioaddr1=0x1f0, ioaddr2=0x3f0, irq=14",
        "ata1: enabled=1, ioaddr1=0x170, ioaddr2=0x370, irq=15",
        # No ATA disk at all: the only bootable device is the emulated stick,
        # so a passing run cannot be the ATA path in disguise (same rule as
        # hw/install/probe_gptboot.py --usb and the release gate).
        "ata0-master: type=none",
        "ata0-slave: type=none",
        "ata1-master: type=none",
        "ata1-slave: type=none",
        # Patch 0007's command is transport-independent, but the experiment is
        # the board's path: an OHCI mass-storage device on port N.
        "usb_ohci: enabled=1",
        'usb_ohci: port%d=disk, options%d="path:%s, proto:bbb"'
        % (args.port, args.port, os.path.abspath(args.image_a)),
        "boot: cdrom, disk, floppy",
        'com1: enabled=1, mode=file, dev="%s"' % args.com1,
        'com2: enabled=1, mode=file, dev="%s"' % args.com2,
        'log: "%s"' % args.log,
        "panic: action=report",
        "error: action=report",
        "clock: sync=none, time0=local",
    ]
    return "\n".join(lines) + "\n"


class DbChannel:
    """The patched debugger channel: a Unix socket on POSIX, a named pipe on
    Windows.

    The channel is used strictly request/response and every read is blocking.
    That is deliberate: Python's raw file object cannot be read and written
    concurrently on a Win32 named pipe (a write from a second thread blocks
    until the first reader returns), so this client never has a reader thread.
    A read that the emulator never satisfies is bounded by killing Bochs, which
    turns the pipe into EOF; the caller passes the kill callable."""

    def __init__(self, path, timeout=30.0):
        self.path = path
        # Select the transport by the endpoint, not by os.name: this is what
        # Bochs does (a Win32 pipe name vs a POSIX socket path), and it lets a
        # POSIX socket be exercised on a Windows host.
        self.is_pipe = path.startswith("\\\\.\\pipe\\")
        if self.is_pipe and os.name != "nt":
            raise SystemExit("a Win32 pipe path is not usable on this host: %s" % path)
        self.f = self._connect(path, timeout)

    def _connect(self, path, timeout):
        deadline = time.time() + timeout
        last = None
        while time.time() < deadline:
            try:
                if self.is_pipe:
                    return open(path, "r+b", buffering=0)
                sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                sock.settimeout(10.0)
                sock.connect(path)
                # Blocking reads from here on: the caller bounds them with the
                # watchdog timer, not with a socket timeout that would turn a
                # slow break-in into a spurious end of stream.
                sock.settimeout(None)
                return sock
            except OSError as exc:
                last = exc
                time.sleep(0.1)
        raise SystemExit("cannot connect to the debugger channel %s: %s"
                         % (path, last))

    def _recv(self, count):
        if self.is_pipe:
            return self.f.read(count)
        return self.f.recv(count)

    def send(self, text):
        data = text.encode("ascii") + b"\n"
        if self.is_pipe:
            self.f.write(data)
            self.f.flush()
        else:
            self.f.sendall(data)

    def read_until(self, pattern, timeout, killer=None):
        """Blocking read until ``pattern`` matches; returns (match, text)."""
        rx = pattern if hasattr(pattern, "search") else re.compile(pattern)
        started = time.time()
        timer = None
        if killer is not None:
            timer = threading.Timer(timeout, killer)
            timer.daemon = True
            timer.start()
        data = b""
        try:
            while True:
                match = rx.search(data.decode("utf-8", "replace"))
                if match:
                    return match, data.decode("utf-8", "replace")
                if time.time() > started + timeout:
                    break
                try:
                    chunk = self._recv(1)
                except OSError:
                    break
                if not chunk:
                    break
                data += chunk
        finally:
            if timer is not None:
                timer.cancel()
        return None, data.decode("utf-8", "replace")

    def close(self):
        try:
            self.f.close()
        except OSError:
            pass


def append_bytes(path, data):
    with open(path, "ab") as handle:
        handle.write(data)
        handle.flush()
        os.fsync(handle.fileno())


def say(message):
    """Progress on stdout with a flush: the CI log is the only live view."""
    print("[probe] " + message, flush=True)


def parse_volumes(text):
    return [(int(m.group(1)), m.group(2).strip(), int(m.group(3)))
            for m in VOLUME_RE.finditer(text)]


def parse_entries(text):
    found = []
    for line in text.splitlines():
        match = ENTRY_RE.search(line)
        if match:
            found.append((int(match.group(1)), match.group(2).strip(),
                          match.group(3), match.group(4).strip()))
    return found


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--bochs", required=True)
    parser.add_argument("--bios", required=True, help="SeaBIOS rom image")
    parser.add_argument("--vgarom", required=True)
    parser.add_argument("--image-a", required=True,
                        help="image attached at power-on (the 'stick')")
    parser.add_argument("--image-b", required=True,
                        help="image swapped in while the guest runs")
    parser.add_argument("--label-a", required=True,
                        help="volume label the menu must report before the swap")
    parser.add_argument("--label-b", required=True,
                        help="volume label of the image swapped in")
    parser.add_argument("--old-entry", default="",
                        help="path that exists ONLY on image A (the power-on medium)")
    parser.add_argument("--new-entry", default="",
                        help="path that exists ONLY on image B (the swapped-in medium)")
    parser.add_argument("--expect", choices=("deep", "new", "label-only", "old", "gone", "any"),
                        default="deep",
                        help="measured verdict this arm asserts.  'deep' (the default and "
                             "the shipped behaviour) requires the label AND the entry list to "
                             "follow the new medium together with a successful connect-all + "
                             "remount and no refusal/failure; 'label-only' is the OLD measured "
                             "behaviour (block device re-read, mounted FAT volume stale) and "
                             "must now FAIL - that is the regression proof in the other "
                             "direction.")
    parser.add_argument("--rescans", type=int, default=2,
                        help="how many times to press r; two shows the pass is bounded and "
                             "repeatable (one pass per key, never a loop)")
    parser.add_argument("--boot-entry", action="store_true",
                        help="after the rescan(s), press Enter and require --boot-marker: "
                             "proves LoadImage() still works from the volume the rescan "
                             "tore down and re-mounted (the boot-volume case)")
    parser.add_argument("--boot-marker", default="SSE42HV-PROBE-PAYLOAD: started",
                        help="marker the entry booted after the rescan must print")
    parser.add_argument("--port", type=int, default=1)
    parser.add_argument("--usbswap-retries", type=int, default=USB_SWAP_RETRIES,
                        help="bounded attempts when usbswap reports an in-flight "
                             "bulk transfer (default %(default)s)")
    parser.add_argument("--bypass-timeout", type=int, default=60,
                        help="seconds to wait for the menu's bypass scan to finish "
                             "before breaking the guest (the scan reads through the "
                             "USB transport; breaking mid-read and swapping the "
                             "medium hung the resumed read - default %(default)s)")
    parser.add_argument("--pci", default="pci: enabled=1, chipset=i440fx, slot1=pcivga",
                        help="verbatim PCI line (the bootmenu-gpt USB arm's topology)")
    parser.add_argument("--seconds", type=int, default=300, help="hard timeout")
    parser.add_argument("--boot-deadline", type=int, default=120,
                        help="fail fast when the menu's initial entry list is not ready")
    parser.add_argument("--mem-mb", type=int, default=1024)
    parser.add_argument("--ips", type=int, default=200000000)
    parser.add_argument("--out-dir", required=True)
    parser.add_argument("--tag", default="usbswap")
    args = parser.parse_args(argv)
    if args.usbswap_retries < 1:
        parser.error("--usbswap-retries must be at least 1")

    for name in ("bochs", "bios", "vgarom", "image_a", "image_b"):
        path = getattr(args, name)
        if not os.path.isfile(path):
            raise SystemExit("missing %s: %s" % (name.replace("_", " "), path))
    if os.path.abspath(args.image_a) == os.path.abspath(args.image_b):
        raise SystemExit("--image-a and --image-b are the same file")

    for name in ("bochs", "bios", "vgarom", "image_a", "image_b"):
        setattr(args, name, os.path.abspath(getattr(args, name)))

    os.makedirs(args.out_dir, exist_ok=True)
    args.com1 = os.path.join(args.out_dir, "com1_%s.out" % args.tag)
    args.com2 = os.path.join(args.out_dir, "com2_%s.out" % args.tag)
    args.log = os.path.join(args.out_dir, "bochs_%s.log" % args.tag)
    vga = os.path.join(args.out_dir, "vga_%s.txt" % args.tag)
    cfg = os.path.join(args.out_dir, "bochsrc_%s.txt" % args.tag)
    stdout = os.path.join(args.out_dir, "stdout_%s.txt" % args.tag)
    stderr = os.path.join(args.out_dir, "stderr_%s.txt" % args.tag)
    keyfile = os.path.join(args.out_dir, "keys_%s.txt" % args.tag)
    breakfile = os.path.join(args.out_dir, "break_%s.txt" % args.tag)
    result_path = os.path.join(args.out_dir, "RESULT_%s.json" % args.tag)
    chan_name = "bochs-usbswap-%d" % os.getpid()
    chan_path = (r"\\.\pipe\%s" % chan_name) if os.name == "nt" else "/tmp/%s.sock" % chan_name

    for path in (args.com1, args.com2, args.log, vga, keyfile, breakfile,
                 cfg, stdout, stderr, result_path):
        try:
            os.remove(path)
        except OSError:
            pass
    for image in (args.image_a, args.image_b):
        try:
            os.remove(image + ".lock")
        except OSError:
            pass
    if os.name != "nt":
        try:
            os.remove(chan_path)
        except OSError:
            pass

    with open(cfg, "w", encoding="ascii") as handle:
        handle.write(build_bochsrc(args))
    # The trigger files exist before Bochs starts; the tailer treats a size
    # increase as one event, so an empty file is the "no event yet" state.
    open(keyfile, "wb").close()
    open(breakfile, "wb").close()

    env = dict(os.environ)
    env["BX_VGA_DUMP"] = vga
    env["BX_KEYINJECT"] = keyfile
    env["BX_DBG_BREAK"] = breakfile
    env["BX_DBG_REMOTE"] = "1"
    if os.name == "nt":
        env["BX_DBG_PIPE"] = chan_name
    else:
        env["BX_DBG_PIPE"] = chan_path
    env.pop("BX_LOADFILE", None)
    env.pop("BX_VGA_RGB", None)
    env.pop("BX_VGA_GEOM", None)

    # Hash the media before the guest can write its NV store into EFIVAR.BIN
    # (the DUET variable driver does): the run's provenance is the bytes that
    # were attached, not the bytes left behind.
    image_a_sha = sha256_of(args.image_a)
    image_b_sha = sha256_of(args.image_b)

    print("=== probe_usbswap %s ===" % args.tag)
    print("boot image : %s (%d bytes sha256=%s)"
          % (os.path.basename(args.image_a), os.path.getsize(args.image_a),
             image_a_sha))
    print("swap image : %s (%d bytes sha256=%s)"
          % (os.path.basename(args.image_b), os.path.getsize(args.image_b),
             image_b_sha))
    print(open(cfg, "r", encoding="ascii").read())

    started = time.time()
    stop_reason = ""
    swap_reply = ""
    commands = []
    channel = None
    process = None
    boot_seen = False
    failures = []
    attempt = 0
    swap_wait_s = 0.0

    with open(stdout, "w", encoding="utf-8") as out_handle, \
            open(stderr, "w", encoding="utf-8") as err_handle:
        process = subprocess.Popen(
            [args.bochs, "-q", "-debugger", "-f", cfg],
            stdout=out_handle, stderr=err_handle, env=env)
        try:
            # 1. The debugger starts stopped at the reset vector: connect and
            #    tell it to run, or the guest never boots.
            channel = DbChannel(chan_path, timeout=30.0)
            match, _ = channel.read_until(PROMPT, 20.0, killer=process.kill)
            if match is None:
                raise RuntimeError("no debugger prompt on %s" % chan_path)
            say("debugger channel connected; continuing the guest")
            channel.send("c")

            # 2. Wait until the menu has enumerated its media and is about to
            #    enter the key loop (the initial "entries=N" marker).
            ready = False
            while time.time() - started < args.seconds:
                if process.poll() is not None:
                    stop_reason = "process-exited"
                    break
                capture = read_text(args.com1)
                ready_match = READY_RE.search(capture)
                if ready_match:
                    ready = True
                    stop_reason = "menu-ready"
                    say("boot menu idle: initial entry list has %s entries"
                        % ready_match.group(1))
                    break
                if (time.time() - started) > args.boot_deadline:
                    stop_reason = "no-menu-marker"
                    break
                time.sleep(0.1)
            if not ready:
                raise RuntimeError("the boot menu never reached its initial entry list "
                                   "(stop=%s, COM1=%d bytes)" % (stop_reason, len(read_text(args.com1))))

            # The countdown is 10 s and any key resets it; hold it while the
            # debugger round trip happens, then ask for a break.  The read below
            # blocks until the emulator stops in the debugger; the timer kills
            # Bochs if it never does, so a missed break cannot hang the probe.
            append_bytes(keyfile, b"q")
            #
            # Wait for the BYPASS SCAN to finish before breaking.  The scan
            # reads every volume's \EFI\BOOT\BOOTX64.EFI through the USB
            # transport; breaking in the middle of that read and then swapping
            # the medium left the emulated OHCI with a transfer that never
            # completed, so the menu never reached its key loop and the 'r'
            # keys were never processed.  Measured on run 48837720862: COM1
            # stopped at "config: no entries to apply DefaultEntry='1' to"
            # with no "bypass check" line and no "rescan requested", while the
            # same arm at 6fbeb18 logged both.  The experiment is the rescan of
            # an IDLE menu - the scan is not part of it - so wait for the scan's
            # own completion marker (bounded; a menu without it keeps the old
            # behaviour rather than hanging the arm).
            #
            bypass_deadline = time.time() + args.bypass_timeout
            bypass_t0 = time.time()
            while time.time() < bypass_deadline:
                if process.poll() is not None:
                    break
                if "bypass check" in read_text(args.com1):
                    break
                time.sleep(0.1)
            say("menu idle: the bypass scan has finished (waited %.1fs)"
                % (time.time() - bypass_t0))
            append_bytes(breakfile, b"1")
            match, _ = channel.read_until(PROMPT, 30.0, killer=process.kill)
            if match is None:
                raise RuntimeError("the guest never stopped in the debugger "
                                   "(BX_DBG_BREAK was not seen)")
            stop_reason = "debugger-break"
            say("guest stopped in the debugger (BX_DBG_BREAK)")

            # 3. Swap the medium.  The reply is the proof the command ran.
            #    If the controller has a bulk transfer in flight, usbswap
            #    queues the request and leaves the medium unchanged: it must,
            #    because the deferred packet's DMA buffer lives in the SCSI
            #    device a swap would destroy, and the debugger owns the CPU so
            #    the emulated seek timer that would finish it cannot fire.
            #    Resume, let the menu finish its current scan, break again and
            #    retry.  USB_SWAP_RETRIES bounds the wait; every retry is
            #    reported, and the last queued reply is what fails the arm if
            #    the bound is exhausted.
            swap_command = "usbswap %d %s" % (args.port, args.image_b)
            swap_reply = ""
            swap_started = time.time()
            for attempt in range(1, args.usbswap_retries + 1):
                channel.send(swap_command)
                commands.append(swap_command)
                match, swap_text = channel.read_until(PROMPT, 30.0, killer=process.kill)
                if match is None:
                    raise RuntimeError("no reply to the usbswap command: %r" % swap_text)
                swap_reply = swap_text[:match.start()].strip()
                if "media replaced" in swap_reply:
                    break
                if "queued" not in swap_reply:
                    raise RuntimeError("usbswap did not replace the medium: %r" % swap_reply)
                bypass_before = read_text(args.com1).count("bypass check")
                say("usbswap queued behind an in-flight bulk transfer "
                    "(attempt %d/%d); resuming the guest until the menu is idle"
                    % (attempt, args.usbswap_retries))
                channel.send("c")
                deadline = time.time() + 20.0
                while time.time() < deadline:
                    if process.poll() is not None:
                        break
                    if read_text(args.com1).count("bypass check") > bypass_before:
                        break
                    time.sleep(0.05)
                append_bytes(breakfile, b"1")
                match, _ = channel.read_until(PROMPT, 30.0, killer=process.kill)
                if match is None:
                    raise RuntimeError("the guest never stopped for usbswap retry %d"
                                       % attempt)
            else:
                raise RuntimeError("usbswap stayed queued for %d attempts: %r"
                                   % (args.usbswap_retries, swap_reply))
            swap_wait_s = round(time.time() - swap_started, 1)
            say(swap_reply)
            # 4. Resume and press r: the rescan the operator would press.
            channel.send("c")
            time.sleep(0.5)
            append_bytes(keyfile, b"r")
            stop_reason = "rescan-requested"

            # 5. Wait for each rescan's own result marker.  One r is the
            #    contract (a bounded single pass); pressing it again proves the
            #    pass is repeatable and that the menu survived tearing down and
            #    re-mounting its own boot volume.  The marker count is the
            #    synchronisation - never "wait until the list stops changing".
            for rescan_index in range(1, args.rescans + 1):
                deadline = time.time() + 120.0
                done = False
                while time.time() < deadline:
                    if process.poll() is not None:
                        stop_reason = "process-exited-during-rescan"
                        break
                    capture = read_text(args.com1)
                    if len(ENTRIES_AFTER_RE.findall(capture)) >= rescan_index:
                        done = True
                        break
                    time.sleep(0.1)
                if not done:
                    if stop_reason != "process-exited-during-rescan":
                        stop_reason = "rescan-timeout"
                    break
                stop_reason = "rescan-done"
                say("rescan %d completed" % rescan_index)
                time.sleep(0.4)   # let the repaint's own lines land
                if rescan_index < args.rescans:
                    append_bytes(keyfile, b"r")

            # 6. Boot entry 1 from the volume the deep rescan just re-mounted:
            #    LoadImage() has to go through the fresh mount, which is what
            #    "re-mounting the boot volume is safe" means in practice.
            if args.boot_entry:
                if stop_reason != "rescan-done":
                    stop_reason = "boot-not-attempted"
                else:
                    deadline = time.time() + 180.0
                    append_bytes(keyfile, b"\r")
                    while time.time() < deadline:
                        if process.poll() is not None:
                            stop_reason = "process-exited-after-boot"
                            break
                        capture = read_text(args.com1)
                        if args.boot_marker in capture:
                            boot_seen = True
                            stop_reason = "booted-entry"
                            say("booted entry 1 from the re-mounted volume "
                                "(%r seen)" % args.boot_marker)
                            time.sleep(0.3)
                            break
                        time.sleep(0.1)
                    if not boot_seen and stop_reason != "process-exited-after-boot":
                        stop_reason = "boot-timeout"
        except RuntimeError as exc:
            failures.append(str(exc))
        finally:
            if process is not None and process.poll() is None:
                process.kill()
            if process is not None:
                try:
                    process.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    pass
            if channel is not None:
                channel.close()

    wall = round(time.time() - started, 1)
    com1 = read_text(args.com1)
    com2 = read_text(args.com2)
    screen = read_text(vga)
    log_text = read_text(args.log)
    stderr_text = read_text(stderr)

    # Split the marker stream at each rescan.  Everything before the first is
    # the initial enumeration; the text between the two markers is what the
    # first deep rescan saw, and the text after the second is the second pass.
    rescan_markers = list(RESCAN_RE.finditer(com1))
    first = rescan_markers[0] if rescan_markers else None
    second = rescan_markers[1] if len(rescan_markers) > 1 else None
    if first is None:
        before_text, after1, after2 = com1, "", ""
    elif second is None:
        before_text = com1[:first.start()]
        after1 = com1[first.start():]
        after2 = ""
    else:
        before_text = com1[:first.start()]
        after1 = com1[first.start():second.start()]
        after2 = com1[second.start():]

    volumes_before = parse_volumes(before_text)
    volumes_after = parse_volumes(after1)
    volumes_after2 = parse_volumes(after2)
    entries_before = parse_entries(before_text)
    entries_after = parse_entries(after1)
    entries_after2 = parse_entries(after2)
    readys = READY_RE.findall(before_text)
    after_entries_marker = ENTRIES_AFTER_RE.search(after1) if first else None
    second_entries_marker = ENTRIES_AFTER_RE.search(after2) if second else None

    def label_matches(label, volumes):
        return any(label.lower() in v[1].lower() for v in volumes)

    def deep_evidence(text):
        """The menu's own account of the two mechanisms for one rescan."""
        connect_all = CONNECT_ALL_RE.search(text)
        remounts = [(int(index), label.strip(), disconnect.strip(), connect.strip())
                    for index, label, disconnect, connect in REMOUNT_RE.findall(text)]
        refused = [(int(index), label.strip())
                   for index, label in REMOUNT_REFUSED_RE.findall(text)]
        done = RESCAN_DONE_RE.search(text)
        return {
            "connect_all": tuple(int(x) for x in connect_all.groups())
            if connect_all else None,
            "remounts": remounts,
            "remount_ok": [r for r in remounts
                           if r[2].lower() == "success" and r[3].lower() == "success"],
            "refused": refused,
            "done": tuple(int(x) for x in done.groups()) if done else None,
        }

    def summary_ok(evidence):
        if evidence["done"] is None:
            return False
        _volumes, remounted, refused_count, failed_count = evidence["done"]
        return refused_count == 0 and failed_count == 0 and remounted >= 1

    evidence1 = deep_evidence(after1)
    evidence2 = deep_evidence(after2)

    saw_new = label_matches(args.label_b, volumes_after)
    saw_old = label_matches(args.label_a, volumes_after)
    entry_changed = entries_before != entries_after
    after_paths = [e[2].lower() for e in entries_after]

    #
    # The three things the deep rescan must get right, independently:
    #   * label_updated   - the volume's boot sector was re-read (VolumeInfo
    #                       reads it straight off the block device);
    #   * entries_updated - the FAT driver's mounted volume followed the media,
    #                       judged by a path that exists on only one image;
    #   * remount_ok      - the menu's own "connect all + disconnect/connect"
    #                       evidence is present and clean, so the entries are
    #                       known to have followed because of the mechanism and
    #                       not by accident.
    #
    label_updated = saw_new
    entries_updated = True
    if args.new_entry:
        entries_updated = entries_updated and (args.new_entry.lower() in after_paths)
    if args.old_entry:
        entries_updated = entries_updated and (args.old_entry.lower() not in after_paths)
    if not args.new_entry and not args.old_entry:
        entries_updated = entry_changed

    remount_ok = bool(evidence1["remount_ok"])
    connect_all_seen = evidence1["connect_all"] is not None
    remount_of_new = any(args.label_b.lower() in r[1].lower()
                         for r in evidence1["remount_ok"])
    rescan_summary_ok = summary_ok(evidence1)

    deep_ok = (label_updated and entries_updated and remount_ok and
               remount_of_new and connect_all_seen and rescan_summary_ok)

    second_stable = True
    if args.rescans >= 2:
        second_stable = (entries_after2 == entries_after and
                         bool(evidence2["remount_ok"]) and
                         summary_ok(evidence2))

    if first is None:
        verdict = "no-rescan"
    elif not volumes_after:
        verdict = "volume-gone"
    elif deep_ok:
        verdict = "deep-rescan"
    elif label_updated and entries_updated:
        verdict = "new-content"
    elif remount_ok and not entries_updated:
        verdict = "remount-no-entries"
    elif label_updated:
        verdict = "label-only"
    elif entries_updated:
        verdict = "entries-only"
    else:
        verdict = "old-content"

    if args.old_entry and not any(args.old_entry.lower() in e[2].lower()
                                  for e in entries_before):
        failures.append("the pre-swap entry list does not contain --old-entry %r"
                        % args.old_entry)
    if args.new_entry and any(args.new_entry.lower() in e[2].lower()
                              for e in entries_before):
        failures.append("--new-entry %r is already listed before the swap, so this "
                        "pair of images cannot distinguish old from new" % args.new_entry)

    expect_map = {"deep": "deep-rescan", "new": "new-content",
                  "label-only": "label-only", "old": "old-content",
                  "gone": "volume-gone", "any": verdict}
    if not failures and verdict != expect_map[args.expect]:
        failures.append(
            "measured %r but this arm asserts %r (label_updated=%s entries_updated=%s "
            "remount_ok=%s remount_of_new_medium=%s connect_all=%s rescan_done=%s "
            "refused=%d)"
            % (verdict, expect_map[args.expect], label_updated, entries_updated,
               remount_ok, remount_of_new, connect_all_seen, evidence1["done"],
               len(evidence1["refused"])))
    if args.boot_entry and not boot_seen:
        failures.append("--boot-entry was requested but the booted entry never printed "
                        "%r (LoadImage from the re-mounted volume)" % args.boot_marker)
    if args.boot_entry and not entries_after:
        failures.append("--boot-entry was requested but the rescan found no entry to boot")
    if not readys:
        failures.append("the initial 'entries=N' marker is missing from COM1")
    if first is None:
        failures.append("the rescan's 'rescan requested' marker is missing from COM1 "
                        "(the r key never reached the menu)")
    if after_entries_marker is None:
        failures.append("the rescan's 'entries=N after rescan' marker is missing from COM1")
    if first is not None and evidence1["connect_all"] is None:
        failures.append("the menu has no 'rescan connect-all' line: the re-enumeration "
                        "half of the deep rescan did not run")
    if first is not None and not remount_ok:
        failures.append("the menu has no successful 'rescan remount' line: the FAT "
                        "volume was not torn down and re-mounted")
    if first is not None and not rescan_summary_ok:
        failures.append("the menu's 'rescan done' summary is missing or not clean: %r"
                        % (evidence1["done"],))
    if args.rescans >= 2:
        if second is None:
            failures.append("the second 'rescan requested' marker is missing from COM1 "
                            "(the second r key never reached the menu)")
        elif second_entries_marker is None:
            failures.append("the second rescan's 'entries=N after rescan' marker is "
                            "missing from COM1")
        elif not second_stable:
            failures.append("the second deep rescan was not stable: entries_after=%r "
                            "entries_after_second=%r evidence=%r"
                            % (entries_after, entries_after2, evidence2["done"]))
    if not swap_reply:
        failures.append("the usbswap command produced no reply")
    elif "media replaced" not in swap_reply:
        failures.append("the usbswap reply does not say the medium was replaced: %r"
                        % swap_reply)
    for line in log_text.splitlines():
        if ">>PANIC<<" in line:
            failures.append("bochs log: " + line.strip())

    result = {
        "tag": args.tag,
        "bochs": args.bochs,
        "bios": args.bios,
        "bios_sha256": sha256_of(args.bios),
        "image_a": args.image_a,
        "image_a_sha256": image_a_sha,
        "image_b": args.image_b,
        "image_b_sha256": image_b_sha,
        "label_a": args.label_a,
        "label_b": args.label_b,
        "port": args.port,
        "usb": "ohci",
        "pci": args.pci,
        "bochsrc": os.path.abspath(cfg),
        "wall_s": wall,
        "stop": stop_reason,
        "bochs_exit": process.returncode if process is not None else None,
        "com1_bytes": len(com1),
        "com2_bytes": len(com2),
        "debugger_commands": commands,
        "swap_reply": swap_reply.strip(),
        "swap_attempts": attempt,
        "swap_wait_s": swap_wait_s,
        "rescans": args.rescans,
        "initial_entries_marker": int(readys[-1]) if readys else None,
        "rescan_entries_marker": int(after_entries_marker.group(1))
                                 if after_entries_marker else None,
        "second_rescan_entries_marker": int(second_entries_marker.group(1))
                                        if second_entries_marker else None,
        "volumes_before": volumes_before,
        "volumes_after": volumes_after,
        "volumes_after_second_rescan": volumes_after2,
        "entries_before": entries_before,
        "entries_after": entries_after,
        "entries_after_second_rescan": entries_after2,
        "entry_list_changed": entry_changed,
        "second_rescan_stable": second_stable,
        "saw_new_label": saw_new,
        "saw_old_label": saw_old,
        "label_updated": label_updated,
        "entries_updated": entries_updated,
        "connect_all": list(evidence1["connect_all"])
                       if evidence1["connect_all"] else None,
        "remounts": [list(r) for r in evidence1["remounts"]],
        "refused_remounts": [list(r) for r in evidence1["refused"]],
        "rescan_done": list(evidence1["done"]) if evidence1["done"] else None,
        "remount_evidence": remount_ok,
        "remount_of_new_medium": remount_of_new,
        "connect_all_seen": connect_all_seen,
        "rescan_summary_ok": rescan_summary_ok,
        "second_rescan_evidence": {
            "connect_all": list(evidence2["connect_all"])
                           if evidence2["connect_all"] else None,
            "remounts": [list(r) for r in evidence2["remounts"]],
            "refused": [list(r) for r in evidence2["refused"]],
            "done": list(evidence2["done"]) if evidence2["done"] else None,
        },
        "boot_entry": bool(args.boot_entry),
        "boot_marker": args.boot_marker if args.boot_entry else None,
        "boot_seen": boot_seen,
        "verdict": verdict,
        "expected": expect_map[args.expect],
        "failures": failures,
        "pass": not failures,
    }
    with open(result_path, "w", encoding="utf-8") as handle:
        json.dump(result, handle, indent=2)
        handle.write("\n")

    def print_rescan(label, volumes, entries, evidence):
        print("--- %s ---" % label)
        for volume in volumes:
            print("  volume %d label=%s bytes=%d" % volume)
        for entry in entries:
            print("  entry %d volume=%s path=%s what=%s" % entry)
        print("--- menu evidence (%s) ---" % label)
        if evidence["connect_all"]:
            print("  connect-all handles=%d bound=%d already=%d nodriver=%d failed=%d"
                  % evidence["connect_all"])
        else:
            print("  connect-all: no evidence line")
        for index, remount_label, disconnect, connect in evidence["remounts"]:
            print("  remount %d label=%s disconnect=%s connect=%s"
                  % (index, remount_label, disconnect, connect))
        for index, remount_label in evidence["refused"]:
            print("  remount %d label=%s REFUSED (a file handle was still open)"
                  % (index, remount_label))
        if evidence["done"]:
            print("  rescan done volumes=%d remounted=%d refused=%d failed=%d"
                  % evidence["done"])
        else:
            print("  rescan done: no evidence line")

    print("--- before the swap ---")
    for volume in volumes_before:
        print("  volume %d label=%s bytes=%d" % volume)
    for entry in entries_before:
        print("  entry %d volume=%s path=%s what=%s" % entry)
    print("--- swap ---")
    print("  " + (swap_reply.strip() or "(no reply)"))
    print_rescan("after rescan 1", volumes_after, entries_after, evidence1)
    if args.rescans >= 2:
        print_rescan("after rescan 2", volumes_after2, entries_after2, evidence2)
    if args.boot_entry:
        print("--- booted entry ---")
        print("  marker %r seen=%s" % (args.boot_marker, boot_seen))
    print("wall=%ss stop=%s com1=%d bytes" % (wall, stop_reason, len(com1)))
    print("VERDICT: %s (expected %s; label_updated=%s entries_updated=%s "
          "remount_ok=%s connect_all=%s stable=%s)"
          % (verdict, expect_map[args.expect], label_updated, entries_updated,
             remount_ok, connect_all_seen, second_stable))

    if failures:
        print("PROBE %s: FAIL" % args.tag)

        def annotate(title, message):
            text = re.sub(r"[\r\n]+", " ", message)[:1800]
            print("::error title=%s::%s" % (title, text))

        annotate("USB SWAP %s FAIL" % args.tag, " | ".join(failures))
        tail = [line for line in com1.splitlines() if line.strip()][-4:]
        annotate("USB SWAP %s COM1 tail" % args.tag,
                 " / ".join(tail) if tail else "(COM1 empty)")
        for line in stderr_text.splitlines()[-6:]:
            print("  bochs stderr: " + line)
        return 1

    print("::notice title=USB SWAP %s::verdict=%s mechanism=connect-all+remount "
          "remounts=%d refused=%d volumes_before=%d volumes_after=%d "
          "entries_before=%d entries_after=%d changed=%s booted=%s"
          % (args.tag, verdict, len(evidence1["remount_ok"]), len(evidence1["refused"]),
             len(volumes_before), len(volumes_after),
             len(entries_before), len(entries_after), entry_changed, boot_seen))
    print("PROBE %s: PASS" % args.tag)
    return 0


if __name__ == "__main__":
    sys.exit(main())
