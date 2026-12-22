# V62 - the residual emulated-form KAT gaps: closure and oracles

> **Historical record.** This document records the state of the project as of revision V62 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Round 2026-12-12.  Scope: the six residuals `docs/V61_KAT_FORM_COVERAGE.md`
§7 named rather than fixed, plus the structural coverage that keeps them
closed.  The KAT battery now runs **269 checks, 0 failed** on both Bochs CPU
models.  No emulation behaviour changed this round: the only failures were
defects in the new *vectors*, proved against the native oracle (section 4).

## 1. What was open, and how each item is closed

| V61 §7 residual | Closed by | Oracle | Strength |
|---|---|---|---|
| MOVBE in a 16-bit CS | `KatMovbeCs16`: four vectors (load/store 16, 66-raised 32) under `EmulatorSetDecodeMode16` | nasm 3.02 `bits 16` + `ndisasm -b 16` for the encodings; SDM Vol. 1 §3.6 for the operand-size rule; Haswell `movbew`/`movbel` for the byte-swap | encoding and values silicon/independent-tool pinned; the 16-bit *execution* is Bochs (no 16-bit CS from Win64 user mode) |
| REX.W variants of the Mod=3 fault forms | `KatXsaveRegOperandsRexW`: `48 0F AE E0/E8/F0` must all decline (#UD), never retire | `scripts/kat_fault_probe.c` on Haswell: E0 -> #UD, E8/F0 -> no fault (LFENCE/MFENCE) | real silicon |
| 67 address-size forms of the new memory operands | `KatAddr32Forms`: 12 vectors, `[eax]` in 64-bit mode | nasm/ndisasm for each encoding; `scripts/kat_residual_probe.c` on Haswell with a below-4-GiB buffer; values equal the 64-bit-address forms | real silicon |
| Per-opcode high registers | generated `mSse41HighKat`: 84 rows = 42 table opcodes x (REX.R, REX.B); plus 31 manifest vectors for the non-table instructions | Bochs oracle (the same independent model as the 1,048-row table) for the table opcodes; Haswell probe for the rest | second implementation |
| RDSEED oracle | width/flag/register-only vectors: `RDSEED_r16`, `RDSEED_r64`, `RDSEED_EAX_behavioral`, `RDSEED_MEM_UD`, plus `HIGH_RDSEED_REXB` | SDM Vol. 2B plus Bochs 3.1 `cpu/rdrand.cc` RDSEED_Ew/Ed/Eq (second implementation); no RDSEED silicon here | architectural side effects only; the random value is not pinnable (section 3) |
| XSAVEOPT skip freedom | documented in `Xsave.c` as a choice; `XSAVEOPT_SKIP_FREEDOM` pins repeated-save coherence | SDM Vol. 1 §13.7 (the skip is optional) + the coherence contract | analysis + Bochs |

## 2. Oracle discipline, per gap

**Never from the emulator.**  Every expected value in the new vectors comes
from one of: a native Haswell execution (`scripts/kat_fault_probe.c`,
`scripts/kat_residual_probe.c`), the independent Bochs model (the generated
SSE4.1 table), the SDM, or FIPS-197 constants already in the file.  The two
values that could not be silicon-pinned are named as such.

### 2.1 MOVBE in a 16-bit code segment

`nasm 3.02 -f bin` with `bits 16`, then `ndisasm -b 16`, gives the four
encodings independently of the emulator's decoder:

```
0F 38 F0 07        movbe ax,[bx]
0F 38 F1 07        movbe [bx],ax
66 0F 38 F0 07     movbe eax,[bx]
66 0F 38 F1 07     movbe [bx],eax
```

The operand-size rule is SDM Vol. 1 §3.6: in a 16-bit code segment the
default operand size is 16 and `66` toggles it up to 32 - the opposite of
long mode.  The byte-swap values (0x1122 from bytes `11 22`, 0x11223344 from
`11 22 33 44`, and the stores) are what the Haswell probe measures for the
same operand bytes.  **Limit:** Windows x64 cannot enter a 16-bit CS from
user mode, so the *execution* of these four bytes is proved only in Bochs.
What is independently established is the encoding (nasm/ndisasm), the
operand-size rule (SDM) and the byte-swap (Haswell); the decode-mode plumbing
is the same path the POPCNT/PCMPEQQ VM86 vectors already exercise.

### 2.2 REX.W Mod=3 fault forms

`scripts/kat_fault_probe.c` on the i7-4790 (Haswell, CR4.OSXSAVE=1):

```
REX.W xsave eax (Mod=3)      exception=#UD EXCEPTION_ILLEGAL_INSTRUCTION (0xC000001D)
REX.W xsaveopt eax (Mod=3)   exception=none (0x00000000)
REX.W xrstor eax (Mod=3)     exception=none (0x00000000)
```

REX.W does not assign the unassigned `0F AE E0` encoding and does not turn
LFENCE/MFENCE (`0F AE E8`/`F0`) into XRSTOR/XSAVEOPT.  The three new vectors
require the emulator to return `EFI_UNSUPPORTED` (the #UD re-injection) and
to leave RIP unadvanced.  Strong: real silicon.

### 2.3 67 address-size forms

In 64-bit mode `67` selects a 32-bit effective address (SDM Vol. 2A
§2.2.1.2).  Each encoding is what nasm emits and ndisasm decodes; the probe
executed the same bytes on Haswell against a buffer allocated below 4 GiB:

```
MOVBE_LOAD16 [eax]   0x00001122      MOVBE_LOAD64 [eax]   0x1122334455667788
MOVBE_STORE16 [eax]  0x3412          MOVBE_STORE64 [eax]  0x8877665544332211
CRC32_R32_BYTE [eax] 0xB3009EBF      AESENC_MEM [eax]     7A7B4E56...3F43
PCLMUL_MEM [eax]     5555...5555     PCMPGTQ_MEM [eax]    FFFF...FFFF
PINSRQ_MEM [eax]     00000000000000008877665544332211
PEXTRQ_MEM [eax]     0x00FFEEDDCCBBAA99
PCMPISTRI_MEM [eax]  1
```

The twelve vectors cover MOVBE 16/64 load/store, CRC32 byte/qword, AESENC,
PCLMULQDQ, PCMPGTQ, PINSRQ, PEXTRQ and PCMPISTRI.  The KAT reports a
*precondition* failure if the scratch buffer ever sits above 4 GiB rather
than silently testing a different address.  Strong: real silicon.

### 2.4 Per-opcode high registers

V61 pinned REX.R/REX.B on representative vectors only.  The gap is closed in
two halves:

* **The 43-opcode SSE4.1 table.**  `scripts/sse41_diff.cc` now emits a second
  generated table, `mSse41HighKat`, with **84 rows** - one REX.R and one
  REX.B register form for every opcode in `mSse41Table[]` except MOVNTDQA
  (memory-only).  The expected values are produced by the *same* Bochs
  oracle as the base rows: register numbers do not change the arithmetic, so
  the row's `Out`/`OutGpr`/`Flags` are the oracle's, and the new `Rex`/`Reg`/
  `Rm` fields tell the in-guest runner which high registers to prime and
  read.  The main table is unchanged at **1,048 rows**.
* **The instructions outside the table.**  31 manifest vectors cover MOVBE,
  CRC32, RDRAND, RDSEED, the six AES opcodes, PCLMULQDQ, PCMPEQQ, PCMPGTQ,
  PTEST, PMULLD, PBLENDW, PINSRD/PINSRQ/PEXTRD/PEXTRQ, the four PCMPxSTRx
  opcodes and the XSAVE/XRSTOR family.  Values are the Haswell probe's, or
  the existing FIPS/SDM constants the low-register vectors already used.
  XGETBV/XSETBV have no ModR/M operand, so a register-extension row is not
  meaningful for them.

Strong: a second implementation (Bochs) for 84 rows and real silicon for the
rest.

### 2.5 RDSEED - the oracle, stated exactly

The probe CPU is an i7-4790 Haswell, and Haswell does **not** implement
RDSEED: `CPUID.07H:EBX[18] = 0`, and executing either form raises #UD:

```
# host CPUID.7.0:EBX=0x000027a9 RDSEED=0
RDSEED eax (no CPUID bit)      exception=#UD (0xC000001D)
RDSEED [rbx] (Mod!=3)          exception=#UD (0xC000001D)
```

So there is no native RDSEED execution available to this project.  The
oracle is:

1. **SDM Vol. 2B, RDSEED.**  The destination width is the effective operand
   size (16/32/64; a 16-bit write preserves bits 63:16, a 32-bit write
   zero-extends); CF=1 when a random seed is returned and CF=0 with the
   destination zeroed otherwise; OF/SF/ZF/AF/PF are cleared; the ModR/M mod
   field must be `11b` (a memory operand is #UD); the F2/F3 mandatory
   prefixes are not accepted (#UD).
2. **A second implementation: Bochs 3.1 `cpu/rdrand.cc`.**  `RDSEED_Ew`,
   `RDSEED_Ed` and `RDSEED_Eq` are independent of this emulator and do
   exactly the SDM operation: `clearEFlagsOSZAPC()`, `assert_CF()` when the
   generator is ready, and a 16/32/64-bit write (`BX_WRITE_32BIT_REGZ`
   zero-extends 32-bit writes).  Bochs is the same second model the SSE4.1
   table is generated from, but here it is used only as corroboration of the
   *architectural side effects*.

The vectors therefore pin width, flags, the `CF=1` success path, the
register-only fault class and the REX.B destination.  They do **not** pin a
random value - it is random, and `kat_form_probe.c`/`kat_residual_probe.c`
print the measured side effects rather than a number.  The RDSEED vectors
are the strongest available: **SDM + a second implementation, no native
RDSEED execution**.  That is a labelled limitation, not a silent assumption.

Why the emulator returns success at all: the project hides RDSEED in CPUID
(tier 3, `docs/CAPABILITIES.md`) because the DRBG is not an architectural
entropy source.  A guest that executes the instruction without checking the
bit still gets a defined result - a DRBG seed with CF=1 - which is one of
the behaviours the architecture allows for the instruction.  The KAT pins
that contract; it cannot pin entropy quality, and the project does not claim
it.

### 2.6 XSAVEOPT: the skip freedom is a documented choice, and unobservable

`Xsave.c` now states it explicitly: XSAVEOPT *may* skip components that are
in the initial state or unchanged since the previous save (SDM Vol. 1
§13.7); this implementation always writes every RFBM-selected component and
marks it in XSTATE_BV.  That is a deliberate choice (the skip is an
optimisation, not a requirement).

A real XSAVEOPT guest cannot observe a difference it may rely on:

* every component the save area claims in `XSTATE_BV` is present, because
  the emulator writes exactly the components it marks;
* a component XSAVEOPT leaves unclaimed is one the SDM says software must
  not rely on (and a correct processor only skips it when the saved copy is
  still the current or initial state);
* after an `XRSTOR` of the area, hardware and the emulator restore the same
  architectural state.  The only difference is the optimisation decision
  itself, which the architecture makes non-deterministic.

The new `XSAVEOPT_SKIP_FREEDOM` check pins the coherence: a repeated
XSAVEOPT into the same area still yields `XSTATE_BV=3`, the area describes
the guest's current XMM state, and an XRSTOR64 restores it.  **Verdict: the
pinning is a documented choice; no defect.**

## 3. What the new vectors are, and the counts

| group | vectors | labels |
|---|---|---|
| MOVBE 16-bit CS | 4 | `MOVBE_CS16_LOAD16/STORE16/LOAD32/STORE32` |
| REX.W Mod=3 faults | 3 | `XSAVE_REG_OPERAND_REXW_UD`, `XRSTOR_REG_OPERAND_REXW_NOT_LFENCE`, `XSAVEOPT_REG_OPERAND_REXW_NOT_MFENCE` |
| 67 address-size | 12 | `*_ADDR32` |
| high registers, non-table | 31 | `HIGH_*` |
| RDRAND/RDSEED Mod!=3 | 2 | `RDRAND_MEM_UD`, `RDSEED_MEM_UD` |
| XSAVEOPT coherence | 1 | `XSAVEOPT_SKIP_FREEDOM` |
| generated per-opcode high table | 84 rows (42 opcodes x REX.R/REX.B) | `SSE41_HIGH_REGS` |

Measured structural counts (before -> after):

| quantity | before | after | where |
|---|---|---|---|
| `EmulatorKATForms.h` manifest rows | 72 | **124** | `EMULATOR_KAT_FORM_COUNT` |
| audited base forms (`EXPECTED_FORMS`) | 70 | **75** | `tools/kat_form_coverage.py` |
| 16-bit-CS audited forms | 0 | **4** | new tool rule |
| 67 address-size forms | 0 | **12** | new tool rule |
| high-register instructions | 0 | **27** | new tool rule |
| SSE4.1 main oracle rows | 1,048 | **1,048** (unchanged) | `mSse41Kat` |
| SSE4.1 per-opcode high rows | 0 | **84** | `mSse41HighKat` |
| `KAT_PASS` sites in `EmulatorKAT.c` | 211 | **265** | `tools/kat_registration.py` |
| run-time KAT checks | 215 | **269** | `[KAT] === Summary` |

`tools/kat_form_coverage.py` now enforces:

1. every `16-bit CS` row really decodes with the 16-bit operand-size rule
   (no REX, 16 default, 66 -> 32) and matches the four audited forms;
2. every `67 address-size` row really carries `0x67`, and the twelve
   audited forms all have a row;
3. every `REX.R`/`REX.B` row really sets that REX bit and extends the named
   ModR/M field to a register >= 8;
4. every instruction with a ModR/M operand has at least one high-register
   row, and every opcode in `mSse41Table[]` (except memory-only MOVNTDQA)
   has both a REX.R and a REX.B row in `mSse41HighKat`, with its declared
   `Rex`/`Reg`/`Rm` matching the bytes.

## 4. The KATs that failed: two vector defects, no emulator defect

Two of the new vectors failed during the round.  In both cases the native
oracle agreed with the emulator, so the **vector** was wrong.  No expected
value was changed to match the emulator.

### 4.1 `HIGH_PCMPGTQ_REXR`

```
[KAT] FAIL HIGH_PCMPGTQ_REXR: xmm8 mismatch
    xmm8 = 00 00 00 00 00 00 00 00 FF FF FF FF FF FF FF FF
[KAT] === Summary: 256 passed, 1 failed ===
[KAT] *** first failure: HIGH_PCMPGTQ_REXR at check 143 ***
```

* **Emulator output:** `xmm8 = 0x0000000000000000_FFFFFFFFFFFFFFFF`.
* **Oracle:** the same operands on Haswell:
  `PCMPGTQ xmm8,xmm1 (shared A/B) 0000000000000000FFFFFFFFFFFFFFFF`.
  The vector had reused the PCMPEQQ operand set, whose lane 0 operands are
  **equal** (0x1122334455667788 vs itself), so the correct answer is 0, not
  all-ones; lane 1 is `A negative > B negative`, all-ones.
* **Fix:** the operands were replaced with the PCMPGTQ oracle's own vector
  (lane 0 `0 > -1`, lane 1 `INT64_MAX > 0`), whose expected value is
  all-ones.  The expectation did not move; the input did.

### 4.2 `HIGH_PCMPISTRM_REXR`

```
[KAT] FAIL HIGH_PCMPISTRM_REXR: xmm8 mismatch
[KAT] === Summary: 265 passed, 1 failed ===
[KAT] *** first failure: HIGH_PCMPISTRM_REXR at check 152 ***
```

* **Emulator output:** xmm8 still held the A operand; the instruction had
  written its mask elsewhere.
* **Oracle:** SDM Vol. 2B, PCMPISTRM/PCMPESTRM: the destination is **XMM0**
  (implicit), not the ModR/M.reg operand; the existing `PCMPISTRM_MEM` /
  `PCMPESTRM_MEM` vectors already assert XMM0 for that reason.
* **Fix:** the check now reads XMM0.  The same class in the companion
  `HIGH_PCMPESTRM_REXR` check was corrected before it ran.  The two checks
  still prove REX.R/REX.B because the mask depends on the high *source*
  registers (A in XMM8/XMM9, B in XMM1/XMM2).

Both are development-time vector defects, found by the new tests.  They are
recorded here so they are not mistaken for emulator findings.

## 5. Proof

Bochs 3.1.devel, OVMF `CiLauncher` diag firmware built from this tree
(`prepare-ovmf.ps1 -Variant diag`), **one CPU**, 1 GiB, no guest image.  The
KAT runs at driver entry, before `VMXON`.

| item | value |
|---|---|
| firmware `OVMF-ci-diag.fd` | 4,194,304 B, sha256 `E072FB27A3F5272BAA1603AE641DC1C23337ACEBCD892124B524CA3959BE98B0` |
| Bochs `tmp/p15run/bochs/bochs.exe` | sha256 `0C8D1F7F0116D5342F83C5BEE5B5D0B88F1213D371686A56ABE6CF0901752F05` |
| VGA BIOS | `edkenv/Bochs/bochs/bios/VGABIOS-lgpl/VGABIOS-lgpl-latest.bin` |

Before (V61 final, `docs/V61_KAT_FORM_COVERAGE.md` §6): **215 passed, 0
failed**, 72 manifest rows, 211 `KAT_PASS` sites, on both models.

After, both models:

| CPU model | KAT summary | forms | high rows | COM1 fingerprint | exit-summary |
|---|---|---|---|---|---|
| `core2_penryn_t9600` | **269 passed, 0 failed** | `124 emulated forms each have a passing vector` | `84 SSE4.1 high-register rows match the Bochs oracle` | `CI-LAUNCHER: guest workload done - halting` | `[Sse42Hv] exit-summary why=ebs total=190 ...` |
| `core2_duo_merom_t7700` | **269 passed, 0 failed** | `124 emulated forms each have a passing vector` | `84 SSE4.1 high-register rows match the Bochs oracle` | `CI-LAUNCHER: guest workload done - halting` | `[Sse42Hv] exit-summary why=ebs total=212 ...` |

All 54 new labels appear as `[KAT] PASS` in both COM2 captures (53
hand-written plus `SSE41_HIGH_REGS`; the 84 generated rows are one label,
and `FORM_COVERAGE` is the pre-existing structural check).  Both captures also reach the guest workload through
the deferred `VMLAUNCH`, and the guest's own emulated
`popcnt(0x12345678)=13` / `crc32c(0x9ABCDEF0,0x11223344)=0x92A950E4` lines
are unchanged.  The `AP proof FAIL` line is the 1-CPU rig reporting the
2-CPU proof arm, present in the baseline too (V61 §6).

Local capture hashes (this round's run record, not committed):

* Penryn COM1 `67A051CF...A680F3`, COM2 `69B3D3B3...4C1728`.
* Merom COM1 `E745F722...607E09`, COM2 `E481F6A3...1DFA6A`.

## 6. What stays emulator-only

* **MOVBE 16-bit execution.**  The encoding, operand-size rule and
  byte-swap are independent; the 16-bit CS execution is Bochs-only (no
  16-bit CS from Win64 user mode).
* **RDSEED values.**  No RDSEED silicon here; the architectural side
  effects are SDM + Bochs, the random value is not pinnable.
* **XSAVEOPT skip behaviour.**  The choice is ours; the SDM makes the skip
  optional, and a guest that follows the architecture restores the same
  state.
* **The emulator has never executed on the target Core 2.**  The oracle
  values are hardware-derived; the execution is Bochs-derived.

## 7. Gates

Run for this round (all pass):

```
python tools/kat_form_coverage.py     # 124 rows, 84 high rows, every form has a vector
python tools/kat_registration.py      # 194 definitions, 189 called, 265 KAT_PASS sites, clean
python tools/kat_row_counts.py        # 1048 / 1049 / 17 tables and the documents agree
```

`hw/blobs` is unchanged and the DUET FV contains no `Sse42Hv`/`EmulatorKAT`
strings, so no repin is due (verified with an ASCII scan of
`hw/blobs/duet/fv/DUETEFIMAINFV.Fv`).  The V62 proof ran without touching
`hw/bochs/` (still the pinned series 17) or the DUET patches (still 13).

## 8. Current-state lines another agent needs to update

This round was told not to edit `AGENTS.md`, `docs/CAPABILITIES.md`,
`README.md`, `docs/CI.md`, `docs/ISA_BASELINE.md` or `docs/wiki/*`.  The
measured values above supersede these current-state quotes (exact lines in
the hand-off report):

* `docs/CAPABILITIES.md`: `215 passed, 0 failed` and `static floor 211`
  (§"Does any tier-2 feature lack KAT coverage?"), `72 manifest rows, 70
  audited forms`, and the same numbers in the platform/component tables.
* `docs/CI.md`: the KAT total and the static floor sentences.
* `README.md`: the KAT count where it quotes the battery total.
* `docs/wiki/*`: the battery total and the form table.
* `AGENTS.md`: only if it quotes the total; the local-invariant list itself
  is unchanged.
