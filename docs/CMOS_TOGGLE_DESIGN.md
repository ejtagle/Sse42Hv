# CMOS toggle design — flipping one NVRAM bit and proving the checksum first

**Status:** the design is implemented in
`hw/release/bootmenu/Sse42HvVtxEnable.c` and the boot menu's `[V]` flow, and
exercised end to end in Bochs (`docs/VTX_ENABLE_FLOW.md` §4); **no hardware
write has been performed**.  The Award/Phoenix item is derivable from the
ROM alone (`docs/VTX_ROM_ANALYSER.md` §5), and the AMD `VM_CR` target has its own
analysis (`docs/AMD_SVM_ROM_ANALYSIS.md`).
**Scope:** `IA32_FEATURE_CONTROL` / "Intel(R) Virtualization Tech" on the boards already
analysed in [`ASUS_AMI_MSR3A_VTX_TRACE.md`](ASUS_AMI_MSR3A_VTX_TRACE.md) and
[`AWARD_PHOENIX_VTX_TRACE.md`](AWARD_PHOENIX_VTX_TRACE.md).
**Rule:** no ROM patch, no vendor utility, no guess. A toggle is offered only when the
CMOS checksum can be verified **on the machine, before the first byte is written**.

---

## 0. Answers first

| core | target | checksum(s) that cover it | algorithm | storage | can the toggle be offered? |
|---|---|---|---|---|---|
| AMI AMIBIOS8 (P5G41T-M LX, 0304–1001 + 1101) | logical CMOS `0xAA` = extended index `0x2A`, **bit 7** | **`0x3E/0x3F`** — the second checksum. `0x2E/0x2F` covers only `0x10–0x2D` and does **not** cover `0xAA`. There is no separate high-bank checksum, and `0xB5/0xB6` are ordinary checksummed bytes, not checksum storage. | plain 16-bit byte sum, big-endian (`high` at `0x3E`, `low` at `0x3F`), over logical `0x37–0xF5` minus a 76-entry exclusion list (effective `0x37–0xF3`) | battery-backed CMOS, extended bank accessed through ports `0x72/0x73` | **Yes, for all ten versions + 1101**, *only* behind the verify-before-write gate in §4. The pre-write match is what makes it safe. |
| Award/Phoenix 6.00PG (the two Dell samples) | logical CMOS **`0x44`, bit 4** (mask `0x0010`) — derived from the `_ITEM.BIN` record at `+0x14BF`/`+0x14DF` (`AWARD_PHOENIX_VTX_TRACE.md` §6.2); the same record address the MSR `0x3A` gate loads into `SI` | `0x2E/0x2F` exists and covers `0x10–0x2D`; the item's byte **`0x44` is outside** the coverage, so **no checksum has to be rewritten** for a flip | plain 16-bit byte sum, big-endian, over `0x10–0x2D` | CMOS `0x2E/0x2F` — not touched by this byte | **Yes, the bit is known and the flip is checksum-free** (analyser: `coverage_covers_target=0`). Still gated on the hardware `rdmsr(0x3A)` confirmation, as §4/Award requires. |

The user-facing consequence is the important part:

> **Flipping `0xAA` without also rewriting `0x3E/0x3F` is worse than not flipping it.**
> The BIOS verifies both sums at POST (`F000:21C8`, called from `4000:34C4`). On a
> mismatch it sets the CMOS diagnostic bits and takes the CMOS/defaults path, which
> **discards the user's other settings**. `0xB5/0xB6` are ordinary checksummed bytes,
> not checksum storage; the code disproves the high-bank-checksum candidate (Appendix C).

---

## 1. The design rule, and why the checksum was a blocker

The user's rule (quoted in the assignment) is:

> "We will always prefer not to patch the rom, unless there is no other way to do it,
> because of the risks of bricking the system. We do prefer just toggling an NVRAM bit
> and updating the checksum, because that is extremely low risk, and the user can
> recover from it."

So the product is:

1. find the setup bit (`0x2A` bit 7 on these AMI boards — already proved);
2. read the **whole** CMOS;
3. **recompute the checksum over the unmodified bytes and compare it to the stored
   value** — if it matches, the algorithm is proved correct *on this machine* before
   anything is written;
4. write one bit plus the checksum bytes;
5. read back, cold reset, and confirm with `rdmsr(0x3A)`.

Step 3 is the hard precondition. It converts "plausible" into "verified on this exact
machine, this boot". Without it the feature is an unverified guess and must be refused.

---

## 2. AMI: what the checksums are (proved by decode)

### 2.1 The target byte

`Intel(R) Virtualization Tech` is setup question `0x1557`, decoded by the ROM's own
`RUN_CSEG` arithmetic as:

```
byte   = (0x1557 & 0xFFF) >> 3 = 0xAA
bit    = (0x1557 & 0xFFF) & 7  = 7
width  =  0x1557 >> 12         = 1
mask   =  0x80
```

`0xAA >= 0x80`, so the byte is **extended CMOS index `0x2A`**, reached through ports
`0x72/0x73`, not standard index `0xAA`. The same token and the same field are present in
all ten BIOS versions (`docs/ASUS_AMI_MSR3A_VTX_TRACE.md` §17). **[proved]**

### 2.2 The two checksums

The decoded `RUN_CSEG` contains exactly one checksum writer and one checksum verifier.
Both compute **two independent sums**:

#### Sum A — `0x2E/0x2F`, standard bank

```
F000:24AE  pushal
F000:24B0  mov  cx, 0x1E          ; 30 bytes
F000:24B3  mov  si, 0x10          ; start at logical 0x10
F000:24B6  call F000:247F         ; BX = sum of CMOS[si] over CX bytes
F000:24B9  push bx
F000:24BA  mov  al, bh            ; high byte
F000:24BC  mov  bx, 0x2E
F000:24BF  call F000:063F         ; write CMOS 0x2E = BH
F000:24C2  inc  bx
F000:24C3  pop  ax                ; AL = BL = low byte
F000:24C4  call F000:063F         ; write CMOS 0x2F = BL
```

* coverage: logical `0x10–0x2D` (30 bytes), **no exclusions in this range**;
* algorithm: plain 16-bit sum, no complement;
* storage: `0x2E` = high byte, `0x2F` = low byte (big-endian);
* **does not cover `0xAA`**.

#### Sum B — `0x3E/0x3F`, the one that covers `0xAA`

```
F000:24C7  popal                  ; restore the caller's CX = cs:[0x1F77]
F000:24C9  pushal
F000:24CB  sub  cx, 0x36
F000:24CE  mov  si, 0x37
F000:24D1  call F000:247F         ; sum, with the exclusion table
F000:24D4  push bx
F000:24D5  mov  al, bh
F000:24D7  mov  bx, 0x3E
F000:24DA  call F000:063F         ; write CMOS 0x3E = high
F000:24DD  pop  ax
F000:24DE  inc  bx
F000:24DF  call F000:063F         ; write CMOS 0x3F = low
```

* coverage: logical `0x37 .. [0x1F77]`, i.e. `0x37–0xF5` in the static image;
* exclusions: a 76-word table at `F000:1DD8` (SLAB file `0x02B16`), see §2.3;
* algorithm: plain 16-bit sum, no complement;
* storage: `0x3E` = high byte, `0x3F` = low byte (big-endian);
* **covers `0xAA`** (it is in `0x37–0xF5` and it is not in the exclusion table).

### 2.3 The exclusion table (identical in all ten versions + 1101)

```
2E 2F 33 34 35 36 3E 3F 54 58 59 60 6E 70 79 A3 A9
B7 B8 B9 BA BB BC BD BE BF C0 C1 C2 C3 C4 C5 C6 C7
C8 C9 CA CB CC CD CE CF D0 D1 D2 D3 D4 D5 D6 D7 D8
D9 DA DB DC DD DE DF E0 E1 E2 E3 E4 E5 E6 E7 E8 E9
EA EB EC ED EE EF F4 F5
```

76 entries. The ones inside `0x37–0xF5` are:

```
3E 3F 54 58 59 60 6E 70 79 A3 A9  B7..EF  F4 F5
```

So the effective set that is summed is:

```
{ 0x37..0xF3 } minus { 0x3E,0x3F,0x54,0x58,0x59,0x60,0x6E,0x70,0x79,
                       0xA3,0xA9,0xB7..0xEF }
```

**121 bytes**, and **`0xAA` is one of them.** `0xF4` and `0xF5` are themselves excluded,
which is why the writer's bound (`0xF5`) and the verifier's bound (`0xF4`) describe the
same effective range; the one-byte difference is harmless because both bytes are in the
table. **[proved]**

### 2.4 The byte reader really reaches the extended bank

The sum helper does not read ports itself: it calls the generic byte reader at
`F000:063B` → `F000:A530`:

```
F000:A530  9c          pushf
F000:A531  fa          cli
F000:A532  8a c3       mov  al, bl        ; BL = logical index
F000:A534  3c 80       cmp  al, 0x80
F000:A536  73 05       jae  F000:A53D
F000:A538  e8 89 e9    call F000:8EC4     ; out 0x70 / in al,0x71
F000:A53B  eb 07       jmp  F000:A544
F000:A53D  2c 80       sub  al, 0x80      ; 0xAA -> 0x2A
F000:A53F  04 00       add  al, 0
F000:A541  e8 c4 c6    call F000:6C08     ; out 0x72 / in al,0x73
F000:A544  9d          popf
F000:A545  c3          ret
```

and `F000:6C08` is literally `out 0x72,al` / `in al,0x73` (the write twin is
`F000:6C15`: `out 0x72,al` / `out 0x73,al`). So when the sum loop reaches logical `0xAA`,
the value read is **extended CMOS index `0x2A`** — the exact byte the toggle changes.
**[proved]**

### 2.5 Verification at boot, and the consequence of a bad sum

`F000:21C8` is the verifier (far entry `F000:2214`); it repeats both sums and compares
them with the stored bytes:

```
F000:21C9  mov  cx, 0x1E
F000:21CC  mov  si, 0x10
F000:21CF  push cs
F000:21D0  call F000:249B          ; sum A
F000:21D3  je   F000:2210          ; a zero sum is treated as failure
F000:21D5  push bx
F000:21D6  mov  bx, 0x2E
F000:21D9  lcall F000:A546         ; read CMOS 0x2E
F000:21DE  mov  ah, al
F000:21E0  inc  bx
F000:21E1  lcall F000:A546         ; read CMOS 0x2F
F000:21E6  pop  bx
F000:21E7  cmp  ax, bx             ; AH:AL = 2E:2F  vs  computed sum
F000:21E9  jne  F000:2210
F000:21EB  mov  cx, cs:[0x2156]    ; the second bound, initialised at 4000:088C
F000:21F0  sub  cx, 0x36
F000:21F3  mov  si, 0x37
F000:21F6  push cs
F000:21F7  call F000:249B          ; sum B
F000:21FA  push bx
F000:21FB  mov  bx, 0x3E
F000:21FE  lcall F000:A546
F000:2203  mov  ah, al
F000:2205  inc  bx
F000:2206  lcall F000:A546
F000:220B  pop  bx
F000:220C  cmp  ax, bx
F000:220E  popaw
F000:220F  ret
F000:2210  or   al, 0xff           ; failure
F000:2212  jmp  F000:220E
```

The second bound is a runtime variable:

* `F000:1F77` (`SLAB 0x02CB5`) = `0x00F5` — static in every version, never written;
* `F000:1CD8` (`SLAB 0x02A16`) = `0x0100` — static;
* `4000:0870` reads both and stores `min([0x1F77],[0x1CD8]) - 1` at `F000:2156`
  (`SLAB 0x02E94`): `min(0xF5,0x100) - 1 = 0xF4`. So the verifier's second range is
  `0x37..0xF4`, and `0xF4` is excluded. **[proved for 1101; the 0304 initialiser at
  `0x11593` has the same `min-1` shape with bound `0x100`, and every version has
  `[0x1F77]=0xF5` with the same exclusion table, so the effective set is the same even
  if a particular build's verifier bound were the raw `0xF5`: both `0xF4` and `0xF5` are
  excluded]** The effective set is the same 121 bytes as the writer's `0x37..0xF5`.

The verifier is called from POST at `4000:34C4` (`lcall F000:2214`). A non-zero result
takes the CMOS-diagnostic path: it sets bits in the CMOS status byte
(`or al, 0x5C` then the `F000:8EE4` write) and calls `4000:3781`, which writes the
cached setup values back to CMOS and calls `F000:24AA` (the checksum writer). That is
the "reload defaults / rewrite CMOS" path — exactly the outcome the user wants to avoid.
**[proved by the call and the code shapes; the defaults themselves live in the setup
module, not in this fragment]**

### 2.6 Where the sums are updated

`F000:24AA` is the far entry to the writer. It is called from six places in the decoded
SLAB, all setup/CMOS-write paths (file offsets):

```
0x0AE04 (RUN_CSEG / F000:A0C6)   0x1449C (POST 4000:375E)
0x144DC (POST 4000:379E)         0x147B0 (POST 4000:3A72)
0x15951 (POST 4000:4C13)         0x1B420 (POST 4000:56E2)
```

The mirror checksum at `F000:22B4` also recomputes the same two sums over the RAM mirror
and compares/updates the mirror's `+0x2E`/`+0x3E` words, using `F000:2156` for the second
range. **[proved]**

### 2.7 All ten versions + 1101

The writer is fed by `mov cx, cs:[Vw]`; the static value is `0x00F5` in every image, and
the exclusion table is byte-identical in all of them. Only the addresses shift:

| BIOS | writer `ip` | `Vw` address | `Vw` | verifier `ip` | verifier `Vv` address | `0xAA` excluded? |
|---|---|---|---|---|---|---|
| 0304 | `0x27FE` | `0x22C7` | `0x00F5` | `0x2519` | `0x24A6` | no |
| 0305 | `0x27FE` | `0x22C7` | `0x00F5` | `0x2519` | `0x24A6` | no |
| 0403 | `0x27EE` | `0x22B7` | `0x00F5` | `0x2509` | `0x2496` | no |
| 0503 | `0x25BE` | `0x2087` | `0x00F5` | `0x22D9` | `0x2266` | no |
| 0602 | `0x25BE` | `0x2087` | `0x00F5` | `0x22D9` | `0x2266` | no |
| 0604 | `0x248E` | `0x1F57` | `0x00F5` | `0x21A9` | `0x2136` | no |
| 0802 | `0x247E` | `0x1F47` | `0x00F5` | `0x2199` | `0x2126` | no |
| 0803 | `0x247E` | `0x1F47` | `0x00F5` | `0x2199` | `0x2126` | no |
| 0902 | `0x247E` | `0x1F47` | `0x00F5` | `0x2199` | `0x2126` | no |
| 1001 | `0x247E` | `0x1F47` | `0x00F5` | `0x2199` | `0x2126` | no |
| 1101 | `0x24AE` | `0x1F77` | `0x00F5` | `0x21C8` | `0x2156` | no |

`Vv`'s static value is `0` in every image; it is computed at POST from `Vw` and the
static bound, exactly as in §2.5. The exclusion table and the token/bit are identical, so
a single runtime algorithm serves all eleven images. **No scheme changed at a revision.**
**[proved by the per-version decode; addresses from `tools/bios/cmos_checksum.py analyze`]**

### 2.8 The "high-bank checksum" answer

There is **no separate high-bank/extended checksum**. The extended bytes are covered by
the ordinary second checksum at `0x3E/0x3F` (they are read through `0x72/0x73` by the
generic reader). The earlier candidates `0xB5/0xB6` are *inside* the summed range and
are not excluded — they are ordinary checksummed bytes, not checksum storage. Nothing
in the decoded SLAB, the PE module, the CPU module or the boot block reads a 16-bit
sum of `0x80–0xFF` and stores it at `0xB5/0xB6`. **[proved: the only sum loops are the
two in `F000:24AE`; the only CMOS write primitive is `F000:A54A`/`F000:6C15`]**

---

## 3. Award/Phoenix: what exists, and why it is still not enough

### 3.1 The `0x2E/0x2F` checksum **does** exist in both samples

Both `713D1P53.rom` and `713D1S50.rom` contain the same routine at **`E000:EF40`**
(ROM file offset `0x1EEF40`; the bytes are identical in both images):

```
1EEF40  33 DB           xor  bx, bx
1EEF42  32 E4           xor  ah, ah
1EEF44  B1 90           mov  cl, 0x90        ; index 0x10 with NMI bit set
1EEF46  8A C1           mov  al, cl
1EEF48  E6 70           out  0x70, al
1EEF4A  E4 71           in   al, 0x71
1EEF4C  03 D8           add  bx, ax          ; 16-bit sum
1EEF4E  FE C1           inc  cl
1EEF50  80 F9 AE        cmp  cl, 0xAE        ; continue through 0xAD
1EEF53  75 F1           jne  1EEF46
1EEF55  B0 AE           mov  al, 0xAE        ; CMOS 0x2E
1EEF57  E6 70           out  0x70, al
1EEF59  E4 71           in   al, 0x71
1EEF5B  8A E0           mov  ah, al          ; AH = 0x2E
1EEF5D  B0 AF           mov  al, 0xAF        ; CMOS 0x2F
1EEF5F  E6 70           out  0x70, al
1EEF61  E4 71           in   al, 0x71
1EEF63  3B D8           cmp  bx, ax          ; plain sum vs stored BE word
1EEF65  74 03           je   1EEF6A
1EEF67  E9 72 FF        jmp  1EEEDC          ; mismatch -> CMOS-invalidate path
1EEF6A  E9 BA F9        jmp  1EE927          ; match -> continue boot
```

* coverage: logical `0x10–0x2D` (30 bytes), **no exclusions**;
* algorithm: plain 16-bit byte sum, no complement;
* storage: `0x2E` = high byte, `0x2F` = low byte (big-endian);
* the loop starts at `CL=0x90` (NMI-disable bit set + index `0x10`) and stops at
  `CL=0xAE` (index `0x2E`), so exactly `0x10–0x2D` is read.

**[proved by the bytes above in both SHA-verified ROM copies]**

The mismatch path at `0x1EEEDC` is real and is not a no-op: it selects CMOS `0x51`,
sets bits `0xC0` in it (the "CMOS bad" status), and jumps into the block at
`0x1EEE9C–0x1EEEDA`, which walks the high standard bank from `0xFF` down to `0x93`
writing `0x00`, walks the extended bank from `0xFF` down to `0x81` writing `0x00`, and
writes `0xFF` to CMOS `0x2E` and `0x7D` (`0x1EEEC4`) — i.e. a CMOS-invalidate/defaults
path, not a warning. The success path jumps straight to `0x1EE927` and continues boot.
**[proved that the bytes are there and the jumps are as stated; which of the two paths
the continuation actually chains to is [inferred] — see the caveat below]**

### 3.2 The caveat, stated honestly

* The routine is embedded in the module whose string is **`= Award Decompression
  BIOS =`** at `0x1EEF91`, in the `E000` block (`ROM 0x1E0000–0x1EFFFF`).
* It is **not the target of any direct near or far branch** in the image: it sits
  between an unconditional `jmp 1EEF6A` at `0x1EEF3E` and the success target. Entry is
  via the module's stack-based state machine (the `mov sp, …; jmp …; ret` idiom), so
  the exact call chain is **[inferred]**.
* Therefore the statement "the Award BIOS verifies `0x2E/0x2F` at every boot" is
  **[inferred]**; the algorithm and the code are **[proved]**, reachability is not.
* More importantly for the product: **the VT-x item's CMOS byte is now located** —
  logical CMOS **`0x44`, bit 4** — from the `_ITEM.BIN` record
  (`AWARD_PHOENIX_VTX_TRACE.md` §6.2). The byte is outside `0x10–0x2D`, so the
  `0x2E/0x2F` sum is *not* involved in flipping it.

### 3.3 What the checksum evidence implies about the bank layout

The routine sums exactly the classic Award setup block `0x10–0x2D` and stores its sum at
`0x2E/0x2F`. It says nothing about bytes outside that block. The item's byte is now known
to be **outside** it:

* the VT-x bit is logical CMOS **`0x44`, bit 4** (mask `0x0010`), so a flip does **not**
  touch `0x2E/0x2F` — the analyser reports `coverage_covers_target=0` and
  `checksum_kind=none`;
* that removes the "wrong checksum means defaults on the next boot" risk for this board,
  and it is why the Award core went from `REFUSED_AWARD_ITEM_OUTSIDE` to an answer;
* the routine's reachability is still **[inferred]** (no direct branch), which matters for
  the *Award-verifies-its-CMOS* claim but not for this byte, because this byte is not in
  the sum.

---

## 4. The feature: detection → derivation → checksum-verify → gated write → confirm

### 4.1 Hard precondition P0 — verify-before-write

> **No write of any kind is issued unless the checksum computed over the *unmodified*
> CMOS image matches the stored value(s) exactly.**

For AMI that means both:

```
sum1 = sum(cmos[0x10:0x2E]) & 0xFFFF
sum2 = sum(cmos[i] for i in 0x37..0xF5 if i not in EXCLUDED) & 0xFFFF

require  cmos[0x2E] == sum1 >> 8  and  cmos[0x2F] == sum1 & 0xFF
require  cmos[0x3E] == sum2 >> 8  and  cmos[0x3F] == sum2 & 0xFF
```

If either fails, the tool **does not write**. It reports the two computed vs stored
values and refuses. A wrong algorithm is worse than a refusal: it turns a recoverable
setting into defaults on the next boot.

The check must run on a **fresh read of the live CMOS**, not on a cached image and not on
a default table from the ROM. That is what proves the algorithm *on this machine*.

### 4.2 Detection

The tool must know the core and the board/BIOS before it can choose the algorithm:

1. read SMBIOS/DMI (board vendor/product/version, BIOS version/date) or the equivalent
   from the hypervisor's platform data;
2. match against `hw/bios/known-boards.json` (board + BIOS version keys). Unknown board,
   unknown BIOS version, or a core we have not decoded → **refuse**;
3. AMI core + one of the ten P5G41T-M LX versions (or 1101) → the algorithm in §4.1;
4. Award core → the item byte is derived from the ROM (`_ITEM.BIN` record or the
   embedded F-segment page table, `docs/VTX_ROM_ANALYSER.md` §5); the 6
   `AWARD_AMBIGUOUS_ITEM` images still refuse because two titles exist and the
   identity rule does not consult the record table (§6).

Never infer the core from the ROM file name; use the decoded container/core banner and
the DMI identity.

### 4.3 Derivation (dry run, no write)

Given a verified CMOS image `C` and the target `(index=0xAA, mask=0x80)`:

```
old      = C[0xAA]
new      = (old & ~0x80) | (value ? 0x80 : 0)      # value 0/1 from the user's intent
delta    = new - old
new_sum1 = sum1(C)                                  # unchanged: 0xAA is outside 0x10-0x2D
new_sum2 = (sum2(C) + delta) & 0xFFFF              # 0xAA is in the second range
plan     = { write 0xAA <- new,
             write 0x3E <- new_sum2 >> 8,
             write 0x3F <- new_sum2 & 0xFF }
```

Verify in the dry run that recomputing `sum2` over `C` with `C[0xAA] = new` gives the
same `new_sum2`; if the delta arithmetic and the full recomputation disagree, refuse
(that would mean the model is wrong). Print the plan, the old/new byte, and both
checksums; do not write yet. The user must confirm.

### 4.4 The gated write sequence

1. **Dump** the whole 256-byte logical CMOS to a timestamped file (see §4.7 for how to
   read both banks), plus `rdmsr(0x3A)`, `CPUID.1:ECX`, DMI identity, and SHA-256 of the
   dump. This is the recovery artefact.
2. Run P0 (§4.1) on the dump. On failure: **stop**, change nothing, print the refusal.
3. Re-read the three target bytes (`0xAA`, `0x3E`, `0x3F`) immediately before writing and
   confirm they still match the dump. If not, restart from 1.
4. Write **only**:
   * `0xAA` (extended index `0x2A`, ports `0x72/0x73`), preserving every other bit;
   * `0x3E` and `0x3F` (standard ports `0x70/0x71`), big-endian.
   `0x2E/0x2F` are **not** touched (sum A is unchanged). Write the checksum bytes after
   the data byte, so the only interruption window leaves a detectable bad checksum, not
   a silent wrong setting.
5. **Read back** `0xAA`, `0x3E`, `0x3F`; recompute P0 on a fresh full dump. If the
   read-back differs from the plan, attempt to restore the original three bytes from the
   dump and report failure.
6. **Cold reset** (power cycle). A warm reset re-runs POST too, but the MSR is volatile
   and the setup help text says "A full reset is requried"; cold reset is the unambiguous
   choice.
7. After boot: `rdmsr(0x3A)`. Expected `0x5` on a non-SMX CPU (`VMXON outside SMX` +
   LOCK), or `0x3`/`0x5` on an SMX CPU. `0x1` = the gate still sees VT-x disabled:
   report "written and checksum-verified, but not effective" and offer to restore the
   dump.

The order is deliberate: the dump exists before the first write; the checksum is proved
before the first write; the data byte is written before the checksum; the read-back and
the post-boot `rdmsr` are the two confirmations.

### 4.5 How to read and write the two banks

The logical CMOS image is 256 bytes. For the AMI boards:

```
standard bank, logical index i in 0x00..0x7F:
    out 0x70, i | 0x80     ; keep NMI disabled during the access
    in  al, 0x71           ; read
    out 0x70, i | 0x80
    out 0x71, value        ; write

extended bank, logical index i in 0x80..0xFF:
    out 0x72, i - 0x80
    in  al, 0x73
    out 0x72, i - 0x80
    out 0x73, value
```

The BIOS itself reads standard indices with the raw index (NMI enabled) in its checksum
loop and with `0x8F`-style masked indices elsewhere; the **data byte is the same** either
way. Using `i | 0x80` for our accesses keeps the NMI latch disabled for the duration,
which is the safer choice for a one-shot write. The NMI bit is not part of the CMOS data.

### 4.6 Refusal conditions (any one is a hard stop)

| condition | why | user is told |
|---|---|---|
| board or BIOS version not in the known table | wrong algorithm/bit | `REFUSED_UNKNOWN` |
| either AMI sum does not match the stored value on the live dump | we do not understand this machine's bank; a write could be discarded or defaulted | `REFUSED_CHECKSUM` (with computed/stored values) |
| `cmos[0x0D] & 0x80` (RTC valid-RAM bit clear) | settings may not persist; battery is dying | `REFUSED_BATTERY` |
| `CPUID.1:ECX[5] == 0` | the CPU has no VMX; the setup bit cannot enable it | `REFUSED_NO_VMX` |
| `rdmsr(0x3A)` already `LOCK=1` with `VMXON` bits set | already enabled; no write needed | `ALREADY_ENABLED` |
| read-back differs from the plan | write did not stick / chip aliasing | `WRITE_VERIFY_FAILED` (restore attempted) |
| no cold reset available (VM, kexec-only, remote) | cannot prove the result | `REFUSED_NO_RESET` |
| Award/Phoenix core | item byte unknown, checksum coverage unproved for it | `REFUSED_AWARD` |
| user did not confirm the dry-run plan | consent | `CANCELLED` |

A failed P0 is **not** retried with a guessed range. The tool may report the candidate
ranges it tried (the exact algorithm, then the conservative `0x37–0x3D` variant) but if
none matches it stops. Trying variants until one "looks right" would defeat the purpose
of P0.

### 4.7 Recovery

* The full dump from step 1 is the recovery image. Restoring `0xAA`, `0x3E`, `0x3F`
  (and, if the user also changed anything else, the whole dump) returns the machine to
  the previous state; no flash write is involved.
* Clearing CMOS (jumper/battery) is the last-resort recovery and reloads defaults — it
  is recoverable but loses settings. The design's whole point is to never need it.
* If the machine does not POST after the write, the same dump can be restored from DOS
  or another OS; the CMOS chip is battery-backed and writable without the BIOS.

### 4.8 What this design deliberately does not do

* No ROM patch. The AMI patch point exists (`0x12AD4`/`0x12E05`), but it means rebuilding
  the compressed AMIBIOS8 part and flashing a soldered SPI chip with no recovery. That
  is the last resort, not the product.
* No vendor utility (AFUDOS/MMTool/AMIBCP) is run; no undocumented SMI is invoked.
* No "guess the checksum variant until one matches". P0 is the only gate.
* No writes at all on the Award core until the item's CMOS byte is located.

---

## 5. What can be offered today

| core / BIOS | target | checksum proven | offer? |
|---|---|---|---|
| AMI 0304, 0305, 0403, 0503, 0602, 0604, 0802, 0803, 0902, 1001, 1101 | `0x2A` bit 7 | yes: `0x2E/0x2F = sum(0x10–0x2D)`, `0x3E/0x3F = sum(0x37–0xF3 with exclusions)`, both big-endian | **yes**, gated by P0; dry-run + confirmation; dump first; cold reset; confirm `rdmsr(0x3A)` |
| Award/Phoenix 6.00PG (713D1P53 / 713D1S50) | standard `0x44`, bit 4 (mask `0x0010`), derived from the `_ITEM.BIN` record; `0x44` is outside `0x10–0x2D`, so a flip is checksum-free | `0x2E/0x2F` algorithm proved, and the analyser reports the item byte plus whether a loop covers it | **yes**, when the analyser answers; otherwise `REFUSED` |

The AMI offer is per-machine, not per-ROM: even on a listed version, P0 must pass on that
machine before the write. If it does not, the answer is `REFUSED_CHECKSUM`, not a guess.

---

## 6. Open items

1. **Award item location - resolved.** The `_ITEM.BIN` route (Dell) and the
   embedded F-segment page table (Gigabyte) derive the byte/bit from the ROM
   alone; see `docs/VTX_ROM_ANALYSER.md` §5.  The 6 `AWARD_AMBIGUOUS_ITEM`
   images still refuse because two titles exist and the current identity rule
   does not consult the record table - a named gap.
2. **Award checksum reachability - still inferred.** The `E000:EF40` routine has
   no direct branch target; the entry is via the decompression module's
   stack-based state machine.  A single trace (or an emulator run) would settle
   whether it runs on every boot.
3. **AMI hardware confirmation of the toggle.** The analysis proves what the ROM reads
   and what the checksum is; one real `rdmsr(0x3A)` before/after a verified flip is the
   remaining ground truth. P0 is designed to make that test safe.
4. **Second-machine validation of P0.** On a board whose CMOS was cleared or whose
   battery is old, the stored sum may not match because the defaults were never
   checksummed. That is a refusal, by design; it is worth measuring how often it happens.

---

## 7. Reproduction

* `tools/bios/cmos_checksum.py analyze out/decoded/1B_SLAB.bin` — locates the writer,
  `Vw`, the verifier, `Vv`, and the exclusion table; prints the effective coverage and
  whether `0xAA` is excluded. Works on every `0902`/`1001`/`0304` decoded SLAB.
* `tools/bios/cmos_checksum.py verify --core ami --cmos <256-byte dump>` — the P0 check.
  `--flip 0xAA:0x80` additionally prints the `0x3E/0x3F` bytes to write; it never writes.
* `tools/bios/cmos_checksum.py selftest` — synthetic image, proves the arithmetic and
  the delta/recompute agreement.
* The ROM hashes and the ten-version derivation are in
  `docs/ASUS_AMI_MSR3A_VTX_TRACE.md` §17 and `hw/bios/known-boards.json`.
* The runtime side of this design now exists for the read/derive half:
  `hw/bios/vtx_rom_analyse.c` derives the byte, the bit and the checksum from a
  ROM image (and from a live F-segment for the Award core), and
  `hw/bios/vtx_rom_read.c` is the read-only flash reader of
  `docs/ROM_SELF_ANALYSIS.md` §2.  Both are host-tested;
  `docs/VTX_ROM_ANALYSER.md` reports the verdicts and the CI coverage.  The P0
  gate, the write, the read-back and the cold reset are now implemented in the
  `[V]` flow and proven in Bochs (`docs/VTX_ENABLE_FLOW.md` §3-§4); they have
  not run on a board.
* Award: the checksum bytes are at `0x1EEF40` in both `713D1P53.rom`
  (`C92151B7…52DE77`) and `713D1S50.rom` (`093426DC…F655C05`), byte-identical; the
  disassembly above is the complete loop.

---

## Appendix A — addresses used in this document (1101 unless stated)

| item | address | note |
|---|---|---|
| AMI checksum writer | `F000:24AE` (SLAB `0x031EC`) | writes `0x2E/0x2F` and `0x3E/0x3F` |
| AMI checksum writer far entry | `F000:24AA` (SLAB `0x031E8`) | six call sites |
| AMI checksum verifier | `F000:21C8` (SLAB `0x02F06`), far entry `F000:2214` | called from `4000:34C4` |
| sum helper | `F000:247F`; exclusion search `F000:2465`; table `F000:1DD8` | SLAB `0x02B16` |
| second-sum bound | `F000:1F77` = `0x00F5`; `F000:1CD8` = `0x0100`; `F000:2156` = `0xF4` after `4000:088C` | |
| generic byte reader | `F000:A530`; ext primitive `F000:6C08` / write `F000:6C15` | `>= 0x80` → ports `0x72/0x73` |
| standard byte primitive | `F000:8EC4` (read) / `F000:8ED4` (write) | ports `0x70/0x71` |
| mirror checksum | `F000:22B4` | compares/updates the RAM mirror |
| Award checksum | `E000:EF40` (ROM `0x1EEF40`) | both 6.00PG samples, byte-identical |
| Award success / mismatch | `E000:EF6A` → `0x1EE927` / `E000:EF67` → `0x1EEEDC` | |

## Appendix B — the reference check (Python, no I/O)

```python
EXCLUDED = set([0x2E,0x2F,0x33,0x34,0x35,0x36,0x3E,0x3F,
                0x54,0x58,0x59,0x60,0x6E,0x70,0x79,0xA3,0xA9] +
               list(range(0xB7, 0xF0)) + [0xF4, 0xF5])

def ami_sum1(c): return sum(c[0x10:0x2E]) & 0xFFFF
def ami_sum2(c): return sum(c[i] for i in range(0x37, 0xF6)
                            if i not in EXCLUDED) & 0xFFFF

def verify_ami(c):
    s1, s2 = ami_sum1(c), ami_sum2(c)
    return (c[0x2E] == s1 >> 8 and c[0x2F] == s1 & 0xFF and
            c[0x3E] == s2 >> 8 and c[0x3F] == s2 & 0xFF)
```

The tool in `tools/bios/cmos_checksum.py` is this function plus the ROM-side locator and
the dry-run delta/read-back helpers.

## Appendix C — why `0xB5/0xB6` is not the high-bank checksum

The `0xB5/0xB6` high-bank-checksum candidate is disproved by the decode:

* `0xB5`/`0xB6` are **logical indices inside `0x37–0xF5`** and are **not** in the
  exclusion table; they are summed like any other byte;
* the only code that writes a 16-bit checksum writes `0x2E/0x2F` and `0x3E/0x3F`
  (`F000:24AE`), and the only code that reads a 16-bit checksum compares against the same
  four bytes (`F000:21C8`);
* no code computes a sum over `0x80–0xFF` and stores it at `0xB5/0xB6`.

So an edit to `0xAA` invalidates `0x3E/0x3F` — not `0xB5/0xB6`, and not `0x2E/0x2F`.

---

## 8. Two provenances for the bit: `derived`, and `inferred_from_revision`

The offer has one input that is not a checksum: **the bit itself**.  The
analyser can produce it two ways, and the difference is a safety property, not
a note.

### 8.1 The two provenances

| provenance | meaning | where it lives |
|---|---|---|
| **`derived`** | the bit came out of *this* image: the writer's token decoded by the image's own token→CMOS arithmetic, or the item's own 25-byte record, and it passed every gate (decoder, bank route, cross-check, checksum, title, and the setup-item map's collision test) | result v3: `Provenance = DERIVED`, `Target` set, `Refused = FALSE` |
| **`inferred_from_revision`** | the bit came from a **later BIOS of the same board** because this image has *no VT item at all*: the later image's bit is derived and passes the full gate, that exact bit is unclaimed in this image's own setup-item map, and this image's `Presence` is `hidden` or `absent` | `VtxResultMarkInferred()`, with the source image's SHA-256 and version label in `Inferred*` |

An inference is **only ever applied to a refused result with no target**
(`VtxResultMarkInferred` refuses anything else, and refuses a second inference),
so in the result struct an inferred bit is *not* an answer: `Refused` stays
`TRUE`, `Target` stays `NONE`, and the bit lives in separate `Inferred*` fields.
No code path turns an inference into a derivation.

### 8.2 The wording, and its one owner

The sentence the user sees is composed by `VtxProvenanceWording()` and printed
verbatim — on the boot menu's `[D]` page, which already prints the driver's
refusal `Detail` as-is (`hw/platform/Sse42HvRefusal.h`), and by the analyser's harness:

```
DERIVED FROM THIS IMAGE: CMOS 0xAA bit 7 (mask 0x0080)

INFERRED, NOT DERIVED FROM THIS IMAGE: CMOS 0x5E bit 6 (mask 0x0040)
  transferred from BIOS A7512IMS.17E sha256 7274…4BA1
  - confirm the bit on the machine before relying on it
```

The warning comes first on purpose, so a line truncated to a menu row still says
the one thing that matters.  The boot menu's own vocabulary is
`SSE42HV_BOOT_VTX_DERIVED_WORD` / `SSE42HV_BOOT_VTX_INFERRED_WORD`
(`hw/release/bootmenu/Sse42HvBootText.h`), and its static VT-x advice line names
no bit at all: the bit, and its provenance, come from the analyser through the
`[V]` flow and the refusal record.

### 8.3 What an inference may and may not do here

* It **may** be shown to the user as a candidate, with the source image and its
  SHA-256, behind the same "here is the plan, confirm it" screen.
* It **may not** be written to CMOS on the strength of P0.  P0 proves the
  checksum *algorithm* on this machine; it says nothing about which bit is the
  VT toggle, and an inferred bit has no in-image evidence for that.  Writing one
  needs an additional confirmation — the user seeing the setup item change, or a
  cold-boot `rdmsr(0x3A)` comparison — recorded as such.
* It **may not** be reported as the board's answer in any table, CSV or log
  without the `inferred_from_revision` label and the source SHA-256.
  `docs/VTX_REVISION_TRANSFERS_ROUND9.csv` is a separate file from
  `docs/VTX_ROM_CORPUS_ROUND9.csv`, and its rows carry `refused=1`, `target=0`.

### 8.4 Why the transfer exists at all

Because the corpus showed a real case where it is safe and informative: the MSI
P45 Platinum v1.6 (`A7512IMS.160`) has the item hidden — the code reads the
token, the map shows the bit unclaimed, and no title exists — and the v1.7E beta
(`A7512IMS.17E`) adds the title with **the same token and the same bit**
(`docs/VTX_ROM_CORPUS_VALIDATION.md` §14.5).  That is the one board pair in 1288
cores where all three conditions hold; 39 other revision pairs are skipped, 28
of them because the older image *has* a VT item (the width-gate group, whose bits
are revision-specific and must never be transferred).

---

## 9. AMD SVM: a different MSR, and a different meaning for the bit

The AMD gate is **`VM_CR`, MSR `0xC0010114`**:

```
bit 4  SVMDIS   1 = SVM disabled
bit 3  LOCK     1 = SVMDIS cannot be changed until the next reset
```

`EFER.SVME` (bit 12) is the actual enable and is set by software.  The BIOS
disables AMD-V by setting **both** bits (`VM_CR = 0x18`); a BIOS that never
writes `VM_CR` leaves software free to enable SVM.  The analyser's AMD answer
therefore has a different shape from the Intel one:

| field | meaning |
|---|---|
| `SvmCrValueExpected` | the value the writer produces on the path that sets SVMDIS: `0x18` locked-off, `0x08` lock-only, `0x10` SVMDIS-only, `0x00` neither |
| `SvmCrValueOther` | the other branch's value (`0x08` on the M3A32 enable path; `0x00` when the gate skips the writer) |
| `SvmGateSource` | `token` (AMI token read), `cmos-imm` (`mov ax,(mask<<8)\|index; call helper`), or `cmos-inline` (`out 0x70/in 0x71; bt`) |
| `SvmNoGate` | positive answer: the BIOS never writes `VM_CR`, so no CMOS change is needed |

**The real K8/K10 answers** (hashes and evidence in
[`AMD_SVM_ROM_ANALYSIS.md`](AMD_SVM_ROM_ANALYSIS.md)):

| board | gate | CMOS byte/bit | `VM_CR` predicted | checksum |
|---|---|---|---|---|
| ASUS M2A-VM 5001/2302 (Award 6.00PG) | `mov ax,0198h; call helper` | extended `0x18`/0 (`0x0001`) | `0x18` (gate bit 1 → lock) | **outside** the 0x10–0x2D loop → checksum-free flip |
| ASUS Crosshair 1207 (Award 6.00PG) | `mov ax,0143h; call helper` | standard `0x43`/0 (`0x0001`) | `0x18` (gate bit 1 → lock) | outside, checksum-free |
| ASUS M3A32-MVP Deluxe 2301 (AMI) | `mov al,4Dh; out 70h; in 71h; bt ax,1` | standard `0x4D`/1 (`0x0002`) | `0x18` disabled path; `0x08` enabled path | **covered** by `0x3E/0x3F` |

The AMD gate polarity is **not** always "bit 1 = enable".  On M2A-VM/Crosshair
the gate bit **set** takes the lock path; on M3A32 the gate bit **clear** takes
the SVMDIS path.  The analyser reports `SvmGateValue` (the value that selects
the SVMDIS path) so a future toggle cannot invert it, and a dry run must use the
reported polarity rather than the item's name.

**What P0 means for AMD.**  The same verify-before-write rule applies, but the
checksum story differs per board: M3A32's `0x4D` is inside the `0x3E/0x3F` sum,
so a flip must rewrite `0x3E/0x3F`; the two Award boards' bytes are outside the
`0x10–0x2D` loop, so their flip is checksum-free.  No flip has been performed.

## History notes

### Provenance moved out of the body

* 2026-12-09: the design was recorded as implemented in
  `hw/release/bootmenu/Sse42HvVtxEnable.c` and the boot menu's `[V]` flow, and
  exercised end to end in Bochs (`docs/VTX_ENABLE_FLOW.md` §4); no hardware
  write had been performed as of that status.
* Round 9: the analyser gained the two bit provenances (`derived`,
  `inferred_from_revision`); that round's revision-transfer artefacts
  (`docs/VTX_REVISION_TRANSFERS_ROUND9.csv`, `docs/VTX_ROM_CORPUS_ROUND9.csv`)
  carry `refused=1`, `target=0`.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 3a757f0 | build: move the guest/platform/gfx modules into hw/ (source-tree step 4/4) |
| 2026-12-09 | 071d015 | fix(ci,docs): usbswap idle queue, wiki republish, capabilities refresh |
| 2026-12-09 | 2988469 | docs: drop the trailing blank line at EOF |
| 2026-12-09 | 4f62ecc | feat(bios): AMD SVM target (VM_CR) with token, direct and inline gates |
| 2026-12-09 | aa486a0 | feat(bios): item-CMOS bit map, collision check, hidden items, labelled transfer |
| 2026-12-08 | 75299ec | feat(bios): answer the Award VT-x item from _ITEM.BIN, no F-segment needed |
| 2026-12-08 | ef22a6d | feat(bios): derive the VT-x CMOS bit from the ROM itself, no database |
| 2026-12-08 | 2d387f4 | docs(bios): resolve the CMOS checksums that cover the VT-x toggle |
