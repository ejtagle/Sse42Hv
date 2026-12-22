# SSE4.1 emulation — scope, count and how to audit it

**Outcome:** all 49 of the SDM's SSE4.1 mnemonics are emulated, so
`CPUID.01H:ECX.SSE4_1 = 1` is an honest promise on a 65 nm Core 2 that raises
`#UD` for all of them.

This branch (`sse41-full`) completes the SSE4.1 emulation so that
`CPUID.01H:ECX.SSE4_1 = 1` is an honest promise on a 65 nm Core 2
(Conroe/Kentsfield: VT-x + Intel 64, no SSE4.1), where every SSE4.1
instruction raises `#UD` on real silicon.

Before this work the driver advertised SSE4.1 but only implemented 6 of the
SDM's 49 SSE4.1 mnemonics; the other 43 encodings trapped `#UD` →
`EFI_UNSUPPORTED` → `#UD` re-injected into a guest that CPUID had told the
instruction exists (kernel mode = bugcheck, user mode = crash).

## Count: the SDM's SSE4.1 set vs what is implemented

The Intel SDM's SSE4.1 instruction set is **49 mnemonics**.  This driver
implements all 49:

| Where | Mnemonics | Count |
|---|---|---|
| `hw/emu/Emulator.c` (pre-existing handlers) | `PCMPEQQ`, `PBLENDW`, `PTEST`, `PMULLD`, `PINSRD/Q`, `PEXTRD/Q` | 6 |
| `hw/emu/Emulator.c` SSE4.1 table (this work) | see the table below | 43 |
| **Total** | | **49** |

The 43 table entries correspond to **41 distinct opcodes** (the SSE4.1 set
minus the 6 pre-existing ones) because `PINSRQ`/`PEXTRQ` share the
`66 0F 3A 22` / `66 0F 3A 16` encodings with `PINSRD`/`PEXTRD` and are selected
by `REX.W`.  Two additional **SSE2** forms (`PINSRW` 66 0F C4, `PEXTRW`
66 0F C5) are implemented in the same table as a completeness measure; they are
not part of SSE4.1 and are not counted above.

A future audit can check the count in three ways:

1. `EmulatorSse41OpcodeCount()` returns the table size (43); the boot-time KAT
   `SSE41_COVERAGE` fails if it is not 43.
2. `hw/emu/EmulatorKATSse41.h` has one or more rows per opcode, and the KAT
   `SSE41_KAT` replays them all through the emulator.
3. `scripts/sse41_diff.cc` prints a per-instruction case/divergence table.

## Opcode map (authoritative bytes)

Taken from the SDM opcode maps and cross-checked against Bochs's decoder
tables (`cpu/decoder/fetchdecode_opmap_0f38.cc`, `_0f3a.cc`).

| Opcode | Instruction | Notes |
|---|---|---|
| `66 0F 3A 08` | `ROUNDPS xmm1, xmm2/m128, imm8` | Type 4 (aligned m128) |
| `66 0F 3A 09` | `ROUNDPD xmm1, xmm2/m128, imm8` | Type 4 |
| `66 0F 3A 0A` | `ROUNDSS xmm1, xmm2/m32, imm8` | lane 0 only |
| `66 0F 3A 0B` | `ROUNDSD xmm1, xmm2/m64, imm8` | lane 0 only |
| `66 0F 3A 0C` | `BLENDPS xmm1, xmm2/m128, imm8` | Type 4 |
| `66 0F 3A 0D` | `BLENDPD xmm1, xmm2/m128, imm8` | Type 4 |
| `66 0F 3A 14` | `PEXTRB r/m8, xmm1, imm8` | `imm8[3:0]` |
| `66 0F 3A 15` | `PEXTRW r/m16, xmm1, imm8` | `imm8[2:0]` |
| `66 0F 3A 16` | `PEXTRD r/m32, xmm1, imm8` | `REX.W` → `PEXTRQ r/m64`, `imm8[0]` |
| `66 0F 3A 17` | `EXTRACTPS r/m32, xmm1, imm8` | `imm8[1:0]` |
| `66 0F 3A 20` | `PINSRB xmm1, r/m8, imm8` | low byte of r32 |
| `66 0F 3A 21` | `INSERTPS xmm1, xmm2/m32, imm8` | `imm8[5:4]` dst, `[7:6]` src, `[3:0]` zero mask |
| `66 0F 3A 22` | `PINSRD xmm1, r/m32, imm8` | `REX.W` → `PINSRQ`, `imm8[0]` |
| `66 0F 3A 40` | `DPPS xmm1, xmm2/m128, imm8` | Type 4 |
| `66 0F 3A 41` | `DPPD xmm1, xmm2/m128, imm8` | Type 4 |
| `66 0F 3A 42` | `MPSADBW xmm1, xmm2/m128, imm8` | Type 4, `imm8[2:0]` |
| `66 0F 38 10` | `PBLENDVB xmm1, xmm2/m128, <XMM0>` | Type 4 |
| `66 0F 38 14` | `BLENDVPS xmm1, xmm2/m128, <XMM0>` | Type 4 |
| `66 0F 38 15` | `BLENDVPD xmm1, xmm2/m128, <XMM0>` | Type 4 |
| `66 0F 38 20` | `PMOVSXBW xmm1, xmm2/m64` | Type 5 (no alignment) |
| `66 0F 38 21` | `PMOVSXBD xmm1, xmm2/m32` | Type 5 |
| `66 0F 38 22` | `PMOVSXBQ xmm1, xmm2/m16` | Type 5 |
| `66 0F 38 23` | `PMOVSXWD xmm1, xmm2/m64` | Type 5 |
| `66 0F 38 24` | `PMOVSXWQ xmm1, xmm2/m32` | Type 5 |
| `66 0F 38 25` | `PMOVSXDQ xmm1, xmm2/m64` | Type 5 |
| `66 0F 38 28` | `PMULDQ xmm1, xmm2/m128` | Type 4 |
| `66 0F 38 2A` | `MOVNTDQA xmm1, m128` | memory-only, **unconditional** 16-byte alignment |
| `66 0F 38 2B` | `PACKUSDW xmm1, xmm2/m128` | Type 4 |
| `66 0F 38 30` | `PMOVZXBW xmm1, xmm2/m64` | Type 5 |
| `66 0F 38 31` | `PMOVZXBD xmm1, xmm2/m32` | Type 5 |
| `66 0F 38 32` | `PMOVZXBQ xmm1, xmm2/m16` | Type 5 |
| `66 0F 38 33` | `PMOVZXWD xmm1, xmm2/m64` | Type 5 |
| `66 0F 38 34` | `PMOVZXWQ xmm1, xmm2/m32` | Type 5 |
| `66 0F 38 35` | `PMOVZXDQ xmm1, xmm2/m64` | Type 5 |
| `66 0F 38 38` | `PMINSB xmm1, xmm2/m128` | signed bytes |
| `66 0F 38 39` | `PMINSD xmm1, xmm2/m128` | signed dwords |
| `66 0F 38 3A` | `PMINUW xmm1, xmm2/m128` | unsigned words |
| `66 0F 38 3B` | `PMINUD xmm1, xmm2/m128` | unsigned dwords |
| `66 0F 38 3C` | `PMAXSB xmm1, xmm2/m128` | signed bytes |
| `66 0F 38 3D` | `PMAXSD xmm1, xmm2/m128` | signed dwords |
| `66 0F 38 3E` | `PMAXUW xmm1, xmm2/m128` | unsigned words |
| `66 0F 38 3F` | `PMAXUD xmm1, xmm2/m128` | unsigned dwords |
| `66 0F 38 41` | `PHMINPOSUW xmm1, xmm2/m128` | Type 4 |
| `66 0F C4` | `PINSRW xmm1, r/m16, imm8` | SSE2, `imm8[2:0]` |
| `66 0F C5` | `PEXTRW r32, xmm1, imm8` | SSE2, register-only |

Beware the two `PMIN*`/`PMAX*` blocks: `PMINUW`/`PMINUD` are `3A`/`3B` and
`PMAXSB`/`PMAXSD` are `3C`/`3D` (they are *not* `38/39/3F/3E` as one might
guess from the first two of each group), and `PMOVSXWD/WQ/DQ` are
`23/24/25` (`PMOVZX*`: `33/34/35`).

## How the correctness was established

`scripts/sse41_diff.cc` is a differential harness with the same structure as
`scripts/pcmpxstr_diff.cc`:

* **Oracle**: a verbatim transcription of Bochs's handlers
  (`cpu/sse.cc`, `cpu/sse_pfp.cc`, `cpu/sse_move.cc`, `cpu/simd_int.h`,
  `cpu/simd_pfp.h`) with Bochs's SoftFloat (`cpu/softfloat3e`) linked in
  unchanged, including Bochs's `mxcsr_to_softfloat_status_word{,_imm_override}`
  so the ROUND rounding-mode / suppress bits and DPPS/DPPD's MXCSR flag
  behaviour are exactly what Bochs implements.
* **DUT**: `hw/emu/EmulatorSse41.h` + `hw/emu/EmulatorSse41Fp.h`, the same headers the
  driver compiles (the emulator's FP cores are an independent integer
  implementation of IEEE-754, not SoftFloat).
* Compared: the full 16-byte destination, the extracted GPR value, and the six
  MXCSR exception-flag bits.

Build and run:

```
powershell -ExecutionPolicy Bypass -File scripts\build_sse41_diff.ps1
..\..\tmp\sse41_diff\sse41_diff.exe                 # per-instruction table
..\..\tmp\sse41_diff\sse41_diff.exe --fp-fuzz 20000000
..\..\tmp\sse41_diff\sse41_diff.exe --sweep <rc> <suppress> 26   # exhaustive f32 ROUND
..\..\tmp\sse41_diff\sse41_diff.exe --emit-kat hw/emu/EmulatorKATSse41.h
```

Results on this branch:

* instruction-level differential: **4,587,520 cases, 0 divergences**
  (every imm8 value for the immediate-carrying forms; 131,072 operand patterns
  for the others; register and memory forms; MXCSR RC/DAZ/FZ variants);
* FP-primitive fuzz: **12,000,000 cases, 0 divergences**
  (f32/f64 mul/add/round-to-int against SoftFloat, all four rounding modes,
  DAZ, FZ, suppress);
* exhaustive ROUND sweep: **all 2^32 single-precision bit patterns for each of
  the 8 (rounding mode, suppress) configurations**, plus 2^26 random doubles
  each: 34,359,738,368 + 536,870,912 cases, **0 divergences**.

The in-guest KAT replays the **1,048 rows** of the SSE4.1 oracle table
(`hw/emu/EmulatorKATSse41.h`) - one instruction per row, so 1,048 instruction replays,
not a count of opcodes - through the real emulator at boot.  The table covers
every opcode in register form, memory form, and the `REX.W` forms; `SSE41_KAT`
fails the boot if any row diverges, and the KAT logs
`[KAT] 1048 SSE4.1 oracle rows` so CI's COM2 capture carries the number.  The
PCMPxSTRx table is a separate table with **1,049 rows**, replayed by the
`PCMPXSTR_*` KATs.  `SSE41_COVERAGE`, `SSE41_ALIGN_*`, `SSE41_PEXTRW_C5_MEM`,
`SSE41_FP_XM` and `SSE41_PINSRQ_PEXTRQ` pin the table size, the Type-4/Type-5
alignment split (including `MXCSR.MM`), the 0F C5 register-only rule, the #XM
path, and the `pinsrq`/`pextrq` fix.

## Hardware cross-check

Bochs and SoftFloat are an oracle, not silicon, so the model was also compared
against the real SSE4.1 instructions this host executes: DPPS, DPPD and ROUNDPS
over random operands and every rounding-mode / suppress / DAZ / FZ combination,
comparing both the result and the MXCSR flag bits.  **433,664 cases, 0
divergences from Intel hardware.**  (That check needs a host with SSE4.1; it is
a development aid, not part of the shipped test.)

The hardware path is kept: `scripts/sse41_diff.cc --hw-rows
<file>` replays a row file in the KAT's own terms (`op imm mxcsr A B table_out
table_flags`) through the driver model *and* through the host CPU, and reports
model-vs-table, hardware-vs-model and hardware-vs-table per row.  It is what
settled the v50 KAT audit's DPPS/DPPD and denormal-flag questions (see
`docs/V50_KAT_AUDIT_RESPONSE.md`).  Build it with
`scripts/build_sse41_diff.ps1` (the harness now compiles with `-msse4.1`).

## Rig results (no-regression proof only)

Driver `Sse42HvDxe_sse41lin.efi` sha256 `D7E03A49...A117DC`, containers
`lb_sse41-lin.bin` (`9065D3EA...21B4E`) and `lb_sse41-s3.bin`
(`CA6CB167...F5450`):

| Rig | Result | Wall | Exit |
|---|---|---|---|
| OVMF, 2 CPUs, /init | `Run /init`, 2 CPUs, KAT **119 passed / 0 failed**, `S3 ARMED` | 88.3 s | -1 (killed after marker) |
| Clover, 2 CPUs, /init | `Run /init`, 2 CPUs, KAT **119 / 0**, `S3 ARMED` | 119.8 s | -1 |
| Clover, 1 CPU, S3 | `S3INIT: WAKE-OK`, KAT **119 / 0**, `check_CR0` 0 / gate 0 / resets 0 | 173.7 s | -1 |

(`exit -1` is the runner terminating Bochs once the stop marker is seen; the
marker and the guest's own log lines are the pass condition.)

## The testing limit, stated plainly

The rigs are Bochs systems modelling a **Penryn (`core2_penryn_t9600`)** CPU,
where SSE4.1 is native *in the model* - no rig is real silicon - so the
`#UD` exit never fires for these opcodes and the emulator is **not executed**
by a rig boot.  The rigs prove only that the completed driver does not regress
the existing guests.  Correctness of the emulation itself is established by the
host differential harness and the boot-time KAT (which drives the emulator
directly, independent of whether the host #UDs).

## `pinsrq`/`pextrq`

`EmuPinsrd`/`EmuPextrd` decoded `REX.W` `66 0F 3A 22` / `16` as the 32-bit
form, silently truncating to the low half, using lane `imm8[1:0]` instead of
`imm8[0]`, and (for `pextrq`) writing only four bytes.  They now honour
`REX.W` (64-bit GPR source/destination, `m64` memory, lane `imm8[0]`), and
`SSE41_PINSRQ_PEXTRQ` round-trips `0x123456789ABCDEF0` through both.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 81c8884 | build: move the instruction emulator into hw/emu/ (source-tree step 2/4) |
| 2026-12-07 | cc4e53f | docs(ci): count KAT rows from the code, and gate the GPT/ESP and PCI-VGA jobs |
| 2026-12-06 | d6d6c6e | docs: align shadow paging, WinPE wording, XSAVE and KAT counts |
| 2026-12-03 | 48cf167 | v50: KAT-audit adjudication, AESIMC operand fix, crypto KAT coverage |
| 2026-12-01 | 8d86352 | test(sse41): fix KAT row generation and record the rig evidence |
| 2026-12-01 | 845e783 | feat(sse41): implement the complete SSE4.1 instruction set (43 opcodes) |
