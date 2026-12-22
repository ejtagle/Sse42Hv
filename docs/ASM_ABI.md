# Hand-written assembly: choosing the x86-64 calling convention

**Outcome:** the x86-64 calling convention is chosen from the toolchain, never
from a file name, and every `.S` file states which ABI it assumes.

This page is the inventory and the rule for every `.S` file in the driver.  It
exists because of audit finding **L-7**: `hw/vmx/VmxAsm_ms.S`'s `AsmVmfunc` read
`%edi` (the System V first-argument register) while the rest of the file
documented and used `%ecx` (Microsoft x64).  That code compiled and linked
cleanly and would have executed `VMFUNC` with a garbage EPTP index.  The
register is now correct, and the *shape* that produced it - an ABI decision
carried by a file name and a hand-maintained macro list - is what §2 removes.

## 1. Inventory

| file | built by | ABI(s) implemented | how the ABI was chosen before this change | other ABI present? |
|---|---|---|---|---|
| `hw/vmx/VmxAsm_ms.S` | `Sse42HvDxe.inf` (main driver, X64) | Microsoft x64 for the VMX intrinsics, register helpers and the launch trampoline | body guarded by `_WIN32 \|\| _MSC_VER \|\| __MINGW32__ \|\| _M_X64 \|\| _M_AMD64`; the file name claimed the ABI too | yes - `hw/vmx/VmxAsm_sysv.S`, same symbol set |
| `hw/vmx/VmxAsm_sysv.S` | same | System V AMD64 for the same routines | the exact complement of the list above, duplicated in the twin | yes - `hw/vmx/VmxAsm_ms.S` |
| `hw/vmx/VmxExitAsm.S` | same | Microsoft x64 **only** - but it only calls EFIAPI functions, and EDK II defines `EFIAPI` as `__attribute__((ms_abi))` for GCC and clang, so the convention does not depend on the compiler default | no ABI guard needed; the header comment said so | not applicable (no default-ABI callee) |
| `harness/BootProtocolAsm.S` | `harness/SelfTest.inf` (out-of-tree test loader; `SelfTest` is **not** in the shipped DSC) | Microsoft x64, because `AsmJumpKernel64` is declared `EFIAPI` | none - it hardcoded `%ecx/%edx/%r8d` with no statement of *why* those registers are correct | not applicable |
| `hw/svm/SvmExitAsm.S` | `Sse42HvDxe.inf` (main driver, X64), staged from `hw/svm/` like `Svm.c`; assembled in every build (the AMD-V back-end is compiled in unconditionally) | Microsoft x64 **only** - the SVM exit trampoline calls `SvmExitDispatch()` (EFIAPI), so the same argument as `hw/vmx/VmxExitAsm.S` applies | new file (phase 2): it includes `hw/vmx/VmxAsmAbi.h` and `#error`s unless `SSE42HV_ASM_EFIAPI_IS_MS`, so an unknown toolchain fails at assembly time | not applicable (no default-ABI callee) |
| `hw/svm/SvmAsm_ms.S`, `hw/svm/SvmAsm_sysv.S` | same | the one-instruction SVM wrappers (`VMRUN`, `VMMCALL`, `VMLOAD`, `VMSAVE`, `STGI`, `CLGI`), the same MS/SysV twin pair as the VMX intrinsics | the same `SSE42HV_ASM_ABI` guard as their VMX twins | yes - each is the other's twin |
| `tools/bootprobe.asm`, `tools/lba_probe.asm` | not built by EDK II | 16/32-bit bare-metal probe payloads (NASM) | not a C ABI; out of scope | not applicable |

The exposure is therefore the two VMX twins, plus a documentation hazard in
the two EFIAPI-only files.  The two twins export the same 13 symbols; both
are listed in the INF and exactly one body may emit.

### Dangerous class: wrong ABI, clean build

These are the failures that **compile, link and pass review**, then fail in
the guest:

* `hw/vmx/VmxAsm_sysv.S` selected for a Windows/COFF target (or vice versa): the
  `Asm*` helpers read their arguments from the wrong registers.  `VMXON`
  receives a garbage physical address and fails; a `VMLAUNCH` trampoline
  passes the wrong `CpuIndex`.  Nothing in the build complains.
* `AsmVmfunc` reading the other ABI's arg-1 register (the L-7 case): the
  instruction executes with a garbage EPTP index.
* An EFIAPI callee of `hw/vmx/VmxExitAsm.S` losing its `EFIAPI` annotation: the
  callee becomes a default-convention (SysV on GCC/clang) function while the
  assembly still passes `RCX` and reserves the MS home area.  The first VM
  exit calls it with the wrong registers.  `hw/vmx/VmxExit.h`/`hw/platform/Internal.h` keep
  static assertions on those prototypes for exactly this reason.

The assembler can catch none of these.  What it *can* catch is an unknown
toolchain, so that is a hard `#error`.

## 2. The mechanism

`hw/vmx/VmxAsmAbi.h` is the single decision point, included by every `.S` above:

```c
#if defined(_MSC_VER)            /* MSVC and clang-cl */
#  define SSE42HV_ASM_ABI SSE42HV_ASM_ABI_MS
#elif defined(__GNUC__)          /* GCC, clang in GNU mode, MinGW */
#  if defined(_WIN32)            /* ... targeting Windows: MS x64 */
#    define SSE42HV_ASM_ABI SSE42HV_ASM_ABI_MS
#  else                          /* ... targeting ELF: System V */
#    define SSE42HV_ASM_ABI SSE42HV_ASM_ABI_SYSV
#  endif
#else
#  error "Unknown x86-64 toolchain: cannot choose MS x64 vs System V AMD64"
#endif
```

Ordering is deliberate.  `_MSC_VER` is tested first because clang-cl defines
MSVC-style macros *and* GNU-ish ones; its default x64 convention is Microsoft
x64, so it must not fall into the `__GNUC__` branch by accident.  A GNU
compiler targeting Windows (MinGW, `*-windows-gnu`) also uses Microsoft x64,
so `_WIN32` splits the GNU case.  Any other toolchain is a build failure, not
a default.

Each twin asserts its variant against that one enum:

```c
#if SSE42HV_ASM_ABI == SSE42HV_ASM_ABI_MS     /* hw/vmx/VmxAsm_ms.S */
#if SSE42HV_ASM_ABI == SSE42HV_ASM_ABI_SYSV   /* hw/vmx/VmxAsm_sysv.S */
```

A single enum cannot satisfy both guards (duplicate symbols) or neither
(silently empty object), which the old complementary `#if` lists could in
principle do.  The filename is now only a label; both files are always in the
INF and the preprocessor decides which body exists.

Every file also carries the two-ABI register table in its prologue, so a
future register change cannot be made without seeing which convention it
belongs to.

## 3. What CI checks

`tools/asm_abi_check.py` (run by `verify.yml`, no build) reports, per file,
the declared variant, the exported functions and the ABI argument registers
used, and fails when:

* a `.S` that participates in the UEFI build does not include `hw/vmx/VmxAsmAbi.h`;
* the MS twin lacks the `SSE42HV_ASM_ABI_MS` guard (or the SysV twin the
  `SSE42HV_ASM_ABI_SYSV` guard);
* `hw/vmx/VmxAsm_ms.S` uses a SysV argument register (`%rdi/%rsi/%edi/%esi`) in
  code, or `hw/vmx/VmxAsm_sysv.S` uses `%r8/%r9`, the MS arg-3/arg-4 registers;
* an exported function whose first argument is known reads the wrong ABI's
  arg-1 register (`AsmVmfunc` is the case that found L-7: `%ecx` in the MS
  twin, `%edi` in the SysV twin);
* a `.S` file contains an absolute symbol operand (`$ASM_PFX(name)`), which the
  ELF/PIE link rejects or relocates as a text relocation - use a RIP-relative
  `leaq ASM_PFX(name)(%rip)` instead;
* a C function called from a `.S` file does not have the ABI the assembly
  assumes: every `call ASM_PFX(Name)` in `hw/vmx/VmxExitAsm.S` or
  `hw/svm/SvmExitAsm.S` must resolve to an EFIAPI declaration/definition,
  while `VmxLaunchGuestForCpu` (called from the ABI twins) must deliberately
  not be EFIAPI.  The SVM trampoline was added to this table in phase 2, which
  is also what catches `SvmExitDispatch` losing its `EFIAPI`.

It is a heuristic, not a proof: scratch-register use is legal and ignored,
and a wrong register in a function outside the table would not be caught.
The register tables in the `.S` files are the primary defence; the script is
the cheap tripwire.

## 4. Verified builds

* **Windows / CLANGPDB** (the shipping toolchain): the preprocessed body of
  both twins is byte-identical to the pre-change files; only the guard macro
  changed.  The five profiles still compile warning-free (see `docs/CI.md`).
* **Linux / GCC (GCCNOLTO)**: the SysV twin is selected, `EFIAPI` is
  `ms_abi` as asserted by the toolchain definition.  The GCC OVMF build
  compiled and linked the driver (`Sse42HvDxe.efi`) in CI, which is the GCC
  compile proof; the boot firmware is CLANGPDB for an unrelated OVMF
  PEI/SEC issue (see `docs/CI.md`), and its `#UD` in the guest self-test is
  not an ABI-selection failure - the selected image is the MS twin.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 3a757f0 | build: move the guest/platform/gfx modules into hw/ (source-tree step 4/4) |
| 2026-12-12 | 2b1746e | build: move the VT-x backend into hw/vmx/ (source-tree step 1/4) |
| 2026-12-09 | 03df8e9 | feat(svm): per-CPU VMCB/HSAVE, exit trampoline, and M2 |
| 2026-12-06 | 8f7e92d | docs(ci): record the first real Linux rig run |
| 2026-12-06 | a1c6023 | asm: choose the x86-64 calling convention from the toolchain |
