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
  [A]       the install table is scanned and the selected row is named; with the
            default selection (disk 0, the boot stick) [I] must REFUSE.  The
            operator path is its own scenario: ``install-write`` moves the
            selection to the writable disk with the injected cursor keys,
            types ``INSTALL`` and then re-parses the disk offline (stage 1, the
            ESP boot sector, the four files, the backup); ``uninstall`` types
            ``UNINSTALL`` and asserts the restore; ``verify-only`` and
            ``install-badword`` prove that [V] and a wrong word write nothing.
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

The USB keyboard
----------------
``usb-kbd`` drives the same screens through a different guest driver path: a
``usb_kbd`` on the emulated UHCI controller, UsbKbDxe -> ConSplitter -> the
menu's WaitForKey loop.  The native USB stack is [Depex]-gated on the policy
protocol [U] installs, so [U] itself is opened with the 8042; then the injector
is switched to the device dispatcher and every key is consumed by the USB HID
model (the emulator writes ``keyinject-route: ... usb_handled=1`` on stderr).
The scenario fails on a single ``usb_handled=0`` and on a missing USB keyboard
device in the Bochs log, so a run whose keys actually travelled the PS/2 path
cannot be mistaken for this one.

``usb-kbd`` runs two machine classes, because ``[U]`` means something different
on each.  With a **USB stick** behind UHCI the claim must publish it -
``new_blocks`` > 0, a volume, ``USB native OK``.  With **only a keyboard** the
claim must publish no volume: ``new_blocks=0`` and "the native stack published no
volume" are the *expected* answer there, and the scenario asserts them - together
with the requirement the failed one-way door must not break, since its only
recovery is a reboot: the menu still reads keys, still opens its screens, and can
still boot.  That boot's config is ``Timeout=0`` so the countdown cannot race
those keys, and keys are delivered with ``Run.key_until``, because the injection
rig is lossy when the runner emulates slowly (see that helper - measured on run
49020024193).  Bochs' BOT disk and its HID keyboard do not coexist under the
post-claim deep rescan, so the two classes are two boots rather than one.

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
import binascii
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))

# The offline re-parse uses the same two tools the builders use: mkgptdisk.py
# re-reads the GPT/ESP structure (and owns the committed stage-1 bytes), and
# verify_bootusb.py's Fat32 reader walks the ESP independently of the running
# firmware.  Importing them here is deliberate: the probe must be able to
# disagree with the menu, not echo it.
sys.path.insert(0, os.path.join(REPO, "hw", "install"))
sys.path.insert(0, HERE)
import mkgptdisk          # noqa: E402
import verify_bootusb     # noqa: E402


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
    """The escapes the emulator's injection patch understands.

    Besides the original text escapes, patch 0003 carries the keys a boot
    manager actually uses for selection and the delivery-path control bytes:

        \\U \\D \\L \\R \\H \\E \\P \\N   Up Down Left Right Home End PgUp PgDn
        \\+ \\-                         keypad plus / minus
        \\1                             deliver subsequent keys to the device
                                       dispatcher (a USB keyboard, if attached)
        \\2                             deliver subsequent keys to the 8042

    The control bytes are not keys; they select the path, and the emulator says
    which path it took ("keyinject: route=..." on stderr).
    """
    out = bytearray()
    index = 0
    while index < len(text):
        char = text[index]
        if char == "\\" and index + 1 < len(text):
            nxt = text[index + 1]
            mapping = {
                "n": b"\n", "t": b"\t", "e": b"\x1b", "b": b"\x08", "\\": b"\\",
                "U": b"\x11", "D": b"\x12", "L": b"\x13", "R": b"\x14",
                "H": b"\x15", "E": b"\x16", "P": b"\x17", "N": b"\x18",
                "1": b"\x01", "2": b"\x02", "+": b"+", "-": b"-",
            }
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
    def __init__(self, args, tag: str, image: str, target: str = "", usb: str = "",
                 usb_kbd: bool = False):
        self.args = args
        self.tag = tag
        self.image = image
        self.target = target
        self.usb = usb
        self.usb_kbd = usb_kbd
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
        self.log_checks: list = []
        self.stderr_checks: list = []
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
    def expect(self, label: str, pattern: str, since: int = 0) -> None:
        self.checks.append(("expect", label, pattern, since))

    def forbid(self, label: str, pattern: str, since: int = 0) -> None:
        self.checks.append(("forbid", label, pattern, since))

    def screen(self, label: str, fragment: str, since: int = 0) -> None:
        """A screen row fragment, whitespace-tolerant.

        Rows are painted one OutputString at a time, so a fragment can be split
        by another writer; match on the words with any run of non-word
        characters between them, over the whole capture (rows repaint).
        """
        words = [re.escape(word) for word in fragment.split()]
        self.checks.append(("screen:" + fragment, label, r"\W*".join(words), since))

    def expect_log(self, label: str, pattern: str) -> None:
        """An assertion on the emulator's own log, not on the guest's."""
        self.log_checks.append(("expect", label, pattern))

    def forbid_log(self, label: str, pattern: str) -> None:
        self.log_checks.append(("forbid", label, pattern))

    def expect_stderr(self, label: str, pattern: str) -> None:
        """An assertion on the emulator's routing record (BX_KEYINJECT)."""
        self.stderr_checks.append(("expect", label, pattern))

    def forbid_stderr(self, label: str, pattern: str) -> None:
        self.stderr_checks.append(("forbid", label, pattern))

    def offline(self, label: str, ok: bool, detail: str = "") -> None:
        """An assertion on the disk bytes, not on what the firmware painted."""
        text = label if not detail else "%s (%s)" % (label, detail)
        if ok:
            self.evidence.append("OFFLINE OK %s" % text)
        else:
            self.problems.append("OFFLINE %s" % text)

    def mark(self) -> int:
        """A cursor into the live COM1 capture; a later check starts here.

        Without it a "disk 1 is selected" fragment would pass on a capture that
        still holds the initial "disk 0" paint: the rows repaint and a plain
        whole-file match cannot tell which press produced which row.
        """
        return len(self.capture())

    def stderr_text(self) -> str:
        return read_text(self.stderr)

    def log_text(self) -> str:
        return read_text(self.log)

    def _evaluate_channel(self, checks, text: str, channel: str) -> None:
        for kind, label, pattern in checks:
            hit = re.search(pattern, text, re.IGNORECASE | re.MULTILINE) is not None
            if kind == "expect":
                if hit:
                    self.evidence.append("OK %s [%s]: /%s/" % (label, channel, pattern))
                else:
                    self.problems.append("%s [%s]: missing /%s/" % (label, channel, pattern))
            else:
                if hit:
                    self.problems.append("%s [%s]: forbidden /%s/ is present" % (label, channel, pattern))
                else:
                    self.evidence.append("OK %s [%s]: absent /%s/" % (label, channel, pattern))

    def evaluate(self) -> None:
        haystack = self.capture()
        for kind, label, pattern, since in self.checks:
            window = haystack[since:]
            hit = re.search(pattern, window, re.IGNORECASE | re.MULTILINE) is not None
            where = "" if not since else " after byte %d" % since
            if kind == "expect":
                if hit:
                    self.evidence.append("OK %s: /%s/%s" % (label, pattern, where))
                else:
                    self.problems.append("%s: missing /%s/%s" % (label, pattern, where))
            elif kind == "forbid":
                if hit:
                    self.problems.append("%s: forbidden /%s/ is present%s" % (label, pattern, where))
                else:
                    self.evidence.append("OK %s: absent /%s/%s" % (label, pattern, where))
            else:
                if hit:
                    self.evidence.append("SCREEN %s: %r%s" % (label, kind.split(":", 1)[1], where))
                else:
                    self.problems.append("SCREEN %s: %r is not in any painted row%s"
                                         % (label, kind.split(":", 1)[1], where))
        self._evaluate_channel(self.log_checks, self.log_text(), "bochs-log")
        self._evaluate_channel(self.stderr_checks, self.stderr_text(), "bochs-stderr")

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

    def key_until(self, keys: str, pattern: str, timeout: float, label: str,
                  attempts: int = 5, interval: float = 0.9) -> bool:
        """Type `keys` and wait for `pattern`; re-inject a key the rig lost.

        The injection rig is not lossless, and it is not the firmware's fault:
        Bochs patch 0003 feeds the guest on the emulator's tick while this probe
        writes on the wall clock, so a runner that emulates at a fraction of the
        configured IPS compresses a wall-clock key sequence into a burst of
        emulated time.  In that burst the emulated USB HID model consumes keys
        (``keyinject-route: ... usb_handled=1``) that ``UsbKbDxe`` never
        delivers to the console.  Measured on run 49020024193: four of the six
        keys after ``[U]`` were consumed and never arrived.  Reproduced locally
        by spacing the same keys 0.05 s apart (one of six lost at the route
        switch); 0.7 s spacing passes.

        A key the model drops is DROPPED, not delayed (``usb_hid_device_c``
        discards an event when its queue is full), so re-injecting it is safe.
        Every injection after the first is recorded in the evidence: a run that
        needed retries is visible in ``RESULT_*.json``, never silently green,
        and a keyboard path that is really broken fails all ``attempts``.
        """
        per_attempt = max(12.0, timeout / 2.0)
        for attempt in range(1, attempts + 1):
            self.type(keys, interval=interval)
            if self.wait(pattern, per_attempt, label):
                if attempt > 1:
                    self.evidence.append(
                        "RETRY %s: key %r was injected %d times before /%s/ appeared "
                        "(the rig, not the firmware, lost the earlier ones)"
                        % (label, keys, attempt, pattern))
                else:
                    self.evidence.append("OK %s: key %r -> /%s/" % (label, keys, pattern))
                return True
        self.problems.append(
            "%s: key %r was injected %d times and /%s/ never appeared"
            % (label, keys, attempts, pattern))
        return False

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
        usb_port = 1
        if self.usb:
            # No ATA disk at all: a passing run cannot be the ATA path in
            # disguise.  UHCI is the controller the native claim handles.
            lines += [
                "ata0-master: type=none",
                "ata0-slave: type=none",
                "usb_uhci: enabled=1",
                'usb_uhci: port1=disk, options1="path:%s, proto:bbb"' % os.path.abspath(self.usb),
            ]
            usb_port = 2
        else:
            lines += [
                'ata0-master: type=disk, mode=flat, path="%s"' % os.path.abspath(self.image),
                "ata0-slave: type=none",
            ]
        if self.usb_kbd:
            #
            # A real USB keyboard on the emulated UHCI controller.  The guest
            # side is UsbKbDxe -> ConSplitter -> the menu's key loop, i.e. a
            # different driver path from the 8042; the emulator side is the
            # usb_hid model, which registers itself as the "removable keyboard"
            # the device dispatcher offers each key to first.
            #
            if not self.usb:
                lines.append("usb_uhci: enabled=1")
            lines.append("usb_uhci: port%d=keyboard" % usb_port)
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

    def finish_now(self, reason: str = "killed") -> None:
        """Stop the emulator now and evaluate what it produced.

        Some screens (the install table after a write) keep repainting and
        never print a line that could be a stop marker, and the menu may start
        booting what was just installed.  The evidence is the capture so far,
        so there is nothing to wait for.
        """
        if self.process is not None and self.process.poll() is None:
            self.process.kill()
            try:
                self.process.wait(timeout=20)
            except subprocess.TimeoutExpired:
                pass
        for handle in (getattr(self, "stdout_handle", None), getattr(self, "stderr_handle", None)):
            if handle is not None:
                handle.close()
        self.stop_reason = reason
        self.stop = reason
        self.wall = round(time.time() - self.started, 1)
        time.sleep(0.5)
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
# Enter, Tab, Backspace, Esc, '+', '-', the cursor keys, and the two control
# bytes that select the delivery path (device dispatcher vs 8042) - see
# hw/bochs/patches/0003 and decode_keys() above.  `install-write` and friends
# use the cursor keys to move the install screen's disk selection;
# `usb-kbd` uses the path switch to drive the menu through UsbKbDxe.
# ---------------------------------------------------------------------------
def wait_ready(run: Run, args) -> bool:
    if run.wait(r"SSE42HV-BOOTMENU: menu ready entries=", args.boot_deadline, "menu"):
        time.sleep(1.0)  # the firmware's ConIn is installed just before this line
        return True
    run.problems.append("menu: no 'menu ready' marker within %ds" % args.boot_deadline)
    return False


def support_pages(run, label: str) -> int:
    """The [S] screen's page count, waited for and parsed once.

    `wait("support begin")` can return on a partially flushed line: Bochs
    writes COM1 through a buffered FILE*, so "support begin text-mode" and
    " cols=78 pages=1" can land in two writes.  The first hosted run that hit
    the window crashed on `.group(1)` of a None match (job 150763041393's
    sibling, run 49016106694), which aborts every later scenario in the job.
    So: wait for the COMPLETE header, parse it once, and record a problem
    instead of raising when it still does not match.
    """
    if not run.wait(r"support begin (text-mode cols=\d+|mode=\S+ cols=\d+) pages=\d+",
                    20, label):
        run.problems.append("%s: the support header never completed" % label)
        return 0
    text = run.capture()
    match = re.search(r"support begin mode=\S+ cols=\d+ pages=(\d+)", text) or \
        re.search(r"support begin text-mode cols=\d+ pages=(\d+)", text)
    if not match:
        run.problems.append("%s: the support header carries no page count" % label)
        return 0
    return int(match.group(1))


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
        else:
            run.expect("support opened with a page count",
                       r"support begin mode=\S+ cols=\d+ pages=[1-9]\d*")
        pages = support_pages(run, "support")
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
        run.wait(r"diag screen begin pages=\d+ lines=\d+", 30, "diag-header")
        match = re.search(r"diag screen begin pages=(\d+)", run.capture())
        pages = int(match.group(1)) if match else 0
        if not match:
            run.problems.append("diagnostics: the header carries no page count")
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

    This scenario deliberately leaves the selection on disk 0 and proves the
    other half of the screen: the scan table and its verdicts, the [V]
    verify-only read, and the write REFUSAL when the selected disk is the boot
    stick - refusing the medium it booted from is a safety property, not a
    missing assertion.  The operator path that moves the selection to the
    writable disk is `install-write`; the engine-level write/repair variants
    stay with the required `bootmenu-gpt` arm.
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


# ---------------------------------------------------------------------------
# Offline re-parse of a GPT install target.
#
# The screen is not evidence that bytes moved: the installer prints what it
# believes it did.  Every assertion below re-reads the image after the guest
# has been killed, using the independent readers in hw/install/mkgptdisk.py
# (structure, stage 1) and hw/release/verify_bootusb.py (FAT32), and compares
# against the bytes the stick actually carries.
# ---------------------------------------------------------------------------
ESP_FILES = ("EFILDR20", "EFIVAR.BIN", "Sse42HvDxe.efi", "EFI/BOOT/BOOTX64.EFI")


def read_bytes(path: str) -> bytes:
    with open(path, "rb") as handle:
        return handle.read()


def fat32_files(image_path: str, part_start: int) -> dict:
    image = verify_bootusb.Image(image_path)
    volume = verify_bootusb.Fat32(image, part_start)
    return {
        record["path"]: volume.read_file(record["cluster"], record["size"])
        for record in volume.walk(volume.root_cluster)
    }


def find_file(files: dict, name: str):
    """The ESP path, not the installer's backup copy of it.

    The install keeps the bytes it replaced under \\SSE42HV\\backup\\files\\
    with the same leaf name, so a case-insensitive leaf match would report the
    backup as "the file"; the path is what identifies it.
    """
    if name in files:
        return files[name]
    for key, value in files.items():
        if key.lower() == name.lower():
            return value
    return None


def find_backup(files: dict, leaf: str):
    for key, value in files.items():
        if key.lower().replace("\\", "/").endswith("backup/" + leaf.lower()):
            return value
    return None


def disk_snapshot(path: str) -> dict:
    """The bytes a later check compares against, taken before the guest runs."""
    data = read_bytes(path)
    report = mkgptdisk.verify(path)
    esp = (report.get("esp") or {}).get("first_lba", 0)
    return {
        "data": data,
        "sha256": hashlib.sha256(data).hexdigest(),
        "esp_lba": esp,
        "vbr": data[esp * 512:(esp + 1) * 512],
        "files": fat32_files(path, esp) if esp else {},
        "report": report,
    }


def disk_reparse(path: str) -> dict:
    data = read_bytes(path)
    report = mkgptdisk.verify(path)
    esp = (report.get("esp") or {}).get("first_lba", 0)
    return {
        "data": data,
        "report": report,
        "esp_lba": esp,
        "vbr": data[esp * 512:(esp + 1) * 512] if esp else b"",
        "files": fat32_files(path, esp) if esp else {},
        "stage1": mkgptdisk.stage1_bytes(),
    }


def assert_installed(run: Run, path: str, source: dict, before: dict) -> None:
    disk = disk_reparse(path)
    report = disk["report"]
    run.offline(
        "the disk re-parses as installed",
        bool(report["ok"]) and report["stage1"] == "ours",
        "problems=%s stage1=%s" % (report["problems"], report["stage1"]),
    )
    run.offline(
        "LBA 0 code area is the committed stage 1",
        disk["data"][0:446] == disk["stage1"],
        "sha256=%s" % hashlib.sha256(disk["data"][0:446]).hexdigest()[:16],
    )
    run.offline(
        "the protective MBR and its partition table survived",
        disk["data"][446:510] == before["data"][446:510],
    )
    vbr = disk["vbr"]
    hidden = struct.unpack_from("<I", vbr, 28)[0] if len(vbr) == 512 else -1
    run.offline(
        "the ESP boot sector is this build's GPT VBR",
        len(vbr) == 512
        and vbr[510:512] == b"\x55\xAA"
        and hidden == disk["esp_lba"]
        and struct.unpack_from("<I", vbr, 0x1FA)[0] == 0,
        "hidden=%d esp_lba=%d" % (hidden, disk["esp_lba"]),
    )
    run.offline(
        "the install rewrote the ESP boot sector",
        vbr != before["vbr"],
        "before=%s after=%s" % (hashlib.sha256(before["vbr"]).hexdigest()[:16],
                                hashlib.sha256(vbr).hexdigest()[:16]),
    )
    for name in ESP_FILES:
        got = find_file(disk["files"], name)
        #
        # \EFIVAR.BIN is the live NV store: the installer creates it only when
        # absent and never replaces it, so the pre-install bytes are what must
        # still be there.  The three code files must be the source bytes.
        #
        want = find_file(before["files"], name) if name == "EFIVAR.BIN" else find_file(source, name)
        run.offline(
            "the ESP's %s now holds %s" % (
                name, "its pre-install bytes" if name == "EFIVAR.BIN" else "the source bytes"),
            got is not None and want is not None and got == want,
            "esp=%s want=%s" % (
                "absent" if got is None else hashlib.sha256(got).hexdigest()[:16],
                "absent" if want is None else hashlib.sha256(want).hexdigest()[:16],
            ),
        )
    backup = {
        "sector0-33.bin": before["data"][0:34 * 512],
        "esp-vbr.bin": before["vbr"],
    }
    for name, want in backup.items():
        got = find_backup(disk["files"], name)
        run.offline(
            "\\SSE42HV\\backup\\%s is the pre-install byte range" % name,
            got == want,
            "got=%s" % ("absent" if got is None else str(len(got)) + " B"),
        )
    # The two files the install replaced were backed up first, and the backup
    # is a copy of the TARGET's own file (BackupBeforeWrite()), not of the copy
    # on the volume the menu booted from.  This scenario is exactly the case
    # that tells them apart: the target's driver and menu are this build plus a
    # trailing "STALE", so a backup taken from the stick would hold the stick's
    # bytes.  The assertion pins the TARGET's pre-install bytes - the property
    # that makes [U] an undo.  An earlier revision of this probe pinned the
    # stick's bytes instead, so it recorded the defect rather than catching it;
    # the red run 49014522130 (job 150763041393) is what that looked like once
    # the installer was fixed.
    for path, leaf in (("Sse42HvDxe.efi", "Sse42HvDxe.efi"),
                       ("EFI/BOOT/BOOTX64.EFI", "BOOTX64.EFI")):
        got = find_backup(disk["files"], "files/" + leaf)
        want = find_file(before["files"], path)
        run.offline(
            "\\SSE42HV\\backup\\files\\%s holds the TARGET's pre-install bytes" % leaf,
            got is not None and want is not None and got == want,
            "backup=%s target=%s" % (
                "absent" if got is None else hashlib.sha256(got).hexdigest()[:16],
                "absent" if want is None else hashlib.sha256(want).hexdigest()[:16],
            ),
        )


def assert_restored(run: Run, path: str, before: dict, source: dict) -> None:
    disk = disk_reparse(path)
    report = disk["report"]
    #
    # The pristine input deliberately carries one broken field (the ESP VBR's
    # BPB_HiddSec is 0, so the install has a boot sector to rewrite).  The
    # restore must bring that exact byte back, so structural "ok" is not the
    # test here - the bytes are.
    #
    run.offline(
        "the disk re-parses with stage 1 absent",
        report["stage1"] != "ours",
        "problems=%s stage1=%s" % (report["problems"], report["stage1"]),
    )
    run.offline("the MBR code area is zeroes again", disk["data"][0:446] == bytes(446))
    run.offline(
        "the protective MBR and its partition table survived",
        disk["data"][446:510] == before["data"][446:510],
    )
    run.offline("the ESP boot sector is the pre-install one", disk["vbr"] == before["vbr"])
    for name in ESP_FILES:
        got = find_file(disk["files"], name)
        #
        # [U] restores from \SSE42HV\backup\files, which now holds the TARGET's
        # own pre-install bytes for every file the install replaced, and
        # \EFIVAR.BIN was never replaced, so every one of the four must come
        # back as `before`.  `source` (the stick's copies) is deliberately not
        # accepted here: a restore that produced the stick's bytes would be the
        # old defect - our loader put back instead of the file it displaced.
        #
        want = find_file(before["files"], name)
        run.offline(
            "%s was restored to the target's pre-install bytes" % name,
            got is not None and want is not None and got == want,
            "esp=%s want=%s" % (
                "absent" if got is None else hashlib.sha256(got).hexdigest()[:16],
                "absent" if want is None else hashlib.sha256(want).hexdigest()[:16],
            ),
        )


def assert_untouched(run: Run, path: str, before: dict, label: str) -> None:
    after = read_bytes(path)
    run.offline(
        "%s wrote nothing (whole-image sha256 unchanged)" % label,
        hashlib.sha256(after).hexdigest() == before["sha256"],
        "before=%s after=%s" % (before["sha256"][:16], hashlib.sha256(after).hexdigest()[:16]),
    )
    report = mkgptdisk.verify(path, "absent")
    run.offline(
        "%s still re-parses as stage-1 absent" % label,
        report["stage1"] != "ours",
        "problems=%s" % report["problems"],
    )


def open_install_screen(run: Run, target_verdict: str = "stage 1 missing") -> bool:
    run.type("a")
    if not run.wait(r"SSE42HV-INSTALL: begin", 90, "install-screen"):
        run.problems.append("install: [A] did not open the screen")
        return False
    run.expect("the scan is read-only and says so", r"SSE42HV-INSTALL: begin \(read-only scan\)")
    run.expect("two disks were scanned", r"SSE42HV-INSTALL: disks=2")
    run.expect("disk 0 is the boot stick and the scan refuses it",
               r"SSE42HV-INSTALL: scan disk 0: .*verdict=not installable")
    run.expect("disk 1 is the target: verdict %s" % target_verdict,
               r"SSE42HV-INSTALL: scan disk 1: .*verdict=" + re.escape(target_verdict))
    run.screen("the table opens on disk 0", "Selected : disk 0")
    return True


def select_target(run: Run) -> bool:
    """Move the selection to disk 1 and prove each key moved it.

    The check starts at the byte the capture had before the key: the screen
    repaints the ``Selected : disk N`` row on every handled key, and a match
    against the whole file would pass on the initial disk-0 paint.  Returns
    False when a key did not move the row, so a caller does not go on to type
    a destructive word at a disk that was never selected.
    """
    def press(label: str, keys: str, fragment: str) -> bool:
        mark = run.mark()
        run.type(keys)
        words = [re.escape(word) for word in fragment.split()]
        if not run.wait(r"\W*".join(words), 20, label):
            run.problems.append("%s: the screen never repainted %r after the key"
                                % (label, fragment))
            return False
        run.screen(label, fragment, since=mark)
        return True

    steps = (
        ("Down moves the selection to disk 1", "\\D", "Selected : disk 1"),
        ("Up moves the selection back to disk 0", "\\U", "Selected : disk 0"),
        ("PageDown moves the selection to disk 1", "\\N", "Selected : disk 1"),
        ("PageUp moves the selection back to disk 0", "\\P", "Selected : disk 0"),
        ("Down selects the target for the operation", "\\D", "Selected : disk 1"),
    )
    for label, keys, fragment in steps:
        if not press(label, keys, fragment):
            return False
    return True


def scenario_install_write(args) -> list:
    """[A] -> cursor to disk 1 -> [I] -> type INSTALL -> the bytes moved.

    Disk 0 is the stick the menu booted from; the scan refuses it.  The only
    way to the writable target is a cursor key, which is what patch 0003 now
    injects.  The write is proven offline: the target is re-parsed after the
    guest is killed.
    """
    before = disk_snapshot(args.target)
    source = fat32_files(args.image, 2048)
    run = Run(args, args.tag, image=args.image, target=args.target)
    run.start()
    if not wait_ready(run, args):
        run.finish()
        return [run]
    if not open_install_screen(run):
        run.finish()
        return [run]
    if not select_target(run):
        # The selection never left the stick: prove the failed attempt wrote
        # nothing at all before stopping.
        run.finish_now("cursor-not-delivered")
        assert_untouched(run, args.target, before, "the stuck selection")
        return [run]

    run.type("i")
    if not run.wait(r"CONFIRM INSTALL", 60, "install-confirm"):
        run.problems.append("install: [I] did not open the confirmation screen")
    run.expect("the confirmation names the selected disk", r"\|\s+Disk\s+:\s+disk 1")
    run.expect("the confirmation asks for the typed word",
               r"Type INSTALL and press Enter to proceed")
    mark = run.mark()
    run.type("INSTALL\\n", interval=0.6)
    if not run.wait(r"SSE42HV-INSTALL: install status=", 240, "install-write"):
        run.problems.append("install: the typed confirmation never reached a write")
    run.expect("the write ran on the selected disk, never on the stick",
               r"SSE42HV-INSTALL: install begin disk=1", since=mark)
    run.forbid("the boot stick was never written", r"SSE42HV-INSTALL: install begin disk=0")
    run.expect("the write reported success", r"SSE42HV-INSTALL: install status=Success verified=1")
    run.expect("the installer's own read-back verified the bytes",
               r"detail=.*read-back verified")
    run.expect("the installer wrote at least one ESP file",
               r"detail=.*[1-9]\d* written")
    # The product's own classifier must re-read the written disk as healthy.
    # The table row it repaints is the evidence; the install screen never
    # prints a line a stop marker could match, so stop the emulator instead.
    run.type(" ")
    mark = run.mark()
    run.type("r")
    time.sleep(30)
    run.screen("the re-scan re-read the written disk as healthy",
               "Verdict : healthy", since=mark)
    run.finish_now("install-rescanned")
    assert_installed(run, args.target, source, before)
    need_keys(run, 12, "install-write")
    return [run]


def scenario_uninstall(args) -> list:
    """[A] -> disk 1 -> [U] -> type UNINSTALL -> the pre-install bytes return."""
    run = Run(args, args.tag, image=args.image, target=args.target)
    run.start()
    if not wait_ready(run, args):
        run.finish()
        return [run]
    if not open_install_screen(run, "healthy"):
        run.finish()
        return [run]
    if not select_target(run):
        run.finish_now("cursor-not-delivered")
        return [run]
    run.type("u")
    if not run.wait(r"CONFIRM UNINSTALL", 60, "uninstall-confirm"):
        run.problems.append("uninstall: [U] did not open the confirmation screen")
    mark = run.mark()
    run.type("UNINSTALL\\n", interval=0.55)
    if not run.wait(r"SSE42HV-INSTALL: uninstall status=", 240, "uninstall"):
        run.problems.append("uninstall: the typed confirmation never reached the restore")
    run.expect("the uninstall ran on the selected disk", r"uninstall begin disk=1", since=mark)
    run.expect("the uninstall reported success", r"uninstall status=Success")
    run.expect("its detail says what it read back",
               r"detail=restored: MBR code bytes yes, ESP boot sector yes, [1-9]\d* file\(s\)")
    run.expect("the verdict is stage 1 missing again",
               r"verdict is now stage 1 missing")
    run.screen("it restored the MBR", "restored MBR yes")
    run.screen("it restored the ESP boot sector", "restored boot sector yes")
    run.expect("it restored the files it replaced", r"restored files [1-9]\d*")
    run.type(" ")
    mark = run.mark()
    run.type("r")
    time.sleep(30)
    run.screen("the re-scan re-read the restored disk as stage 1 missing",
               "Verdict : stage 1 missing", since=mark)
    run.finish_now("uninstall-rescanned")
    if args.pristine:
        assert_restored(run, args.target, disk_snapshot(args.pristine),
                        fat32_files(args.image, 2048))
    need_keys(run, 12, "uninstall")
    return [run]


def scenario_verify_only(args) -> list:
    """[A] -> disk 1 -> [V]: the ESP is read and digested, and nothing is written."""
    before = disk_snapshot(args.target)
    run = Run(args, args.tag, image=args.image, target=args.target)
    run.start()
    if not wait_ready(run, args):
        run.finish()
        return [run]
    if not open_install_screen(run):
        run.finish()
        return [run]
    if not select_target(run):
        run.finish_now("cursor-not-delivered")
        return [run]
    mark = run.mark()
    run.type("v")
    if not run.wait(r"SSE42HV-INSTALL: verify-only verdict=", 120, "verify"):
        run.problems.append("verify-only: [V] produced no verdict")
    run.expect("the verify ran on the selected disk", r"verify-only disk=1", since=mark)
    run.expect("it reported the ESP's byte comparison rather than only a list",
               r"verify-only contents bytes=\d+ .*compared=\d+ differ=0")
    run.expect("the result screen says no write was performed",
               r"VERIFY ONLY \(no write was performed\)")
    run.forbid("verify-only did not start an install", r"SSE42HV-INSTALL: install begin")
    run.forbid("verify-only did not start an uninstall", r"SSE42HV-INSTALL: uninstall begin")
    run.finish(r"SSE42HV-INSTALL: verify-only verdict=")
    assert_untouched(run, args.target, before, "verify-only")
    need_keys(run, 7, "verify-only")
    return [run]


def scenario_install_badword(args) -> list:
    """[A] -> disk 1 -> [I] -> type a word that is not INSTALL: nothing is written."""
    before = disk_snapshot(args.target)
    run = Run(args, args.tag, image=args.image, target=args.target)
    run.start()
    if not wait_ready(run, args):
        run.finish()
        return [run]
    if not open_install_screen(run):
        run.finish()
        return [run]
    if not select_target(run):
        run.finish_now("cursor-not-delivered")
        return [run]
    run.type("i")
    if not run.wait(r"CONFIRM INSTALL", 60, "install-confirm"):
        run.problems.append("badword: [I] did not open the confirmation screen")
    mark = run.mark()
    run.type("INSTALLX\\n", interval=0.55)
    if not run.wait(r"SSE42HV-INSTALL: confirmation word did not match", 60, "badword"):
        run.problems.append("badword: the wrong word was not rejected")
    run.expect("the guard names the mismatch instead of accepting it",
               r"SSE42HV-INSTALL: confirmation word did not match", since=mark)
    run.forbid("the guard did not start the write", r"SSE42HV-INSTALL: install begin", since=mark)
    run.type("\\e")
    run.expect("the cancel path was taken", r"SSE42HV-INSTALL: confirmation cancelled")
    run.finish(r"SSE42HV-INSTALL: confirmation cancelled")
    assert_untouched(run, args.target, before, "the wrong confirmation word")
    need_keys(run, 11, "install-badword")
    return [run]


def usb_native_claim(run: Run) -> None:
    """Open [U]'s one-way door with the 8042, re-requesting a lost key.

    Both keys that open the door are injected through the 8042 - the native
    stack, ``UsbKbDxe`` included, is ``[Depex]``-gated on the policy protocol
    ``[U]`` installs, so a USB keyboard cannot open it.  The rig can lose one of
    those two keys exactly as it loses a USB one (the confirmation prompt waits
    30 s for its ``[Y]`` and then cancels), so the request is re-issued.
    """
    for attempt in range(1, 5):
        run.type("u")
        if not run.wait(r"USB native requested", 20, "usb-request"):
            continue
        time.sleep(1.0)
        run.type("y")
        if run.wait(r"USB native confirmation accepted", 40, "usb-confirm"):
            if attempt > 1:
                run.evidence.append(
                    "RETRY %s: [U] had to be requested %d times before [Y] "
                    "reached the confirmation prompt" % (run.tag, attempt))
            return

    run.problems.append(
        "%s: [U] was requested 4 times and the confirmation was never accepted" % run.tag)


def usb_claim_storage_boot(args) -> Run:
    """The machine class ``[U]`` exists for - a USB stick behind UHCI.

    The claim must publish it: new BlockIo handle(s) from the native stack and a
    volume, and the menu must say so.  There is **no USB keyboard** here on
    purpose: the door is opened with the 8042 (on a USB-booted menu that is the
    BIOS's own legacy emulation), and the point of this class is the storage
    half.

    **Not part of the required arm.**  Bochs' BOT model stalls: the claim
    publishes the disk, its partition and a FAT32 SFS on some runs (measured:
    `blocks 2->4 new_blocks=2 volumes 1->1 entries=2`, `sfs=1`, `USB native
    OK`), and on most runs the post-claim reads stop making progress and the
    menu never reaches its result line - the gap `hw/duet/README.md` and
    `docs/CAPABILITIES.md` already record.  A required arm cannot assert through
    an intermittent emulator stall, so the scenario stays here as the fixture
    that proves the firmware path when the model cooperates, and the volume
    assertion is carried by the board and by the ``usb`` scenario.
    """
    tag = args.tag
    run = Run(args, tag, image=args.image, usb=args.image)
    run.start()
    if not wait_ready(run, args):
        run.finish()
        return run
    run.expect("the text console is the assertion surface",
               r"gfx menu skipped - no GOP/VBE graphics mode")
    run.evidence.append(
        "MACHINE CLASS %s: a USB mass-storage device is attached and no USB "
        "keyboard, so [U] must publish the stick" % tag)

    claim_mark = run.mark()
    usb_native_claim(run)
    run.expect("the claim was attempted", r"SSE42HV-BOOTMENU: USB native begin",
               since=claim_mark)
    run.expect("a controller was found and connected",
               r"USB native claim status=Success controllers=[1-9]\d*", since=claim_mark)
    run.expect("the native stack published the USB stick as new block device(s)",
               r"USB native result blocks \d+->\d+ new_blocks=[1-9]\d* volumes "
               r"\d+->\d+ entries=\d+", since=claim_mark)
    run.expect("the menu reports the volume the claim published",
               r"USB native OK - native mass storage published \d+ block\(s\), "
               r"[1-9]\d* volume\(s\)", since=claim_mark)
    run.forbid("the claim did not fail on a machine with USB storage",
               r"USB native FAILED", since=claim_mark)
    run.finish(r"USB native (OK|FAILED)")
    need_keys(run, 2, tag)
    return run


def usb_kbd_disarm_countdown(run: Run) -> None:
    """Set Timeout=0 ("wait for a key") through the product's own [C] screen.

    The fixture boots with the built-in 10 s countdown.  This arm drives one
    screen after another with keys the rig can lose, and a countdown turning a
    lost key into "the timer booted entry 1" would report the wrong failure (it
    is what made the first hosted run unreadable).  Disarming it is a *product*
    action - [C], ``0``, Enter, `ConfigSave` - and the keys here are redundant
    on purpose: a second ``c`` lands inside the settings screen and is ignored,
    a second ``0`` re-enters ``0``, and a second Enter only re-saves the same
    value, so a duplicated key cannot derail the step while a lost one can.
    """
    opened = False
    for attempt in range(1, 9):
        run.type("c")
        if run.wait(r"settings begin timeout=\d+ default=\S+", 2.0, "settings"):
            opened = True
            if attempt > 1:
                run.evidence.append(
                    "RETRY %s: [C] needed %d injections to open (the rig lost the "
                    "earlier ones)" % (run.tag, attempt))
            break
    if not opened and not run.wait(r"settings begin timeout=\d+ default=\S+", 60, "settings"):
        run.problems.append("%s: [C] never opened the settings screen" % run.tag)
        return

    run.type("0")
    run.type("0")
    if not run.wait(r"settings timeout=0 \(not saved yet\)", 20, "settings-0"):
        run.problems.append("%s: the settings screen did not take the '0' key" % run.tag)

    for attempt in range(1, 4):
        run.type("\\n")
        if run.wait(r"config: saved \S*BOOTMENU\.CFG.*timeout=0 default=", 30, "settings-saved"):
            run.evidence.append(
                "OK %s: the countdown is disarmed through the product's own [C] "
                "screen (Timeout=0, saved)" % run.tag)
            return

    run.problems.append("%s: the Timeout=0 edit was never saved" % run.tag)


def usb_kbd_boot(args) -> Run:
    """The keyboard-only machine, whose ``[U]`` correctly finds nothing.

    The claim publishes no volume, and that is the expected answer - so the
    scenario asserts it.  But a failed ``[U]`` is the state whose only recovery
    is a reboot, so the menu must survive it: it must still read keys, still
    open its screens, and still boot.  Every assertion after the claim is that
    requirement.
    """
    tag = args.tag
    run = Run(args, tag, image=args.image, usb_kbd=True)
    run.start()
    if not wait_ready(run, args):
        run.finish()
        return run
    run.expect("the text console is the assertion surface",
               r"gfx menu skipped - no GOP/VBE graphics mode")
    run.expect_log("the emulated USB keyboard is attached to the UHCI controller",
                   r"USB/PS2 Keyboard")
    run.evidence.append(
        "MACHINE CLASS %s: the only USB device is the keyboard, so [U] must "
        "publish no volume and must leave the menu usable" % tag)

    # Disarm the countdown before anything a lost key can hurt.
    usb_kbd_disarm_countdown(run)

    claim_mark = run.mark()
    usb_native_claim(run)
    run.expect("the claim was attempted", r"SSE42HV-BOOTMENU: USB native begin",
               since=claim_mark)
    run.expect("a controller was found and connected",
               r"USB native claim status=Success controllers=[1-9]\d*", since=claim_mark)
    run.expect("the claim reached its measurement",
               r"USB native result blocks \d+->\d+ new_blocks=\d+ volumes \d+->\d+ entries=\d+",
               since=claim_mark)
    run.expect("the claim published no volume, because this machine has no USB storage",
               r"USB native result blocks \d+->\d+ new_blocks=0 volumes "
               r"\d+->\d+ entries=\d+", since=claim_mark)
    run.expect("the menu names the failure, and that the recovery is a reboot",
               r"USB native FAILED - the native stack published no volume; the BIOS "
               r"USB emulation is gone for this boot - REBOOT to restore it",
               since=claim_mark)
    run.forbid("the claim never claimed to have published a volume",
               r"USB native OK - native mass storage published", since=claim_mark)
    run.screen("the operator is told the recovery is a reboot",
               "REBOOT to restore the BIOS USB emulation", since=claim_mark)

    # ------------------------------------------------------------------
    # Everything below must travel the USB keyboard, on a menu that the failed
    # claim must NOT have disturbed.
    # ------------------------------------------------------------------
    run.type("\\1")
    keys_before_switch = run.keys_sent - 1
    run.key_until("\\D", r"timer reset to \d+ s .*by key scan=0x2 char=0x0", 60,
                  "%s: the menu still reads keys after [U]" % tag)
    run.key_until("\\U", r"timer reset to \d+ s .*by key scan=0x1 char=0x0", 60,
                  "%s: the menu reads the second key from the USB keyboard" % tag)

    # [S]: every page, paged with the USB keyboard.
    if run.key_until("s", r"support begin (text-mode|mode=\S+ cols=\d+)", 120,
                     "%s: [S] still opens after [U]" % tag):
        run.expect("support opened with a page count",
                   r"support begin (text-mode cols=\d+|mode=\S+ cols=\d+) pages=[1-9]\d*")
        pages = support_pages(run, "support")
        for page in range(1, pages + 1):
            run.screen("support page %d footer" % page, "Page %d of %d" % (page, pages))
            if page < pages:
                run.key_until(" ", r"Page\W*%d\W*of\W*%d" % (page + 1, pages), 120,
                              "%s: support page %d" % (tag, page + 1))
        # The last page needs a key too: "Page N of N - [Any key] Back to menu".
        run.key_until(" ", r"support end", 60, "%s: support returned to the menu" % tag)

    # [D]: every page.
    if run.key_until("d", r"diag screen begin pages=\d+ lines=\d+", 120,
                     "%s: [D] still opens after [U]" % tag):
        match = re.search(r"diag screen begin pages=(\d+)", run.capture())
        pages = int(match.group(1)) if match else 0
        if not match:
            run.problems.append("%s: the diagnostics header carries no page count" % tag)
        for page in range(1, pages + 1):
            run.expect("diagnostics page %d of %d was painted" % (page, pages),
                       r"diag screen page=%d of=%d" % (page, pages))
            if page < pages:
                run.key_until(" ", r"diag screen page=%d of=%d" % (page + 1, pages), 120,
                              "%s: diagnostics page %d" % (tag, page + 1))
        # The last page also closes on a key ("[Any key] next page / [Esc] back").
        run.key_until(" ", r"diag screen end", 60,
                      "%s: diagnostics returned to the menu" % tag)

    # [Enter] boots the payload.  This is the "it must still be able to boot"
    # half: the same menu, after a [U] that found nothing, boots on request.
    boot_mark = run.mark()
    run.key_until("\\n", r"SSE42HV-PROBE-PAYLOAD: started", 240,
                  "%s: Enter still boots the payload after [U]" % tag)
    run.expect("the menu started the selected path", r"SSE42HV-BOOTMENU: boot path=",
               since=boot_mark)
    run.forbid("the boot was the operator's Enter, not the countdown",
               r"timeout - booting entry")
    run.finish(r"SSE42HV-PROBE-PAYLOAD: started")

    # The routing proof: every key after the switch was consumed by the USB
    # keyboard, and none fell through to the 8042.
    routed = len(re.findall(r"usb_handled=1", run.stderr_text()))
    fell_through = len(re.findall(r"usb_handled=0", run.stderr_text()))
    #
    # keys_sent counts the route-switch control byte too, which is not a key;
    # every real key emits a press and a release, hence the 2x.
    #
    keys_after_switch = run.keys_sent - keys_before_switch - 1
    run.offline(
        "the emulator routed every key after the switch to the USB keyboard",
        routed >= 2 * keys_after_switch,
        "usb_handled=1 lines=%d, real keys after the switch=%d"
        % (routed, keys_after_switch),
    )
    run.offline("no key after the switch fell through to the 8042", fell_through == 0,
                "usb_handled=0 lines=%d" % fell_through)
    run.expect_stderr("the injector switched to the device dispatcher",
                      r"keyinject: route=dispatcher")
    need_keys(run, 14, tag)
    return run


def scenario_usb_storage(args) -> list:
    """[U] with a USB stick attached: the claim must publish it.

    Not in the required arm - see `usb_claim_storage_boot`: Bochs' BOT model
    stalls on most runs, so this class is the fixture, not the gate.
    """
    return [usb_claim_storage_boot(args)]


def scenario_usb_kbd(args) -> list:
    """``[U]`` on a keyboard-only machine must leave the menu usable.

    **The fixture is the no-storage machine, on purpose.**  The boot disk is ATA
    and the UHCI port holds only the keyboard, so ``[U]`` publishes no USB volume
    and that is the *correct* answer: the first hosted run of this arm (run
    49020024193, job 15078671176) recorded `blocks 2->2 new_blocks=0 volumes
    1->1` and `USB native FAILED - the native stack published no volume`, and
    the scenario demanded a volume from a machine that has none.  It now asserts
    what the machine must do instead: `new_blocks=0`, the FAILED record, and the
    `REBOOT to restore` recovery.

    **And because a failed `[U]` is the state whose only recovery is a reboot,
    the menu must survive it**: every assertion after the claim is that the menu
    still reads keys, still opens `[S]`/`[D]`, and can still boot.  That is a
    user-facing requirement, not a test convenience - an operator whose `[U]`
    failed must be able to boot something else, or read `[D]`, without
    rebooting first.

    The USB stack is depex-gated on the policy protocol [U] installs, so the
    door itself is opened with the 8042; from the next key on the injector
    addresses the device dispatcher, the emulated USB keyboard consumes every
    key, and the 8042 sees none of them.  The emulator records that routing
    decision on stderr (``keyinject-route: ... usb_handled=1``) and the probe
    fails on a single ``usb_handled=0`` - a run whose keys actually travelled
    the PS/2 path cannot pass by looking like this one.

    Keys after the switch are delivered with ``key_until``: the rig's injection
    is lossy when the runner emulates slowly (see that helper - measured on the
    same hosted run, where four of the six keys after ``[U]`` were consumed by
    the emulated HID model and never reached the guest), so a lost key is
    re-injected and the retry is recorded.  The countdown is disarmed through
    the product's own `[C]` screen (`Timeout=0`) first, so a lost key can
    neither be masked by the timer booting the entry nor turn this arm into a
    race with it.
    """
    return [usb_kbd_boot(args)]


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
    # The operator write path: [A] -> cursor -> [I] -> INSTALL, and back.
    "install-write": scenario_install_write,
    "uninstall": scenario_uninstall,
    "verify-only": scenario_verify_only,
    "install-badword": scenario_install_badword,
    # The same menu driven through UsbKbDxe instead of the 8042, on a machine
    # whose only USB device is the keyboard.
    "usb-kbd": scenario_usb_kbd,
    # [U] with a USB stick: the claim publishes it.  NOT in the required arm -
    # Bochs' BOT model stalls on most runs (see scenario_usb_storage).
    "usb-storage": scenario_usb_storage,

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
    parser.add_argument("--pristine", default="",
                        help="copy of the target before any install (the restore reference)")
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
