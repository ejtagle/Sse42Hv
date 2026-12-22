# Why the guest does not enter x2APIC mode (open)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## What is true

* the MADT the kernel parses is ours and has **only type-9 entries**:
  `MADT verify: 2 local x2APIC entries, 0 local APIC entries`;
* the kernel is built with `CONFIG_X86_X2APIC=y`;
* our CPUID emulation advertises bit 21 of leaf 1 ECX (`ecx=0x80B8E39D`), and the
  bits we deliberately hide are VMX/MOVBE/AESNI/PCLMULQDQ/RDRAND/XSAVE/OSXSAVE only;
* despite all three, the guest never writes IA32_APIC_BASE with the x2APIC enable
  bit - our emulation logs that transition and the line never appears.

So the decision is being taken inside Linux, not blocked by us.

## What was tried

`intremap=off` on the command line:

```
Unknown kernel command line parameters "intremap=off", will be passed to user space.
```

so this kernel has no IRQ-remapping support and the parameter does not exist for it.
(Useful side discovery: the image merges its own command line -
`ipv6.disable=1 mitigations=off noresume` - with ours.)

## Where to look next

`enable_IR_x2apic()` in `arch/x86/kernel/apic/apic.c` is the gate.  In 6.10 it only
proceeds when either interrupt remapping can be prepared *or* it is forced; with no
IRQ-remapping code built in, "prepared" fails and x2APIC is skipped.  Two ways
forward, both cheap to test once we have the source or a build:

1. build the kernel with `CONFIG_IRQ_REMAP=y` (and the Intel/AMD IOMMU or the
   `irq_remapping` stub), so the prepare step succeeds;
2. or find the force path that 6.10 accepts without remapping - historically
   `intremap=off` (unavailable here) or `x2apic_phys`; confirm against the actual
   source rather than memory.

## Why it matters

x2APIC is a prerequisite for S3 keep-alive on this design: the S3 re-arm path uses
x2APIC MSRs, and Windows will expect x2APIC once the MADT advertises type-9 only.
So the S3 work should not be called done until the guest actually runs in x2APIC
mode, and this is the item that blocks that verification.
