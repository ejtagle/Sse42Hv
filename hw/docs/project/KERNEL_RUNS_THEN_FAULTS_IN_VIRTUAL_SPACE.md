# The kernel now runs - and dies the moment it enters its own virtual address space

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## The trace (TinyCore bzImage, hypervisor armed, BSP fixed)

```
VM-EXIT reason=10 RIP=0x224E729   CPUID leaf=0x0
VM-EXIT reason=10 RIP=0x224E772   CPUID leaf=0x1
VM-EXIT reason=10 RIP=0x224E7A7   CPUID leaf=0x1
VM-EXIT reason=10 RIP=0x224E7BC   CPUID leaf=0x80000000
VM-EXIT reason=10 RIP=0x224E7CA   CPUID leaf=0x80000001
VM-EXIT reason=10 RIP=0x224E7DF   CPUID leaf=0x1
VM-EXIT reason=2  RIP=0xFFFFFFFF8124E5E0
*** GUEST TRIPLE FAULT *** rip=0xFFFFFFFF8124E5E0 rsp=0x3203F48 cr3=0x33E2000
```

Read it as a story:

1. The decompressed kernel is executing at **physical** addresses around 0x224Exxx
   (36 MB), doing the standard CPU feature detection: leaves 0, 1, 0x80000000,
   0x80000001, 1.
2. It then jumps to **0xFFFFFFFF8124E5E0** - a virtual address in the kernel's
   own mapping window (link base 0xFFFFFFFF81000000 + 0x24E5E0).
3. It faults there immediately, and with no usable early IDT that is a triple
   fault.

Our emulation is not in that picture: every CPUID it asked for was answered and
resumed, and no `#UD on unhandled insn` was ever logged in the run.

## What it means

The kernel (or its decompressor) built page tables that map the kernel at
`0xFFFFFFFF81000000 + offset`, then jumped there - and the mapping does not
cover the code that is actually at that offset.  That is the classic symptom of
the kernel having been placed at a **physical address that does not match the
base its page tables assume**: the decompressor runs fine where it is, then the
handoff to the virtual mapping lands in nothing.

In other words: your hunch about decompression location is very likely right -
not "wrong RAM", but "not the address the kernel's own mapping expects".

## Why our loader is the suspect

We start the kernel through the **EFI stub** by `LoadImage` of the bzImage
(PE image) from a source buffer.  The stub is responsible for honouring the
setup header's `pref_address`, relocating itself, building `boot_params` and
handing over.  In this rig that placement ends up inconsistent with the virtual
mapping the decompressed kernel builds.

The baseline (no hypervisor) also triple-faults, and it does so *earlier*
(the guest `#UD`s natively on this Penryn because the kernel is built for
x86-64-v2 - see the earlier baseline note).

## Therefore: stop using the EFI stub

Load and enter the kernel ourselves through the **32-bit boot protocol**:

* place the decompressor at 0x100000 (where the protocol requires it),
* build a zero page (`boot_params`) with `cmd_line_ptr`, `initrd_addr_max`,
  `ramdisk_image`/`ramdisk_size`, `loadflags = LOADED_HIGH`,
* `ExitBootServices` ourselves,
* jump to the protected-mode entry with the boot protocol's register state.

That removes the stub, the VA conversion, and the placement question in one
step - and it is the only way to control the load address, which is exactly the
variable that appears to be wrong now.

## Repo state

```
2ff6625 apic: per-CPU APIC_BASE shadow seeded from the live MSR (BSP flag was always 0)
254330b harness: version the OVMF test loader; fix its two blind paths
2d1966c diag: log the CPUID leaf (verbose only)
7628d38 io: trap the FADT-reported PM1a_CNT port instead of hardcoded ranges
6201254 baseline: v4 snapshot (...)
```

Also changed this turn (OVMF, not in the repo): the injection buffer is now
`EfiReservedMemoryType`, so the kernel and initrd cannot be reclaimed and
overwritten the moment the guest takes over.
