# Building Sse42HvDxe

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


**Status: the driver builds.** `out/Sse42HvDxe_DEBUG.efi` (133,696 bytes) and
`out/Sse42HvDxe_RELEASE.efi` (133,440 bytes) were produced from this tree by
EDK2 with the CLANGPDB toolchain. Verified on the artifacts:

```
Machine:   IMAGE_FILE_MACHINE_AMD64
Subsystem: IMAGE_SUBSYSTEM_EFI_BOOT_SERVICE_DRIVER (0xB)
ImageBase: 0x0        Sections: .text .rdata .data .reloc
Imports:   none       Driver strings ([Sse42Hv]) present
```

One command reproduces it: `powershell -ExecutionPolicy Bypass -File tools\build_efi.ps1`

## 1. Toolchain decision (important)

The module is **X64 only** and must be built with a **GCC-compatible**
toolchain (`CLANGPDB` here, or the GCC family - `GCCNOLTO` in the pinned edk2, which selects the System V assembly variant automatically; see `docs/ASM_ABI.md`). It cannot be built with `-t VS2019`:

* `VmxAsm.S` / `VmxExitAsm.S` are GCC-syntax assembly;
* 24 sites use GNU inline asm, and **MSVC has no inline asm on x64**;
* 11 sites use GCC `__attribute__((...))`.

MSVC is still used, but **only to build BaseTools** (`GenFw`), which the link
step needs. That is what `edksetup.bat Rebuild` does.

## 2. Proven environment

| Component | Version / location |
|---|---|
| EDK2 | `edkenv/edk2` |
| Compiler | LLVM/clang `x86_64-pc-windows-msvc` + `lld-link` + `llvm-lib` |
| Assembler | nasm 3.02 (win64) in `tools/nasm-3.02` |
| make | GNU Make 3.82 (Sysprogs/VisualGDB) |
| BaseTools | built with MSVC 14.52 (VS 18 Enterprise) + SDK 10.0.26100 |
| Python | 3.12 |

No MSYS shell is needed or usable here (`sh.exe`/`perl.exe` die on the named
pipe restriction).

## 3. Build

```bat
tools\build_efi.ps1              :: both targets
tools\build_efi.ps1 -Target RELEASE
```

Under the hood (all env vars are set by the script):

```bat
call "<VS>\VC\Auxiliary\Build\vcvars64.bat"
cd <edk2> && edksetup.bat Rebuild          :: builds BaseTools incl. GenFw
set PYTHON_COMMAND=python
set BASE_TOOLS_PATH=%EDK_TOOLS_PATH%
set PATH=<nasm>;%WORKSPACE%\BaseTools\Bin\Win32;<llvm>\bin;<make>;%WORKSPACE%\BaseTools\BinWrappers\WindowsLike;%PATH%
set EDK_NO_MP=1
python -u BaseTools\Source\Python\build\build.py ^
   -p Sse42Hv\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b DEBUG -n 4
```

`PYTHON_COMMAND` and `BASE_TOOLS_PATH` are mandatory: the `Trim`/`GenFw`
wrappers in `BaseTools/BinWrappers/WindowsLike` expand `%PYTHON_COMMAND%` and
`%BASE_TOOLS_PATH%`, and `edksetup.bat` normally sets them.

## 4. Deploy

Copy `out/Sse42HvDxe_DEBUG.efi` to `EFI/CLOVER/drivers/UEFI/` on the ESP.
Use RELEASE once the first boots are clean. `PcdSse42HvLaunchAtEntry` is `FALSE`
in the DSC: the BSP stays in VMX root through the firmware boot and the launch
is deferred to the OS loader's `ExitBootServices`, which is what the CloverEFI
and DUET images use (`Sse42HvDxe.dsc`, `DxeMain.c`).

## 5. Defects the real build found (all fixed)

| Where | Defect |
|---|---|
| `Sipi.c` (`0xFE` handler) | `Addr` passed to `SipiStoreRmOrReg` uninitialized |
| `Sipi.c` (shift block) | `Addr` passed to `SipiShiftRm` uninitialized |
| `VmxAsm.S`, `VmxExitAsm.S` | `.section .note.GNU-stack` is ELF-only; rejected by the COFF assembler. Now `#if defined(__ELF__)` |
| `Sse42HvDxe.dsc` | `SerialPortLib` pointed at a project-local `QemuSerialPortLib`; replaced with `BaseSerialPortLib16550` (+ `PlatformHookLib`, `PciLib`, `PciCf8Lib`) |
| `Sse42HvDxe.dsc` | CLANGPDB lacked `-mno-sse -mno-mmx`; added (correctness: root-mode C must not touch guest SIMD) |
| `Sse42HvDxe.inf` | `VERSION_STRING` 0.25.4 → 0.25.10; added `SUPPORTED_ARCHITECTURES = X64` |
| 3 files | 17 `%llx`-style DEBUG specifiers → `%Lx` (EDK2 PrintLib has no `%ll`) |

## 6. Sandbox workarounds (`EDK_NO_MP=1`)

Three patches in `tests/` let EDK2's build driver run where Windows named pipes
and piped child stdio are forbidden. They are inert unless the variable is set:

| Patch | Fixes |
|---|---|
| `patch_edk_nomp.py` | `mp.Queue/Lock/Event` → in-process threading primitives |
| `patch_edk_sync.py` + worker patch | AutoGen runs inline, single consumer, exits on the sentinel |
| `LaunchCommand` patch | `make` writes to a temp file instead of a pipe |

On a normal machine, skip `EDK_NO_MP` and use `edksetup.bat` + `build` as usual.

## 7. PCD configuration (P5G41T-M LX / CloverEFI)

| PCD | Value | Why |
|---|---|---|
| `PcdSse42HvLaunchAtEntry` | `FALSE` | deferred launch at `ExitBootServices` (the shipped default) |
| `PcdSse42HvS3Enable` | `FALSE` | S3 path unproven (the S3/hardware profile builds set it TRUE) |
| `PcdSse42HvVerbose` | `FALSE` (DSC override; the DEC declares `TRUE`) | shipped value; diagnostic builds set it TRUE |
| `PcdSse42HvHaltOnUnhandledExit` | `FALSE` | decision D4 |

## 8. First-boot checklist

Look for `[Sse42Hv]` in the boot log: VMX support/lock → VMXON region → control
readbacks (exception bitmap `0x40`) → self-tests (emulator, CPUID, XSAVE, SIPI,
SIPI-Win11, ACM) → per-AP "launched into VMX non-root". Any self-test `FAIL` is
a hard stop.

## 9. Static audit (independent of the build)

`tests/build_audit.py` / `tests/dup_symbols2.py`: no duplicate external
definitions (256 functions), no missing INF sources, no PCD/INF/DEC mismatches.


