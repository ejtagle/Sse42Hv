# v49 audit round — adjudication and fixes

> **Historical record.** This document records the state of the project as of revision V49 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Subject: `Sse42Hv_Audit_Report.md` (v0.25.10, 2026-12-03), master `ce965c9`.
Branch: `v49-audit-cpuid-xsetbv` (`work\Sse42HvDxe-v49`).
Private build package: `edkenv\edk2\Sse42HvV49`, `tools\build_v49.ps1`
(workspace `tools\`, not tracked in the repo — the known provenance gap).

Every claim was checked against the code before it was changed.  Three of the
audit's mechanisms are refuted below (§3.3, §3.9, §3.11/§3.15) and two were
reachable only on non-target hosts (§3.1, §3.2); the fixes are kept where they
are correct defence or remove a real latent hazard.  §4.1–§4.5 were confirmed
and deliberately **not** changed.

## Priority: High

| ID | Verdict | Fix | KAT that pins it |
|----|---------|-----|------------------|
| 3.1 `HandleCpuid` advances RIP on failure | **Code verified; reachability refuted.** `CpuidHandle()` has exactly one `return EFI_SUCCESS` (Cpuid.c) — the host CPUID it starts from cannot fail, so the advancing block was dead code on this tree, not an active guest-visible bug. It was still the wrong failure policy and would have skipped the instruction if a future leaf handler added an error return. | On error: `DEBUG_ERROR`, arm #UD (valid, hardware exception, vector 6, no error code), **RIP unchanged**, resume. `PcdSse42HvDxeHaltOnUnhandledExit` is no longer consulted here: CPUID *is* modelled; a failed emulation is not an unmodelled exit. | `CPUID_FAILURE_NO_RIP_ADVANCE` (forces `CpuidHandle` failure through `CpuidSetTestForceFailure`, calls the real `HandleCpuid`, asserts Resume + RIP 0x1000 + armed #UD). |
| 3.2 `HandleXsetbv` advances past an invalid XCR0 | **Code verified; target-host reachability refuted.** Exit reason 55 exists only on hosts with XSAVE hardware; Wolfdale/Penryn (and the Bochs CPU model) take `#UD` for XSETBV, which the #UD emulator path already handled correctly. On such a host the old code told the guest a state component was enabled that `XsaveXsetbvCore` had refused. | `return VmxInjectGuestGp0()` on any failure — #GP(0), RIP unchanged, XCR0 unchanged (the core validates before it stores). | `XSETBV_EXIT_NO_RIP_ADVANCE` (three rejections: unsupported bit 2, bit 0 clear, non-zero selector; asserts Resume + RIP + XCR0 + armed #GP(0) with error code). |

## Medium

| ID | Verdict | Fix | Test |
|----|---------|-----|------|
| 3.3 XSAVE-family failure paths | **Refuted as stated.** The #UD emulation dispatch already converts `EFI_DEVICE_ERROR` to #GP(0) with RIP unadvanced (VmxExit.c, "recognized but rejected" branch) and `EMULATOR_STATUS_NM` to #NM with RIP unadvanced; the batch path rolls back and lets the guest execute the instruction natively. The audit's *KAT* observation was correct: no KAT pinned RIP for the rejected-XCR0/XRSTOR cases. | No behaviour change. Added RIP assertions to the existing bad-bit / bit-0-clear / XRSTOR-reserved-MXCSR paths, and two new KATs at handler level (3.1/3.2). `XSAVE` with `CR0.TS` already asserted RIP (`GUARD_XSAVE_TS`). | `XSAVE_XCR0_CONTRACT` (now includes XSETBV(0x7) + RIP), `XSAVE_XRSTOR_MXCSR` (+ RIP), `GUARD_XSAVE_TS`, `XSETBV_EXIT_NO_RIP_ADVANCE`. |
| 3.4 `ApicMsrRead` maps `EFI_UNSUPPORTED` to 0 | **Line verified; path unreachable.** `ApicIsX2ApicMsr()` is exactly `ApicMsrRead()`'s accept predicate (`ApicMsrToOffset`), so the filter cannot pass a register the reader rejects; the old `ApicValue = 0` branch was dead. | `EFI_UNSUPPORTED` → `VmxInjectGuestGp0()` with RIP unadvanced (absent-silicon answer). `EFI_DEVICE_ERROR` (present but the forwarded MMIO read failed) keeps the coherent 0 and now logs. Comment names the register-table contract a future x2APIC addition must honour. | Not directly KAT-able (needs a register the filter accepts and the model rejects); covered by code review + the existing APIC self-test. |
| 3.5 ICR destination truncated to 8 bits | **Readback half verified.** The real LAPIC is xAPIC and its ICR high byte is 8 bits, so `ApicMsrRead(0x830)` truncated a 32-bit x2APIC destination. The delivery half was already safe: `ApicIcrTargetMask` compares the full 32-bit destination against the 8-bit virtual IDs (no alias), and `ApicSendIcrPhysical` refuses `DestApicId > 0xFF`. | Per-CPU 64-bit `mGuestIcr[]` shadow, recorded on every guest ICR write and returned on read with the read-only delivery-status bit clear (delivery is synchronous). This also makes shorthand/logical readback faithful instead of showing the re-issued physical command. | APIC self-test still passes; `KatApicSelfIpi*` unchanged. The >0xFF readback is now explicit: no truncation. |
| 3.6 `Sse42HvAcpiSelfTest` leaks `mRenameS3` | **Verified** (set TRUE at entry, restored only on the last success path; four early returns leak it, and the entry scan runs after the self-test). | Removed the global entirely. `ScanSleepAml` takes a `BOOLEAN Rename` parameter: entry scan FALSE, policy pass TRUE, self-test pass 1 TRUE / pass 2 FALSE. A test can no longer change live behaviour on failure. | The scanner self-test itself (both calls now explicit), plus `ACPI_SCAN_PER_PASS`. |
| 3.7 `RenamedS3`/`mS3FoundTotal` dead comparison | **Verified.** The policy pass compared its own renamed count with `mS3FoundTotal` (whole boot, including the parse-only entry scan): it could only fire after an earlier rename (e.g. the 3.6 leak) and could never prove a missed rename. | Per-pass accounting: sum `S3Found` and `RenamedS3` from the same policy loop and compare those; the diagnostic now reports both numbers. | `ACPI_SCAN_PER_PASS` (real scanner: rename pass 4/4, second rename pass 0/0). |

## Low

| ID | Verdict | Disposition |
|----|---------|-------------|
| 3.8 non-atomic `InitAckCount` | Verified (a plain `++`), though it has no reader today — a write-only statistic. | Fixed with `InterlockedIncrement`. |
| 3.9 `MsrIsPlausiblyPresent` 0x480–0x48C | **Partly refuted.** 0x48B/0x48C are in the *pass-through* bitmap list, so a guest probe does not trap and does not cost a root #GP — it executes natively and gets the hardware's own #GP on a part that lacks the MSR. The suggested `IA32_VMX_BASIC[55]` gate is the TRUE_* gate, not theirs. | Presence list fixed with the SDM's rules: 0x48B iff `IA32_VMX_PROCBASED_CTLS[31]`; 0x48C iff 0x48B exists and its EPT bit is set. Bitmap deliberately unchanged (pass-through is the bare-metal answer for both present and absent). |
| 3.10 CR4 FIXED0/1 masking vs #GP | Verified as a deviation, **not changed**. The mask is load-bearing for the virtualized `CR4.OSXSAVE`: CPUID advertises XSAVE/OSXSAVE while the real Wolfdale `CR4_FIXED1[18]` is 0, so OSXSAVE must be accepted into the read shadow and dropped from the live field. CPUID advertises no other fixed-set conflict; a non-conforming guest gets a silent merge instead of #GP, which is unobservable to conforming software. | Documented at the masking site. |
| 3.11 `DumpGuestStateOnEntryFailure` raw CR3/PDPT walk | **Fault claim refuted.** The root identity map covers all 64 GiB with present 2 MiB pages and CR3 is range-checked to MAXPHYADDR on every guest write, so the raw read cannot take a root #PF; reading a device-window page has side effects but is not a fault. | Hardened anyway: the dump uses `VmxHostReadGuestPhysical` (the documented accessor) and prints 0 if it refuses. Residual: a CR3 pointing into an MMIO aperture is still read (bounded, four qwords, on an already-fatal path) — named, not hidden. |
| 3.12 SIB in the far-indirect jump | Verified; **dead code** — the whole software interpreter is compiled out at `SSE42HV_SIPI_VM86 = 1` (Sipi.c `#if !SSE42HV_SIPI_VM86`). Refusal is fail-closed. | Comment only: the opcode gap, why it is unreachable, and what a future re-enable needs. |
| 3.13 `SipiIsHostAddrSafe` 10 MiB cap | Verified (`SIPI_HOST_RAM_HIGH_END = 0xA00000`); same dead interpreter. | Comment only: mark it a conservative margin for the non-shipped interpreter and require re-derivation from the UEFI memory map if that path is re-enabled. Raising the constant alone would reintroduce writes into firmware/MMIO. |
| 3.14 `HandleStringIo` loses the in-flight element | Confirmed: the device access happens before the guest-memory store; on a fault the element is lost while RCX/RSI/RDI/RIP are untouched, which is the SDM's fault-like INS/OUTS semantic. | No change (do not "fix" into a double-read). |
| 3.15 `VmxCompatRepairBootServices` stuck at 3 | **Refuted.** A fault in the copy cannot strand state 3 while the machine runs: this code runs in VMX root on the identity map, the destination is a firmware table pointer below 4 GiB, the source is the driver's BSS, and a root #PF never returns (halt, POST 0xE2). There is no recoverable-fault outcome to roll back. | Documented in the election comment, with the rule for a future change that makes the copy fault recoverably. |
| 3.16 relocated fetch-cache pointer | Confirmed already handled: `VmxFetchCacheStats` resolves every counter through `VmxHostGetRelocatedSymbol`, and the setters' pre-relocation no-op contract is stated. | No change. |
| 3.17a leaf-7 VAES/VPCLMUL/GFNI/VNNI/BITALG | Confirmed harmless (all zero on the target; AVX/AVX-512 are hidden). | Comment + defence in depth: explicitly clear CPUID.1 AVX (bit 28) and AVX512F (bit 16) so a future host cannot advertise a register file XSETBV rejects. Leaf-7 comment explains why GFNI's legacy-SSE forms are deliberately not masked. |
| 3.17b stale EBS comments | Verified. | Both comment blocks corrected (no deferred launch exists; the callback only does EBS bookkeeping). |
| 3.17c CPUID.1 log noise | Confirmed verbose-gated. | No change. |
| 3.17d `ApicSelfTest` TPR restore unchecked | Verified. | Write is checked and read back; mismatch increments `Fails` and logs. |
| 3.17e APIC ID compare uses CPUID EBX[31:24] | Confirmed 8-bit assumption; unreachable — `VmxInitApicIdMap` refuses `Id > 0xFF` (DxeMain.c), so the model never has a >255 ID. | No change; documented. |
| 3.17f self-test never refuses launch | Confirmed intentional (scanner is diagnostics-grade, failure is loud, `S3Enable` defaults FALSE). | No change. |
| 3.17g duplicate tentative definition | Verified (`mKatMem32` twice). | Duplicate removed. |
| 3.17h MSR read/write policy asymmetry | Confirmed deliberate (thermal block read+write allowed, 0x17 read-only). | No change. |

## Non-defects (§4) — confirmed, not changed

* **4.1** `mGuestCr2PerCpu[VmxExitCpuIndex ()]`: confirmed. `VmxExitCpuIndex()`
  checks `>= SSE42HV_MAX_VCPU`, logs and `CpuDeadLoop()`s before returning, so
  the index is never 64; the emulator-fault neighbour deliberately bounds-checks
  and halts instead, which is the right shape for an `EXIT_ACTION` path.
* **4.2** `HandleCrAccess` fall-through: confirmed. The masks are
  `CR0 PE|PG|CD|NW` and `CR4 OSXSAVE|VMXE`; reads are served by the read
  shadows, and every write that exits has already changed a masked bit, which
  the CR0/CR3/CR4/CR8 handlers consume before the defensive default.
* **4.3** `HandleInit` "INIT is a no-op": confirmed. The branch is on
  `gVmxHostBlock.VmxMiscWaitForSipiSupported` (cached from
  `IA32_VMX_MISC[8]`), with an HLT-park fallback when the bit is clear; the V31
  comment is accurate.
* **4.4** unknown-MSR `#GP` design: confirmed. `MsrUnknownGp()` is the default,
  the deviation allowlist covers `0x17` (read only) and `0x19A–0x19D`
  (read/write), and `KatMsrDeviationAllowlist` pins `0x140`/`0x345` as still
  faulting.
* **4.5** unguarded shifts: accepted after spot-checking `SipiShiftValue` and
  the emulator shift sites; every count is masked at the point of use, as the
  audit states.  (The audit says it checked twice; this round did not redo the
  full sweep.)

## Evidence

Builds (CLANGPDB RELEASE, rc=0, 0 compiler warnings):

| profile | sha256 |
|---|---|
| prod | `C467875EB86CF6120DD48BDF23B0F68F1392FE44C31D8C7CB912F6A1AB5CA46A` |
| lin | `5E3C5D6EAF92FAAC609F6209640EC3A144C69B133B0457F0B6BFCC92BDBA0ACC` |
| diag | `4785437324E05E8AEDF05FF94F65DEB984D02D1ED66ECDE4D5F2BE905D660D8C` |
| s3test | `96E412D4AA5CFE46406A89B239C386F89FCCEEAE130996093516FA2E6366D865` |
| x2 | `0B5F5A0ECACEB8586F2EC3DBB9743E0B6C333B56F4535C2BEC5CD3BB76A4F2DD` |

Containers (repacked with the final EFIs; the Linux kernel payload is the
known-good one from the v48 lin container — see the asset-drift note below):

| container | sha256 |
|---|---|
| `lb_v49_kat.bin` (diag) | `9C9AD90B10CE31D78508F53DB7625F2B9C3BFB13DBE8310D335D38956CA9DB48` |
| `lb_v49_lin.bin` | `BB763A9520A9855087AC10097022D915B7139A106482DFB09B67C2E295D46738` |
| `lb_v49_x2.bin` | `775590F11A33C8BFFB3AEB8E81925883FC6EA0AB34496AC44698FADD58F9AC74` |
| `lb_v49_s3.bin` (s3test) | `4B4D81F4AC003C927F2E7613B8EEC78B5A317D3EA3A1902E734F916C4D704E12` |
| `lb_v49_win.bin` (prod) | `215B801329832D4F43EEB590B89E45F36CEE880D68AD34302D831861865DFAF3` |

Linux rig pool `v49p_b` (6 jobs, MaxWorkers 2, pool wall **453.9 s**, all exit
code 0, contended by design; evidence `symbols\kd\v49p_b` and per-tag dirs):

| tag | mode | exit | wall | guest markers |
|---|---|---|---|---|
| v49b_kat | OVMF 2-CPU diag | 0 | 125.0 s | KAT **153/0** (incl. the three new KATs), 2 logical CPUs, `/init`, 72k exits, COPY_SYNC 40 fields/2 CPUs |
| v49b_lin | OVMF 2-CPU lin | 0 | 110.6 s | `smp: Brought up 1 node, 2 CPUs`, `/init` |
| v49b_x2 | OVMF 2-CPU x2 | 0 | 104.9 s | `MADT-REWRITE: ARMED profile=x2apic`, 2 CPUs, `/init` |
| v49b_clov | Clover 2-CPU /init | 0 | 164.1 s | KAT 153/0, 2 CPUs, `/init` |
| v49b_s3c2 | Clover 2-CPU S3 | 0 | 169.1 s | KAT 153/0, `S3 entry: 1/1 AP(s) parked (0 failures)`, `cpu1/online = [1`, `CPU1 is up`, `S3INIT: WAKE-OK` |
| v49b_s3c1 | Clover 1-CPU S3 | 0 | 162.2 s | KAT 153/0, `S3INIT: WAKE-OK` |

Windows pair `v49w_c` (shell + KD cpuprobe, MaxWorkers 2; pristine and KD
media opened volatile, both unchanged):

| tag | result |
|---|---|
| v49c_shell | exit 0, **1500.1 s**, crash_verdict **CLEAN**, 128 distinct frames, final frame is the WinPE prompt after `wpeinit`; pristine media sha256 before/after `55FD134B05B36B58EFBD92AEE5C46884C8DD545551E5238DB83AAE0AAB7884AD` (unchanged); container unchanged; **0 `MSR-UNKNOWN-GP`, 0 NMI** in com2. The driver's own com2 shows the guest under VMX: `exit-summary why=ebs total=84494 ... cpu-exits 0=84443 1=51 fetchcache=on`, `host stacks ... 2 slot(s)`, and `CPU1: SIPI ... -> launch` + `AP HLT watch RETIRED`. |
| v49c_kd | KD media `DDC70CE8…5F13`; late attach (`kdLate=1200`) replied at t=1344.2 s — **budget must exceed ~1450 s**; sample: `KeNumberProcessors=2 Group0=2 KeMaximumProcessors=2`, `KeActiveProcessors Count=1 Size=32 bitmap0=0x3`, cpu0/cpu1 PRCBs number 0/1, idleHalt=1, clock interrupts 12809/12809, `KiBugCheckData code=0x0`; `VERDICT: installed=2 online_bitmap0=0x3`; com2 `exit-summary why=ebs total=84469 ... cpu-exits 0=84418 1=51 fetchcache=on`. The instance reports exit=3 because the Bochs process was stopped deliberately right after the sample was written (the wrapper's post-run bookkeeping for that instance is therefore absent; `symbols\kd\v49c_kd\kdclient\cpu_probe.{txt,csv,json}` and `com2_v49c_kd.out` are the evidence). |

Notes for the Windows evidence:

* The shipped `prod` profile prints only `DEBUG_ERROR`, so the KAT PASS lines
  are suppressed; the guest launching through ExitBootServices is the proof the
  KAT gate passed (a failed KAT returns `EFI_DEVICE_ERROR` and the driver
  refuses to launch).
* The four `DEBUG_ERROR` lines at boot (`CPUID emulation failed … injecting
  #UD`, three `XSETBV rejected … #GP`) are the new boot KATs deliberately
  exercising the two fixed failure paths.  They are expected, bounded (one
  each), and are not guest faults.  They are worth knowing about when grepping
  a production log.
* The shell-side `set N` / `NUMBER_OF_PROCESSORS` capture did **not** work: the
  instrumented `bochs.exe` opens `key_<tag>.txt` once at startup ("remote
  control active … keys=…") and never consumes later appends, so the injected
  keys sat in the file (276 B in the evidence) and never reached the guest
  console.  The kernel-authoritative KD probe (`KeNumberProcessors=2`,
  `KeActiveProcessors bitmap0=0x3`) is the processor evidence; the env var is
  the same kernel count and was not separately captured.  Named as a rig
  limitation, not a driver result.

A pre-fix pool (`v49p_a`) is retained under `symbols\kd\v49p_a` and the
per-tag dirs: it caught a bug in the *new KAT predicate*
(`VmxTestEntryInfoMatches` compared a 3-bit type field with the shifted
constant), KAT summary 151/2, and the driver correctly refused to launch
(`BdsDxe: No bootable option`).  That run is proof that the KAT gates the
launch, not verification evidence for this round.

## Shared-asset drift (found while preparing this round)

`bochstest\par\lb_v48_kat.bin` no longer matches its own v48 evidence:
`symbols\kd\v48d_kat\RESULT.json` records
`container_sha256=DB99260C…2387D6`, the file on disk is `129599D4…6199`, and a
re-run of the v48 diag EFI against it fails with "ZSTD-compressed data is
corrupt" after KAT 150/0.  The other four v48 containers match their recorded
hashes exactly (`lb_v48_lin` F2605BAC…, `lb_v48_x2` 623BC588…, `lb_v48_s3`
94755E21…, `lb_v48_win` 135E5689…).  `lb_v49_kat.bin` was therefore built from
the known-good `lb_v48_lin.bin` kernel + the v49 diag EFI, not from the drifted
kat asset.  This is an evidence-asset problem, not a driver regression; it is
worth recording because v48's kat evidence no longer reproduces bit-for-bit.

