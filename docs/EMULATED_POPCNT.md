# Emulated POPCNT: the encodings, and the KAT that pins each one

**Outcome:** every POPCNT encoding the driver accepts or deliberately rejects is
pinned in one table, replayed by a boot KAT that refuses the launch on mismatch.

This file is the implementation and boot-KAT record for `hw/emu/Emulator.c`
(`Decode`, `EmuPopcnt`) and for the per-encoding table in
`hw/emu/EmulatorKATPopcnt.h`, replayed by `KatPopcntEncodings()` in
`hw/emu/EmulatorKAT.c` on every boot.

## 1. Why this file exists

The driver advertises `CPUID.01H:ECX.POPCNT[23] = 1` and emulates POPCNT for
the guest.  Until this table existed, the POPCNT KATs covered the opcode
dispatch, a few operand values and some 16-bit-mode corners, but not the
**encoding surface**: r16 preserving the destination's upper bits, the
memory read width, `FS`/`GS` base addition, the `67` address-size prefix,
repeated prefixes, and the two encodings that must fault (`0F B8` without
`F3`, and `LOCK`).  A regression in any of those produces a wrong count in
the guest with no fault - the silent-corruption failure mode this project
treats as the worst outcome.

The table is the authoritative list of POPCNT encodings the driver accepts
or deliberately rejects.  It is walked at boot; any mismatch makes
`EmulatorKAT()` return an error and the driver refuses to launch the guest
(the same fail-closed contract as every other KAT).

## 2. Supported encodings

`r/m` is a GPR or a memory operand; the operand sizes are the SDM's:
`66` selects 16 bits, `REX.W` selects 64 bits, otherwise 32 bits.
`REX.W` wins when `66` and `REX.W` are both present.

| # | Row label | Bytes | Form | What the row pins | Expected count |
|---|---|---|---|---|---|
| 1 | `POPCNT_R32_RR` | `F3 0F B8 C3` | `popcnt eax, ebx` | the basic dispatch (the original KAT) | 16 |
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
| 14 | `POPCNT_R64_GS` | `F3 65 48 0F B8 04 25 00 00 00 80` | `popcnt rax, qword [gs:0xffffffff80000000]` | 64-bit form of the kernel's `gs:` case, 8-byte read | 34 |
| 15 | `POPCNT_UD_NO_F3` | `0F B8 C3` | unassigned | **`#UD`**: `0F B8` is not POPCNT without the mandatory `F3`; the instruction must not retire | - |
| 16 | `POPCNT_UD_LOCK` | `F0 F3 0F B8 C3` | `lock popcnt` | **`#UD`**: POPCNT is not a lockable instruction | - |
| 17 | `POPCNT_R32_ZERO` | `F3 0F B8 C3` | `popcnt eax, ebx` | ZF = 1 when the count is zero, with the same flag clears | 0 |

Rows 1-7, 11-13 and 17 use a GPR source; rows 4-6 read `[rbx]`; rows 8-10
and 14 read through `FS`/`GS`.  Every row checks the **whole** destination
GPR and the **whole** RFLAGS value, not just the count:

* starting RFLAGS is `0xED7` (CF, PF, AF, ZF, SF, OF, IF and DF set, plus
  the always-one bit 1), so "cleared by POPCNT" is distinguishable from
  "never touched";
* after a non-zero count the expected value is `0x602` (ZF, CF, PF, AF, SF
  and OF clear; IF, DF and bit 1 preserved);
* after a zero count it is `0x642` (the same, with ZF set).

## 3. How each expected value was derived

The expected values are not taken from the emulator.  They are plain
integer popcounts of the operand patterns:

* GPR source `0xF0F0F0F0F0F0F0F0` has **32** set bits (row 1/2/7/11/12/13);
* GPR source `0xFFFFFFFFFFFF000F` has 48 high ones plus `0x000F`, so it is
  **4** set bits as a 16-bit operand, **20** as a 32-bit one and **52** as a
  64-bit one - the r16 row (3) expects 4 and would fail on either other
  width;
* memory buffer A is `0F 00 0F 0F FF FF FF FF 00 ... 00`:
  `0x000F` = **4** bits (16-bit read), `0x0F0F000F` = **12** bits (32-bit
  read), `0xFFFFFFFF0F0F000F` = **44** bits (64-bit read) - all three
  widths differ, so a wrong read width changes the count;
* memory buffer B is `03 00 00 00 FF FF FF FF 00 ... 00`:
  **2** bits for 16/32-bit reads and **34** for a 64-bit read.

The memory rows are made discriminating on purpose:

* buffer A and buffer B are distinct objects; `FS.base` points at A and
  `GS.base` at B.  Ignoring either override would make the effective
  address `0xFFFFFFFF80000000` (the sign-extended `disp32`, unmapped), and
  swapping the two bases would return 12 vs 2 (or 34) instead of the
  expected value.
* For the `67` row the `disp32` is the same `0x80000000`, but `FS.base` is
  `A - 0x80000000`.  With `67` the offset is zero-extended to
  `0x0000000080000000` and the sum is exactly A; without `67` the
  sign-extended offset makes the sum `A - 2^32`, which is not buffer A.
  So a decoder that applies `67` after the base, or ignores it, fails.
* The `66 + REX.W` row expects the 64-bit count (32), not the 16-bit one
  (4); `REX.R` expects the result in `R8`, not `RAX`.

### Independent encoding check

The bytes were also decoded with NASM 3.02's `ndisasm -b 64`, which does
not share the driver's decoder.  It reproduces the intended forms, e.g.
`F3 48 0F B8 C3` -> `popcnt rax,rbx`, `66 F3 0F B8 C3` ->
`popcnt ax,bx`, `F3 67 64 0F B8 04 25 00 00 00 80` ->
`popcnt eax,dword [fs:abs dword 0x80000000]` (contrast rows 8/9, which
show `abs 0xffffffff80000000`), and `F3 44 0F B8 C3` ->
`popcnt r8d,ebx`.  It also shows `0F B8 C3` as `db 0x0f; db 0xb8; retq`
- i.e. not POPCNT - which is why row 15 must fault.

## 4. Fault semantics pinned

`#UD` is not carried as a pending fault for these instructions: the
emulator returns `EFI_UNSUPPORTED` and the VM-exit dispatcher re-injects
`#UD` into the guest.  The two fault rows therefore require:

* `EmulatorEmulateStream()` returns `EFI_UNSUPPORTED`;
* RIP is still at the start of the instruction (it did not retire);
* no pending fault was recorded;
* the destination GPR and RFLAGS are unchanged.

`LOCK` is rejected because POPCNT is not a lockable instruction.  The
decoder does not consume `F0` as a prefix for this opcode, so the row also
pins the "not mis-decoded as a locked form" behaviour.

## 5. What this table does not cover

* **16-bit and 32-bit mode forms.**  POPCNT in a VM86/16-bit or 32-bit
  compatibility context has separate hand-written KATs
  (`POPCNT16_MEM_VM86`, `POPCNT32_MEM_VM86_66`, `POPCNT32_SSDI_VM86`,
  `POPCNT32_MEM_ABS_MODE32`, `POPCNT32_MEM_ABS_DSBASE_MODE32`,
  `DECODE_16BIT_ADDR67`, `DECODE_REPEATED_REX`); they are not rows of this
  long-mode table.
* **RIP-relative `[rip+disp32]`.**  There is no row for it: the effective
  address depends on the instruction's own location and there is no
  synthetic base that makes a negative/positive 32-bit displacement land
  on a controlled buffer portably.  The generic address resolver is
  exercised by other memory rows and by the SSE4.1 table, but the
  RIP-relative POPCNT form itself is not encoding-pinned here.
* **`REX.B`/`REX.X` addressing-register extensions.**  The existing
  `POPCNT64_REXB_R11` KAT pins `REX.B` on the register source; the table
  covers `REX.R` on the destination and no SIB/index form.  A
  `[r8+...]`/`[rbx+r9*...]` POPCNT is decoded by the shared path but not
  pinned by this table.
* **CS/DS/ES/SS overrides.**  In 64-bit mode those bases are forced to
  zero, so there is no base addition to observe; only FS/GS are
  architecturally meaningful and are covered.
* **Segment-base source in a live guest.**  The KAT runs with VMX off and
  supplies FS/GS through the synthetic test hook
  (`EmulatorSetTestSegmentBase`); the production path reads
  `VMCS_GUEST_FS_BASE`/`GS_BASE`.  The base-add arithmetic after that read
  is shared, but the VMREAD itself is exercised only by a live guest.
* **Memory faults.**  A POPCNT memory operand that page-faults is not a
  row here; that is the walker's contract, pinned by the guest-memory KATs.
* **The CPUID gate itself.**  The `#UD if CPUID.POPCNT=0` condition is
  silicon's; the KAT assumes the driver is running where POPCNT is
  absent (its reason to exist) and tests the emulator directly.

## 6. Boot behaviour and the KAT total

`KatPopcntEncodings()` walks all 17 rows before VMXON.  A successful walk
adds one KAT pass (`POPCNT_ENCODINGS`) and prints:

```
[KAT]   17 POPCNT encodings match the per-encoding table
[KAT] PASS POPCNT_ENCODINGS
```

A failure names the row, status, RIP, destination and both RFLAGS values,
then fails `POPCNT_ENCODINGS`, so the launch is refused.  The row labels in
§2 are diagnostics, not separate `KAT_PASS` sites; the measured KAT total
therefore moves by one, and `docs/CI.md` records the measured number and
the static floor.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 81c8884 | build: move the instruction emulator into hw/emu/ (source-tree step 2/4) |
| 2026-12-07 | ec84569 | test(kat): pin every POPCNT encoding at boot |
