# hw/svm - AMD-V (SVM) backend scaffold

This directory is the AMD twin of the VMX container around the instruction
emulator.  The design, the mapping table, the reuse inventory, the effort
estimate and the Bochs plan are in [`docs/SVM_DESIGN.md`](../../docs/SVM_DESIGN.md);
this file is only the build/run recipe.

| file | purpose |
|---|---|
| `Svm.h` | packed VMCB control/save structures with every used offset `STATIC_ASSERT`ed; intercept bits; `EXITCODE` values; `SVM_HOST_INFO`, verdict enum, public API |
| `Svm.c` | `SvmProbeHost` / `SvmClassifyHost` / `SvmVerdictName` / `SvmCpuClassName`, `SvmEnable` / `SvmDisable`, the minimal VMRUN test, the per-CPU context/trampoline dispatcher (M2), the backend-supplied paging state, M3a, the CR intercept policy with its boot KAT (`SvmCr0Action`/`SvmCr3Action`/`SvmCr4Action`, `SvmRunCrPolicySelfTest`), M3b (the guest that pages, with its two controls) and the EVENTINJ test |
| `SvmDecode.c`, `SvmDecode.h` | instruction-length decoder for intercepts the emulator does not own (CR/DR, MSR, INVD/WBINVD, INVLPG, CPUID, I/O, HLT, IRET, ...), bounds-checked through the guest's paging; fail-closed on encodings it does not cover |
| `SvmDecodeTests.h` | generated table of 100 NASM-assembled encodings consumed by the decoder self-test (`tools/svm_decode_corpus.py`) |
| `SvmAsm_sysv.S`, `SvmAsm_ms.S` | `VMRUN`, `VMMCALL`, `VMLOAD`, `VMSAVE`, `STGI`, `CLGI` wrappers; exactly one ABI variant emits symbols, selected by `hw/vmx/VmxAsmAbi.h` (a root source, staged next to these files) |
| `SvmExitAsm.S` | the GPR/XMM trampoline around `vmrun` and the C dispatcher |
| `SvmBuildFlags.h` | the diagnostic build switches (`SSE42HV_SVM_SELFTEST` 0 in the shipped image); the AMD-V back-end is compiled in unconditionally and has no switch. |

## Why the files are not compiled in place

EDK II modules are flat: `Sse42HvDxe.inf` lists sources next to itself.  The
staging scripts flatten this directory into the module directory:

* `.github/scripts/build-profiles.ps1` (the five shipped profiles),
* `.github/scripts/prepare-ovmf.ps1` (the rig OVMF images).

A build that bypasses those scripts will not find `Svm.c`; that is deliberate.

## Build

One image, both back-ends (the shipped profile): every image carries the VT-x
path and this AMD-V path, and the CPU gate selects one at runtime from the
CPUID vendor string (`hw/platform/Sse42HvBackend.h`).

```powershell
.\.github\scripts\build-profiles.ps1 `
    -EdkRoot <edk2> -RepoRoot . -OutDir out\svm-prod -Profiles prod
```

AMD evidence build (same image plus the M1..M3c self-test cascade, which runs
from the gate before the install; never ship it):

```powershell
.\.github\scripts\build-profiles.ps1 `
    -EdkRoot <edk2> -RepoRoot . -OutDir out\svm-evidence -Profiles prod -SvmSelftest
```

Rig firmware with the driver embedded (needs the edk2 source submodules OpenSSL,
mbedtls, libspdm at the pins in `.gitmodules`, plus NASM 3.02 and an `iasl` on
`PATH`):

```powershell
.\.github\scripts\prepare-ovmf.ps1 `
    -EdkRoot <edk2> -RepoRoot . -OutDir out\svm-rig -Variant launcher
# and, for the AMD two-model arm, the same driver with the VV-cascade launcher:
.\.github\scripts\prepare-ovmf.ps1 `
    -EdkRoot <edk2> -RepoRoot . -OutDir out\svm-rig-amd -Variant launcher -LauncherVvCascade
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

Measured on both (COM2, driver serial):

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
writable `%TEMP%` (the make batch files live there).  Both requirements are host
build facts, not special to the SVM code.

## What this is not

It is **Bochs-only**.  The backend is installed (the CPU gate selects it on an
AuthenticAMD CPU with usable AMD-V and refuses on anything else), and the
install, AP park, `VV` cascade, deferred `VMRUN` and the S3 chain are proved in
Bochs - but **no K8/K10 board has run it and no OS has booted under it**.  It
is not a hardware-support claim, and the Intel release path is unaffected: the
gate never selects it on a GenuineIntel CPU and `SvmEnable()` refuses by name
if it is ever entered without the selection.

Phase 3 provides the pieces the emulator needs for guest memory: a
backend-supplied paging state, `EVENTINJ` and the instruction-length decoder.
Phase 4 gives the guest its own paging: `CR0`/`CR3`/`CR4` read and write
intercepts, the CR policy table with its boot KAT, the `CR0.PG` illusion
delivered literally (SVM runs an unpaged guest natively, so no identity map is
needed), M3b (the guest loads its own `CR3`, enables `CR0.PG` itself and reads a
memory operand through its own tables, with two controls that each remove half
of the mechanism), and the measured list of what an OS boot still needs.  See
`docs/SVM_DESIGN.md` §11 (phase 2), §12 (phase 3), §13 (phase 4) and §13.7
(the ordered parity plan).

Phase 5 provides the OS-facing maps and the launch: the MSRPM (two bits per MSR,
from a policy table whose rows are hw/guest/Msr.c's decisions), the 12 KiB IOPM (the UART
blocks intercepted and emulated, every other port native), the MSR and I/O
handlers with their guest test M3c, and the deferred launch - an
EfiReservedMemoryType copy of the image below 4 GiB with the PE/COFF
relocations applied, this backend's own identity page tables installed as the
host CR3 (the piece VT-x does not need), and a capture-and-launch of the
caller's context at ExitBootServices.  See docs/SVM_DESIGN.md section 14.

Phase 5b resolves the harness question that blocked the I/O half of M3c: Bochs
consults the SVM IOPM from inside `allow_io()`, i.e. after the legacy TSS/IOPL
permission path, whereas silicon consults it for every I/O instruction at every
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

## History notes

* The two-model SVM launch capture above was measured on 2026-12-08 (COM2,
  driver serial).

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 3a757f0 | build: move the guest/platform/gfx modules into hw/ (source-tree step 4/4) |
| 2026-12-12 | 2b1746e | build: move the VT-x backend into hw/vmx/ (source-tree step 1/4) |
| 2026-12-12 | 7dfb2b1 | docs: one-image truth review, and delete the flags that gated nothing - SSE42HV_SVM_BACKEND was pinned to 1 by the same #error and read only by a dead OR term |
| 2026-12-12 | 3f70745 | one image, both back-ends: runtime CPUID selection, refused per vendor |
| 2026-12-09 | c126c0b | feat(svm): phase 5b - the IOPM at every CPL, the I/O exit proved, and the next blocker |
| 2026-12-09 | 8f0a242 | docs(svm): phase 5 - the MSRPM/IOPM policy, M3c evidence, and the deferred-launch checkpoint |
| 2026-12-09 | 697926c | docs(svm): phase 4 - CR intercepts and the CR0.PG illusion |
| 2026-12-09 | 7eea7e9 | feat(svm): backend paging hook, M3a, EVENTINJ and the length decoder |
| 2026-12-08 | ca5e011 | feat(svm): AMD-V backend scaffold - VMCB, fail-closed gate, first VMRUN |
