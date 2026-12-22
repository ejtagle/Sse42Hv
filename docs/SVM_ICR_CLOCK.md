# The OS's post-SIPI wait as a clock for the ICR capture

**Outcome:** the sender's post-SIPI delay loop contains interceptable
`PAUSE`/`RDTSC`, and the first `PAUSE` after the STARTUP store is a usable
clock once it is armed on the sender.

One image carries both back-ends and the CPU gate selects one at runtime from
the CPUID vendor string.  Current status: [`docs/CAPABILITIES.md`](CAPABILITIES.md).

Scope: worktree `tmp/icr-window-clock/repo` (branch `task/icr-readback`),
scratch `G:\icr-window-clock`.  Everything below is measured in the
local `BX_SUPPORT_SVM=1` Bochs (`G:\icr-readback\bochs-svm\bochs-svm.exe`,
sha256 `352FEFB5...3B8C61`, `turion64_tyler`, 2 CPUs, `ips=1e9`); no K8/K10
board was used.

**One-line answer.**  Yes: the sender's post-SIPI delay loop contains
`PAUSE` (and `RDTSC`), both of which K8 SVM can intercept per instruction.
The first `PAUSE` after the STARTUP store is the missing clock.  In the model
the sender takes `#VMEXIT(PAUSE)` = `0x77` nine instructions after the store,
the host reads its ICR = `0x00000609`, takes `VV=9`, and the AP runs at
`VV<<12`.  The race is closed in the model.  The unresolved part is not the
clock but **arming it on the sender before the STARTUP write**: an intercept
armed at launch traps the whole pre-SIPI stall (10 ms on Windows), and on
K8 Linux the INIT-to-SIPI gap is ~0.  The clock is deterministic once armed;
without a sender-arming gate/doorbell the capture stays opportunistic.

---

## 1. What the OS executes after the last SIPI

### Linux (proved from source)

Linux 6.10 `wakeup_secondary_cpu_via_init()` (`arch/x86/kernel/smpboot.c`,
lines 730-810) sends INIT, deasserts, then two STARTUPs.  Each STARTUP is
followed by:

```c
apic_icr_write(APIC_DM_STARTUP | (start_eip >> 12), phys_apicid);
if (init_udelay == 0) udelay(10); else udelay(300);
...
send_status = safe_apic_wait_icr_idle();
if (init_udelay == 0) udelay(10); else udelay(200);
```

`smp_quirk_init_udelay()` (lines 684-699, called at line 1109) clears
`init_udelay` for AMD family >= 0xF.  A K8 is family 0xF, so **on this
target the post-SIPI stall is `udelay(10)` (10 us), not 200-300 us**; the
last SIPI is followed by 10 us + the DS poll + another 10 us.  The
`>= 500 us` figure in the task premise is the generic (non-AMD-quirk) path
and is **not** what Linux 6.10 does on a K8.

`udelay()` is `__udelay` -> `__const_udelay` -> `__delay` -> `delay_fn`
(`arch/x86/lib/delay.c`).  When the TSC is usable, `tsc_enable_sched_clock()`
(`arch/x86/kernel/tsc.c`) calls `use_tsc_delay()`, which switches `delay_fn`
to `delay_tsc()`:

```c
bclock = rdtsc_ordered();
for (;;) {
        now = rdtsc_ordered();
        if ((now - bclock) >= cycles) break;
        preempt_enable();
        rep_nop();              /* PAUSE */
        preempt_disable();
}
```

So the wait is built from **RDTSC + PAUSE** per iteration.  On a K8 the TSC
is calibrated from the PIT during early boot, so `delay_tsc` is selected;
even if the TSC is later marked unstable the pointer is not put back to
`delay_loop`.  The fallback `delay_loop()` is a pure `dec/jnz` loop with no
interceptable instruction.

`safe_apic_wait_icr_idle()` polls the ICR delivery-status bit (MMIO reads,
no exit); if it is busy it calls `udelay(100)`, i.e. the same `delay_tsc`.
The current 6.10 implementation is an `apic->safe_wait_icr_idle()` callback;
the historical x86 `native_safe_apic_wait_icr_idle()` is the same
`apic_read(APIC_ICR) & APIC_ICR_BUSY` / `udelay(100)` loop
([LKML patch](https://lkml.org/lkml/2007/4/30/291)).

### Windows (inferred, not proved)

Microsoft documents `KeStallExecutionProcessor()` as a calibrated
busy-wait: it does not yield, and it returns only after the requested
interval.  The public `HalpApicStartProcessor` INIT-SIPI-SIPI sequence is
usually described as INIT, 10 ms stall, SIPI, 200 us stall, SIPI, 200 us
stall; ReactOS's `ApicStartApplicationProcessor()`
(`hal/halx86/apic/apicsmp.c`) implements exactly that with
`KeStallExecutionProcessor(10000)`, then `(200)`, then `(200)`.  It is a
**reasonable inference** that Windows 10's `HalpApicStartProcessor` leaves
~200 us after the last SIPI.

What the stall is built from is weaker.  Windows does not publish the HAL
body.  The modern ReactOS HALPC98 `_KeStallExecutionProcessor@4` is an
RDTSC loop, and older ReactOS HAL used a `dec/jnz` loop
scaled by `StallScaleFactor`.  So the Windows 200 us stall is **inferred**
to contain RDTSC on a TSC-capable HAL, and would be interceptable by the
RDTSC intercept; if the HAL in question uses the old scaled ALU loop, the
same stall has no per-iteration interceptable instruction and only a
timer interrupt could sample it.  This is the one place the answer is
weaker than on Linux, and it must be measured on the real Windows HAL
before it is relied on.

---

## 2. Which of those intercept on K8 SVM

APM Vol. 2 (24593 Rev. 3.46), Table B-1 "VMCB Layout, Control Area",
pp. 780-781, and Appendix C Table C-1, pp. 801-802:

| instruction | intercept | exit code | what it gives in a spin |
|---|---|---|---|
| PAUSE | vector 3 (00Ch) bit 23 | `77h` | one exit per PAUSE when `PauseFilterCount = 0` |
| RDTSC | vector 3 bit 14 | `6Eh` | one exit per RDTSC |
| HLT | vector 3 bit 24 | `78h` | only when the loop ends |
| CPUID | vector 3 bit 18 | `72h` | only if the loop executes CPUID (it does not) |
| RDMSR/WRMSR | MSRPM (`MSR_PROT`, bit 28) | `7Ch` | only if the loop touches a protected MSR (it does not) |
| IN/OUT | IOPM (`IOIO_PROT`, bit 27) | `7Bh` | only for PIT/port I/O (Linux's TSC calibration, not its post-SIPI wait) |
| INIT | vector 3 bit 3 | `63h` | asynchronous; not a spin clock |
| exceptions | vector 2 (008h) | `40h + vector` | only on a fault |
| timer IRQ | vector 3 bit 0 (INTR) | `60h` | ~1 kHz, far coarser than a 200 us/10 us window |

Table 15-7 (pp. 536-537) adds the details: RDTSC checks exceptions before
the intercept; PAUSE has no exceptions to check and is filtered by
`VMCB.PauseFilterCount`; HLT checks exceptions first.  Section 15.14.4
(pp. 547-548) says if the filter count is zero (or filtering is not
supported) the first PAUSE is intercepted, and if the count is zero every
PAUSE causes `#VMEXIT`.  A K8 rev G may not advertise PauseFilter; with
count zero that does not matter - every PAUSE exits.  There is no
per-instruction filter for RDTSC, which makes PAUSE the cheaper clock if
subsampling is ever wanted.

KVM's own SVM definitions carry the same bits
(`arch/x86/include/asm/svm.h`, `INTERCEPT_RDTSC`, `INTERCEPT_PAUSE`,
`INTERCEPT_HLT`, `INTERCEPT_INIT`, `INTERCEPT_IOIO_PROT`), which is
corroboration that they are the normal SVM encoding and not a Bochs-only
feature.  **Only PAUSE and RDTSC give an exit on every iteration of the
Linux delay; the others are either end-of-loop, conditional, or too
coarse.**

---

## 3. Measured exits per window (Bochs)

`tools/icr-window-clock/clockmeasure.asm` builds a 32-bit PE=1/PG=0 guest
that writes STARTUP vector 9, runs the exact `delay_tsc` shape for
`WINDOW` TSC ticks (= ns at `ips=1e9`), then writes a different ICR value
(`0x45`) and HLTs.  The host counts every clock exit and reads the ICR.
`NOARM` is the control (HLT-only VMCB: no clock intercept).

| run | intercept | window | clock exits | captured ICR | late ICR |
|---|---|---|---|---|---|
| `mc_noarm200` | none (HLT only) | 200 us | **0** | none | `0x45` |
| `mp_pause200` | PAUSE | 200 us | not terminated in 2 min (exit storm) | `0x609` on the first exit | - |
| `mp_pause500` | PAUSE | 500 us | not terminated in 2 min (exit storm) | `0x609` on the first exit | - |
| `mc_rdtsc200` | RDTSC, 200 us exit cost | 200 us | **2** | `0x609`, VV=9 | `0x45` |
| `mc_rdtsc500` | RDTSC, 200 us exit cost | 500 us | **2** | `0x609`, VV=9 | `0x45` |

The control (`mc_noarm200`: marker `0xDEAD`, later ICR `0x45`) proves the
loop really ran for the whole 200 us and reached the later write with the
clock intercepts off.  The unarmed loop count over the same window is
**10,256 iterations for 200 us and 25,641 for 500 us**, one `PAUSE` per
iteration (~19.5 ns per iteration in Bochs), i.e. 10,256 / 25,641 clock
edges are available in those windows.  If every PAUSE exits and each exit
is free, those are the exits-per-window; on silicon each exit costs
~200 us, so the first one (or at most three in 500 us) consumes the OS
stall and the loop terminates.  The PAUSE-armed model run does not finish
because Bochs's exit path is far cheaper than 200 us and its native
guest RDTSC does not see the host handler's emulated time; that is a model
artifact.  The RDTSC-armed run supplies the TSC from the handler, so it
does terminate and measures **2 exits** for both windows.

The interesting number is not only the count but the **first edge**:
`clockrace.asm` (capture-and-quit) takes the first exit at
`RIP = 0x00009038`, which is the `pause` instruction, after
`mov [ICR+310]; mov [ICR+300]=0x609; mov ecx; call; rdtsc; mov; rdtsc;
sub; cmp; jae` - **nine instructions** after the STARTUP store.  In the
model that is ~9 ns; on silicon it is a handful of cycles plus the loop
setup, still far inside even Linux's 10 us.  The ICR read at that first
exit is `0x00000609`, so the value had not been overwritten.

Bochs has no memory-latency model and its #VMEXIT/VMRUN path advances the
emulated TSC in chunks; the armed window therefore contains only a couple
of exits even though the unarmed loop has 10,256 / 25,641 PAUSE sites.
That is a **model timing artifact**, not evidence that the clock is sparse.
The unarmed loop count is the right measure of clock edges: one PAUSE every
~19.5 ns of the loop, i.e. 10,256 edges in 200 us and 25,641 in 500 us.
On silicon each exit costs ~200 us of wall time and the TSC keeps running
across it, so the first exit alone consumes the whole 10 us/200 us OS stall
and the loop finishes after one or two samples.

### Verdict

**Reliable, given the intercept is armed on the sender.**  The first
PAUSE/RDTSC is reached ~9 instructions after the STARTUP store, so there
is always a clock edge inside the OS's wait (10 us on K8 Linux, ~200 us
inferred on Windows).  It is not a lottery.  It is also not free: see §5.

---

## 4. The race, closed in the model

`tools/icr-window-clock/clockchain.asm` runs the whole sequence with two
real VMCBs: CPU0 is the 32-bit PE=1 sender guest (PAUSE+HLT intercepted),
CPU1 is the AP (real-mode VMCB, INIT+HLT).  CPU0's host does **not** VMRUN
back after the capture; it publishes `VV` and waits for the AP.  CPU1's
host points VMCB1 `CS.Base` at `VV<<12`, sets `VM_CR.R_INIT`, clears the
INIT intercept, writes `mov ax,0xBEEF; hlt` at `VV<<12`, and VMRUNs; the
pending INIT becomes `#SX`, the IVT gate lands at `0x9000`, the guest
executes and HLTs.

Measured `docs/logs/icr-clock-chain-bochs.txt`:

```
ICR-CLOCK-CHAIN start
ap in guest
VHsender host exit
  exit=0x00000077
 X icr_capture=0x00000609  vv=0x00000009  exit_rip=0x0000A06F
  exit1=0x00000063  exit2=0x00000078
  rax=0x0000BEEF  rip=0x00000003  csbase=0x00009000
  icr=0x00000609  vv=0x00000009
PASS - captured VV and launched at VV<<12
```

The ordering is the point: the AP's INIT `#VMEXIT` (`0x63`) happened
first; the sender's ICR held `0x609`; the PAUSE `#VMEXIT` (`0x77`) was
taken at `0xA06F` inside the delay loop; the host read `0x609` and
published `VV=9`; only then did the AP launch at `0x9000` and take the HLT
exit (`0x78`).  There is no later ICR write between the STARTUP store and
the capture - the guest's later `0x45` write is after the delay and was
never reached.  This is the race the prior ICR run did not exercise
(there the ICR was read from BSP code already running).

The one model caveat is Bochs's PAUSE `#VMEXIT` RIP: it points at the
`PAUSE` (`prev_rip`), while the APM's Table 15-33 says the hardware
advances RIP for the SEV-ES automatic PAUSE exit.  A product handler must
either use the decode assist or inspect the guest bytes and skip the
instruction; this test inspects `F3 90` and adds 2.

---

## 5. Cost, and why arming is the real problem

* A PAUSE `#VMEXIT` costs the same as any other exit: the project's
  measured host cost is ~200 us per exit (`docs/V35_EXIT_PROFILE.md`).
  The added ICR read is one uncached MMIO read, ~20 ns of host time in the
  earlier measurement; the handler is a few dozen instructions.  So the
  capture costs **one exit (~200 us)** if the intercept is disarmed after
  the capture (RDTSC may take one or two).
* If the intercept is left armed for the whole pre-SIPI stall: Windows has
  a 10 ms `KeStallExecutionProcessor` before the first SIPI and a 200 us
  stall after each SIPI.  PAUSE occurs every ~19.5 ns of a `delay_tsc` loop,
  so 10 ms is ~0.5 million exits, i.e. ~100 s of host time at 200 us per
  exit.  That is not a viable "arm at launch and wait" policy.  RDTSC has
  the same shape (two RDTSC per iteration).
* On K8 Linux the pre-SIPI gap is ~0 because `init_udelay=0`; arming after
  the AP's INIT exit has to reach the sender before the OS writes STARTUP,
  and K8 SVM has no periodic exit to deliver that arming.  The AP's
  `#VMEXIT(INIT)` happens on the AP, not on the sender; a VMM cannot write
  another CPU's VMCB from the AP's host handler.
* K8 rev G may not support PauseFilter, so "arm PAUSE with a large filter
  count" is not a portable mitigation; RDTSC has no filter at all.

Therefore the clock is real, but it is **opportunistic unless the VMM can
arm the sender just before the post-SIPI delay**.  Ways to make that
deterministic (not proved here): a doorbell from the parked AP's host to
the sender (an NMI or fixed IPI that causes an `INTR`/`NMI` exit on the
sender, where the VMM arms PAUSE/RDTSC), or owning the AP bring-up path so
the VMM itself performs the last SIPI.  Without one of those, the capture
is a boot-time sampling race that the clock makes much more likely, not a
contract.

---

## 6. Proved vs inferred

| claim | state |
|---|---|
| Linux 6.10 `wakeup_secondary_cpu_via_init` calls `udelay(10)` after each SIPI on AMD family >= 0xF | **proved by source** (`smpboot.c` 684-699, 730-810, 1109) |
| `udelay` is `delay_tsc` = RDTSC + PAUSE when TSC is calibrated | **proved by source** (`delay.c`, `tsc.c`); K8 TSC calibration is source-level, not board-measured |
| K8 SVM intercepts PAUSE/RDTSC per instruction, exits `0x77`/`0x6E` | **proved by APM** Table B-1 pp. 780-781, Table C-1 pp. 801-802; **model-measured**; not board-measured |
| the first PAUSE after STARTUP is the clock | **proved in Bochs** (`clockrace`: exit `0x77`, ICR `0x609`, RIP at `pause`) |
| the race is closed: exit between STARTUP and any later ICR write, host takes VV, AP runs at VV<<12 | **proved in Bochs** (`clockchain`; full chain above) |
| Windows leaves ~200 us after the last SIPI and that stall is RDTSC-based | **inferred** from Microsoft's busy-wait documentation and ReactOS's matching HAL; not measured on Windows |
| if Windows' HAL uses the old scaled ALU stall, RDTSC intercept does not see it | **inferred**; a real Windows HAL measurement is required |
| intercepting PAUSE/RDTSC across the 10 ms pre-SIPI stall is untenable | **arithmetic** from the measured/known exit cost and the loop density; not measured at length |
| the product build/refusal/0-8 SVM instruction profile is unchanged | **checked** on this branch (no source changes outside `tools/` and `docs/`) |

---

## 7. Recommendation

1. **Use the clock, but do not call it deterministic yet.**  In the
   sender's VMCB arm PAUSE (bit 23) - or RDTSC (bit 14) if the OS is
   Windows and its stall is TSC-based - and disarm it at the first
   capture.  One exit buys the capture.
2. **Do not arm at launch and leave it armed.**  The 10 ms Windows
   pre-SIPI stall is a trap storm; the Linux/K8 gap is too short to arm
   after the AP's INIT exit.
3. **The deterministic version needs a sender-arming gate or a doorbell**,
   not a better clock.  If a VMM-originated NMI/IPI can force a sender
   exit before or during the stall, the PAUSE intercept turns that exit
   into the ICR capture.  That is the next test; it is not proved here.
4. **Keep the x2APIC/MSRPM path as the fallback** for the case where the
   clock cannot be armed; the ICR capture remains an opportunistic
   accelerator, not the only mechanism.

---

## 8. Reproduction

```powershell
$d = 'G:\icr-window-clock'
$repo = '<workspace>\tmp\icr-window-clock\repo'
# clock capture (single CPU, PAUSE)
& $d\nasm\nasm.exe -f bin -o $d\img\clockscap.bin $repo\tools\icr-window-clock\clockrace.asm
# measurement variants
& $d\nasm\nasm.exe -f bin -o $d\img\mp_pause200.bin $repo\tools\icr-window-clock\clockmeasure.asm -DWINDOW=200000
& $d\nasm\nasm.exe -f bin -o $d\img\mp_rdtsc500.bin $repo\tools\icr-window-clock\clockmeasure.asm -DWINDOW=500000 -DCLOCK_RDTSC
& $d\nasm\nasm.exe -f bin -o $d\img\mp_noarm200.bin $repo\tools\icr-window-clock\clockmeasure.asm -DWINDOW=200000 -DNOARM
# full chain
& $d\nasm\nasm.exe -f bin -o $d\img\clockchain.bin $repo\tools\icr-window-clock\clockchain.asm
# images: boot.bin at LBA 0, stage2 at LBA 1 (build-image.ps1 semantics), then
# bochs-svm.exe -q -f <bochsrc> with port_e9_hack=1, 2 CPUs, turion64_tyler, ips=1e9
```

The test sources are uncommitted task scaffolding under
`tools/icr-window-clock/`; no Bochs patch, product source, shipped profile
or patch series was modified.

---

## 9. Model gotcha worth recording

The VMCB segment `Attrib` word is **not** the descriptor's 16-bit
attribute word.  Bochs `svm_segment_read()` (`cpu/svm.cc:193-203`) passes
`(attr & 0xff) | ((attr & 0xf00) << 4)` to `set_segment_ar_data()`, so the
G/D/B/L/AVL nibble lives in bits 11:8.  A 32-bit flat segment is
`0x0C93` (data) / `0x0C9B` (code), not `0xC092`/`0xC09A`; the prior
real-mode VMCBs used `0x0092`/`0x009A` and that is why they worked.  With
`0xC092` the guest runs as a 16-bit segment and silently misbehaves.  The
driver's `SVM_SEG_ATTR_DATA32` (`0x0C93`) and `SVM_SEG_ATTR_CODE32`
(`0x0C9B`) are correct.

## History notes

* The clock work ran on branch `task/icr-readback` `c480aa7` (2026-12-10).
* The ReactOS HALPC98 RDTSC-loop reference is ReactOS commit `82ef7e5`.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 7dfb2b1 | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-12 | 7b01247 | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-10 | 29992ed | svm: the post-SIPI delay as an interceptable clock for the ICR capture |
