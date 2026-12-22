# V59 — audit adjudication and the graphics-mode panic screen

> **Historical record.** This document records the state of the project as of revision V59 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


This round adjudicates `hypervisor_audit_report_v43.md` and
`Sse42Hv_Audit_Report_v2.md` against the tree at `d6d6c6e` + the V59 changes,
and implements the graphics-mode panic screen those audits asked for (N-2),
the record-page discovery N-1 asked for, and the collision N-1 implied.

The rule applied here is the project's own: a claim that cannot be reproduced
from the source is refuted, and the refutation is named.

## 1. Adjudication — v43 report

| # | Finding | Verdict | Evidence |
|---|---|---|---|
| 1 | §2.2(a) no-EBS half-armed edge (APs virtualized, BSP native, fail-open) | **Real**, documented limitation | `DxeMain.c` attaches APs at entry and launches the BSP only at EBS; README §8 records the split as fail-open |
| 2 | §2.2(b) no tripwire on the allocation-free EBS launch path | **Real** (process risk) | `Sse42HvDeferredLaunch` has no allocation counter; the invariant is review-enforced (`DxeMain.c:4842-4846`) |
| 3 | §2.2(c) hook ordering | **Verified correct**, not a defect | `Sse42HvInstallRuntimeMapCompat` + the EBS wrapper are installed at `DxeMain.c:4752-4768`, before the loader can copy the table |
| 4 | §3.1 nested-PM disables the #GP intercept | **Real, profile-scoped** (default `FALSE`) | `VmxEnterThunkPm` clears `EXCEPTION_BITMAP_GP` (`VmxExit.c:11218`), `VmxReenterThunkVm86` re-arms it (`:11410`) |
| 5 | §3.2 a PM-phase IF=0 HLT parks for real | **Real, profile-scoped** | the HLT no-op policy keys on `GuestVm86Mode` only (`VmxExit.c:3475`), so the PM phase is not covered |
| 6 | §3.3 thunk return requires the 16-bit compat CS shape | **Real, scoped premise** | `VmxThunkReturnToCaller` publishes the 0x009B compat descriptor; the shipped profile never runs it |
| 7 | §3.4 `ShadowCr3` reuses the caller CR3 | **No issue** (the audit agrees) | `VmxEnterThunkPm` completion path restores the same shadow |
| 8 | §3.5 3-byte instruction-length fallback | **Real, benign** | `VmxExit.c:11954-11960`; first-gen VT-x reports `EXIT_INSTR_LENGTH` for CR0 writes |
| 9 | §4 HLT no-op spins at 100 % CPU | **Real design tradeoff** | now stated in README §8 (was implicit) |
| 10 | §5.1 record and debug-ring address ranges collide | **Real at `0x3F000000`; fixed** | record candidates changed to `0x3E700000` (`Sse42HvPanic.c`), ring hints unchanged (`DxeMain.c:3536-3539`) |
| 11 | §5.2 record last-writer-wins with no interlock | **Real, cosmetic** | `RecordWrite` has a sequence number only; screen is primary |
| 12 | §5.3 record init after the gate, banner before | **Verified**, no defect | `DxeMain.c:3473` (banner) / `:3496` (record) / `:4752` (gate) |
| 13 | §5.4 `TickChar`/`AppendDec` overflow | **Refuted** | `AppendDec` uses `UINT32` with a 12-digit buffer; UINT32 max is 10 digits (`Sse42HvPanic.c`) |
| 14 | §5.5 one record write per milestone | **Verified**, bounded | ~10 writes/boot, one page each |
| 15 | **§6 MOV SS drops prefixes on resume** (`Rip + 2`) | **Refuted** | `Rip` is advanced past the prefixes at `VmxExit.c:2857-2869`, so `Rip + 2` *is* `InsnRip + PrefixLen + 2` (`:3146`); the HLT sites `:3493`/`:3511` are the same correct shape |
| 16 | §6 unbounded `S3 IO:` line | **Real**, carried | `VmxExit.c:13486-13493`, no `mIoDiag` bound |
| 17 | §6 stale `gInsnBytes` print | **Real in source, dead code** | never written; the block is under `#if SSE42HV_TRACE_EXITS` which is `0` (`Internal.h:310`) |
| 18 | §6 RDRAND always CF=1 | **Refuted as a defect** | CF=1 is the SDM success indication and the emulator always returns data (`EmulatorCrypto.c:1259-1266`) |
| 19 | §7 licensing/provenance | **Substantially true** | no `Z.ai` copyright headers remain (only a CREDITS acknowledgement); two generated KAT headers lack SPDX and are declared an open item in `NOTICE` §5; stale `out/*.sha256.txt` are acknowledged and `MANIFEST.sha256` is current. Added the EDK2 font attribution to `NOTICE` |
| 20 | §8 "what v43 proves" vs README §8 | **Agrees** on every row except the "v57 image boots through Clover to the OS loader with the milestone block" row, which is Bochs-class evidence in `docs/V57D_PANIC_AND_ENTRY.md` but is not in README §8's verified table; the audit's list is broader than README §8, not contradictory |
| 21 | §2.3 the root-mode window now spans BDS | **Real observation**, no new incoherence found | `DxeMain.c` TPL window comment `:4842-4846`; the v48 AP containment is the only guard |

## 2. Adjudication — v2 report

| # | Finding | Verdict | Evidence |
|---|---|---|---|
| C-1 | No EPT isolation | **Real, accepted** | README §8; inherent to pre-Nehalem |
| C-2 | Two-copy image needs manual sync | **Real, accepted/mitigated** | `mCopySyncFields[]` + `VmxHostCheckCopySync`; README §4.3 |
| C-3 | CPU index from HOST_RSP pool arithmetic, overflow risk | **Real mechanism, guarded** | `VmxCpuIndexFromHostStack` checks pool bounds, offset 0x200..0x7EFF (`Vmx.c:362-392`); `VmxExitCpuIndex` dead-loops on the `MAX_VCPU` sentinel (`VmxExit.c:803-838`) |
| H-1 | MTRR passthrough | **Real, accepted** | README §8 |
| H-2 | Multi-vCPU S3 unvalidated | **Real, fail-closed** | README §8; `S3ResumeInit` refusal |
| H-3 | VM86 thunk emulation complex | **Real, partially addressed** | nested PM + HLT no-op policy; profile-gated |
| H-4 | Shadow-paging PG=0 illusion fragile | **Real, accepted** | README §4, `docs/V48_AUDIT_FIXES.md` |
| H-5 | AP bring-up state machine race-prone | **Real, partially addressed** | `Sse42HvApTeardownAll` / `Sse42HvRefuseOrFailStop` (`DxeMain.c:3189-3359`) |
| H-6 | Interrupt queue overflow drops ACKed vectors | **Real mechanism, mitigated and observable** | depth 64, coalescing, least-urgent eviction + EOI + bounded log (`VmxExit.c:6594-6648`) |
| N-1 | Panic record addresses are board assumptions | **Real; fixed** | `Sse42HvPanicRecordInit` now validates every candidate against the UEFI memory map and discovers one free page if the fixed list is not free (`Sse42HvPanic.c`); fixed list no longer collides with the ring |
| N-2 | VGA text panic assumes 0xB8000 is visible | **Real; fixed** | `Sse42HvGfxPanic.c`: VBE 4F03/4F01 at panic time, GOP cache, validated fallbacks, 8x16 blit; proof in §3 |
| N-3 | Deferred launch is fail-open for the guest | **Partially refuted** | the hook does **not** always boot bare metal: `Sse42HvRefuseOrFailStop` halts (POST 0xE3) whenever any AP is already virtualized (`DxeMain.c:4852-4857`, `:4901-4910`, `:4926-4934`). Only the no-AP-launched case continues native (by design, README §4.7/§8). One duplicate final gate (`DxeMain.c:4814-4821`) returns before the fail-stop; it is unreachable with today's entry gate + ReadyToBoot truncation but is a real latent hole and is now documented in README §8 |
| N-4 | AP teardown 20 ms timeout is tight | **Real, and the constant is wrong** | `SSE42HV_TSC_TICKS_PER_MS` is hardcoded to 3 200 000 (`Internal.h:1565`), so on a 2.93 GHz Wolfdale each "10 ms" phase is ~1.1 ms, not 10 ms. Fail-closed (halt 0xE3), no corruption, but false positives are plausible; not changed here (launch-path scope) |
| N-5 | S3 dispatch registration can leave an orphaned hook | **Refuted** (v2's own re-check and the code agree) | dispatch registered at entry; a failed arm never sets `S3Armed`, and the sleep write is refused, so the resume path is not reached |
| N-6 | `LaunchAtEntry=TRUE` is experimental | **Real, default FALSE** | DSC/DEC default FALSE; README §4.4 |

**Audit-count correction:** `VmxThunkNestedPmSelfTest` has **17** cases
(`VmxExit.c:7368-7532`), as v43 says; v2's "12 cases" is wrong. The HLT policy
self-test has 12 (`VmxExit.c:7261`).

## 3. The graphics panic (N-2)

Implemented in `Sse42HvGfxPanic.c` / `.h` and wired from `Sse42HvPanic.c`:

* at driver entry: cache the GOP mode (`FrameBufferBase/Size`,
  `Horizontal/VerticalResolution`, `PixelsPerScanLine`, pixel format), reserve
  three pages below 1 MiB for the EDK2 `AsmThunk16` buffer, a 2 KiB real-mode
  stack, the register block and a 512-byte VBE mode-info buffer, and prepare the
  thunk; the gate requires a real legacy BIOS (IVT[0x10]/[0x08] and BDA 0x413),
  so OVMF fails closed with no real-mode transition;
* at `ReadyToBoot`: refresh the GOP cache, because the driver can load before
  the firmware's video driver;
* at panic: VBE `AX=4F03` + `AX=4F01` for the **current** mode, then the GOP
  cache, then the VBE entry mode, then (PCD-gated, default off) a probe;
* the 80x25 text screen is always painted first; the graphics blit is centred,
  integer-scaled 1..3, with a black background and a red border, and every
  failure falls through to the text screen and the POST 0xE0/0xE1 toggle.

The 8x16 font is `Sse42HvGfxFont.h`, generated by `tools/gen_panic_font.py`
from EDK2's `MdeModulePkg/Universal/Console/GraphicsConsoleDxe/LaffStd.c`
(`gUsStdNarrowGlyphData`, Intel copyright, BSD-2-Clause-Patent).  Rows 2..17 of
the 19-row UEFI cell are kept; rows 0/1/18 are blank for every ASCII glyph
except the backtick accent in row 1 (unused).  Attribution is in the header and
`NOTICE` §5.

**Cached-vs-current behaviour.**  The VBE query describes the mode the OS
actually selected at panic time, so an OS that switches mode after
`ExitBootServices` is handled.  If the firmware's real-mode BIOS is not
callable, the GOP cache describes the mode at entry/ReadyToBoot: a loader that
changes base or geometry after that produces a misplaced/invisible blit, and
the text screen + POST code remain.  The active probe is off by default.

**Bochs proof.**  `hw/docs/out/Sse42Hv_gfx_panic_800x600.png` is the
framebuffer captured from the Clover/SeaBIOS 2-vCPU rig
(`symbols/kd/v59_gfxproof/frame_002_21s.bin`, 800x600x32 at `0xE0000000`).
The serial log (`hw/docs/out/Sse42Hv_gfx_panic_serial.txt`) records the path:
`INT 10h AH=0F` returns 0x03 (thunk works), `4F02` sets 0x143, `4F03` reads
0x143, `4F01` reports 800x600x32 base `0xE0000000`, and the panic paints
(`source=1`, VBE).  The capture shows the complete panic screen rendered by the
8x16 font in a graphics mode.  This is a forced test at the loader's
`ExitBootServices`; no OS was booted in this run.

## 4. Changes that were not audit findings

* The first thunk implementation hung.  Two real bugs were found and fixed:
  the stub/stack/register block were placed at fixed offsets inside the region
  `AsmPrepareThunk16` overwrites with `m16Size` bytes of transition code, and
  the real-mode stack used `(address >> 4):(address & 0xF)` so `SP` started at
  0 and the first push wrapped to `SS:FFFE`, growing away from the page.  The
  layout is now derived from `AsmGetThunk16Properties` and the segment is the
  page base with a non-zero `SP`.
* The panic test moved from driver entry to the `ExitBootServices` hook so it
  observes the mode the loader selected; the production launch path is
  unchanged (the test branch is `FixedAtBuild` 0 in every shipped profile).
