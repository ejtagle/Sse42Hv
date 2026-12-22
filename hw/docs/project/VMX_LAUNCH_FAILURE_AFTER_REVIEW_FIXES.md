# Correction, and the real reason the boot-protocol handoff dies

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## Correction to my previous conclusion

I said "Bochs does not trap the CR0.PG write".  **That was wrong.**  The Bochs
source has the exit:

```c
// cpu/vmexit.cc
bx_address BX_CPU_C::VMexit_CR0_Write(bxInstruction_c *i, bx_address val)
{
  if ((vm->vm_cr0_mask & vm->vm_cr0_read_shadow) != (vm->vm_cr0_mask & val)) {
    VMexit(VMX_VMEXIT_CR_ACCESS, i->src() << 8);
  }
  return (BX_CPU_THIS_PTR cr0.get32() & vm->vm_cr0_mask) | (val & ~vm->vm_cr0_mask);
}
```

A write that changes a masked bit exits, exactly as the SDM requires.  The
emulator is not the problem here.

## The real cause: VMLAUNCH is failing

A probe CPUID placed just before the mode switch returned **without any VM exit
logged**.  That meant "not a guest any more" - and the log says why:

```
ExitBootServices: launching BSP guest (VMLAUNCH)
ExitBootServices: BSP launch failed: Device Error - OS will boot on bare metal
```

VMLAUNCH fails.  The driver does exactly what it was designed to do in that case:
it gives up and leaves the OS to boot on **bare metal**.  Everything after that
point - the CPUID probe, the CR0.PG clear, the jump into the kernel - runs
natively, which is why nothing exits, why the mode switch looked "silent", and
why the machine resets with no message.

Measured: **deterministic**, 31 launches / 31 failures, and it repeats on every
subsequent boot of the same run.

## When it broke

The build from 22:56 (commit `4b6a71f`) launched successfully - the guest ran and
took thousands of exits.  The failure appears in the build that added the
long-mode cooperation (commit `002a5f1`), whose only *driver* change is inside
`HandleCrAccess`.

That is runtime-only code, so the mechanism is not obvious; the most likely
candidates among recent changes are:

1. **`VmxAdjustControl`'s corrected formula** - it changes the resulting
   procbased/exit/entry control values (`Ctl |= ~Allowed0; Ctl &= Allowed1`).
   The old, wrong formula force-enabled extra optional controls, and it is
   possible Bochs' model rejects (or requires) one of them differently.
2. `VmxReadCtlMsr` no longer subtracting 12 - should be a no-op here because
   Bochs advertises the true-capability MSRs, so the `UseTrue` path is taken.
3. Something about the relocated image size/shape (`152,096` -> `152,288` bytes)
   interacting with `VmxHostPrepare`.

## Next step, precise

Dump `VMCS_RO_INSTR_ERROR` on the failed launch.  A failed VMLAUNCH leaves the
offending field index there, so "Device Error" becomes "field 0x.... rejected" -
and the bisect above collapses to one candidate.  (The patch I attempted for
this did not apply because of a character-encoding mismatch in the anchor text;
it is a two-line change in `DxeMain.c`'s failure branch.)

`VmxRead (VMCS_RO_INSTR_ERROR, &InsnErr)` then log `InsnErr` - values are
documented in the SDM (7 = invalid guest state, 8 = MSR-loading failure, ...).

## What stands

* The 32-bit boot protocol loader itself is fine: parsed, placed with
  `pref_address` corrected, `boot_params` built, `ExitBootServices` done.
* The long-mode cooperation in `HandleCrAccess` and the switch to MdePkg's
  `AsmDisablePaging64` are correct and committed; they are simply not reached,
  because the guest is never launched.
* All seven review fixes are in and the driver's own self-tests pass; the
  regression is at VMLAUNCH, not in the emulation paths.
