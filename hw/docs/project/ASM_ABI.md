# VMX assembly: one file per calling convention, selected at compile time

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## Why it is needed

The VMX intrinsics take several register arguments, so they depend on the
*target's default* calling convention.  That default is not the same everywhere:

| toolchain | default ABI | integer args |
|---|---|---|
| MSVC, clang-cl, `clang -target *-pc-windows-*` | Microsoft x64 | rcx, rdx, r8, r9 |
| GCC, `clang -target *-linux-*` | System V AMD64 | rdi, rsi, rdx, rcx |

EDK2's `EFIAPI` is `ms_abi` on *both*, but these helpers are plain functions (no
protocol boundary), so they follow the compiler default.  The original single
`VmxAsm.S` was written for SysV; on this driver's CLANGPDB (Microsoft) build
every helper read the wrong register.  The failure was silent and confusing:
VMXON received a physical address of 0 and Bochs reported
`VMXON: not expected (0 != 43) VMCS revision id`.

## Layout

```
VmxAsm_ms.S     Microsoft x64 bodies   (guarded: _WIN32 || _MSC_VER ||
                                        __MINGW32__ || _M_X64 || _M_AMD64)
VmxAsm_sysv.S   System V bodies        (guarded: NOT the above)
VmxAsm.asm      NASM stub for MSVC builds - deliberately traps (int 3)
```

Both `.S` files are listed in `Sse42HvDxe.inf`.  Each carries a preprocessor
guard around its whole body, so **both compile and exactly one emits symbols**.
That matters because EDK2's `Trim --asm-file` preprocessing step does not follow
a cross-file `#include`, which rules out the "dispatcher file that includes the
right variant" approach.

Adding a third ABI later means: create `VmxAsm_<abi>.S` with a guard that is
true only for that toolchain, export the same 13 symbols, and add it to the INF.

## Verification

* Real EDK2 build (CLANGPDB, Microsoft path):
  `VmxAsm_ms.obj` = 1,110 bytes of code, `VmxAsm_sysv.obj` = 252 bytes (empty).
* Standalone cross-check with `clang -x assembler-with-cpp`:
  * `VmxAsm_sysv.S` with `-D_WIN32` -> 0 exported helpers;
  * `VmxAsm_ms.S` without `_WIN32` -> 0 exported helpers.
* Disassembly confirms the bodies really differ:
  * Microsoft build: `_AsmVmxon: pushq %rcx; vmxon (%rsp)`
  * SysV build:      `_AsmVmxon: pushq %rdi; vmxon (%rsp)`
* Guest self-test after the split: **12 passed, 0 failed**.

## The per-function register map

| function | Microsoft x64 | System V |
|---|---|---|
| `AsmVmxon(m64)` | rcx | rdi |
| `AsmVmptrld(m64)` | rcx | rdi |
| `AsmVmclear(m64)` | rcx | rdi |
| `AsmVmptrst(ptr)` | rcx | rdi |
| `AsmVmread(field, *value)` | rcx, rdx | rdi, rsi |
| `AsmVmwrite(field, value)` | rcx, rdx | rdi, rsi |
| `AsmSetRflags(flags)` | rcx | rdi |
| `AsmVmxLaunchTrampoline(cpu, rip, rsp, rflags)` | rcx, rdx, r8, r9 | rdi, rsi, rdx, rcx |

VMREAD/VMWRITE save RFLAGS into a scratch register that is *not* an argument
register (r8 on Microsoft, rdx on SysV) so the value register can be reused for
the instruction result.

## Audit of every assembly file in the driver

| file | calls into C? | callee convention | ABI variants needed? |
|---|---|---|---|
| `VmxAsm_ms.S` | `VmxLaunchGuestForCpu` | **plain** (compiler default) | yes - this is the MS variant |
| `VmxAsm_sysv.S` | `VmxLaunchGuestForCpu` | **plain** (compiler default) | yes - this is the SysV variant |
| `VmxExitAsm.S` | `VmxExitDispatch`, `VmxPrepareGuestEntryMode` | **EFIAPI** (= ms_abi everywhere) | no |
| `VmxAsm.asm` | none | - | no (deliberate MSVC trap stub) |

The rule that decides it:

* A C function declared **`EFIAPI`** is `ms_abi` on both MSVC and GCC/clang, so
  assembly may hardcode RCX/RDX/R8/R9 and one file works everywhere.  That is
  `VmxExitAsm.S`, which is why it never had the bug � it passes its argument in
  RCX, reserves the 32-byte home area, and preserves R11 (volatile in both
  ABIs) across its two calls.
* A C function with a **plain** declaration follows the compiler default, which
  differs between MSVC/clang-cl (Microsoft x64) and GCC/clang (SysV).  That is
  `VmxLaunchGuestForCpu`, called from the launch trampoline � hence the two
  variants.

### Fragility to watch

`VmxExitAsm.S` is correct only while its two callees stay `EFIAPI`.  Removing
that annotation from `VmxExitDispatch` or `VmxPrepareGuestEntryMode` silently
breaks SysV builds.  The dependency is now documented at the top of
`VmxExitAsm.S` and on the prototypes in `VmxExit.h`.

A cheap future-proofing step, if this ever bites: declare the trampoline's
callees `EFIAPI` *and* add a `#if` guard that fails the build when the compiler
default is SysV, e.g. `#if !defined(_WIN32) && !defined(EFIAPI_IS_MS_ABI)`.
