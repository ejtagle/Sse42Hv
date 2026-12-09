# hw/svm - AMD-V (SVM) backend scaffold

This directory is the AMD twin of the VMX container around the instruction
emulator.  The design, the mapping table, the reuse inventory, the effort
estimate and the Bochs plan are in [`docs/SVM_DESIGN.md`](../../docs/SVM_DESIGN.md);
this file is only the build/run recipe.

| file | purpose |
|---|---|
| `Svm.h` | packed VMCB control/save structures with every used offset `STATIC_ASSERT`ed; intercept bits; `EXITCODE` values; `SVM_HOST_INFO`, verdict enum, public API |
| `Svm.c` | `SvmProbeHost` / `SvmClassifyHost` / `SvmVerdictName` / `SvmCpuClassName`, `SvmEnable` / `SvmDisable`, the minimal VMRUN test (`SSE42HV_SVM_LAUNCH`), the per-CPU context/trampoline dispatcher (M2), the backend-supplied paging state, M3a, the CR intercept policy with its boot KAT (`SvmCr0Action`/`SvmCr3Action`/`SvmCr4Action`, `SvmRunCrPolicySelfTest`), M3b (the guest that pages, with its two controls) and the EVENTINJ test |
| `SvmDecode.c`, `SvmDecode.h` | instruction-length decoder for intercepts the emulator does not own (CR/DR, MSR, INVD/WBINVD, INVLPG, CPUID, I/O, HLT, IRET, ...), bounds-checked through the guest's paging; fail-closed on encodings it does not cover |
| `SvmDecodeTests.h` | generated table of 100 NASM-assembled encodings consumed by the decoder self-test (`tools/svm_decode_corpus.py`) |
| `SvmAsm_sysv.S`, `SvmAsm_ms.S` | `VMRUN`, `VMMCALL`, `VMLOAD`, `VMSAVE`, `STGI`, `CLGI` wrappers; exactly one ABI variant emits symbols, selected by `VmxAsmAbi.h` (a root source, staged next to these files) |
| `SvmExitAsm.S` | the GPR/XMM trampoline around `vmrun` and the C dispatcher |
| `SvmBuildFlags.h` | committed build policy: `SSE42HV_SVM_LAUNCH 0`, `SSE42HV_SVM_BACKEND 0` |

## Why the files are not compiled in place

EDK II modules are flat: `Sse42HvDxe.inf` lists sources next to itself.  The
staging scripts flatten this directory into the module directory:

* `.github/scripts/build-profiles.ps1` (the five shipped profiles),
* `.github/scripts/prepare-ovmf.ps1` (the rig OVMF images).

A build that bypasses those scripts will not find `Svm.c`; that is deliberate,
because the scripts are what make the shipped profiles carry
`SSE42HV_SVM_LAUNCH=0`.

## Build

Shipped profile (no SVM instruction is assembled or linked):

```powershell
.\.github\scripts\build-profiles.ps1 `
    -EdkRoot <edk2> -RepoRoot . -OutDir out\svm-prod -Profiles prod
```

Bring-up profile (assembles the wrappers and runs the VMRUN test from the AMD
gate; never ship it):

```powershell
.\.github\scripts\build-profiles.ps1 `
    -EdkRoot <edk2> -RepoRoot . -OutDir out\svm-launch -Profiles prod -SvmLaunch
```

Rig firmware with the bring-up driver embedded (needs the edk2 source
submodules OpenSSL, mbedtls, libspdm at the pins in `.gitmodules`, plus NASM
3.02 and an `iasl` on `PATH`):

```powershell
.\.github\scripts\prepare-ovmf.ps1 `
    -EdkRoot <edk2> -RepoRoot . -OutDir out\svm-rig -Variant launcher -SvmLaunch
```

## Run under an SVM-enabled Bochs

The pinned harness binary is built with `BX_SUPPORT_SVM 0`, so it cannot run
this test.  Build a scratch Bochs from the patched tree with the switch set:

```powershell
robocopy <patched-bochs-tree> tmp\svm-bochs /MIR
# set  #define BX_SUPPORT_SVM 1  in tmp/svm-bochs/config.h
msbuild tmp\svm-bochs\vs2019\bochs.vcxproj /p:Configuration=Release /p:Platform=x64 /p:PlatformToolset=v143
```

Then boot the 4 MiB rig OVMF at `0xffc00000` with an AMD model from
`cpu/cpudb/amd/`.  The two useful models are:

| model | CPU | SVM features advertised |
|---|---|---|
| `turion64_tyler` | K8 rev G, family 0xF model 0x68 | SVM, NASID 64, **no NPT**, no NRIP/decode assist |
| `phenom_8650_toliman` | K10, family 0x10 model 0x2 | SVM, NPT, SVMLock |

Measured 2026-12-08 on both (COM2, driver serial):

```
[Sse42Hv] SVM launch test: PASS - VMRUN #1 EXITCODE=0x72 at RIP=0x3EDF4005 (CPUID, guest RAX=0x80000001); VMRUN #2 EXITCODE=0x78 at RIP=0x3EDF4007 (HLT); 2 exits total
[Sse42Hv] REFUSAL: stage=SVM launch test ... status=Unsupported v0=0x72 v1=0x78 v2=0x80000001 v3=0x2: AMD-V works ... but this build has no installable AMD-V backend
```

The full K8 log is committed as `docs/logs/svm-k8-launch-com2.txt` (the raw run also leaves it in `out/svm-k8-launch-evidence.txt`).

Phase 3 rerun (the log in `docs/logs/svm-k8-m3a-com2.txt`):

```powershell
# 1. the driver, with the bring-up code, into out/svm-p3
.\.github\scripts\build-profiles.ps1 -EdkRoot <edk2> -RepoRoot . `
    -OutDir out\svm-p3 -Profiles prod -SvmLaunch
# 2. an OVMF rig with that driver embedded, into out/svm-p3-rig
.\.github\scripts\prepare-ovmf.ps1 -EdkRoot <edk2> -RepoRoot . `
    -OutDir out\svm-p3-rig -Variant launcher -SvmLaunch
# 3. boot it: cpu: count=2, model=turion64_tyler, COM2 to a file
```

The harness needs GNU make 3.81 (not 3.80/3.76: their `cmd.exe` quoting mangles
`-DEFIAPI=__attribute__((ms_abi))`), NASM 3.02 and an `iasl` on `PATH`, and a
writable `%TEMP%` (the make batch files live there).  Both facts cost a build
cycle here; they are not special to the SVM code.

## What this is not

It is not a working AMD-V backend.  `SSE42HV_SVM_BACKEND` is 0, the gate
refuses on a usable K8/K10 by name, and the backend still has no
`VMLOAD`/`VMSAVE`, no MSR/I/O intercepts, and no guest-launch path after
`ExitBootServices`, so it has no M3 (booting an OS under the VMM).  Phase 3
added the pieces the emulator needed for guest memory: a backend-supplied
paging state, `EVENTINJ` and the instruction-length decoder.  Phase 4 gave the
guest its own paging: `CR0`/`CR3`/`CR4` read and write intercepts, the CR
policy table with its boot KAT, the `CR0.PG` illusion delivered literally (SVM
runs an unpaged guest natively, so no identity map is needed), M3b (the guest
loads its own `CR3`, enables `CR0.PG` itself and reads a memory operand through
its own tables, with two controls that each remove half of the mechanism), and
the measured list of what an OS boot still needs.  See `docs/SVM_DESIGN.md`
§11 (phase 2), §12 (phase 3), §13 (phase 4) and §13.7 (the ordered parity
plan).

Phase 5 added the OS-facing maps and the launch: the MSRPM (two bits per MSR,
from a policy table whose rows are Msr.c's decisions), the 12 KiB IOPM (the UART
blocks intercepted and emulated, every other port native), the MSR and I/O
handlers with their guest test M3c, and the deferred launch - an
EfiReservedMemoryType copy of the image below 4 GiB with the PE/COFF
relocations applied, this backend's own identity page tables installed as the
host CR3 (the piece VT-x does not need), and a capture-and-launch of the
caller's context at ExitBootServices.  See docs/SVM_DESIGN.md section 14.

Phase 5b closed the harness question that blocked the I/O half of M3c: Bochs
consulted the SVM IOPM from inside `allow_io()`, i.e. after the legacy TSS/IOPL
permission path, where silicon consults it for every I/O instruction at every
CPL and before the protection checks.  Harness patch `0016-svm-iopm-all-cpl`
moves the check to the instruction path behind `BX_SUPPORT_SVM`, opt-in with
`BX_SVM_IOPM_ALL_CPL=1`, so no existing arm changes behaviour by default.  The
boot below therefore sets it:

```powershell
# the patched Bochs, with the architectural IOPM timing
$env:BX_SVM_IOPM_ALL_CPL = "1"
& <patched-bochs>\obj-release\bochs.exe -q -unlock -f <run>\bochsrc.txt
```

With it, M3c's CPL-0 guest takes `EXITCODE 0x7B`, the deferred launch arms, the
host identity map is proved under a guest that installs its own CR3, and the CI
launcher reaches ExitBootServices as the payload.  Section 15 has the evidence
and the one open harness question (the first I/O instruction of a guest run is
not attributed); section 15.7 is the updated parity list.
