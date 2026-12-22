# V23 audit fixes — implementation and verification

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Branch `v23-fixes`, based on `292429c` (`feat(vmx): bounded post-ExitBootServices
handoff trace`, winpe-kd's commit; the audit brief named `e22d8e4`, its parent).
Linked worktree `work\Sse42HvDxe-v23`; private build package `Sse42HvV23`;
private EFI copies `Sse42HvDxe_v23prod.efi` / `Sse42HvDxe_v23lin.efi`;
containers `lb_v23.bin` / `lb_v23s3.bin`.

Commits, in the audit's landing order:

| # | commit | subject |
|---|---|---|
| V23-1 | `efe6372` | fix(msr): pass IA32_FSB_FREQ/IA32_PLATFORM_INFO through (V23-1) |
| V23-3 | `617a33c` | fix(vm86): make the unhandled-#GP halt opt-in, default skip (V23-3) |
| V23-2 | `a65f281` | fix(vmx): observable halt sink and VM-entry-failure field/retry (V23-2) |
| V23-4 | `c9c3076` | fix(vmx): clear STI/MOV-SS blocking before NMI re-injection (V23-4) |
| V23-5 | `78d081d` | fix(vmx): apply CR0/CR4 FIXED0/FIXED1 to the live guest state (V23-5) |
| V23-6 | `613dc11` | fix(msr): ignore x2APIC INIT deassert and do not re-arm a launched AP (V23-6) |
| V23-7 | `bb51bd1` | fix(vmx): keep a cli;hlt guest halted with its ACKed vector queued (V23-7) |

Every commit's C files pass a `clang -fsyntax-only` check against the EDK2
headers with the build's `-Wall -Werror` flag set; the final tree is built as a
whole with `tools\build_efi.ps1`'s compiler/DSC flags through
`bochstest\v23_build.ps1` (private `Sse42HvV23` package).

## V23-1 — IA32_FSB_FREQ / IA32_PLATFORM_INFO pass-through

`MsrBitmapSetup()` only clears bitmap bits for `mWolfdalePassthroughMsrs[]`.
The v20 change removed 0xCE and 0xCD from `mEmulatedMsrs[]` on the (false)
statement that they were already in the pass-through list; they were in neither
table, so both stayed trapped and the generic fallback in `HandleMsrRead()`
answered 0. That is the `RDMSR 0x000000ce not in emulated table -> 0`
signature.

Before, the Core-2 part of the array was:

```
MSR_IA32_BIOS_SIGN_ID,          // 0x0000008B
MSR_IA32_MISC_ENABLE,           // 0x000001A0
...
```

After:

```
MSR_IA32_BIOS_SIGN_ID,          // 0x0000008B
MSR_IA32_MISC_ENABLE,           // 0x000001A0
MSR_CORE2_FSB_FREQ,             // 0x000000CD  IA32_FSB_FREQ
MSR_IA32_PLATFORM_INFO,         // 0x000000CE  IA32_PLATFORM_INFO
...
```

Entry-by-entry confirmation: 0xCE is the Core 2 / Yonah IA32_PLATFORM_INFO
(max non-turbo ratio in bits 15:8 - Windows' base/bus-ratio source); 0xCD is
its Core 2 companion IA32_FSB_FREQ (FSB strap in bits 2:0). 0x1AD
(IA32_TURBO_RATIO_LIMIT) and 0x64F (IA32_PERF_LIMIT_REASONS) are Nehalem+ /
Sandy Bridge+ and were deliberately NOT added: absent on Wolfdale, so a bare
access in VMX root would #GP. They still trap and answer 0 through the generic
fallback, which is the correct "no turbo / no throttling" answer.

KAT `MSR_CORE2_PASSTHROUGH` (pure bitmap test, so it is expressible even on a
host that does not model the MSRs): 0xCD/0xCE/0x1A0 must be pass-through and
0x1AD/0x64F/0x10A must stay trapped. KAT total 76 -> 77.

Note for the rig: Bochs does not implement 0xCE/0xCD and its `ignore_bad_msrs`
option defaults to 1, so a guest RDMSR of either returns 0 in the rig either
way. The rig can prove the trap was removed (the warning disappears and the
KAT passes), but the non-zero *value* is only observable on real Wolfdale
silicon. This is a property of the test host, not of the fix.

## V23-3 — VM86 unhandled-#GP halt made opt-in

New FeatureFlag `PcdSse42HvVm86GpHalt`, default **FALSE**:
`FALSE` skips the unemulated instruction, logs it (same bounded sites as the
existing dump) and resumes - the v20 behaviour; `TRUE` keeps the loud halt for
bring-up. A real #GP cannot be injected into these guests (their IDTR is the
real-mode IVT, so delivery walks 4-byte "gates", fails and recurses - measured
~1.6M Bochs `gate descriptor is not valid` lines with no progress), so the
bounded, logged skip is the documented fallback. The OS asymmetry is in the
PCD's DEC comment: Windows/Clover drives Int10/Int13/RTC thunks as VM86
guests, Linux's EFI stub does not.

Proof: a Clover 2-CPU run with the PCD at its default boots the Linux guest
past the thunk-driving firmware path (below). If a skip is taken, the bounded
`VM86: unhandled #GP ... skipping` line names it and the machine continues.

## V23-2 — halt observability and VM-entry-failure retry

(a) Sink: `VmxFatalSink()` writes a failure-class byte to the architectural
POST port 0x80 (0xDE VM-entry failure, 0xDF MSR-load failure, 0xAD VMRESUME
failure, 0xE1-E3 dispatcher precondition, 0xEE generic) and prints one
always-on machine-readable line
`[Sse42Hv] FATAL-HALT: code=.. reason=.. field=.. (POST 0x80)`.
The trampoline's single `.Lhalt` label reads the C-set `gVmxHaltPost` and
writes the same port for the asm-only failure paths (default 0xEE), and
`VmxHostFatalException` writes 0xEF.

(b) VM-entry failure (exit reasons 33/34): before halting the dispatcher prints
`[Sse42Hv] VM-entry failure: reason=<n> (<class>) field=<code>
instr_error=0x.. entry_info=0x.. qual=0x.. msr=0x.. rip=0x..` and clears a
stale `VMCS_CTRL_ENTRY_INTERRUPT_INFO`/entry-instruction-length and retries the
entry once per CPU. `VmxEntryFailureField()` derives the field class:
1 entry-interruption information, 2 activity/interruptibility, 3 CR0 fixed
mask, 4 CR4 fixed mask, 5 IA-32e control vs EFER.LMA, 6 64-bit RIP/RSP in a
non-64-bit entry, 7 unclassified, 15 MSR-load (reason 34; qualification names
the MSR). A second failure halts through the same sink.

## V23-4 — NMI re-injection vs STI/MOV-SS blocking

Before re-injecting vector 2 through the entry-interruption field, clear guest
interruptibility bits 0:1 (the STI/MOV-SS shadow the HLT path already clears).
VM entry otherwise rejects the NMI injection; bit 3 (NMI blocking) is
architectural state and is left alone.

## V23-5 — CR0/CR4 FIXED0/FIXED1 on the live guest state

The CR0 and CR4 write paths now apply `(Value | Fixed0) & Fixed1` from MSRs
0x486/0x487/0x488/0x489 to `VMCS_GUEST_CR0`/`VMCS_GUEST_CR4` only. The read
shadow keeps the guest's own view (the PG=0/PAE=0 illusion). This turns a
guest value that is legal in the shadow but not in the live state from a
reason-33 entry failure into a defined guest state, and keeps an
advertised-but-unsupported live bit from failing the entry.

## V23-6 — x2APIC INIT deassert / re-INIT of a launched AP

The INIT branch gates the `state -> 1` exchange on `level (ICR bit 14) == 1`
and `OldState != 3`. An INIT deassert is not an event, and a re-INIT of an AP
this driver already launched no longer re-arms it, so a following SIPI cannot
claim `1 -> 2` and launch it a second time. S3 resume is unaffected:
`S3Resume.c` resets `ApState` to 0 on the wake path.

## V23-7 — cli;hlt parking vs the S3 retire fix

`GuestCanAcceptInterrupt` gained an `Ex()` variant that can ignore only the
STI/MOV-SS shadow bits (SMI blocking always applies). At a HLT exit with an
ACKed vector queued:

* shadow-only blocking: the shadow has just expired at the HLT boundary
  (HLT was the instruction it protected, IF=1), so clear bits 0:1 and inject
  the vector there. The S3 deadlock is avoided (the vector is delivered), and
  the HLT is no longer retired;
* IF=0 / VIP / SMI blocking (lasting): keep the HLT activity state with the
  vector queued, retire the HLT instruction itself (it completed), leave window
  and halt exiting armed, and deliver when the CPU is next runnable - the real
  `cli; hlt` shape Windows AP trampolines use;
* SMI blocking or a VM86 guest (HLT activity state is illegal with SS.DPL != 0):
  keep the pre-v23 retire-and-run fallback, bounded-logged.

This keeps the S3 1-CPU `WAKE-OK` case (the first bullet) while removing the
fall-through that made a parked `cli; hlt` guest execute the next instruction.

## Verification (final)

Private package `Sse42HvV23`; `Sse42HvDxe_v23prod.efi` (`LinuxDropIoApic=FALSE`)
and `Sse42HvDxe_v23lin.efi` (`LinuxDropIoApic=TRUE`) built from the clean
`v23-fixes` tip in 118.7 s.  All other PCDs at their committed defaults
(`ForceX2ApicPlatform`/`KvmCompat`/`CpuGateFault` FALSE/0, `TestTriggerS3`
FALSE).  Container hashes re-checked immediately before every run.

### Tip (bb51bd1) — private rigs

| rig | wall / exit | result |
|---|---|---|
| OVMF 2 CPU, `lb_v23.bin` | 105.4 s / `exit -1` (marker stop) | `/init`; `smp: Brought up 1 node, 2 CPUs`; `x2apic: enabled by BIOS` + `physical x2apic`; `S3 ARMED`; KAT **77/0**; VM-entry failures 0; triple faults 0; resets 0; `check_CR0` 0; gate flood 0; panic 0 |
| Clover 2 CPU, `lb_v23.bin` | 135.0 s / `exit -1` (marker stop) | `/init`; `smp: Brought up 1 node, 2 CPUs`; `S3 ARMED`; KAT **77/0**; 640 VM86 thunk entries (`thunk:` lines, Int10/RTC path) all completed; VM-entry failures 0; resets 0; `check_CR0` 0; gate flood 0; panic 0 |
| Clover 1 CPU S3, `lb_v23s3.bin`, `bc_p_clover1.txt` | 131.2 s / `exit -1` (marker stop) | `S3INIT: WAKE-OK (suspend returned 0x3)`; 1 CPU; MADT 1 type-9; `S3 ARMED`; KAT **77/0**; `HLT/MWAIT: delivered queued vector` (the V23-7 shadow-only delivery at the HLT boundary — the pre-v23 b4 log has no such line and used the retire fallback); VM-entry failures 0; resets 0; `check_CR0` 0; gate flood 0; panic 0 |

### Every commit — both production rigs

Protocol: checkout the commit in the linked worktree, build the Linux-rig EFI
in the private package, wrap it in a private container, run OVMF 2-CPU and
Clover 2-CPU to `/init`.  `KATpass/KATfail` are the `[KAT] PASS/FAIL` counts,
`vmefail` the `VM-entry failure:` count, `resets` the Bochs `resetting` count,
`cr0`/`gate` the `check_CR0` / invalid-gate counts.  Every OVMF log also had
the x2APIC lines and every Clover log `S3 ARMED` (spot-checked).

| commit | EFI sha256 (first 16) | OVMF `/init` / KAT / vmefail / resets / cr0 | Clover `/init` / KAT / vmefail / resets / cr0 / gate |
|---|---|---|---|
| efe6372 (V23-1) | `40682CFB447626BD` | 1 / 77-0 / 0 / 0 / 0 | 1 / 77-0 / 0 / 0 / 0 / 0 |
| 617a33c (V23-3) | `F9C9B7D856A5B586` | 1 / 77-0 / 0 / 0 / 0 | 1 / 77-0 / 0 / 0 / 0 / 0 |
| a65f281 (V23-2) | `21EB37867754F917` | 1 / 77-0 / 0 / 0 / 0 | 1 / 77-0 / 0 / 0 / 0 / 0 |
| c9c3076 (V23-4) | `B67E499F08E5D53F` | 1 / 77-0 / 0 / 0 / 0 | 1 / 77-0 / 0 / 0 / 0 / 0 |
| 78d081d (V23-5) | `ED671BD89E07813F` | 1 / 77-0 / 0 / 0 / 0 | 1 / 77-0 / 0 / 0 / 0 / 0 |
| 613dc11 (V23-6) | `0F02E410934534D4` | 1 / 77-0 / 0 / 0 / 0 | 1 / 77-0 / 0 / 0 / 0 / 0 |
| bb51bd1 (V23-7) | `26AF5BF537428D71` | 1 / 77-0 / 0 / 0 / 0 | 1 / 77-0 / 0 / 0 / 0 / 0 |

The last commit's EFI/container hashes are identical to the tip artifacts
below, so the per-commit matrix ends on exactly the artifact that was S3-tested.

### Artifacts

| file | size | sha256 |
|---|---|---|
| `bochstest\Sse42HvDxe_v23prod.efi` (production, `LinuxDropIoApic=FALSE`) | 283,936 B | `9700FDCD60BB4FFEF53FCEF8E2F5BDAA669D1166F40F5F325564F886EA866919` |
| `bochstest\Sse42HvDxe_v23lin.efi` (Linux rig, `LinuxDropIoApic=TRUE`) | 283,936 B | `26AF5BF537428D71D6F885971CDF774484976DB2EB70614F2FE5011955E73CF5` |
| `bochstest\lb_v23.bin` (normal-boot container) | 34,982,192 B | `AF2F90E6D5A4FCB8786E0F41EDD130E7D61EF1FF8C606A1B8A16109201134E24` |
| `bochstest\lb_v23s3.bin` (S3 container) | 34,984,205 B | `C10588AD03070033AEB7D20B1C6E4A8FCFDD7DC909AFDBC129D4FA336B3616E1` |

KAT total: **77** (was 76; +1 = `MSR_CORE2_PASSTHROUGH`).

### What the rigs can and cannot prove

* V23-1: the trap removal is proven by KAT (all runs) and by the code; Bochs
  does not model 0xCD/0xCE and its `ignore_bad_msrs` default answers 0, so a
  non-zero *value* can only be observed on real Wolfdale silicon.  No
  `RDMSR ... not in emulated table` line for 0xCE/0xCD remains (the remaining
  warning is DEBUG_WARN and filtered by the DSC's ERROR|INFO mask anyway).
* V23-3: a clean boot reaches the unhandled-#GP branch zero times (the same
  measurement v20 recorded), so the branch is not triggered on the rig.  What
  the runs prove is that the thunk-driving Clover boot (640 VM86 thunk entries)
  completes with the PCD at its default; the policy itself is the two-line
  PCD branch in the handler.  The loud halt remains available with
  `PcdSse42HvVm86GpHalt=TRUE`.
* V23-2: the sink/retry code is on the failure path only; a green boot takes
  none of it (0 `FATAL-HALT`, 0 `VM-entry failure`).  The output format and the
  asm POST-port path are the ones documented above.
* V23-4..7: exercised as far as the workloads reach them.  V23-7's new
  HLT-boundary delivery is directly visible in the 1-CPU S3 run (and the S3
  `WAKE-OK` survives it); V23-5 is exercised by every guest CR0/CR4 write and
  by the S3 wake chain; V23-6 by the 2-CPU INIT-SIPI-SIPI bring-up.  V23-4's
  NMI-blocked case needs an NMI at an STI/MOV-SS boundary and is not naturally
  reachable in these runs.


