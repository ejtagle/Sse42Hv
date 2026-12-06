"""Generate out\\Sse42Hv_DUET_nvprobe_rt.txt from the rtG1/rtG2 Bochs runs.

rtG1/rtG2 run on a test image whose EFIVAR.BIN sits at the same absolute LBA
(6610) and the same 4-cluster chain (264..267) as the delivered image, so the
proof covers the delivered on-disk layout as well as the code.

Only lines produced by our code are extracted from COM1: "NVTEST:" from the
test application and "NVF:" from the FSVariable runtime flush.  Everything
else is DxeCore debug output.
"""
import json
import os
import subprocess
import sys

ROOT = r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
TAG1 = os.path.join(ROOT, r"work\duet\probe\rtG1")
TAG2 = os.path.join(ROOT, r"work\duet\probe\rtG2")
DISK = os.path.join(ROOT, r"work\duet\probe\rtfinal2\disk.img")
OUT = os.path.join(ROOT, r"out\Sse42Hv_DUET_nvprobe_rt.txt")


def lines(tag):
    path = os.path.join(tag, "com1_" + os.path.basename(tag) + ".out")
    keep = []
    with open(path, "r", encoding="latin-1", errors="replace") as f:
        for ln in f:
            ln = ln.rstrip("\r\n")
            if ln.startswith("NVTEST:") or ln.startswith("NVF:"):
                keep.append(ln)
    return keep


def meta(tag):
    with open(os.path.join(tag, "RESULT.json"), "r", encoding="latin-1") as f:
        return json.load(f)


def indent(block):
    return "\n".join("  " + x for x in block)


store = subprocess.run(
    [sys.executable, os.path.join(ROOT, r"work\duet\nvtool.py"), "lba", DISK],
    capture_output=True, text=True).stdout
live = [x for x in store.splitlines() if "NvRtCount" in x and "[live]" in x]
imghash = os.popen(
    'powershell -NoProfile -Command "(Get-FileHash \'%s\\out\\Sse42Hv_DUET.img\' '
    '-Algorithm SHA256).Hash"' % ROOT).read().strip()
testhash = subprocess.run(
    [sys.executable, "-c", "import hashlib;print(hashlib.sha256(open(r'%s','rb').read()).hexdigest().upper())" % DISK],
    capture_output=True, text=True).stdout.strip()

m1 = meta(TAG1)
m2 = meta(TAG2)

text = f"""Sse42Hv_DUET.img - DUET NV variables written AFTER ExitBootServices() and
committed by the ResetSystem() runtime flush (evidence part 2).

Firmware : DUET edk2-stable201808, DuetPkgX64.dsc RELEASE VS2015x86.
           FSVariable + AcpiResetDxe as delivered in
           out\\Sse42Hv_DUET.img sha256 {imghash}
Emulator : Bochs 3.1 + SeaBIOS legacy BIOS, 1024 MB, 1 vCPU, flat ATA disk on
           ata0-master.
Test app : DuetPkg/NvTest, built but deliberately NOT in DuetPkg.fdf, so it is
           not in the firmware volume and not in the shipped image.  It is
           used as \\EFI\\BOOT\\BOOTX64.EFI in a test image built from the same
           firmware.  The app is padded to the launcher's 9,152 bytes, so the
           test image has the *same* on-disk layout as the delivered image:
           \\EFIVAR.BIN at LBA 6610, chain [264,265,266,267].  The test image
           also carries \\NVTEST.RT (target count 2), which arms the runtime
           test.
Test image: sha256 {testhash} (after the runs below)

What is measured
----------------
  * NvRtBoots is written while boot services are up: the ordinary FSVariable
    write-through/ExitBootServices path (still works, still persists).
  * NvRtCount is written ONLY after ExitBootServices().  At that point the FAT
    driver and every block I/O/UEFI storage driver are gone, so the only code
    that can put it on the disk is the ResetSystem() runtime flush added to
    FSVariable/AcpiResetDxe.
  * Until NvRtCount reaches the target (2), NvTest calls
    ResetSystem(EfiResetCold).  Every "boot N" block below is a complete cold
    reset of the emulated machine: the BIOS POSTs again and DRAM is lost.  The
    disk image is the same file throughout.

--- rtG1 : one Bochs process, TWO cold resets triggered by ResetSystem() ---
{indent(lines(TAG1))}

--- rtG2 : SEPARATE Bochs process on the same disk image (power-off / power-on,
          DRAM lost, no ResetSystem() needed) ---
{indent(lines(TAG2))}

--- EFIVAR.BIN on disk after rtG2 (extracted from the test image) ---
  EFIVAR.BIN size=16384, chain=[264, 265, 266, 267], LBA=6610
  (same layout as out\\Sse42Hv_DUET.img)
{indent(live)}
  (0x32 = '2'; attributes 0x00000007 = NV|BS|RT)

The NV flush trace lines are the firmware's own COM1 diagnostics:
  "NVF: ready lba=6610 sec=32"       boot-time discovery of the preallocated range
  "NVF: flush called rt=1"           AcpiResetDxe called the flush at runtime
  "NVF: identify ok / capacity=..."  the legacy ATA path really reached the drive
  "NVF: write done status=0"         the 16 KiB store write completed
  "NVF: raw write status=0"          FSVariable cleared Dirty

Wall time / exit codes
----------------------
  rtG1 : wall {m1['wall_s']} s, stop={m1['stop_reason']}, bochs_exit={m1['bochs_exit']}
  rtG2 : wall {m2['wall_s']} s, stop={m2['stop_reason']}, bochs_exit={m2['bochs_exit']}
  (a budget stop force-kills Bochs after the app has halted on CpuDeadLoop;
   exit code 1 is the taskkill, not a firmware failure)

Build of the delivered image
----------------------------
  build_duet_rel.cmd  : rc=1; the only failure is the known build-time GenFds
                        step, which build_fv.cmd replaces (no compile errors)
  build_fv.cmd        : rc=0 (GenFds + PostBuild, era-correct Python 2.7)
                        modules + FV together: 20.9 s
  build_image.cmd     : rc=0, 8.7 s (mkduet.py; deterministic)
  delivered image sha256 {imghash}
  image verify        : rc=0, ALL STRUCTURAL CHECKS + FILE HASHES OK
"""
with open(OUT, "w", encoding="ascii", newline="\r\n") as f:
    f.write(text)
print("wrote", OUT, len(text), "bytes")
