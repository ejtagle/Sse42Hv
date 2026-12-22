# Interrupt-window handling fixed the InvalidGuestState crash; 2-CPU S3 completes

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## Root cause of the intermittent VM-entry failure

The instrumentation paid off on the first try:

```
[Sse42Hv] VM-entry failed; previous exit reason 1, this one 33
```

Exit reason **1 is an external interrupt**.  `HandleExternalInterrupt()` was
re-injecting every interrupt unconditionally via the VM-entry interruption-info
field.  That is only legal when the guest can accept it: if the guest is blocked
by STI or a `MOV SS` shadow, or has `RFLAGS.IF = 0`, VM entry **fails** with
InvalidGuestState (error 0xC).  The hypervisor had acked the interrupt on exit,
so it also *owned* it - simply dropping it would lose the interrupt.

This is exactly gap **R3** from the production audit ("no interrupt-window
handling"), now confirmed as a real crash rather than a theoretical finding, and
it explains why the failure was intermittent: it needed an interrupt to land
during one of those short windows.

## The fix

`HandleExternalInterrupt()` now checks, before injecting:

* `VMCS_GUEST_INTERRUPTIBILITY` - STI / MOV SS / SMI blocking bits must be clear;
* `RFLAGS.IF` - the guest must not have masked interrupts.

If the guest cannot take it, the interrupt is parked per CPU
(`mPendingIntrInfo` / `mPendingIntrValid`) and **interrupt-window exiting**
(`PROC_INTR_WINDOW_EXITING`, proc-based control bit 2) is enabled.  The new
`HandleInterruptWindow()` (exit reason 7) delivers the parked interrupt as soon
as the guest becomes interruptible and clears the window control.

## Result on 2 CPUs: the full S3 cycle completes

```
[Sse42Hv] S3 test: writing 0x2400 to PM1a_CNT (0xB004) - suspending now
[Sse42Hv] S3 ENTRY: parking 1 AP(s) before BSP teardown
[Sse42Hv] S3 entry: AP 1 (APIC 1) did not park
[Sse42Hv] S3 entry: 0/1 AP(s) parked
[Sse42Hv] S3 entry: BSP VMX off, issuing real sleep OUT 0x2400 -> port 0xB004
[Sse42Hv] S3 RESUME: boot-script dispatch - re-arming the hypervisor
[Sse42Hv] S3 resume: AP 1 (APIC 1) did not park
[Sse42Hv] S3 resume: 0/1 AP(s) parked under the hypervisor
[Sse42Hv] S3 resume: BSP re-launched into VMX non-root - wake vector will run as a guest
S3BootScriptDone - Success
Call SwitchStack() to return to S3 Resume in PEI Phase
```

No VM-entry failures anywhere in the run.  Suspend, wake, firmware S3 resume,
hypervisor re-arm and boot-script replay all work with two CPUs.

## Remaining defect: the AP does not park

`0/1 AP(s) parked` - the AP never acknowledges the park request, so at S3 entry
it is still running in VMX non-root while the BSP tears down, and at resume it
is not put into the parked state.

That is not fatal in the emulator (the S3 reset resets every CPU), but it is
wrong on real hardware, where the AP must be stopped before the power
transition.  Next step: instrument the park sequence - whether `LapicSendIpi`
succeeds, whether the AP takes an INIT/SIPI exit, whether `HandleInit`/`HandleSipi`
diverts it to the park stub, and whether the stub's own VMXON/VMLAUNCH succeeds.

## Status vs the audit

| gap | before | now |
|---|---|---|
| B1 SMP / AP bring-up | unverified | 2 CPUs launched into non-root |
| B2 S3 cycle | never run | **completes on 1 and 2 CPUs** |
| B3 MADT rewrite | unverified | verified (1 and 2 CPUs) |
| B4 x2APIC VM-exit | unverified | guest RDMSR/WRMSR 0x808 test passes |
| R3 interrupt window | missing | **implemented; it was the crash** |
| R1 HLT spin | open | open |
| R2 triple fault / #MC | open | open |
| B5 production VMXON path | untested | untested |
| B6/B7 real hardware, Clover | untested | untested |
| AP park during S3 | - | **new open item** |
