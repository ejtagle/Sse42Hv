# V50 - KAT audit: the DE and DPPS/DPPD findings, adjudicated

> **Historical record.** This document records the state of the project as of revision V50 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-12-03
Tree: `work/Sse42HvDxe-v50` (branch `v50-kat-de`, base `ce965c9`)
Audit: `kat_audit_findings.txt` (86 lines, independent exact-arithmetic
recomputation of every KAT vector)

## Verdict

| Audit item | Verdict | Action |
|---|---|---|
| **P1** 14 ROUND* rows miss `DE` for denormal inputs with `DAZ=0`; "the emulator is also wrong" | **False positive** | No code or table change. Intel SDM says ROUND* does not signal DE, and real silicon confirms it. A change here would have *introduced* a bug. |
| **P2** 7 DPPS/DPPD rows are 1 ulp off the "IEEE-exact" result | **False positive** | No table change. The audit's reference is wrong twice over: it ignores the row's `MXCSR.RC` and it rounds the dot product once instead of per operation. Hardware reproduces the table byte for byte. |
| **P3a** `EMULATOR_KAT_COUNT` 53 vs 51 enum ids | Real (cosmetic) | Enum completed to 53 ids by the two new PCLMULQDQ KATs, plus a `STATIC_ASSERT` that prevents the drift recurring. |
| **P3b** No DRBG seed KAT | Decision documented | Seed is behavioural by design; the deterministic DRBG *update* is now pinned by a KAT (see below). |
| **P3c** AES/PCLMULQDQ coverage "trivial" | Real (thin in-tree) | 2 new PCLMULQDQ KATs + a full FIPS-197 inverse-cipher chain; the in-tree independent oracle `scripts/verify_crypto.py` now verifies every crypto KAT constant. The new chain immediately caught a **real emulator bug**: AESIMC ignored its source operand (see below). |
| Stale comments (1030 vectors; `scripts/verify_crypto.py` missing) | Real (cosmetic) | Fixed: comment says 1049; the referenced script now exists and passes. |

Everything below is evidence, not opinion. Two independent oracles were used:
the Intel SDM text, and the host CPU executing the same instruction with the
same MXCSR. Where they are available they outrank both Bochs (the KAT table's
generator) and an exact-arithmetic model (the audit's oracle), because the
question - "which MXCSR bits does this instruction set?" - is a question about
the architecture, not about arithmetic.

---

## P1 - ROUND* does not signal DE; the table and the emulator are correct

### The documented semantics

Intel SDM Vol. 2B, ROUNDPS/ROUNDPD/ROUNDSS/ROUNDSD, "SIMD Floating-Point
Exceptions":

> Invalid (signaled only if SRC = SNaN)
> Precision (signaled only if imm[3] = '0; if imm[3] = '1, then the Precision
> Mask in the MXCSR is ignored and precision exception is not signaled.)
> **Note that Denormal is not signaled by ROUNDPS.**
> (ROUNDPD: "... not signaled by ROUNDPD.")

The ROUND* instructions are the exception to the "denormal operand" rule: they
do not perform arithmetic on the denormal, they convert it to an integer, so
DE is architecturally not part of their exception set. `DAZ=1` changes the
*input value* (flush to zero) but there is no DE to suppress in the first
place.

### Hardware measurement

`tmp/v50/de_probe.cc` (kept out of the tree; it is a one-off probe like the v35
`tmp/hwcross.cc`) sets MXCSR, executes the instruction on the host (Intel
Core i7-4790, SSE4.1 native) and reads the six exception flags. Operands live
in volatile globals so the compiler cannot constant-fold the instruction away
(a folded instruction leaves MXCSR untouched and every row reads 0x00 - the
first version of this probe did exactly that).

```
== positive controls: a denormal operand in a real arithmetic op ==
mulps  1.0 * denormal                         DAZ=0  flags=0x02  [DE]
addps  1.0 + denormal                         DAZ=0  flags=0x22  [DE]  [PE]
mulsd  1.0 * denormal                         DAZ=0  flags=0x02  [DE]
dpps   ones . denormal (lane 0)               DAZ=0  flags=0x02  [DE]
mulps  1.0 * denormal, DAZ=1                  DAZ=1  flags=0x00

== the question: ROUND* with a denormal operand, DAZ=0 ==
roundps denormal nearest                      DAZ=0  flags=0x20  [PE]
roundps denormal down                         DAZ=0  flags=0x20  [PE]
roundps denormal up                           DAZ=0  flags=0x20  [PE]
roundps denormal trunc                        DAZ=0  flags=0x20  [PE]
roundps denormal nearest|suppress             DAZ=0  flags=0x00
roundps denormal in lane 3                    DAZ=0  flags=0x20  [PE]
roundps denormal nearest, DAZ=1               DAZ=1  flags=0x00
roundpd denormal nearest                      DAZ=0  flags=0x20  [PE]
roundss 1.0, denormal                         DAZ=0  flags=0x20  [PE]
roundsd 1.0, denormal                         DAZ=0  flags=0x20  [PE]
roundsd 1.0, denormal, DAZ=1                  DAZ=1  flags=0x00

== ROUNDPS does not read the destination: denormal only in it ==
roundps src=1.0 (xmm1 not read)               DAZ=0  flags=0x00

== DPPS/DPPD control: denormal that participates in a product ==
dpps lane1 denormal participates              DAZ=0  flags=0x22  [DE]  [PE]
dppd lane1 denormal participates              DAZ=0  flags=0x22  [DE]  [PE]
```

The same measurement path finds DE for MULPS/ADDPS/MULSD/DPPS/DPPD (and not
for their `DAZ=1` forms), so the probe can see DE when it exists. It does not
exist for ROUND*, exactly as the SDM says.

### Replay of the actual KAT rows through the host CPU

`scripts/sse41_diff.cc` gained a `--hw-rows <file>` mode: it reads a row file
in the KAT's terms (`op imm mxcsr A B table_out table_flags`), runs the driver
model and the real instruction, and compares both against the table. The file
used here is generated directly from `EmulatorKATSse41.h`
(`tmp/v50/gen_hw_rows.py`): the 7 DPPS/DPPD rows, the 14 flagged ROUND rows,
the 3 genuinely `DAZ=1` ROUND rows, and the two DPPS/DPPD rows whose denormal
participates in a product (the DE positive control inside the KAT corpus).

```
hw-rows: 26 rows, 0 model!=table, 0 hw!=model, 0 hw!=table, 0 skipped
RESULT: PASS - table, driver model and Intel hardware agree on every row
```

So the 14 rows the audit flagged (`0x20`/`0x00` flags) are byte-identical to
silicon. Changing them to `0x22`/`0x02` would make the KAT pin a #D that the
CPU does not raise, and the in-guest KAT would then fail against the (correct)
emulator.

### Row-mapping note

The audit's line numbers are 0-based (its "row 46" is the 47th initializer, one
line after the offset it quotes), and its "rows 414/435/498/505 ... DAZ=1" note
points at the four DPPS/DPPD *value* rows, whose MXCSR has `DAZ=0`. The rows
that really have a denormal source with `DAZ=1` are initializer rows 219, 251
and 294 (all ROUND*); they correctly report no DE, and the `--hw-rows` replay
above confirms that too. A scan of all 1048 rows finds 17 ROUND* rows with a
denormal source (14 with `DAZ=0`, 3 with `DAZ=1`). The audit's 14 flagged rows
are exactly the right set; its summary sentence says 18, which does not match
the table - the likely extra rows are DPPS/DPPD rows that it also lists as
value mismatches.

---

## P2 - DPPS/DPPD: the table is right, the audit's oracle is the wrong model

### What the audit did

It recomputed the dot product as an exact rational sum and rounded once, to
nearest-even. That is neither the instruction's semantics nor the row's
configuration:

* every row carries its own `MXCSR`; 5 of the 7 have `RC != 0` (round down,
  round up or truncate). `0x03f80` is RC=1 (down), `0x05f80` is RC=2 (up),
  `0x07f80` is RC=3 (truncate). Rounding to nearest ignores the mode the guest
  selected and cannot reproduce the row.
* DPPS/DPPD round the four products and then the pairwise sums
  (`(p0+p1)+(p2+p3)`), i.e. several roundings, not one exact sum. The emulator
  does this in `Sse41Dpps`/`Sse41Dppd` and the hardware does the same.

### Exact recomputation that honours the row

`tmp/v50/exact_rc.py` recomputes each row twice with exact `Fraction`
arithmetic: once with one rounding of the exact sum, once with a rounding after
every product and every add, in both cases using the row's `MXCSR.RC`:

| row (1-based) | op | imm | MXCSR | RC | table | stepwise, RC-aware | one rounding, RC-aware | audit (nearest, one rounding) |
|---|---|---|---|---|---|---|---|---|
| 47 | DPPS | 0x33 | 0x03f80 | 1 | `c48f5651` | `c48f5651` **match** | `c48f5651` match | `c48f5650` |
| 49 | DPPS | 0x44 | 0x05f80 | 2 | `be0c04c7` | `be0c04c7` **match** | `be0c04c7` match | `be0c04c8` |
| 55 | DPPD | 0xff | 0x03f80 | 1 | `35d72a25071a159c` | `35d72a25071a159c` **match** | `35d72a25071a159d` | `35d72a25071a159d` |
| 58 | DPPD | 0x7f | 0x07f80 | 3 | `3f4b6c443a4b5b31` | `3f4b6c443a4b5b31` **match** | `3f4b6c443a4b5b32` | `3f4b6c443a4b5b32` |
| 66 | DPPD | 0x22 | 0x03f80 | 1 | `1f93be81b209e010` | `1f93be81b209e010` **match** | `1f93be81b209e010` match | `1f93be81b209e011` |
| 67 | DPPD | 0x33 | 0x03f80 | 1 | `3aad5c80160873ea` | `3aad5c80160873ea` **match** | `3aad5c80160873eb` | `3aad5c80160873ec` |
| 68 | DPPD | 0x33 | 0x05f80 | 2 | `71e9fc29b1c355d7` | `71e9fc29b1c355d7` **match** | `71e9fc29b1c355d6` | `71e9fc29b1c355d6` |

The last column reproduces the audit's numbers exactly. The table is the
stepwise, mode-correct result in all seven rows.

### Hardware confirmation

The same `--hw-rows` replay (above) covers these seven rows: model == table ==
hardware for the full 16-byte destination and the six MXCSR flag bits. This is
the same conclusion the v35 hardware cross-check reached over 433,664 random
cases (`SSE41.md`), now re-established for exactly the disputed vectors.

**Decision: the table and the implementation are correct; no change.** The
audit's exact-arithmetic oracle is valuable for byte-exact integer vectors, but
for DPPS/DPPD it has to model the MXCSR rounding mode and the per-operation
rounding, at which point it agrees with the table.

---

## P3a - `EMULATOR_KAT_COUNT` drift

`EmulatorKAT.h` declared 53 while the enum ended at `EmuKat_GUARD_RDSEED_TS = 50`
(51 ids). Nothing iterates the enum, so it was invisible. The two new
PCLMULQDQ KATs take ids 51 and 52, so the macro now matches the enum (53 ids),
and `EmulatorKAT.c` asserts it at compile time:

```c
STATIC_ASSERT (EMULATOR_KAT_COUNT == (EmuKat_PCLMULQDQ_lane01 + 1));
```

The stale "1030 oracle vectors" comment now says 1049 (the PCMPxSTRx table
size).

## P3b - DRBG: decision and the KAT that is possible

`PrngInit` is deliberately behavioural: it mixes TSC, monotonic counters, APIC
id and free memory (and the firmware RNG protocol while it is still live)
through SHA-256 to seed the HMAC-SHA-256 DRBG. There is no fixed input, hence
no fixed expected seed, so a "seed KAT" would pin a value that is specifically
designed to differ between boots. Also, RDRAND/RDSEED are **not advertised** in
CPUID, so the DRBG is not reachable by a conforming guest.

What *is* deterministic - and what actually produces the guest-visible bytes -
is the SP 800-90A 10.1.2.2 update function. `EmuCryptoKnownAnswerTest` now
pins it with two vectors (no data, and 16 bytes of provided data), with the
live DRBG state saved and restored so a boot KAT cannot leave the RNG in a
known state:

```
[KAT] PASS DRBG_UPDATE_NODATA
[KAT] PASS DRBG_UPDATE_DATA
```

Expected values are computed independently by `scripts/verify_crypto.py`
(Python `hmac`/`hashlib`), not by the C code.

## P3c - AES/PCLMULQDQ coverage

The v35 silicon work covered AESIMC/PCLMULQDQ over 1,000,000 cases, but that
harness was never in the tree, and the in-tree KATs were indeed thin: five
single AES round ops on one vector, and three PCLMULQDQ vectors that all
multiplied 2*3 = 6.

Added:

* `PCLMULQDQ_carry` - 0xFFFFFFFFFFFFFFFF * 0xFFFFFFFFFFFFFFFF = 0x5555...5555
  in GF(2)[x]. Every one of the 64x64 partial products is present, so a dropped
  or mis-shifted lane shows up.
* `PCLMULQDQ_lane01` - `imm8=0x01`, A's high qword times B's low qword, the one
  lane pair the original three vectors never selected.
* `AES128_FIPS197_DEC` - the full FIPS-197 C.1 inverse cipher over the published
  Appendix A.1 round keys: AESIMC derives the inverse-mixed keys for rounds
  1..9, then nine AESDEC and one AESDECLAST must reproduce `00112233...ff` from
  `69c4e0d8...c55a`. This exercises AESIMC + AESDEC + AESDECLAST *as a chain*,
  which the single-op KATs did not.

The audit called the AES/PCLMULQDQ constants "model-uncertain" because its quick
model did not converge. `scripts/verify_crypto.py` settles that: it implements
AES-128, carry-less multiply and the HMAC-SHA-256 DRBG update from first
principles and checks every constant in the tree.

```
RESULT: PASS - every SHA/AES/PCLMULQDQ/DRBG KAT constant matches the independent model
```

### The bug the new coverage found: AESIMC ignored its source operand

Adding the inverse-cipher chain was not cosmetic. On the first rig run after
the KAT additions, `AES128_FIPS197_DEC` failed and the driver correctly refused
to launch the guest:

```
[KAT] PASS AES128_FIPS197
[KAT] PASS AESKEYGENASSIST_FIPS197
[KAT] FAIL AES128_FIPS197_DEC plaintext
[KAT] crypto known-answer tests: 1 FAILURE(S)
[Sse42Hv] *** crypto KAT failed (status=Device Error) - refusing to launch guest ***
```

Cause, in `EmuAes`:

```c
X86GetXmm (In->Reg, State);      // dst
X86GetXmm (In->Rm,  RoundKey);   // src
...
case 0xDB:  // AESIMC
  AesInvMixColumns (State);      // BUG: transforms dst, ignores src
```

`AESIMC xmm1, xmm2/m128` computes `xmm1 := InvMixColumns(xmm2/m128)`; it is not
an in-place transform of the destination. The old single-op KAT only loaded
`xmm0` (`X86SetXmm (0, State)`) and left `xmm1` as whatever the harness had, so
it passed only because the implementation read the destination - a KAT pinning
the bug, exactly the failure mode this audit is meant to prevent.

Fix: copy the source operand into `State` before `AesInvMixColumns`, and load
both operands in `KatAesimc`. AES-NI is hidden in CPUID so no guest relied on
the broken behaviour, but a future guest would have been silently wrong.

---

## Reproduction

```
# hardware replay of the disputed rows (needs an SSE4.1 host)
powershell -ExecutionPolicy Bypass -File scripts\build_sse41_diff.ps1
python tmp\v50\gen_hw_rows.py
tmp\sse41_diff\sse41_diff.exe --hw-rows tmp\v50\hw_rows.txt

# independent crypto oracle
python scripts\verify_crypto.py

# the standard differential harness (unchanged expectations)
tmp\sse41_diff\sse41_diff.exe
```

## Files changed in this round

| file | change |
|---|---|
| `EmulatorKAT.h` | 2 new PCLMULQDQ KAT ids + instruction streams; count comment |
| `EmulatorKAT.c` | `PCLMULQDQ_carry`, `PCLMULQDQ_lane01` (+ expected bytes), 2 registrations, `STATIC_ASSERT`, stale comment |
| `EmulatorCrypto.c` | **AESIMC source-operand fix**; full FIPS-197 inverse-cipher chain; DRBG update KAT (+ expected bytes) |
| `scripts/verify_crypto.py` | **new** - independent SHA/AES/PCLMULQDQ/DRBG oracle |
| `scripts/sse41_diff.cc` | **new** `--hw-rows` hardware-oracle mode |
| `scripts/build_sse41_diff.ps1` | `-msse4.1` for the hardware mode |

No change to `EmulatorSse41Fp.h`, `EmulatorSse41.h` or `EmulatorKATSse41.h`: the
audit's two behavioural findings did not reproduce against the architecture.

## Verification (this round)

Builds (CLANGPDB RELEASE, rc=0, **0 compiler warnings**, 305 s for all five):

| profile | bytes | sha256 | PcdDebugPropertyMask |
|---|---|---|---|
| prod | 529,792 | `BA04E9CE9916A378B94B8D66A15870535DD3B5FB9A6FFB9819EE10127DA7C5B6` | 0x6 |
| lin | 529,792 | `9634040BB02CB3758BD37E73447098632EB0F74D9A31784165474363DEA56B42` | 0x6 |
| diag | 530,624 | `FFABC416A6791F905E2D548D2B700022BC4CF210EDD4C8C7F22D960EAC2CAFD7` | 0x7 |
| x2 | 529,792 | `EDC54396EA618A7E4E4A8AB8B48E1B5DEBB2B9C492808D7FB74D75B68C56FE76` | 0x6 |
| s3test | 530,624 | `D564003F0810795A4B0D57CD132D3E42B849C1A42AF5416F898015673E76A6A7` | 0x7 |

Containers (repacked from the v48 containers, same kernel/initrd):

| container | sha256 |
|---|---|
| `lb_v50_kat.bin` | `0E9E41A550ACEA532CB18717264B37B8E240917A72D97C1C78DA08C1CEE0BADB` (rebuilt from the `lb_v48_lin.bin` kernel after the kat asset drift; the diag EFI still comes from the v50 build) |
| `lb_v50_lin.bin` | `910DADBFBB63527CEC4FFEF81376201FB055386D0AEA1F6C4C816F6A1FB6E2F9` |
| `lb_v50_x2.bin` | `71698CF331CE28AAC8A551E9356E98418996C7DDFF74D3B4AF3158A432A10F24` |
| `lb_v50_s3.bin` | `905501A993E4502B280CFE01F234790F27997886BAC89CAEB0434F925A158CED` |
| `lb_v50_win.bin` | `5A56FB460DE2FCF2DC43CB4801544CFF43C5B6643190EDADA9D90179436202FA` |

Differential harness (before and after the KAT additions; the additions cannot
change it, and they did not):

```
instruction         cases  divergences
TOTAL             4587520            0
RESULT: PASS - the driver model matches the Bochs oracle
FP primitive fuzz: 12000000 cases, 0 divergences
```

Windows (2 vCPU, shipping `prod` image, media hashes recorded before and after):

| tag | media | result |
|---|---|---|
| `v50b_shell` | `winpe_m2_pristine.img` `55FD134B...84AD` | 2014 s, exit 0, `crash_verdict=CLEAN`, 188 distinct frames, final frame is the WinPE prompt (`X:\Windows\System32>` after `wpeinit`), media hash unchanged |
| `v50b_kd3` | `winpe_m2_kd.img` `DDC70CE8...5F13` | **valid post-SMP KD sample** at t=1202.5 s: `KeNumberProcessors=2  Group0=2  KeMaximumProcessors=2`, `KeActiveProcessors (KAFFINITY_EX) Count=1 Size=32 bitmap0=0x3`, cpu0/cpu1 PRCBs number 0/1 `idleHalt=1` clkInt 12042/12041, `KiBugCheckData code=0x0` (no bugcheck), `VERDICT: installed=2 online_bitmap0=0x3`; media hash unchanged.  **Recipe note**: the break-in byte is retried every 10 s and the target answers only at a KD-poll point - 1200.5 s in this run, 1344 s in the sibling v49 run, 1306.7 s in v48.  Killing the client at the 1200-1320 s mark silently loses the only valid sample.  `kdLate=0` is *not* an alternative: attaching at the first KD stop stalls the guest in the load-symbols/CONTINUE handshake and every sample then reads `KeNumberProcessors=1, KeMaximumProcessors=0` (pre-SMP variables), which looks like a 1-CPU machine but is not.  Check `KeMaximumProcessors` in `cpu_probe.txt` as the sanity gate. |

Rigs (six-job pool `v50r2`, final build; wall is contended, so only the guest
markers are comparable):

| tag | rig | result |
|---|---|---|
| `v50c_kat` | OVMF 2-CPU, diag | KAT **152/0**, 2 CPUs, `/init`, 74,000 exits, 114.8 s |
| `v50b_lin` | OVMF 2-CPU, lin | `/init` (11.8 s guest), 100.5 s |
| `v50b_x2` | OVMF 2-CPU, x2APIC | `/init`, 92.9 s |
| `v50b_clov` | Clover 2-CPU, s3test | KAT **152/0**, 2 CPUs, `/init`, 144,000 exits, 156.3 s |
| `v50b_s3c2` | Clover 2-CPU S3 | KAT **152/0**, `S3 entry: 1/1 AP(s) parked (0 failures)`, `S3INIT: WAKE-OK`, `cpu1/online = [1`, `CPU1 is up`, 165.3 s |
| `v50b_s3c1` | Clover 1-CPU S3 | KAT **152/0**, `S3INIT: WAKE-OK`, 149.9 s |

Pool walls / exit codes: `v50r2` 503.3 s exit 0; `v50k` (single kat job) 116.7 s
exit 0; `v50w` (Windows shell+KD pair) 2017.4 s exit 1 because the superseded
`v50b_kd` instance was killed after its late attach failed; `v50kl` (KD3) was
stopped after the one valid sample, which is the intended stop for a KD probe.

**Shared-asset drift found while validating the rigs**: the OVMF `kat` container
(`lb_v48_kat.bin`) on disk no longer matches the v48 evidence. `v48d_kat`'s
RESULT.json records `container_sha256 = DB99260C...`, but the file is
`129599D4...` (the other four containers still match their v48 hashes exactly).
The consequence is reproducible and build-independent: the container's kernel
fails with `ZSTD-compressed data is corrupt` under **the original v48 diag EFI**
as well as under v50 (A/B tags `v50x_a`/`v50x_b`). `lb_v50_kat.bin` was
therefore rebuilt from the known-good `lb_v48_lin.bin` kernel payload plus the
v50 diag EFI (`0E9E41A5...`), and `v50c_kat` is that run. Not a regression from
this branch; the corrupt container asset should be regenerated by whoever owns
the container build.

