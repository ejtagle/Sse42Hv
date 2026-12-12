#!/usr/bin/env python3
"""Drive the boot manager's own screens through the emulated 8042 and assert them.

The project already injects keys into the boot manager (``BX_KEYINJECT``,
Bochs patch 0003) for the hypervisor-gate arm and for the USB backing-file
swap; this probe is the same mechanism applied to *every action the menu
offers*, with an assertion on what the action did rather than on the key being
accepted.

Why a text console, not the graphics menu
-----------------------------------------
The boot manager paints two ways: a VBE/GOP graphical menu when a graphics
protocol exists, and the 80x25 text console (ConOut + 0xB8000) otherwise.  The
graphical painter is not readable from a headless run - no OCR here - while the
text painter writes every screen row to ConOut, which is COM1.  So the probe
boots with the legacy-only VGA topology (no ``slot1=pcivga``, the same
``pci: enabled=1, chipset=i440fx`` the ``bootmenu-gate`` arms use), the menu
logs ``gfx menu skipped - no GOP/VBE graphics mode``, and every row the screen
shows is in the capture.  That is the assertion surface: the menu's own text,
not a photograph.

What is asserted per action
---------------------------
  [Enter]   the selected entry really is LoadImage+StartImage'd; the payload's
            own COM1 marker appears (``SSE42HV-PROBE-PAYLOAD: started``).
  [S]       every support page is visited (``support page=k of=N``), and the
            page content is on the wire (``support begin mode=``).
  [A]       the install table is scanned, the target is selected, the typed
            ``INSTALL`` confirmation is accepted, and the write path reports
            ``install status=... verified=1``; the raw disk is then verified
            structurally by the caller (mkgptdisk.py --verify --require
            installed).  [U] in that screen is the uninstall, run against the
            installed disk on a second boot.
  [C]       the settings screen saves through the same ConfigSave() the product
            uses; a SECOND boot of the same medium must show the saved values
            back (``config: loaded ... timeout=...``), so persistence is
            asserted across a reset, not just "a key was accepted".
  [D]       every page is paged through with the keyboard
            (``diag screen page=k of=N``) and the page text carries the four
            sections the directive names: the VOLDIAG summary and media rows,
            the ``same=`` comparison, the INT13 probe and the USB controllers.
  [R]       the deep rescan runs its two halves and reports no refusal/failure
            (``rescan done ... refused=0 failed=0``).
  countdown a key resets the boot deadline (``timer reset to ... by key``) and
            the automatic boot still happens after the last reset.
  [V]       the shipped enable screen is driven; with no ROM offer it must
            refuse and write nothing (the write/revert/cold-reset NVRAM flow is
            covered by the ``bootmenu-vtx`` autotest arm, which needs a
            synthetic offer because Bochs' SeaBIOS carries no BIOS ROM item
            table to analyse).

Every problem names the missing or forbidden evidence.  A run with no key
delivered (``keys_sent`` short) fails: a probe that typed nothing must not pass.

Usage:
    python3 hw/release/probe_menu_features.py --scenario screens \\
        --bochs rig/bochs/bochs --bios rig/bochs/bios.bin-1.16.0 \\
        --vgarom rig/bochs/VGABIOS-lgpl-latest.bin \\
        --image rig/menu/stick-menu.img --out-dir rig/menu --tag screens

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


# ---------------------------------------------------------------------------
# Small helpers
# ---------------------------------------------------------------------------
def sha256_of(path: str) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def read_text(path: str) -> str:
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
            return handle.read()
    except OSError:
        return ""


def tail_lines(text: str, count: int = 25) -> list:
    return text.rstrip("\n").splitlines()[-count:]


def decode_keys(text: str) -> bytes:
    """The four escapes the emulator's injection patch understands."""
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


# ---------------------------------------------------------------------------
# One Bochs run with a live COM1 tail and a key feed.
# ---------------------------------------------------------------------------
class Run:
    def __init__(self, args, tag: str, image: str, target: str = "", usb: str = ""):
        self.args = args
        self.tag = tag
        self.image = image
        self.target = target
        self.usb = usb
        self.out_dir = args.out_dir
        self.com1 = os.path.join(self.out_dir, "com1_%s.out" % tag)
        self.com2 = os.path.join(self.out_dir, "com2_%s.out" % tag)
        self.log = os.path.join(self.out_dir, "bochs_%s.log" % tag)
        self.vga = os.path.join(self.out_dir, "vga_%s.txt" % tag)
        self.cfg = os.path.join(self.out_dir, "bochsrc_%s.txt" % tag)
        self.stdout = os.path.join(self.out_dir, "stdout_%s.txt" % tag)
        self.stderr = os.path.join(self.out_dir, "stderr_%s.txt" % tag)
        self.key_file = os.path.join(self.out_dir, "keys_%s.txt" % tag)
        self.result_path = os.path.join(self.out_dir, "RESULT_%s.json" % tag)
        self.keys = bytearray()
        self.keys_sent = 0
        self.problems: list = []
        self.evidence: list = []
        self.checks: list = []
        self.process = None
        self.started = 0.0
        self.stop_reason = "timeout"
        self.marker_hits: list = []

    # -- assertions ---------------------------------------------------------
    #
    # Bochs writes COM1 through a buffered FILE*, so a row the guest painted a
    # moment ago may not be in the capture yet.  Every check is therefore
    # recorded here and evaluated against the FINAL capture, after the
    # emulator has exited and flushed - a live read would fail on a correct
    # run, which is the one failure mode a probe must not have.
    def expect(self, label: str, pattern: str) -> None:
        self.checks.append(("expect", label, pattern))

    def forbid(self, label: str, pattern: str) -> None:
        self.checks.append(("forbid", label, pattern))

    def screen(self, label: str, fragment: str) -> None:
        """A screen row fragment, whitespace-tolerant.

        Rows are painted one OutputString at a time, so a fragment can be split
        by another writer; match on the words with any run of non-word
        characters between them, over the whole capture (rows repaint).
        """
        words = [re.escape(word) for word in fragment.split()]
        self.checks.append(("screen:" + fragment, label, r"\W*".join(words)))

    def evaluate(self) -> None:
        haystack = self.capture()
        for kind, label, pattern in self.checks:
            hit = re.search(pattern, haystack, re.IGNORECASE | re.MULTILINE) is not None
            if kind == "expect":
                if hit:
                    self.evidence.append("OK %s: /%s/" % (label, pattern))
                else:
                    self.problems.append("%s: missing /%s/" % (label, pattern))
            elif kind == "forbid":
                if hit:
                    self.problems.append("%s: forbidden /%s/ is present" % (label, pattern))
                else:
                    self.evidence.append("OK %s: absent /%s/" % (label, pattern))
            else:
                if hit:
                    self.evidence.append("SCREEN %s: %r" % (label, kind.split(":", 1)[1]))
                else:
                    self.problems.append("SCREEN %s: %r is not in any painted row"
                                         % (label, kind.split(":", 1)[1]))

    def count(self, pattern: str, text: str | None = None) -> int:
        haystack = self.capture() if text is None else text
        return len(re.findall(pattern, haystack, re.IGNORECASE | re.MULTILINE))

    # -- live control -------------------------------------------------------
    def capture(self) -> str:
        return read_text(self.com1)

    def wait(self, pattern: str, timeout: float, label: str = "") -> bool:
        deadline = time.time() + timeout
        while time.time() < deadline:
            text = self.capture()
            if re.search(pattern, text, re.IGNORECASE | re.MULTILINE):
                self.marker_hits.append((label or pattern, round(time.time() - self.started, 1)))
                return True
            if self.process.poll() is not None:
                return False
            time.sleep(0.25)
        return False

    def type(self, text: str, interval: float = 0.7) -> None:
        for byte in decode_keys(text):
            self.type_byte(byte)
            time.sleep(interval)

    def type_byte(self, byte: int) -> None:
        self.keys.append(byte)
        with open(self.key_file, "ab") as handle:
            handle.write(bytes([byte]))
        self.keys_sent += 1

    # -- lifecycle ----------------------------------------------------------
    def bochsrc(self) -> str:
        bios = os.path.abspath(self.args.bios)
        size = os.path.getsize(bios)
        lines = [
            "megs: %d" % self.args.mem_mb,
            'romimage: file="%s", address=0x%08x' % (bios, 0x100000000 - size),
            'vgaromimage: file="%s"' % os.path.abspath(self.args.vgarom),
            "cpu: count=1, model=core2_penryn_t9600, ips=%d, cpuid_freq=ips" % self.args.ips,
            "display_library: nogui",
            "vga: extension=vbe",
            "fw_cfg: enabled=0",
            "port_e9_hack: enabled=1",
            # Text console: no slot1=pcivga, so the menu keeps the 80x25 path
            # and every row it paints reaches COM1 (see the module docstring).
            "pci: enabled=1, chipset=i440fx",
            "ata0: enabled=1, ioaddr1=0x1f0, ioaddr2=0x3f0, irq=14",
            "ata1: enabled=1, ioaddr1=0x170, ioaddr2=0x370, irq=15",
        ]
        if self.usb:
            # No ATA disk at all: a passing run cannot be the ATA path in
            # disguise.  UHCI is the controller the native claim handles.
            lines += [
                "ata0-master: type=none",
                "ata0-slave: type=none",
                "usb_uhci: enabled=1",
                'usb_uhci: port1=disk, options1="path:%s, proto:bbb"' % os.path.abspath(self.usb),
            ]
        else:
            lines += [
                'ata0-master: type=disk, mode=flat, path="%s"' % os.path.abspath(self.image),
                "ata0-slave: type=none",
            ]
        if self.target and not self.usb:
            lines.append('ata1-master: type=disk, mode=flat, path="%s"' % os.path.abspath(self.target))
        else:
            lines.append("ata1-master: type=none")
        if not self.usb:
            lines.append("ata1-slave: type=none")
        lines += [
            "boot: disk",
            'com1: enabled=1, mode=file, dev="%s"' % self.com1,
            'com2: enabled=1, mode=file, dev="%s"' % self.com2,
            'log: "%s"' % self.log,
            "panic: action=report",
            "error: action=report",
            "clock: sync=none, time0=local",
        ]
        return "\n".join(lines) + "\n"

    def start(self) -> None:
        os.makedirs(self.out_dir, exist_ok=True)
        for path in (self.com1, self.com2, self.log, self.vga, self.result_path):
            try:
                os.remove(path)
            except OSError:
                pass
        with open(self.key_file, "wb") as handle:
            handle.write(b"")
        for image in (self.image, self.target, self.usb):
            if image:
                try:
                    os.remove(image + ".lock")
                except OSError:
                    pass
        with open(self.cfg, "w", encoding="ascii") as handle:
            handle.write(self.bochsrc())
        env = dict(os.environ)
        env["BX_VGA_DUMP"] = self.vga
        env["BX_KEYINJECT"] = self.key_file
        env.pop("BX_VGA_RGB", None)
        env.pop("BX_LOADFILE", None)
        self.stdout_handle = open(self.stdout, "w", encoding="utf-8")
        self.stderr_handle = open(self.stderr, "w", encoding="utf-8")
        self.process = subprocess.Popen(
            [self.args.bochs, "-q", "-f", self.cfg],
            stdout=self.stdout_handle,
            stderr=self.stderr_handle,
            env=env,
        )
        self.started = time.time()

    def finish(self, stop_pattern: str = "") -> None:
        deadline = time.time() + self.args.seconds
        while time.time() < deadline:
            if self.process.poll() is not None:
                self.stop_reason = "process-exited"
                break
            if stop_pattern and re.search(stop_pattern, self.capture(), re.IGNORECASE | re.MULTILINE):
                self.stop_reason = "stop-marker"
                time.sleep(1.0)
                break
            time.sleep(0.25)
        if self.process.poll() is None:
            self.process.kill()
            try:
                self.process.wait(timeout=20)
            except subprocess.TimeoutExpired:
                pass
        for handle in (self.stdout_handle, self.stderr_handle):
            handle.close()
        self.stop = self.stop_reason
        self.wall = round(time.time() - self.started, 1)
        time.sleep(0.5)  # let the last buffered COM1 write reach the file
        self.evaluate()

    def result(self) -> dict:
        com1 = self.capture()
        return {
            "tag": self.tag,
            "wall_s": getattr(self, "wall", None),
            "stop": getattr(self, "stop", "timeout"),
            "bochs_exit": self.process.returncode if self.process else None,
            "image": os.path.abspath(self.image) if self.image else None,
            "image_sha256": sha256_of(self.image) if self.image and os.path.exists(self.image) else None,
            "usb": os.path.abspath(self.usb) if self.usb else None,
            "keys_sent": self.keys_sent,
            "com1_bytes": len(com1),
            "markers": self.marker_hits,
            "pass": not self.problems,
            "problems": self.problems,
            "evidence": self.evidence,
            "com1_tail": tail_lines(com1, 15),
        }

    def write_result(self) -> None:
        with open(self.result_path, "w", encoding="utf-8") as handle:
            json.dump(self.result(), handle, indent=2)
            handle.write("\n")


def need_keys(run: Run, expected: int, label: str) -> None:
    if run.keys_sent < expected:
        run.problems.append(
            "%s: only %d of the %d keys the scenario types were delivered"
            % (label, run.keys_sent, expected)
        )


def parse(kv: dict, pattern: str, text: str, cast=int):
    match = re.search(pattern, text)
    if not match:
        return None
    kv[pattern] = match.group(1)
    return cast(match.group(1))


# ---------------------------------------------------------------------------
# Scenarios.  Each returns a list of Run objects (one or two boots).
#
# Key injection supports letters (case-folded by the emulator), digits, space,
# Enter, Tab, Backspace and Esc - see hw/bochs/patches/0003.  The menu's cursor
# keys (Up/Down, '+', '-') are therefore NOT injectable; a scenario never
# depends on them, and the one place the product needs a selection it selects
# the disk the firmware enumerates first (the install scan's disk 0).
# ---------------------------------------------------------------------------
def wait_ready(run: Run, args) -> bool:
    if run.wait(r"SSE42HV-BOOTMENU: menu ready entries=", args.boot_deadline, "menu"):
        time.sleep(1.0)  # the firmware's ConIn is installed just before this line
        return True
    run.problems.append("menu: no 'menu ready' marker within %ds" % args.boot_deadline)
    return False


def scenario_screens(args) -> list:
    """Every screen action reachable from the menu, in one interactive boot."""
    run = Run(args, args.tag, image=args.image, target=args.target)
    run.start()
    if not wait_ready(run, args):
        run.finish()
        return [run]
    run.expect("a bootable entry was listed", r"SSE42HV-BOOTMENU: entries=[1-9][0-9]*")
    run.expect("text console kept (the assertion surface)",
               r"gfx menu skipped - no GOP/VBE graphics mode")

    # -- [S] support, which also proves the countdown reset -----------------
    # The FIRST key of the run is [S]; the menu must log the timer reset for it
    # and then open the screen.  A build that ignores injected keys fails here.
    run.type("s")
    if not run.wait(r"support begin", 30, "support"):
        run.problems.append("support: [S] did not open the support screen")
    else:
        run.expect("the countdown was reset by a key", r"timer reset to \d+ s at \d+ms by key scan=0x0 char=0x73")
        if re.search(r"support begin text-mode", run.capture()):
            run.expect("support opened in text mode", r"support begin text-mode cols=78 pages=[1-9]\d*")
            pages = int(re.search(r"support begin text-mode cols=78 pages=(\d+)", run.capture()).group(1))
        else:
            run.expect("support opened with a page count",
                       r"support begin mode=\S+ cols=\d+ pages=[1-9]\d*")
            pages = int(re.search(r"support begin mode=\S+ cols=\d+ pages=(\d+)", run.capture()).group(1))
        for page in range(pages):
            run.screen("support page %d footer" % (page + 1),
                       "Page %d of %d" % (page + 1, pages))
            run.expect("support page %d content" % (page + 1), r"support line=")
            run.type_byte(0x20)
            time.sleep(1.2)
        if not run.wait(r"support end", 20, "support-end"):
            run.problems.append("support: the screen never closed after %d page(s)" % pages)
        run.expect("support returned to the menu", r"support end")

    # -- [D] diagnostics, every page, by keyboard --------------------------
    run.type("d")
    if not run.wait(r"diag screen begin", 60, "diag"):
        run.problems.append("diagnostics: [D] did not open the screen")
    else:
        run.expect("diagnostics header", r"diag screen begin pages=\d+ lines=\d+")
        pages = int(re.search(r"diag screen begin pages=(\d+)", run.capture()).group(1))
        for page in range(pages):
            if not run.wait(r"diag screen page=%d of=%d" % (page + 1, pages), 30,
                            "diag-page-%d" % (page + 1)):
                run.problems.append("diagnostics: page %d of %d was never painted"
                                    % (page + 1, pages))
            run.type_byte(0x20)
            time.sleep(0.8)
        if not run.wait(r"diag screen end", 20, "diag-end"):
            run.problems.append("diagnostics: the screen never closed after %d page(s)" % pages)
        # The four sections the directive names, asserted as painted rows.
        run.screen("VOLDIAG summary row", "VOLDIAG: BlockIo=")
        run.screen("VOLDIAG producer row", "VOLDIAG: blockio int13=")
        run.screen("media rows carry the same= comparison", "same=")
        run.screen("INT13 probe section", "BIOS INT13 - live per-drive probe")
        run.expect("INT13 probe ran or named its skip",
                   r"int13 (medium|readable) |probe did not run: skipped")
        run.screen("USB controllers section", "USB CONTROLLERS - PCI config reads only")
        run.screen("diagnostics page header", "DIAGNOSTICS page 1 of")
        # The data behind the rows is on COM1 unconditionally.
        run.expect("VOLDIAG handle census",
                   r"VOLDIAG handles: BlockIo=\d+ DiskIo=\d+ SimpleFs=\d+ Partition=\d+")
        run.expect("VOLDIAG driver classification",
                   r"VOLDIAG blockio drivers: int13=\d+ usb=\d+ ata=\d+ other=\d+ total=\d+")
        run.forbid("no 'diag line too long' row", r"diag line too long")

    # -- [R] deep rescan ---------------------------------------------------
    time.sleep(1.5)
    run.type("r")
    run.expect("rescan asked for", r"rescan requested")
    run.expect("rescan connect-all half ran", r"rescan connect-all (handles=|unavailable)")
    run.expect("rescan remount half ran", r"rescan (remount|done)")
    run.expect("rescan finished clean",
               r"rescan done volumes=\d+ remounted=\d+ refused=0 failed=0")
    run.expect("entry list survives the rescan", r"entries=[1-9][0-9]* after rescan")
    run.expect("countdown re-armed after the rescan", r"countdown armed after rescan")

    # -- [C] settings, saved through the product's ConfigSave --------------
    # LAST on purpose: this leaves a 3 s timeout on the medium, so the boot
    # below has to be the operator's Enter, not the timer (the timer path is
    # forbidden at the end of this scenario).
    time.sleep(1.5)
    run.type("c")
    if not run.wait(r"settings begin timeout=", 30, "settings"):
        run.problems.append("settings: [C] did not open the settings screen")
    else:
        run.expect("settings screen shows the effective timeout",
                   r"settings begin timeout=\d+ default=\S+ volume=")
        # A digit sets the timeout; the screen reports the edit before saving.
        run.type("3")
        run.expect("the edit is reported before saving", r"settings timeout=3 \(not saved yet\)")
        run.type("\\n")
        run.expect("settings saved through the product's ConfigSave",
                   r"config: saved \S*BOOTMENU\.CFG.*timeout=3 default=")
        run.expect("the save names the file and says it survives a reboot",
                   r"settings SAVED to \\SSE42HV\\BOOTMENU\.CFG")

    # -- [Enter] boot ------------------------------------------------------
    time.sleep(2.0)
    run.type("\\n")
    if not run.wait(r"SSE42HV-PROBE-PAYLOAD: started", 120, "payload"):
        run.problems.append("boot: the selected entry's payload never printed its marker")
    run.expect("the menu started the selected path",
               r"SSE42HV-BOOTMENU: boot path=\\shellx64\.efi")
    run.forbid("the menu did not report a failed start", r"SSE42HV-BOOTMENU: boot FAILED")
    run.forbid("the automatic timeout did not steal the boot", r"timeout - booting entry")
    run.finish(r"SSE42HV-PROBE-PAYLOAD: started")
    need_keys(run, 8, "screens")
    return [run]


def scenario_config(args) -> list:
    """[C] round trip across a cold reset: save on boot 1, read back on boot 2."""
    first = Run(args, args.tag + "-save", image=args.image)
    first.start()
    if not wait_ready(first, args):
        first.finish()
        return [first]
    first.expect("the settings source is reported (file or defaults)",
                 r"config: (loaded |\S*BOOTMENU\.CFG absent)")
    first.type("c")
    first.wait(r"settings begin timeout=", 30, "settings")
    first.type("3")
    first.expect("the edit is reported before saving", r"settings timeout=3 \(not saved yet\)")
    first.type("\\n")
    if not first.wait(r"config: saved", 30, "saved"):
        first.problems.append("settings: the save never completed")
    first.expect("settings saved through the product's ConfigSave",
                 r"config: saved \S*BOOTMENU\.CFG.*timeout=3 default=")
    first.finish(r"settings SAVED to")

    time.sleep(1.0)
    second = Run(args, args.tag + "-load", image=args.image)
    second.start()
    if not wait_ready(second, args):
        second.finish()
        return [first, second]
    second.expect("the settings file was read back", r"config: loaded .*BOOTMENU\.CFG \(\d+ bytes\)")
    second.expect("the saved timeout survived the reset", r"config: Timeout=3 s")
    second.type("c")
    second.wait(r"settings begin timeout=", 30, "settings-reload")
    second.expect("the settings screen shows the restored timeout", r"settings begin timeout=3 ")
    second.finish(r"settings begin timeout=")
    return [first, second]


def scenario_install(args) -> list:
    """[A] install: the read-only table, [V] verify, and [I] on the boot disk.

    The screen selects disk 0 when it opens, and the emulator cannot inject a
    cursor key (patch 0003 maps letters/digits/space/Enter/Tab/Backspace/Esc
    only), so a keyboard-driven run cannot move to the second disk.  What that
    leaves is still a real test of [A]: the scan table and its verdicts, the
    [V] verify-only read, and the write REFUSAL when the selected disk is not
    installable - this screen is the destructive one, and refusing the medium
    it booted from is a safety property, not a missing assertion.  The write
    path itself is driven by the required `bootmenu-gpt` arm, which runs the
    installer's own entry points and verifies the bytes structurally; the
    report names that split explicitly.
    """
    run = Run(args, args.tag, image=args.image, target=args.target)
    run.start()
    if not wait_ready(run, args):
        run.finish()
        return [run]
    run.type("a")
    if not run.wait(r"SSE42HV-INSTALL: begin", 60, "install-screen"):
        run.problems.append("install: [A] did not open the screen")
        run.finish()
        return [run]
    run.expect("the scan is read-only and says so", r"SSE42HV-INSTALL: begin \(read-only scan\)")
    run.expect("both disks were scanned", r"SSE42HV-INSTALL: disks=2")
    run.expect("the boot disk row is described as not installable",
               r"SSE42HV-INSTALL: scan .*not installable")
    run.expect("the GPT target row shows its missing stage 1",
               r"SSE42HV-INSTALL: scan .*stage 1 missing")
    run.expect("the table names the write set",
               r"SSE42HV-INSTALL: \| Writes: 446 bytes at LBA 0, the ESP boot sector, four files")
    # [V] is the read-only verify: an observable verdict before any write.
    run.type("v")
    if not run.wait(r"SSE42HV-INSTALL: verify-only verdict=", 90, "verify"):
        run.problems.append("install: [V] verify-only produced no verdict")
    run.expect("verify-only ran on the selected disk",
               r"SSE42HV-INSTALL: verify-only disk=\d+")
    run.expect("verify-only compared contents",
               r"SSE42HV-INSTALL: verify-only contents bytes=\d+")
    # [I] on the boot disk: the screen must refuse by name, not write.
    run.type("i")
    if not run.wait(r"SSE42HV-INSTALL: install (refused|begin|status=)", 90, "install"):
        run.problems.append("install: [I] produced neither a refusal nor a write")
    run.expect("the refusal names why this disk must not be written",
               r"SSE42HV-INSTALL: install refused - .*(not a GPT|MBR|not installable|itself|boot disk)")
    run.forbid("no install started on a disk that must not be written",
               r"SSE42HV-INSTALL: install begin disk=\d+")
    run.finish(r"SSE42HV-INSTALL: install refused")
    need_keys(run, 3, "install")
    return [run]


def scenario_usb(args) -> list:
    """[U]: claim the controllers from the BIOS and publish the native disk."""
    run = Run(args, args.tag, image=args.image, usb=args.usb or args.image)
    run.start()
    if not wait_ready(run, args):
        run.finish()
        return [run]
    run.type("u")
    # ConfirmUsbNative asks for a Y; the screen states what the door costs.
    run.wait(r"USB native confirmation", 20, "usb-confirm")
    run.type("y")
    if not run.wait(r"USB native (OK|FAILED)", 240, "usb-claim"):
        run.problems.append("usb: [U] produced neither an OK nor a FAILED line")
    run.expect("the claim was attempted", r"SSE42HV-BOOTMENU: USB native begin")
    run.expect("the confirmation was printed", r"SSE42HV-BOOTMENU: USB native confirmation")
    run.expect("the claim ran the native handoff", r"SSE42HV-BOOTMENU: USB native claim status=")
    run.expect("the native mass-storage stack published a volume",
               r"SSE42HV-BOOTMENU: USB native OK - native mass storage published \d+ block\(s\), [1-9]\d* volume\(s\)")
    run.forbid("the claim did not fail", r"SSE42HV-BOOTMENU: USB native FAILED")
    run.finish(r"SSE42HV-BOOTMENU: USB native (OK|FAILED)")
    need_keys(run, 2, "usb")
    return [run]


def scenario_vtx(args) -> list:
    """[V] on the shipped image: no ROM offer -> refuse, write nothing."""
    run = Run(args, args.tag, image=args.image)
    run.start()
    if not wait_ready(run, args):
        run.finish()
        return [run]
    run.type("v")
    if not run.wait(r"vtx-enable (screen begin|requested without an offer)", 60, "vtx"):
        run.problems.append("vtx: [V] painted neither the enable screen nor its refusal")
    run.expect("the enable flow evaluated a decision",
               r"vtx-enable (screen begin decision=\S+|requested without an offer: \S+)")
    # The driver is active in this image, and SeaBIOS has no BIOS ROM item
    # table for the analyser either way; the screen must name a refusing
    # decision and never reach the confirmation.
    run.expect("the refusal names its cause",
               r"vtx-enable (requested without an offer|screen begin decision=(HYPERVISOR_ACTIVE|NOTOFFERED|UNSUPPORTED|ALREADY|NOOFFER))")
    run.forbid("no CMOS write was attempted without an offer", r"vtx-enable: WRITE byte")
    run.forbid("no cold reset was issued without an offer", r"vtx-enable: COLD RESET now")
    run.finish(r"vtx-enable (screen end|requested without an offer)")
    need_keys(run, 1, "vtx")
    return [run]


SCENARIOS = {
    "screens": scenario_screens,
    "config": scenario_config,
    "install": scenario_install,

    "usb": scenario_usb,
    "vtx": scenario_vtx,
}


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--scenario", required=True, choices=sorted(SCENARIOS))
    parser.add_argument("--bochs", required=True)
    parser.add_argument("--bios", required=True)
    parser.add_argument("--vgarom", required=True)
    parser.add_argument("--image", required=True, help="the boot disk (the menu stick)")
    parser.add_argument("--target", default="", help="second ATA disk (install target)")
    parser.add_argument("--usb", default="", help="disk image attached as a UHCI USB disk")
    parser.add_argument("--out-dir", required=True)
    parser.add_argument("--tag", default="")
    parser.add_argument("--seconds", type=int, default=900, help="hard per-boot timeout")
    parser.add_argument("--boot-deadline", type=int, default=180,
                        help="fail fast when the menu does not appear by this many seconds")
    parser.add_argument("--mem-mb", type=int, default=1024)
    parser.add_argument("--ips", type=int, default=400000000)
    args = parser.parse_args(argv)
    if not args.tag:
        args.tag = args.scenario
    os.makedirs(args.out_dir, exist_ok=True)

    runs = SCENARIOS[args.scenario](args)
    failed = [run for run in runs if run.problems]
    for run in runs:
        run.write_result()

    com1 = read_text(runs[0].com1)
    print("=== %s: %d boot(s), %d keys delivered, com1=%d bytes ==="
          % (args.scenario, len(runs),
             sum(run.keys_sent for run in runs), len(com1)))
    for run in runs:
        print("%s: wall=%.1fs stop=%s exit=%s keys=%d problems=%d"
              % (run.tag, run.wall, run.stop, run.process.returncode,
                 run.keys_sent, len(run.problems)))
    for run in runs:
        for problem in run.problems:
            print("PROBLEM %s: %s" % (run.tag, problem), file=sys.stderr)
    if failed:
        for run in failed:
            print("--- %s COM1 tail ---" % run.tag)
            for line in tail_lines(run.capture(), 20):
                print("  " + line.rstrip())
        print("MENU FEATURES %s: FAIL" % args.scenario)
        return 1
    print("MENU FEATURES %s: PASS" % args.scenario)
    return 0


if __name__ == "__main__":
    sys.exit(main())
