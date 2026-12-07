# DUET: our edk2 changes, build recipe and image tooling

This directory preserves the work that turned the upstream **DUET** reference
firmware into the firmware that boots on the target board, plus the scripts
that build the bootable DUET USB image and the probe harnesses used on the
rigs.

Everything here is text or small files. The upstream EDK2 source tree, the
Visual Studio build environment, Microsoft WinPE payloads and the multi-hundred
megabyte images are **not** committed; see [`../../MANIFEST.md`](../../MANIFEST.md).

## Upstream base

| | |
|---|---|
| repository | <https://github.com/tianocore/edk2.git> |
| tag | `edk2-stable201808` |
| commit | `cb5f4f45ce1fca390b99dae5c42b9c4c8b53deea` |
| commit subject | `MdePkg Cper.h: Add generic error macros for ARM platform` |
| local clone used | `work\duet\edk2-201808` (776 MB, detached at the tag) |
| local state captured | 15 modified files + 13 new files, as the seven patches below |

Apply the patches to a clean checkout, in `series` order:

```bat
git clone https://github.com/tianocore/edk2.git edk2-201808
git -C edk2-201808 checkout cb5f4f45ce1fca390b99dae5c42b9c4c8b53deea
for %p in (hw\duet\patches\000*.patch) do git -C edk2-201808 apply "%p"
```

The local clone had `core.autocrlf=true`; these are ordinary `git diff` patches
(not `git format-patch`), so `git apply` is the right tool.

**Line endings are load bearing, and the tree is CRLF everywhere.** The
`edk2-stable201808` objects for the `DuetPkg` / `IntelFrameworkModulePkg` files
these patches touch contain CRLF (`DuetPkg/FSVariable/FSVariable.c` is 67,033
bytes: 1,992 CRLF, 0 LF), so a checkout is CRLF on Windows *and* on Linux, with
`core.autocrlf` true or false; there is no LF tree to apply them to. The patches
match that: their `diff --git` / `index` / `---` / `+++` / `@@` headers are LF,
their context and removed lines are CRLF, and 450 of patch 0001's added lines
are CRLF as well. Two things follow:

* rewriting a patch to LF - a "tidy" `-replace "\r\n", "\n"` - turns every
  context line into a mismatch and `git apply` reports `patch does not apply`
  for every file. That is exactly how the first hosted `duet-fv` run
  (47939482899) failed its fetch/patch step, before any build ran;
* `core.autocrlf=true` hides that mismatch by normalising the CRLF base file to
  LF before comparing, but it rewrites the whole applied tree, so every apply
  must pass `-c core.autocrlf=false` (the same invocation `verify.yml` uses).

The patch series was checked with `git apply --check` against a fresh worktree
of `cb5f4f45`: all seven apply to its CRLF files with
`git -c core.autocrlf=false apply -p1`, and that combination also reproduces the
locally patched tree (536 files compared, 0 differences). The **committed patch
bytes** are the contract: `build_fv_ci.ps1`'s CI step extracts them from the git
object database (so a runner whose git converts line endings on checkout cannot
alter them) and applies them with `-c core.autocrlf=false`.

### `0007-duetpkg-biosvideo-thunk-eflags.patch`

`DuetPkg/BiosVideoThunkDxe/LegacyBiosThunk.c`, one hunk: before every
`AsmThunk16`, write `0x0202` to the last two bytes of the real-mode buffer -
the word the 16-bit interrupt handler's `IRET` pops as `EFLAGS`.

The handler is entered with a far call and returns with `IRET`, which pops EIP,
CS and EFLAGS.  The thunk reserves only the 4-byte far return address at the top
of the buffer (`stosd` in `InternalAsmThunk16`), so the popped EFLAGS word is
the never-initialised `RealModeBuffer + RealModeBufferSize - 2`.  A stray `TF`
there made the handler's `IRET` single-step the thunk epilogue: the trap was
delivered after `mov cr0` had entered long mode while the thunk's dummy
real-mode IDT was still loaded, and `#GP -> #DF ->` triple-faulted BDS.  This is
exactly what happened on a machine with a **PCI VGA**: `BiosVideoThunkDxe` binds
only to one, calls the VGA BIOS `INT 10h`, and every ISA-VGA rig was blind to
it.

`0x0202` is reserved bit 1 (always 1) plus `IF`; `TF=0`, `NT=0`, `IOPL=0`.  The
store is per call, so the next `IRET` gets the value regardless of what a
previous handler left at the top of the stack.  Confirmation (a COM1 print of
the word, then a seeded-word A/B), the before/after probe measurements and the
board's reset-loop-vs-frozen discriminator are in
[`../docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md`](../docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md).


## What each patch changes and why

### `0001-duetpkg-fsvariable-runtime-nv-flush.patch`

DUET has no flash and no SMM: its NV variable store is the file `\EFIVAR.BIN`
on the FAT32 boot volume, mirrored in RAM by `FSVariable`. Boot-services writes
are flushed through the FAT driver, but a variable written by the OS after
`ExitBootServices` only reached RAM. This patch adds:

* `DuetPkg/FSVariable/NvRuntimeFlush.c` - discovers the preallocated
  `EFIVAR.BIN` cluster chain at boot, then writes the 16 KiB store back with
  raw ATA PIO at `ResetSystem()` time (no boot-services pointer is dereferenced;
  the LBA range is fixed and verified, failures abort the flush but not the
  reset).
* `DuetPkg/Include/Protocol/DuetNvFlush.h` - the `gDuetNvFlushProtocolGuid`
  protocol that `AcpiResetDxe` calls.
* `FSVariable.c/.h/.inf`, `FileStorage.c`, `VariableStorage.h` - hooks for the
  runtime path and the boot-time chain discovery.
* `DuetPkg/Include/FlashLayout.h` - make `NV_STORAGE_FILE_PATH` the absolute
  `\EFIVAR.BIN` that the boot sector actually reads (upstream used the relative
  `.\Efivar.bin`).

### `0002-duetpkg-acpi-reset-nv-flush-hook.patch`

`AcpiResetDxe` calls the NV-flush protocol immediately before writing PM1_CNT /
the ACPI reset register / the 8042 reset line, and re-registers the protocol
pointer after `SetVirtualAddressMap`.

### `0003-duetpkg-bios-blockio-csm-thunk.patch`

`DuetPkg/BiosBlockIoDxe` - a CSM-style legacy block I/O driver. It exposes the
BIOS boot disk (INT 13h, EDD AH=41h/48h/42h) as `EFI_BLOCK_IO_PROTOCOL` so the
standard `DiskIo -> Partition -> FAT` stack can mount the volume the BIOS
itself booted from. This is needed on the target board because the AMI BIOS's
legacy USB support owns the controller before DXE starts, so DUET's own
UHCI/EHCI stack never sees the stick. The driver is a self-contained subset of
Intel's CSM `BlockIoDxe` (the same component Clover ships as
`LegacyBios/BlockIoDxe`): it calls the real-mode interrupt directly with the
MdePkg BaseLib thunk instead of instantiating `EFI_LEGACY_BIOS_PROTOCOL`.

### `0004-duetpkg-launcher-nvtest.patch`

* `DuetPkg/Launcher` - the tiny `\EFI\BOOT\BOOTX64.EFI` used on the stick. It
  loads `Sse42HvDxe.efi` and lets its entry point run (CPU gate, KAT, VMX
  bring-up, S3 arm) **before** starting the Windows boot manager; a load
  failure halts on the text console instead of booting Windows.
* `DuetPkg/NvTest` - test-only NV-variable persistence app. It is built by the
  DSC but deliberately absent from `DuetPkg.fdf`, so it never enters the
  shipped firmware volume.
* `DuetPkg/SetEnv_X64.bat` - convenience environment for a manual build.

### `0005-duetpkg-build-config.patch`

`DuetPkgX64.dsc` / `DuetPkg.fdf` / `DuetPkg.dec`:

* `BUILD_TARGETS = DEBUG|RELEASE` (the shipped images are RELEASE);
* `PcdMaxVariableSize = 0x1000` - the default 1 KiB cap is tight for the
  Windows installer's `Boot####` entries (full device path plus optional data)
  in a 16 KiB store;
* build and flash `Launcher.inf`, `BiosBlockIoDxe.inf` and `NvTest.inf`;
* drop `GraphicsConsoleDxe` from the FDF (the images use the text console and
  the hardware ConOut milestones);
* publish `gDuetNvFlushProtocolGuid` in the package DEC;
* whitespace cleanups in the FDF/DSC.

### `0006-intelframeworkmodulepkg-bds-endofdxe.patch`

`BdsDxe` / `GenericBdsLib`:

* **Signal `gEfiEndOfDxeEventGroupGuid`** once FV drivers are dispatched and
  `Driver####` images are loaded. Without this, `SecurityStubDxe`'s
  third-party-image deferral rejects every image outside the DUET FV with
  `EFI_ACCESS_DENIED` in `LoadImage()`.
* Always call `BdsLibConnectAll()` and `BdsLibEnumerateAllBootOption()` and
  append to the persisted `BootOrder` list. DUET persists `\EFIVAR.BIN`, so a
  boot USB stick moved to another port would otherwise leave the only boot
  entries pointing at a device that is not there.
* `SSE42HV-BDS:` debug prints around `LoadImage()` / bootable-handle lookup
  (the evidence logs in `../docs` quote these).

## The `bs32.com` VBR fix (not an edk2 source edit)

The upstream `DuetPkg/BootSector/bin/bs32.com` is **not** modified in the EDK2
tree. `mkduet.py` patches the 512-byte VBR while assembling the image:

* bytes `0x08C..0x0A1` become
  `8A 8E 0D 00 32 ED C1 E1 09 8B D9 C1 EB 09 90 90 90 90 90 90 90 90`
  (the upstream sequence is
  `8B 8E 11 00 C1 E1 05 8B D9 81 E3 FF 01 0F 85 3C 01 8B D9 C1 EB 09`);
* bytes `0x0B0..0x0B1` become `90 90`.

That is 22 changed bytes in total. The original and patched binaries, with
SHA256, are in
[`../blobs/duet/bootsector`](../blobs/duet/bootsector); the annotated
disassembly is [`scripts/bs32.dis.txt`](scripts/bs32.dis.txt).

## Build recipe

The exact toolchain matters. The image in `out\Sse42Hv_DUET_csm_final.img` was
produced with:

* Windows 10 x64, Visual Studio 2019 BuildTools with the v142 toolset
  (`vcvarsall.bat x86_amd64`);
* NASM 3.02 (`tools\nasm-3.02`);
* EDK2 BaseTools binaries from `work\duet\bt32` (`EDK_TOOLS_BIN`) - the frozen
  `GenFds.exe` cannot import its own package under modern Python;
* **Python 2.7** from `work\duet\py27` for `GenFds` / `PostBuild` only
  (`build_fv.cmd` sets this up).

Scripts, in order:

1. `build_duet_rel.cmd` - `build -p DuetPkg\DuetPkgX64.dsc -a X64
   -t VS2015x86 -b RELEASE -n 4`. **It exits 1 at its own GenFds step**; that is
   the known/expected failure, not a compile error.
2. `build_fv.cmd` - GenFds + PostBuild under Python 2.7; produces
   `Build\DuetPkgX64\RELEASE_VS2015x86\FV`.
3. `build_image.cmd` - runs `mkduet.py` to lay out the 639,959,040-byte FAT32
   image. It needs `work\duet\winpe` (Microsoft WinPE `BOOT.WIM`,
   `BOOTMGFW.EFI`, `BCD`, `BOOT.SDI`) and a hypervisor driver `.efi`.
4. `build_csm.cmd` - rebuilds only the new `BiosBlockIoDxe` module.

Rebuilt for the PCI-VGA fix (patch 0007) on 2026-12-07 with exactly this
recipe (VS2019 14.29.30133, Python 2.7.18, NASM 3.02):
`build_duet_rel.cmd` compiled `BiosVideo` and exited 1 at its own GenFds step as
documented, then `build_fv.cmd` produced
`Build\DuetPkgX64\RELEASE_VS2015x86\FV\Efildr20`, SHA256
`D26888A4D7D3676D95761917D151056579AC2546C76A06EC2EC25140CF923EEE`
(`DUETEFIMAINFV.Fv`
`E64FBF2E64000D11ADE393FA69398A2B6BC68509C1B1DC7B4CB917DA146F02E3`).  That
loader is what is committed in `hw/blobs/duet/fv` and what the rebuilt boot
image carries; the image built from it twice is byte-identical
(`854814DEB366F4759B893B9CF9693731F890D44C9B4EF7FEE8E8FF2AE568B1A5`) and boots
the `slot1=pcivga` configuration to the menu.

## Building the FV in CI, and proving the blob

`build_fv_ci.ps1` is the scripted form of the recipe and needs no checked-in
binaries: it creates `Conf/` from `BaseTools/Conf/*.template` with the
discovered v142 toolset paths, builds the 201808 BaseTools C tools from source
(with `/WX` removed and Pccts `antlr`/`dlg` built first - the 2018 headers warn
under modern MSVC), provides the `Trim`/`GenFds` Python 2.7 entry points the
frozen BaseTools would have provided, and runs
`BaseTools/Source/Python/build/build.py`.

The `build.yml` job `duet-fv` (windows-2022, EXPERIMENTAL/`continue-on-error`
until its first hosted green run) installs Python 2.7.18 and NASM 3.02, fetches
`edk2-stable201808` at `cb5f4f45`, applies the seven patches, runs the script
and **fails unless `DUETEFIMAINFV.Fv` equals
`E64FBF2E64000D11ADE393FA69398A2B6BC68509C1B1DC7B4CB917DA146F02E3`**.  The same
script reproduced that volume byte-for-byte on the development host (VS2019
14.29).  `Efildr20` is uploaded with the FV, but its hash is not the
reproducibility contract: PostBuild LZMA-compresses the standalone
`DxeCore.efi`/`DxeIpl.efi`, whose PE headers are build-time dependent, so the
wrapper differs even when the volume is identical.  The shipped loader remains
the locally built `D26888A4...` blob; the CI job proves the FV inside it.



All scripts hardcode the original workspace root,
`C:\Users\ejtagle\Documents\deepseek-harness\default-workspace`. Either recreate
that layout or edit the `ROOT` / `WORKSPACE` variables; the paths are preserved
verbatim so the provenance is unambiguous.

`mkduet.py` also preallocates the 16 KiB `\EFIVAR.BIN` store as four contiguous
4 KiB clusters and requires the boot sector's literal root-directory lookup of
`EFIVAR  BIN`. Do not let the FAT driver move or fragment that file.

## Scripts and probe harnesses

| file | purpose |
|---|---|
| `build_duet.cmd`, `build_duet_n1.cmd`, `build_duet_rel.cmd` | compile the DUET modules (DEBUG / iteration / RELEASE) |
| `build_fv.cmd` | GenFds + PostBuild with Python 2.7 |
| `build_fv_ci.ps1` | self-contained FV build for CI: BaseTools from source, `Conf/` generation, Python 2.7 tools, FV-hash assertion |
| `build_csm.cmd` | rebuild only `BiosBlockIoDxe` |
| `build_image.cmd`, `mkduet.py` | assemble the bootable USB image |
| `mk_nvprobe_rt.py`, `mk_probe_txt.py`, `nvtool.py` | insert/inspect the `NvTest` probe and its result text |
| `run_boot.ps1`, `run_probe.ps1`, `run_csm_probe.ps1`, `run_ide_probe.ps1`, `run_usbdiag.ps1` | Bochs/rig probes for the DUET image, CSM block I/O, IDE and USB |
| `verify_final.py`, `verify_img.py`, `fvcheck.py`, `fatls.py` | structural and FAT/FV checks |
| `extract_winpe.py`, `extract_wim.py` | unpack the Microsoft WinPE inputs |
| `nmake_proxy.c`, `nmake_proxy.exe` | tiny `nmake` shim used to get the old EDK2 build running |
| `bs32.dis.txt` | annotated disassembly of the patched VBR |
| `build.meta.txt`, `genfds*_cmd.txt`, `nmake_args.txt`, `bc_test.txt` | build provenance: exact commands and timing |

`nmake_env.txt` and `shell_env.txt` were deliberately **not** imported: they
are full environment dumps that embed the machine-specific DeepSeek Harness
install path, and `build_fv.cmd` / `build_duet_rel.cmd` set every variable
needed for the build themselves. They are not build inputs.

## Small binaries kept here

[`../blobs/duet`](../blobs/duet) contains the irreplaceable small outputs:

* `fv/DUETEFIMAINFV.Fv` (1,048,576 B), `fv/Efildr20` (483,328 B),
  `fv/Efildr20Pure` (454,299 B);
* `launcher/Sse42HvLauncher.efi` (9,152 B) and `launcher/NvTest_pad.efi`
  (9,152 B);
* `bootsector/` - `Mbr.com`, upstream `bs32.com`, the patched
  `bs32-vbr-fix.com`, `bootsect.com`, `bs16.com`, `Start32.com`.

Their SHA256 values are in
[`../blobs/SHA256SUMS`](../blobs/SHA256SUMS).

## Rebuild expectations

`mkduet.py` is deterministic: the same FV, launcher, driver and WinPE payload
produce the same image bytes. The final image's SHA256 is recorded in
`MANIFEST.sha256`; note that `out\Sse42Hv_DUET_csm_final.sha256.txt` is stale
(the image was regenerated after a read-only probe let DUET write its NV store
back through Bochs). Use the manifest hash, not the old `.sha256.txt`.

The same determinism holds for the release image builder: two
`hw\release\mk_bootusb.py` runs from the same inputs (the updated `Efildr20`,
`Sse42HvDxe.efi` and `Sse42HvBootMenu.efi`) produced the identical image
`854814DEB366F4759B893B9CF9693731F890D44C9B4EF7FEE8E8FF2AE568B1A5` (269,980,672
B).  `hw/blobs/SHA256SUMS` pins the loader the builder verifies, so a stale
`Efildr20` cannot silently be shipped after a DUET source change.
