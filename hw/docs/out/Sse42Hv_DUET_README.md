# Sse42Hv DUET USB image - `Sse42Hv_DUET.img`

**Write with DD / raw image mode only. This is a complete disk image, not a filesystem.**
Writing it as a file copy will destroy the MBR and produce an unbootable stick.

| | |
|---|---|
| file | `out\Sse42Hv_DUET.img` |
| size | 639,959,040 bytes (610.3 MiB / 1,249,920 sectors) |
| sha256 | `FA93659888AE7E25AB874085E48A996D0EDC4A334ECAE4029B2C387FCFA59E47` |
| partition | 1 active FAT32-LBA (type 0x0C) at LBA 2048, 1,247,872 sectors |
| clusters | 4 KiB (8 x 512 B), 155,675 clusters, `HiddSec = 2048` |
| volume label | `SSE42HV` (BPB and root-directory label entry) |
| NV store | `\EFIVAR.BIN`, 16,384 B, preallocated at LBA 6610 (4 contiguous clusters) |
| runtime NV flush | `ResetSystem()` hook, legacy IDE only - see below |
| driver | `Sse42HvDxe_hw_hw.efi`, 571,296 B, sha256 `4C099B62ECC063DBFB68B0F2A995043A7091F4930F70F58F5E3AAFB9E4CF12AF` |

## What it is

A **DUET** (EDK2 `DuetPkg`) legacy-BIOS -> UEFI bridge on a USB-HDD image:

```
AMI legacy BIOS (USB HDD, DL=0x80)
  \- DUET MBR (Mbr.com) -> active partition VBR (bs32.com, FAT32)
       \- \EFILDR20  (DUET EfiLdr: Start32 + Efi64 + compressed DXE FV)
            \- DUET DXE: boot/runtime services, ConOut, GOP/VGA, block I/O,
               ACPI/SMBIOS tables, FAT, BDS
                 \- \EFI\BOOT\BOOTX64.EFI  = Sse42HvLauncher.efi
                      +- load \Sse42HvDxe.efi   <- driver entry runs here
                      |    (CPU gate, KAT, VMX on all CPUs, S3 arm;
                      |     entry banner + 7 milestone lines to 0xB8000)
                      \- load \EFI\Microsoft\Boot\bootmgfw.efi
                           \- \sources\BOOT.WIM -> WinPE -> X:\Windows\System32>
```

**Ordering guarantee:** `Sse42HvLauncher.efi` calls `LoadImage`+`StartImage` on
`\Sse42HvDxe.efi` and only then loads `bootmgfw.efi`. If the driver fails to
load or its entry point returns an error, the launcher prints
`Sse42Hv launcher: DRIVER FAILED - not starting Windows` and halts: Windows is
**not** started with a missing/broken hypervisor.

## NV variables (UEFI NVRAM emulation)

**Answer: yes - DUET emulates UEFI NV variables, they live in a file on the
stick, and they survive power-off and a change of USB port.**

DUET has no flash and no SMM, so the platform does **not** build
`VariableRuntimeDxe`, `VariableSmm` or `EmuVariableFvbRuntimeDxe`, and the
`FaultTolerantWrite`/FVB driver is disabled (`DuetPkg/FvbRuntimeService/DUETFwh.inf`
is commented out in both `DuetPkgX64.dsc` and `DuetPkg.fdf`). What it does
build is `DuetPkg/FSVariable/FSVariable.inf` (`DuetPkgX64.dsc` line 195,
`DuetPkg.fdf` line 54). Its own header says it plainly:

> "All variable code, variable metadata, and variable data used by Duet
> platform are on disk. They can be changed by user. BIOS is not able to
> protect those."  -- `DuetPkg/FSVariable/FSVariable.h`

So the NV store is a **16 KiB file, `\EFIVAR.BIN`, in the root of the FAT32
partition** (`DuetPkg/Include/FlashLayout.h`: `NV_STORAGE_SIZE 0x4000`):

| stage | what happens |
|---|---|
| `bs32.com` (VBR) | scans the FAT32 root for the literal 8.3 name `EFIVAR  BIN` and passes its directory entry to Start32 |
| `Start32` (inside `\EFILDR20`) | reads exactly 0x4000 bytes to 0x15000 and saves the FAT volume serial at 0x19000; file missing -> status byte 1, wrong size -> 2 |
| `DxeIpl` `PrepareHobNvStorage()` | copies the 16 KiB into the RAM variable FV at top of memory, formats an empty store when the status byte says the file was missing/bad, and publishes the FlashMap HOB (base, size, volume serial, file path) |
| `FSVariable` | serves `GetVariable`/`SetVariable`/`GetNextVariableName`/`QueryVariableInfo` from the RAM copy (fast reads) and writes the whole 16 KiB back to `\EFIVAR.BIN` through the FAT driver on every change, with a last-chance flush in an `ExitBootServices` notify; after that, a `ResetSystem()` hook can rewrite the preallocated range with raw ATA PIO (see below) |

The store is bound to the volume by its **FAT volume serial**, not by a device
path, so moving the stick to a different USB port (or a different machine)
still finds it. Verified in Bochs by moving the disk from `ata0-master` to
`ata1-master` - different device path, same volume - and the persisted counter
continued 3 -> 4.

**Capacity:** 16,384 B total, 28 B store header, ~16,356 B usable,
**4,064 B maximum for a single variable** (this image raises
`PcdMaxVariableSize` from 1 KiB to 4 KiB; Windows Boot Manager writes a
1,537-byte `CurrentPolicy`, which the stock 1 KiB limit would have rejected
with `EFI_INVALID_PARAMETER`).

**What persists:** every variable written while boot services are running -
DXE drivers, BDS, and Windows Boot Manager. After two boots of a copy of this
image the store held 13 live variables, including `MTC`, `PlatformLang`,
`Lang`, `ConOut`/`ConIn`/`ErrOut`, `Boot0000`, `BootOrder`,
`MemoryTypeInformation`, `LastEnumLang`, and Windows Boot Manager's own
`CurrentPolicy` (1,537 B, attributes `NV|BS|RT|TIME_BASED_AUTH`),
`CurrentActivePolicy` and `BootDebugPolicyApplied`. That is real OS/firmware
interaction going through DUET and coming back after a power cycle. (The
delivered file itself is rebuilt with a pristine empty store; a boot writes
it.)

**And, on supported media, variables written *after* `ExitBootServices`:**
`ResetSystem()` is a UEFI **runtime service**, and the OS calls it while it is
shutting its own storage drivers down - the last moment firmware is allowed to
touch the disk. A runtime flush hooked there now rewrites the 16 KiB store to
its preallocated cluster range, so a `SetVariable` that happened at runtime is
committed by the reset itself. See the next section for exactly what that
covers and what it cannot.

### Runtime write-back at `ResetSystem()`

`ResetSystem()` lives in **`DuetPkg/AcpiResetDxe`** (`Reset.c`,
`MODULE_TYPE = DXE_RUNTIME_DRIVER`, component in `DuetPkgX64.dsc`, `Reset.inf`
in `DuetPkg.fdf`). `InitializeReset()` overwrites
`SystemTable->RuntimeServices->ResetSystem` with `EfiAcpiResetSystem` (the
earlier DxeCore placeholder is `CoreEfiNotAvailableYetArg4`) and installs the
Reset Architectural Protocol. `EfiAcpiResetSystem()` writes the FADT
`RESET_REG` (I/O, MMIO or PCI config) and falls back to the 8042 `0xFE` reset
line. DUET's DxeIpl `PrepareFadtTable()` only copies `RESET_REG`/`RESET_VALUE`
and the PM timer - not `PM1_CNT`/`SLP_TYP` - so `EfiResetShutdown` lands in the
same reset path.

The flush is hooked at the very top of `EfiAcpiResetSystem()`, before any reset
register is written:

* `FSVariable` publishes a new DUET-specific protocol,
  `gDuetNvFlushProtocolGuid` (`DuetPkg/Include/Protocol/DuetNvFlush.h`, one
  `Flush()` call). `AcpiResetDxe` locates it at init (with a protocol notify as
  a fallback), converts the pointer in an `EVT_SIGNAL_VIRTUAL_ADDRESS_CHANGE`
  notify, and calls `Flush()` before it resets. The returned status is
  deliberately ignored - a failed flush must never stop the reset.
* `Flush()` is idempotent and picks the legal path itself:

  | situation | path |
  |---|---|
  | `ResetSystem()` during boot services (BDS, capsule update, ...) | ordinary FAT write-through (`FileFlushStore`); the FAT driver is still callable |
  | `ResetSystem()` at runtime, store not dirty | return immediately; no disk I/O at all |
  | `ResetSystem()` at runtime, store dirty | raw ATA PIO write of the 16 KiB store to its fixed LBA range |

* The runtime path is safe because **nothing is discovered at reset time** and
  no boot-services contract is used:

  1. At boot, while `EFI_BLOCK_IO_PROTOCOL` is still callable,
     `FSVariable`'s simple-file-system notify parses its FAT32 volume (BPB,
     root directory, `EFIVAR.BIN` directory entry, FAT chain). It requires the
     file to be exactly `0x4000` bytes with a **contiguous** chain of four
     4 KiB clusters - exactly what `mkduet.py` preallocates - computes the
     absolute LBA (partition start from the `HD()` device-path node plus the
     volume-relative sector), and reads the legacy ATA channel/drive from the
     `Ata()` device-path node (`MSG_ATAPI_DP`). If any check fails the store is
     marked "not runtime flushable" and the flush is a clean no-op.
  2. At reset, `NvRawWriteStore()` sanity-checks the RAM store header, issues
     `IDENTIFY DEVICE` on the legacy ports (0x1F0/0x3F6 or 0x170/0x376),
     verifies the target range fits the device's LBA capacity, then writes
     **only** those 32 sectors, one `WRITE SECTORS` command per sector,
     followed by `FLUSH CACHE`. All polling is bounded (a broken or absent
     controller costs at most a few seconds); every error aborts the flush and
     the reset still happens. FAT metadata, directory entries and every other
     file are never touched, so even a torn write can only damage the store
     contents - which the next boot's signature/format check handles.
  3. No boot-services pointer is used at runtime. The ATA path is pure port
     I/O; its state (LBA, sector count, port base, drive) lives in
     `EfiRuntimeServicesData` and is converted for virtual mode together with
     the protocol and the store pointer. This round also registers
     FSVariable's `EVT_SIGNAL_VIRTUAL_ADDRESS_CHANGE` handler, which upstream
     declared but never hooked up - without it the variable service only works
     if the OS identity-maps the runtime ranges.

**What still cannot persist - plainly:**

* **The USB stick on the real board.** A USB mass-storage device has no legacy
  ATA device path, and DUET's USB stack is a set of boot-services drivers that
  are gone after `ExitBootServices`; making UHCI/EHCI + USB mass storage
  runtime-safe is not a small, safe change. The flush **detects** that media
  and skips cleanly. The same applies to AHCI/SATA in AHCI mode, SCSI and
  anything else that is not a legacy/compatibility-mode IDE channel. On those
  media a runtime `SetVariable` still only updates the RAM copy.
* **An OS that does not call `ResetSystem()`.** If the OS writes ACPI
  `PM1a_CNT`/`SLP_TYP` itself, pokes the chipset reset register directly,
  triple-faults, is reset by a watchdog, or the power is simply cut, no
  firmware code runs and runtime variables are lost. Only the orderly
  `ResetSystem(ResetWarm|ResetCold|ResetShutdown)` path is covered.
* **An external power cut during the flush itself** can tear the 16 KiB store
  (there is no journal in DUET's store format). The write is small and the
  reset is issued only after it completes, so the window is short, but it is
  not atomic. Gross corruption is detected and re-formatted on the next boot;
  DUET trusts the rest of the metadata, as its own header says.
* If `EFIVAR.BIN` was deleted, moved or reallocated so its chain is no longer
  the expected contiguous range, the next boot detects that and disables the
  runtime flush for that boot.

Consequence on the real board (USB): `Boot####` entries created by the Windows
*installer* at runtime still do not survive a reboot there. DUET's BDS
therefore re-enumerates at every boot and starts `\EFI\BOOT\BOOTX64.EFI`,
which is `Sse42HvLauncher.efi` - Windows is reached through that fixed chain,
not through an OS-written `BootOrder`. On a machine where the DUET volume is an
IDE disk in legacy mode, the runtime flush does preserve those entries.

**If `EFIVAR.BIN` is deleted** (or is corrupt/unreadable): the boot sector
reports "not present", `DxeIpl` formats a fresh empty store, the platform
comes up with default variables, and the file is recreated on the first
variable write. Windows boot entries and any other stored variables are gone -
that file *is* the NV memory.

**Boot-loop safety:** because the store now really persists, DUET's own
auto-enumerated `BootOrder`/`Boot0000` survive a power cycle, and their device
paths go stale when the stick changes port. `BdsDxe` now always also
enumerates boot options (appending them after any persisted ones), so a stale
`BootOrder` can no longer leave the machine sitting in the setup front page.
This is patch 5 in the list below.

### Persistence test (Bochs, legacy BIOS)

`DuetPkg/NvTest/NvTest.c` (built by `DuetPkgX64.dsc` but deliberately **not**
in `DuetPkg.fdf`, so it never enters the shipped firmware volume) is a UEFI
application that prints the store contents, sets `NvTestCount` (NV|BS|RT,
private GUID) and `NvTestGlobal` (global namespace), and halts. Four
consecutive cold boots of the *same* disk image - separate Bochs processes, so
DRAM is lost between them - on the same stick:

```
boot 1: NvTestCount ABSENT (first boot or variables lost)   -> set to 1
boot 2: NvTestCount FOUND from previous boot = 1            -> set to 2
boot 3: NvTestCount FOUND from previous boot = 2            -> set to 3
boot 4: NvTestCount FOUND from previous boot = 3            -> set to 4   (ata1-master)
        NvTestGlobal already present (persisted), UINT64 is = 42330
        NvTestCount attributes = 7   size = 1
```

`QueryVariableInfo` as seen by that application: `MaxVariableStorageSize =
16356`, `MaximumVariableSize = 4064`.

### Runtime persistence test (Bochs, legacy BIOS)

`out\Sse42Hv_DUET_nvprobe_rt.txt` has the full log. The same `NvTest`
application is armed by a `\NVTEST.RT` marker file in the test image (target
count 2; the shipped image has neither the app nor the marker). It reads
`NvRtCount`, and until that reaches 2 it:

1. prints the value it found (or ABSENT),
2. calls `ExitBootServices()`,
3. writes `NvRtCount` as NV|BS|RT **at runtime, after the FAT driver is gone**,
4. calls `ResetSystem(EfiResetCold)`.

Nothing between (3) and (4) touches the disk except the new runtime flush. The
test app is padded to the launcher's 9,152 bytes so that the test image has the
**same on-disk layout as the delivered image**: `\EFIVAR.BIN` at LBA 6610,
chain `[264,265,266,267]`. One Bochs process; each `boot N` block is a full
cold reset - BIOS re-POSTed, DRAM lost - of the same disk image:

```
rtG1  boot 1: NvRtCount ABSENT          -> runtime SetVariable 1 -> ResetSystem
             NVF: ready lba=6610 sec=32
             NVF: flush called rt=1, dirty=1, raw=1
             NVF: identify ok, capacity=1249920
             NVF: write done status=0
rtG1  boot 2: NvRtCount FOUND = 1        -> runtime SetVariable 2 -> ResetSystem
             NVF: write done status=0
rtG1  boot 3: NvRtCount FOUND = 2        -> PROVEN, halt
rtG2  boot 4: NvRtCount FOUND = 2        -> PROVEN, halt   (separate Bochs
              process on the same disk image: power-off/power-on, no reset)
on-disk EFIVAR.BIN after rtG2 (LBA 6610, same layout as the delivered image):
  [live] NvRtCount  attr=0x00000007  size=1  data=32      (0x32 = '2')
```

`NvRtBoots`, written at boot services, increments 1 -> 4 across the same boots,
so the ordinary path and the runtime path are shown side by side in one log.
Wall times: rtG1 150.5 s, rtG2 70.3 s (budget stops; Bochs is then force-killed
after the app has halted). The test image is a separate image:
`\EFI\BOOT\BOOTX64.EFI` is `NvTest.efi` built from the same firmware sources,
plus the marker file. `NvTest` is not in `DuetPkg.fdf`, so it is not in the
firmware volume and not in the shipped image; the delivered image boots the
launcher as before.

The shipped image itself was also booted from a copy of the delivered bytes and
reached Windows Boot Manager (launcher, driver, `bootmgfw.efi`, "Loading
files..." progress bar) - see `out\Sse42Hv_DUET_probe.txt`.

## Build provenance

* EDK2 tag **`edk2-stable201808`** (the last EDK2 release that contains
  `DuetPkg`; it was removed from later tags). Source: `tianocore/edk2` GitHub.
* Built on Windows with **Visual Studio 2019 Build Tools 16.11** (cl 19.29),
  toolchain tag `VS2015x86` (2015 paths repointed at VS2019), BaseTools from
  `tianocore/edk2-BaseTools-win32`, NASM 3.02, and the era-correct
  **Python 2.7.18** for `GenFds` (the 2018 GenFds is Python 2 only).
* `DuetPkgX64.dsc`, target **RELEASE**, `PostBuild.bat` then produces
  `EfiLdr20` (Start32 + Efi64.com2 + GenPage'd Efildr64). `Efildr20Pure` is
  451,752 B, still below GenPage's 0x70000 page-table limit.
* Two real DuetPkg defects had to be fixed (documented, minimal):
  1. **FAT32 VBR root-directory bug** in `DuetPkg/BootSector/bs32.com`:
     it sizes/scans the FAT32 root directory from `BPB_RootEntCnt`, which is
     **0** on FAT32, so the root directory is never read and `EFILDR20` is
     never found. The VBR is patched to use `SectorsPerCluster` (one 4 KiB
     cluster, 128 entries), and the now-wrong `add ax,bx` that shifted the
     first-cluster LBA is NOPed. Patch bytes are visible at VBR offsets 0x8C
     and 0xB0 (see verification log).
  2. **DUET BDS never signals EndOfDxe.** With `SecurityStubDxe`'s third-party
     image deferral, every image outside the DUET FV (i.e. `\EFI\BOOT\BOOTX64.EFI`,
     the driver, `bootmgfw.efi`) gets **EFI_ACCESS_DENIED** from `LoadImage`.
     `IntelFrameworkModulePkg/Universal/BdsDxe/BdsEntry.c` now calls
     `EfiEventGroupSignal (&gEfiEndOfDxeEventGroupGuid)` after `Driver####`
     processing and before `PlatformBdsPolicyBehavior`.
* NV-variable work (previous rounds + this round), all in `DuetPkg` plus one
  BDS change:
  3. `DuetPkg/Include/FlashLayout.h`: `NV_STORAGE_FILE_PATH` changed from the
     upstream relative `L".\\Efivar.bin"` to the absolute `L"\\EFIVAR.BIN"`
     that the UEFI file protocol actually specifies (FatPkg happens to
     normalise the old form, but it is not a legal path).
  4. `DuetPkg/FSVariable/{FileStorage.c,FSVariable.c,VariableStorage.h,FSVariable.h,FSVariable.inf}`:
     the upstream driver only wrote the store *incrementally* through the FAT
     driver, reported success even when nothing reached the disk, dereferenced
     a NULL `EFI_FILE_PROTOCOL` when the store file could not be created, and
     on every FAT mount blindly overwrote the file with the RAM copy (which
     destroys a good store if the boot sector failed to load it). It now:
     writes the whole 16 KiB store on every change (a full image can never
     leave a half-updated variable behind), tracks a `Dirty` flag, flushes it
     from an `ExitBootServices` notify while the FAT driver is still callable,
     creates the file on demand, keeps the RAM copy authoritative at runtime,
     and - when the RAM store is still empty at first mount - adopts the file
     instead of overwriting it.
  5. `IntelFrameworkModulePkg/Universal/BdsDxe/BdsEntry.c`: always append the
     auto-enumerated boot options to whatever `BootOrder` produced. With real
     NV persistence a stale `BootOrder` (device path of a different USB port)
     would otherwise leave BDS with nothing bootable and park the machine in
     the setup front page.
  6. **Runtime NV flush (this round)**: new
     `DuetPkg/Include/Protocol/DuetNvFlush.h` and
     `DuetPkg/FSVariable/NvRuntimeFlush.c`; changes to
     `DuetPkg/FSVariable/{FileStorage.c,FSVariable.c,FSVariable.h,VariableStorage.h,FSVariable.inf}`,
     `DuetPkg/AcpiResetDxe/{Reset.c,Reset.inf}`, `DuetPkg/DuetPkg.dec`,
     `DuetPkg/NvTest/NvTest.c` and `mkduet.py` (test-only marker file).
     FSVariable publishes the flush protocol, learns the store's fixed LBA
     range from the FAT at boot and writes it with raw ATA PIO at runtime;
     AcpiResetDxe calls it before it resets. FSVariable's
     `EVT_SIGNAL_VIRTUAL_ADDRESS_CHANGE` handler is now actually registered
     (upstream declared it but never wired it up).
* FDF change: `GraphicsConsoleDxe` removed so DUET's console stays in **VGA
  text mode**; this is what keeps the driver's direct `0xB8000` banner and
  panic screen visible on the board (which has no serial port).

## BIOS settings (ASUS P5G41T-M LX, AMI legacy)

1. **Legacy only - no UEFI boot entry.** Boot -> Boot Device Priority: the USB
   stick first (it appears as a hard disk / "USB HDD").
2. Enable **Legacy USB Support** and USB mass-storage emulation as **Hard
   Disk** (the board already presents it as drive `0x80`; this image assumes
   `DL=0x80`).
3. Disable "Boot Booster"/"Fast Boot" if present, so POST gives the USB device
   time to enumerate.
4. SATA mode does not matter for this image (the stick is USB); leave the
   board's normal setting.
5. Do not enable any "UEFI/EFI boot" option - there is none on this board; the
   image boots through the legacy MBR.

## What a good boot looks like

1. BIOS POST -> `Booting from USB HDD...` (BIOS text).
2. Text screen shows `WELCOME TO EFI WORLD!` (DUET EfiLdr) - this proves the
   DUET DXE environment started.
3. A black text screen with, at the top:
   `Sse42Hv: driver entry` and a stage/progress line, then the seven
   milestones:
   ```
   Sse42Hv: CPU gate PASS
   Sse42Hv: KAT PASS
   Sse42Hv: VMX up on N of N CPU(s)
   Sse42Hv: launching guest (VMLAUNCH)...
   Sse42Hv: launch OK - guest running in VMX non-root
   Sse42Hv: S3 ARMED - suspend enabled (RISK: real-HW S3 unvalidated)
   Sse42Hv: handing off to the OS loader (display held 15000 ms)
   ```
   The hypervisor holds the screen for 15 s.
4. Windows Boot Manager logo / "Windows is loading files..." -> WinPE ->
   `X:\Windows\System32>`.

**A close-up photo of step 3 is the single most valuable photo**: it proves the
driver ran in DUET's UEFI environment on this board.

## If it fails - what to photograph

| symptom | photograph |
|---|---|
| black screen after "Booting from USB HDD" | the whole screen; try a second stick/port |
| `MBR Err:??` / `BStart BError` | screen (VBR/MBR diagnostic strings) |
| `WELCOME TO EFI WORLD!` then nothing | screen; wait 30 s (DUET BDS may take time) |
| driver banner but KAT FAIL / panic | **entire panic screen** (it is text at 0xB8000; hold the camera square) |
| driver OK but no Windows | screen after the 15 s hold; if it reboots, note how long until reset |
| Windows boot manager but no WinPE prompt | screen at 60/120/300 s; note the last Windows message |

Because the driver writes directly to `0xB8000`, a panic is always visible as
text even if DUET's own console output is invisible.

## Verification performed (Bochs / SeaBIOS, legacy BIOS)

`out\Sse42Hv_DUET_probe.txt` is the VGA-text + COM-log probe of **this** image
(`sha256 FA936598...`), 200.4 s on Bochs 3.1 + SeaBIOS legacy BIOS. It was run
on a copy of the delivered file so the shipped image stays pristine; a boot
writes the NV store, so the copy's hash after the run differs by design. The
probe shows the whole chain:

* BIOS -> DUET MBR -> DUET VBR -> EfiLdr -> DXE -> `WELCOME TO EFI WORLD!`;
* BDS `LoadImage(\EFI\BOOT\BOOTX64.EFI) = Success` (this is where the EndOfDxe
  fix matters - without it the answer was `Access Denied`);
* `Sse42HvLauncher.efi` ran and printed, on COM2:
  `Sse42Hv launcher: loading \Sse42HvDxe.efi BEFORE bootmgfw`;
* the driver loaded and ran (DxeCore serial log shows its image, then
  `InstallProtocolInterface: 4E9F1A2C-7B33-4D08-9C55-AABBCCDDEEFF`), and the
  **VGA text dump shows the entry banner, stage line and all seven milestone
  lines** with `KAT PASS`, `VMX up on 1 of 1 CPU(s)` (single vCPU in Bochs;
  the board's two cores will show 2 of 2) and `S3 ARMED`;
* the launcher printed
  `Sse42Hv launcher: StartImage(\Sse42HvDxe.efi) returned: Success` and
  `driver entry returned OK (KAT done) - starting bootmgfw.efi`;
* DxeCore then logged `Loading driver at 0x00010000000 ... bootmgfw.efi`, i.e.
  **after** the driver, and COM2 captured the Windows Boot Manager's
  `Loading files...` screen with a 200-write progress bar.

The NV evidence is in two files: `out\Sse42Hv_DUET_nvprobe.txt` (previous
round, four cold boots of the boot-services test, `NvTestCount` 1 -> 4) and
`out\Sse42Hv_DUET_nvprobe_rt.txt` (this round, two cold resets plus a separate
power cycle, with `NvRtCount` written only after `ExitBootServices` and
committed by the `ResetSystem()` flush).

The probe stopped on its 200 s budget during/after the Boot Manager's
`Loading files...` progress: it did **not** reach the `X:\Windows\System32>`
prompt within the budget. Reaching bootmgfw and its file-loading progress is
the last step the emulator can show cheaply; WinPE's own progress needs longer
or real hardware.

Not verified here: the real P5G41T-M LX (ICH7 USB enumeration by DUET's USB
stack, BIOS USB-HDD geometry, GOP output to the physical monitor, Windows PE
on real hardware, S3 resume). The image deliberately keeps DUET's UHCI/EHCI/
USB bus/USB mass-storage drivers so the stick is visible to DUET after the
BIOS hand-off.

Also not proven on real hardware: the `ResetSystem()` runtime flush. It is
proven in Bochs on a legacy-IDE disk (the test above) and is code-identical for
the shipped image, but on the board's USB stick the store has no legacy ATA
device path, so the flush is detected-as-unsupported and skipped by design.
Runtime variables therefore still need a legacy/compatibility-mode IDE volume
to survive an orderly reset. The Bochs runtime test also stays in physical
mode (the test app never calls `SetVirtualAddressMap`); the protocol and store
pointers are converted by the standard `EVT_SIGNAL_VIRTUAL_ADDRESS_CHANGE`
handlers, but only a real OS shutdown would exercise that conversion.
