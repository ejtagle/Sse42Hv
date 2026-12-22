# Production-readiness audit — Sse42Hv on P5G41T-M LX / Wolfdale

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-11-23.  Scope: what exists in the driver today, what has actually
been *measured*, and what still blocks "boots Windows 11 reliably".

## Verdict

**Not production ready.**  The core virtualization is proven; the surrounding
features (SMP, S3, MADT/x2APIC forcing) are written and armed but **never
exercised**, and the actual deployment paths (Clover loading the driver on real
hardware, VMXON at ExitBootServices) have never run at all.

The distinction that matters below is *written* vs *measured*.  Plenty is
written.  Only a narrow slice is measured.

## What is measured and solid

| area | evidence |
|---|---|
| VMXON / VMPTRLD / VMCS programming | Bochs reads the revision id at the exact physical address we set |
| VMLAUNCH, `#UD` -> emulate -> VMRESUME | 9 instruction tests pass **inside VMX non-root** (POPCNT, CRC32, PCMPEQQ, PMULLD, PEXTRD/PINSRD, MOVBE, XGETBV, RDRAND) |
| CPUID virtualization | guest sees SSE4.1/SSE4.2/POPCNT/x2APIC/HYPERVISOR; VMX and MOVBE hidden |
| I/O bitmap exit | guest write to PM1a_CNT traps, emulates, resumes |
| Interrupt re-injection | `HandleExternalInterrupt()` mirrors `EXIT_INTERRUPT_INFO` into `ENTRY_INTERRUPT_INFO` |
| Emulator correctness | 30/30 KAT vectors, plus 12/12 end-to-end guest tests |
| x2APIC decode/forwarding | self-test reads real LAPIC state through the MSR path (TPR/LDR/SVR/ISR/ID) |
| ABI correctness of the asm | dual MS/SysV sources, one emits per toolchain, verified |

## Blocking gaps (must be closed before "boots Win11 reliably")

### B1. SMP / AP bring-up is mandatory and never tested

Windows 11 requires a multi-core x64 CPU, so the AP path is not optional.  The
code exists — `StartupAllAPs` + `ApVmxEntry` in DxeMain.c, a SIPI x86
interpreter in Sipi.c, per-AP VMCS/park machinery in Vmx.c/S3Resume.c — but the
rig boots **one** logical CPU:

```
[Sse42Hv] detected 1 logical CPU(s)
[Sse42Hv] S3 ARMED: ... 0 AP slot(s), 1 CPU(s)
```

So none of it has run: no AP has ever been INIT/SIPI'd, no AP VMCS has been
launched, no IPI has ever been delivered between vCPUs.

**Next step:** boot Bochs with `cpu: count=2` (or 4), verify
`detected N logical CPU(s)`, that every AP reaches `VMLAUNCH`, and that an IPI
sent from the BSP shows up on the AP (an AP-side test that sets a flag the BSP
polls).  Expect real bugs here — the AP path has never executed.

### B2. S3 has never completed a suspend/resume cycle

`PcdSse42HvS3Enable = TRUE`, and the driver reports:

```
[Sse42Hv] S3ResumeInit: PcdSse42HvS3Enable runtime value = 1
[Sse42Hv] S3 ARMED: dispatch hook registered at 0x3FDFA41C, park page 0xF000
```

But "armed" only means the boot-script hook was registered.  The cycle has never
happened: no S3 entry, no resume, `S3VmxReArm()` never executed.  The guest test
deliberately skips it (`guest S3 probe skipped: S3 ARMED`).

Bochs support had to be *added* for this to be testable: `bx_s3_wake_vector` +
a CPU reset that starts at the FACS waking vector instead of the reset vector.
That path is itself unvalidated.

**Next step:** trigger SLP_EN from the test app (the code to find the FACS
waking vector and report it already exists), confirm Bochs logs
`S3 resume will start at firmware waking vector`, and that OVMF's S3 resume
reaches `S3VmxReArm`.  Until that happens, S3 is a claim, not a feature.

### B3. The MADT rewrite has never run

`MadtX2Apic.c` rewrites type-0 Local APIC entries into type-9 Local x2APIC
entries and drops the LAPIC address override, so Windows drives the MSRs instead
of the MMIO window.  It is wired at driver entry and at ReadyToBoot, but every
observed run says:

```
[Sse42Hv] MADT not found - cannot force x2APIC
```

because OVMF publishes ACPI during DXE dispatch, after this driver's entry, and
the rig never reaches ReadyToBoot with a loaded driver.  **If this never runs in
production, Windows uses the xAPIC MMIO path and the x2APIC virtualization is
bypassed entirely.**

**Next step:** rewrite the MADT from a periodic event or a ReadyToBoot callback
that is proven to fire, and assert in the log that
`MADT verify: N local x2APIC entries, 0 local APIC entries`.

### B4. The x2APIC VM-exit path has never been exercised

The forwarding code is tested by calling `ApicMsrRead/Write` directly.  No guest
has ever executed `RDMSR 0x808` and taken a VM exit.  Cheap to close: add two
guest tests that read TPR and write/read it back, which forces
`HandleMsrRead`/`HandleMsrWrite` through the x2APIC branch.

### B5. The production VMXON path is a different code path, and untested

The rig runs with `PcdSse42HvDeferVmxonToExitBootServices = FALSE`.  Production
requires `TRUE` (VMXON at ExitBootServices, after the Real-Mode BIOS thunks are
done), which means the callback path in DxeMain.c has **never executed**.  Every
result above was obtained on the non-production configuration.

**Next step:** one run with the PCD flipped to TRUE plus a test that reaches
ExitBootServices (or a direct invocation of the callback), and confirm the same
12/12 guest result.

### B6. Nothing has ever run on the target hardware

All evidence is from Bochs with `cpu: model=core2_penryn_t9600`.  The driver has
never executed on a real P5G41T-M LX.  Two known divergences make this risky:

* Bochs reports `IA32_VMX_MISC = 0x401E0`, i.e. bit 8 (WaitForSipi) = **1**,
  while the driver's own comments say real Penryn/Wolfdale has bit 8 = **0**.
  That bit selects between the WAIT_FOR_SIPI and HLT activity states for AP
  bring-up, so the AP path *will* take a different branch on real silicon.
  **CORRECTION (2026-12-01, v32):** the "real Penryn/Wolfdale has bit 8 = 0"
  half of this was an unverified per-part assumption.  The audit reads a real
  Wolfdale `IA32_VMX_MISC` as `0x403C0`, whose bits 6/7/8 are SET - i.e. the
  WAIT_FOR_SIPI path is likely the one real hardware takes, not the HLT
  fallback.  The code never depended on the per-part claim (it reads the MSR
  and implements both branches); only the comments did, and they are fixed.
  See `docs/S3_REAL_HARDWARE_UNVALIDATED.md`, "Hardware fact check".
* Several VMCS behaviours that Bochs rejects (e.g. `GUEST_IA32_EFER` writes) may
  succeed on real hardware, changing control-field setup.

### B7. The deployment mechanism is unproven

Production loads the driver from Clover's DXE.  On this rig Clover never reached
`CLOVERX64.EFI` (boot6 spins in closed code), so the only loader ever used is
OVMF `LoadImage` in our harness.  "The driver is a DXE driver" is therefore
*designed*, not *demonstrated*, in the real chain.

## Reliability gaps (not boot-blocking, but they will bite)

| # | gap | consequence |
|---|---|---|
| R1 | `HandleHlt()` resumes immediately | guest `HLT` re-executes forever: 100 % host CPU whenever the guest idles, plus heat/power on a G41 board |
| R2 | Triple fault (exit 2) and `#MC` (exit 41) fall into the default case | a guest crash becomes a silent hang with only "unhandled exit reason 2" on serial; no reset, no diagnostics |
| R3 | No interrupt-window exiting | an interrupt that arrives while the guest is not interruptible (STI/MOV SS/IF=0 shadow) is injected once and can be lost; Windows timers are sensitive to this |
| R4 | No exit accounting / liveness watchdog | in the field, a hang is indistinguishable from a slow boot; no per-reason counters, no "N exits/s" heartbeat |
| R5 | MSR bitmap traps everything by default | every unlisted MSR access exits (slow), and any MSR not in the known-present list returns 0 to the guest; correctness depends on the list being complete |
| R6 | `XSAVE`/`XRSTOR` emulation failed its root-mode self-test and has never been exercised under VMX | a guest using XSAVE (Win11 with AVX-capable CPUID) would fault; currently CPUID hides XSAVE, so it is latent |
| R7 | Performance | trap-all MSR bitmap + full guest-memory page walk per emulated access; no measurement of boot time on real hardware |

## Configuration drift to resolve

| PCD | rig value | production value |
|---|---|---|
| `PcdSse42HvDeferVmxonToExitBootServices` | FALSE | **TRUE** (and test it, see B5) |
| `PcdSse42HvS3Enable` | TRUE | TRUE (once B2 is validated) |
| `PcdSse42HvHaltOnUnhandledExit` | not set (default) | decide: halt is right for bring-up, resume-with-RIP-advance is right for a shipping driver |

## Suggested order

1. **B4** (x2APIC guest MSR test) — cheapest, closes a hole in the newest code.
2. **B1** (2-CPU Bochs, AP bring-up + IPI) — the largest unknown, and mandatory for Win11.
3. **B3** (MADT rewrite proven) — without it the x2APIC work is inert.
4. **B2** (full S3 cycle) — needs B1 because the park/re-arm path is multi-CPU.
5. **B5** (production VMXON path) — one run with the PCD flipped.
6. **R1/R2/R3** (HLT, triple fault, interrupt window) — reliability for a box that will idle and must not hang silently.
7. **B6/B7** (real hardware, Clover chain) — cannot be done here; needs the physical machine.

## Definition of done for "production ready"

* A 2-CPU run where both vCPUs are in VMX non-root and an IPI crosses them.
* A suspend/resume cycle that reaches `S3VmxReArm` and resumes the guest.
* `MADT verify: N local x2APIC entries, 0 local APIC entries` observed at boot.
* A guest `RDMSR 0x808` taking the x2APIC exit path.
* The same results with `PcdSse42HvDeferVmxonToExitBootServices = TRUE`.
* One successful boot on the actual P5G41T-M LX through Clover, with Win11
  reaching at least the desktop.
