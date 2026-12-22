# Why x2APIC never turns on in this guest

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## The mechanism (from the kernel side)

`try_to_enable_x2apic()` is only reached through `enable_IR_x2apic()`, and it enables
x2APIC by writing `IA32_APIC_BASE`.  With **`CONFIG_IRQ_REMAP=n`** that path is a
no-op, so the kernel records the platform as x2APIC (type-9 MADT entries) but never
actually enables it.

The supplied kernel config has exactly the combination that produces this:

```
CONFIG_X86_X2APIC=y
# CONFIG_IRQ_REMAP is not set
```

and the Kconfig allows it because `X86_X2APIC` depends on
`IRQ_REMAP || HYPERVISOR_GUEST` - a guest-oriented kernel takes the second branch and
silently loses the runtime enable.

That also explains why `intremap=off` is "unknown" here: the parameter is compiled
only with IRQ remapping.

## What we fixed on our side regardless

`IA32_APIC_BASE` (MSR 0x1B) was marked **pass-through**.  A guest enabling x2APIC
would therefore write the real MSR: the host CPU would enter x2APIC while our
emulation stayed in xAPIC mode and never learned about it.  It is now trapped in both
directions, which is required for the x2APIC gate to be virtualised at all.

Measured after the change: the guest still never writes 0x1B, confirming the kernel
-side explanation above.

## What to do about it

1. **Rebuild the kernel with `CONFIG_IRQ_REMAP=y`.**  That is what the kernel wants
   for x2APIC, and the SO answer's checklist is exactly this (plus IOMMU enabled).
   It needs no hardware here: the emulated machine can expose the remapping unit, or
   the option can be enabled and the IOMMU left undetected - the point is to take the
   code path that calls `x2apic_enable()`.
2. Alternatively accept xAPIC for now.  Everything else works: two CPUs, IOAPIC
   routing, userspace.  Only the x2APIC-specific paths (and therefore the S3 re-arm
   design that assumes x2APIC) stay unexercised.

## Why this matters for S3

The S3 re-arm path is written against x2APIC MSRs, and Windows will expect x2APIC
once the MADT advertises type-9 only.  So S3 cannot be called verified until a guest
actually runs in x2APIC mode, and that needs a kernel built with `CONFIG_IRQ_REMAP=y`
(or an equivalent force path).
