#!/usr/bin/env python3
"""Run the ICH7 SPI flash readback arms and prove what they claim.

Two arms, two proofs:

``--mode raw``
    The controller arm.  A CI-only boot-sector payload (hw/bochs/spi_probe.asm)
    performs the reference register dance the firmware's rung 1 speaks: read
    RCBA from PCI 0:1f.0, drive SPIS/SPIC/SPIA/SPID at RCBA + 0x3020, relocate
    RCBA, attempt a PAGE PROGRAM cycle and an out-of-range read (both must end
    in FCERR), and leave the read image at 0x50000.  The flash is the shipped
    SeaBIOS ``bios.bin-1.16.0`` used as ``romimage``; the host captures the dump
    with BX_MEMDUMP and asserts the dump's SHA-256 equals the ROM file's.  This
    proves the *emulated controller* returns the real image, not a stub.

``--mode reader``
    The round-trip arm.  The firmware's reader -- ``hw/bios/vtx_rom_read.c``,
    compiled **unchanged** behind ``VTX_ROM_READ_ENABLE`` -- runs its real
    ladder inside the emulated guest against the emulated controller.  The
    platform it is injected with is tiny (hw/bochs/vtx_probe_adapter.c: PCI
    config via 0xCF8/0xCFC, volatile MMIO, the 16550 at 0x3F8).

    The reader tries rung 0 first, and its candidate probe always reads the
    bytes at 4 GiB - 0x20 (Base + Size - 0x20 wraps to the same top-of-memory
    address for every candidate size).  With one image playing both the CPU's
    ROM and the flash, rung 0 therefore always wins and rung 1 is never reached
    -- so the arm boots the shipped SeaBIOS as the CPU ROM (no AMI/Award marker
    at its top: rung 0 refuses) and gives the controller a separate synthetic
    1 MiB AMI-marked flash through ``BX_ICH7_SPI_FLASH``.  The reader's own
    1/2/4/8 MiB candidate list finds the marker at 1 MiB on rung 1, so **no size
    parameter is passed**: the unmodified ladder reads the whole flash through
    SPIS/SPIC/SPIA/SPID.  The dump at 0x200000 must hash-equal that flash file.

Exit status is 0 only when every assertion passes.  Evidence (bochsrc, serial
capture, dump, hashes, RESULT json, Bochs log) is left in the ``--out-dir``.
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

# The raw payload's fixed dump buffer (must match spi_probe.asm's DUMP_ADDR).
RAW_DUMP_ADDR = 0x00050000
# The reader payload's dump buffer (must match vtx_probe_adapter.c).
READER_DUMP_ADDR = 0x00200000
READER_FLASH_SIZE = 1024 * 1024
# BX_MEMDUMP delay in 20 ms timer ticks.  The raw arm's first dump is at 12 s
# and this delay extends it to 24 s; the reader finishes quickly, so 14 s is
# enough there.  A dump taken early is zeros and the hash comparison fails
# rather than publishing a false pass.
RAW_MEMDUMP_DELAY_TICKS = 1200
READER_MEMDUMP_DELAY_TICKS = 700
# The controller's log line for a refused program opcode; the raw payload
# performs exactly one such cycle on purpose.
REJECT_MARKER = "REJECTED - this model is read-only"

# The three reader arms.  Each names the environment switch that instantiates
# its Bochs device and the exact PCI identity/BAR the unmodified reader must
# report.  The same synthetic 1 MiB AMI-marked flash and the same dump buffer
# are used for all three, so the byte-equality proof is identical.
BACKENDS = {
    "ich7": {
        "mode_env": "BX_ICH7_SPI",
        "flash_env": "BX_ICH7_SPI_FLASH",
        "rung": 1,
        "vendor": 0x8086,
        "device": 0x27B8,
        "bar": None,
        "log_model": "ICH7 SPI: RCBA = ",
        "log_flash": "ICH7 SPI: flash backing store is the %d-byte BX_ICH7_SPI_FLASH file",
        "verdict": "rung1-byte-identical",
    },
    "amd": {
        "mode_env": "BX_AMD_SPI",
        "flash_env": "BX_AMD_SPI_FLASH",
        "rung": 2,
        "vendor": 0x1002,
        "device": 0x439D,
        "bar": 0xFEC10000,
        "log_model": "AMD SB SPI: BAR = 0xfec10000",
        "log_flash": "AMD SB SPI: flash backing store is the %d-byte BX_AMD_SPI_FLASH file",
        "verdict": "rung2-byte-identical",
    },
    "nv": {
        "mode_env": "BX_MCP_SPI",
        "flash_env": "BX_MCP_SPI_FLASH",
        "rung": 3,
        "vendor": 0x10DE,
        "device": 0x03E0,
        "bar": 0xFEBF0000,
        "log_model": "MCP SPI: SMBus BAR = 0xfebf0000",
        "log_flash": "MCP SPI: flash backing store is the %d-byte BX_MCP_SPI_FLASH file",
        "verdict": "rung3-byte-identical",
    },
}


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def run_checked(command, what):
    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode != 0:
        raise RuntimeError("%s failed: %s%s" % (what, result.stdout, result.stderr))
    return result


def require_tool(name):
    if shutil.which(name) is None and not Path(name).is_file():
        raise RuntimeError("required tool not found: %s" % name)
    return name


def run_nasm(nasm, source, output, defines, fmt="bin"):
    command = [nasm, "-f", fmt]
    for name, value in defines:
        command.append("-D%s=%s" % (name, value))
    command += [str(source), "-o", str(output)]
    run_checked(command, "nasm %s" % Path(source).name)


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


def write_bochsrc(out_dir, bios, vgarom, floppy, com1, log):
    bochsrc = out_dir / "spi_probe.bochsrc"
    bochsrc.write_text(
        "# CI-only: the ICH7 SPI arm.  The romimage is the CPU's ROM; the\n"
        "# controller's flash is the romimage (raw mode) or BX_ICH7_SPI_FLASH\n"
        "# (reader mode).\n"
        "megs: 64\n"
        "romimage: file=%s\n"
        "vgaromimage: file=%s\n"
        "cpu: count=1, model=core2_penryn_t9600, ips=200000000\n"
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


def start_bochs(bochs, bochsrc, env, out_dir, tag):
    stdout = open(out_dir / ("bochs_%s.stdout.txt" % tag), "wb")
    stderr = open(out_dir / ("bochs_%s.stderr.txt" % tag), "wb")
    proc = subprocess.Popen([str(bochs), "-q", "-unlock", "-f", str(bochsrc)],
                            stdout=stdout, stderr=stderr, env=env)
    return proc, stdout, stderr


def stop_bochs(proc):
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def parse_hex(text, pattern):
    match = re.search(pattern, text)
    return int(match.group(1), 16) if match else None


# ---------------------------------------------------------------------------
# raw: the reference register dance against the controller
# ---------------------------------------------------------------------------
def build_raw_payload(out_dir, nasm, rom_size):
    boot = out_dir / "spi_boot.bin"
    payload = out_dir / "spi_payload.bin"
    run_nasm(nasm, Path(__file__).resolve().parent / "spi_probe_boot.asm", boot, [])
    run_nasm(nasm, Path(__file__).resolve().parent / "spi_probe.asm", payload,
             [("ROM_SIZE", str(rom_size)), ("DUMP_ADDR", "0x%x" % RAW_DUMP_ADDR)])
    boot_bytes = boot.read_bytes()
    payload_bytes = payload.read_bytes()
    if len(boot_bytes) != 512:
        raise RuntimeError("spi_probe_boot.asm produced %d bytes, expected 512"
                           % len(boot_bytes))
    if not payload_bytes or len(payload_bytes) > 4096:
        raise RuntimeError("spi_probe.asm is %d bytes; the boot sector loads 8 "
                           "sectors (4096 bytes)" % len(payload_bytes))
    image = bytearray(1474560)
    image[0:512] = boot_bytes
    image[512:512 + len(payload_bytes)] = payload_bytes
    floppy = out_dir / "spi_probe.img"
    floppy.write_bytes(image)
    return floppy, payload


def run_raw(args, out_dir, bochs, bios, vgarom):
    nasm = require_tool(args.nasm)
    rom_size = bios.stat().st_size
    rom_hash = sha256_file(bios)
    floppy, payload = build_raw_payload(out_dir, nasm, rom_size)

    com1 = out_dir / "com1.out"
    log = out_dir / "bochs.log"
    dump = out_dir / "spi_dump.bin"
    for path in (com1, log, dump):
        try:
            path.unlink()
        except FileNotFoundError:
            pass
    bochsrc = write_bochsrc(out_dir, bios, vgarom, floppy, com1, log)

    print("spi_probe[raw]: rom %s %d bytes sha256=%s"
          % (bios.name, rom_size, rom_hash))
    print("spi_probe[raw]: payload %d bytes, dump at 0x%08x, BX_MEMDUMP delay %d ticks"
          % (payload.stat().st_size, RAW_DUMP_ADDR, RAW_MEMDUMP_DELAY_TICKS))

    env = os.environ.copy()
    env.pop("BX_ICH7_SPI_FLASH", None)
    env["BX_ICH7_SPI"] = "1"
    env["BX_MEMDUMP"] = "0x%x,%d,%s,%d" % (
        RAW_DUMP_ADDR, rom_size, dump, RAW_MEMDUMP_DELAY_TICKS)
    proc, stdout, stderr = start_bochs(bochs, bochsrc, env, out_dir, "raw")
    try:
        finished = wait_for(lambda: "SPI-PROBE: dump done" in read_text(com1),
                            args.seconds)
        if finished:
            wait_for(lambda: dump.is_file() and dump.stat().st_size == rom_size, 60)
    finally:
        stop_bochs(proc)
        stdout.close()
        stderr.close()

    text = read_text(com1)
    log_text = read_text(log)
    errors = []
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

    rcba = parse_hex(text, r"SPI-PROBE: rcba=([0-9a-fA-F]{8}) spibar=[0-9a-fA-F]{8}")
    spibar = parse_hex(text, r"SPI-PROBE: rcba=[0-9a-fA-F]{8} spibar=([0-9a-fA-F]{8})")
    if rcba is None:
        errors.append("serial capture has no 'rcba=... spibar=...' line")
    else:
        if rcba == 0xFFFFFFFF:
            errors.append("RCBA read back as 0xffffffff: the LPC bridge is absent")
        if spibar != (rcba & 0xFFFFC000) + 0x3020:
            errors.append("spibar 0x%08x is not (rcba & 0xffffc000) + 0x3020" % spibar)

    if "ICH7 SPI: flash backing store is the %d-byte system BIOS image" % rom_size not in log_text:
        errors.append("Bochs log does not name the %d-byte system BIOS image as the flash"
                      % rom_size)
    if rcba is not None and "ICH7 SPI: RCBA = 0x%08x" % rcba not in log_text:
        errors.append("Bochs log does not name the default RCBA")
    if REJECT_MARKER not in log_text:
        errors.append("Bochs log has no rejected-program-opcode line: the read-only "
                      "guarantee was not exercised")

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

    print("spi_probe[raw]: rcba=%s spibar=%s" % (
        "0x%08x" % rcba if rcba is not None else "?",
        "0x%08x" % spibar if spibar is not None else "?"))
    print("spi_probe[raw]: rom  sha256=%s" % rom_hash)
    print("spi_probe[raw]: dump sha256=%s  (%s)" % (
        dump_hash, dump.stat().st_size if dump.is_file() else 0))
    if errors:
        print("spi_probe[raw]: FAILED", file=sys.stderr)
        for error in errors:
            print("  - %s" % error, file=sys.stderr)
        print("--- com1 tail ---", file=sys.stderr)
        print("\n".join(text.splitlines()[-30:]), file=sys.stderr)
        print("--- bochs log tail ---", file=sys.stderr)
        print("\n".join(log_text.splitlines()[-20:]), file=sys.stderr)
        return 1
    print("spi_probe[raw]: PASS - the SPI dump is byte-identical to the romimage")
    return 0


# ---------------------------------------------------------------------------
# reader: the unmodified VtxReadRom ladder against the controller
# ---------------------------------------------------------------------------
def build_synthetic_flash(out_dir):
    """1 MiB AMI-marked flash: the synthetic AMI95 part chain at offset 0 and
    AMIBIOSC at size-0x16, which is what the reader's rung-1 probe validates.
    The CPU ROM (SeaBIOS) has no such marker, so rung 0 refuses."""
    fixtures = out_dir / "fixtures"
    fixtures.mkdir(exist_ok=True)
    run_checked([sys.executable,
                 str(Path(__file__).resolve().parent.parent.parent / "tools" / "bios"
                     / "mk_vtx_fixture.py"), str(fixtures)],
                "mk_vtx_fixture.py")
    fixture = (fixtures / "ami_0902.rom").read_bytes()
    image = bytearray(b"\xff" * READER_FLASH_SIZE)
    image[0:len(fixture)] = fixture
    image[READER_FLASH_SIZE - 0x16:READER_FLASH_SIZE - 0x0E] = b"AMIBIOSC"
    image[READER_FLASH_SIZE - 0x0E:READER_FLASH_SIZE - 0x0A] = b"0800"
    flash = out_dir / "ami_flash_1m.bin"
    flash.write_bytes(image)
    return flash, fixture


def build_reader_payload(out_dir, args, backend_key):
    repo = Path(__file__).resolve().parent.parent.parent
    cc = require_tool(args.cc)
    ld = require_tool(args.ld)
    objcopy = require_tool(args.objcopy)
    nasm = require_tool(args.nasm)

    common = [
        "--target=i386-elf", "-m32", "-march=i386", "-std=c99",
        "-ffreestanding", "-nostdlib", "-fno-pic", "-fno-stack-protector",
        "-fno-builtin", "-fno-zero-initialized-in-bss", "-O2",
        "-Wall", "-Wextra", "-DVTX_HOST_BUILD", "-DVTX_ROM_READ_ENABLE",
        "-DPROBE_BACKEND_%s" % backend_key.upper(),
        "-I%s" % (repo / "hw" / "bios"),
    ]
    reader_obj = out_dir / "vtx_rom_read.o"
    adapter_obj = out_dir / "vtx_probe_adapter.o"
    start_obj = out_dir / "vtx_start32.o"
    run_checked([cc] + common + ["-c", str(repo / "hw" / "bios" / "vtx_rom_read.c"),
                                 "-o", str(reader_obj)],
                "compile vtx_rom_read.c")
    run_checked([cc] + common + ["-c", str(repo / "hw" / "bochs" / "vtx_probe_adapter.c"),
                                 "-o", str(adapter_obj)],
                "compile vtx_probe_adapter.c")
    run_checked([nasm, "-f", "elf32", str(repo / "hw" / "bochs" / "vtx_probe_start32.asm"),
                 "-o", str(start_obj)], "nasm vtx_probe_start32.asm")
    elf = out_dir / "vtx_probe.elf"
    payload = out_dir / "vtx_probe.bin"
    linker_script = repo / "hw" / "bochs" / "vtx_probe.ld"
    run_checked([ld, "-m", "elf_i386", "-T", str(linker_script),
                 "-e", "_start", "--strip-all", str(start_obj), str(adapter_obj),
                 str(reader_obj), "-o", str(elf)], "link vtx_probe.elf")
    run_checked([objcopy, "-O", "binary", str(elf), str(payload)],
                "objcopy vtx_probe.bin")

    boot = out_dir / "vtx_boot.bin"
    run_nasm(nasm, repo / "hw" / "bochs" / "vtx_probe_boot.asm", boot, [])
    boot_bytes = boot.read_bytes()
    payload_bytes = payload.read_bytes()
    if len(boot_bytes) != 512:
        raise RuntimeError("vtx_probe_boot.asm produced %d bytes, expected 512"
                           % len(boot_bytes))
    if not payload_bytes or len(payload_bytes) > 64 * 512:
        raise RuntimeError("vtx_probe.bin is %d bytes; the boot sector loads 64 "
                           "sectors (32768 bytes)" % len(payload_bytes))
    floppy = out_dir / "vtx_probe.img"
    image = bytearray(1474560)
    image[0:512] = boot_bytes
    image[512:512 + len(payload_bytes)] = payload_bytes
    floppy.write_bytes(image)
    return floppy, payload


def run_reader(args, out_dir, bochs, bios, vgarom, backend_key):
    backend = BACKENDS[backend_key]
    flash, fixture = build_synthetic_flash(out_dir)
    floppy, payload = build_reader_payload(out_dir, args, backend_key)
    flash_hash = sha256_file(flash)

    com1 = out_dir / "vtx_com1.out"
    log = out_dir / "vtx_bochs.log"
    dump = out_dir / "vtx_dump.bin"
    for path in (com1, log, dump):
        try:
            path.unlink()
        except FileNotFoundError:
            pass
    bochsrc = write_bochsrc(out_dir, bios, vgarom, floppy, com1, log)

    print("spi_probe[%s]: cpu rom %s (%d bytes)"
          % (backend_key, bios.name, bios.stat().st_size))
    print("spi_probe[%s]: synthetic AMI flash %d bytes sha256=%s (part chain %d bytes)"
          % (backend_key, flash.stat().st_size, flash_hash, len(fixture)))
    print("spi_probe[%s]: payload %d bytes, dump at 0x%08x"
          % (backend_key, payload.stat().st_size, READER_DUMP_ADDR))

    env = os.environ.copy()
    for name in ("BX_ICH7_SPI", "BX_ICH7_SPI_FLASH", "BX_AMD_SPI",
                 "BX_AMD_SPI_FLASH", "BX_MCP_SPI", "BX_MCP_SPI_FLASH"):
        env.pop(name, None)
    env[backend["mode_env"]] = "1"
    env[backend["flash_env"]] = str(flash)
    env["BX_MEMDUMP"] = "0x%x,%d,%s,%d" % (
        READER_DUMP_ADDR, flash.stat().st_size, dump, READER_MEMDUMP_DELAY_TICKS)
    proc, stdout, stderr = start_bochs(bochs, bochsrc, env, out_dir, backend_key)
    try:
        finished = wait_for(lambda: "VTX-PROBE: end" in read_text(com1), args.seconds)
        if finished:
            wait_for(lambda: dump.is_file() and
                     dump.stat().st_size == flash.stat().st_size, 60)
    finally:
        stop_bochs(proc)
        stdout.close()
        stderr.close()

    text = read_text(com1)
    log_text = read_text(log)
    errors = []

    for marker in ("VTX-PROBE: begin", "VTX-PROBE: PASS", "VTX-PROBE: end"):
        if marker not in text:
            errors.append("missing serial marker: %r" % marker)
    if "VTX-PROBE: FAIL" in text:
        errors.append("the reader reported a FAIL line")

    reject_expected = {
        "ich7": "VTX-PROBE: reject=ich7 spis=002e",
        "amd": "VTX-PROBE: reject=amd ptr=00000005",
        "nv": "VTX-PROBE: reject=nv data=000000ff",
    }[backend_key]
    if reject_expected not in text:
        errors.append("the program-opcode rejection did not report %r" % reject_expected)
    if REJECT_MARKER not in log_text:
        errors.append("Bochs log has no rejected-program-opcode line: the read-only "
                      "guarantee was not exercised")

    status_match = re.search(r"VTX-PROBE: status=([A-Z_]+) rung=([0-9a-fA-F]{8}) "
                             r"size=([0-9a-fA-F]{8}) cycles=([0-9a-fA-F]{8}) "
                             r"rcba=([0-9a-fA-F]{8}) spibar=([0-9a-fA-F]{8}) "
                             r"bar=([0-9a-fA-F]{8}) tried=([0-9a-fA-F]{8}) "
                             r"vendor=([0-9a-fA-F]{4}) device=([0-9a-fA-F]{4})", text)
    reader = {}
    if not status_match:
        errors.append("serial capture has no complete VtxReadRom result line")
    else:
        reader = {
            "status": status_match.group(1),
            "rung": int(status_match.group(2), 16),
            "size": int(status_match.group(3), 16),
            "cycles": int(status_match.group(4), 16),
            "rcba": int(status_match.group(5), 16),
            "spibar": int(status_match.group(6), 16),
            "bar": int(status_match.group(7), 16),
            "tried": int(status_match.group(8), 16),
            "vendor": int(status_match.group(9), 16),
            "device": int(status_match.group(10), 16),
        }
        if reader["status"] != "OK":
            errors.append("VtxReadRom status is %s, not OK" % reader["status"])
        if reader["rung"] != backend["rung"]:
            errors.append("VtxReadRom used rung %d, not rung %d"
                          % (reader["rung"], backend["rung"]))
        if reader["size"] != flash.stat().st_size:
            errors.append("VtxReadRom size 0x%x != flash size 0x%x"
                          % (reader["size"], flash.stat().st_size))
        if reader["vendor"] != backend["vendor"] or reader["device"] != backend["device"]:
            errors.append("PCI ids are %04x:%04x, not %04x:%04x"
                          % (reader["vendor"], reader["device"],
                             backend["vendor"], backend["device"]))
        if backend["bar"] is None:
            if reader["spibar"] != (reader["rcba"] & 0xFFFFC000) + 0x3020:
                errors.append("spibar 0x%08x is not (rcba & 0xffffc000) + 0x3020"
                              % reader["spibar"])
        else:
            if reader["bar"] != backend["bar"]:
                errors.append("reported BAR 0x%08x, expected 0x%08x"
                              % (reader["bar"], backend["bar"]))

    if backend["log_model"] not in log_text:
        errors.append("Bochs log does not name the model (%r)" % backend["log_model"])
    if (backend["log_flash"] % flash.stat().st_size) not in log_text:
        errors.append("Bochs log does not name the %d-byte %s file"
                      % (flash.stat().st_size, backend["flash_env"]))

    dump_hash = None
    if not dump.is_file():
        errors.append("no BX_MEMDUMP capture at %s" % dump)
    elif dump.stat().st_size != flash.stat().st_size:
        errors.append("dump is %d bytes, flash is %d"
                      % (dump.stat().st_size, flash.stat().st_size))
    else:
        dump_hash = sha256_file(dump)
        if dump_hash != flash_hash:
            errors.append("dump sha256 %s != flash sha256 %s" % (dump_hash, flash_hash))

    result = {
        "verdict": backend["verdict"]
        if (dump_hash == flash_hash and dump_hash and
            reader.get("rung") == backend["rung"])
        else "FAILED",
        "backend": backend_key,
        "reader": "hw/bios/vtx_rom_read.c (unmodified, VTX_ROM_READ_ENABLE)",
        "platform": "hw/bochs/vtx_probe_adapter.c + vtx_probe_boot.asm",
        "cpu_rom": {"path": bios.name, "size": bios.stat().st_size},
        "flash": {"path": flash.name, "size": flash.stat().st_size,
                  "sha256": flash_hash, "fixture": "ami_0902.rom"},
        "dump": {"size": dump.stat().st_size if dump.is_file() else None,
                 "sha256": dump_hash},
        "vtx_read_rom": reader,
        "errors": errors,
    }
    (out_dir / "RESULT_vtx_reader.json").write_text(json.dumps(result, indent=2) + "\n")

    print("spi_probe[%s]: %s" % (backend_key,
        "status=%s rung=%d size=0x%x cycles=0x%x rcba=0x%08x spibar=0x%08x bar=0x%08x"
        % (reader.get("status"), reader.get("rung", -1), reader.get("size", 0),
           reader.get("cycles", 0), reader.get("rcba", 0), reader.get("spibar", 0),
           reader.get("bar", 0))
        if reader else "no result"))
    print("spi_probe[%s]: flash sha256=%s" % (backend_key, flash_hash))
    print("spi_probe[%s]: dump  sha256=%s  (%s)" % (
        backend_key, dump_hash, dump.stat().st_size if dump.is_file() else 0))
    if errors:
        print("spi_probe[%s]: FAILED" % backend_key, file=sys.stderr)
        for error in errors:
            print("  - %s" % error, file=sys.stderr)
        print("--- com1 ---", file=sys.stderr)
        print(text, file=sys.stderr)
        print("--- bochs log tail ---", file=sys.stderr)
        print("\n".join(log_text.splitlines()[-20:]), file=sys.stderr)
        return 1
    print("spi_probe[%s]: PASS - the unmodified VtxReadRom read the flash "
          "through rung %d and the dump is byte-identical"
          % (backend_key, backend["rung"]))
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=("raw", "reader", "reader-amd", "reader-nv"),
                        default="raw")
    parser.add_argument("--backend", choices=tuple(BACKENDS), default=None,
                        help="reader arm: which emulated controller (default ich7)")
    parser.add_argument("--bochs", required=True)
    parser.add_argument("--bios", required=True)
    parser.add_argument("--vgarom", required=True)
    parser.add_argument("--nasm", default="nasm")
    parser.add_argument("--cc", default="clang",
                        help="i386-elf C compiler (reader mode)")
    parser.add_argument("--ld", default="ld.lld",
                        help="i386 ELF linker (reader mode)")
    parser.add_argument("--objcopy", default="llvm-objcopy",
                        help="objcopy that writes a flat binary (reader mode)")
    parser.add_argument("--out-dir", default="rig/spi")
    parser.add_argument("--seconds", type=int, default=180,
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

    try:
        if args.mode == "raw":
            return run_raw(args, out_dir, bochs, bios, vgarom)
        backend_key = args.backend
        if backend_key is None:
            backend_key = {"reader": "ich7", "reader-amd": "amd",
                           "reader-nv": "nv"}[args.mode]
        return run_reader(args, out_dir, bochs, bios, vgarom, backend_key)
    except RuntimeError as error:
        print("spi_probe: %s" % error, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
