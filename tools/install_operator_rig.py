#!/usr/bin/env python3
"""Drive the shipped `[A]` installer operator path by key injection.

The required `rig.yml` `bootmenu-gpt` job calls `InstallScan`/`InstallApply`/
`InstallUninstall` from test-only `SSE42HV_BOOTMENU_INSTALL_AUTOTEST` builds, so
the write engine is gated.  It never presses `I` or `U`, and it never types the
confirmation words: `ShowInstall()`'s key loop and `InstallAskWord()` are
bypassed.  This rig is the missing half.

It boots the **shipped** boot manager (no test-only install define) from a GPT
disk whose ESP is ready but has no stage 1 (`mkgptdisk.py --zero-stage1`, the
same input the CI autotest uses), then injects real key scancodes through the
project's Bochs patch `0003` (`BX_KEYINJECT`):

    boot A: [A] -> I -> type INSTALL + Enter
    boot B: [A] -> V -> [A] -> U -> type UNINSTALL + Enter -> [A] -> V
            -> [A] -> I -> type a wrong word + Enter, then Esc (refusal)

**What is asserted is disk state, not key acceptance.**  After each boot the raw
image is parsed offline:

  * boot A: stage 1 is the committed 446 bytes, the backup
    `\\SSE42HV\\backup\\sector0-33.bin` equals the 34 sectors captured before
    the run, `\\SSE42HV\\backup\\esp-vbr.bin` equals the original ESP boot
    sector, and the loader/driver/menu are still the input bytes.
    `\\EFIVAR.BIN` is DUET's live NV store, so it is checked by size;
  * boot B: `V` reported `healthy` on the installed disk; after `U`, stage 1 is
    zeroes again, the original ESP boot sector is back, the fixed files are
    still the input bytes, and a second `V` reports `stage 1 missing` (so the
    verify screen is reading the disk, not a canned string).  The wrong word
    that follows leaves stage 1 zeroed and logs no install operation.

The confirmation word is the operator's typed gate, and the screen and COM1
markers (`SSE42HV-INSTALL: ...`) are recorded in the log as the operation
record, but every pass/fail decision below is made from the image bytes.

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

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, ".."))
# The task worktree lives at <workspace>/tmp/<task>/repo, one level deeper than
# the shared <workspace>/work/Sse42HvDxe checkout that capture_screens.py
# assumes, so the workspace root is three levels up from the repo here.
WORKSPACE = os.path.normpath(os.path.join(REPO, "..", "..", ".."))
INSTALL = os.path.join(REPO, "hw", "install")
DEFAULT_BOCHS = os.path.join(
    WORKSPACE, "out", "bochs-p8", "obj-release", "bochs.exe")
FALLBACK_BOCHS = os.path.join(
    WORKSPACE, "edkenv", "Bochs", "bochs", "obj-release", "bochs.exe")
OVMF_CANDIDATES = [
    os.path.join(WORKSPACE, "work", "Sse42HvDxe", "out", "ci-rig-2cpu",
                 "ovmf", "OVMF.fd"),
    os.path.join(WORKSPACE, "edkenv", "edk2", "Build", "OvmfX64",
                 "RELEASE_GCC5", "FV", "OVMF.fd"),
]

sys.path.insert(0, HERE)
sys.path.insert(0, INSTALL)
import capture_screens  # noqa: E402  (Run, build_stick, build_target, text helpers)
import mkgptdisk        # noqa: E402  (stage1_bytes)

OUT = os.path.join(REPO, "out", "operator-rig")
BUILD = os.path.join(OUT, "build")
DRIVER = os.path.join(BUILD, "efi", "Sse42HvDxe_prod.efi")
MENU = os.path.join(BUILD, "menu", "shipped", "Sse42HvBootMenu.efi")
TARGET = os.path.join(OUT, "target.img")
LOG = os.path.join(OUT, "install-operator-rig.log")

OVMF_BOCHSRC = """\
megs: 1024
romimage: file="{ovmf}", address=0xffc00000
vgaromimage: file="{vgarom}"
cpu: count=1, model=core2_penryn_t9600, ips=400000000
display_library: nogui
pci: enabled=1, chipset=i440fx
vga: extension=vbe
fw_cfg: enabled=1
ata0: enabled=1, ioaddr1=0x1f0, ioaddr2=0x3f0, irq=14
ata0-master: type=disk, mode=flat, path="{disk0}"
ata0-slave: type=none
ata1: enabled=1, ioaddr1=0x170, ioaddr2=0x370, irq=15
ata1-master: type=none
ata1-slave: type=none
boot: disk
com1: enabled=1, mode=file, dev="{com1}"
log: "{log}"
panic: action=report
error: action=report
clock: sync=none, time0=local
port_e9_hack: enabled=1
"""

ESP_FILES = [
    "EFILDR20",
    "EFIVAR.BIN",
    "Sse42HvDxe.efi",
    "EFI/BOOT/BOOTX64.EFI",
]
#
# EFIVAR.BIN is DUET's live variable store: the firmware writes variables on
# every boot, so its bytes are not expected to survive a reboot.  The installer
# creates it only when it is absent and never rewrites it, with no backup of it,
# so the rig checks its size, not its bytes.  The other three are the chain's
# fixed files and are compared byte-for-byte.
ESP_FILES_STABLE = [
    "EFILDR20",
    "Sse42HvDxe.efi",
    "EFI/BOOT/BOOTX64.EFI",
]
NV_STORE_BYTES = 16384
BACKUP_SECTORS = "SSE42HV/backup/sector0-33.bin"
BACKUP_VBR = "SSE42HV/backup/esp-vbr.bin"

FAILED = []
OVMF_FW = ""


# ---------------------------------------------------------------------------
# helpers
# ---------------------------------------------------------------------------

def say(text=""):
    print(text)
    with open(LOG, "a", encoding="utf-8") as handle:
        handle.write(text + "\n")


def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def run(args, quiet=True):
    result = subprocess.run(args, capture_output=True, text=True)
    if result.returncode != 0:
        sys.stdout.write(result.stdout)
        sys.stdout.write(result.stderr)
        raise SystemExit("command failed (%d): %s"
                         % (result.returncode, " ".join(args)))
    return result.stdout


def read_bytes(path):
    with open(path, "rb") as handle:
        return handle.read()


def write_bytes(path, data):
    with open(path, "wb") as handle:
        handle.write(data)


def read_sector(image, lba):
    with open(image, "rb") as handle:
        handle.seek(lba * 512)
        return handle.read(512)


def verify_image(image, require):
    """Run the installer's own structural verifier and return its JSON."""
    out = run([sys.executable, os.path.join(INSTALL, "mkgptdisk.py"),
               "--verify", image, "--require", require])
    return json.loads(out)


def extract(image, esp_path, destination):
    """Extract one ESP file; returns False when it does not exist."""
    if os.path.exists(destination):
        os.remove(destination)
    result = subprocess.run(
        [sys.executable, os.path.join(INSTALL, "patch_espfile.py"),
         "--image", image, "--path", esp_path, "--read-to", destination],
        capture_output=True, text=True)
    if result.returncode != 0 or not os.path.exists(destination):
        return False
    return True


def check(label, condition, detail=""):
    if condition:
        say("PASS  %s%s" % (label, (": " + detail) if detail else ""))
    else:
        say("FAIL  %s%s" % (label, (": " + detail) if detail else ""))
        FAILED.append(label)
    return condition


def com1(run_obj):
    return capture_screens.read_text(run_obj.com1)


def wait_new(run_obj, pattern, since=0, timeout=600, what=""):
    """Wait for a marker that appears *after* `since` characters of COM1.

    Without the offset a later `wait` matches a line left over from an earlier
    screen (`verify-only verdict=healthy` is still in COM1 when the post-
    uninstall verify starts), so the rig would act before the key was
    processed and the rest of the sequence would be off by one key.
    """
    deadline = time.time() + timeout
    while time.time() < deadline:
        text = com1(run_obj)[since:]
        if re.search(pattern, text):
            return
        if "Watchdog Timer resetting system" in text:
            raise SystemExit("%s: OVMF watchdog reset the machine before %r; "
                             "COM1 tail:\n%s"
                             % (what or run_obj.tag, pattern,
                                "\n".join(text.splitlines()[-20:])))
        if run_obj.proc is not None and run_obj.proc.poll() is not None:
            break
        time.sleep(0.5)
    raise SystemExit("%s: did not see %r within %ss; COM1 tail:\n%s"
                     % (what or run_obj.tag, pattern, timeout,
                        "\n".join(com1(run_obj).splitlines()[-20:])))


def wait_for(run_obj, pattern, timeout=600, what=""):
    wait_new(run_obj, pattern, 0, timeout, what)


def offset(run_obj):
    """The COM1 length to pass as `since` before injecting the next keys."""
    return len(com1(run_obj))


def snapshot_pre(image):
    """Everything the assertions compare against, taken before any boot."""
    manifest = json.loads(read_bytes(os.path.splitext(image)[0] + ".json"))
    esp_lba = manifest["gpt"]["esp_first_lba"]
    pre = {
        "sha256": sha256(image),
        "sector0": read_sector(image, 0),
        "sectors_0_33": read_bytes(image)[: 34 * 512],
        "vbr": read_sector(image, esp_lba),
        "esp_lba": esp_lba,
        "files": {},
    }
    directory = os.path.join(OUT, "pre")
    os.makedirs(directory, exist_ok=True)
    for name in ESP_FILES:
        path = os.path.join(directory, name.replace("/", "_"))
        if not extract(image, name, path):
            raise SystemExit("input image has no %s" % name)
        pre["files"][name] = path
    return pre


def snapshot_pre_from_installed(image):
    """Reconstruct the pre-install snapshot from an installed disk.

    `InstallApply()` writes `\\SSE42HV\\backup\\sector0-33.bin` (the 34 sectors
    it was about to change) and `esp-vbr.bin` (the ESP boot sector) before the
    first write, and never overwrites them.  On a disk boot A has installed,
    those two files are the pre-run bytes.  The four ESP files are the ones
    saved by `snapshot_pre()` (the install skipped them as identical).
    """
    manifest = json.loads(read_bytes(os.path.splitext(image)[0] + ".json"))
    esp_lba = manifest["gpt"]["esp_first_lba"]
    saved = os.path.join(OUT, "pre")
    directory = os.path.join(OUT, "reused")
    os.makedirs(directory, exist_ok=True)
    sectors = os.path.join(directory, "sector0-33.bin")
    vbr = os.path.join(directory, "esp-vbr.bin")
    if not extract(image, BACKUP_SECTORS, sectors):
        raise SystemExit("no backup on the installed disk: run boot A first")
    if not extract(image, BACKUP_VBR, vbr):
        raise SystemExit("no VBR backup on the installed disk: run boot A first")
    pre = {
        "sha256": "",
        "sector0": read_bytes(sectors)[:512],
        "sectors_0_33": read_bytes(sectors),
        "vbr": read_bytes(vbr),
        "esp_lba": esp_lba,
        "files": {},
    }
    for name in ESP_FILES:
        path = os.path.join(saved, name.replace("/", "_"))
        if not os.path.isfile(path):
            raise SystemExit("missing saved pre-run file %s" % path)
        pre["files"][name] = path
    return pre


def assert_installed(image, pre, phase):
    say("")
    say("=== disk state after %s ===" % phase)
    report = verify_image(image, "installed")
    check("%s: mkgptdisk --require installed" % phase, report["ok"],
          json.dumps(report["problems"]))
    stage1 = read_sector(image, 0)[:446]
    check("%s: LBA 0 code area is the committed stage 1" % phase,
          stage1 == mkgptdisk.stage1_bytes(),
          "sha256 " + hashlib.sha256(stage1).hexdigest()[:16])
    check("%s: partition table and 0x55AA preserved" % phase,
          read_sector(image, 0)[446:] == pre["sector0"][446:])

    directory = os.path.join(OUT, "after-" + phase)
    os.makedirs(directory, exist_ok=True)
    backup = os.path.join(directory, "sector0-33.bin")
    check("%s: backup sector0-33.bin created by the operator install" % phase,
          extract(image, BACKUP_SECTORS, backup)
          and read_bytes(backup) == pre["sectors_0_33"],
          "17,408 B equal to the pre-run sectors")
    backup_vbr = os.path.join(directory, "esp-vbr.bin")
    check("%s: backup esp-vbr.bin equals the pre-run boot sector" % phase,
          extract(image, BACKUP_VBR, backup_vbr)
          and read_bytes(backup_vbr) == pre["vbr"])
    for name in ESP_FILES_STABLE:
        path = os.path.join(directory, name.replace("/", "_"))
        ok = extract(image, name, path) and read_bytes(path) == read_bytes(
            pre["files"][name])
        check("%s: %s is the input bytes" % (phase, name), ok)
    nv = os.path.join(directory, "EFIVAR.BIN")
    check("%s: \\EFIVAR.BIN is the %d-byte NV store (live bytes not compared)"
          % (phase, NV_STORE_BYTES),
          extract(image, "EFIVAR.BIN", nv)
          and os.path.getsize(nv) == NV_STORE_BYTES)


def assert_restored(image, pre, phase):
    say("")
    say("=== disk state after %s ===" % phase)
    report = verify_image(image, "absent")
    check("%s: mkgptdisk --require absent" % phase, report["ok"],
          json.dumps(report["problems"]))
    check("%s: LBA 0 code area is zeroes again" % phase,
          read_sector(image, 0)[:446] == bytes(446),
          "the 446 bytes the install wrote are gone")
    check("%s: partition table and 0x55AA still preserved" % phase,
          read_sector(image, 0)[446:] == pre["sector0"][446:])
    check("%s: ESP boot sector equals the pre-run bytes" % phase,
          read_sector(image, pre["esp_lba"]) == pre["vbr"])
    directory = os.path.join(OUT, "after-" + phase)
    os.makedirs(directory, exist_ok=True)
    for name in ESP_FILES_STABLE:
        path = os.path.join(directory, name.replace("/", "_"))
        ok = extract(image, name, path) and read_bytes(path) == read_bytes(
            pre["files"][name])
        check("%s: %s is unchanged" % (phase, name), ok)
    nv = os.path.join(directory, "EFIVAR.BIN")
    check("%s: \\EFIVAR.BIN is still the %d-byte NV store" % (phase, NV_STORE_BYTES),
          extract(image, "EFIVAR.BIN", nv)
          and os.path.getsize(nv) == NV_STORE_BYTES)
    # The backup is the recovery image and survives the uninstall by design.
    backup = os.path.join(directory, "sector0-33.bin")
    check("%s: the recovery backup still holds the pre-run sectors" % phase,
          extract(image, BACKUP_SECTORS, backup)
          and read_bytes(backup) == pre["sectors_0_33"])


# ---------------------------------------------------------------------------
# the three boots
# ---------------------------------------------------------------------------

def boot(tag, image):
    """Boot the target as the only disk under OVMF.

    The input disk has no stage 1, so it is not BIOS-bootable - and that is
    exactly the installer's input state.  Under UEFI the firmware reads the
    GPT and loads \\EFI\\BOOT\\BOOTX64.EFI straight from the ESP, so the
    shipped menu runs and the target is the only disk, therefore row 0 of the
    [A] table.  This is also the documented "one ESP, two chains" case: an
    install made from a UEFI machine must produce a disk that legacy-boots.
    """
    run_obj = capture_screens.Run(tag, image, None, vga="vbe", camera="none")
    with open(run_obj.cfg, "w", encoding="ascii") as handle:
        handle.write(OVMF_BOCHSRC.format(
            ovmf=OVMF_FW, vgarom=capture_screens.VGAROM, disk0=image,
            com1=run_obj.com1, log=run_obj.log))
    run_obj.start()
    wait_for(run_obj, r"SSE42HV-BOOTMENU: entries=\d+", what=tag, timeout=900)
    return run_obj


def boot_sea(tag, image):
    """Boot the installed target under SeaBIOS/DUET.

    After boot A the disk has stage 1 and the ESP VBR, so it is legacy-bootable
    on its own.  Using the BIOS chain here is both much cheaper than a second
    UEFI boot and stronger evidence: it is the product's actual boot path, with
    no stick and no second disk.
    """
    run_obj = capture_screens.Run(tag, image, None, vga="vbe", camera="none")
    run_obj.start()
    wait_for(run_obj, r"SSE42HV-BOOTMENU: entries=\d+", what=tag, timeout=600)
    return run_obj


def enter_install(run_obj):
    since = offset(run_obj)
    run_obj.key("a")
    wait_new(run_obj, r"SSE42HV-INSTALL: disks=\d+", since, what="install screen")
    lines = [line for line in com1(run_obj)[since:].splitlines()
             if line.startswith("SSE42HV-INSTALL:")]
    say("")
    say("--- install screen: the shipped [A] table ---")
    for line in lines:
        say("  " + line)


def type_slowly(run_obj, text, delay=0.20):
    """Type one character per injection tick.

    A whole word appended at once is 2 scancodes per character; the emulated
    8042/EFI keyboard queue drains slower than the burst, and the trailing
    Enter is the first event lost (observed: the screen echoed `install` and
    the word was never accepted).  Pacing the letters is what makes the
    operator's typing reproducible.
    """
    for character in text:
        run_obj.key(character)
        time.sleep(delay)


def boot_a_install():
    say("")
    say("=== boot A: [A] -> I -> type INSTALL -> Enter ===")
    run_obj = boot("install-operator-a", TARGET)
    try:
        enter_install(run_obj)
        # 'i' opens the confirmation screen; the word is typed after it.
        since = offset(run_obj)
        run_obj.key("i")
        wait_new(run_obj, r"SSE42HV-INSTALL: \| CONFIRM INSTALL", since,
                 what="confirm install")
        since = offset(run_obj)
        type_slowly(run_obj, "install")
        run_obj.key("\r")
        wait_new(run_obj, r"SSE42HV-INSTALL: install status=", since,
                 what="install")

        accepted = "SSE42HV-INSTALL: confirmation accepted (INSTALL)" in com1(run_obj)
        status = [line for line in com1(run_obj).splitlines()
                  if "install status=" in line]
        say("  " + (status[-1] if status else "(no install status line)"))
        check("boot A: typed INSTALL accepted", accepted)
        check("boot A: InstallApply reported success, verified",
              bool(status) and "status=Success verified=1" in status[-1])
        since = offset(run_obj)
        run_obj.key("\x1b")
        wait_new(run_obj, r"SSE42HV-INSTALL: end", since, what="leave install")
    finally:
        run_obj.stop()
    return run_obj


def boot_b_verify_uninstall(skip_refusal=False):
    say("")
    say("=== boot B (SeaBIOS, the installed disk on its own): V -> U -> V -> wrong word ===")
    run_obj = boot_sea("install-operator-b", TARGET)
    try:
        enter_install(run_obj)
        since = offset(run_obj)
        run_obj.key("v")
        wait_new(run_obj, r"SSE42HV-INSTALL: verify-only verdict=", since,
                 what="verify healthy")
        healthy = [line for line in com1(run_obj)[since:].splitlines()
                   if "verify-only verdict=" in line]
        say("  " + (healthy[-1] if healthy else "(no verify line)"))
        check("boot B: V on the installed disk reports healthy",
              bool(healthy) and "verdict=healthy" in healthy[-1])
        #
        # When the target is the only disk, the installer's own V says
        # "the source volume is this same ESP: file contents were not
        # independently compared"; the fixed files are compared offline
        # against the pre-run bytes instead (assert_installed/assert_restored).
        #
        since = offset(run_obj)
        run_obj.key("\x1b")
        wait_new(run_obj, r"SSE42HV-INSTALL: end", since, what="leave verify")

        enter_install(run_obj)
        since = offset(run_obj)
        run_obj.key("u")
        wait_new(run_obj, r"SSE42HV-INSTALL: \| CONFIRM UNINSTALL", since,
                 what="confirm uninstall")
        since = offset(run_obj)
        type_slowly(run_obj, "uninstall")
        run_obj.key("\r")
        wait_new(run_obj, r"SSE42HV-INSTALL: uninstall status=", since,
                 what="uninstall")
        accepted = "SSE42HV-INSTALL: confirmation accepted (UNINSTALL)" in com1(run_obj)[since:]
        status = [line for line in com1(run_obj)[since:].splitlines()
                  if "uninstall status=" in line]
        say("  " + (status[-1] if status else "(no uninstall status line)"))
        check("boot B: typed UNINSTALL accepted", accepted)
        check("boot B: InstallUninstall reported success and restored both",
              bool(status) and "status=Success" in status[-1]
              and "restored: MBR code bytes yes, ESP boot sector yes" in status[-1])
        since = offset(run_obj)
        run_obj.key("\x1b")
        wait_new(run_obj, r"SSE42HV-INSTALL: end", since, what="leave uninstall")

        enter_install(run_obj)
        since = offset(run_obj)
        run_obj.key("v")
        wait_new(run_obj, r"SSE42HV-INSTALL: verify-only verdict=", since,
                 what="verify restored")
        after = [line for line in com1(run_obj)[since:].splitlines()
                 if "verify-only verdict=" in line]
        say("  " + (after[-1] if after else "(no verify line)"))
        check("boot B: V after the uninstall reports stage 1 missing",
              bool(after) and "verdict=stage 1 missing" in after[-1])
        since = offset(run_obj)
        run_obj.key("\x1b")
        wait_new(run_obj, r"SSE42HV-INSTALL: end", since, what="leave verify")

        if not skip_refusal:
            #
            # The refusal case runs on the uninstalled disk: a wrong word must
            # not write.  The final disk assertion (stage 1 still zeroes) and
            # the absence of an `install begin` line are what make it a
            # refusal and not just a cancel.
            #
            say("")
            say("--- refusal: [A] -> I -> type a wrong word -> Esc ---")
            enter_install(run_obj)
            refusal_since = offset(run_obj)
            run_obj.key("i")
            wait_new(run_obj, r"SSE42HV-INSTALL: \| CONFIRM INSTALL",
                     refusal_since, what="confirm install (wrong word)")
            type_slowly(run_obj, "instalx")
            run_obj.key("\r")
            wait_new(run_obj, r"SSE42HV-INSTALL: confirmation word did not match",
                     refusal_since, what="wrong word")
            run_obj.key("\x1b")
            wait_new(run_obj, r"SSE42HV-INSTALL: confirmation cancelled",
                     refusal_since, what="cancel")
            run_obj.key("\x1b")
            wait_new(run_obj, r"SSE42HV-INSTALL: end", refusal_since,
                     what="leave refusal")
            text = com1(run_obj)[refusal_since:]
            check("boot B: the wrong word was refused",
                  "confirmation word did not match" in text)
            check("boot B: no install operation ran for the wrong word",
                  "SSE42HV-INSTALL: install begin disk=" not in text
                  and "SSE42HV-INSTALL: install status=" not in text)
    finally:
        run_obj.stop()
    return run_obj


# ---------------------------------------------------------------------------
# the two-disk arm: the backup must be the TARGET's file, not the stick's
# ---------------------------------------------------------------------------
#
# The boots above run the menu from the target's own ESP, so FindSourceVolume()
# returns that same ESP: source and target are one volume and a backup taken
# from "the volume we booted from" is indistinguishable from a backup taken from
# the target.  The distinction only exists with TWO volumes, which is the real
# operator case: the menu boots from the stick and installs to an internal disk.
#
# So this arm boots the stick, installs to a target whose
# \EFI\BOOT\BOOTX64.EFI is deliberately not the stick's copy (one flipped byte in
# the PE DOS stub, so the file still loads), and asserts the bytes:
#
#   * after [I], \SSE42HV\backup\files\BOOTX64.EFI is the TARGET's original file
#     (the bug left the stick's copy there);
#   * the installed \EFI\BOOT\BOOTX64.EFI is the stick's copy;
#   * after [U], the TARGET's original bytes are back on the target - an undo.
#
# A model, not a Windows boot manager (no Microsoft binary can be committed):
# what is asserted is which volume the bytes came from, and the flipped byte
# makes the two volumes' copies differ, which is the only property the fix is
# about.

STICK = os.path.join(OUT, "stick.img")
BACKUP_MENU = "SSE42HV/backup/files/BOOTX64.EFI"
MENU_PATH = "EFI/BOOT/BOOTX64.EFI"
SCAN_RE = re.compile(
    r"SSE42HV-INSTALL: scan disk (\d+): (\d+) MiB[^\r\n]*verdict=([^\s,]+)")


def boot_two(tag):
    """Boot the STICK as disk 0 and the target as disk 1, under SeaBIOS/DUET."""
    run_obj = capture_screens.Run(tag, STICK, TARGET, vga="vbe", camera="none")
    run_obj.start()
    wait_for(run_obj, r"SSE42HV-BOOTMENU: entries=\d+", what=tag, timeout=900)
    return run_obj


def select_target(run_obj, want_mib, since):
    """Move the [A] table's selection to the row whose size is the target's.

    The selection is confirmed with `V` (verify-only), whose log line names the
    disk index it ran on - so the row is a measurement, not an assumption.  A
    wrong row would install to the stick, and the offline assertions below would
    fail loudly instead of passing on the wrong disk.
    """
    text = com1(run_obj)[since:]
    rows = [(int(index), int(mib), verdict)
            for index, mib, verdict in SCAN_RE.findall(text)]
    say("  scanned rows: %s" % ", ".join(
        "%d=%d MiB/%s" % row for row in rows))
    matches = [index for index, mib, _verdict in rows if mib == want_mib]
    check("two-disk: exactly one scanned row is the %d MiB target" % want_mib,
          len(matches) == 1, "rows %s" % [(i, m) for i, m, _ in rows])
    if len(matches) != 1:
        return None
    row = matches[0]
    #
    # Bochs patch 0003 reads the injection file as raw bytes: 0x12 is the Down
    # scan code (\\D in hw/release/probe_menu_features.py's escape map), 0x11 is
    # Up.  A literal "down" is just four ASCII characters the firmware ignores,
    # which is how the first run of this arm selected nothing.
    #
    # The sleep is not cosmetic: `disks=N` is logged *before* the table is
    # painted and the key loop starts, so a Down in that window is delivered to
    # no one (measured: 'a', 0x12, 'v' were written, `verify-only disk=0` came
    # back).  Two seconds is one full paint.
    #
    time.sleep(2.0)
    for _ in range(row):
        run_obj.key(b"\x12".decode("latin-1"))
        time.sleep(0.8)
    probe_since = offset(run_obj)
    run_obj.key("v")
    wait_new(run_obj, r"SSE42HV-INSTALL: verify-only disk=", probe_since,
             what="verify-only on the selected row")
    chosen = re.search(r"SSE42HV-INSTALL: verify-only disk=(\d+)",
                       com1(run_obj)[probe_since:])
    check("two-disk: the selected row is the target (row %d)" % row,
          bool(chosen) and int(chosen.group(1)) == row,
          "verify-only ran on disk %s" % (chosen.group(1) if chosen else "?"))
    return row if (chosen and int(chosen.group(1)) == row) else None


def typed_word(run_obj, word, what):
    since = offset(run_obj)
    type_slowly(run_obj, word)
    run_obj.key("\r")
    wait_new(run_obj, r"SSE42HV-INSTALL: (install|uninstall) status=", since,
             what=what)
    return since


def two_disk_backup_proof(argv):
    say("")
    say("=== building the stick and a target whose loader differs from it ===")
    capture_screens.build_stick(STICK, argv.driver, argv.menu)
    #
    # The target: the same GPT/ESP input the single-disk arm uses (stage 1
    # zeroes), with ONE byte flipped in the menu's PE DOS stub so its
    # \\EFI\\BOOT\\BOOTX64.EFI differs from the stick's copy while still being a
    # loadable image.  That difference is the only property this arm needs: it
    # is what tells "the backup came from the target" apart from "the backup
    # came from the stick".
    #
    capture_screens.build_target(TARGET, argv.driver, argv.menu,
                                 zero_stage1=True)
    pre_extract = os.path.join(OUT, "two-disk-pre", "target-as-built.efi")
    os.makedirs(os.path.dirname(pre_extract), exist_ok=True)
    run([sys.executable, os.path.join(INSTALL, "patch_espfile.py"),
         "--image", TARGET, "--path", MENU_PATH, "--read-to", pre_extract])
    flipped = bytearray(read_bytes(pre_extract))
    flipped[0x80] ^= 0xFF
    patched = os.path.join(OUT, "two-disk-pre", "target-foreign.efi")
    write_bytes(patched, bytes(flipped))
    run([sys.executable, os.path.join(INSTALL, "patch_espfile.py"),
         "--image", TARGET, "--path", MENU_PATH, "--replace-with", patched])
    # mkgptdisk writes our menu; patch_espfile flipped one PE-stub byte, and the
    # target is re-zeroed in stage 1 so the install has something to write.
    say("stick  %d B sha256 %s" % (os.path.getsize(STICK), sha256(STICK)))
    say("target %d B sha256 %s" % (os.path.getsize(TARGET), sha256(TARGET)))

    pre_dir = os.path.join(OUT, "two-disk-pre")
    os.makedirs(pre_dir, exist_ok=True)
    target_menu = os.path.join(pre_dir, "target-BOOTX64.EFI")
    if not extract(TARGET, MENU_PATH, target_menu):
        raise SystemExit("the target has no %s" % MENU_PATH)
    target_bytes = read_bytes(target_menu)
    #
    # The stick is an MBR FAT32 image (mk_bootusb), which patch_espfile.py - a
    # GPT reader - cannot open, so the stick's copy of the menu is taken from
    # the file mk_bootusb was given: it writes --bootmenu verbatim to
    # \EFI\BOOT\BOOTX64.EFI (the build log lists it at lba=5632).
    #
    stick_bytes = read_bytes(argv.menu)
    check("two-disk: the target's loader differs from the stick's copy",
          target_bytes != stick_bytes,
          "target %d B %s / stick %d B %s"
          % (len(target_bytes), hashlib.sha256(target_bytes).hexdigest()[:16],
             len(stick_bytes), hashlib.sha256(stick_bytes).hexdigest()[:16]))
    target_mib = os.path.getsize(TARGET) >> 20
    stick_sha = sha256(STICK)

    say("")
    say("=== boot 1: the STICK's menu -> [A] -> target row -> I -> INSTALL ===")
    run_obj = boot_two("two-disk-install")
    try:
        enter_install(run_obj)
        if select_target(run_obj, target_mib, 0) is None:
            raise SystemExit("could not select the target row")
        since = offset(run_obj)
        run_obj.key("i")
        wait_new(run_obj, r"SSE42HV-INSTALL: \| CONFIRM INSTALL", since,
                 what="confirm install (two disks)")
        typed_word(run_obj, "install", "install (two disks)")
        status = [line for line in com1(run_obj).splitlines()
                  if "install status=" in line]
        say("  " + (status[-1] if status else "(no install status line)"))
        check("two-disk: InstallApply reported success, verified",
              bool(status) and "status=Success verified=1" in status[-1])
        since = offset(run_obj)
        run_obj.key("\x1b")
        wait_new(run_obj, r"SSE42HV-INSTALL: end", since, what="leave install")
    finally:
        run_obj.stop()

    say("")
    say("=== disk state after the two-disk install ===")
    check("two-disk: the STICK was not the disk written", sha256(STICK) == stick_sha)
    check("two-disk: the target's stage 1 is the committed bytes",
          read_sector(TARGET, 0)[:446] == mkgptdisk.stage1_bytes())
    directory = os.path.join(OUT, "two-disk-after-install")
    os.makedirs(directory, exist_ok=True)
    backup = os.path.join(directory, "backup-BOOTX64.EFI")
    check("two-disk: the backup is the TARGET's original loader, not the stick's",
          extract(TARGET, BACKUP_MENU, backup)
          and read_bytes(backup) == target_bytes,
          "backup sha256 %s"
          % (hashlib.sha256(read_bytes(backup)).hexdigest()[:16]
             if os.path.isfile(backup) else "absent"))
    installed = os.path.join(directory, "installed-BOOTX64.EFI")
    check("two-disk: the installed loader is the stick's copy",
          extract(TARGET, MENU_PATH, installed)
          and read_bytes(installed) == stick_bytes,
          "installed sha256 %s"
          % (hashlib.sha256(read_bytes(installed)).hexdigest()[:16]
             if os.path.isfile(installed) else "absent"))

    say("")
    say("=== boot 2: the STICK's menu -> target row -> U -> UNINSTALL ===")
    run_obj = boot_two("two-disk-uninstall")
    try:
        enter_install(run_obj)
        if select_target(run_obj, target_mib, 0) is None:
            raise SystemExit("could not select the target row for the uninstall")
        since = offset(run_obj)
        run_obj.key("u")
        wait_new(run_obj, r"SSE42HV-INSTALL: \| CONFIRM UNINSTALL", since,
                 what="confirm uninstall (two disks)")
        typed_word(run_obj, "uninstall", "uninstall (two disks)")
        status = [line for line in com1(run_obj).splitlines()
                  if "uninstall status=" in line]
        say("  " + (status[-1] if status else "(no uninstall status line)"))
        check("two-disk: InstallUninstall reported success",
              bool(status) and "status=Success" in status[-1])
        since = offset(run_obj)
        run_obj.key("\x1b")
        wait_new(run_obj, r"SSE42HV-INSTALL: end", since, what="leave uninstall")
    finally:
        run_obj.stop()

    say("")
    say("=== disk state after the two-disk uninstall: is it an undo? ===")
    restored = os.path.join(OUT, "two-disk-after-uninstall", "BOOTX64.EFI")
    os.makedirs(os.path.dirname(restored), exist_ok=True)
    check("two-disk: [U] put the TARGET's original loader back",
          extract(TARGET, MENU_PATH, restored)
          and read_bytes(restored) == target_bytes,
          "restored sha256 %s"
          % (hashlib.sha256(read_bytes(restored)).hexdigest()[:16]
             if os.path.isfile(restored) else "absent"))
    check("two-disk: [U] restored the pre-install stage 1 (zeroes)",
          read_sector(TARGET, 0)[:446] == bytes(446))
    return report()


# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------

def build():
    os.makedirs(BUILD, exist_ok=True)
    say("=== building the shipped menu and the prod driver from this tree ===")
    menu = capture_screens.build_menu("shipped", "")
    driver = capture_screens.build_driver()
    #
    # capture_screens builds into its own OUT (out/screen-capture/build/...),
    # not into this rig's OUT, so the destination directories have to exist
    # before the copy.  Without this the rig failed with FileNotFoundError on
    # the first --build run of the two-disk arm.
    #
    os.makedirs(os.path.dirname(MENU), exist_ok=True)
    os.makedirs(os.path.dirname(DRIVER), exist_ok=True)
    shutil.copyfile(menu, MENU)
    shutil.copyfile(driver, DRIVER)
    say("menu   %d B %s" % (os.path.getsize(MENU), sha256(MENU)))
    say("driver %d B %s" % (os.path.getsize(DRIVER), sha256(DRIVER)))


def main(argv=None):
    global OVMF_FW

    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--build", action="store_true",
                        help="rebuild the shipped menu and the prod driver")
    parser.add_argument("--bochs", default="",
                        help="patched bochs.exe with BX_KEYINJECT (patch 0003)")
    parser.add_argument("--ovmf", default="",
                        help="OVMF.fd used to UEFI-boot the target disk")
    parser.add_argument("--menu", default=MENU)
    parser.add_argument("--driver", default=DRIVER)
    parser.add_argument("--skip-refusal", action="store_true")
    parser.add_argument("--only-a", action="store_true",
                        help="run boot A (install) only; used to debug or to "
                             "show a deliberately broken assertion going red")
    parser.add_argument("--reuse-installed", action="store_true",
                        help="skip boot A and resume at boot B on the target "
                             "disk boot A already installed")
    parser.add_argument("--two-disk", action="store_true",
                        help="the backup-source arm: boot the stick, install to "
                             "a target whose loader differs from the stick's, "
                             "and assert the backup and the [U] restore bytes. "
                             "Needs a Bochs built from the CURRENT patch 0003 "
                             "(its cursor-key half): a binary that has only the "
                             "text injection ignores the 0x12 Down byte")
    args = parser.parse_args(argv)

    bochs = args.bochs or (DEFAULT_BOCHS if os.path.exists(DEFAULT_BOCHS)
                           else FALLBACK_BOCHS)
    if not os.path.exists(bochs):
        raise SystemExit("no patched bochs.exe at %s; pass --bochs" % bochs)
    OVMF_FW = args.ovmf or next(
        (path for path in OVMF_CANDIDATES if os.path.exists(path)), "")
    if not OVMF_FW:
        raise SystemExit("no OVMF.fd found; pass --ovmf "
                         "(tried: %s)" % ", ".join(OVMF_CANDIDATES))
    # The key/file injection lives in Bochs patch 0003; a stock build silently
    # ignores BX_KEYINJECT, which would look like a menu bug.
    with open(os.path.join(REPO, "hw", "bochs", "patches", "0003-"
              "remote-control-vga-keyboard.patch"), "rb") as handle:
        if b"BX_KEYINJECT" not in handle.read():
            raise SystemExit("patch 0003 does not provide BX_KEYINJECT")

    capture_screens.BOCHS = os.path.abspath(bochs)
    capture_screens.OUT = OUT
    # capture_screens.py derives these from its own position; in a
    # <workspace>/tmp/<task>/repo worktree that lands one directory too deep.
    capture_screens.BIOS = os.path.join(
        WORKSPACE, "edkenv", "Bochs", "bochs", "bios", "BIOS-bochs-latest")
    capture_screens.VGAROM = os.path.join(
        WORKSPACE, "edkenv", "Bochs", "bochs", "bios", "VGABIOS-lgpl",
        "VGABIOS-lgpl-latest.bin")
    capture_screens.EDK = os.path.join(WORKSPACE, "edkenv", "edk2")
    capture_screens.NASM = os.path.join(WORKSPACE, "tools", "nasm-3.02")
    os.makedirs(OUT, exist_ok=True)
    if os.path.exists(LOG):
        os.remove(LOG)
    say("install operator-path rig")
    say("tree commit: %s" % run(["git", "-C", REPO, "rev-parse", "HEAD"]).strip())
    say("bochs: %s (%d B sha256 %s)"
        % (bochs, os.path.getsize(bochs), sha256(bochs)))

    if args.build:
        build()
    for label, path in (("menu", args.menu), ("driver", args.driver)):
        if not os.path.isfile(path):
            raise SystemExit("missing %s %s (run with --build once)" % (label, path))
    say("menu:   %s (%d B sha256 %s)"
        % (args.menu, os.path.getsize(args.menu), sha256(args.menu)))
    say("driver: %s (%d B sha256 %s)"
        % (args.driver, os.path.getsize(args.driver), sha256(args.driver)))

    if args.two_disk:
        #
        # The backup-source counterfactual needs two volumes.  It is a
        # separate flow because the single-disk one boots from the target and
        # therefore cannot see the difference.
        #
        return two_disk_backup_proof(args)

    if args.reuse_installed:
        #
        # Resume at boot B on a disk boot A already installed.  The pre-run
        # bytes come from the installer's own backup, so a run cut short by
        # host load does not have to repeat the OVMF boot.
        #
        if not os.path.isfile(TARGET):
            raise SystemExit("no %s to resume; run boot A first" % TARGET)
        check("reuse: the disk is installed", any(read_sector(TARGET, 0)[:446]),
              "stage 1 present")
        say("")
        say("=== resuming at boot B on the installed disk ===")
        pre = snapshot_pre_from_installed(TARGET)
        say("pre-run reconstructed from \\SSE42HV\\backup: ESP LBA %d"
            % pre["esp_lba"])
    else:
        # Inputs: the ESP is ready but stage 1 is zeroes, exactly the CI
        # autotest input image.
        say("")
        say("=== building the input disk ===")
        capture_screens.build_target(TARGET, args.driver, args.menu,
                                     zero_stage1=True)
        say("target  %d B sha256 %s" % (os.path.getsize(TARGET), sha256(TARGET)))
        pre = snapshot_pre(TARGET)
        say("pre-run: stage 1 zeroes, ESP LBA %d, 4 input files captured"
            % pre["esp_lba"])

        boot_a_install()
        assert_installed(TARGET, pre, "A")

    if not args.only_a:
        boot_b_verify_uninstall(skip_refusal=args.skip_refusal)
        assert_restored(TARGET, pre, "B")

    return report()


def report():
    say("")
    if FAILED:
        say("RESULT: FAIL (%d assertion(s): %s)"
            % (len(FAILED), "; ".join(FAILED)))
        return 1
    say("RESULT: PASS - the shipped [A]/[I]/[U]/[V] operator path wrote, "
        "verified and restored the disk")
    return 0


if __name__ == "__main__":
    sys.exit(main())
