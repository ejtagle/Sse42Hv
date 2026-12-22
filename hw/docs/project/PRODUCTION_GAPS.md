# Production gaps — Sse42Hv on P5G41T-M LX / Wolfdale

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Scope: what is missing or wrong *beyond* the SSE4.2 emulation layer, which is
now verified (0/8192 PCMPxSTRx cases vs hardware; SIPI interpreter at 235
opcodes, 0 semantic mismatches; the driver builds).

Everything below is grounded in the current tree (`work/Sse42HvDxe`), with file
and line references so each claim can be checked.

---

## 1. The APIC question

### What the hardware actually provides (Wolfdale / Penryn, first-gen VT-x)

| Feature | Present? |
|---|---|
| Secondary processor-based controls (`IA32_VMX_PROCBASED_CTLS2`) | **No** — the MSR does not exist |
| EPT, VPID | No |
| "Virtualize APIC accesses", "virtual-interrupt delivery", TPR threshold, posted interrupts, APIC-register virtualization | **No** (all live in the missing secondary controls) |
| EOI virtualization / APIC-write exits (44/45/56) | **No** |
| Use-TPR-shadow (primary bit 21), CR8 load/store exiting (bits 19/20) | **Yes** |
| Trap x2APIC MSRs via the MSR bitmap | Yes — but the CPU has **no x2APIC**, so CPUID.1:ECX[21] must be faked |

Consequence: **guest accesses to the xAPIC MMIO page (0xFEE00000) cannot be
trapped on this CPU.** There is no EPT and no APIC-access exit. Whatever the
guest writes to the ICR/LVT/timer goes straight to the real local APIC.

### Is a virtualized APIC required for "intercommunication between APs"?

**Not for IPIs and timer delivery** — provided each vCPU runs 1:1 on its own
physical CPU (which is what this driver does). The real APIC delivers the
interrupt to the real CPU; `PIN_EXTERNAL_INTERRUPT_EXITING` (Vmx.c:1451) turns it
into a VM exit, and `HandleExternalInterrupt` (VmxExit.c:222) re-injects it into
the guest via the VM-entry interruption-information field. Priority, nesting and
EOI are handled by the real APIC, because the guest's EOI writes also go to the
real APIC. So IPI/timer intercommunication works with a *pass-through* APIC.

**It is required for AP bring-up**, and that is where SMP is blocked:

* `HandleInit` (VmxExit.c:334) must set guest activity state to
  **WAIT_FOR_SIPI** — the architectural way to say "this AP is waiting to be
  started". It cannot: `IA32_VMX_MISC[8] = 0` on Wolfdale, so VM-entry with
  activity state 3 fails the guest-state check. The code falls back to
  **HLT** and relies on a software flag (`WaitForSipi`).
* Per SDM Vol 3C §25.2, **a SIPI causes a VM exit only when the logical
  processor is in the wait-for-SIPI activity state; otherwise it is discarded.**
  An AP halted in non-root is *not* in that state, so the OS's SIPI never
  produces exit reason 4, `HandleSipi` (VmxExit.c:397) never runs, and
  `SipiEmulateAndLaunch` — the entire, well-tested 16-bit interpreter — is
  **unreachable in the real AP-startup path**.

So the failure is precise and worth stating plainly: the interpreter works, but
on this silicon nothing calls it when Windows starts an AP.

**Decisive experiment (cheap, do it before building anything):** boot a 2-vCPU
guest and log every exit reason 3 (INIT) and 4 (SIPI). If SIPI exits never
appear, the above is confirmed on hardware.

### The two routes out

**Route A — x2APIC emulation (architecturally clean).**
Claim CPUID.1:ECX[21] = 1, trap MSR 0x1B (`IA32_APIC_BASE`, for the EXTD bit) and
the 0x800–0x8FF range via the MSR bitmap, and implement a **software local APIC
per vCPU**: TPR, IRR/ISR, EOI, LVT (timer/thermal/error/spurious), self-IPI and
IPI shorthands, ICR decode (which yields INIT/SIPI = AP startup), the APIC
timer (TSC-deadline MSR 0x6E0 emulated on top of the host timer), error status,
and priority arbitration on injection. MADT must advertise x2APIC (the ACPI hook
already exists). This is the only trap-capable APIC path on this hardware, and
once it exists it also gives timer/priority/EOI control, vCPU oversubscription
and AP startup.

**Route B — capture the SIPI page without APIC virtualization (narrow).**
The OS writes its real-mode trampoline to page `vector << 12` below 1 MiB before
sending INIT-SIPI. Mark those pages read-only in the guest's own page tables and
set exception-bitmap bit 14 (#PF): the write traps to the VMM, which performs it
and learns the vector from the faulting address. Much smaller than Route A, but
it adds #PF exits, requires TLB coordination (no EPT → CR3 flushes or CR3
exits), and gives no timer/EOI control. Reasonable as a stop-gap, not as the
production design.

---

## 2. Other defects found while auditing

### 2.1 HLT spins the CPU at 100 % (VmxExit.c:243)

`HandleHlt` returns `ExitActionResume` **without** setting the guest activity
state to HLT and without advancing RIP. HLT exits unconditionally in non-root,
so the guest re-executes it immediately: a tight VM-exit loop on every CPU that
idles via HLT. Correct implementation: set `GUEST_ACTIVITY_STATE = HLT` on the
exit, resume (the CPU then sleeps), and set it back to `ACTIVE` on the wake-up
exit.

Mitigating factor: CPUID advertises MONITOR/MWAIT and `PROC_MWAIT_EXITING` is
off, so a modern guest idle loop may use MWAIT and sleep natively. HLT paths
(shutdown, some park loops) still spin.

### 2.2 No interrupt-window handling (Vmx.c:1506)

`PROC_INTR_WINDOW_EXITING` (bit 2) is never referenced anywhere in the tree.
Event injection is attempted unconditionally; when the guest cannot accept the
event, VM-entry **fails** with invalid-guest-state, and
`HandleInvalidGuestState` halts the CPU. Production needs a pending-event queue
plus interrupt-window exiting to retry. Same gap for NMI (`PROC_NMI_WINDOW_EXITING`).

### 2.3 Triple fault (exit 2) and machine check (exit 41) unhandled

Both are reachable regardless of controls and fall to `default:` (VmxExit.c:1412).
The default advances RIP by the instruction length or halts when there is none —
so a guest triple fault **halts a CPU** instead of resetting the machine. A
guest that triple-faults during boot then hangs silently with no bugcheck.

### 2.4 No exit accounting or liveness watchdog

There are no per-CPU exit counters, no reason histogram, no stall detection.
In the field, "the guest froze" would be indistinguishable from "a vCPU is in a
VM-exit loop". Production needs at minimum: per-CPU exit counters by reason,
a heartbeat incremented on resume, and a stall report on the next boot.

### 2.5 S3 is staged and disabled (`PcdSse42HvS3Enable = FALSE`)

The resume path must re-arm VMX on every CPU, rebuild the parked VMCSes, and
preserve per-vCPU state across the sleep. It depends on AP parking working,
i.e. on §1 being solved first.

### 2.6 MSR bitmap coverage not audited

The bitmap traps a named list (Msr.c). Any MSR the guest can write untrapped
(PAT, SYSENTER, MTRRs, TSC) that the host also depends on is a silent desync
risk. Needs an explicit allow-list review plus a "log every trapped MSR once"
mode.

### 2.7 Dead code worth removing

* The I/O bitmaps are redundant: `PROC_UNCOND_IO_EXITING` is on, so every port
  access exits and is forwarded to real hardware (VmxExit.c:1136-1152). The
  bitmap path is unreachable.
* `HandleHlt` also covers MWAIT/MONITOR/PAUSE exits that cannot occur with the
  current controls (harmless, but misleading).

---

## 3. Suggested order

1. **Measure first.** Boot a 1-vCPU guest and log the exit-reason histogram.
   That tells us which of §2.1–2.3 are actually hit before writing code.
2. **Event-injection core**: pending-event queue + interrupt/NMI window +
   activity-state HLT. Fixes 2.1 and 2.2 together and is a prerequisite for any
   APIC work.
3. **Defined failure paths**: triple fault → guest reset; #MC → inject/log.
4. **SMP**, in stages: (a) claim x2APIC, trap, log only — prove what Windows
   does; (b) TPR/ISR/EOI/spurious; (c) timer; (d) IPI/ICR decode + AP startup;
   (e) then the parked-AP design can be re-examined.
5. **S3** last, on top of (4).
6. Diagnostics (counters, watchdog, MSR audit) alongside 2–4.
