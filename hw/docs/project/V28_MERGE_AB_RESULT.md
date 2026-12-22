# V28: three-branch merge + Phase-2 A/B verdict

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-11-30 (evening, America/Buenos_Aires).  Repo `work\Sse42HvDxe`.
Final refs: `v28-merge` == `master` == `f45782f`, tree
`dff1f926c2b92326c5748f3a3fa3753a04decb12`, worktree clean.  `master` was
fast-forwarded from `775916b` to the merged tip (no history rewrite).

Builds for every rig used **private package `edkenv\edk2\Sse42HvMerge`**
(a fresh copy of the shared package's build infrastructure, with every driver
source overlaid from the repo worktree by `bochstest\merge_build.ps1`).  The
shared `edkenv\edk2\Sse42Hv` package was resynced from the final tree only for
the canonical `tools\build_efi.ps1` artifact (verified: 0 source diffs).

## 1. Merge

| # | branch | tip | merge commit | parents |
|---|---|---|---|---|
| 1 | `pending-audit` | `b4929c5` | `05fa9c5` | `fba0f59` + `b4929c5` |
| 2 | `v26-fixes` | `aa924c2` | `327f568` | `05fa9c5` + `aa924c2` |
| 3 | `v27-audit-fix` | `8838e64` | `f45782f` | `327f568` + `8838e64` |

Facts that differ from the brief:
- `pending-audit` carries **9** commits, not 11.
- `v26-fixes` is based on **`2a6b1d1`**, one commit *before* `fba0f59` - not on
  `fba0f59`.  This was the load-bearing semantic overlap (see below).
- All three merges were **textually clean** (git `ort` auto-merged
  `Apic.c`/`DxeMain.c`/`VmxExit.c`/`Internal.h`); the risk was semantic.  Each
  overlapping function was hand-read in the merged tree before building, and
  the audit is recorded in every merge commit message.

Merge 1 is a tree-identical integration (`git rev-parse HEAD^{tree}` ==
`b4929c5^{tree}`).  Merge 2 keeps fba0f59's `ApicLockX2ApicPlatform()` gate
together with v26's `ApicDeliverIcr()`/self-IPI path and the XSAVE fixes; merge
3 keeps v27's PDPTE upper bound/report separate from pending's INIT/VM86/retry
changes.

### Per-merge rig results (private package, committed defaults)

Defaults on every run: `ForceX2Apic=FALSE`, `LinuxDropIoApic=FALSE`,
`TestTriggerS3=FALSE`, `KvmCompat=FALSE`, `CpuGateFault=0`.
Every run's wall time + exit code is in `bochstest\run_p_*.meta.txt`; captures
were copied to `symbols\kd\m1*`, `m2*`, `m3*` immediately.

| merge | EFI sha256 (first 8) | rig | wall | exit | result |
|---|---|---|---|---|---|
| 1 | `A4F22C03` | OVMF 2 CPU | 91.4 s | -1 (marker) | `/init`; **1 CPU** (`CPU1 failed to report alive state`); KAT 80/0; `S3 ARMED`; 0 resets/VMEF/triple |
| 1 | | Clover 2 CPU | 118.9 s | -1 (marker) | `/init`; `Brought up 1 node, 2 CPUs`; KAT 80/0; `S3 ARMED`; 0 `check_CR0`/gate/resets |
| 1 | | Clover 1 CPU S3 | 182.2 s | -1 (marker) | `S3INIT: WAKE-OK (3)`; `/init`; KAT 80/0; `S3 ARMED`; 1 suspend + 1 resume vector; 0 resets |
| 2 | `4DE498C8` | OVMF 2 CPU | 91.9 s | -1 (marker) | `/init`; **1 CPU**; KAT **86/0** (all six new KATs PASS); `S3 ARMED`; 0 resets/VMEF |
| 2 | | Clover 2 CPU | 114.1 s | -1 (marker) | `/init`; 2 CPUs; KAT 86/0; `S3 ARMED`; 0 `check_CR0`/gate/resets |
| 2 | | Clover 1 CPU S3 | 177.8 s | -1 (marker) | `WAKE-OK (3)`; `/init`; KAT 86/0; `S3 ARMED`; 1+1 vectors; 0 resets |
| 3 | `921B6417` | OVMF 2 CPU | 90.8 s | -1 (marker) | `/init`; **1 CPU**; KAT 86/0; `S3 ARMED`; 0 resets/VMEF/triple |
| 3 | | Clover 2 CPU | 120.8 s | -1 (marker) | `/init`; 2 CPUs; KAT 86/0; `S3 ARMED`; 0 `check_CR0`/gate/resets |
| 3 | | Clover 1 CPU S3 | 189.2 s | -1 (marker) | `WAKE-OK (3)`; `/init`; KAT 86/0; `S3 ARMED`; 1+1 vectors; 0 resets |

`exit -1` is `run_p.ps1` killing Bochs after the stop marker
(`budgetState = marker-stop-within-budget`), not a guest failure.  The OVMF
2-CPU/1-CPU result at merge 1 reproduces `pending-audit`'s own documented
xAPIC+OVMF+Bochs result (`docs/V26_PENDING_AUDIT_FIXES.md` 1.4), so it is not a
merge regression.  KAT total: 80 -> 86 at merge 2 (v26 added
`XSAVE_PARTIAL_X87/SSE/BOTH`, `APIC_SELF_IPI_DECODE/ROUTES`,
`XSAVE_XCR0_CONTRACT`); final KAT = **86 passed / 0 failed**.

## 2. Phase-2 A/B: `PcdSse42HvLinuxDropIoApic` on the final tree

OVMF 2-CPU Linux, same tree/commit/package (`Sse42HvMerge`), same kernel
container builder, **only** `PcdSse42HvLinuxDropIoApic` differs;
`ForceX2Apic=FALSE` in both arms.  Run order alternated arms.  Each EFI has a
`Sse42HvDxe_<tag>.pcd.txt` record; the run meta records the EFI/container
sha256 and both were re-checked immediately before and after each run.

| arm | run | ForceX2Apic | LinuxDropIoApic | EFI sha256 (first 8) | CPUs | `x2apic: enabled by BIOS` | KAT | wall |
|---|---|---|---|---|---|---|---|---|
| OFF | aboff1 | FALSE | FALSE | `921B6417` | **1** | 0 | 86/0 | 101.6 s |
| OFF | aboff2 | FALSE | FALSE | `921B6417` | **1** | 0 | 86/0 | 109.5 s |
| ON | abon1 | FALSE | TRUE | `EB2591B6` | **1** | 0 | 86/0 | 99.6 s |
| ON | abon2 | FALSE | TRUE | `EB2591B6` | **1** | 0 | 86/0 | 112.7 s |
| x2APIC (reference) | abx21 | TRUE | TRUE | `7EC8E391` | **2** | 2 | 86/0 | 110.1 s |
| x2APIC (reference) | abx22 | TRUE | TRUE | `7EC8E391` | **2** | 2 | 86/0 | 97.4 s |

All six: `/init`, `S3 ARMED`, 0 VM-entry failures, 0 triple faults, 0 resets.
The x2APIC rows are a diagnostic reference only; they are **not** the A/B and
nothing was committed with `ForceX2Apic=TRUE`.

### Verdict

- **The PCD does not change the outcome: 2/2 OFF = 1 CPU, 2/2 ON = 1 CPU.**
  Both arms ran the xAPIC profile with byte-for-byte equal MADT debug summaries
  (`MADT rewritten (xAPIC profile): 3 processor/NMI ... 3 other ... length
  0x62`), no locked-mode / IO-APIC-policy line, exit-reason histogram without
  reason 4, one `INIT exit: CPU1 state=0 waitSipi=0`, and
  `CPU1 failed to report alive state`.  The "inert in the xAPIC profile" claim
  is **correct**; every use in `MadtX2Apic.c` is behind
  `X2Apic`/`ApicX2ApicPlatformLocked()` and `ApicLockX2ApicPlatform()` is
  gated by `PcdSse42HvForceX2ApicPlatform` (fba0f59).
- **The earlier 2-CPU result attributed to `LinuxDropIoApic=TRUE` was not the
  PCD.**  The only configuration in this repo that produces OVMF 2 CPUs is the
  x2APIC profile (2/2 here): the guest's INIT/SIPI are trapped MSR writes
  (`IPI: ICR=... mode=5`, `SIPI ... suppressed ... sender-side launch`), the AP
  takes a reason-4 exit (reason 4 = 1) and the driver launches it.  The
  `v26-fixes` branch predates fba0f59's gate: its own "`ForceX2Apic=FALSE`"
  build logged `x2apic: enabled by BIOS, switching to x2apic ops` and had
  reason 4 = 1 on OVMF.  A build labelled `LinuxDropIoApic=TRUE,
  ForceX2Apic=FALSE` from that tree was the x2APIC profile in disguise; this
  is the package/profile attribution error, not evidence about the PCD.
- **The 1-CPU result is not a flake.**  7/7 OVMF xAPIC runs (merge 1/2/3 +
  A/B OFF x2 + A/B ON x2) produced 1 CPU.  Linux's INIT then SIPI ~203 ns
  apart, Bochs `deliver_SIPI` acting only in `WAIT_FOR_SIPI`, and the
  firmware-started AP being HLT/state 0 is a real mechanism, but on this rig
  and tree it is lost **deterministically**, not randomly.  Document it as the
  Bochs SIPI-model limitation that makes the default xAPIC profile lose CPU1
  on OVMF Linux, and as a *timing-sensitive* model in general (a host slow
  enough for the AP to reach `WAIT_FOR_SIPI` before the SIPI would start it),
  not as a flake in the measured repeats.
- The committed defaults stay `ForceX2Apic=FALSE`, `LinuxDropIoApic=FALSE`.
  No PCD was changed to paper over the 1-CPU result.

## 3. Final artifacts (sha256)

| file | bytes | sha256 |
|---|---|---|
| `out\Sse42HvDxe_RELEASE.efi` (canonical, shared `Sse42Hv`, resynced) | 297,632 | `49928604298868C6EC8E07AF81C9BB77F57D4A07EB5C589AAC29D24028778E5E` |
| `bochstest\Sse42HvDxe_m3prod.efi` (rig-tested production/defaults) | 297,632 | `921B6417C882C420F7C905AEBD8E548ACE731EAB23793E735943E10069B018A6` |
| `bochstest\lb_m3.bin` (2-CPU Linux container) | 34,995,888 | `384ABE18A91D4D1A9A1E217C083E7D6B558AC20A790BA50CA9AB2EAEECA8976B` |
| `bochstest\lb_m3s3.bin` (S3 container) | 34,997,901 | `15A575D517F939A83AC2119DF263DE648DB4B8DE087FA6DBECCCCCFD6D700B43` |
| `Sse42HvDxe_abon.efi` (Linux A/B ON: `LinuxDropIoApic=TRUE`) | 297,632 | `EB2591B6750302C8621E67BB25BDADD4524587D0F4D6393F20637D7F506EEAA0` |
| `lb_abon.bin` | 34,995,888 | `C979FD1765D6E58F24B8702C18068BB3D5D2C661C06BB345DB86505F8B61F7DE` |
| `Sse42HvDxe_abx2.efi` (Linux x2APIC profile, diagnostic) | 297,632 | `7EC8E391036ABCCDC612CABB99604A5411D926304293BC0C60DD187F880CAC16` |
| `lb_abx2.bin` | 34,995,888 | `C0A943FDC33DED6BEFFE5F7EDEAE423FFA28380EB1342011503D50B164713C3D` |

`Sse42HvDxe_aboff.efi` is byte-identical to `Sse42HvDxe_m3prod.efi`
(`921B6417...`); `lb_aboff.bin` is byte-identical to `lb_m3.bin`
(`384ABE18...`).  The canonical build and the private-package build differ in
hash because EDK embeds the package path (`Sse42Hv` vs `Sse42HvMerge`); both
are 297,632 bytes from the same source tree, and repeated private builds are
byte-identical.

Copies of all of the above, the A/B CSV and every verification log are in
`symbols\kd\final_merge\` (with `SHA256SUMS.csv`).  Per-run captures are in
`symbols\kd\m1*`, `m2*`, `m3*`, `aboff*`, `abon*`, `abx2*`.

## 4. Not done

- VGA/framebuffer capture was explicitly out of scope (next task); no
  `BX_VGA_RGB` dump was taken.
- No committed-default change was made for OVMF 2 CPUs; the x2APIC profile
  remains opt-in (`ForceX2Apic=TRUE` + `LinuxDropIoApic=TRUE`), and the
  canonical artifact stays on the committed defaults.
