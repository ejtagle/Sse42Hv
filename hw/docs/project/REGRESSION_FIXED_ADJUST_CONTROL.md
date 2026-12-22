# Regression found and fixed: the adjust-control "fix" was itself the bug

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## The chain

1. After the second review I accepted its **P0-2**, which claimed
   `VmxAdjustControl`'s mask halves were swapped, and changed it to
   `Ctl |= ~Allowed0; Ctl &= Allowed1;`.
2. VMLAUNCH then failed every time: `BSP launch failed: Device Error`.
3. The driver's own fallback ("OS will boot on bare metal") made every later
   observation meaningless - the probe CPUID did not exit, the CR0.PG write did
   not exit, the mode switch "died silently".  All of it was bare metal.
4. `VMCS_RO_INSTR_ERROR` said **7 = invalid guest state**, and the dumped
   controls said why: `entry=0x2E04` - missing bit 9 (IA-32e mode guest), plus
   stray bits 10/11 (entry to SMM, deactivate dual-monitor) and 13.
5. Bochs' own validation settles the convention:

   ```c
   // cpu/vmx.cc - VMCS execution-control checks
   if (~vm->vmexit_ctrls1.get() & VMX_CHECKS_USE_MSR_VMX_VMEXIT_CTRLS_LO) {
     BX_ERROR(("VMFAIL: ... allowed 0-settings"));
   ```

   i.e. the **low half of the capability MSR is the must-be-1 mask**, which is
   also what KVM implements (`(ctl & allowed1) | allowed0`).  The SDM's
   "allowed-0" naming means "0 is *not* allowed here", not "may be 0".

## The fix

```c
Ctl = (Ctl & (Allowed1 | Allowed0)) | Allowed0;
```

which is what the code did before my change.  With it, VMLAUNCH succeeds again
and the guest takes exits (CPUID trace visible).

## Lesson

I accepted a review item without checking it against the hardware/emulator
behaviour.  The reviewer's other items were verified against the code and were
right; this one was not, and it cost a regression.  The procedure from here:
every control-bit claim gets checked against Bochs' VMCS validator (or the SDM's
own validation rules) *before* the code changes.

## Kept from the investigation

`DxeMain.c` now dumps, on a failed launch, the VMCS instruction error and the
entry/exit/proc controls - so the next failure names its field instead of
reporting "Device Error".

## Repo

```
eee7f74 revert: VmxAdjustControl formula - the review's P0-2 was a false positive
002a5f1 fix: cooperate with a guest leaving long mode; use MdePkg's AsmDisablePaging64
4b6a71f fix: control-MSR double offset, x2APIC MSR map, BSP pin, SIPI EFER, S3 SIPI vector, CR0.PG ownership
284a9a9 harness: 32-bit boot protocol loader
2ff6625 apic: per-CPU APIC_BASE shadow seeded from the live MSR
254330b harness: version the OVMF test loader; fix its two blind paths
2d1966c diag: log the CPUID leaf (verbose only)
7628d38 io: trap the FADT-reported PM1a_CNT port instead of hardcoded ranges
6201254 baseline: v4 snapshot (...)
```
