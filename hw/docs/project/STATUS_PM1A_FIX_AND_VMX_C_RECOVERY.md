# PM1a dynamic trap: implemented.  Vmx.c recovery: incomplete.  Read this before building.

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## Your finding is valid, and the fix is in

The hardcoded trap ranges were wrong: PM1a_CNT is firmware-supplied and on an ICH7
board PMBASE can put it at 0x504 (or anywhere else), so S3/S5 interception would
have been silently dead on the target.

What is now in the tree:

* `VmxTrapIoPort (UINT16 Port)` - sets the trap bit in every CPU's I/O bitmap.
  Safe at any time: the bitmaps are live memory already programmed into the VMCS.
* The bitmap setup no longer fills 0xFF or uses a hardcoded range.  It zeroes
  both bitmaps and traps **`Sse42HvAcpiGetSleepPort()`** (the FADT-learned
  PM1_CNT_BLK) and its second byte, plus the PCD default as a fallback.
* `PublishSleepState()` in AcpiSleep.c now calls `VmxTrapIoPort` as well, so a
  port learned by the *late* (ReadyToBoot) rescan still gets trapped.

## What went wrong on my side

While cleaning up leftovers from an earlier bulk edit I ran a line filter that
dropped **every standalone `{` or `}` line** in `Vmx.c` - the file ended up with
84 opening and 39 closing braces.  I recovered it by restoring the pristine
v0.25.10 snapshot (`src_v02510/Sse42HvDxe/Vmx.c`, balanced 98/98) and
re-applying this session's three Vmx.c changes:

1. `PROC_USE_IO_BITMAPS` instead of `PROC_UNCOND_IO_EXITING`;
2. `VmxSetGuestEfer` / `VmxEnableEferMsrLists` (+ the two call sites: the
   `GUEST_IA32_EFER` write in `VmxSetupVmcsGuest`, and the MSR-list arming block);
3. `VmxTrapIoPort` + the dynamic PM1a trap in the bitmap setup.

It builds (148,896 bytes) but the driver now **fails an entry self-test**: a
`#UD` fires right after `self-test MOVBE OK` and before `self-test CPUID OK`,
i.e. in or around `CpuidSelfTest()`.  That did not happen with the previous
build (151,232 bytes).  Since `CpuidSelfTest` lives in `DxeMain.c` (untouched),
the difference must be something the 151k `Vmx.c` had and the snapshot-based
reconstruction does not.

So: **the tree is not in a good state right now.**  The PM1a fix is correct, but
the recovery of `Vmx.c` is incomplete and the driver must not be shipped from
this state.

## The no-hypervisor baseline also did not run

To settle "is the boot failure ours or the rig's" I need to boot LifeboatLinux
with **no driver**.  Two loader bugs block it:

* with `hv_size == 0`, `LoadHypervisor` returns before scheduling the kernel, so
  nothing boots;
* with a legacy (non-container) payload the loader returns *without* loading the
  driver at all, so driver-only runs silently do nothing.

Both are small fixes in `SelfTest.c` (move the kernel scheduling above the early
return; load the payload in the legacy branch), and they are worth doing because
the baseline is the cheapest way to decide whether the post-CPUID triple fault is
ours.

## Recommended order from here

1. Fix the two loader paths (small), rebuild OVMF once.
2. Run the **no-hypervisor baseline** on LifeboatLinux.  If it triple-faults at
   the same place, the guest is fine and our emulation is not implicated in that
   fault; if it boots, we own the fault and the register-preservation test is
   next.
3. Repair `Vmx.c` properly: diff the reconstructed file against the behaviour of
   the 151k build by bisecting the three re-applied changes against the
   `CpuidSelfTest` failure (it reproduces in ~2 minutes with a driver-only run
   once the loader path works).
4. Re-run the full 2-CPU S3 + kernel regression before trusting anything else.
