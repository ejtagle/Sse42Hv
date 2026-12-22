# V41: reproduced defects, the fixes, and the KATs that pin them

> **Historical record.** This document records the state of the project as of revision V41 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-12-02/03.  Branch `v41-reproduced-fixes` (private worktree
`work\Sse42HvDxe-v41`), private package `edkenv\edk2\Sse42HvV41`, private
build script `tools\build_v41.ps1`.

Baseline: `master` `a2f24f4` (clean, KAT 128).  This round is driven by two
audits whose findings were **reproduced with compiled probes against the
supplied function bodies**.  Each item below was re-read against the SDM
before any code changed; where the audit's premise was wrong it is listed as
**refuted** with the evidence.

Media: the pristine Windows image `bochstest\winpe_m2_pristine.img` is
`sha256 55FD134B05B36B58EFBD92AEE5C46884C8DD545551E5238DB83AAE0AAB7884AD`
(unchanged before/after the Windows arm).  The KD measurement uses the byte
copy `bochstest\winpe_m2_kd.img`
(`sha256 DDC70CE814CA84FE45870A86CD14377C518BF740E21FE254BA0F8E0C12DF5F13`)
whose only difference is `KernelDebuggerEnabled=TRUE` in the two BCDs (V40
doc section 1.1).

---

## 1. Results per item

| # | Item | Verdict | Fix | KAT |
|---|---|---|---|---|
| A | Legacy-PAE CR3 rounded to 4 KiB | reproduced | PAE CR3 = `(UINT32)Cr3 & 0xFFFFFFE0` in GuestMemory.c and Sipi.c | `GUESTMEM_PAE_CR3` |
| B | A/D update mixes stale permissions with a replacement frame | reproduced | compare-and-exchange + walk restart | `GUESTMEM_AD_REPLACE_{PERMS,P0,2M,NX,XPAGE}` |
| C | XSAVE x87 layout / REX.W | reproduced | x87 pointer format from REX.W; XMM8-15 from 64-bit mode | `XSAVE_LEGACY_FDP` |
| D | Mask-ignoring XSAVE/XRSTOR access | reproduced | access only the bytes RFBM selects | `XSAVE_MASK_ZERO_ACCESS` |
| E | XSAVE zeroes the header | reproduced | write only XSTATE_BV | `XSAVE_HEADER_PRESERVE` |
| F | CPUID.0B core-level shift 0 | reproduced | shift = ceil(log2(Cpus)); leaf 1/4 cross-checked | `CPUID_LEAF_0B` |
| G | 16-bit 0x67 address formation / CS.base fetch | reproduced | Addr16/Addr32/long dispatch; CS.base added to the fetch linear address | `DECODE_16BIT_ADDR67` |
| H | PDPTE validation / sanitizer write-back | reproduced | bits 2:1+8:5+63:MAXPHYADDR reserved; CAS write-back of changed entries | `GUESTMEM_PAE_PDPTE_RSVD`, `VMX_PDPT_PREDICATE` |
| I | Repeated REX misdecode | reproduced | architectural prefix scan (last REX wins; legacy prefix cancels) | `DECODE_REPEATED_REX` |

KAT total: **128 -> 140**, all green (140/0) on every arm that runs the
diagnostic profile.

## 2. What the SDM says (the premises checked)

* **A** - SDM Vol. 3A 4.4: with PAE, CR3[31:5] is the 32-byte-aligned PDPT
  base; bits 4:0 are not part of it.  A page-frame mask (51:12) followed by
  `& ~0x1F` can never recover bits 11:5.
* **B** - SDM Vol. 3A 4.8: A/D are set on the entry the walk used.  A walk
  that ORs A into entry X and then re-reads X after another processor replaced
  it is not an architectural walk: permissions and frame must come from one
  read.
* **C** - SDM Vol. 2A XSAVE/XRSTOR: "the memory format used for x87 state
  depends on a REX.W prefix".  SDM Vol. 1 13.4.1: "Bytes 415:288 are used for
  the registers XMM8-XMM15.  These fields are used only in 64-bit mode.
  Executions of XSAVE and XSAVEOPT outside 64-bit mode do not write to these
  bytes; executions of XRSTOR outside 64-bit mode do not read these bytes."
  The two decisions are independent, which is exactly what the audit said.
* **D** - SDM Vol. 2A XSAVE/XRSTOR operation: with RFBM = 0 the legacy region
  is neither read nor written; the header is still processed.
* **E** - SDM Vol. 2A XSAVE: "XSAVE does not write to any part of the XSAVE
  header other than the XSTATE_BV field."  XSTATE_BV itself is
  `(OLD_BV AND NOT RFBM) OR (XINUSE AND RFBM)`.
* **F** - SDM Vol. 2A leaf 0BH: EAX at a level is the number of APIC-ID bits
  that select that level, i.e. the shift to the next level.  For one package
  of Cpus dense cores, level 1 (core) EAX = ceil(log2(Cpus)); level 0 (SMT)
  EAX = 0 with EBX = 1.
* **G** - SDM Vol. 2A 2.2.1: address size is selected by mode and 67, not by
  mode alone.  In 16-bit mode 67 selects 32-bit addressing (mod=00 rm=101 is
  an absolute disp32); RIP-relative exists only in 64-bit mode.  The
  instruction fetch is at CS.base + RIP; only in 64-bit mode is CS.base
  architecturally zero.
* **H** - SDM Vol. 3A Table 4-8: "bits 2:1, 8:5, and 63:MAXPHYADDR are
  reserved in the PDPTEs".  Bit 63 is reserved regardless of EFER.NXE: the NX
  function exists in PDEs/PTEs, not in the PDPTE.
* **I** - SDM Vol. 2A 2.3.1/2.3.2: repeated REX prefixes are legal, the last
  one before the opcode is effective, and a legacy prefix after a REX cancels
  it.

## 3. The fixes

### A. Legacy-PAE CR3 (GuestMemory.c, Sipi.c)

`GuestMemoryWalkPae` formed the PDPTE address as
`(Cr3 & PhysicalMask & ~0x1F) + index*8`.  `PhysicalMask` clears 11:0, so a
PDPT at 0x1020 became 0x1000.  It is now
`((UINT32)Cr3 & 0xFFFFFFE0) + index*8` - the 32-bit CR3 field, no page-frame
mask.  `Sipi.c` had the same pre-mask at the top of `SipiTranslate`; it now
keeps a separate `Cr3Pae`.

Fetch cache: audited.  `VMX_FETCH_PHYS_MASK` is `0xFFFFFFFFF` (36 bits), so
the CR3 key keeps bits 11:5 and two 32-byte-aligned PDPTs in one page do not
alias.  `GUESTMEM_PAE_CR3` pins that with a direct fill/lookup of 0x1020 vs
0x1040; the sub-claim is **refuted** (no defect).

### B. A/D compare-and-exchange (GuestMemory.h/c, VmxHost.c, EmulatorKAT.c)

`GUEST_PHYSICAL_OR64` now takes the **expected** entry value and reports
whether the OR was applied:

```
AtomicOrPhysical64(Context, Address, Expected, Bits, &Observed, &Applied)
```

`VmxHostAtomicOrGuestPhysical64` is a CAS loop: if the entry no longer equals
`Expected` it reports the replacement and does not touch it; otherwise it
installs `Expected|Bits` with `InterlockedCompareExchange64`.  The walker's
`UpdateEntryBits` returns `Restart = TRUE` on a replacement, and
`GuestMemoryWalk4LevelEx` re-runs the whole walk from CR3 (up to 8 times; the
last attempt runs with `UpdateAd = FALSE`, so an adversarial guest can never
spin VMX root and the translation it gets still comes from fresh entries).
Address and permission decisions now always come from one consistent entry
set.

### C. XSAVE layout (Xsave.c, Emulator.c/h, X86.h)

`XsaveGuestIs64BitMode()` (CS.L only) is replaced by
`XsaveGuestIn64BitMode()` (the decoder's mode, from CS.L) and an explicit
`RexW` parameter taken from `In->Rex`:

* x87 pointers: `REX.W=0` writes FIP at 0x08, FCS 0x0C, FDP **0x10**, FDS
  0x14; `REX.W=1` writes 64-bit FIP/FDP at 0x08/0x10.  The old conversion put
  FDP at 0x0C and left 0x10 zero (the audit's witness).
* XMM8..XMM15: written/read only in 64-bit mode, and *not written at all*
  outside it (the area's bytes are left alone, not zeroed).
* XRSTOR's 32-bit form now reads FDP from 0x10 (it read 0x0C, i.e. FCS), and
  ignores FCS/FDS (the 64-bit FPU image has no place for them; FXRSTOR64 does
  not consume selectors).

### D/E. Mask-aware access and header preservation (Xsave.c)

XSAVE: reads/writes only `XSTATE_BV` (8 bytes at 0x200) plus the selected
component ranges; with RFBM = 0 nothing in the legacy region is touched.
XRSTOR: reads 24 header bytes (XSTATE_BV + XCOMP_BV + reserved 16..23), then
only what the restore consumes (x87 bytes if RFBM[0]&XSTATE_BV[0], MXCSR when
RFBM[1], XMM bytes if RFBM[1]&XSTATE_BV[1]).  The header is no longer zeroed:
only XSTATE_BV is written, so XCOMP_BV/reserved bytes survive (the audit's
0xA5-at-520 witness).  XSAVEOPT uses the same path and is allowed to write
what it saved.

A test hook (`XsaveTestAccessLogReset/Get`) records the exact offsets the
implementation accesses, so the KAT can pin the architectural access set
without editing live firmware page tables to build a PROT_NONE page.

### F. CPUID topology (Cpuid.c)

`CpuidCoreShift(Cpus)` = ceil(log2(Cpus)) (0 for one CPU).  Leaf 0BH level 1
EAX is that shift (EBX = Cpus); the comment claiming "0 at both levels is
correct" is gone.  Leaf 1 EBX[23:16] = Cpus and EBX[31:24] = this CPU's APIC
ID (same source as MSR 0x802 and leaf 0BH EDX).  Leaf 4 is synthesized so
EAX[31:26] = cores-1, EAX[25:14] = 0 (no SMT, per-core caches share one
logical processor) and EDX = APIC ID; cache geometry is left alone.  The KAT
checks the shift table (1->0, 2->1, 3->2, 4->2, 8->3) and cross-checks leaf 1,
leaf 0B and leaf 4 against the live CPU count and APIC ID.

### G. Address formation and fetch (Emulator.c/h, X86.h)

A decoded instruction now carries `Addr16`, `Addr32` and the long-mode case:
16-bit mode + 0x67 -> `Addr32` (32-bit addressing, real DS/SS bases, absolute
disp32), 32-bit mode + 0x67 -> `Addr16`, 64-bit mode + 0x67 -> `Addr32`.
`DecodeMemOperand` dispatches on those instead of "Mode32 or not".
`EmulatorEmulate` reads `VMCS_GUEST_CS_BASE` and fetches from
`CS.base + RIP` for every non-long mode; OrigRip remains the CS-relative
offset for RIP-relative addressing (long mode only) and for the RIP advance.

### H. PDPTE validation and sanitizer write-back (GuestMemory.c, VmxExit.c)

PDPTE reserved mask is now bits 2:1 + 8:5 (`0x1E6`) **and** 63:MAXPHYADDR
(`0xFFFFFFF000000000` on this 36-bit platform), independent of EFER.NXE.
PDE/PTE NX handling is unchanged (NX is legal there when EFER.NXE=1).

`VmxSanitizeLegacyPdpt` keeps the pre-sanitize snapshot and writes back only
the entries the sanitizer actually changed, with
`InterlockedCompareExchange64(old, new)`; if the guest replaced an entry in
between, the guest's newer value is kept and the event is logged once per CPU
(`PDPT ... modified by the guest concurrently`).  The predicate used by the
sanitizer now rejects bit 63 with NXE=1 too (same SDM rule), and the KAT was
updated to require the rejection.

### I. Prefix scanning (Emulator.c)

One loop consumes legacy prefixes and REX bytes in architectural order: a
REX sets the effective prefix, another REX replaces it, and a legacy prefix
clears it.  The loop is bounded by the 15-byte architecture limit (14 prefix
bytes + opcode).  `F3 40 40 0F B8 C0` decodes as POPCNT EAX,EAX.

## 4. Priority-2 items

* **PAT shadow semantics - FIXED, and the audit-2 correctness claim is
  confirmed.**  IA32_CR_PAT is now in the VM-entry MSR-load list (guest's
  shadow) and the VM-exit MSR-load list (host's value), so the processor
  switches PAT with the guest and no per-exit software is needed.  Evidence
  from the rigs (`symbols\kd\v41r2_kat\com2_v41r2_kat.out`): host PAT at
  setup `0x0007040600070406` (index 1 = WT), and the guest programs
  `0x0407050600070106` - **index 1 = WC (0x01)**, index 4 = WB, index 5 = 5.
  Before this change those guest indices were shadowed but never applied, so
  Windows' index-1 write-combining mappings resolved through the host's
  write-through entry: a stale-read correctness bug on non-snooped device
  memory, not a performance difference.  The old "performance-only" comment
  is gone.
* **Unknown MSR -> #GP - FIXED, and the audit's premise was refined by the
  Windows boot.**  The default for an MSR that is neither emulated,
  intercepted nor in the pass-through/known-present list is now #GP(0) with RIP
  not advanced; an explicit `mMsrDeviations[]` allowlist is the only way to
  answer 0/discard, and every unknown access increments a counter and prints an
  `MSR-UNKNOWN-GP` ERROR line (first 8, then every 1024) so a new unknown MSR
  fails qualification.  Linux exercises the default (0x140, 0x19B read+write,
  0x345, 0x186, 0x19C all #GP and the guest continues to `/init`).  Windows
  refined it twice, both with measurements:
    - **IA32_PLATFORM_ID (0x17)** is read by the UEFI boot path (OVMF
      Bds/bootmgfw as the VMX guest) *without* an exception handler; the
      default #GP stalled the boot at the TianoCore splash (v41w2/v41w3).
      Added to the allowlist (read zero) with that reason.
    - **CPUID.0AH and PDCM promised a PMU** whose MSRs (0x186
      IA32_PERF_GLOBAL_STATUS, ...) do not exist: Windows wrote 0x186, took the
      #GP and stalled (v41w4).  The coherent fix is on the promise side: leaf
      0AH now reports version 0 and CPUID.1:ECX[15] (PDCM) is clear.  After
      that the Windows kernel ran (nt addresses, EFER 0xD01) with **zero**
      unknown-MSR accesses (v41w5/v41w6).* **`-mno-sse` for every toolchain - REFUTED as stated, hardened anyway.**
  `Sse42HvDxe.dsc` already had
  `GCC:*_*_X64_CC_FLAGS = ... -mno-sse -mno-mmx -mno-red-zone ...`, and the
  build log shows both `-mno-sse -mno-mmx` pairs on every clang command line.
  What was fragile: the DSC had **two** `CLANGPDB:*_*_X64_CC_FLAGS` lines
  (the second one only the bench define) and the INF listed only CLANGPDB.
  The DSC now has one line carrying both, and the INF lists both CLANGPDB and
  GCC with `-mno-sse -mno-mmx -mno-red-zone`.
* **`VmxAsm.asm` in the INF - REFUTED (the file existed), reproducibility
  issue real and fixed.**  `VmxAsm.asm` was a NASM trap stub (`int 3`
  bodies) that no toolchain in this tree builds: the build log shows
  `VmxAsm_ms.S` and `VmxAsm_sysv.S` assembled by clang and no `.asm` rule at
  all.  The `[Sources]` entry and the stub are removed, so `[Sources]` is
  exactly what the build compiles (plus `VmxExitAsm.S`), and an MSVC/NASM
  build now fails loudly instead of producing a trapping image.
* **MCG_CAP / WHEA - decided and documented.**  The virtual CPU reports
  `MCG_CAP = 0` (present, zero banks) and shadows MCG_STATUS/MCG_CTRL, so
  there are no MCA banks and no #MC is ever delivered into the guest: the
  WHEA/MCA surface is coherent with a CPU that has no machine-check
  implementation.  CPUID.1:EDX MCE/MCA still pass through from the host (all
  guests boot), which describes "the MCE feature exists with zero banks"; no
  guest this driver supports acts on it (the Linux and Clover arms read MCA
  only through MCG_CAP).  Changing CPUID here would be a larger, riskier
  statement than the product needs, so it is recorded as a known, deliberate
  property rather than silently left.
* **VM86 unhandled-#GP default - changed to halt (the task's preference).**
  `PcdSse42HvVm86GpHalt` now defaults to TRUE in the DEC and the DSC, and the
  private build no longer forces it off.  The measure-first evidence (zero
  unhandled VM86 #GP across Linux/Clover/Windows thunk paths) says the path
  does not fire; if it ever does, halting with a dump is fail-closed instead
  of skipping an instruction in a firmware thunk.  The five rig arms below
  ran with the halt default and produced no halt.
* **S3 fail-open - FIXED with a permanent marker.**  Every `S3VmxReArm`
  failure path now calls `S3MarkRearmFailure(step, detail)`, which prints an
  ERROR (`S3-REARM-FAIL step=... detail=...`) and writes
  `'S3RF' | step | detail` into the S3 wake block at `+0x60` - reserved RAM
  that survives the resume - before continuing bare.  The S3 rig reached
  `WAKE-OK`, so the marker was not written (there is no false positive); the
  fail-open state can no longer be silent.  A true fail-closed halt was
  rejected: it would turn a refused suspend into a dead machine, and the
  wake block marker plus the ERROR line is the loud, permanent evidence the
  audit asked for.

## 5. Evidence

### 5.1 Rigs (final binaries, `bochstest\par\launch_par.ps1`, pool of 2)

| tag | rig | result |
|---|---|---|
| `v41r9_kat` | OVMF 2-CPU, diag | **GREEN** KAT **140/0**, `smp: ... 2 CPUs`, `Run /init` |
| `v41r9_ovmf` | OVMF 2-CPU, lin | **GREEN** 2 CPUs, `Run /init` |
| `v41r9_x2` | OVMF 2-CPU, x2APIC | **GREEN** `MADT-REWRITE: ARMED profile=x2apic`, 2 CPUs, `Run /init` |
| `v41r9_clov` | Clover 2-CPU, s3test | **GREEN** KAT **140/0**, 2 CPUs, `Run /init` |
| `v41r9_s3c1` | Clover 1-CPU S3, s3test | **GREEN** `S3INIT: WAKE-OK`, KAT **140/0**, 1 CPU, `Run /init` |

All arms: exit 0, no VM-entry failure, no triple fault, no `S3-REARM-FAIL`,
no `VM86: unhandled` halt, no `MSR-UNKNOWN-GP` storm (the five Linux probes
0x140/0x19B/0x345/0x186/0x19C are the complete set, delivered as #GP and
handled by the guest).

One KAT-level flake was observed and hardened: the Clover 2-CPU arm failed
`XSAVE_LEGACY_FDP` once with the live FIP/FDP showing the 32-bit layout of a
64-bit image, i.e. the XRSTOR64 decoded with REX.W lost.  It did not reproduce
in two subsequent runs after `KatXsaveLegacyFdp` started pinning the decode
mode to 64-bit explicitly (the KAT runs in a VMX-off context where a previous
KAT/firmware instruction can leave the per-CPU decode-mode slot at 32).  The
failure text now prints the last decoded REX/mode
(`EmulatorGetLastDecodeInfo`), so a recurrence pinpoints the form.  It has not
recurred in the final batch (v41r9_clov and v41r9_s3c1 both 140/0).
### 5.2 KATs added (11 functions, 12 new PASS lines incl. the cross-page one)

`GUESTMEM_PAE_CR3`, `GUESTMEM_PAE_PDPTE_RSVD`,
`GUESTMEM_AD_REPLACE_PERMS`, `GUESTMEM_AD_REPLACE_P0`,
`GUESTMEM_AD_REPLACE_2M`, `GUESTMEM_AD_REPLACE_NX`,
`GUESTMEM_AD_REPLACE_XPAGE`, `XSAVE_LEGACY_FDP`,
`XSAVE_MASK_ZERO_ACCESS`, `XSAVE_HEADER_PRESERVE`,
`DECODE_16BIT_ADDR67`, `DECODE_REPEATED_REX`; `CPUID_LEAF_0B` and
`VMX_PDPT_PREDICATE` were corrected (they had pinned the old, wrong
behaviour).  Total 140.

Each KAT drives the real function bodies with synthetic page tables, the real
FXSAVE64/FXRSTOR64 state, or the real decoder, and the audit's witness values
are the expected values (e.g. PAE CR3 0x1020 -> 0x600000; FDP 0x55667788 at
0x10; leaf 0B level-1 EAX = 1 for 2 CPUs).

### 5.3 Driver hashes (final)

| profile | sha256 |
|---|---|
| diag | `E35877F88CA9C4C3A64087C0EC4E75B07520A562FB03CDF410B762717954935B` |
| lin | `0394C974C45F768AA7BAD1082383490BA54242AF505B357E699685DB58EB0C01` |
| x2 | `C68DD6312450D276F6FD20F5077548FDEE858BFF35D970AE56BD2E0999C1D59D` |
| s3test | `2B2AE7D1045C06B58A6DEE79DB9E7DCBD300DB94A2B3E65B0231F1FCC4D81C58` |
| prod | `47427DDCE3DDCE4B6DEABB09BFEDCCD441DA1390B4493019B9B61218D0E5A0EB` |

Containers: `lb_v41_kat.bin 9F8EE4C0...`, `lb_v41_lin.bin A90665B0...`,
`lb_v41_x2.bin 24211ABC...`, `lb_v41_s3.bin AA58496E...`,
`lb_v41_win.bin 336B8C77...`.  Media: `winpe_m2_pristine.img`
`55FD134B...84AD` unchanged; the KD copy `winpe_m2_kd.img`
`DDC70CE8...5F13` used only for the kernel-count probe.
## 6. Windows arm - REGRESSION, REPRODUCED, NOT FIXED

The Windows acceptance (shell + `NUMBER_OF_PROCESSORS=2` + `KeActiveProcessors`
online mask 3) is **NOT met by this tree**.  On the 2-CPU WinPE rig the v41
prod build boots through the firmware, loads Windows (`ntoskrnl.exe` addresses,
CR3 0x1AD000, EFER 0xD01), and then bugchecks:

```
Stop code: IRQL_NOT_LESS_OR_EQUAL
What failed: ntoskrnl.exe
```

Evidence: `bochstest\par\vga_rgb_v41w6.bin` frame, saved as
`tmp\v41w6_live.png` / the BSOD screenshot in this session; the run also shows
`EXC#6 cpu0 vec=2 rip=0xFFFFF801BD6563BF ... cs=0x10` (an NMI exception logged
at nt code) right before the bugcheck.  Two independent arms reproduce it (KD
late-attach `v41w5` and no-KD shell `v41w6`), so it is not the KD client.

Diagnosis so far, in the order the evidence points:

1. This is **not** an unknown-MSR #GP: the v41 log has **zero**
   `MSR-UNKNOWN-GP` lines for the arm.  The two MSR findings that *were* real
   are fixed and documented above: IA32_PLATFORM_ID (0x17) is read by the UEFI
   boot path without a handler (allowlisted -> 0), and CPUID.0AH/PDCM promised
   a PMU whose MSRs (0x186...) the guest then wrote (`WRMSR 0x186 <- 0` ->
   #GP -> boot stopped at the splash).  Hiding leaf 0x0A and clearing PDCM
   removed that failure; the boot now reaches the kernel.
2. The crash appears only with the v41 driver.  The v41 changes that can
   corrupt guest state are, in likelihood order: the page-walker A/D
   compare-and-exchange + restart (B), the XSAVE/XRSTOR rewrite (C/D/E), and
   the CPUID topology synthesis (F).  The A/D restart is the only change that
   can make the emulator write to a *wrong guest physical address*; it is the
   prime suspect for an `IRQL_NOT_LESS_OR_EQUAL` in `ntoskrnl`.
3. The A/B against the V40 prod driver (`v40ab2`: same media, same rig,
   `lb_v40_winp.bin` + `Sse42HvDxe_v40_prod.efi`) did **not** complete either:
   it stopped at the firmware splash after bootmgfw's five PCMPISTRI probes and
   produced no shell frame within its 1200 s budget.  So the rig/media state is
   not exonerated: the "v40 is known-good on this exact config" premise is not
   re-established here.  What *is* established is that v41 prod reaches
   `ntoskrnl` and then takes a Windows-visible bugcheck, twice, in two
   independent configurations (KD late-attach and no-KD), while all five
   Linux/Clover arms are green.
None of the Linux/Clover rigs below hit this: their memory access pattern
(few emulated memory-operand instructions, no Windows context-switch storm)
does not exercise the same path with the same concurrency.  The Windows arm
must be part of the next round's acceptance gate; until it is green, this
tree is **not shippable**.

## 7. Residual / still open

1. **Windows 2-CPU: NOT MET.**  v41 prod bugchecks
   `IRQL_NOT_LESS_OR_EQUAL / ntoskrnl.exe` on the WinPE rig (two arms, one KD
   and one no-KD); the shell, `NUMBER_OF_PROCESSORS=2` and the
   `KeActiveProcessors` online mask are therefore **not** reproduced for this
   tree.  The V40 A/B on the same rig did not reach the shell either (frozen
   at the firmware splash), so the regression attribution needs one more
   controlled run with a known-good baseline.  Until this is green the tree is
   not shippable: the A/D restart (B) and the XSAVE rewrite (C/D/E) are the
   two changes that can corrupt guest state and are the first bisect targets
   (the mode-pinned KATs and the five Linux/Clover rigs cannot see this
   path - Windows' context-switch storm is what exercises it).
2. Item G's CS.base **fetch** has no KAT: it lives in `EmulatorEmulate`, which
   needs a loaded VMCS, and the boot KAT runs before the guest exists.  The
   two address-formation witnesses are KAT'ed (`DECODE_16BIT_ADDR67`); the
   fetch change is verified by inspection and by the VM86/SIPI paths still
   booting on the rigs.
3. The 32-bit-mode XSAVE sub-check inside `XSAVE_LEGACY_FDP` only runs when
   the KAT's static area is below 4 GiB (true on every rig here; on a host
   that placed the image above 4 GiB the sub-check is skipped rather than
   testing the wrong address).
4. PAT is switched by the MSR-load lists; a CPU whose VMX implementation only
   honours the first list entry would silently keep the old behaviour (guest
   PAT shadowed).  This host honours two entries (the rigs' PAT log lines and
   the absence of VM-entry reason 34 prove it).
5. Unknown-MSR #GP: the default is #GP with an allowlist; the Windows findings
   added IA32_PLATFORM_ID (0x17, read by the UEFI boot path without a handler)
   and hid CPUID.0AH/PDCM because the PMU MSRs they promise do not exist
   (0x186 WRMSR #GP stalled the boot at the splash).  Any new unknown MSR
   prints `MSR-UNKNOWN-GP`; the qualification gate is that log.
6. Real-hardware S3 remains unproven (shipped `PcdSse42HvS3Enable=FALSE`), as
   in V40.  The S3 fail-open marker is in place and the 1-CPU S3 arm is green.