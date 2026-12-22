# Bochs / OVMF test rig — current state

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


> **Production topology (the one that matters):** legacy BIOS → CloverEFI
> `boot7` → `EFI/CLOVER/drivers/UEFI/Sse42HvDxe.efi` → Windows. The OVMF path
> below is only a stepping stone; the Clover chain is described at the end.

Goal: run `Sse42HvDxe` the way it ships (**loaded as a DXE at UEFI startup**,
like Clover loading `EFI/CLOVER/drivers/UEFI/Sse42HvDxe.efi`) and exercise the
`#UD -> emulate -> resume` path against a Penryn-class CPU model.

## What works now

| Piece | State |
|---|---|
| Bochs 3.1 (MSVC x64, `VMX=2`, SMP, APIC/IOAPIC, fw_cfg, debugger) | **built** |
| OVMF built from EDK2 sources with `DEBUG_ON_SERIAL_PORT` | **built** (4 MiB `OVMF.fd`) |
| Firmware boots to BDS under Bochs | **yes** (1313+ lines of serial debug) |
| Disk with `EFI/BOOT/BOOTX64.EFI` + `SSE42HVD.EFI` (FAT12 + MBR) | **validated** |
| Disk attached by Bochs | **yes** (`HD on ata0-0`) |
| OVMF's ATA stack produces a BlockIo for that disk | **no** — the blocker |

### The big one: `fw_cfg` was hanging OVMF

Bochs' own fw_cfg emulation deadlocks the firmware. With `fw_cfg: enabled=1`
OVMF stalls silently (only device logging, no serial output). With

```
fw_cfg: enabled=0
```

OVMF runs the entire PEI/DXE/BDS path and prints its debug log. Every earlier
"OVMF hangs under Bochs" observation was this.

### Other fixes found on the way

* **Stale image lock.** A killed Bochs leaves `disk.img.lock`; the next run
  reports `>>PANIC<< image locked` and continues *without a disk*, which is
  silent unless you read `bochs.log`. Always start with `-unlock` and remove
  `*.lock` after killing the process.
* **Remove `SataControllerDxe` from OVMF.** Bochs exposes a *PIIX3 IDE*
  controller; OVMF's SATA driver binds it and then `AtaAtapiPassThru` polls
  AHCI registers that do not exist, hanging forever. Dropping
  `MdeModulePkg/Bus/Pci/SataControllerDxe/SataControllerDxe.inf` from the DSC
  and FDF removes that hang.
* **IOAPIC.** Bochs needs `BX_SUPPORT_APIC 1` (it gates local APIC, IOAPIC and
  HPET). Verify with `using xAPIC` / `IOAPIC enabled` in `bochs.log`.
* **CPU model.** `cpu: model=core2_penryn_t9600` is the right choice: a real
  Penryn/Wolfdale has SSE4.1 but **no SSE4.2 and no POPCNT**, which is exactly
  what the driver emulates.

### Current blocker

`AtaAtapiPassThruDxe.efi` and `AtaBusDxe.efi` load, but no `BlockIo` handle is
ever installed (`InstallProtocolInterface: 964E5B21` count = 0), so the FAT
driver has nothing to mount and BDS reports `Unable to boot`.

Next things to try, in order:

1. Compare the PCI class/prog-if Bochs reports for device 1.1 (`0x010100` vs
   `0x010180`) with what `AtaAtapiPassThru` accepts in its `Supported()`.
2. Check whether `pci_conf[0x40/0x41]` (IDE timing registers, only written when
   `ata0: enabled=1`) matter for the driver's mode detection.
3. Bypass the disk for the driver test: feed the FAT image through a device the
   OVMF stack does bind (virtio-blk or USB mass storage), if this Bochs build
   has one.

## Reproducing

```
# firmware (serial debug, no embedded driver)
tools\build_ovmf.ps1

# prepare the ESP image
tools\mkfat12.py bochstest\disk.img --mbr "EFI/BOOT/BOOTX64.EFI=<app>" "SSE42HVD.EFI=<driver>"
tools\checkfat.py bochstest\disk.img        # independent validation

# boot
edkenv\Bochs\bochs\obj-release\bochs.exe -q -unlock -f bochstest\bc8.txt
```

`bc8.txt` essentials:

```
romimage: file=OVMF.fd, address=0xffc00000, flash_data=flash5.fd
cpu: model=core2_penryn_t9600
fw_cfg: enabled=0
ata0-master: type=disk, mode=flat, path=disk.img
com1: enabled=1, mode=file, dev=com1.out
```

## What the payload prints when it finally runs

The app writes straight to port 0x3F8, so the result is unambiguous:

```
[APP] enter
[APP] driver file read, size 0x0000XXXX
[APP] calling StartImage
[APP] StartImage returned 0x00000000
[APP] running emulated instructions
[APP] popcnt=0x00000014 pcmpistri idx=0x00000008 mask=0x0000FFFF
[APP] done
```

`popcnt=0x14` (20) and `idx=8` are the expected values; seeing them means the
`#UD -> emulate -> resume` path works under real VMX.

## The Clover chain (production topology)

This is the setup that must work on a Wolfdale board, so it is the one worth
testing: **no UEFI firmware at all**. Bochs' legacy BIOS boots Clover, Clover
runs its own UEFI environment and loads our driver from its `drivers/UEFI`
folder, exactly as it will on the real machine.

Advantages over the OVMF rig:

* no `fw_cfg` (which is what hung OVMF), no UEFI ATA driver, no AHCI — the disk
  is read through **INT 13h**, implemented reliably by Bochs' BIOS;
* the driver is loaded by Clover, i.e. the same code path, same timing, same
  `DeferVmxonToExitBootServices` behaviour as production.

### Disk layout

```
MBR   : boot0af (440 bytes of boot code) + partition table, type 0x0C
+2048 : FAT32 VBR with boot1f32 code and a BPB describing our volume
        \boot                          <- CloverEFI stage 2 (boot7)
        \EFI\CLOVER\config.plist
        \EFI\CLOVER\drivers\UEFI\Sse42HvDxe.efi
        \EFI\BOOT\BOOTX64.EFI          <- test app (optional)
```

`tools/mkfat32.py` builds this shape and is already validated:

```
python tools\mkfat32.py bochstest\clover.img --size-mb 64 --mbr \
    --boot0 <boot0af> --boot1 <boot1f32> \
    "boot=<boot7>" \
    "EFI/CLOVER/config.plist=<config.plist>" \
    "EFI/CLOVER/drivers/UEFI/Sse42HvDxe.efi=out\Sse42HvDxe_RELEASE.efi"
```

It writes real **VFAT long names** (`config.plist`, `Sse42HvDxe.efi` cannot be
8.3), keeps the BPB when installing `boot1f32`, and limits `boot0` to 440 bytes
so the partition table survives. Verified with `tools/checkfat32.py`, which
parses LFN entries and resolves `boot` and `EFI/CLOVER/config.plist`.

`bochstest/bc_clover.txt` is the matching Bochs config (legacy
`BIOS-bochs-latest`, PIIX3 IDE, COM1 to file, Penryn CPU model).

### What is needed to run it

The Clover artifacts themselves, from a Clover install or a `CloverV2` release:

| file | where it lives in a Clover release |
|---|---|
| `boot7` (or `boot6`) | `usr/standalone/i386/boot7` — goes to `\boot` |
| `boot0af` (or `boot0`) | `usr/standalone/i386/boot0af` — 440-byte MBR code |
| `boot1f32` | `usr/standalone/i386/boot1f32` — FAT32 VBR code |
| `EFI/CLOVER/` | the whole folder, or at least `config.plist` + `drivers/UEFI/` |

With those, `clover.img` is one command away and the Bochs run is three
minutes. Success looks like: Clover's banner on the VGA console (or nothing on
serial), then `[Sse42Hv]` debug lines on COM1 as the driver arms VMX, then the
app's `[APP] popcnt=0x00000014 ...` markers if the test app is included.

## Clover chain — what was tried and what it proved

Artifacts used: `CloverV2-5176` (`Bootloaders/x64/boot7`, `BootSectors/boot0af`,
`boot1f32`), `tools/mkfat32.py` to build the volume, `tools/make_clover_img.py`
for the full tree.

### Working

* `tools/mkfat32.py` builds a correct FAT32 ESP: MBR + `boot0af` (440 bytes),
  VBR with `boot1f32` and a correct BPB, VFAT long names, `\boot` = boot7,
  `EFI/CLOVER/drivers/UEFI/Sse42HvDxe.efi`.
* The image validates field by field (see `tools/dumpbpb32.py`): 512 B/sector,
  1 sec/cluster, 32 reserved, 2 FATs, `RootEntCnt=0`, `TotSec32=131072`,
  `FATSz32=1009`, `RootClus=2`, FSInfo=1, backup boot=6, `0xF8`, `55AA`;
  129,022 clusters ⇒ unambiguously FAT32.
* **Legacy BIOS executes our boot sector and INT 13h works.** A hand-written
  VBR (`tools/lba_probe.asm`) that initialises COM1, issues INT 13h AH=42h for
  LBA 32 and prints the first byte produces exactly:

  ```
  V R F8
  ```

  * `V` = the VBR was executed, `R` = the LBA read succeeded, `F8` = the media
    byte at the head of FAT[0]. Disk access is *not* the problem.
* Bochs reports `PCHS=130/16/63`, and the BPB now matches (63 sectors/track,
  16 heads).

### Not working

`boot1f32` runs (the BIOS jumps to `0x7C00` and never returns) but never loads
`\boot`: replacing boot7 with a 512-byte serial beacon program produces no
output. Our own VBR on the same volume does read the disk correctly, so the
failure is inside `boot1f32`'s FAT handling, not in the image geometry or BIOS.

`BootSectImage.exe -p` reports `Unknown FAT Type` — note that it parses a
*single boot sector file*, so pointing it at a whole disk image is not
meaningful; a 512-byte sector extract is needed for a valid check.

### Next steps for this chain

1. **Write our own VBR loader.** The INT 13h path is proven; ~100 lines of
   real-mode code can find `\BOOT` in the FAT32 root, follow the cluster chain
   and jump to it. That replaces the one opaque component we cannot debug.
2. Or disassemble `boot1f32` and see which FAT invariant it rejects.
3. **Depex question for production:** the driver requires
   `gEfiCpuArchProtocolGuid AND gEfiMpServiceProtocolGuid`. If Clover's DXE does
   not publish MP Services, the driver never dispatches there — the same
   blocker would exist on real hardware. A relaxed build (CPU arch only) was
   made for testing; the original INF is saved as `Sse42HvDxe.inf.depex.bak`.
### boot1f32 decoded (this is what was blocking)

Disassembling `boot1f32` (`ndisasm -b 16 -o 0x7C00 -e 0x65`) answers the whole
question:

```
7C0E  mov ax,[0x7C0E]        ; BPB_RsvdSecCnt
7C11  add eax,[si+0x8]       ; + partition StartingLBA  <-- si must point at
7C15  mov [0x7C1C],eax       ;   the MBR partition entry (set by boot0af!)
...
7C2C  mov eax,[0x7C2C]       ; BPB_RootClus
7C30  mov edx,0x10000        ; read root dir to segment 0x1000
7C36  call read_cluster
...
7C9D  hlt                    ; silent failure path (no message)
...
7C75  mov edx,0x20200        ; destination of the payload = linear 0x20200
7C98  jmp word 0x2000:word 0x0200     ; entry point = 0x2000:0x0200
```

Three consequences:

1. **`si` must hold a pointer to the MBR partition entry.** `boot1f32` adds
   `[si+8]` (starting LBA) to the volume offset. On a *superfloppy* nothing sets
   `si`, the base is garbage, every read fails, and it `hlt`s silently — exactly
   the "stall with no output" symptom. That is why the MBR + `boot0af` path is
   mandatory, not optional.
2. **`boot0af` must be copied as 446 bytes, not 440.** Its code occupies the
   whole area up to the partition table; truncating at 440 corrupts it.
3. Payload contract: boot7 must end up at **linear 0x20200** and be entered at
   **0x2000:0x0200**.

With both fixed, a 512-byte `\boot` (serial beacon) is loaded and executed —
Bochs logs `com1: write to tx hold register when not empty` proving the payload
ran. A 450 KB `\boot` (real boot7) still fails and the BIOS falls back to its
boot retry loop (`int13_cdrom: function 08, ELDL out of range`), which is the
"hang". Cluster size (512 B and 4 KB tested, 64 MB and 320 MB volumes) makes no
difference, so it is the multi-cluster load path — most likely the 64 KB
real-mode transfer boundary as the destination walks from 0x20200 past
0x30000/0x40000, which `boot1f32` does not split.

### Next step: our own VBR loader

We now know the complete contract, so ~100 lines of real-mode code replace the
one component we cannot debug:

1. read the BPB from 0x7C00, compute root dir LBA (`Rsvd + NumFATs*FATSz32`);
2. find `BOOT       ` in the root cluster, take `FstClusHI:FstClusLO`;
3. walk the FAT chain, reading **one sector at a time** into
   `0x20200 + k*cluster_size` (no 64 KB crossing);
4. `jmp 0x2000:0x0200`.

INT 13h AH=42h is already proven to work from this exact context
(`tools/lba_probe.asm` prints `V R F8`).
## Clover source read: boot1f32 contract confirmed, chain proven

`BootHFS/boot1f32.s` (Clover master) documents exactly what the disassembly
suggested:

```asm
kBoot2Segment  EQU 0x2000          ; payload segment
kBoot2Address  EQU 512             ; entry = 0x2000:0x0200 (linear 0x20200)
kBoot2Sectors  EQU (480*1024-512)/512   ; 959 sectors max payload
; "It expects that the MBR has left the drive number in DL
;  and a pointer to the partition entry in SI."
gPartLBA = BPB_RsvdSecCnt + [si+part.lba]
```

So: `si` **must** point at the MBR partition entry, `dl` must be the drive, the
payload goes to linear `0x20200` and is entered at `0x2000:0x0200`. Everything
else in the image was correct.

### Proof the chain works

A serial-beacon program padded to **exactly boot7's size (450,048 bytes)** is
loaded and executed — COM1 shows `V` (and `F` for the probe's own LBA probe,
which is expected). So:

* the FAT32 volume, MBR, partition entry, `boot0af`, `boot1f32` and the
  cluster-chain walk are all correct;
* **boot7 itself is loaded and running**; the `int13_cdrom: function 08` loop
  in `bochs.log` is Clover scanning drives, not a boot failure.

### Where it stands

Clover's stage 2 runs, but:

* the ESP is **byte-identical after a boot** (`tools/diffimages.py`), so Clover
  writes no log there — Clover's `Debug` output is VGA-only in this build;
* neither our driver nor a **trivial no-Depex beacon driver** (built with
  `Sse42Hv/DriverBeacon`) is executed when placed in `drivers/UEFI` **and**
  `drivers/BIOS` — COM1 stays silent.

So Clover is not reaching (or not performing) driver dispatch in this
configuration, and its console is not observable from a headless Bochs.

### What would unblock it

1. **Give Clover a serial console.** Its source has `SerialPortWrite` calls
   commented out (`rEFIt_UEFI/refit/Debug.c`, `EfiLoader.c`) and a
   `SerialStatusCode.c` implementation. Rebuilding Clover with serial enabled
   needs its `ebuild.sh` (bash), i.e. a Linux/WSL host or a bash-enabled box.
2. **Or run this exact image on a machine with a display** (Bochs `win32`/`sdl`
   GUI) to see what Clover prints — the image is known-good up to boot7.
3. **Or force Clover past the GUI**: `config.plist` with `Fast`, a fixed
   `DefaultVolume`/`DefaultLoader`, no theme, so it dispatches drivers and boots
   an entry without waiting for input.
## Clover driver folders: resolved (and not the blocker)

Clover's own source (`rEFIt_UEFI/refit/main.c`) shows two generations:

```c
if (gFirmwareClover)                                      // boot6/boot7 path
    ScanDriverDir(L"\\EFI\\CLOVER\\drivers64", ...);
else
    ScanDriverDir(L"\\EFI\\CLOVER\\drivers64UEFI", ...);  // real UEFI
```

while the r5176 release ships `drivers/BIOS` and `drivers/UEFI`. The r5176
binary contains **all four** strings (`drivers64UEFI`, `drivers64`,
`drivers\UEFI`, `drivers\BIOS`), so it supports both layouts.

Test: the driver **and** a trivial no-Depex beacon were placed in all four
folders (`drivers64`, `drivers64UEFI`, `drivers/BIOS`, `drivers/UEFI`) and the
image rebuilt. Result: still no COM1 output, so the folder name is **not** the
blocker.

Decisive observation: the r5176 binary also contains the strings `boot.log` and
`nvram.plist`, and the ESP is byte-identical after a boot — so **Clover never
reaches its file-writing stage**, i.e. `CLOVERX64.efi` is never started (or dies
immediately). The blocker is between boot6/boot7 and Clover's `RefitMain`.

### boot6 vs boot7

| Loader | Behaviour in Bochs |
|---|---|
| `boot7` | loads and runs, then sits in an INT 13h drive-scan loop (`int13_cdrom: function 08`) |
| `boot6` | goes **further**: writes `ELCR2`, CMOS control register — real hardware initialisation, no drive-scan loop |

That matches Clover's design difference (boot7 targets SATA/AHCI hardware, boot6
is the conservative IDE variant), and Bochs is a PIIX3 IDE machine.

### Next steps

1. **Run this image on a machine with a display** (Bochs `win32`/`sdl`). The
   image is proven correct through boot6/boot7, so one screenshot tells us
   exactly where Clover stops — the cheapest decisive test.
2. **Clover with serial debug.** Its `Debug.c`/`EfiLoader.c` have
   `SerialPortWrite` commented out; rebuilding needs `ebuild.sh`, i.e. bash.
   Git-for-Windows bash is unusable here (MSYS named-pipe restriction, tested),
   so this needs a Linux/WSL host.
3. Force Clover past the GUI (`Fast`, fixed `DefaultVolume`/`DefaultLoader`,
   minimal theme) so it dispatches drivers without waiting for input.
## Attempt: build Clover from source with our EDK2 (blocked on EDK2 era)

Setup actually performed (`tools/cygwin` provides a working POSIX shell — Cygwin
bash survives the sandbox where Git's MSYS bash does not):

```
cloverbuild/
  edk2/      copy of our EDK2 without Build/ and without the OpenSSL submodule (177 MB)
  Clover/    clover-master (rEFIt_UEFI + libraries + BootHFS + patches)          (70 MB)
```

Layout matches what `ebuild.sh` expects (`$CLOVERROOT/../edk2`), and Clover's
module INFs declare `Clover/CloverPkg.dec`, which this layout satisfies.

### Blocker: the source predates the IntelFramework removal

* `rEFIt_UEFI/refit.inf` and 73 other files reference **`IntelFrameworkPkg`**
  and **`IntelFrameworkModulePkg`** (190 mentions; `Clover.dsc` 21,
  `Clover.fdf` 18, `LegacyBiosDxe`, `BdsDxe`, `VideoDxe`...).
* Those packages were **removed from EDK2** (2023); our tree is a 2026
  snapshot, so they are simply absent.
* This source is also *older* than the `CloverV2-5176` release we test with: the
  source scans `\EFI\CLOVER\drivers64` while the release ships
  `drivers/BIOS` + `drivers/UEFI`.

So this combination cannot build: the code needs an EDK2 from before the
IntelFramework removal, and its own build script needs a cross-toolchain
(`x86_64-clover-linux-gnu-gcc`) built from source.

### What would make the build possible

1. **Clover source matching (or newer than) the r5176 release** — that version
   already ships the `drivers/UEFI` layout and targets a modern EDK2, so it
   could build against our tree.
2. Or an **older EDK2** (`edk2-stable202211` era) plus Clover's cross-toolchain;
   heavier and still needs the GCC build.
3. Or Clover's own `CloverEFI` repository (its EDK2 fork + `ebuild.sh` +
   `buildgcc.sh`), which is self-consistent but needs a Linux host to build the
   cross compiler.
## Bochs remote control (added to our Bochs build)

Clover's console is VGA-only, so Bochs itself was instrumented: `iodev/keyboard.cc`
now registers a 20 ms timer that provides three capabilities, all enabled by
environment variables (no bochsrc change):

| variable | effect |
|---|---|
| `BX_VGA_DUMP=<path>` | writes the 80x25 VGA text screen whenever it changes |
| `BX_KEYINJECT=<path>` | bytes appended to this file are typed into the guest (letters, digits, space, Enter, Tab, Backspace, Esc; uppercase uses Shift) |
| `BX_VGA_RGB=<path>` + `BX_VGA_GEOM=WxHxB32,0xLFB` | dumps the VBE linear framebuffer (raw) once per second |

Implementation notes: a public `bx_keyb_c::remote_tick()` was added to
`keyboard.h`; the tick reads the text buffer with `DEV_MEM_READ_PHYSICAL(0xB8000,
4000, buf)` and injects keys through the existing private `gen_scancode()`; the
timer must be started with `bx_pc_system.activate_timer()` after
`DEV_register_timer()` (registering alone does nothing). `tools/raw2png.py`
turns the raw framebuffer into a PNG so screenshots can be inspected directly.

### First result: Clover's actual screen

```
|Bochs VGABios (PCI) 0.9d 07 Aug 2026                                   |
|Bochs 3.1.devel BIOS - build: 11/08/26                                 |
|ata0 master: Generic 1234 ATA-6 Hard-Disk ( 315 MBytes)                |
|Press F12 for boot menu.                                               |
|Booting from Hard Disk...                                              |
|6                                                                      |
```

`6` is Clover's stage-2 signature: **boot6 is running**. Nothing after that, and
the VBE linear framebuffer at `0xE0000000` reads back as `0xFF` (unmapped) — so
Clover never switched to a graphics mode, i.e. it never reached its GUI. It is
stopping inside boot6, before `CLOVERX64.efi` runs (consistent with the ESP
being byte-identical after a boot and no `boot.log`).

This is the first real visibility into the chain, and it turns "no idea what
happens" into "boot6 starts and stops".

### Next steps with this capability

1. Use `BX_KEYINJECT` to poke the guest while boot6 runs (any key, Enter, Esc).
2. Dump the framebuffer at several resolutions if a mode is ever set.
3. Trace boot6 further: it is a 32-bit loader; with the text screen now visible,
   its messages (if any) appear, and the debugger can be driven through the same
   file-based control if needed.
## Bochs instrumentation results: where Clover actually stops

The remote-control hook (VGA text dump, key injection, framebuffer dump, EIP
sampler, physical-memory dump — all env-driven, see above) produced a precise
picture:

| Stage | Evidence |
|---|---|
| BIOS | banner + `Pressing F12...` + `Booting from Hard Disk...` |
| boot0af / boot1f32 | VBR executes; a 450,048-byte payload is loaded and entered (proven with a beacon) |
| boot6 | prints its signature `6`, writes `ELCR2`, CMOS 0x0D, **clears the screen**, switches to **long mode** |
| CloverEFI DXE | CPU executes 64-bit code at `0x1F94EF00`…`0x1F9519C3`, which disassembles as `memcpy`/`memmove` (`rep`-free byte and dword copy loops) |
| CLOVERX64.EFI | **never entered** — replacing it with a 14 KB serial-beacon application produces no output on COM1 |
| ESP | byte-identical after the boot: no `boot.log`, no `nvram.plist` |
| VBE | linear framebuffer at `0xE0000000` reads back `0xFF` (never mapped) for 9 minutes at 200 MIPS |

So the whole BIOS chain works, boot6 runs and enters 64-bit mode, and then
CloverEFI's own DXE spends tens of billions of instructions in memory-copy code
without progressing to loading its payload. This is inside Clover's closed stage
2, not in the disk image and not in our driver.

### Consequence

The Clover-on-Bochs route is blocked by CloverEFI's DXE, and every layer below it
is now proven good. The remaining ways forward are:

1. **Test the hypervisor under OVMF instead**, where the firmware is ours and
   already proven to reach BDS: place the driver + test app in the firmware
   volume (test-only) so no disk is needed, and the app loads the driver through
   the FV protocol. This yields the `[APP] popcnt=...` verdict immediately.
2. Keep digging into CloverEFI's DXE with the EIP sampler (possible but the code
   is closed; we would be reverse-engineering a loader that is fine on real
   hardware).
3. Run Clover on a machine with a display to confirm its GUI appears there —
   useful to prove the image is good, but does not test our driver.

Given the effort spent, option 1 is the one that actually answers the question
the rig exists for: does `#UD -> emulate -> resume` work under VMX?