# CR4.VMXE ownership (fixed) and the injection bug it exposed

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## Fixed: `3c18877`

`CR4_FIXED0` requires VMXE=1 in any guest, but the CR4 handler preserved only
OSXSAVE, so a guest `mov cr4` that omitted VMXE really cleared it - the next VM
entry fails with "invalid guest state".  VMXE is now host-owned alongside
OSXSAVE; the read shadow still reports what the guest wrote.

## Exposed, not yet fixed: a stray vector 15

With VMXE masked, every guest CR4 write now exits (the guest's value never has
VMXE).  That made the firmware's own CR4 write in the driver self-test path hit a
latent defect in the entry-information handling:

```
!!! X64 Exception Type - 0F(Reserved)  CPU Apic ID - 00000000
RIP  - 000000003EFBDB48, CS  - 0000000000000038
RBX  - 00000000F0F0F0F0          <-- our own POPCNT self-test pattern
GDTR - 000000003F9EB000, IDTR - 000000003BF3BE58   <-- the FIRMWARE's tables
```

Vector 0x0F is not an architectural exception: something wrote a bad value into
`VMCS_CTRL_ENTRY_INTERRUPT_INFO` and the CPU delivered it.  The log shows it
happening immediately after a CPUID exit (`reason=10`), so the suspect is the
entry-information field left armed across a non-interrupt exit.

Ruled out already: the interrupt ring (`VmxQueueInterrupt`/`Peek`/`Pop`) is
correct - bounds-checked, empty-checked, no uninitialised reads.

## Next steps for that bug

1. Log `VMCS_CTRL_ENTRY_INTERRUPT_INFO` and `VMCS_RO_EXIT_INTERRUPT_INFO` at
   every resume while verbose; the bad value will show which handler wrote it.
2. Check the invariant explicitly: whenever we resume a *non*-interrupt exit, the
   entry-interrupt-information field must be 0 or an intentionally injected
   exception.  Our exit-info masking (`0x80000FFF`) is right for the *exit* side;
   the bug is on the *entry* side.
3. Audit the three writers: `HandleExternalInterrupt`, `InjectEmulatorFault`, and
   the #UD emulation path (a #UD that resumes must not leave a pending vector).

## Why this matters for Windows

Windows is the target and it keeps paging on from winload onwards, so the paging
wall that blocks the Linux test does **not** block it.  What *does* block it is
exactly this class of defect: a corrupted injection kills the machine with no
message, and with no Windows sources the only way to find it is to make the
injection path provably correct.  That makes these three steps higher priority
than any further boot-path work.

## Update: the invariant is in, the bug is not

Commit for the invariant: every injecting handler arms a per-exit flag and the
resume path writes 0 to `VMCS_CTRL_ENTRY_INTERRUPT_INFO` when nothing injected.

Measured after that change: the dump is unchanged - still `Exception Type -
0F(Reserved)` immediately after a CPUID exit, with the firmware's GDT/IDT and
RBX still holding our self-test pattern.  So the stray vector is not a stale
entry-information field.

Narrowed further:

* the interrupt ring's structure is correct (bounds, empty checks, no
  uninitialised reads);
* our exit-side masking (`0x80000FFF`) is correct;
* the dump appears right after `CPUID leaf=0x1 sub=0x1 rip=0x3F29E0D5` - a CPUID
  exit handled by the emulation path.

Next suspects, in order:

1. **What `HandleExternalInterrupt` stores in the ring.**  If the exit was not an
   external interrupt, the field read as interrupt-info is meaningless, and
   replaying it later delivers whatever vector it happens to contain - 0x0F
   included.
2. **The CPUID/#UD resume path.**  Verify that after emulating CPUID the guest's
   RIP lands past the instruction, that no interrupt is injected for that exit,
   and that the emulator's register write-back cannot corrupt the interrupt
   fields.
3. **Vector sanity check as a guard**: before writing an injection, reject
   vectors >= 32 that are not in the ring, and log loudly - a wrong vector should
   never reach VM entry.
