# Why the OS never starts: the AP hangs polling the UART line status

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## The evidence

With per-CPU exit tracing and a one-shot I/O log:

```
Sse42Hv] IO: cpu1 port=0x3FD size=1 IN rep=0 str=0 rip=0x3F094486     (repeated)
[Sse42Hv] VM-EXIT: cpu1 reason=30 (basic=30) RIP=0x3F094486           (26,001 times)
cpu0 exits: 0
```

* **cpu1** (the AP) executes `IN` from port **0x3FD** - the 16550 **Line Status
  Register** - in firmware code (RIP 0x3F094486, the OVMF image region), with no
  matching `OUT`.  It is a classic `in al,0x3FD; test al,0x20; jz` busy-wait for
  the transmitter-empty bit.
* Every poll takes a VM exit, we read the real register and advance RIP, and the
  guest loops straight back - so our I/O handling is behaving; the *guest* is
  waiting for a condition that never becomes true.
* **cpu0 never takes a single exit**, and the log never reaches
  `ExitBootServices: all APs launched into VMX non-root` or
  `launching BSP guest (VMLAUNCH)`.

## Conclusion

`StartupAllAPs` is waiting for the AP procedure to complete its handshake, but
the AP - now running in VMX non-root - is inside a firmware serial-poll loop and
never gets there.  The BSP therefore blocks inside the ExitBootServices callback
and the kernel is never started.

This is why the earlier (non-verbose) run ended at
`VM-entry failed; previous exit reason 10, this one 2`: that was a different
attempt where the BSP did launch and the kernel then triple-faulted.  In the
current arming-at-EBS configuration the failure happens earlier, in AP bring-up.

## Two ways forward

1. **Do not depend on the firmware's AP handshake.**  Launch the BSP first and
   bring the APs into non-root with our own INIT/SIPI trampoline (we already
   have the INIT-driven park machinery and the IPI senders), instead of calling
   `StartupAllAPs` from the ExitBootServices callback.  This removes both the
   hang and the fragility, and is what a production hypervisor would do anyway.
2. **Find out why the poll never satisfies.**  The AP expects
   LSR bit 5 (THRE) to read as set.  If Bochs returns a value without that bit
   (UART in divisor-latch mode, or the device not initialised for that port),
   the loop is infinite.  Worth logging the value our `IoRead8 (0x3FD)` returns
   for those reads - one run would settle it.

Note the irony: the poll is almost certainly the AP trying to *print a debug
message* down the serial line.  The hypervisor's own serial output works because
we write through `IoWrite8` from root mode, bypassing the firmware's status
polling.

## What is already proven

* the kernel image loads and starts (LifeboatLinux, 34.7 MB, at its preferred
  base), with VMX armed before it runs;
* APs are launched into VMX non-root and execute firmware code there;
* our I/O exit handling is correct for the polling pattern (it advances RIP and
  re-exits the way the hardware would);
* the earlier triple fault (after a CPUID exit) is a second, separate issue that
  will resurface once AP bring-up stops blocking the BSP.
