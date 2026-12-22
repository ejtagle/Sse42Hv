# Milestone: the BSP launches into VMX non-root

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## What changed to get here

* `d4d9cbd` - reverted the `APIC_BASE | BIT10` hack: it made the MP wakeup's
  GetApicMode() see x2APIC while the guest was in xAPIC, so StartupAllAPs blocked
  forever.  With it gone the AP handshake completes and the BSP reaches
  VmxLaunchGuestForCpu(CpuIndex=0).
* `d4d9cbd` - enabled VERBOSE (PcdFixedDebugPrintErrorLevel 0x80400040): the
  VM-EXIT diagnostics are DEBUG_VERBOSE and had been suppressed the whole time.

## Verified correct (not the problem)

The diagnostic run shows the emulation is right:

  cpu0:  CPUID.1 -> ebx=0x0010800 (apicid=0)
  cpu1:  CPUID.1 -> ebx=0x1010800 (apicid=1)
  AP:    RDMSR APIC_BASE -> 0xFEE00800 (xAPIC, BSP flag clear)

So the firmware loop is NOT a wrong-APIC-ID / wrong-mode bug on our side.

## What is left: a firmware-side CPUID/RDMSR loop

Exit distribution after the BSP launches (~160 s):

  reason 10 (CPUID):        5829
  reason 31 (RDMSR):        1942
  reason  1 (ext interrupt): 972
  reason  7 (intr window):   969

CPUID at 0x3F29D0D5 (AP) / 0x3F223005 (BSP), RDMSR APIC_BASE at 0x3F2A46F4.  The
harness's 100 ms boot timer never fires, so BootKernelNow -> kernel never runs.

## Two leads

1. **Interrupt injection drops the valid bit.**  The trace shows
   `resume with entry-info=0x20 (vector 0x20)` on the interrupt-window (reason 7)
   and some external-interrupt paths, vs `0x80000020` elsewhere.  0x20 has bit 31
   clear, so the VM-entry interruption-information field is INVALID and the timer
   interrupt is silently dropped - which would starve the firmware timer handler
   that is supposed to dispatch the 100 ms boot timer.  The injection sites use
   `ExitIntrInfo & 0x80000FFF` (VmxExit.c:699/742), so the valid bit should be
   preserved; the loss needs tracing (exit-interruption-info raw value vs the
   queued value vs the entry write).

2. **Map the loop.**  CpuDxe.map has GetApicMode/GetInitialApicId/GetProcessorNumber/
   ApWakeupFunction; resolving 0x3F29D0D5 / 0x3F2A46F4 / 0x3F223005 to functions
   needs the CpuDxe load base.
