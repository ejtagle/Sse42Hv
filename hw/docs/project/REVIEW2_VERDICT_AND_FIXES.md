# Second review: verified, fixed, and one false positive

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Driver 152,096 bytes, commit `4b6a71f`.  Rig check after the fixes: CPUID
self-test OK, procbased controls read back `0xF3F99E8C`, all APs launch, BSP
launches, then the known trampoline #GP (separate work).

## Fixed (verified in code first)

| item | what the code did | fix |
|---|---|---|
| A1 | `ApicSetBaseMsr` masked `0xF00`, so the guest could rewrite the BSP bit | only x2APIC enable (10) and global enable (11) are writable; BSP pinned from the seed |
| A2 | x2APIC ID/version mapped to 0x800/0x801 | 0x802/0x803 (MSR = 0x800 + xAPIC offset >> 4); 0x800/0x801 are reserved and now read-only/write-ignored.  Real: with CPUID advertising x2APIC, a guest reading 0x802 got "unknown -> 0", so every CPU reported APIC ID 0 and IPIs targeted self |
| P0-1 | `VmxReadCtlMsr` did `AsmReadMsr64 (Msr - 12)` although the caller had already selected the legacy MSR | plain `AsmReadMsr64 (Msr)`; the double offset read 0x475-0x478 -> #GP in VMX root on any CPU without true-capability MSRs (Wolfdale), hidden by Bochs |
| P0-2 | `VmxAdjustControl`: `Ctl \|= Allowed0; Ctl &= Allowed1 \| Allowed0;` | `Ctl \|= ~Allowed0; Ctl &= Allowed1;` - the old form computes `Ctl \| Allowed0`, force-enabling every optional control and never forcing must-be-1 bits |
| P0-3 | `HostOwned0 = CR0_PE \| CR0_PG \| CR0_CD \| CR0_NW` | only `CR0_CD \| CR0_NW` host-owned; PE and PG belong to the guest, otherwise a SIPI-launched AP's `mov cr0` that enables paging is dropped and it #GPs entering long mode |
| P1-1 | `VmxSetGuestEfer (..., S.Efer)` ran before `SetMem (&S, ...)` | the AP starts with EFER = 0; stack garbage no longer reaches the VM-entry MSR-load list |
| P1-2 | S3 park SIPI used `ParkSlotAddr >> 8` | `>> 12` - a SIPI vector addresses `vector << 12` |

## False positive

`VM_ENTRY_LOAD_IA32_EFER = BIT15` is correct.  VM-entry controls: 13 = load
IA32_PERF_GLOBAL_CTRL, **14 = load IA32_PAT, 15 = load IA32_EFER**.  VM-exit
controls: 18 = save PAT, 19 = load PAT, **20 = save EFER, 21 = load EFER**.
Vmx.h (15 / 20 / 21) matches that and the KVM bit names.

## Acknowledged, not fixed (with reasons)

* `ApicCurrentCpu()` clamps the out-of-range sentinel to 0.  The sentinel means
  "VMX is being torn down", where the shadow is dead state; clamping keeps every
  read in bounds and propagating it would add failure paths that cannot change
  behaviour today.
* APIC base mask keeps bits 12-31 rather than 35:12.  The APIC base is
  architecturally below 4 GB and stays at 0xFEE00000.
* `mX2ApicMode` is module-global with no consumer outside Apic.c; already
  documented as benign.
* INVLPG-as-no-op relies on the PGE flip: correct *because* host CR4.PGE differs
  from the guest's, which full-flushes the TLB at every transition.  Documented
  rather than changed - a real per-exit flush costs more than it protects.
* LMSW with a memory operand reads a GPR (qualification bit 10).  Rare here.
* S3 arms the dispatch hook even when the park build was skipped in the deferred
  VMXON configuration - masked by `PcdSse42HvS3Enable=FALSE`; the fix belongs
  with reworking the park build for deferred VMXON.
* SIB mod=00 base=101b: reviewer agrees our decoding is correct.

## Still the active boot blocker

The 32-bit boot protocol loader reaches `ExitBootServices` and then #GPs inside
the long-mode -> protected-mode trampoline (`BootProtocolAsm.S`).  Stage markers
('A'..'G' to COM1) are in place; the next run names the faulting instruction.
