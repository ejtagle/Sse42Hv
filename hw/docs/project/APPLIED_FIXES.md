# Applied fixes — v0.25.10 + audit patch + `fixes_c6_c8.patch`

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Eight changes, chosen because each one is (a) independently fatal or provably
wrong, (b) small and reviewable, and (c) verifiable either on the target board
or by a harness in `tests/`. Nothing here is speculative: every change either
removes a guaranteed failure or implements behaviour the architecture requires.

Apply order:

```
# from the directory that contains Sse42HvDxe/
# in a tree that already has sse42hv_audit_fixes.patch applied
git -c core.autocrlf=false apply -p1 fixes_c6_c8.patch
```

Use `core.autocrlf=false` (or plain `patch -p1`): with autocrlf enabled, git
rewrites the patched files to CRLF, which makes the tree inconsistent with the
rest of the sources. (The patch itself is LF-only and reverts/forward-applies
cleanly.)

---

## C6 — VMCS MSR load/store lists disarmed (`Vmx.c`)

**Was:** three lists (`MsrExitStore`, `MsrExitLoad`, `MsrEntryLoad`) seeded once
from the *host* MSRs at VMCS creation and never updated. They listed
`FS_BASE, GS_BASE, KERNEL_GS_BASE, STAR, LSTAR, CSTAR, FMASK, SYSENTER_CS/ESP/EIP,
TSC_AUX`.

**Why it is fatal, three ways:**

1. The VM-entry MSR-load area is applied **after** the guest-state area, so every
   VM entry wrote the seed values over whatever the guest had programmed —
   including the `VMCS_GUEST_FS_BASE` / `GUEST_GS_BASE` / `GUEST_SYSENTER_*`
   fields that `HandleMsrWrite` writes. The guest could never set `LSTAR`
   (`SYSCALL` would jump to the firmware's value), `FS_BASE` (TLS), or
   `KERNEL_GS_BASE` (`SWAPGS` → KPCR). Windows x64 cannot survive this.
2. `IA32_CSTAR (0xC0000083)` is AMD-only and `IA32_TSC_AUX (0xC0000103)` needs
   RDTSCP (Nehalem+). Loading an unsupported MSR fails VM entry with reason 34
   ("MSR loading"), which the dispatcher treats as fatal.
3. The seeding `RDMSR` of those two MSRs raises `#GP` in root mode at driver
   init, before the private root IDT is installed — so it lands in the
   firmware's handler.

**Now:** `Ctx->MsrListCount = 0`. `FS_BASE`, `GS_BASE` and `SYSENTER_*` are
already switched by the processor through their VMCS guest-state fields; nothing
in VMX root uses the remaining four.

**Verify:** `Vmlaunch` succeeds (no exit reason 34); from a guest driver,
`wrmsr 0xC0000082, <value>; rdmsr 0xC0000082` returns the written value, and a
`SYSCALL` lands at that address.

---

## C7 — the four no-VMCS-field MSRs are written through to hardware (`Msr.c`)

**Was:** `WRMSR` to `STAR`, `LSTAR`, `FMASK`, `KERNEL_GS_BASE` updated only a
per-CPU shadow. The shadow was never applied to the MSR, so `SYSCALL`/`SYSRET`/
`SWAPGS` executed against whatever the firmware left in hardware. Combined with
C6 this made the guest's syscall path and TLS unusable.

**Now:** the shadow update is followed by `AsmWriteMsr64 (Msr, Value)` for those
four. (`CSTAR` is deliberately not written — it does not exist on Intel.)

**Verify:** as for C6. Note this is the write-side counterpart of C6: C6 stops
the list from reverting the value, C7 makes the value actually arrive.

---

## C1 — per-CPU arena budget (`VmxHost.c`)

**Was:** `VMX_HOST_ARENA_PER_CPU_PAGES 13`, while the bring-up path allocates
1 (VMXON) + 4 (VMCS, MSR bitmap, I/O bitmaps A/B) + 3 (MSR lists) + 8 (host
stack) = **16** pages. Arena size is `N*13 + 69 + 1`; with one CPU that is 83
pages, of which 69 are infrastructure — 14 left for 16 needed.

**Consequence:** the last allocation (the 8-page host stack in
`VmxSetupVmcsHost`) returns NULL, `VmxInitialize` fails, the driver logs "OS will
boot on bare metal" and a bare Wolfdale cannot boot 25H2 at all. This is the
first thing that happens on the target and it happens for every CPU count.

**Now:** 17 pages per CPU (16 + one page of alignment slack), with the itemised
budget in the comment. The comment also records that enabling S3 needs 9 more
pages per AP for the park VMCS and its host stack.

**Verify:** `VmxHost` no longer logs `arena exhausted`; the log shows
`VMX: armed` for every CPU. Dump `mHostArenaNextOff`/`mHostArenaSize` after
bring-up — expect ~95 % utilisation, not >100 %.

---

## C2 — guest `RBP` preserved across VM exits (`VmxExitAsm.S`)

**Was:** the prologue pushed the guest's `RBP` and then did `mov %rsp, %rbp`
"frame pointer for any debug spills"; the spill block later stored `%rbp` into
`gGuest->Rbp`, and the resume path loaded that back into the guest. Every VM exit
replaced a nonvolatile guest register with a host stack address.

**Consequence:** silent corruption of the interrupted function's frame on the
first interception (CPUID, early boot). Nothing else in the stub needs a frame
pointer — `%r11` is the per-CPU slot pointer.

**Now:** the `mov %rsp, %rbp` is deleted and the reason is documented in place.
`%rbp` holds the guest's value from the `push` to the spill, so the spill is
correct by construction.

**Verify:** a guest-side test that loads a known pattern into `RBP`, executes an
emulated instruction, and compares `RBP`; or simply that Windows gets past the
first CPUID. (This bug cannot be seen in a self-test whose stub does not use
`RBP`.)

---

## C3 — I/O exit qualification size code, and INS/OUTS (`VmxExit.c`)

**Was:** `Size = Qual & 0x7` then compared against 1/2/4 as if it were a byte
count. The SDM (Vol. 3C, Table 27-5) encodes **0 = 1 byte, 1 = 2 bytes,
3 = 4 bytes**; 2 and 4–7 are reserved. So:

| guest instruction | field | old behaviour |
|---|---|---|
| `inb`/`outb` | 0 | dropped as "reserved", RIP advanced |
| `inw`/`outw` | 1 | performed as **one byte** |
| `inl`/`outl` | 3 | dropped as "reserved" |

Every 1-byte access (CMOS, KBC, RTC, serial, VGA) and every 4-byte access (PCI
config at `0xCF8/0xCFC`) was silently skipped, so Windows never enumerated PCI
and never found a boot disk; every 2-byte access was truncated, so the PM1a_CNT
sleep detection could never see `SLP_TYP`/`SLP_EN`.

**Now:** the field is decoded as a size code; reserved codes are logged and
skipped; string I/O is dispatched to a new `HandleStringIo()`.

`HandleStringIo()` implements the one-element-per-exit model that unconditonal
I/O exiting requires: perform one element, advance `RSI`/`RDI` by ±size
(`RFLAGS.DF` selects direction), decrement `RCX` for a REP form, and advance
guest RIP only when the count reaches zero. Guest faults are injected through
`InjectEmulatorFault()` (new) with the correct CR2 and error code, and the
instruction is left restartable. This matters on this board: an ICH7 SATA
controller in legacy IDE mode is driven with `rep insw` for PIO commands such as
IDENTIFY DEVICE.

**Verify:** a guest app that reads the PCI vendor/device of bus 0 device 0
through `0xCF8/0xCFC` returns real IDs; `outb 0x3F8` appears on a serial scope;
`rep insw` from `0x1F0` completes with `RCX` = 0 and advances RIP once.

---

## C8 — `CPUID.7` no longer leaks leaf `0xA` data (`Cpuid.c`)

**Was:** `case 0x7` passed the host's answer through with a few bits masked. Leaf
7 was introduced with Sandy Bridge (family 6, model `0x2A`); every host this
driver accepts (Core 2 / Penryn / Nehalem) answers an out-of-range basic-leaf
query with the contents of its highest implemented leaf — `0xA`, the
architectural performance-monitoring leaf. Reinterpreting that as structured
feature flags can advertise SGX/RTM/BMI/FSGSBASE to the guest, which would then
execute instructions the CPU does not have (`#UD`, bugcheck).

**Now:** `HostImplementsLeaf7()` (new) returns TRUE only for family 6 with
model ≥ `0x2A`; otherwise leaf 7 returns all zeros. The same reasoning should be
generalised to a whitelist (see P1-5 in `PRODUCTION_PLAN.md`) — the existing
default path only zeros leaves *above* the host's maximum, which is why leaf 7
slipped through.

**Verify:** a guest-side `CPUID(7,0)` returns `EAX=EBX=ECX=EDX=0` on the E8400;
`CPUID(0)` still returns the host maximum (0xA).

---

## C9 — decoder: SIB detection, RIP-relative operands, SIB no-base (`Emulator.c`)

**Was:** three defects in `Decode()` / `DecodeMemOperand()`:

1. REX.B was applied to the ModR/M.rm field *before* the "SIB follows" test, so
   `rm == 4` became `12` and the SIB byte was never consumed. Every memory
   operand whose base or index selects r8–r15 in a SIB form was decoded with a
   wrong length (one byte short) and a wrong base — e.g. `popcnt eax,[r12]`
   became a 5-byte instruction reading address 0.
2. `rm == 5, mod == 0` (RIP-relative) was decoded as an absolute `disp32`, and
   with REX.B it became `[r13+disp]`. RIP-relative is how compilers reach every
   global table.
3. The SIB "no base" form (`base == 101b, mod == 00`) added the displacement
   twice.

**Now:** the SIB test and the RIP/`[rbp]` escape use the **raw** 3-bit ModR/M
field; the effective address is resolved *after* `Length` is known so the
RIP-relative base is `OrigRip + Length`; the no-base form contributes zero; and
the non-SIB base uses `In->Rm` (which already carries REX.B) instead of
hard-coding RSP/RBP.

**Verify:** `tests/decoder_matrix.c` constructs every encoding form and knows the
correct answer by construction (no disassembler needed): 7 opcode templates ×
10 REX values × 2 address sizes × 3 segment overrides × 4 mod × all 256 SIB
bytes = **334 740 cases**.

```
before: 168 840 mismatches (50.4%)   161 490 wrong lengths, 161 280 wrong SIB
after :       0 mismatches (0.0%)
```

Run `tests/decoder_matrix.exe`; exit code 0 means no divergence.

---

## C10 — CPUID policy: advertise POPCNT + SSE4.2 only (`Cpuid.c`, `Vmx.c`, `DxeMain.c`)

> **Superseded:** the shipped policy later re-advertised SSE4.1 (emulated on
> 65 nm parts) and XSAVE/OSXSAVE, because Windows 11 25H2 requires them
> (`Cpuid.c:30`, `Xsave.c:10`; README §3).  The "Now" text below is the state at
> the time of this change, not the current policy.

**Was:** CPUID advertised SSE4.1, SSE4.2, POPCNT, MOVBE, AES-NI, PCLMULQDQ,
XSAVE and OSXSAVE, while only a fraction of those instruction sets was
implemented and Windows dispatched on the bits. The in-tree self-test even
asserted AESNI/PCLMUL/XSAVE **clear**, contradicting `Cpuid.c` — it would report
four failures on every boot.

**Now:** exactly `SSE4.1 | SSE4.2 | POPCNT | HYPERVISOR` (VT-x still hidden).
XSAVE/OSXSAVE, AES-NI, PCLMULQDQ and MOVBE are withdrawn from CPUID but **their
emulators remain in the tree as a safety net**: software that executes one of
those instructions without checking still `#UD`s, still traps, and is still
emulated correctly. Consistent follow-ups in the same change: leaf `0xD` reports
no state, the CR4 read shadow reports `OSXSAVE = 0`, and the self-test
expectation table matches the new policy.

Rationale (coverage, not capability): a promised-but-incomplete emulation is a
bugcheck, whereas an unadvertised instruction is never used on a hot path and
falls back to software that is faster and better tested than any interpreter.

**Verify:** guest-side `CPUID(1).ECX` shows bits 19/20/23 set and bits 1/22/25/26/27
clear; `CPUID(0xD)` is all zeros; Windows still boots to desktop (it does not
require any of the withdrawn bits).

---

## C11 — SIPI interpreter: two decoding bugs (`Sipi.c`)

Found by the new host harness (`tests/sipi_build/`), which compiles the real
`Sipi.c` against a flat-memory shim and sweeps all 256 one-byte opcodes.

1. **`0x66 A0-A3` (MOV moffs) sized the offset from the operand-size prefix.**
   The moffs offset follows the **address** size (`0x67`), not the operand size;
   `0x66` only changes the register width (and for A0/A2 not even that). With
   `0x66` present the interpreter consumed a 4-byte offset instead of 2, so it
   resumed decoding two bytes into the instruction. Fixed to key off
   `AddrSize32` and the comment corrected — the old comment asserted the wrong
   rule, which is how the bug survived.
2. **`E8 CALL rel16/rel32` read the displacement one byte too far** (`OpB[2]`
   instead of `OpB[1]`; `OpB` points at the opcode). The return address pushed
   was correct, but the target was computed from the bytes of the *following*
   instruction — e.g. `E8 00 01` landed at `0xFFFFDC04` instead of `0x1103`.

Both are outside the sequence the current Windows trampoline uses, which is
exactly why they were invisible to the existing self-tests.

**Verify:** `cd tests/sipi_build && python mk_sipi.py && clang -O1 -o
sipi_harness.exe sipi_harness.c sipi_shim.c && sipi_harness.exe` → 2008 cases,
118 distinct opcodes executed, **0 encoding mismatches, 0 memory violations, 0
nondeterministic results**.

### What the sweep also shows (not a defect, worth knowing)

* **Coverage**: 118 of 256 one-byte opcodes are executed. The gaps include
  several very common instructions: `0x40-0x4F` (`inc`/`dec` reg), `0x68/0x6A`
  (`push imm`), `0x80` (`or r/m8, imm8` — only `0x83` is handled), `0x8F`
  (`pop r/m`), the 8-bit ALU register forms (`0x00`, `0x02`, `0x08`…), `0xE0-E3`
  (`loop`/`jcxz`). An unhandled opcode halts the AP, so if the OS's trampoline
  changes these become a dead CPU, not a degraded one. The table printed by the
  harness is the thing to check against a new build's `HalpRMStub`.
* **Identity-map dependency**: the interpreter reaches instruction bytes, the
  stack and far-jump targets through **25 direct host-pointer casts** of
  guest-physical addresses (`B = (UINT8 *)(UINTN)Pc`, `*(UINT32 *)(UINTN)Linear`,
  …). Unlike the data-operand accessors, those are **not** gated by
  `SipiIsHostAddrSafe`. That works today only because the VMX-root CR3
  identity-maps RAM; it would become a host fault (and a machine halt) if the
  identity map is ever restricted — e.g. when P3 replaces it with a
  memory-map-based WB/UC map. The harness redirects all of them.

---

## C12 — SIPI interpreter: arithmetic flags, operand widths, 8-bit CMP (`Sipi.c`)

Found by adding a reference ALU model (`tests/sipi_build/sipi_ref.h`) to the
harness, then iterating until the model and the interpreter agreed. Seven
distinct defects, all invisible to the existing self-tests:

1. **The ALU flags were ZF/SF only.** `CF`, `PF`, `AF` and `OF` were never
   computed, and `ADC`/`SBB` ignored the incoming carry. Every
   carry/overflow-conditioned branch (`jb`, `jae`, `jl`, `jge`) therefore took
   the same path regardless of the operands. Replaced with one shared
   `SipiSetAluFlags()` covering all six flags at 8/16/32 bits.
2. **`SipiAlu8` had no `case 7`**, so every 8-bit `cmp` computed nothing and
   reported flags for a result of zero — `cmp al, 0x7F` with `AL = 0` said
   "equal".
3. **`ADD`/`SUB` consumed the carry-in** in the 8/16-bit result paths (only
   `ADC`/`SBB` may), so with `CF` set a plain `add` returned a result one too
   large.
4. **`AF` was never cleared** for arithmetic, so a stale auxiliary-carry bit
   from the previous instruction survived.
5. **16-bit register writes zeroed bits 31:16.** Three open-coded handlers
   (`0xB8-0xBF MOV r,imm`, `0xC7`, the shared `SipiStoreRmOrReg`) assigned a
   `UINT16` to the whole register. Hardware preserves the upper half; only a
   32-bit write replaces the register.
6. **`TEST r/m,r` used the 32-bit ALU** regardless of operand size, so
   `test ax,ax` on `AX = 0` looked at bits 31:16 and cleared `ZF`.
7. **`INC`/`DEC` never touched the flags at all** (they must set everything
   except `CF`, which they preserve).

**Effect:** semantic mismatches against the reference fell from **239 to 5** of
378 compared cases, and the structural checks stayed at 0.

**Still open (5 cases):** the rotate/shift flags for `0xC1` (4 cases — the
interpreter's flag result differs from the reference for the `ROL`/`ROR`
extensions) and one `0x8B MOV r, r/m` case. Both are small and the harness
reports the exact encoding and values.

This is what the semantic layer is for: the interpreter was written to execute
one specific trampoline, and its instruction semantics turned out to be
approximations in the places the old self-tests never looked.

---

## C13 — SIPI interpreter: dispatch gaps and one more width bug (`Sipi.c`)

Driven by the harness's coverage table (the per-opcode grid it prints):

* **`0x40-0x4F` (`inc`/`dec r16/r32`) added.** Previously unhandled, and these
  one-byte forms are used constantly in hand-written trampolines — an unhandled
  opcode halts the AP, so this was a dead-CPU path. Flags: everything except
  `CF`, which they preserve.
* **`0x8B` memory form fixed**: the 16-bit load assigned `(UINT32)W16` to the
  register, zeroing bits 31:16. Fifth and last instance of the "16-bit write
  replaces the whole register" bug class.
* **Reference-model corrections** (these were harness defects, not driver
  defects, and are called out so the numbers are trustworthy): the group-2
  opcode extensions were numbered wrong (`/0` is `ROL`, not `SHL`), immediates
  after a `mod=00/rm=110` disp16 were read two bytes early, and the reference's
  own `INC`/`DEC` ignored operand size and `AF`.

**Effect:** distinct opcodes executed went **118 → 134**; semantic cases compared
went **378 → 506**; mismatches stayed at **4**, all of them the single form the
interpreter deliberately refuses:

* **`0xC1` memory form** (`rol/ror [mem], imm8`) returns `EFI_DEVICE_ERROR` by
  design ("the trampoline only uses the register form"), which in production
  **halts the AP**. Implementing the read-modify-write is the next small job.

**Remaining dispatch gaps** (still unhandled → AP halt if encountered):
`0x68/0x6A` (`push imm`), `0x80` (`or r/m8, imm8` — only the word form `0x83`
exists), `0x8F` (`pop r/m`), `0xE0-0xE3` (`loop`/`jcxz`), and the `0xC1` memory
form above.

---

## C14 — SIPI interpreter: four more opcodes, and the `0xC1` memory form (`Sipi.c`)

* **`0x80`/`0x82` (`or/and/... r/m8, imm8`) added.** Only the word form `0x83`
  existed, so a byte-operand group-1 instruction halted the AP.
* **`0x68`/`0x6A` (`push imm16/32`, `push imm8` sign-extended) added** — common
  when a trampoline builds a far-call frame.
* **`0x8F /0` (`pop r/m16/32`) added**, with the 16-bit register write
  preserving bits 31:16.
* **`0xC1` memory form implemented** (read-modify-write). It used to return
  `EFI_DEVICE_ERROR` by design, which halts the AP.

The reference model was extended to match (`push imm`, `pop r/m`, group-1
operand sizing), so all four are validated, not just implemented.

**Effect:** opcodes executed **134 → 139**; semantic cases **506 → 530**;
mismatches **4 → 2**.

### The last 2 mismatches — one defect, precisely located

`rol word [mem], imm8` (both 16- and 32-bit forms), where the harness's
alternate initial flags have `CF` set:

```
hw : flags=0001   (CF — stale, carried over from the previous flags value)
ref: flags=0000   (CF = 0: rotating zero sets no carry)
```

**The shift/rotate handlers never update FLAGS at all.** They compute the value
correctly and write it back, but `CF`, `OF`, `ZF`, `SF` and `PF` are left as they
were. It only becomes visible when a shift follows an instruction that set `CF`
— which is exactly the case the harness's second flag value creates.

The fix is mechanical and the reference already models the rules (CF always, OF
only for a count of 1, ZF/SF/PF for the shifts but not the rotates): add a
`SipiSetShiftFlags()` helper and call it on the four paths (`0xC1` register and
memory, `0xD1` register and memory). It is left as the next increment rather
than rushed, because `0xD1`'s memory form is still unimplemented and the two
should be done together.

---

## C15 — SIPI interpreter: shift/rotate flags, and `loop`/`jcxz` (`Sipi.c`)

* **The shift and rotate handlers never touched FLAGS.** They computed the
  value correctly and stored it, but `CF`, `OF`, `ZF`, `SF` and `PF` were left
  exactly as the previous instruction had them — so a `jc`/`jnc` after a shift
  branched on stale state. Replaced four inline switch blocks with one
  `SipiShiftValue()` helper that applies the SDM rules: CF is the last bit
  shifted out, OF is defined only for a count of 1, ZF/SF/PF are defined for the
  shifts but *not* the rotates, AF is undefined everywhere, and a count of zero
  changes nothing. It also fixes a latent undefined-behaviour bug: the old code
  shifted a 16-bit value by up to 31.
* **`0xE0-0xE3` (`loop`/`loope`/`loopne`/`jcxz`) added** — used in hand-written
  delay loops; previously an AP halt.

**Effect:** opcodes **139 → 143**; semantic cases **530 → 562**;
mismatches **2 → 0**.

**Verify:** `tests/sipi_build/sipi_harness.exe` → 2008 cases, 143 distinct
opcodes, **0 encoding mismatches, 0 memory violations, 0 nondeterminism,
0 semantic mismatches**.

---

## C16 — SIPI interpreter: 8-bit ALU forms, `0x84`, `0xD1` memory, `0x98/0x99/0x9E/0x9F` (`Sipi.c`)

* **The 16 8-bit ALU register/memory forms added** (`0x00/0x02`, `0x08/0x0A`, …
  `0x38/0x3A`). Only the word/dword forms (`+1`/`+3`) existed, so `add al, bl`
  or `cmp byte [..], al` halted the AP. The new block also reproduced a latent
  bug from the word forms and fixed it in the new code: **the write-back chose
  memory-vs-register from `Mod` alone**, so the reverse-direction form with a
  memory source (`adc al,[mem]`) stored the result in *memory* and left the
  register untouched — a silent data-corrupting path. The destination now
  follows the opcode's D bit, not just `Mod`.
* **`0x84` (`TEST r/m8, r8`)** added — only the word form `0x85` existed.
* **`0xD1` memory form** implemented (read-modify-write, shift count 1); it
  previously returned `EFI_DEVICE_ERROR`, i.e. an AP halt.
* **`0x98` `CBW`/`CWDE`, `0x99` `CWD`/`CDQ`, `0x9E` `SAHF`, `0x9F` `LAHF`**
  added — sign-extension and the flag-transfer pair, all previously a halt.

**Effect:** opcodes **143 → 164**; semantic cases **562 → 664**; mismatches
**0 → 0** (kept at zero through every addition, which is the point of having the
model).

**Verify:** `sipi_harness.exe` → 2008 cases, 164 distinct opcodes, 0 encoding
mismatches, 0 memory violations, 0 nondeterminism, 0 semantic mismatches.

---

## C17 — SIPI interpreter: dispatch to full one-byte coverage (`Sipi.c`)

Everything still unhandled in the one-byte opcode space was looked at and either
implemented or deliberately classified:

**Implemented**

| Group | Opcodes |
|---|---|
| Exchange | `0x86/0x87`, `0x91-0x97` |
| Far control transfer | `0x9A` (`call far`), `0xC2` (`ret imm16`), `0xCA` (`retf imm16`), `0xC8` (`enter`), `0xC9` (`leave`) |
| Stack frame | `0x60/0x61` (`pusha`/`popa`) |
| Segment registers | `0x06/0x07`, `0x0E`, `0x16/0x17`, `0x1E/0x1F` |
| Shifts | `0xC0`, `0xD0`, `0xD2`, `0xD3` (byte and `CL` forms) |
| Group 1 | `0x81` (imm16/32) |
| ADC word forms | `0x11/0x13` — these were genuinely missing; only SBB had its pair |
| Multiply | `0x69/0x6B` (`imul r, r/m, imm`) |
| Strings + `REP` | `0xA4-A7`, `0xAA-AF`, with `F2`/`F3` prefix support |
| BCD adjust | `0x27`/`0x2F`/`0x37`/`0x3F` (`daa`/`das`/`aaa`/`aas`) |
| Misc | `0xD6` (`salc`), `0xD7` (`xlat`), `0x9B` (`wait`), `0xE4-0xE7`/`0xEC-0xEF` (port I/O), `0xCC`/`0xCE`, `0xF1`, `0xF5` |

**Deliberately emulated as NOP / inert** (documented in the source): `0x62`
`bound`, `0x63` `arpl`, `0xC4/0xC5` `les`/`lds` (obsolete addressing forms), and
port I/O, which reads all-ones and discards writes because the interpreter has
no port model.

**Still unhandled, by decision:** `0xD8-0xDF` (x87) — the interpreter has no FPU
state, and a real-mode AP trampoline has no reason to touch it; and `0xF0`
(`LOCK`), which halts rather than silently dropping atomicity. Both halt the AP
if encountered, which is the correct outcome for something not modelled.

**Effect:** opcodes **164 → 235** of the 240 non-prefix one-byte opcodes;
semantic cases **664 → 692**; structural checks and semantic mismatches both
stay at **0**.

**Harness corrections found while doing this** (the model, not the driver):
`0x62/0x63` were not classified as ModR/M instructions, which produced 16 false
length failures; and the terminator sentinel had to move from `0xCC` to `0xF0`
once `int3` became a handled NOP.

**Verify:** 2008 cases, 235 distinct opcodes, 1532 encoding checks all correct,
0 memory violations, 0 nondeterminism, 0 semantic mismatches.

---

## What this patch deliberately does not do

These are in the plan, not here, because each needs a decision or a larger
change:

* **The instruction bodies** (`Emulator.c` handlers, `Xsave.c`,
  `EmulatorCrypto.c`). The decoder underneath them is now exhaustively correct
  (C9), and the CPUID contract is now honest (C10), so what remains is the
  semantic half: the six-instruction rewrite and the PCMPxSTRx semantics are the
  bulk of P1 and are specified in `PRODUCTION_PLAN.md` §3, with the differential
  harness in `tests/diff_pcmpstr.c` as the acceptance gate. Today that harness
  reports 0 of 1 024 (opcode, imm8) combinations correct.
* **SMP.** The design is in [`SMP_X2APIC_DESIGN.md`](SMP_X2APIC_DESIGN.md): trap
  the APIC at the *sender* by advertising x2APIC and intercepting ICR writes
  (MSR `0x830`), instead of trying to catch SIPI at the (unsupported) receiver.
  Until that is implemented, run single-CPU.
* **S3.** Currently fails open (an unrecognised `SLP_TYP` forwards the sleep
  write). Keep `PcdSse42HvS3Enable` FALSE.
* **Performance.** The identity map is uncached for all RAM, the exit path saves
  and restores the FPU on every exit, and `DEBUG` is live in the exit path.
* **Fail-closed launch.** `DxeMain.c` still continues with "some APs may not be
  virtualised"; with per-CPU CPUID filtering that produces a machine where the
  OS believes SSE4.2 exists on CPUs that cannot execute it.

## Residual risk in the changes above

* `HandleStringIo()` is new code and has not been executed (no EDK2 build
  environment was available here). It uses only APIs already used in the same
  file (`IoRead*`/`IoWrite*`, `EmulatorRead/WriteGuestMemory`,
  `X86Get/SetGpr64`, `VmxRead/Write`), but treat it as compile-and-test-first.
* `InjectEmulatorFault()` duplicates three lines of `HandleException()`; if the
  two ever diverge, fold them into one helper.
* The MSR lists' three pages are still allocated and now unused — a cleanup, not
  a risk.
