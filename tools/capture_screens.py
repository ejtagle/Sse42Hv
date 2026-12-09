#!/usr/bin/env python3
"""Recapture the project's documentation screenshots from real Bochs runs.

One command for a UI change:

    python tools/capture_screens.py --build            # rebuild every .efi, then capture
    python tools/capture_screens.py                    # capture from the last build
    python tools/capture_screens.py --only bootmenu-1024x768x32

It drives the same rig the committed captures used:

  * Bochs 3.1, the project's five-patch build, with Bochs' own BIOS
    (`BIOS-bochs-latest`) because it is the VBE path DUET's thunk speaks;
  * `pci: enabled=1, chipset=i440fx` and `slot1=pcivga` absent, i.e. Bochs'
    ISA VGA.  That is the rig every previous 1024x768 capture used, and it is
    the only local configuration measured to offer VBE mode 0x144
    (1024x768x32) - with the VGA as a PCI device Bochs offers 800x600 only;
  * the release chain: `mk_bootusb.py` boot disk + a second disk built by
    `hw/install/mkgptdisk.py` (so the menu has a real entry and the install
    screen has a real GPT/ESP target with the matching files).

Cameras (both are reads of emulated machine state, never a redraw):

  * graphics pages: with a Bochs built from patches 0001-0008 (patch `0008`
    is the capture fix) pass `--lfb-capture`; `BX_VGA_RGB` + `BX_VGA_GEOM` then
    reads the window the VGA adapter currently serves, through the adapter's
    own `mem_read()`, and substitutes the live window if the geometry's base
    is stale.  The menu is built with the test-only defines
    `SSE42HV_BOOTMENU_SCREENSHOT=1` and
    `SSE42HV_BOOTMENU_SCREENSHOT_HOLD=1` only so it freezes on the painted
    page; the hold build's own RAM copy is not what the frame comes from.  The
    shipped build contains neither define.  The pinned five-patch Bochs cannot
    read the LFB (it answers `0xFF`), which is why the graphics tags are not in
    the default set.
  * text pages (install/verify/80x25 fallback): BX_VGA_RGB + BX_VGA_GEOM is
    pointed at the VGA text buffer, `80x25x16,0xB8000` - a physical-memory
    read of the 2,000 character+attribute cells.  `tools/text_screen_png.py`
    decodes that into the picture the adapter shows, using the emulator's own
    `bx_vgafont` 8x16 table and the standard VGA palette.

Every capture waits on the boot manager's own `SSE42HV-BOOTMENU:` /
`SSE42HV-INSTALL:` COM1 markers and on the content of the frame, so a slow or
fast host cannot make it commit a half-painted page.  The manifest
`out/screens/manifest.json` records the commit, the input binaries and the
raw -> PNG hashes for the provenance entries in `docs/screenshots/README.md`.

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
WORKSPACE = os.path.normpath(os.path.join(REPO, "..", ".."))
BOCHS = os.path.join(WORKSPACE, "edkenv", "Bochs", "bochs", "obj-release", "bochs.exe")
BIOS = os.path.join(WORKSPACE, "edkenv", "Bochs", "bochs", "bios", "BIOS-bochs-latest")
VGAROM = os.path.join(
    WORKSPACE, "edkenv", "Bochs", "bochs", "bios", "VGABIOS-lgpl",
    "VGABIOS-lgpl-latest.bin",
)
EDK = os.path.join(WORKSPACE, "edkenv", "edk2")
NASM = os.path.join(WORKSPACE, "tools", "nasm-3.02")
OUT = os.path.join(REPO, "out", "screen-capture")
BUILD = os.path.join(OUT, "build")
SHOTS = os.path.join(REPO, "docs", "screenshots")
RAW = os.path.join(OUT, "raw")

sys.path.insert(0, HERE)
import text_screen_png  # noqa: E402


# ---------------------------------------------------------------------------
# small helpers
# ---------------------------------------------------------------------------

def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def git(*args, cwd=REPO):
    return subprocess.run(
        ["git", "-C", cwd] + list(args), capture_output=True, text=True,
        check=True,
    ).stdout.strip()


def run(args, env=None, quiet=True):
    if not quiet:
        print("+ " + " ".join(args))
    result = subprocess.run(args, env=env, capture_output=True, text=True)
    if result.returncode != 0:
        sys.stdout.write(result.stdout)
        sys.stdout.write(result.stderr)
        raise SystemExit("command failed (%d): %s" % (result.returncode, " ".join(args)))
    return result.stdout


def read_text(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
            return handle.read()
    except OSError:
        return ""


def wait_file(path, size, timeout, process=None):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            if os.path.getsize(path) == size:
                return True
        except OSError:
            pass
        if process is not None and process.poll() is not None:
            return False
        time.sleep(0.2)
    return False


def wait_marker(com1, patterns, timeout, process=None):
    deadline = time.time() + timeout
    while time.time() < deadline:
        text = read_text(com1)
        for pattern in patterns:
            if re.search(pattern, text):
                return pattern
        if process is not None and process.poll() is not None:
            return None
        time.sleep(0.25)
    return None


def decode_text_screen(data):
    """Decode the 80x25 text buffer into lines (characters only)."""
    lines = []
    for row in range(25):
        chars = []
        for col in range(80):
            code = data[(row * 80 + col) * 2]
            chars.append(chr(code) if 32 <= code < 127 else " ")
        lines.append("".join(chars).rstrip())
    return lines


def text_contains(data, *needles):
    text = "\n".join(decode_text_screen(data))
    return all(needle in text for needle in needles)


def copy_stable(path, size, destination, accept, tries=40):
    """Copy a periodically rewritten dump once its content is the wanted page."""
    for _ in range(tries):
        try:
            before = os.path.getsize(path)
        except OSError:
            time.sleep(0.3)
            continue
        time.sleep(0.45)
        try:
            after = os.path.getsize(path)
        except OSError:
            continue
        if before != after or after != size:
            continue
        with open(path, "rb") as handle:
            data = handle.read()
        if len(data) == size and accept(data):
            with open(destination, "wb") as handle:
                handle.write(data)
            return data
    return None


# ---------------------------------------------------------------------------
# builds
# ---------------------------------------------------------------------------

def toolchain_env():
    env = dict(os.environ)
    parts = [NASM, r"C:\Program Files\LLVM\bin", env.get("PATH", "")]
    env["PATH"] = ";".join(part for part in parts if part)
    return env


def build_driver():
    outdir = os.path.join(BUILD, "efi")
    os.makedirs(outdir, exist_ok=True)
    print("=== building Sse42HvDxe_prod.efi at %s ===" % git("rev-parse", "--short", "HEAD"))
    run([
        "powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass",
        "-File", os.path.join(REPO, ".github", "scripts", "build-profiles.ps1"),
        "-EdkRoot", EDK, "-RepoRoot", REPO, "-OutDir", outdir,
        "-Profiles", "prod", "-PackageName", "Sse42HvShot",
        "-OutputDirName", "Sse42HvShot",
    ], env=toolchain_env())
    return os.path.join(outdir, "Sse42HvDxe_prod.efi")


def build_menu(name, defines):
    outdir = os.path.join(BUILD, "menu", name)
    os.makedirs(outdir, exist_ok=True)
    package = "Sse42HvShot" + re.sub(r"[^A-Za-z0-9]", "", name.title())
    print("=== building boot menu '%s' %s ===" % (name, defines or "(shipped defines)"))
    args = [
        "powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass",
        "-File", os.path.join(REPO, "tools", "build_bootmenu_local.ps1"),
        "-OutDir", outdir, "-PackageName", package,
    ]
    if defines:
        args += ["-ExtraDefines", defines]
    run(args, env=toolchain_env())
    return os.path.join(outdir, "Sse42HvBootMenu.efi")


# ---------------------------------------------------------------------------
# disk images
# ---------------------------------------------------------------------------

def build_stick(path, driver, menu):
    run([
        sys.executable, os.path.join(REPO, "hw", "release", "mk_bootusb.py"),
        "--out", path, "--driver", driver, "--bootmenu", menu,
        "--no-blob-check",
    ])
    return path


def build_target(path, driver, menu, zero_stage1=False):
    args = [
        sys.executable, os.path.join(REPO, "hw", "install", "mkgptdisk.py"),
        "--out", path, "--driver", driver, "--bootmenu", menu,
        "--json", os.path.splitext(path)[0] + ".json",
    ]
    if zero_stage1:
        args.append("--zero-stage1")
    run(args)
    return path


def build_bypassed_target(path, driver, menu):
    """A GPT/ESP target whose \\EFI\\BOOT\\BOOTX64.EFI is one byte different.

    This is the Windows-feature-update / `bcdboot` case the menu's
    HYPERVISOR BYPASSED verdict exists for: stage 1 and the other three files
    are this build's, the loader is not, same size.  Only that file's data
    bytes change (hw/install/patch_espfile.py rewrites in place).
    """
    build_target(path, driver, menu)
    extracted = os.path.join(OUT, "bootx64.efi")
    patched = os.path.join(OUT, "bootx64-same-size.efi")
    run([
        sys.executable, os.path.join(REPO, "hw", "install", "patch_espfile.py"),
        "--image", path, "--path", "EFI/BOOT/BOOTX64.EFI", "--read-to", extracted,
    ])
    with open(extracted, "rb") as handle:
        data = bytearray(handle.read())
    #
    # Flip a byte in the PE DOS stub, not at EOF: the file must stay a loadable
    # image, because the menu only flags a *volume whose loader it enumerated*.
    # The stub is not used after the PE header is read, so this keeps the same
    # size and a valid image while changing the digest.
    #
    data[0x80] ^= 0xFF
    with open(patched, "wb") as handle:
        handle.write(data)
    run([
        sys.executable, os.path.join(REPO, "hw", "install", "patch_espfile.py"),
        "--image", path, "--path", "EFI/BOOT/BOOTX64.EFI", "--replace-with", patched,
    ])
    return path


def build_payload(path, payload_efi):
    run([
        sys.executable, os.path.join(REPO, "hw", "release", "mk_payload_disk.py"),
        "--out", path, "--label", "PAYLOAD",
        "--file", "EFI/BOOT/BOOTX64.EFI=" + payload_efi,
    ])
    return path


# ---------------------------------------------------------------------------
# Bochs run
# ---------------------------------------------------------------------------

BOCHSRC = """\
megs: 1024
romimage: file="{bios}", address=0xfffe0000
vgaromimage: file="{vgarom}"
cpu: count=1, model=core2_penryn_t9600, ips=400000000
display_library: nogui
pci: enabled=1, chipset=i440fx
vga: extension={vga}
fw_cfg: enabled=0
port_e9_hack: enabled=1
ata0: enabled=1, ioaddr1=0x1f0, ioaddr2=0x3f0, irq=14
ata0-master: type=disk, mode=flat, path="{disk0}"
ata0-slave: type=none
ata1: enabled=1, ioaddr1=0x170, ioaddr2=0x370, irq=15
{disk1_line}
ata1-slave: type=none
boot: disk
com1: enabled=1, mode=file, dev="{com1}"
log: "{log}"
panic: action=report
error: action=report
clock: sync=none, time0=local
"""


class Run:
    def __init__(self, tag, disk0, disk1=None, vga="vbe", camera="none",
                 width=0, height=0):
        self.tag = tag
        self.dir = os.path.join(OUT, tag)
        os.makedirs(self.dir, exist_ok=True)
        for suffix in (".lock",):
            for disk in (disk0, disk1):
                if disk:
                    try:
                        os.remove(disk + suffix)
                    except OSError:
                        pass
        self.com1 = os.path.join(self.dir, "com1.out")
        self.vga_text = os.path.join(self.dir, "vga.txt")
        self.log = os.path.join(self.dir, "bochs.log")
        self.cfg = os.path.join(self.dir, "bochsrc.txt")
        self.keys = os.path.join(self.dir, "keys.txt")
        self.camera = camera
        self.width = width
        self.height = height
        self.raw = os.path.join(self.dir, "frame.bin")
        for path in (self.com1, self.vga_text, self.log, self.raw, self.keys):
            try:
                os.remove(path)
            except OSError:
                pass
        open(self.keys, "w", encoding="ascii").close()
        with open(self.cfg, "w", encoding="ascii") as handle:
            handle.write(BOCHSRC.format(
                bios=BIOS, vgarom=VGAROM, vga=vga, disk0=disk0,
                disk1_line=('ata1-master: type=disk, mode=flat, path="%s"' % disk1)
                if disk1 else "ata1-master: type=none",
                com1=self.com1, log=self.log,
            ))
        self.env = dict(os.environ)
        self.env["BX_VGA_DUMP"] = self.vga_text
        self.env["BX_KEYINJECT"] = self.keys
        if camera == "ram":
            self.env["BX_VGA_RGB"] = self.raw
            self.env["BX_VGA_GEOM"] = "%dx%dx32,0x20000000" % (width, height)
            self.expected = width * height * 4
        elif camera == "lfb":
            #
            # Bochs patch 0008 reads the window the VGA adapter currently
            # serves, so the base below is a hint: a flat/stale base is
            # substituted with the live LFB window and the substitution is
            # logged.
            #
            self.env["BX_VGA_RGB"] = self.raw
            self.env["BX_VGA_GEOM"] = "%dx%dx32,0xE0000000" % (width, height)
            self.expected = width * height * 4
        elif camera == "text":
            self.env["BX_VGA_RGB"] = self.raw
            self.env["BX_VGA_GEOM"] = "80x25x16,0xB8000"
            self.expected = 4000
        else:
            self.env.pop("BX_VGA_RGB", None)
            self.env.pop("BX_VGA_GEOM", None)
            self.expected = 0
        self.proc = None
        self.started = 0.0

    def start(self):
        print("--- %s: boots %s ---" % (self.tag, os.path.basename(self.cfg)))
        self.started = time.time()
        self.proc = subprocess.Popen(
            [BOCHS, "-q", "-f", self.cfg],
            env=self.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        return self

    def wait(self, patterns, timeout=240):
        pattern = wait_marker(self.com1, patterns, timeout, self.proc)
        if not pattern:
            raise SystemExit(
                "%s: marker %r not seen within %ss; COM1 tail:\n%s"
                % (self.tag, patterns, timeout, "\n".join(read_text(self.com1).splitlines()[-15:]))
            )
        return pattern

    def key(self, text):
        with open(self.keys, "a", encoding="ascii") as handle:
            handle.write(text)

    def frame(self, accept, timeout=180):
        data = copy_stable(self.raw, self.expected, self.raw + ".snap", accept, int(timeout / 0.75))
        if data is None:
            raise SystemExit("%s: no acceptable %d-byte frame" % (self.tag, self.expected))
        return data

    def text_frame(self, *needles, timeout=180):
        def accept(data):
            return len(data) == 4000 and text_contains(data, *needles)

        deadline = time.time() + timeout
        while time.time() < deadline:
            data = copy_stable(self.raw, 4000, self.raw + ".snap", accept, 12)
            if data is not None:
                return data
            if self.proc.poll() is not None:
                break
            time.sleep(0.5)
        raise SystemExit(
            "%s: text frame lacks %r; screen:\n%s"
            % (self.tag, needles, "\n".join(decode_text_screen(open(self.raw, "rb").read())
                                            if os.path.isfile(self.raw) else []))
        )

    def stop(self):
        if self.proc is not None and self.proc.poll() is None:
            self.proc.kill()
            try:
                self.proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                pass
        if os.path.isfile(self.raw) and not os.path.isfile(self.raw + ".snap"):
            shutil.copyfile(self.raw, self.raw + ".snap")
        return self

    def marker_lines(self, prefixes=("SSE42HV-BOOTMENU:", "SSE42HV-INSTALL:")):
        return [
            line.strip() for line in read_text(self.com1).splitlines()
            if any(line.strip().startswith(prefix) for prefix in prefixes)
        ]


def accept_graphics(data):
    #
    # A painted page has many byte values (the menu frame has 256); a flat
    # frame - the adapter not serving the window, or a page not painted yet -
    # has one or two.  The first 4 KiB can legitimately be black (the menu's
    # top-left is the page margin), so judge the whole frame.
    #
    if len(data) < 4096:
        return False
    return len(set(data)) >= 8


def accept_banner(data):
    # The bypass banner is a red band on black: require both a red and a
    # black word, and a mostly-black page (not a stale uniform buffer).
    if len(data) < 4096:
        return False
    reds = 0
    blacks = 0
    for offset in range(0, len(data), 4):
        b, g, r = data[offset], data[offset + 1], data[offset + 2]
        if r > 0x60 and g < 0x40 and b < 0x40:
            reds += 1
        elif r < 8 and g < 8 and b < 8:
            blacks += 1
    return reds > 1000 and blacks > len(data) // 8


# ---------------------------------------------------------------------------
# screens
# ---------------------------------------------------------------------------

def screen_bootmenu(tag, menu, driver, second_disk, width, height, markers=(),
                    lfb=False):
    run = Run(tag, build_stick(os.path.join(OUT, tag + ".img"), driver, menu),
              second_disk, camera="lfb" if lfb else "ram", width=width, height=height)
    try:
        run.start()
        run.wait([r"SSE42HV-BOOTMENU: gfx menu begin mode=%dx%dx32" % (width, height)])
        for marker in markers:
            run.wait([marker])
        run.wait([r"SSE42HV-BOOTMENU: entries=\d+"])
        data = run.frame(accept_graphics, timeout=180)
    finally:
        run.stop()
    raw = os.path.join(RAW, tag + ".bin")
    with open(raw, "wb") as handle:
        handle.write(data)
    png = os.path.join(SHOTS, tag + ".png")
    run_module("raw2png", raw, png, str(width), str(height), "32")
    return run, raw, png, "graphics %dx%d, RAM-copy camera 0x20000000" % (width, height)


def run_module(name, *args):
    run([sys.executable, os.path.join(HERE, name + ".py")] + list(args))


def save_text_frame(tag, data):
    raw = os.path.join(RAW, tag + ".text.bin")
    with open(raw, "wb") as handle:
        handle.write(data)
    png = os.path.join(SHOTS, tag + ".png")
    rows = text_screen_png.render(
        data, text_screen_png.load_font(text_screen_png.FONT_DEFAULT), 2)
    text_screen_png.write_png(
        png, text_screen_png.WIDTH * text_screen_png.CELL_COLUMNS * 2,
        text_screen_png.HEIGHT * 16 * 2, rows)
    return raw, png


def screen_text(tag, menu, driver, second_disk, keys, needles, vga="vbe",
                boot_from_target=False, want_marker=None):
    """Text-mode screen: boot disk0, optional keypress, capture 0xB8000.

    ``boot_from_target`` makes the GPT target disk0 and the stick disk1 (the
    target's own menu, so its row is selected); otherwise the stick is disk0
    and the target is the second disk, which is the user's step-5 state.
    """
    stick = build_stick(os.path.join(OUT, tag + "-stick.img"), driver, menu)
    disk0, disk1 = (second_disk, stick) if boot_from_target else (stick, second_disk)
    run = Run(tag, disk0, disk1, vga=vga, camera="text")
    try:
        run.start()
        if want_marker:
            run.wait([want_marker], timeout=480)
        run.wait([r"SSE42HV-BOOTMENU: entries=\d+"], timeout=480)
        for text in keys:
            run.key(text)
        data = run.text_frame(*needles)
    finally:
        run.stop()
    raw, png = save_text_frame(tag, data)
    return run, raw, png, "text 80x25, buffer 0xB8000 decoded with VGA 9x16 cells"


def capture_all(args):
    os.makedirs(BUILD, exist_ok=True)
    os.makedirs(RAW, exist_ok=True)
    os.makedirs(SHOTS, exist_ok=True)

    if args.build:
        driver = build_driver()
        menus = {
            "shipped": build_menu("shipped", ""),
            "camera1024": build_menu(
                "camera1024",
                "-DSSE42HV_BOOTMENU_SCREENSHOT=1 -DSSE42HV_BOOTMENU_SCREENSHOT_HOLD=1"),
            "camera800": build_menu(
                "camera800",
                "-DSSE42HV_BOOTMENU_SCREENSHOT=1 -DSSE42HV_BOOTMENU_SCREENSHOT_HOLD=1 "
                "-DSSE42HV_BOOTMENU_MAX_WIDTH=800u -DSSE42HV_BOOTMENU_MAX_HEIGHT=600u"),
            "settings": build_menu(
                "settings-text",
                "-DSSE42HV_BOOTMENU_SETTINGS_PROOF=1 -DSSE42HV_BOOTMENU_TEXT_ONLY=1"),
        }
    else:
        driver = args.driver or os.path.join(BUILD, "efi", "Sse42HvDxe_prod.efi")
        menus = {
            "shipped": args.menu or os.path.join(BUILD, "menu", "shipped", "Sse42HvBootMenu.efi"),
            "camera1024": os.path.join(BUILD, "menu", "camera1024", "Sse42HvBootMenu.efi"),
            "camera800": os.path.join(BUILD, "menu", "camera800", "Sse42HvBootMenu.efi"),
            "settings": os.path.join(BUILD, "menu", "settings-text", "Sse42HvBootMenu.efi"),
        }
    for name, path in [("driver", driver)] + list(menus.items()):
        if not os.path.isfile(path):
            raise SystemExit(
                "missing %s: %s (run once with --build)" % (name, path))

    payload = build_payload(
        os.path.join(OUT, "payload.img"),
        os.path.join(BUILD, "menu", "shipped", "Sse42HvProbePayload.efi"))
    target = build_target(os.path.join(OUT, "target.img"), driver, menus["shipped"])
    bypassed = build_bypassed_target(
        os.path.join(OUT, "target-bypassed.img"), driver, menus["shipped"])

    #
    # Text-mode pages work with any build; the graphics tags need the patched
    # Bochs and --lfb-capture, so they are opt-in (--only).  When --lfb-capture
    # is given there is no reason to exclude them, so the graphics tags are
    # added back to the default set.
    #
    default_tags = [
        "bootmenu-text-fallback-80x25", "install-disks-80x25",
        "install-target-80x25", "verify-healthy-80x25", "install-bypassed-80x25",
        "bypass-banner-80x25", "settings-80x25",
    ]
    if args.lfb_capture:
        default_tags += [
            "bootmenu-1024x768x32", "bootmenu-800x600x32",
            "bypass-banner-1024x768x32",
        ]
    wanted = set(args.only or default_tags)
    manifest = {
        "git_commit": git("rev-parse", "HEAD"),
        "git_subject": git("log", "-1", "--format=%s"),
        "generated": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "rig": {
            "bochs": BOCHS, "bochs_sha256": sha256(BOCHS),
            "bios": BIOS, "vgarom": VGAROM,
            "cpu": "count=1, model=core2_penryn_t9600, ips=400000000",
            "pci": "enabled=1, chipset=i440fx (Bochs ISA VGA; no slot1=pcivga)",
        },
        "inputs": {
            "driver": {"path": driver, "bytes": os.path.getsize(driver),
                       "sha256": sha256(driver)},
            "menus": {
                name: {"path": path, "bytes": os.path.getsize(path),
                       "sha256": sha256(path)}
                for name, path in menus.items()
            },
            "payload": {"path": payload, "sha256": sha256(payload)},
            "target": {"path": target, "sha256": sha256(target)},
            "target_bypassed": {"path": bypassed, "sha256": sha256(bypassed)},
        },
        "screens": {},
    }

    def record(tag, run, raw, png, camera):
        mode = ""
        for line in run.marker_lines():
            if "gfx menu begin" in line or "install begin" in line or "disks=" in line:
                mode = line
                break
        entry = {
            "tag": tag,
            "camera": camera,
            "mode_marker": mode,
            "raw": {"file": os.path.basename(raw), "bytes": os.path.getsize(raw),
                    "sha256": sha256(raw)},
            "png": {"file": os.path.basename(png), "bytes": os.path.getsize(png),
                    "sha256": sha256(png)},
            "keys": read_text(run.keys),
            "markers": run.marker_lines(),
            "bochsrc": run.cfg,
        }
        manifest["screens"][tag] = entry

    if "bootmenu-1024x768x32" in wanted:
        run, raw, png, camera = screen_bootmenu(
            "bootmenu-1024x768x32", menus["camera1024"], driver, payload, 1024, 768,
            lfb=args.lfb_capture)
        record("bootmenu-1024x768x32", run, raw, png, camera)
    if "bootmenu-800x600x32" in wanted:
        run, raw, png, camera = screen_bootmenu(
            "bootmenu-800x600x32", menus["camera800"], driver, payload, 800, 600,
            lfb=args.lfb_capture)
        record("bootmenu-800x600x32", run, raw, png, camera)
    if "bootmenu-text-fallback-80x25" in wanted:
        run, raw, png, camera = screen_text(
            "bootmenu-text-fallback-80x25", menus["shipped"], driver, payload,
            ["r"], ("[Up/Down] Select", "[C] Config", "Copyright"), vga="none")
        record("bootmenu-text-fallback-80x25", run, raw, png, camera)
    if "install-disks-80x25" in wanted:
        run, raw, png, camera = screen_text(
            "install-disks-80x25", menus["shipped"], driver, target,
            ["a"], ("Sse42Hv INSTALL", "#  disk", "verdict"))
        record("install-disks-80x25", run, raw, png, camera)
    if "install-target-80x25" in wanted:
        run, raw, png, camera = screen_text(
            "install-target-80x25", menus["shipped"], driver, target,
            ["a"], ("Sse42Hv INSTALL", "Verdict  : healthy"),
            boot_from_target=True)
        record("install-target-80x25", run, raw, png, camera)
    if "verify-healthy-80x25" in wanted:
        run = None
        try:
            run = Run("verify-healthy-80x25", target,
                      build_stick(os.path.join(OUT, "verify-stick.img"), driver,
                                  menus["shipped"]), camera="text")
            run.start()
            run.wait([r"SSE42HV-BOOTMENU: entries=\d+"])
            run.key("a")
            run.wait([r"SSE42HV-INSTALL: disks=\d+"])
            run.key("v")
            run.wait([r"SSE42HV-INSTALL: verify-only verdict="])
            data = run.text_frame("VERIFY ONLY", "Verdict now: healthy",
                                  "A boot of this disk now runs")
        finally:
            if run:
                run.stop()
        raw, png = save_text_frame("verify-healthy-80x25", data)
        record("verify-healthy-80x25", run, raw, png,
               "text 80x25, buffer 0xB8000 decoded with VGA 9x16 cells")
    if "install-bypassed-80x25" in wanted:
        run, raw, png, camera = screen_text(
            "install-bypassed-80x25", menus["shipped"], driver, bypassed,
            ["a"], ("Sse42Hv INSTALL", "BYPASSED", "verdict"))
        record("install-bypassed-80x25", run, raw, png, camera)
    if "bypass-banner-80x25" in wanted:
        run, raw, png, camera = screen_text(
            "bypass-banner-80x25", menus["shipped"], driver, bypassed, [],
            ("HYPERVISOR BYPASSED", "repairs it"), vga="none")
        record("bypass-banner-80x25", run, raw, png, camera)
    if "bypass-banner-1024x768x32" in wanted:
        run, raw, png, camera = screen_bootmenu(
            "bypass-banner-1024x768x32", menus["camera1024"], driver,
            bypassed, 1024, 768, lfb=args.lfb_capture,
            markers=[r"SSE42HV-BOOTMENU: bypass banner drawn",
                     r"SSE42HV-BOOTMENU: HYPERVISOR BYPASSED: \\EFI\\BOOT\\BOOTX64.EFI"])
        record("bypass-banner-1024x768x32", run, raw, png, camera)
    if "settings-80x25" in wanted:
        run = None
        try:
            run = Run("settings-80x25",
                      build_stick(os.path.join(OUT, "settings-stick.img"), driver,
                                  menus["settings"]),
                      payload, camera="text")
            run.start()
            run.wait([r"SSE42HV-BOOTMENU: entries=\d+"])
            run.wait([r"SSE42HV-BOOTMENU: settings-proof painted"])
            data = run.text_frame("Sse42Hv SETTINGS", "Timeout (seconds)",
                                  "Default entry")
        finally:
            if run:
                run.stop()
        raw, png = save_text_frame("settings-80x25", data)
        record("settings-80x25", run, raw, png,
               "text 80x25, buffer 0xB8000 decoded with VGA 9x16 cells")

    manifest_path = os.path.join(OUT, "manifest.json")
    with open(manifest_path, "w", encoding="utf-8") as handle:
        json.dump(manifest, handle, indent=2)
        handle.write("\n")
    print("\n=== written ===")
    for tag, entry in manifest["screens"].items():
        print("%-32s png %7d B  %s" % (tag, entry["png"]["bytes"], entry["png"]["sha256"]))
    print("manifest: %s" % manifest_path)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--build", action="store_true",
                        help="rebuild the prod driver and every menu variant first")
    parser.add_argument("--driver", default="")
    parser.add_argument("--menu", default="")
    parser.add_argument("--bochs", default="",
                        help="bochs.exe to run (default: the pinned five-patch build)")
    parser.add_argument("--lfb-capture", action="store_true",
                        help="read the adapter's live LFB (needs Bochs patch 0008)")
    parser.add_argument("--only", action="append", default=[],
                        help="capture only this tag (repeatable)")
    args = parser.parse_args(argv)
    if args.bochs:
        global BOCHS
        BOCHS = os.path.abspath(args.bochs)
    capture_all(args)
    return 0


if __name__ == "__main__":
    sys.exit(main())
