# hw/svm - AMD-V (SVM) backend scaffold

This directory is the AMD twin of the VMX container around the instruction
emulator.  The design, the mapping table, the reuse inventory, the effort
estimate and the Bochs plan are in [`docs/SVM_DESIGN.md`](../../docs/SVM_DESIGN.md);
this file is only the build/run recipe.

| file | purpose |
|---|---|
| `Svm.h` | packed VMCB control/save structures with every used offset `STATIC_ASSERT`ed; intercept bits; `EXITCODE` values; `SVM_HOST_INFO`, verdict enum, public API |
| `Svm.c` | `SvmProbeHost` / `SvmClassifyHost` / `SvmVerdictName` / `SvmCpuClassName`, `SvmEnable` / `SvmDisable`, and the minimal VMRUN test (`SSE42HV_SVM_LAUNCH`) |
| `SvmAsm_sysv.S`, `SvmAsm_ms.S` | `VMRUN`, `VMMCALL`, `VMLOAD`, `VMSAVE`, `STGI`, `CLGI` wrappers; exactly one ABI variant emits symbols, selected by `VmxAsmAbi.h` (a root source, staged next to these files) |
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

## What this is not

It is not a working AMD-V backend.  `SSE42HV_SVM_BACKEND` is 0, the gate
refuses on a usable K8/K10 by name, and the minimal guest has no GPR/XMM swap,
no shadow paging, no dispatch, no instruction-length decoder and no per-CPU
VMCB/HSAVE.  See `docs/SVM_DESIGN.md` sections 6 and 9 for the exact boundary
and the next milestone.
