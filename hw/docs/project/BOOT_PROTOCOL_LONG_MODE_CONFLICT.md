# Why the 32-bit boot protocol handoff dies: a long-mode conflict inside the guest

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## The measured sequence

```
[SELFTEST] bzImage: booting via the 32-bit boot protocol
[SELFTEST] ExitBootServices done
<blank line>
[SELFTEST] entry            <- the machine has already reset and is booting again
```

Markers inside the transition ('A' entered, 'B' lgdt, 'C' far return into 32-bit
compatibility mode, 'D' after clearing CR0.PG, ...) print exactly:

```
ABC
```

so the fault is the `mov %cr0` that clears CR0.PG, and it happens **before any VM
exit is logged** - our dispatcher never sees it, despite the VMCS CR0 guest/host
mask including CR0_PG.

## What that means

1. Our VM-entry MSR-load list reloads EFER at every VM entry (`VmxSetGuestEfer`
   keeps LME/LMA set for the firmware).  A guest therefore always re-enters in
   long mode.
2. Leaving long mode requires clearing CR0.PG, which is only legal when the
   guest's EFER.LMA is not in effect for that write - i.e. the VMM has to
   cooperate by clearing LME as part of handling the write.
3. The write is *supposed* to trap (CR0_PG is masked), and the handler now has
   the cooperation implemented: on a PG-clearing write it clears LME/LMA in the
   guest's EFER and updates the MSR-load list.
4. **But the write never traps** in this Bochs VMX model: no `VM-EXIT reason=28`
   appears, the handler never runs, the guest executes the write natively in an
   illegal state, and the machine resets with no message.

So the blocker is no longer our trampoline (which now uses MdePkg's proven
`AsmDisablePaging64`) or the audit-fixed code: it is that a VMX guest cannot
leave long mode unless the CR0 write is intercepted, and this emulator does not
intercept it.

## The consequence for the design

A bootloader that must drop to 32-bit protected mode cannot run *as a VMX guest*
whose VMM keeps its EFER in long mode.  That is not a bug in the driver's logic;
it is a structural conflict between "virtualise the machine from ExitBootServices
onwards" and "hand control to a kernel through the 32-bit boot protocol".

## Three ways forward, in order of preference

1. **Enter the kernel in long mode** (boot protocol `xloadflags` bit 1,
   `XLF_KERNEL_64`): no mode change at all, so no conflict.  The loader keeps
   long mode and paging on, identity-maps what the entry needs, and jumps.  This
   is the same shape as the EFI-stub path that already got the kernel running.
2. **Fix the EFI-stub path instead** (it already runs the kernel): the stub does
   its own mode handling and its own `ExitBootServices`, and our `pref_address`
   lesson (place the kernel where its page tables expect) applies through the
   stub's `boot_params` too.  The earlier failure there was a jump to
   `0xFFFFFFFF8124E5E0` right after CPU detection - a placement/mapping mismatch,
   not a mode switch.
3. **Tear VMX down before the handoff** (VMXOFF in the loader, kernel runs
   native).  Only a diagnostic: it proves the analysis but does not virtualise
   the OS.

## Repo state

```
4b6a71f fix: control-MSR double offset, adjust-control inverted mask, x2APIC MSR
        map, BSP pin, SIPI EFER, S3 SIPI vector, CR0.PG ownership
284a9a9 harness: 32-bit boot protocol loader (replaces the EFI stub path for bzImages)
2ff6625 apic: per-CPU APIC_BASE shadow seeded from the live MSR (BSP flag was always 0)
254330b harness: version the OVMF test loader; fix its two blind paths
2d1966c diag: log the CPUID leaf (verbose only)
7628d38 io: trap the FADT-reported PM1a_CNT port instead of hardcoded ranges
6201254 baseline: v4 snapshot (...)
```

Uncommitted in the tree (builds, 152,288 bytes): the PG-clear cooperation in
`HandleCrAccess` (clears LME/LMA, updates the MSR-load list) and the switch to
`AsmDisablePaging64`.  Both are correct and worth keeping for a VMM that *does*
trap CR0 - they are simply not exercised by this emulator.
