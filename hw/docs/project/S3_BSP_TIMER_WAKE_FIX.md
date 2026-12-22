# S3 2-CPU resume: the BSP's timer wakeups were lost behind HLT/MWAIT (fixed)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Status: **fixed and verified**.  Commit `38f61bb` (`VmxExit.c`, +206/-1).  The
Clover 2-CPU S3 resume now completes: `S3INIT: WAKE-OK`, `CPU1 is up`,
`S3INIT: ALIVE after resume`, KAT 67/67.  The 1-CPU S3 `WAKE-OK` is preserved
(and now also reaches `ALIVE after resume`), and both production rigs are
green.  This is the last S3 defect from the previous round's measured verdict
("the AP is innocent; the BSP takes no further timer exits after the wake").

Artifacts (all PCDs at their committed defaults unless noted):

| file | size | sha256 |
|---|---|---|
| `out\Sse42HvDxe_RELEASE.efi` (production, `LinuxDropIoApic=FALSE`) | 265,664 B | `B68D4C17A81AC36CF6FDF3B3DB9FB7A55E63CEA6C8AD40F40CB934DB0871439A` |
| `Build\Sse42HvW\...\Sse42HvDxe.efi` (Linux rig build, `LinuxDropIoApic=TRUE`) | 265,664 B | `2EDB3E827D5E4E5BBC71FFC7C95A8B0A95C84744A22F53069429B783A2F1093B` |
| `bochstest\lb_s3fix3.bin` (rig build + S3 test initrd) | 34,965,933 B | `DC14FA0F161F56684CC2D3736C2A69282D6372369145C66ACC72225057B6C551` |
| `bochstest\lb_pfix3.bin` (rig build, no initrd) | 34,963,920 B | `B25C5E154EAEB78977ED395C2122A41530C71872C031AE5B843AA57F29AAE0D9` |

Kernel/initrd tail are the usual `328E60C8...` / `3F1EB02B...`.  The previous
round's artifacts (`523B9F79...` production, `A0EE9FDB...` rig build) were
reproduced from the clean tree before the fix, so the rigs' starting state is
confirmed.

## Why the BSP stopped receiving timer interrupts after the wake

The BSP does not lose the LAPIC timer: it loses **one ACKed interrupt that was
never delivered, which then masks every later timer interrupt at the LAPIC**.

1. An external interrupt in VMX non-root causes a VM exit, and the CPU has
   **already ACKed the vector from the real LAPIC** (the LAPIC moves it from
   IRR to ISR) before the driver sees it.  If the guest cannot take it at that
   instant (`RFLAGS.IF=0`, or an STI/MOV-SS shadow) the driver queues the
   vector and arms interrupt-window exiting.
2. The window exit normally delivers it as soon as the guest becomes
   interruptible.  **A halted CPU never evaluates the window exit**: Bochs
   `handleWaitForEvent()` (cpu/event.cc) re-evaluates external interrupts,
   NMIs, INIT/SMI, the preemption timer, etc. from HLT/MWAIT - but not
   `BX_EVENT_VMX_INTERRUPT_WINDOW_EXITING`.  So if the guest executes HLT or
   MWAIT before the window opens, the ACKed vector is never delivered.
3. Its EOI therefore never runs and the LAPIC's **ISR bit for 0xEC stays set**.
   `PPR = max(TPR, highest ISR)` is then `0xE0`, and the LAPIC refuses every
   later timer interrupt (priority class 0xE): no IRR -> ISR transition, hence
   **no VM exit at all**.  That is the "BSP takes no further timer exits"
   signature from the previous round.
4. After the S3 wake the BSP is in exactly the path that exposes it:
   `cpuhp_bp_sync_alive()` -> `cpuhp_wait_for_sync_state()` busy-polls for
   1 ms, then `usleep_range_state(1..2 ms)` -> schedule -> idle -> MWAIT/HLT.
   Any timer interrupt that lands in the IF=0 window of that path arms the
   trap; the BSP then sleeps forever and the AP spins in
   `cpuhp_ap_sync_alive()` waiting to be released.

Measured evidence (Bochs per-LAPIC debug logging, `debug: apic0=report`; the
log survives in `bochstest\bochs_p_clover_apicdbg.log` analysis and the excerpt
below is from the same defect on the pre-suspend idle path):

```
... acknowledge_int() returning vector 0xec          <- ACK, ISR 0xEC set
... LAPIC write 0x001fd774 to register 0x0380        <- next event programmed
... (no "Wrote 0x0 to EOI" ever)
... lapic(0): not delivering int 0xEC because processor priority is 0xE0
```

The last line is the LAPIC refusing the next timer tick; after it the guest
produces no VM exits (the host exit counter stops).  The driver histogram of
the **fixed** build shows `36=2` MWAIT exits in the 2-CPU S3 run (and `36=2/3`
in the OVMF/Clover production boots) that the fix-disabled control never has.

A/B proof on the rig (otherwise identical builds, only the arming compiled
out):

| build | Clover 2-CPU S3 |
|---|---|
| fix compiled out (`HALT_EXIT_FIX=0`) | `stalled-after-suspend`, no WAKE-OK, no CPU1 up, COM1 stops at `Booting Node 0 Processor 1 APIC 0x1` |
| fix active | `S3INIT: WAKE-OK`, `CPU1 is up`, `S3INIT: ALIVE after resume` |

## The fix (`VmxExit.c`)

1. **Arm HLT/MWAIT exiting only while the ACKed-interrupt queue is non-empty**
   and disarm it when the queue drains (every delivery/empty path), so
   steady-state idle keeps executing HLT/MWAIT natively - no exit storm.  The
   bits are masked with the `IA32_VMX_TRUE_PROCBASED_CTLS` allowed-1 set.
2. On a HLT/MWAIT exit with a queued interrupt: inject it before the CPU can
   halt and **leave RIP on the halt instruction**, so the guest re-executes it
   after the handler - the architectural "interrupt woke the CPU from HLT"
   shape.  The interrupt-window exit is disarmed when the queue empties.
3. If the interrupt is queued but not yet deliverable (STI/MOV-SS shadow,
   IF=0), **retire the halt instead of entering the halt state** and keep the
   exiting armed: the guest keeps running, the window exit fires as soon as it
   becomes interruptible and delivers the vector.
4. `HandleHlt()` also clears the stale STI/MOV-SS shadow bits before writing
   the HLT activity state: VM entry rejects a non-active activity state
   combined with interruptibility blocking ("invalid guest state").  This was a
   latent bug that the new HLT exiting exposed with Linux's `sti; hlt` idle
   (measured once: `VM-entry failure: basic=33 (InvalidGuestState)
   instr_error=0xC`, `activity=1`, `interruptib=1`); it is gone after the fix.

## Rig verification (private rigs; wall / exit beside every log)

| rig | wall / exit | result |
|---|---|---|
| Clover 2 CPU S3, `lb_s3fix3.bin`, `clover_dbg2.img` | 133.0 s / -1 (marker stop) | `S3INIT: WAKE-OK (suspend returned 0x3)` + `CPU1 is up` + `S3INIT: ALIVE after resume`; cold boot `smp: Brought up 1 node, 2 CPUs`; KAT 67/67; `check_CR0` 0, gate 0, resets 0, VM-entry failures 0, triple faults 0, panic 0 |
| Clover 1 CPU S3, `lb_s3fix3.bin`, `bc_p_clover1.txt`, `clover_n_s3_master.img` | 149.2 s / -1 (marker stop) | `S3INIT: WAKE-OK` + `ALIVE after resume`; KAT 67/67; 1 type-9 MADT; `check_CR0` 0, gate 0, resets 0, VM-entry failures 0, panic 0 |
| OVMF 2 CPU, `lb_pfix3.bin` | 102.4 s / -1 (marker stop) | `/init`; `smp: Brought up 1 node, 2 CPUs`; `x2apic: enabled by BIOS` + `physical x2apic`; `S3 ARMED`; MADT 2 type-9; KAT 67/67; `check_CR0` 0, gate 0, resets 0, VM-entry failures 0, panic 0 |
| Clover 2 CPU, `lb_pfix3.bin` | 136.4 s / -1 (marker stop) | `/init`; `smp: Brought up 1 node, 2 CPUs`; `S3 ARMED (wake chain)`; MADT 2 type-9; KAT 67/67; `check_CR0` 0, gate 0, resets 0, VM-entry failures 0, panic 0 |

Logs: `bochstest\run_p_Clover_s3fix3.meta.txt` + `com1_p_Clover_s3fix3.out`,
`run_p_Clover_s3fix3_1cpu.meta.txt`, `run_p_Ovmf_fix3.meta.txt`,
`run_p_Clover_fix3.meta.txt`, plus the A/B controls
`run_p_Clover_s3c1.meta.txt` (fix off, stalled) and
`run_p_Clover_s3fix2.meta.txt` (earlier fixed build).

PCDs: `PcdSse42HvForceX2ApicPlatform`, `PcdSse42HvKvmCompat` and
`PcdSse42HvLinuxDropIoApic` keep their committed defaults (FALSE); the rig
builds are the private `Sse42HvW` package with `LinuxDropIoApic=TRUE`.  All
test-only instrumentation (per-LAPIC dumps, EXT-Q/halt-delivery counters, the
A/B switch) was removed before the commit; only the fix and one bounded
`HLT/MWAIT: delivered queued vector ...` diagnostic line remain.
