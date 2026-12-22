# Emulated instructions

The driver advertises a CPU that is newer than the silicon, so the instruction
set it advertises is a **contract it has to keep**.  This page is that contract
as a table by encoding.  The authoritative sources are
[`docs/EMULATED_POPCNT.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/EMULATED_POPCNT.md)
(POPCNT, per encoding),
[`SSE41.md`](https://github.com/ejtagle/Sse42Hv/blob/master/SSE41.md) (the SSE4.1
opcode map) and the emulator itself
([`hw/emu/Emulator.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/emu/Emulator.c),
[`hw/emu/EmulatorSse41.h`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/emu/EmulatorSse41.h),
[`hw/emu/EmulatorPcmpxstr.h`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/emu/EmulatorPcmpxstr.h),
[`hw/emu/Xsave.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/emu/Xsave.c)).  The tables
below were copied from those files; if a table here and its
source disagree, the source is right.

## 1. How an emulated instruction runs

The guest executes the instruction; the real CPU raises `#UD` because the
feature bit is clear on the silicon; the exception is intercepted (the `#UD`
exit), the dispatcher decodes the instruction, reads the saved GPR/XMM state,
emulates it, and resumes the guest **at the next instruction**.  A memory
operand is translated by walking the guest's own page tables in software, because
VMX root runs on the driver's identity CR3
([`hw/guest/GuestMemory.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/guest/GuestMemory.c)).
A fault the emulator must not swallow is re-injected: the emulator returns
`EFI_UNSUPPORTED` and the dispatcher re-injects `#UD` with RIP still at the start
of the instruction.

Two rules make this honest:

* **the whole feature set the CPUID bit advertises is implemented**, not a
  subset - which is why SSE4.1 was completed (49 of the SDM's 49 mnemonics)
  before it was advertised on 65 nm parts;
* **every accepted encoding is pinned at boot**, per encoding rather than per
  mnemonic, because the OS executes an encoding, not a mnemonic name, and a
  decoder that silently drops a prefix or an operand width produces a wrong
  result with no fault at all.

### The boot-time KAT is the enforcement

The tables below are walked by the KAT suite **before VMXON**, on every boot.  A
mismatch fails the KAT, the driver entry point returns an error and the guest is
**not launched** - the same fail-closed contract as everything else in
[Architecture](Architecture) §10.  There is no warn-and-continue path.

| Table | Boot KAT | What a failure means |
|---|---|---|
| POPCNT, 17 encodings | `POPCNT_ENCODINGS` | a decoder regression (prefix, width, addressing, or a form that must fault) |
| SSE4.1, 43 table opcodes | `SSE41_KAT` (the generated oracle rows) plus `SSE41_COVERAGE` (table size), `SSE41_ALIGN_*`, `SSE41_PINSRQ_PEXTRQ`, `SSE41_NO_66_UD` | an emulator regression or an advertised-but-missing opcode |
| CRC32, PCMPESTRI/M, PCMPISTRI/M, PCMPGTQ | `CRC32_*`, `PCMPESTRI_*`, `PCMPISTRI_*`, `PCMPISTRM_*`, `PCMPGTQ_signed` | a wrong checksum, string-compare result or flag |
| XSAVE / XRSTOR / XGETBV / XSETBV | `XSAVE_*`, `XGETBV_CPL`, `XSETBV_EXIT_NO_RIP_ADVANCE` | a wrong state layout, mask or `#GP`/`#UD` condition |

The KAT total is measured per run and deliberately not repeated here; see
[`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md), "The
KAT total".

### KAT parity per backend

The **Intel VT-x** backend runs the full battery on every boot: the CI rig
measures **269 passed, 0 failed** (static floor 265) on Penryn and the same
total on Merom, and a mismatch refuses the launch.  The **AMD-V (SVM)** backend
runs the same emulator battery before its gate and adds the SVM-specific checks
that exist today: the CR-policy table **35/35**, the length decoder **100/100**
real encodings, and the M2/M3a/M3b, `EVENTINJ` and HSAVE checks.  It does **not**
yet have full parity - the mask/entry-state KAT, the GPR/XMM register-file
canary and the AP-park KAT are listed as open in
[`docs/SVM_DESIGN.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/SVM_DESIGN.md) §13.7 -
and the backend is Bochs-only and runtime-selected (one image; the gate installs it on AMD).  A green SVM
bring-up run is not a KAT-parity claim.

The **launched** guest is the one that matters, and it exercises the
emulator itself: the launch VMCB intercepts `#UD` (`BIT6`), so the proof
launcher, running after `ExitBootServices`, reads `CPUID.1H:ECX[20]=0` (no
SSE4.2) and still gets `popcnt(0x12345678)=13` and
`crc32c(0x9ABCDEF0,0x11223344)=0x92A950E4` from the emulator, then prints
`AP proof PASS`.  In Bochs the required `boot-linux-amd` arm boots Linux
6.10.14 to `/init` with 2 CPUs (the OS starts its own AP), so the emulation is
exercised by a real OS-facing guest as well as by the synthetic proof.

## 2. POPCNT - 17 encodings, one table

`F3 0F B8 /r`.  Operand size: `66` selects 16 bits, `REX.W` selects 64, otherwise
32; `REX.W` wins when both are present.  Every row checks the **whole**
destination GPR and the **whole** RFLAGS value, not just the count.  The
expected values are plain integer popcounts of the operand patterns, not values
taken from the emulator.

| # | Row | Bytes | Form | What the row pins | Count |
|---|---|---|---|---|---|
| 1 | `POPCNT_R32_RR` | `F3 0F B8 C3` | `popcnt eax, ebx` | the basic dispatch | 16 |
| 2 | `POPCNT_R64_RR` | `F3 48 0F B8 C3` | `popcnt rax, rbx` | `REX.W` selects the 64-bit count | 32 |
| 3 | `POPCNT_R16_RR` | `66 F3 0F B8 C3` | `popcnt ax, bx` | low-16-bit count; destination upper 48 bits preserved | 4 |
| 4 | `POPCNT_R32_MEM` | `F3 0F B8 03` | `popcnt eax, dword [rbx]` | memory path, 4-byte read | 12 |
| 5 | `POPCNT_R64_MEM` | `F3 48 0F B8 03` | `popcnt rax, qword [rbx]` | memory path, 8-byte read | 44 |
| 6 | `POPCNT_R16_MEM` | `66 F3 0F B8 03` | `popcnt ax, word [rbx]` | memory path, 2-byte read; upper bits preserved | 4 |
| 7 | `POPCNT_R64_RR_66_REXW` | `66 F3 48 0F B8 C3` | `popcnt rax, rbx` | `REX.W` beats `66` | 32 |
| 8 | `POPCNT_R32_FS` | `F3 64 0F B8 04 25 00 00 00 80` | `popcnt eax, dword [fs:0xffffffff80000000]` | `FS_BASE` added | 12 |
| 9 | `POPCNT_R32_GS` | `F3 65 0F B8 04 25 00 00 00 80` | `popcnt eax, dword [gs:0xffffffff80000000]` | `GS_BASE` added (the kernel's real case) | 2 |
| 10 | `POPCNT_R32_67_FS` | `F3 67 64 0F B8 04 25 00 00 00 80` | `popcnt eax, dword [fs:0x80000000]` | `67` zero-extends the offset **before** the base is added | 12 |
| 11 | `POPCNT_R32_REX_REPEAT` | `F3 40 40 0F B8 C0` | `popcnt eax, eax` | two REX prefixes are legal, only the last is effective | 16 |
| 12 | `POPCNT_R32_F3_REPEAT` | `F3 F3 0F B8 C3` | `popcnt eax, ebx` | repeated mandatory `F3` is legal and redundant | 16 |
| 13 | `POPCNT_R32_REXR` | `F3 44 0F B8 C3` | `popcnt r8d, ebx` | `REX.R` extends the destination register | 16 |
| 14 | `POPCNT_R64_GS` | `F3 65 48 0F B8 04 25 00 00 00 80` | `popcnt rax, qword [gs:0xffffffff80000000]` | 64-bit form of the kernel's `gs:` case | 34 |
| 15 | `POPCNT_UD_NO_F3` | `0F B8 C3` | unassigned | **`#UD`**: `0F B8` is not POPCNT without the mandatory `F3`; must not retire | - |
| 16 | `POPCNT_UD_LOCK` | `F0 F3 0F B8 C3` | `lock popcnt` | **`#UD`**: POPCNT is not a lockable instruction | - |
| 17 | `POPCNT_R32_ZERO` | `F3 0F B8 C3` | `popcnt eax, ebx` | `ZF=1` when the count is zero, with the same flag clears | 0 |

The memory rows are discriminating on purpose: `FS.base` points at buffer A
(`0F 00 0F 0F FF FF FF FF 00 ...`) and `GS.base` at buffer B
(`03 00 00 00 FF FF FF FF 00 ...`), and the three read widths give different
counts from the same bytes (4 / 12 / 44 for A, 2 / 2 / 34 for B), so ignoring an
override or reading the wrong width changes the result.  The `67` row is built so
that the zero-extended offset lands on A and the sign-extended one does not.
The bytes were also decoded with NASM 3.02's `ndisasm -b 64`, which does not
share the driver's decoder, and it reproduces the intended forms
([`docs/EMULATED_POPCNT.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/EMULATED_POPCNT.md)).

### What the POPCNT table does not cover

Named in
[`docs/EMULATED_POPCNT.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/EMULATED_POPCNT.md)
§5, and repeated so the gap is visible from here:

* **16-bit and 32-bit mode forms** have separate hand-written KATs
  (`POPCNT16_MEM_VM86`, `POPCNT32_MEM_VM86_66`, `POPCNT32_SSDI_VM86`,
  `POPCNT32_MEM_ABS_MODE32`, `POPCNT32_MEM_ABS_DSBASE_MODE32`,
  `DECODE_16BIT_ADDR67`, `DECODE_REPEATED_REX`) - they are not rows of the
  long-mode table;
* **RIP-relative `[rip+disp32]`**: no row.  The effective address depends on the
  instruction's own location, and there is no portable synthetic base; the
  generic resolver is covered by other memory rows;
* **`REX.B`/`REX.X` addressing-register extensions**: `REX.B` on the register
  source is pinned by `POPCNT64_REXB_R11`; a `[r8+...]`/`[rbx+r9*...]` POPCNT is
  decoded but not pinned by this table;
* **CS/DS/ES/SS overrides**: in 64-bit mode those bases are zero, so only FS/GS
  are architecturally meaningful and covered;
* **the segment-base read in a live guest**: the KAT supplies FS/GS through a
  synthetic hook; the production path reads `VMCS_GUEST_FS_BASE`/`GS_BASE`, and
  that `VMREAD` is exercised only by a live guest;
* **a POPCNT memory operand that page-faults**: that is the walker's contract,
  pinned by the guest-memory KATs.

## 3. SSE4.2 - CRC32, PCMPxSTRx, PCMPGTQ

`CPUID.01H:ECX[20]`.  No Core 2 has SSE4.2, so every one of these is emulated on
every accepted processor.

| Encoding | Instruction | Operand notes | Pinned by |
|---|---|---|---|
| `F2 0F 38 F0 /r` | `CRC32 r32, r/m8` | byte source; a REX prefix means SPL/BPL/SIL/DIL, none means AH/CH/DH/BH | `CRC32_byte_A`, `CRC32_byte_R8B`..`R15B`, `CRC32_byte_AH_norex`..`DH_norex`, `CRC32_byte_SPL_rex`..`DIL_rex` |
| `F2 0F 38 F1 /r` | `CRC32 r32, r/m32` | 32-bit source, little-endian | `CRC32_dword` |
| `66 F2 0F 38 F1 /r` | `CRC32 r32, r/m16` | 16-bit source, zero-extended in the register case | `CRC32_word` |
| `F2 REX.W 0F 38 F1 /r` | `CRC32 r64, r/m64` | 64-bit source; without it the Windows kernel's checksums were silently half-computed | `CRC32_dword`, `CRC32_word` (the REX.W path) |
| `66 0F 3A 60 /r ib` | `PCMPESTRM xmm1, xmm2/m128, imm8` | explicit length; writes XMM0 | the table-driven PCMPxSTRx KAT (every `imm8` of every form, including the `*M` outputs) |
| `66 0F 3A 61 /r ib` | `PCMPESTRI xmm1, xmm2/m128, imm8` | explicit length; writes ECX | `PCMPESTRI_equal_any`, `PCMPXSTR_MODE16`, table-driven PCMPxSTRx |
| `66 0F 3A 62 /r ib` | `PCMPISTRM xmm1, xmm2/m128, imm8` | implicit length; writes XMM0 | `PCMPISTRM_equal_any`, table-driven PCMPxSTRx |
| `66 0F 3A 63 /r ib` | `PCMPISTRI xmm1, xmm2/m128, imm8` | implicit length; writes ECX | `PCMPISTRI_equal_any`, `PCMPISTRI_MEM_RAX`, `PCMPISTRI_byte_ranges_signed`, `PCMPISTRI_word_*`, table-driven PCMPxSTRx |
| `66 0F 38 37 /r` | `PCMPGTQ xmm1, xmm2/m128` | signed 64-bit compare | `PCMPGTQ_signed` |

The string compares implement both element sizes (`imm8[0]`), the signed and
unsigned comparisons (`imm8[1]`), the four aggregation modes, `*I` versus `*M`
output, and the `imm8[6]` mask form - the details and the oracle are in
[`hw/emu/EmulatorPcmpxstr.h`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/emu/EmulatorPcmpxstr.h)
and `scripts/pcmpxstr_diff.cc`.

## 4. SSE4.1 - 49 mnemonics

`CPUID.01H:ECX[19]`.  Native on 45 nm Core 2, emulated on 65 nm parts, where
every SSE4.1 instruction raises `#UD` on real silicon.  The SDM's SSE4.1 set is
**49 mnemonics**.  Six were implemented before the SSE4.1 table existed and have
dedicated handlers - and two of those (`PINSRD`/`PINSRQ`, `PEXTRD`/`PEXTRQ`)
share one encoding each, selected by `REX.W`; the rest are table entries.
`EmulatorSse41OpcodeCount()` returns the table size and the `SSE41_COVERAGE` KAT
fails if it is not 43
([`SSE41.md`](https://github.com/ejtagle/Sse42Hv/blob/master/SSE41.md) states
the count and the 41-distinct-opcode arithmetic).

The table below is the implementation map: every SSE4.1 encoding, plus the two
SSE2 forms implemented in the same table for completeness.  The bytes are the
SDM's, cross-checked against Bochs's decoder tables; the note column is the
operand/alignment rule the emulator enforces.  "Type 4" means the memory form
requires 16-byte alignment (`#GP(0)` otherwise, with `MXCSR.MM`-dependent
faulting); "Type 5" means it does not.

| Opcode | Instruction | Notes | Handler |
|---|---|---|---|
| `66 0F 38 29 /r` | `PCMPEQQ xmm1, xmm2/m128` | Type 4 | dedicated |
| `66 0F 3A 0E /r ib` | `PBLENDW xmm1, xmm2/m128, imm8` | Type 4 | dedicated |
| `66 0F 38 17 /r` | `PTEST xmm1, xmm2/m128` | Type 4 | dedicated |
| `66 0F 38 40 /r` | `PMULLD xmm1, xmm2/m128` | Type 4 | dedicated |
| `66 0F 3A 22 /r ib` | `PINSRD xmm1, r/m32, imm8` (`REX.W` -> `PINSRQ`) | `imm8[1:0]`; `imm8[0]` for the qword form | dedicated |
| `66 0F 3A 16 /r ib` | `PEXTRD r/m32, xmm1, imm8` (`REX.W` -> `PEXTRQ`) | `imm8[1:0]`; `imm8[0]` for the qword form | dedicated |
| `66 0F 3A 08` | `ROUNDPS xmm1, xmm2/m128, imm8` | Type 4 | table |
| `66 0F 3A 09` | `ROUNDPD xmm1, xmm2/m128, imm8` | Type 4 | table |
| `66 0F 3A 0A` | `ROUNDSS xmm1, xmm2/m32, imm8` | lane 0 only | table |
| `66 0F 3A 0B` | `ROUNDSD xmm1, xmm2/m64, imm8` | lane 0 only | table |
| `66 0F 3A 0C` | `BLENDPS xmm1, xmm2/m128, imm8` | Type 4 | table |
| `66 0F 3A 0D` | `BLENDPD xmm1, xmm2/m128, imm8` | Type 4 | table |
| `66 0F 3A 14` | `PEXTRB r/m8, xmm1, imm8` | `imm8[3:0]` | table |
| `66 0F 3A 15` | `PEXTRW r/m16, xmm1, imm8` | `imm8[2:0]` | table |
| `66 0F 3A 17` | `EXTRACTPS r/m32, xmm1, imm8` | `imm8[1:0]` | table |
| `66 0F 3A 20` | `PINSRB xmm1, r/m8, imm8` | low byte of r32 | table |
| `66 0F 3A 21` | `INSERTPS xmm1, xmm2/m32, imm8` | `imm8[5:4]` dst, `[7:6]` src, `[3:0]` zero mask | table |
| `66 0F 3A 40` | `DPPS xmm1, xmm2/m128, imm8` | Type 4 | table |
| `66 0F 3A 41` | `DPPD xmm1, xmm2/m128, imm8` | Type 4 | table |
| `66 0F 3A 42` | `MPSADBW xmm1, xmm2/m128, imm8` | Type 4, `imm8[2:0]` | table |
| `66 0F 38 10` | `PBLENDVB xmm1, xmm2/m128, <XMM0>` | Type 4 | table |
| `66 0F 38 14` | `BLENDVPS xmm1, xmm2/m128, <XMM0>` | Type 4 | table |
| `66 0F 38 15` | `BLENDVPD xmm1, xmm2/m128, <XMM0>` | Type 4 | table |
| `66 0F 38 20` | `PMOVSXBW xmm1, xmm2/m64` | Type 5 | table |
| `66 0F 38 21` | `PMOVSXBD xmm1, xmm2/m32` | Type 5 | table |
| `66 0F 38 22` | `PMOVSXBQ xmm1, xmm2/m16` | Type 5 | table |
| `66 0F 38 23` | `PMOVSXWD xmm1, xmm2/m64` | Type 5 | table |
| `66 0F 38 24` | `PMOVSXWQ xmm1, xmm2/m32` | Type 5 | table |
| `66 0F 38 25` | `PMOVSXDQ xmm1, xmm2/m64` | Type 5 | table |
| `66 0F 38 28` | `PMULDQ xmm1, xmm2/m128` | Type 4 | table |
| `66 0F 38 2A` | `MOVNTDQA xmm1, m128` | memory-only, **unconditional** 16-byte alignment | table |
| `66 0F 38 2B` | `PACKUSDW xmm1, xmm2/m128` | Type 4 | table |
| `66 0F 38 30` | `PMOVZXBW xmm1, xmm2/m64` | Type 5 | table |
| `66 0F 38 31` | `PMOVZXBD xmm1, xmm2/m32` | Type 5 | table |
| `66 0F 38 32` | `PMOVZXBQ xmm1, xmm2/m16` | Type 5 | table |
| `66 0F 38 33` | `PMOVZXWD xmm1, xmm2/m64` | Type 5 | table |
| `66 0F 38 34` | `PMOVZXWQ xmm1, xmm2/m32` | Type 5 | table |
| `66 0F 38 35` | `PMOVZXDQ xmm1, xmm2/m64` | Type 5 | table |
| `66 0F 38 38` | `PMINSB xmm1, xmm2/m128` | signed bytes | table |
| `66 0F 38 39` | `PMINSD xmm1, xmm2/m128` | signed dwords | table |
| `66 0F 38 3A` | `PMINUW xmm1, xmm2/m128` | unsigned words | table |
| `66 0F 38 3B` | `PMINUD xmm1, xmm2/m128` | unsigned dwords | table |
| `66 0F 38 3C` | `PMAXSB xmm1, xmm2/m128` | signed bytes | table |
| `66 0F 38 3D` | `PMAXSD xmm1, xmm2/m128` | signed dwords | table |
| `66 0F 38 3E` | `PMAXUW xmm1, xmm2/m128` | unsigned words | table |
| `66 0F 38 3F` | `PMAXUD xmm1, xmm2/m128` | unsigned dwords | table |
| `66 0F 38 41` | `PHMINPOSUW xmm1, xmm2/m128` | Type 4 | table |
| `66 0F C4` | `PINSRW xmm1, r/m16, imm8` | **SSE2**, `imm8[2:0]`; completeness only | table |
| `66 0F C5` | `PEXTRW r32, xmm1, imm8` | **SSE2**, register-only; completeness only | table |

Beware the two `PMIN*`/`PMAX*` blocks: `PMINUW`/`PMINUD` are `3A`/`3B` and
`PMAXSB`/`PMAXSD` are `3C`/`3D`, and `PMOVSXWD/WQ/DQ` are `23/24/25` against
`33/34/35` for `PMOVZX*`.

The per-encoding KATs: `PCMPEQQ_eq_lane0_neq_lane1`, `PCMPEQQ_REXR_XMM8`,
`PCMPEQQ_MEM16_VM86`, `PBLENDW_imm55`, `PTEST_partial_overlap`,
`PMULLD_basic`, `PINSRD_lane1`, `PINSRQ_lane1`, `PEXTRD_lane2`, `PEXTRQ_lane1`,
the alignment set (`SSE41_ALIGN_BLENDPS`, `SSE41_ALIGN_MOVNTDQA`,
`SSE41_ALIGN_PMOVSXBW`, `ALIGN_PCMPEQQ_UNALIGNED`, `ALIGN_PCMPISTRI_UNALIGNED`),
the guard set (`SSE41_NO_66_UD`, `SSE41_PEXTRW_C5_MEM`, `SSE41_FP_XM`), and
`SSE41_KAT`/`SSE41_COVERAGE` for the table as a whole.

The oracle is a verbatim transcription of Bochs's SSE handlers with Bochs's
SoftFloat, compared against the driver's independent integer implementation of
IEEE-754 over the full 16-byte destination, the extracted GPR and the six MXCSR
exception flags.  `hw/emu/EmulatorKATSse41.h` holds the rows generated from that
oracle; `SSE41_KAT` replays every one through the real emulator at boot.  The
differential result (case counts) is in
[`SSE41.md`](https://github.com/ejtagle/Sse42Hv/blob/master/SSE41.md), which is
where the number belongs.

## 5. XSAVE, XRSTOR, XGETBV, XSETBV

`CPUID.01H:ECX[26]` (XSAVE) and `[27]` (OSXSAVE, derived from the guest's virtual
`CR4.OSXSAVE`).  A Wolfdale predates the whole XSAVE architecture and raises
`#UD` for all four instructions.

| Encoding | Instruction | Notes |
|---|---|---|
| `0F AE /4` | `XSAVE m, r64/m64` | memory-only (register form is `#UD`), 64-byte-aligned |
| `0F AE /6` | `XSAVEOPT m` | accepted; the emulator always writes the requested state (correct, but it does not take the skip-if-unchanged optimisation) |
| `0F AE /5` | `XRSTOR m, r64/m64` | memory-only, 64-byte-aligned, header and `XSTATE_BV` validated |
| `0F 01 D0` | `XGETBV` | returns the emulated XCR0 in EDX:EAX; legal at every CPL |
| `0F 01 D1` | `XSETBV` | writes XCR0; a bit outside the advertised mask is `#GP` |

The advertised state model is **x87 + SSE only**: XCR0 mask `0x3`, a 576-byte
XSAVE area, `XSAVEOPT`, and `#GP` for `XSETBV` of XCR0 bit 2 or 3.  AVX and above
are neither advertised nor accepted, and the driver will not promise YMM/ZMM
state the silicon cannot hold.  The mask is honoured: `XSAVE` writes only the
components selected by `XCR0 & EDX:EAX`, and partial saves are architectural
because the OS uses them ([`hw/emu/Xsave.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/emu/Xsave.c)).

## 6. Emulated but deliberately not advertised

These have handlers and KATs but the CPUID bits stay clear, as a safety net for
software that executes them without checking CPUID.  None of them is part of the
product's claim; see the disclosure list in
[`README.md` §9](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#9-emulated-features-and-disclosure)
and [`NOTICE`](https://github.com/ejtagle/Sse42Hv/blob/master/NOTICE).

| Instruction | CPUID bit | KAT |
|---|---|---|
| `AESENC`/`AESENCLAST`/`AESDEC`/`AESDECLAST`/`AESIMC`/`AESKEYGENASSIST` | AES-NI (25) | `AESENC_KAT`, `AESDEC_KAT`, `AESKEYGENASSIST_rcon01`, ... |
| `PCLMULQDQ` | PCLMULQDQ (1) | `PCLMULQDQ_lo_lo`, `..._lo_hi`, `..._hi_hi`, `..._carry`, `..._lane01` |
| `MOVBE` load/store | MOVBE (22) | `MOVBE_load32`, `MOVBE_store32` |
| `RDRAND`, `RDSEED` | RDRAND (30) / RDSEED (18) | `RDRAND_EAX_behavioral`, `RDSEED_EAX_behavioral` |

## 7. What is not covered

The gaps are the interesting part of an emulation claim, so they are listed
rather than implied:

* **The 65 nm `#UD` path runs end to end in Bochs.**  The `boot-merom` arm
  boots the launcher and the shipped image on `core2_duo_merom_t7700`, where
  SSE4.1 raises `#UD` and the emulator handles it: the measured difference is
  four extra exception exits at `ExitBootServices` (`r0=11` vs `7` on Penryn).
  That is a model and a trap path, not silicon; the Merom model is a
  reconstruction and no 65 nm part has run the driver.  NetBurst has had no
  execution at all; it is implemented and KAT-covered only
  ([`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status),
  [`hw/bochs/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/bochs/README.md) §3.7).
* **POPCNT forms not in the long-mode table** - RIP-relative, `REX.B`/`REX.X`
  addressing extensions, 16/32-bit mode (separate KATs) - see §2.
* **The fault paths a live guest can take**: a POPCNT memory operand that
  page-faults, or a segment base read from a live VMCS, are the walker's and the
  guest's, not the table's.
* **Interrupts during an emulated instruction** are not part of the emulator:
  the instruction retires atomically or faults, and the guest takes the
  interrupt on the boundary.
* **The SSE4.1 differential harness is a development tool**, not part of the
  shipped image or of CI; `SSE41.md` records its scope in its own section.

---

*Sources:* [`docs/EMULATED_POPCNT.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/EMULATED_POPCNT.md),
[`SSE41.md`](https://github.com/ejtagle/Sse42Hv/blob/master/SSE41.md),
[`hw/emu/Emulator.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/emu/Emulator.c),
[`hw/emu/EmulatorKAT.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/emu/EmulatorKAT.c),
[`hw/emu/Xsave.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/emu/Xsave.c),
[`NOTICE`](https://github.com/ejtagle/Sse42Hv/blob/master/NOTICE).

*Sse42Hv wiki: [Home](Home) | [Booting under the hypervisor](Booting-under-the-hypervisor) | [Architecture](Architecture) | [Emulated instructions](Emulated-instructions) | [Boot chain](Boot-chain) | [Installing](Installing) | [Tools](Tools) | [Verification](Verification) | [Limitations](Limitations) | [FAQ](FAQ)*

## Document history

Notes moved from the body:

* Before the launch VMCB intercepted `#UD`, it carried `InterceptExceptions=0`: a `POPCNT` went to the firmware's `X64 Exception Type - 06(#UD)` dump, and **M3 demonstrated the launch, not emulation on the launched CPU**.

### Provenance moved out of the body

* The instruction tables were copied from the source files at commit `29b06ba`; if a table here and its source disagree, the source is right.

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 3a757f0 | build: move the guest/platform/gfx modules into hw/ (source-tree step 4/4) |
| 2026-12-12 | 81c8884 | build: move the instruction emulator into hw/emu/ (source-tree step 2/4) |
| 2026-12-12 | 7b01247 | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-12 | 3f70745 | one image, both back-ends: runtime CPUID selection, refused per vendor |
| 2026-12-12 | 9d0e840 | kat: one vector per emulated form, and the #UD/#GP class XSAVE got wrong |
| 2026-12-10 | 493c08e | docs: state the launch #UD fix, the OS-AP CPU pin, and the moved fingerprints |
| 2026-12-09 | 071d015 | fix(ci,docs): usbswap idle queue, wiki republish, capabilities refresh |
| 2026-12-07 | a35e401 | docs(wiki): the guided tour - Home, architecture, instructions, boot chain |
