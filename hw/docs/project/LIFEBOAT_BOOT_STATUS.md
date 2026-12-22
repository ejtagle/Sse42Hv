# LifeboatLinux boots under the hypervisor, then triple-faults after a CPUID exit

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## The chain now works end to end

```
[SELFTEST] container: hv=0x24560 kernel=0x2124400 initrd=0x0
[SELFTEST] kernel boot deferred to a timer callback
[Sse42Hv] TEST: invoking the ExitBootServices callback at ReadyToBoot
[Sse42Hv] ExitBootServices: all APs launched into VMX non-root
[Sse42Hv] ExitBootServices: launching BSP guest (VMLAUNCH)
[SELFTEST] kernel LoadImage -> 0x0
[SELFTEST] kernel StartImage (does not return if the kernel boots)
```

So: the 34.7 MB self-contained Linux EFI image is loaded at its preferred base
(0x3C925000, `0x217E000` bytes), and **VMX is armed before it starts** - the two
APs are in non-root and the BSP is launched as a guest.  This is the first time
a real OS image has executed under this hypervisor.

Deferring the boot out of the ReadyToBoot notification into a timer callback was
what made the difference: with `StartImage` called *inside* the notification the
firmware asserted in its status-code router during `SetVirtualAddressMap`
(`ASSERT_EFI_ERROR (Status = Not Found)`) with no hypervisor involved at all.

## Where it stops

```
[Sse42Hv] VM-entry failed; previous exit reason 10, this one 2
[Sse42Hv]   guest CR3    = 0x24A48000
[Sse42Hv]   guest RIP    = 0xFFFFFFFFA322D869
[Sse42Hv]   guest RFLAGS = 0x10006
[Sse42Hv]   CS sel       = 0x10   CS access = 0xA09B (64-bit code)
[Sse42Hv]   GDTR base    = 0x249A7000  limit 0x7F
[Sse42Hv]   IDTR base    = 0x24205000  limit 0x1FF
```

* previous exit reason **10 = CPUID**, next exit **2 = triple fault**;
* RIP is a canonical **kernel** address, CR3 is the kernel's own page table,
  GDTR/IDTR are the kernel's own - so the kernel had taken over and was
  executing its own code when the fault chain began;
* a triple fault means even the kernel's IDT could not service the fault, i.e.
  the fault happened very early in kernel setup or the IDT entry was not usable.

## Most likely cause: the CPUID emulation

The sequence "CPUID exit -> resume -> fault -> triple fault" points at our CPUID
handler returning something the kernel acts on.  A RIP of
`0xFFFFFFFFA322D869` looks like a corrupted function pointer (kernel virtual
address with a random-looking low half), which is what a jump through a pointer
computed from a wrong CPUID result would produce.

Concretely worth checking next:

1. **Which leaf** was being read when it died.  The verbose exit trace
   (`DEBUG_VERBOSE`) prints every exit; raising `PcdDebugPrintErrorLevel` to
   include VERBOSE and re-running would name the leaf.
2. **Unknown-leaf behaviour** in `Cpuid.c`: a leaf we do not handle should
   either pass the host value through or return a well-formed conservative
   value - never leave a register undefined.
3. Leaf 0x80000008 (address sizes) and leaf 7 subleaves are the usual suspects
   for a kernel computing maximum physical/virtual address masks.

## What this proves already

* the loader path (container -> driver -> kernel) works;
* VMX arming at ReadyToBoot works with a real OS image;
* AP bring-up happens before the OS starts;
* the kernel executes in VMX non-root and reaches its own 64-bit code with its
  own page tables and descriptor tables - the emulation is not immediately
  fatal, which is a strong signal that the core instruction set is right.
