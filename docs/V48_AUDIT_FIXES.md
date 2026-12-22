# v48 audit round — adjudication and fixes

> **Historical record.** This document records the state of the project as of revision V48 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Subject: two independent audits of the same tree (`Sse42HvDxe_audit.md`,
`Sse42Hv_hypervisor_audit_report.md`), master `684fdbe`.
Branch: `v48-audit-lifecycle` (`work\Sse42HvDxe-v48`).
Private build package: `edkenv\edk2\Sse42HvV48`, `tools\build_v48.ps1`.

Every claim below was checked against the code before it was changed.  Where an
audit's mechanism could not be reproduced, that is stated explicitly - the fix
may still be kept as defence in depth.

## Priority 1

| ID | Verdict | Fix | Test that pins it |
|----|---------|-----|-------------------|
| H-01 split-brain APs | **Verified** | `Sse42HvRefuseOrFailStop` on the four refusal/failure paths.  A shared arena mailbox (published in `VMX_HOST_BLOCK.ApTeardownPhys`) requests teardown; each launched AP is woken with SIPI then INIT, its dispatcher entry runs `VmxApTeardownSelf` (VMXOFF, restore CR0/CR4/RFLAGS, ack, halt).  BSP POSTs 0xE3 and stops; it no longer claims a native fallback while APs are virtualized.  A path with **no** launched AP keeps the native fallback (and frees the host image/arena). | `PcdSse42HvTestForceRefuse` (`failtest` profile) on OVMF 2-CPU: AP1 prints `leaving VMX operation (VMXOFF)`, BSP prints `POST 0xE3`, no `/init`. |
| H-02 teardown never called | **Verified** (no callers) | `VmxHostTeardown()` is now called by every no-AP fallback.  `Pdpt32` moved into the arena so one arena free releases it too.  On AP-refusal paths the function is deliberately not called and the code documents why: the acked APs halt inside the relocated image and an NMI would vector through it; the machine stops instead. | code review + `ARENA_BUDGET_ACCOUNTING`; native fallback covered by the 1-CPU refusal path (no AP). |
| H-03 VM86 PDPT hardening | **Mechanism verified, claimed CPL3 reach NOT reproduced** | `Pdpt32` is arena-backed (inside the N9 U/S=0 range) and every VM86 entry rebuilds its four entries from the host identity PDPT instead of preserving guest-chosen address bits.  The audit's specific "a CPL3 VM86 guest writes the four PDPTEs" step was not reproduced: a VM86 guest's 16-bit segment base + 16-bit offset caps linear addresses at ~1.1 MiB, while the arena (and therefore `Pdpt32`) is allocated high (`~0x3F0B8000` on the rigs), so the page is not addressable from CPL3.  The re-projection preserving addresses was nevertheless a real latent hazard and is closed. | code + `[Sse42Hv] VmxHost: image relocated ... arena=...` line; no exploit test exists to over-claim. |
| M-02 S3 sleeps with an un-parked AP | **Verified** | `S3PerformArmedSleep` counts expected parks up front, rejects missing slot/flag/APIC, TSC-bounds both park polls, clears `ParkRequested` on both paths, and on any shortfall prints POST 0xE4 + `CpuDeadLoop` instead of VMXOFF/sleeping.  (Resuming the guest would leave already-parked APs stranded, so stopping is the fail-closed answer.) | Clover 2-CPU and 1-CPU S3 rigs still `WAKE-OK`; failure path is code-review only (no AP-failure injection). |
| M-05 MSR fidelity | **Verified** (partial fix) | Read-only writes: MCG_CAP always `#GP(0)`, FEATURE_CONTROL `#GP(0)` when its real lock bit is set, BIOS_UPDT_TRIG still swallowed.  A pass-through RDMSR that `#GP`s in root now delivers guest `#GP(0)` with RIP unadvanced (per-CPU flag, second EFIAPI arg in RDX saved to R10 by the wrapper).  Not fixed: x2APIC ICR readback width, MISC_ENABLE initial value, TSC_ADJUST model, LBR pass-through. | Windows shell/KD boot (MSRs exercised); Linux rigs; KAT 150/0. |
| M-07 host-stack index alias | **Verified** | Both the C resolver and the trampoline reject a frame in `[slot_base+0x7F00, slot_base+0x8000)`: HOST_RSP starts at 0x7F00 and only decreases, so that range can only be the next slot's overflow.  Both fall back to CPUID (always-correct), not to a wrapped index. | objdump of `VmxAsmHostEntry` shows `andl $0x7fff` / `cmpl $0x7f00`; code review of the C twin. |
| M-08 / F-09 `VmxHostPageFaultFatal` ABI | **Verified** | Declaration and definition are `EFIAPI`; the root `#PF` asm passes CR2/RIP in **RCX/RDX** and reserves the 32-byte shadow space.  A `STATIC_ASSERT(__builtin_types_compatible_p(...))` makes dropping EFIAPI a build error. | objdump of `VmxHostPfHandler`: `mov %cr2,%rcx; mov 8(%rsp),%rdx; and $-16,%rsp; sub $0x20,%rsp`. |
| M-09 root debug on 16550 | **Verified, wider than the audit said** | The shipped image really did print per-guest-exception dumps (24/CPU, ~8 lines each) and TSC-write lines from VMX root with IF=0.  `DumpExceptionFault`, the RIP sampler and the illusion-stack trace are now `PcdSse42HvExitDiag`-gated (TRUE only in diagnostic builds); TSC/TSC_ADJUST and VM86 descriptor/string-I/O notices are `DEBUG_INFO`.  `PcdSse42HvHaltOnUnhandledExit` default changed to FALSE. | Windows com2 no longer carries `EXC#`/`SPSTK`; KAT rigs show `VM86GP_HALT_POLICY ... =0`. |
| F-01 NMI not one-shot | **Verified** | New `mNmiEntryInfoArmed[]`: the NMI tail arms it; the next dispatch entry clears `VMCS_CTRL_ENTRY_INTERRUPT_INFO`/`ENTRY_INSTR_LENGTH` and consumes the flag **before** any handler can arm its own event. | KAT `NMI_ENTRY_INFO_ONE_SHOT` (both cases: consumed NMI, untouched handler event). |
| F-03 VM86 string I/O drops wake-guest data | **Verified** | One predicate `Vm86StringIoForwards(GuestVm86Mode, WakeGuestMode)` used by both the REP and single-shot paths. | KAT `VM86_STRING_IO_PREDICATE` (all four flag combinations). |
| F-10 zero arena headroom | **Verified** | Budget was exactly 25 pages/CPU (16 base + 8 pool + 1 S3 park) with no spare.  Now `16+1+4+8 = 29` pages/CPU plus 70 infra pages (the extra infra page is the H-01 mailbox). | KAT `ARENA_BUDGET_ACCOUNTING`; S3 rigs arm and park. |
| F-11 iteration-only root loops | **Verified** | `LapicSendIpi` and the APIC ICR wait are TSC-bounded at ~1 ms; the S3 INIT settle at 10 ms; the two S3 park polls at 5/20 ms.  Iteration caps remain only as a broken-TSC backstop. | code review; S3 rigs still park. |

## Priority 2 / low

| ID | Disposition |
|----|-------------|
| L-01 XMM guard fail-open | **Fixed**: VMREAD failure now returns `EFI_DEVICE_ERROR` (guest `#GP`) **when `VmxOn` is true**; the synthetic KAT harness runs with VMX off and is still allowed (otherwise all 37 XMM KATs fail, as the first v48 build proved). |
| L-02 speculative second-page `#PF` | **Fixed**: a decoder rejection clears the pending fault; the real page-crossing case keeps it via `Length > Available`. |
| L-03 `VmxSyncGuestLma` / `VmxSanitizeLegacyPdpt` fail-open | **Counted and named** (first 8 per failure) rather than halting: there is no valid CR0 to recover from, and a halt was not demonstrated to be safe on every caller.  Still a fail-open policy; named as a residual. |
| L-04 MSR-list counts no readback | **Fixed**: read back all three counts, mismatch fails VMCS setup; comment corrected. |
| L-05 idempotent path comment | **Comment fixed**: the path only re-VMPTRLDs; `VmxLaunchGuestForCpu` re-runs `VmxSetupVmcsGuest` with the fresh captured state immediately before every VMLAUNCH.  Audit's implied bug was overstated. |
| L-06 APIC 8-bit ID truncation | **Fixed**: `ApicSendInitIpi`/`ApicSendSipi` refuse `DestApicId > 0xFF`. |
| L-07 RDRAND/RDSEED F2/F3 | **Fixed**: prefixes rejected (hardware `#UD`). |
| L-12 debug-ring `DataSize` >4 GiB | **Fixed**: data area capped at 1 GiB before the UINT32 mask arithmetic. |
| L-13 `PcdSse42HvShadowPaging` dead PCD | **Removed** from the DEC (it had no reader; the compile-time `SSE42HV_SHADOW_PAGING` is the real switch). |
| M-03 / F-06 drift checker debug-only | **Promoted**: the manifest and `VmxHostCheckCopySync` are compiled in every build and run at ReadyToBoot (and post-launch for the Bochs ordering).  Drift refuses the launch when seen before VMLAUNCH.  The unconditional arena-lock publish remains, documented as safe because no exit-path allocator exists. |
| M-04 crypto/DRBG | Not changed (seed quality, weak contention fallback, boot-services call in root).  Residual named. |
| M-06 interrupt queue details | Not changed (delivery-type coalescing, EOI backstop comment, entry-info valid-bit check).  Residual named. |
| L-08..L-11, L-14, L-15 | Not changed.  L-11 verified **correct and still unfixed**: `AcpiClaimPhysicalApic()` is called at `MadtX2Apic.c:716`, *after* the xAPIC-profile `return EFI_UNSUPPORTED` at :653, so the measured ATA-IRQ14 fix is inactive by default.  This **refutes audit-2 Appendix B's "FADT patch applied in both profiles"**. |

## Claims that are wrong or overstated

1. **Audit-1 H-03 (CPL3 VM86 reaches the PDPT page)**: the code gap is real
   (page outside the arena, address-preserving re-projection) but the claimed
   CPL3 reach is not: 16-bit VM86 linear addressing cannot form the ~0x3F0B8000
   linear address of the arena page.  Fixed anyway as defence in depth.
2. **Audit-2 Appendix B "FADT APIC_PHYSICAL applied in both profiles"**: false.
   The xAPIC profile returns before the only call site.  Audit-1 L-11 is right;
   audit-2's independent verification got this one wrong.
3. **Audit-1 M-09 "prints physical addresses of the image/arena/VMCS to the
   console"**: those lines are `DEBUG_INFO` and suppressed in the shipped
   `0x6` image.  The real shipping-image noise was different and worse:
   per-exception dumps and TSC lines at `DEBUG_ERROR`.
4. **Audit-1 L-04 "the comment contradicts the code"**: the "leave the counts
   at 0" sentence describes the no-lists `else` branch accurately; the missing
   readback in the `if` branch was real, the contradiction was not.
5. **Audit-1 L-05 implications**: the comment promised a guest-state re-setup
   the function does not do, but the launch path re-runs that setup immediately
   before VMLAUNCH, so no stale-VMCS bug existed - comment only.

## Accepted limits not changed

* No EPT: a guest kernel can read/write the hypervisor (audit-1 M-01,
  audit-2 F-04).  This is a compatibility shim, not a security boundary.
* MTRR/PERF pass-through reaches real silicon (F-05); documented in Msr.c.
* No VPID: every VM entry/exit flushes guest translations (F-02).
* S3 is disabled in the shipped configuration (F-08), multi-vCPU S3 remains
  explicitly unvalidated on real hardware (F-12).

## Evidence (this round)

Builds (CLANGPDB RELEASE, rc=0, 0 compiler warnings, ~60 s each):

| profile | sha256 |
|---|---|
| prod | `F9961F3C180CD81213A75BFA9DD69C7081596D96193965600D44AEFF926FE56A` |
| diag | `786772C1304E1055A0FBC64D4BB87CA6F2601F0BC7609F2085F8AD2EBD919812` |
| lin | `44F6448D0594972728D715E6EEDB408709C82A1B1DC8F74C0C4F99DDF9CB8279` |
| x2 | `2F0F8BAC5C42BDA1043B3B4B5698BCBC345459E7C73597495EFC131C72946144` |
| s3test | `7C1A37616373890FA52EAC0F435DFE8BE56878022AAB0F6E2571431BA984A41D` |
| failtest | `83F9C04E55F91FD91F0A0DFED6C7D1B4FF0C8AE595A5E4C5C3F77E1311FDE341` |

A fresh rebuild of `prod` from the committed tree reproduces exactly
`F9961F3C…FE56A`, the binary inside the Windows container
`lb_v48_win.bin` (`135E5689…EBCA`).

Rig pool `pool_20261203_144118` (3 workers, 7 jobs, 380 s wall, exit 0):

| tag | mode | result |
|---|---|---|
| v48d_kat | OVMF 2-CPU diag | KAT **150/0**, 2 CPUs, `/init`, 72k exits, COPY_SYNC 40 fields/2 CPUs |
| v48d_lin | OVMF 2-CPU lin | `smp: Brought up 1 node, 2 CPUs`; `/init` |
| v48d_x2 | OVMF 2-CPU x2 | MADT-REWRITE ARMED; 2 CPUs; `/init` |
| v48d_clov | Clover 2-CPU s3test | KAT 150/0; 2 CPUs; `/init` |
| v48d_s3c2 | Clover 2-CPU S3 | KAT 150/0; `S3 entry: 1/1 AP(s) parked (0 failures)`; `S3INIT: WAKE-OK` |
| v48d_s3c1 | Clover 1-CPU S3 | KAT 150/0; `WAKE-OK` |
| v48d_fail | OVMF 2-CPU failtest | KAT 150/0; `FAIL-CLOSED`; AP1 `leaving VMX operation (VMXOFF)`; BSP `FATAL-HALT code=0xE5` + `POST 0xE3`; no `/init` |

Windows `v48x_shell` (pristine media, 2 vCPU, 1912.9 s, exit 0):
`crash_verdict=CLEAN`, 156 distinct frames; final frame is the WinPE prompt
(`X:\Windows\System32>`, `wpeinit` completed).  Media sha256 before/after:
`55FD134B…84AD` unchanged.

Windows `v48y_kd` (KD media, 2 vCPU, `kd_cpuprobe` late sample at
t=1306.8 s):
`KeNumberProcessors=2  Group0=2  KeMaximumProcessors=2`;
`KeActiveProcessors (KAFFINITY_EX) Count=1 Size=32 bitmap0=0x3`;
cpu0/cpu1 PRCBs distinct, number 0/1, idleHalt=1;
`KiBugCheckData code=0x0` (no bugcheck); `VERDICT: installed=2 online_bitmap0=0x3`.
Media sha256 before/after: `DDC70CE8…5F13` unchanged.
Raw: `symbols\kd\v48y_kd\kdclient\cpu_probe.{txt,csv}`.

