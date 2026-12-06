# Sse42Hv DUET CSM legacy INT 13h image - `Sse42Hv_DUET_csm.img`

> **SUPERSEDED for booting after the hypervisor starts.**  This image launches
> the guest at driver entry, and the first real-mode BIOS call made after
> `VMLAUNCH` hangs (the VM86 HLT park; the full cause is in
> `Sse42Hv_DUET_csm_ebs_README.md`, section 1).  The fixed image is
> `out\Sse42Hv_DUET_csm_ebs.img`: the same CSM driver and payload, with the
> launch deferred to the OS loader's `ExitBootServices`, and `bootmgfw.efi` now
> loads.  This file is kept as the bring-up record of the CSM block driver.

**Write with DD / raw image mode only. This is a complete disk image, not a filesystem.**
Writing it as a file copy will destroy the MBR and produce an unbootable stick.

| | |
|---|---|
| file | `out\Sse42Hv_DUET_csm.img` |
| size | 639,959,040 bytes (610.3 MiB / 1,249,920 sectors) |
| sha256 | `9C78AE8ABD0406E518FDD225BED8C9F42DE2A74F7BDDCD894FD8D81AC45E2062` |
| partition | 1 active FAT32-LBA (type 0x0C) at LBA 2048, 1,247,872 sectors |
| clusters | 4 KiB, 155,675 clusters, `HiddSec = 2048` |
| volume label | `SSE42HV` |
| NV store | `\EFIVAR.BIN`, 16,384 B, preallocated at LBA 6610 (unchanged) |
| driver | `Sse42HvDxe_hw_hw.efi`, 571,296 B, sha256 `4C099B62ECC063DBFB68B0F2A995043A7091F4930F70F58F5E3AAFB9E4CF12AF` (**unchanged**) |
| new firmware driver | `BiosBlockIoDxe.efi`, 12,256 B (DUET firmware volume) |
| firmware | `EfiLdr20Pure` 454,295 B (limit 0x70000 = 458,752) |

This image is the DUET image from `Sse42Hv_DUET_README.md` plus **one new DUET
driver** that exposes the BIOS boot disk (INT 13h) as an
`EFI_BLOCK_IO_PROTOCOL`. Nothing else changed: same MBR/VBR patches, same
`EndOfDxe` signal, same BootOrder append, same PCDs, same
`Sse42HvDxe.efi` bytes, same NV-store layout and flush logic.

## Why

On the target board (ASUS P5G41T-M LX, G41/ICH7, AMI legacy BIOS) the BIOS's
**legacy USB support owns the USB controller before DUET starts**. DUET's own
UHCI/EHCI mass-storage stack therefore never sees the stick, so BDS finds no
bootable filesystem and parks in the setup front page - even though the BIOS
itself reads the same stick perfectly (proven separately: a 450,048-byte
payload loads with `DL=0x80` and every checksum matching).

CloverEFI boots on this board because it uses the BIOS's own real-mode disk
services. This image does the same: it does not try to re-own the USB
controller, it calls the BIOS's INT 13h and hands the resulting sectors to the
standard DUET `DiskIo -> Partition -> FAT` stack.

## The CSM evaluation

### What CloverEFI actually adds for BIOS-hosted UEFI

From the sources in `clover_new\CloverBootloader-master` (Clover r5176-era):

| component | file(s) | role |
|---|---|---|
| `LegacyBios\LegacyBiosDxe` | `LegacyBios.c` (24 KB) | the framework `EFI_LEGACY_BIOS_PROTOCOL` core; **commented out** in `Clover.fdf`: `#INF IntelFrameworkModulePkg/Csm/LegacyBiosDxe/LegacyBiosDxe.inf` |
| `LegacyBios\Platform` | `LegacyPlatform.c` (37 KB), `LegacyRegion.c`, `LegacyInterrupt.c` | the platform instance `LegacyBiosDxe` needs (BIOS memory map, PAM/legacy region, interrupt controller) |
| `LegacyBios\Region2Dxe` | `LegacyRegion2.c` (33 KB) | `EFI_LEGACY_REGION2_PROTOCOL` for shadow/PAM |
| `LegacyBios\BlockIoDxe` | `BiosBlkIo.c` (25 KB), `BiosInt13.c` (84 KB), `LegacyBiosThunk.c`, `Edd.h` | **the disk driver**: EDD AH=41h/48h/42h/43h and an `EFI_BLOCK_IO_PROTOCOL`, built only with `USE_BIOS_BLOCKIO` |
| `LegacyBios\VideoDxe`, `KeyboardDxe` | 230 KB + 72 KB | INT 10h GOP and INT 16h keyboard thunks (not needed here) |

The decisive detail, in `LegacyBios\BlockIoDxe\BlockIoDxe.inf` and
`LegacyBiosThunk.c`: **the protocol GUID is commented out**:

```
//gEfiLegacyBiosProtocolGuid
```

`LegacyBiosThunk.c` does not call `EFI_LEGACY_BIOS_PROTOCOL.Int86`. It calls
`AsmPrepareThunk16`/`AsmThunk16` (MdePkg BaseLib) directly, locates only
`EFI_LEGACY_8259_PROTOCOL` for the PIC mode switch, reads the interrupt vector
out of the IVT at physical 0 and jumps to it. In other words the production
Clover path is **a self-contained thunk driver, not `LegacyBiosDxe` plus a
platform instance**. `LegacyBiosDxe` is explicitly not built.

The matching build switches are in `Clover.dsc`/`Clover.fdf`:
`USE_BIOS_BLOCKIO` gates `LegacyBios/BlockIoDxe/BlockIoDxe.inf`, and
`DISABLE_USB_CONTROLLERS_WHEN_BLOCKIO` drops the UEFI USB host controllers so
the two stacks do not fight over the controller.

### What exists unmodified in `edk2-stable201808`

`IntelFrameworkModulePkg\Csm` contains:

* `LegacyBiosDxe\` (`LegacyBios.c` 41 KB, `LegacyBootSupport.c` 70 KB,
  `LegacyPci.c` 105 KB, `LegacySio.c`, `LegacyIde.c`, `LegacyBbs.c`,
  `LegacyBda.c`, `LegacyCmos.c`, `Thunk.c`) - the framework core.
* `BiosThunk\BlockIoDxe\` (`BiosBlkIo.c` 24 KB, `BiosInt13.c` 49 KB) - the
  disk driver, but it calls `LegacyBios->Int86`, `LegacyBios->CheckPciRom`
  and `LegacyBios->InstallPciRom` (14 call sites), so it **cannot build
  without `LegacyBiosDxe`**.
* `BiosThunk\VideoDxe`, `KeyboardDxe`, `Snp16Dxe`.

`EFI_LEGACY_BIOS_PROTOCOL` (`IntelFrameworkPkg\Include\Protocol\LegacyBios.h`)
has **no `LegacyBiosInt13` member**; it has `Int86`, `FarCall86`,
`CheckPciRom`, `InstallPciRom`, `LegacyBoot`, `GetBbsInfo`,
`ShadowAllLegacyOproms`, `PrepareToBootEfi`, `GetLegacyRegion`,
`CopyLegacyRegion`, `BootUnconventionalDevice`. A block device on top of it
means "Int86 + a BlockIo driver", which is exactly what upstream
`Csm\BiosThunk\BlockIoDxe` is.

**Why `LegacyBiosDxe` was not reused.** Its `[Depex]` (in
`LegacyBiosDxe.inf`) is

```
gEfiLegacyRegion2ProtocolGuid AND gEfiLegacyInterruptProtocolGuid AND
gEfiLegacyBiosPlatformProtocolGuid AND gEfiLegacy8259ProtocolGuid AND
gEfiGenericMemTestProtocolGuid AND gEfiCpuArchProtocolGuid AND
gEfiTimerArchProtocolGuid AND gEfiVariableWriteArchProtocolGuid
```

So reusing it requires, in addition: an `EFI_LEGACY_BIOS_PLATFORM_PROTOCOL`
instance (the `LegacyPlatform.c` equivalent - BIOS memory map, PAM/legacy
region, thunk entry point), an `EFI_LEGACY_REGION2_PROTOCOL` implementation
with chipset PAM programming for ICH7, an `EFI_LEGACY_INTERRUPT_PROTOCOL`
implementation and `GenericMemoryTest`. **None of those exist for `DuetPkg`
in `edk2-stable201808`** - `DuetPkg` has no CSM platform instance at all - so
that path means writing ~1500 lines of chipset-specific code that cannot be
tested on the target board, to reach the same `Int86` that Clover reaches
directly. The minimal, proven-by-Clover choice was therefore taken: a
self-contained driver using the BaseLib thunk, exactly like Clover's
`BlockIoDxe` and exactly like DUET's own `BiosVideoThunkDxe`.

### Does DUET still have a usable real-mode environment at DXE time?

**Yes - the IVT/BDA/EBDA are intact and low memory is not reused.** Measured
inside the shipped firmware at DXE dispatch time (the driver prints it):

```
CSM: rmbuf=9E000 size=1000 ivt13=F000E3FE ivt10=F000F065
```

* `INT 13h` still points at the BIOS ROM (`F000:E3FE`) and `INT 10h` at
  `F000:F065`.
* `DuetPkg\DxeIpl\HobGeneration.h` fixes the DXE-visible low-memory window to
  `EFI_MEMORY_BELOW_1MB_START 0x86000` .. `EFI_MEMORY_BELOW_1MB_END 0x9F800`
  (clamped to the EBDA pointer at BDA `0x40E`), i.e. 105 KiB of "unused memory
  that DXE core will claim ... for legacy driver DMA".
* `DuetPkg\EfiLdr\Support.c` `FindSpace()` skips every E820 region
  `<= 0x100000`, so the loader never places anything in low memory.
* `DuetPkg\DxeIpl\DxeInit.c` documents the layout it preserves: IVT at 0,
  BDA at 0x400, boot sector at 0x7C00, EfiLdr at 0x10000, `EFIVAR.BIN` at
  0x15000, E820/IDT at 0x20000, EfiLdr+DxeIpl+DxeCore at 0x22000..0x86000.

So a real-mode buffer allocated below 1 MB lands in `0x86000..0x9F800` and
cannot clobber the IVT, BDA or EBDA. In the probe the driver's buffer was at
`0x9E000`, below the EBDA.

**Two real defects were found while making the thunk actually work.** Both are
worth recording because they explain why the existing in-tree video thunk is
not a working reference:

1. **A far call cannot enter an interrupt handler.** `AsmThunk16` transfers
   control with a 16-bit far `CALL`; a BIOS interrupt handler ends with
   `IRET`, which pops `IP:CS:FLAGS`, but the far call pushed only `IP:CS`.
   The handler's `IRET` therefore pops garbage and the machine resets - which
   is exactly what happened with the direct IVT-target approach used by
   `DuetPkg\BiosVideoThunkDxe\LegacyBiosThunk.c` and by Clover's copy.
   This driver instead writes a 3-byte stub into the real-mode buffer
   (`CD nn` = `INT nn`, `CB` = `RETF`) and enters *that*: the `INT` pushes a
   correct `FLAGS:CS:IP` frame for the BIOS, and the `RETF` satisfies
   `AsmThunk16`'s contract. With that change INT 10h and INT 13h both return
   normally.
2. **A device path needs an END node.** The first version published a single
   vendor node with no `END_DEVICE_PATH_TYPE` node; `GetDevicePathSize()`
   returned 0 and DxeCore hit `ASSERT (Size >= 0)` in
   `MdeModulePkg\Core\Dxe\Hand\Locate.c:492` as soon as another driver called
   `CoreLocateDevicePath`. The node is now `vendor(drive number) + END`.

Two further behaviour choices, both taken from Intel's CSM rather than from
Clover: interrupts are left **disabled** in the 16-bit frame
(`EFLAGS.IF = 0`, as `LegacyBiosDxe\Thunk.c` does), because a timer IRQ
delivered while the CPU is in real mode with the host's protected-mode IDT
torn down is not something a BIOS disk handler needs; and transfers are
bounced through a buffer below 1 MB described with the EDD **seg:offset**
form (offset 0, <= 127 sectors), so the BIOS is never asked to address memory
above 1 MB and a transfer cannot cross a 64 KB boundary.

## What changed in the tree

```
DuetPkg\BiosBlockIoDxe\BiosBlockIoDxe.inf   new   (DXE_DRIVER, depex Legacy8259)
DuetPkg\BiosBlockIoDxe\BiosBlockIo.h        new
DuetPkg\BiosBlockIoDxe\BiosBlockIo.c        new   entry point, handle/device path, install
DuetPkg\BiosBlockIoDxe\BiosInt13.c          new   AH=08h/41h/48h, AH=42h/43h, reset, trace
DuetPkg\BiosBlockIoDxe\LegacyThunk.c        new   AsmPrepareThunk16 + INT/RETF stub
DuetPkg\BiosBlockIoDxe\Edd.h                new   (from IntelFrameworkModulePkg\Csm\BiosThunk\BlockIoDxe)
DuetPkg\DuetPkgX64.dsc                      +1 component
DuetPkg\DuetPkg.fdf                         +1 INF
```

* One block device: **BIOS drive 0x80 only** (`BIOS_BLOCK_IO_DRIVE` in
  `BiosBlockIo.h`). The internal disk is deliberately not enumerated, so
  nothing in this image can write to it through this driver.
* Read **and write**: `EFI_BLOCK_IO_PROTOCOL.WriteBlocks` uses EDD AH=43h, so
  the existing `FSVariable` write-through to `\EFIVAR.BIN` works. Boot-time
  variable writes therefore persist on the USB stick even though the
  `ResetSystem()` raw-ATA flush still (correctly) skips a USB volume.
* Media geometry comes from EDD AH=48h (sector count and sector size), so the
  610 MB FAT32 volume and its partition are seen exactly as the BIOS sees
  them.
* Bottom three text rows carry a small status block: the INT 13h drive,
  geometry and live IVT vector, a read counter, and a "served via INT 13h"
  line. It is written directly to `0xB8000` like the Sse42Hv driver does.
* `CSM_BRINGUP_TRACE` (in `BiosBlockIo.h`) re-enables per-stage markers on
  VGA row 24 and on Bochs port 0xE9; it is compiled out in the delivered
  image.

Build provenance is unchanged (`edk2-stable201808`, `DuetPkgX64.dsc`,
RELEASE, `VS2015x86`/VS2019 16.11, Python 2.7 GenFds, `PostBuild.bat`); the
new module was built with `work\duet\build_csm.cmd`, then `build_fv.cmd`
(GenFds + PostBuild) and `mkduet.py`.

## Probe evidence (Bochs 3.1 + SeaBIOS 1.16, legacy BIOS)

The probe deliberately models the board's situation: the stick is attached to
a **USB OHCI** controller. SeaBIOS boots from it (its own USB stack + INT 13h),
but DUET has **no OHCI driver** (it ships UHCI/EHCI only), so the *only* way
DUET can see the volume is the new INT 13h driver - exactly like the board,
where the BIOS's legacy USB emulation owns an EHCI/UHCI controller that DUET
cannot use.

Baseline (unmodified `Sse42Hv_DUET.img`, same OHCI stick): DUET boots, BDS
finds no filesystem and shows the setup front page ("Continue / Select
Language / Boot Manager / Device Manager / Boot Maintenance Manager") - the
board's symptom, reproduced.

With this image, `out\Sse42Hv_DUET_csm_probe.txt` has the full log. Summary:

* `BiosBlockIoDxe` is dispatched, reads the IVT (`INT13=F000:E3FE`), probes
  drive 0x80 with AH=08h/41h/48h, gets EDD 3.0 geometry and installs
  `EFI_BLOCK_IO_PROTOCOL` on a vendor-device-path handle.
* DiskIo/Partition/FAT mount the volume; every read is an INT 13h AH=42h
  done in real mode and bounced through the below-1MB buffer.
* BDS loads and runs `\EFI\BOOT\BOOTX64.EFI` = `Sse42HvLauncher.efi`; COM2
  shows the launcher and the driver:
  `Sse42Hv: CPU gate PASS`, `KAT PASS`, `VMX up on 1 of 1 CPU(s)`,
  `launch OK - guest running in VMX non-root`, `S3 ARMED`, and then
  `driver entry returned OK (KAT done) - starting bootmgfw.efi`.
* The 0xB8000 dump in this SeaBIOS+OHCI configuration is blank (the VGA text
  buffer is not visible to the Bochs 0xB8000 hook there; the same hook works
  under the ROMBIOS boot used by the previous image's probe), so the banner
  evidence is the COM1/COM2 capture rather than a VGA dump.
* **The boot does not proceed past `starting bootmgfw.efi` in this probe.**
  A 620 s run on the same bytes gave byte-identical COM1 (40510 B) and COM2
  (672 B) logs. Every INT 13h transfer *before* `VMLAUNCH` works (the
  launcher and the 571 KB driver are read that way), but the first real-mode
  BIOS call issued after the hypervisor has launched its guest does not
  return; the Bochs log at the endpoint shows the hypervisor in VMX non-root
  (`VMWRITE`/`MOV_CR4`/`LIDT`/`POPFD` diagnostics, then SMM entry), not disk
  activity. The previous, non-CSM image reached
  `Loading driver at 0x000100000 ... bootmgfw.efi` at ~200 s on an ATA disk,
  because DUET's ATA driver needs no real-mode transitions. This looks like
  a **composition problem between the Sse42Hv VMX launch and real-mode BIOS
  calls**, not a block-I/O problem.

  The obvious fix, and the next thing to try, is in the launcher: call
  `LoadImage(\EFI\Microsoft\Boot\bootmgfw.efi)` **before** `StartImage` on
  the hypervisor driver, then `StartImage` it afterwards. `LoadImage` is what
  performs the 2.7 MB read, so doing it before `VMLAUNCH` keeps every INT 13h
  call in the pre-VMX world and the later `StartImage` needs no disk I/O.

## What a good boot on the board looks like

1. BIOS POST -> `Booting from USB HDD...`.
2. `WELCOME TO EFI WORLD!` (DUET EfiLdr).
3. A black text screen; at the top the Sse42Hv banner and milestones (as in
   `Sse42Hv_DUET_README.md`), and at the bottom three lines starting with
   `CSM: INT13 disk 0x80 EDD3.0 512B x1249920 IVT13=F000:...`,
   `CSM: reads=... sectors=... lastLBA=... writes=...`
   and `CSM: real-mode BIOS disk is serving the DUET boot`.
4. Windows Boot Manager -> `Loading files...` -> WinPE.

**The most valuable photo** is step 3 with both the Sse42Hv banner and the
`CSM: INT13 disk 0x80 ...` line, because together they prove that Windows was
reached through the BIOS's own disk services on this board.

## If it fails - what to photograph

| symptom | meaning | photograph |
|---|---|---|
| `WELCOME TO EFI WORLD!` then setup front page, no `CSM:` line | driver did not start or found no EDD drive | whole screen |
| `CSM: BIOS INT13 drive 0x80 not usable (no EDD)` on the bottom row | the BIOS drive has no EDD support | bottom three rows |
| `CSM: AH08 fail - drive 0x80 absent` | DL=0x80 is not the stick on this boot | bottom three rows |
| `CSM: real-mode thunk buffer allocation FAILED` | low-memory window exhausted | bottom three rows |
| `CSM: INT13 disk 0x80 ...` but then no boot | FAT/partition not mounted | screen after 30 s |

## What is unproven

* **Booting Windows through the CSM path after the hypervisor starts.** In
  this probe the chain stops at the first real-mode BIOS call made after
  `VMLAUNCH` (see above). Everything up to and including the Sse42Hv driver
  is proven over INT 13h; `bootmgfw.efi`'s load is not. Reordering the
  launcher's `LoadImage`/`StartImage` is the suggested fix.
* **The board itself.** In Bochs/SeaBIOS the INT 13h handler is SeaBIOS's
  polling USB-MSC code; on the board it is AMI's legacy-USB emulation (SMM
  assisted). The DUET side is identical, but AMI's handler has not been
  exercised by this probe. The `CSM:` line on the screen is what proves it on
  hardware.
* **A real SMM-based USB INT 13h** with interrupts disabled. Intel's CSM does
  the same, but it is unverified on this specific BIOS.
* **Writes through AH=43h on this USB stick.** Implemented and exercised in
  Bochs for the FAT/NV paths, but not proven on the board.
* **The 450 KiB payload test path** used earlier to characterise the BIOS is
  unrelated to this driver; nothing here writes to the internal disk.
* The probe's VGA text dump (see above) - the banner was verified on COM1 and
  COM2, not in a 0xB8000 dump, in this USB configuration.
