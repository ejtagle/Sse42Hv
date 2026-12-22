# Merge verification + the 2-CPU S3 blocker, measured

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Status: the merge `9d4fa1e` is verified on both rigs **after one fix** (commit
`515aa97`, described below).  That fix is a cold-boot AP bring-up regression
that the merge inherited from the winfix side; it is not a merge-conflict
artifact, but it did violate the "OVMF 2 CPUs" acceptance condition.

The 2-CPU Clover S3 resume still does not complete.  The instrumented runs
below **disprove** the previously recorded hypothesis (AP spinning in
`check_tsc_sync_target` waiting for a lost `CALL_FUNCTION_VECTOR`): the AP
never reaches `check_tsc_sync_target`.

## Artifacts

| file | size | sha256 |
|---|---|---|
| `bochstest\Sse42HvDxe_merge1.efi` (= `Sse42HvDxe_fix1.efi`) | 264,896 B | `A0EE9FDB3B13A8EE7EB3D080558841F75C96DC3763F08D2D951E81B57DD80AB4` |
| `bochstest\lb_fix1.bin` (production, no initrd) | 34,963,152 B | `80D63AFAD8433845A5C02082F290E29E9E86F74CA99B46FA1757D254B9D63917` |
| `bochstest\lb_merge1.bin` (S3 test initrd, i=2013) | 34,965,165 B | `07F9F521A3D64ADFDA66F2DEEB6A669BFF718858202D4E15F02FFE824C3A1C5C` |

The clean tree at `515aa97` rebuilds byte-identically to the verified binary
(hash above).  The kernel/initrd tail is the usual `328E60C8...` kernel plus
the S3 test initrd; the S3 container keeps the tail byte for byte.

## Phase 1 - PCD confirmation (required for every Linux rig run)

`PcdSse42HvLinuxDropIoApic` must be built **TRUE** for the Linux guest on every
rig; the committed default stays **FALSE** (keep the IO-APIC, Windows-correct).
Confirmed directly: the `wfdef` OVMF build (default FALSE) panics at 7.2 s:

```
x2apic: IRQ remapping doesn't support X2APIC mode
Cannot disable locked x2apic
System requires x2apic physical mode
kernel BUG at arch/x86/kernel/apic/io_apic.c:2393!   (setup_IO_APIC+0x85)
Kernel panic - not syncing: Attempted to kill the idle task!
```

All rig runs below were built with `PcdSse42HvTestTriggerS3=FALSE`,
`PcdSse42HvLinuxDropIoApic=TRUE`, everything else at its committed default.

## Phase 1 - the OVMF 2-CPU regression and its fix

The merge itself, both rigs, production container `lb_mrg1.bin`
(`0AC339DE...`):

| rig | wall / exit | result |
|---|---|---|
| OVMF 2 CPU | 85.1 s / -1, marker `Run /init` | /init, KAT 67/67, x2apic BIOS + physical, S3 ARMED, 2 type-9, resets 0, VM-entry failures 0, panic 0 - **but `smp: Brought up 1 node, 1 CPU`, `CPU1 failed to report alive state` (deterministic: two runs, identical timestamps at 17.59 s)** |
| Clover 2 CPU | 105.2 s / -1, marker `Run /init` | /init, **2 CPUs**, KAT 67/67, S3 ARMED, check_CR0 0, gate 0, resets 0, panic 0 |

Bisection (existing private builds, no rebuild needed):
* `com2_winfix_Ovmf_wfakf.out` re-run: `bit8 (WAIT_FOR_SIPI) = 0` (the local
  `-ForceHltPark` override) -> **2 CPUs**, /init.
* `com2_winfix_Ovmf_wfbdj.out` re-run (normal build, bit8 = 1): **1 CPU**
  (`CPU1 failed to report alive state`).
* merge `mrg1` (normal build): **1 CPU**.

Root cause: 8f9c507 removed the forced-FALSE WAIT_FOR_SIPI override, so on
Bochs (`IA32_VMX_MISC` bit 8 = 1) the generic INIT handler parks a
firmware-started AP in **WAIT_FOR_SIPI**.  `Msr.c` still chose the sender-side
kick from the software `SipiPark` flag (set only for CPUs this driver
self-started), so a firmware-started AP got an **INIT kick**.  An INIT
delivered to a guest in WAIT_FOR_SIPI is held pending/masked (Bochs:
`deliver_INIT` -> `is_masked_event`), the AP never takes a reason-3 exit, and
the guest's SIPI is withheld as "owned" -> the 10 s CPU-up timeout.

Fix (commit `515aa97`): choose the kick from the state the park path actually
used (self-started: raw hardware bit; firmware-started: policy bit) and send a
SIPI for WAIT_FOR_SIPI, an INIT only for HLT; also re-kick on the duplicate
SIPI while the AP is still unlaunched (state 2), since the guest's INIT is
forwarded asynchronously.

Verified with the fixed binary, both production rigs, `lb_fix1.bin`:

| rig | wall / exit | result |
|---|---|---|
| OVMF 2 CPU | 81.1 s / -1, marker `Run /init` | /init, **2 CPUs (`smp: Brought up 1 node, 2 CPUs`)**, KAT 67/67, `x2apic: enabled by BIOS` + `physical x2apic`, S3 ARMED, 2 type-9, resets 0, VM-entry failures 0, triple faults 0, panic 0 |
| Clover 2 CPU | 113.3 s / -1, marker `Run /init` | /init, **2 CPUs**, KAT 67/67, S3 ARMED, check_CR0 0, gate 0, resets 0, panic 0 |

1-CPU legacy S3 got `S3INIT: WAKE-OK (suspend returned 0x3)` with the same
fixed binary (117.6 s, `lb_merge1.bin`, `clover_n_s3_master.img`, 1 CPU,
KAT 67/67, check_CR0 0, gate 0, resets 0).

Logs: `run_winfix_Ovmf_fix1.summary.txt`, `run_winfix_Clover_fix1.summary.txt`,
`run_winfix_Ovmf_mrg1.summary.txt`, `run_p_Clover_merge1_1cpu.meta.txt`.

## Phase 2 - where the 2-CPU Clover S3 actually stops (measured)

Test-only instrumented builds (`s3i1`..`s3i6`, private package copies,
`PcdSse42HvApicTrace` not needed); the instrumentation was reverted before
commit and only `Msr.c`'s kick fix is committed.  Runs: `clover_dbg2.img` +
S3-initrd containers, `bc_p_clover.txt`, ~220-320 s each, all stalled after the
suspend with no `WAKE-OK`.

Instrumentation (all bounded): per-CPU post-wake exit count / exit reason /
`VMCS_GUEST_RIP` / `GUEST_RSP`; every external-interrupt vector delivered to
the BSP after the wake; the BSP's LAPIC state; reads of the guest's
`start_count`/`stop_count`/`test_runs` on successive BSP timer exits; a
positive-control NMI from CPU0 to APIC 1; the real-LAPIC ICR state.

### What is measured

1. **The BSP is alive and its LAPIC receives interrupts after the wake.**
   After the wake, CPU0 takes external interrupts with **vector 0xEC** (the
   local-APIC timer) repeatedly, at guest RIPs such as
   `hrtimer_update_next_event+0x52`, `native_apic_mem_eoi+0xd`,
   `restore_processor_state+0x33`, `syscall_init+0x10`, `mwait_idle`-side
   code.  The BSP is blocked in `cpuhp_bringup_ap`'s
   `wait_for_completion(&cpudata->done)` (docs' symbol resolution).

2. **`CALL_FUNCTION_VECTOR` (0xFB) never reaches the BSP after the wake.**
   In every instrumented run the only post-wake external-interrupt vector
   logged on CPU0 is 0xEC; no 0xFB appears (the per-vector log has a 24-line
   budget and the run produces far fewer interrupts than that).

3. **CPU1's post-wake VM exits stop at `common_startup_64`.**  The AP's exits
   after the wake are the VM86 trampoline phase (`#1`-`#16`, RIPs
   `0x102C..0x1142`) and then the kernel's 64-bit AP entry (`#17`-`#32`):
   `secondary_startup_64_no_verify+0xb` (`mov %rax,%cr3`), CR4 writes,
   `RDMSR IA32_APIC_BASE`, `WRMSR GS_BASE`, `CPUID 0x80000001`, and finally
   **`#32 reason=31 rip=0xFFFFFFFF8102D95D = common_startup_64+0x105`,
   `RDMSR IA32_EFER`** (`rsp=0xFFFFC900000A7F58`, `rflags=0x200096`).
   After exit `#32` CPU1 produces **no further VM exits** (96-line budget,
   then the heartbeat).

4. **The AP gets past the last exit into `identify_cpu`, then goes quiet.**
   The Bochs log for the same window shows CPU1 executing
   `RDMSR: Unknown register 0x1a0` (i.e. `identify_cpu`'s
   `MSR_IA32_MISC_ENABLE` read, pass-through so no VM exit) after the EFER
   read.  Nothing after that.

5. **The AP never reaches `check_tsc_sync_target`.**  The BSP read the guest's
   TSC-synchronization globals (link addresses from `System.map`:
   `start_count=0xffffffff84948aa4`, `stop_count=0xffffffff84948aa0`,
   `test_runs=0xffffffff84948a9c`) on 20 successive post-wake timer exits:

   ```
   S3 postwake: TSC-sync counters start=0 stop=0 runs=0 (pf=0x0)   x20
   ```

   `start_count == 1` would have proven the AP registered for the TSC sync
   test and was waiting for the BSP; it stays 0.  **The previous hypothesis
   (AP spinning in `check_tsc_sync_target`, BSP's 0xFB IPI lost) is wrong.**

6. An NMI sent from CPU0 to APIC 1 after the wake produced **no VM exit** on
   CPU1 (no "AP1 NMI-probe" line) and no guest NMI message on COM1.  Either
   this Bochs build does not model NMI exiting for a non-root guest, or the
   AP is in a state that takes no NMI; it cannot be used as a remote sampler
   as-is.  (Do not over-read this: NMI exiting *is* requested by the driver --
   pin controls 0x1F -- but the emulator's honoring of it was not proven.)

### Symbol-resolved blocking state

* BSP: `cpuhp_bringup_ap+0x57` (`ffffffff81088547`) in
  `call wait_for_completion` on `&per_cpu(cpudata,cpu)->done`; still taking
  timer interrupts (0xEC), so alive.
* AP: last trapped instruction is `RDMSR IA32_EFER` at
  `common_startup_64+0x105` (`ffffffff8102d95d`, KASLR off: all guest RIPs are
  link addresses); it then runs untrapped code through at least `identify_cpu`
  (`smp_store_cpu_info`) and stops **before** `check_tsc_sync_target`
  (`ffffffff8105dbb0`) with `start_count == 0`.  The only code between those
  two points is `set_cpu_sibling_map`, `ap_init_aperfmperf` and
  `notify_cpu_starting` (the CPUHP AP-state callbacks) - all untrapped, which
  is why no further VM exit can be observed.

### Prime hypothesis (AP-side xAPIC ICR write) - status

Not confirmed and not the blocker at this stage: on x86_64 the Clover guest
selects `apic_physflat` (physical destinations, `dest_mode_logical = false`),
so the AP's IPI would go to physical APIC 0, and the BSP's LAPIC demonstrably
receives (0xEC).  The AP never sends it because it never reaches the TSC-sync
test.  The AP->BSP delivery itself remains unproven: the positive-control IPI
cannot be issued after `SipiEmulateAndLaunch` (a successful launch never
returns to its caller), and the NMI sampler has no effect on this model.

### Exact next instrument

1. Bochs debugger, `nokaslr`, breakpoints on `common_startup_64+0x105`
   (`0xffffffff8102d95d`), `start_secondary` (`0xffffffff8105cf50`) and
   `check_tsc_sync_target` (`0xffffffff8105dbb0`), run from
   `clover_dbg2.img` + the S3 container; the debugger's ~30x slowdown is
   acceptable if the run is started at the S3 request (use `-SuspendWindow`
   style gating) rather than from cold boot.
2. Cheaper alternative: add a per-CPU periodic sampler that runs on the BSP
   and dumps the AP's kernel stack window (the AP's last `GUEST_RSP` was
   `0xFFFFC900000A7F58`) and the AP's `cpuhp_state.state`
   (`__per_cpu_offset[1] + 0x1c620`, first field) at the post-wake stall; both
   are readable from the BSP through `GetGuestBytes()` and name the callback
   the AP is blocked in.  (The s3i4-s3i6 attempt conditioned the sample block
   on the wrong launch flag; `mS3ApLaunchStarted` must be cleared at the S3
   wake and re-armed by the *post-resume* launch path, which does not run
   through the `WaitForSipi` branch of `HandleSipi`.)
