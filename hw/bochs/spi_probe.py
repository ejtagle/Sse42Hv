#!/usr/bin/env python3
"""Run the ICH7 SPI flash readback arm and prove byte equality with the ROM.

This is the CI arm for ``hw/bochs/patches/0009`` (the ICH7 LPC bridge and its
legacy SPI flash controller).  It exists because the BIOS-ROM read path's
rung 1 -- ``RCBA + 0x3020``, SPIS/SPIC/SPIA/SPID -- could not be executed in
emulation at all before that patch: a 440FX/PIIX3 machine has no 0:1f.0, no
RCBA register and no SPI controller.  See ``hw/bochs/README.md``, "the SPI
flash controller".

What the arm does
-----------------
1. Assembles the two CI-only payload files (``spi_probe_boot.asm`` and
   ``spi_probe.asm``) and puts them in a 1.44 MiB floppy image.
2. Boots the same shipped ROM image the other rig arms use (SeaBIOS
   ``bios.bin-1.16.0``) as ``romimage``, with the emulated ICH7 SPI controller
   enabled on the 440FX machine (``BX_ICH7_SPI=1``; the controller is opt-in
   so every other arm runs the machine it ran before).
3. The payload reads the whole flash through ``RCBA + 0x3020``, exercises the
   read-only guarantee (a PAGE PROGRAM cycle and an out-of-range read must both
   end in FCERR) and relocates RCBA; it leaves the dump at 0x50000.
4. ``BX_MEMDUMP`` (hw/bochs patch 0003) writes that guest memory to a host
   file.  This script asserts the dump's SHA-256 equals the ROM file's
   SHA-256.  Byte equality is the proof: the emulated controller returned the
   real image, not a stub.
5. It also asserts the controller's own log lines (backing store, rejected
   opcode) so a green run names the mechanism, not only the result.

Exit status is 0 only when every assertion passes.  The evidence (bochsrc,
serial capture, dump, hashes, RESULT json, Bochs log) is left in --out-dir.
"""

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

# The payload's fixed dump buffer (must match spi_probe.asm's DUMP_ADDR).
DUMP_ADDR = 0x00050000
# BX_MEMDUMP delay in 20 ms timer ticks.  The first dump is at 12 s and this
# delay extends it to 24 s, long after SeaBIOS has booted the floppy and the
# payload has finished.  A dump taken before the payload would be zeros, and
# the hash comparison below would fail rather than publish a false pass.
MEMDUMP_DELAY_TICKS = 1200
# The controller's log line for a refused program opcode; the payload performs
# exactly one such cycle on purpose.
REJECT_MARKER = "REJECTED - this model is read-only"


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def run_nasm(nasm, source, output, defines):
    command = [nasm, "-f", "bin"]
    for name, value in defines:
        command.append("-D%s=%s" % (name, value))
    command += [str(source), "-o", str(output)]
    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode != 0:
        raise RuntimeError("nasm failed for %s: %s%s" % (
            source, result.stdout, result.stderr))


def build_floppy(out_dir, nasm, rom_size):
    boot = out_dir / "spi_boot.bin"
    payload = out_dir / "spi_payload.bin"
    run_nasm(nasm, Path(__file__).resolve().parent / "spi_probe_boot.asm", boot, [])
    run_nasm(nasm, Path(__file__).resolve().parent / "spi_probe.asm", payload,
             [("ROM_SIZE", str(rom_size)), ("DUMP_ADDR", "0x%x" % DUMP_ADDR)])
    boot_bytes = boot.read_bytes()
    payload_bytes = payload.read_bytes()
    if len(boot_bytes) != 512:
        raise RuntimeError("spi_probe_boot.asm produced %d bytes, expected 512"
                           % len(boot_bytes))
    if not payload_bytes:
        raise RuntimeError("spi_probe.asm produced an empty payload")
    if len(payload_bytes) > 4096:
        raise RuntimeError("spi_probe.asm is %d bytes; the boot sector loads 8 "
                           "sectors (4096 bytes)" % len(payload_bytes))
    image = bytearray(1474560)
    image[0:512] = boot_bytes
    image[512:512 + len(payload_bytes)] = payload_bytes
    floppy = out_dir / "spi_probe.img"
    floppy.write_bytes(image)
    return floppy, payload


def write_bochsrc(out_dir, bios, vgarom, floppy, com1, log):
    bochsrc = out_dir / "spi_probe.bochsrc"
    bochsrc.write_text(
        "# CI-only: the ICH7 SPI readback arm.  The romimage is the flash.\n"
        "megs: 64\n"
        "romimage: file=%s\n"
        "vgaromimage: file=%s\n"
        "cpu: count=1, model=core2_penryn_t9600, ips=100000000\n"
        "display_library: nogui\n"
        "pci: enabled=1, chipset=i440fx\n"
        "floppya: 1_44=%s, status=inserted\n"
        "boot: floppy\n"
        "com1: enabled=1, mode=file, dev=%s\n"
        "log: %s\n"
        "panic: action=report\n"
        "error: action=report\n"
        "clock: sync=none\n" % (bios, vgarom, floppy, com1, log))
    return bochsrc


def read_text(path):
    try:
        return path.read_text(errors="replace")
    except OSError:
        return ""


def wait_for(predicate, timeout, interval=0.25):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if predicate():
            return True
        time.sleep(interval)
    return predicate()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bochs", required=True)
    parser.add_argument("--bios", required=True)
    parser.add_argument("--vgarom", required=True)
    parser.add_argument("--nasm", default="nasm")
    parser.add_argument("--out-dir", default="rig/spi")
    parser.add_argument("--seconds", type=int, default=120,
                        help="deadline for the payload's completion marker")
    args = parser.parse_args()

    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    bochs = Path(args.bochs).resolve()
    bios = Path(args.bios).resolve()
    vgarom = Path(args.vgarom).resolve()
    for path in (bochs, bios, vgarom):
        if not path.is_file():
            print("spi_probe: missing %s" % path, file=sys.stderr)
            return 2
    if shutil.which(args.nasm) is None and not Path(args.nasm).is_file():
        print("spi_probe: nasm not found: %s" % args.nasm, file=sys.stderr)
        return 2

    rom_size = bios.stat().st_size
    rom_hash = sha256_file(bios)
    floppy, payload = build_floppy(out_dir, args.nasm, rom_size)

    com1 = out_dir / "com1.out"
    log = out_dir / "bochs.log"
    dump = out_dir / "spi_dump.bin"
    for path in (com1, log, dump):
        try:
            path.unlink()
        except FileNotFoundError:
            pass
    bochsrc = write_bochsrc(out_dir, bios, vgarom, floppy, com1, log)

    print("spi_probe: rom    %s  %d bytes  sha256=%s" % (bios.name, rom_size, rom_hash))
    print("spi_probe: payload %d bytes, dump at 0x%08x, BX_MEMDUMP delay %d ticks"
          % (payload.stat().st_size, DUMP_ADDR, MEMDUMP_DELAY_TICKS))

    env = os.environ.copy()
    # Patch 0009's controller is opt-in (see hw/bochs/README.md): without this
    # the 440FX machine is byte-identical to the one every other arm runs.
    env["BX_ICH7_SPI"] = "1"
    env["BX_MEMDUMP"] = "0x%x,%d,%s,%d" % (DUMP_ADDR, rom_size, dump, MEMDUMP_DELAY_TICKS)
    stdout = open(out_dir / "bochs.stdout.txt", "wb")
    stderr = open(out_dir / "bochs.stderr.txt", "wb")
    proc = subprocess.Popen([str(bochs), "-q", "-unlock", "-f", str(bochsrc)],
                            stdout=stdout, stderr=stderr, env=env)

    def com1_has(marker):
        return marker in read_text(com1)

    try:
        finished = wait_for(lambda: com1_has("SPI-PROBE: dump done"), args.seconds)
        dumped = False
        if finished:
            dumped = wait_for(lambda: dump.is_file() and dump.stat().st_size == rom_size,
                              60)
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        stdout.close()
        stderr.close()

    text = read_text(com1)
    log_text = read_text(log)
    errors = []

    # --- the payload's own evidence ---------------------------------------
    required = [
        "SPI-PROBE: begin",
        "SPI-PROBE: read done",
        "SPI-PROBE: reloc ok",
        "SPI-PROBE: write opcode rejected",
        "SPI-PROBE: range rejected",
        "SPI-PROBE: dump done",
    ]
    for marker in required:
        if marker not in text:
            errors.append("missing serial marker: %r" % marker)
    if "SPI-PROBE: FAIL" in text:
        errors.append("payload reported a FAIL line")

    match = re.search(r"SPI-PROBE: rcba=([0-9a-fA-F]{8}) spibar=([0-9a-fA-F]{8})", text)
    rcba = spibar = None
    if not match:
        errors.append("serial capture has no 'rcba=... spibar=...' line")
    else:
        rcba = int(match.group(1), 16)
        spibar = int(match.group(2), 16)
        if rcba == 0xFFFFFFFF:
            errors.append("RCBA read back as 0xffffffff: the LPC bridge is absent")
        if spibar != (rcba & 0xFFFFC000) + 0x3020:
            errors.append("spibar 0x%08x is not (rcba & 0xffffc000) + 0x3020" % spibar)

    # --- the emulated controller's own evidence ---------------------------
    if "ICH7 SPI: flash backing store is the %d-byte system BIOS image" % rom_size not in log_text:
        errors.append("Bochs log does not name the %d-byte romimage as the flash backing store"
                      % rom_size)
    if "ICH7 SPI: RCBA = 0x%08x" % (rcba if rcba is not None else -1) not in log_text:
        errors.append("Bochs log does not name the default RCBA")
    if REJECT_MARKER not in log_text:
        errors.append("Bochs log has no rejected-program-opcode line: the read-only "
                      "guarantee was not exercised")

    # --- the byte-equality proof ------------------------------------------
    dump_hash = None
    if not dump.is_file():
        errors.append("no BX_MEMDUMP capture at %s" % dump)
    elif dump.stat().st_size != rom_size:
        errors.append("dump is %d bytes, romimage is %d" % (dump.stat().st_size, rom_size))
    else:
        dump_hash = sha256_file(dump)
        if dump_hash != rom_hash:
            errors.append("dump sha256 %s != romimage sha256 %s" % (dump_hash, rom_hash))

    result = {
        "verdict": "byte-identical" if (dump_hash == rom_hash and dump_hash) else "FAILED",
        "rom": {"path": bios.name, "size": rom_size, "sha256": rom_hash},
        "dump": {"size": dump.stat().st_size if dump.is_file() else None,
                 "sha256": dump_hash},
        "controller": {
            "rcba": None if rcba is None else "0x%08x" % rcba,
            "spibar": None if spibar is None else "0x%08x" % spibar,
            "payload_bytes": payload.stat().st_size,
        },
        "serial": {marker: (marker in text) for marker in required},
        "errors": errors,
    }
    (out_dir / "RESULT_spi.json").write_text(json.dumps(result, indent=2) + "\n")

    print("spi_probe: rcba=%s spibar=%s" % (
        "0x%08x" % rcba if rcba is not None else "?", "0x%08x" % spibar if spibar is not None else "?"))
    print("spi_probe: rom  sha256=%s" % rom_hash)
    print("spi_probe: dump sha256=%s  (%s)" % (
        dump_hash, dump.stat().st_size if dump.is_file() else 0))
    if errors:
        print("spi_probe: FAILED", file=sys.stderr)
        for error in errors:
            print("  - %s" % error, file=sys.stderr)
        print("--- com1 tail ---", file=sys.stderr)
        print("\n".join(text.splitlines()[-30:]), file=sys.stderr)
        print("--- bochs log tail ---", file=sys.stderr)
        print("\n".join(log_text.splitlines()[-20:]), file=sys.stderr)
        return 1
    print("spi_probe: PASS - the SPI dump is byte-identical to the romimage")
    return 0


if __name__ == "__main__":
    sys.exit(main())
