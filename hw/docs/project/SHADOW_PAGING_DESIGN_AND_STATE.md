# The paging wall, and the shadow-paging design that gets around it

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


> **Status (2026-12-06): implemented and unconditional, not experimental.**
> `SSE42HV_SHADOW_PAGING` is `1` (`Internal.h`), there is no
> `PcdSse42HvShadowPaging` (it was removed as a dead PCD in
> `docs/V48_AUDIT_FIXES.md` L-13), and the PG=0 illusion is engaged by the
> Windows 11 25H2 boot manager's 64->32-bit thunk
> (`hw/docs/project/WINPE_BLOCKER2_FIX.md`) as well as by the SIPI/VM86 AP
> launch.  The "State: does not work yet" section below is the historical WIP
> record at commit `d62c47e`; it is not the current state.

## The measured fact that reframes everything

A VMX guest without Unrestricted Guest **cannot run with paging off**:

* `IA32_VMX_CR0_FIXED0` contains PG, so a legal guest CR0 always has PG=1;
* Bochs enforces it in `VMenterLoadCheckGuestState`:
  `if (~guest.cr0 & VMX_MSR_CR0_FIXED0) -> "VMCS guest invalid CR0"`;
* the SDM says the same for a guest without the Unrestricted Guest control.

Penryn (Wolfdale) has no Unrestricted Guest.  Therefore:

1. The **32-bit boot protocol is impossible** under this hypervisor - it starts
   with paging off by definition (we saw `VM-entry failure: basic=33
   (InvalidGuestState)` the instant the loader's transition cleared PG).
2. The **64-bit entry is not enough either**: the decompressor disables paging to
   relocate itself.  We reached the entry (`kernel + 0x281`) and then hit the same
   wall.

This is not a bug in the driver.  It is the central design constraint for the
whole project on this hardware.

## The way around it: shadow paging

Keep the REAL hardware state legal and make the **guest** believe paging is off:

| guest action | real state | what the guest sees |
|---|---|---|
| `mov cr0` clearing PG | PG stays 1 | read shadow says PG=0 |
| CR3 while "paging off" | real CR3 = identity tables (`gVmxHostBlock.Pml4Phys`) | its CR3 value is remembered |
| it enables PG again | real CR3 = the remembered value | PG=1 |
| `mov cr4` clearing PAE | PAE stays 1 (identity tables are 4-level) | read shadow says PAE=0 |
| `wrmsr EFER` clearing LME | LME/LMA stay 1 in the MSR-load value | read shadow says LME=0 |

The identity map makes "unpaged" accesses translate 1:1, so the guest's code
behaves exactly as it would with paging off.

## Implemented (commit `d62c47e`, marked WIP)

* `VMX_CPU_CONTEXT`: `ShadowPaging`, `ShadowCr3`.
* `HandleCrAccess` CR0 path: enter/leave shadow paging, switch CR3 to the identity
  tables, remember the guest's CR3.
* CR4 path: host-owned mask is now `OSXSAVE | VMXE`; PAE is forced while shadowing.
* `VmxSetGuestEfer`: the value loaded into the CPU always keeps `LME|LMA`; the
  shadow keeps what the guest asked for.
* `AsmJumpKernel64` + `XLF_KERNEL_64` entry selection in the loader.

## State at commit `d62c47e`: did not work yet (historical)

The rig now resets before any kernel output, and the tail is the firmware's own
exception dump ("Can't find image information") - so the last batch regressed the
path *before* the kernel, and this needs its own debug cycle.  Everything before
this commit builds and behaves as documented in `BUG_BACKLOG_STATUS.md`.

## Next steps, in order

1. **Bisect the regression.** Revert the three handler changes one at a time
   (`HostOwned` mask, PAE forcing, EFER forcing) and find which one breaks the
   pre-kernel path.  The EFER forcing is the most likely: it changes what every
   VM entry loads, including entries the firmware itself runs.
2. Once the pre-kernel path is clean again, verify shadow paging on the three
   transitions: PG clear (CR0 exit 28), the CR3 the kernel programs, and PG set.
3. Then the AP path needs the same treatment: a SIPI-launched AP with PG=0 is
   illegal for exactly the same reason, so it must start on the identity tables
   too (the S3 resume path already does this).
4. Only then is SMP worth revisiting (INIT/SIPI virtualisation at the ICR trap).
