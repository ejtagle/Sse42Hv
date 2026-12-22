# Sse42Hv — production readiness plan

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Target: ASUS P5G41T-M LX (G41 + ICH7) · Wolfdale/Penryn Core 2 Duo (E8400/8500/8600)
· CloverEFI (boot7) · Windows 11 25H2 x64.

This document is the working plan that follows from the audit. It assumes the
findings there are accepted; it does not re-argue them.

---

## 0. Where the code stands

| Layer | State | Consequence |
|---|---|---|
| Can it enter VMX at all? | No — arena undersized, MSR load list contains non-existent MSRs | Driver logs "OS will boot on bare metal"; a bare Wolfdale cannot boot 25H2 |
| Would guest code survive an exit? | No — guest RBP destroyed, all segment/syscall MSRs frozen, I/O decode wrong | Corruption within microseconds; no PCI enumeration |
| Would a booted guest stay up? | No — ~20 % of the advertised SSE4.2 implemented, PCMPxSTRx semantically wrong | `#UD` → bugcheck, or silent wrong data |
| Multi-core | Impossible as designed on this CPU | SIPI never reaches the hypervisor (SDM 25.2 + IA32_VMX_MISC[8]=0) |

Everything below is ordered so that each step is independently testable on the
real board. Do not skip ahead: a later step cannot be validated while an
earlier one is broken.

---

## 1. Two decisions to make before writing more code

### 1.1 What CPUID will claim (Step 0) - original proposal, superseded

**Superseded (2026-12-06):** the shipped driver advertises POPCNT, SSE4.2, SSE4.1
(emulated only on 65 nm parts) and XSAVE/OSXSAVE.  The code is the statement of
truth: XSAVE is required by the Windows 11 25H2 loader (`Cpuid.c:30`,
`Xsave.c:10`).  The original proposal is kept below for the record.

Original proposal: claim **`POPCNT` + `SSE4.2` only**. Rationale:

* Wolfdale already implements SSE4.1 natively — claiming it buys nothing and
  costs an emulation path that is unreachable on the target part but reachable
  on older models the driver accepts.
* 25H2's documented hard requirements are POPCNT and SSE4.2; XSAVE/OSXSAVE
  turned out to be required as well (the 25H2 loader stops before the kernel
  without it — `Cpuid.c:30`, `Xsave.c:10`).  AES-NI, PCLMULQDQ and MOVBE are
  **not** requirements (Windows 11 ran on Core 2, which has none of them, until
  24H2).
* Six instructions can be made bit-exact. Twenty cannot be made complete by
  adding cases.

This turns the emulator from "a partial interpreter for ~120 instruction forms"
into "an exact interpreter for 6 instructions with 4 operand forms each" — a
finite, provable job.

### 1.2 How many CPUs (Step 1)

On a part with `IA32_VMX_MISC[8] = 0` the hypervisor **cannot** catch a SIPI:

> "A start-up IPI (SIPI) that arrives while a logical processor is in the
> wait-for-SIPI activity state causes a VM exit directly. INIT signals that
> arrive while the processor is not in the wait-for-SIPI activity state cause
> VM exits directly." — SDM Vol. 3C §25.2

and

> "SIPIs that arrive while a logical processor is in the active state and in
> VMX non-root operation are discarded and do not cause VM exits."

`HandleInit` cannot use wait-for-SIPI (unsupported), so it parks the AP in HLT;
the OS's SIPI is then discarded by hardware. **On this CPU the entire
`Sipi.c` real-mode interpreter is unreachable, and a second core can never be
brought up under this design.** Also note you cannot trap the ICR write to
avoid this: "virtualize APIC accesses" is a secondary control Penryn lacks.

Three answers, in increasing order of ambition:

* **(A) Single CPU.** Patch the MADT (and MP tables) so the guest sees one
  processor; never virtualize an AP. Windows runs on 1 vCPU; the "2 core"
  minimum is a setup-time check. Deletes the SIPI subsystem, the S3 park
  machinery and the AP teardown sweep from the reliability surface.
* **(B) x2APIC MSR interception — the real SMP answer.** Trap the APIC at the
  *sender*: advertise x2APIC, trap the x2APIC MSR range, and intercept ICR
  writes (MSR `0x830`) so INIT/SIPI are seen before they reach hardware. APs stay
  in VMX root until the guest starts them, then launch themselves after the
  software real-mode interpreter runs. Full design, costs and a staged plan:
  [`SMP_X2APIC_DESIGN.md`](SMP_X2APIC_DESIGN.md).
* **(C) Late virtualization by patching the OS AP trampoline.** Works, but gives
  up "no OS modification" and needs a per-build hook. Not recommended.

(A) and (B) compose: run single-CPU while building (B), and keep (A) as a
supported fallback. (C) should not be attempted.

---

## 2. Work plan

Acceptance criteria are written so they can be checked on the target board with
a serial log, without a debugger.

### P0 — make VMX arm (all CPUs)

| # | Item | State |
|---|---|---|
| P0-1 | Fix the per-CPU arena budget (13 → 16 actual + slack) | **done** (`VmxHost.c`) |
| P0-2 | Disarm the VMCS MSR load/store lists; stop seeding them from host MSRs | **done** (`Vmx.c`) |
| P0-3 | Stop dereferencing guest RIP as a host pointer in the CPUID handler | **done** (audit patch #2) |
| P0-4 | Preserve guest RBP across VM exits | **done** (`VmxExitAsm.S`) |
| P0-5 | Fail closed: if any CPU cannot be virtualized, do not continue with a mixed machine. Today `DxeMain.c` logs and proceeds, but CPUID is filtered per-CPU, so the OS will execute SSE4.2 on the unvirtualized CPU and bugcheck. Refuse to load instead (and say why). | open |
| P0-6 | Verify `IA32_FEATURE_CONTROL` is locked with "VMXON outside SMX" enabled (BIOS "Intel Virtualization Technology" = Enabled, G41 has no TXT); log it and refuse loudly if not. | open |

**Exit criterion:** serial log shows, for every CPU, `VMX: armed, launch OK`,
and a guest-side `CPUID(1)` filter test returns POPCNT|SSE4.2 once P1 is done.
With P0-2 not fixed, expect VM-entry failure reason 34 on the first launch.

### P1 — survive boot (single CPU)

| # | Item | State |
|---|---|---|
| P1-1 | Decode I/O exit qualification as a size *code*, and implement INS/OUTS | **done** (`VmxExit.c`) |
| P1-2 | Advertise POPCNT + SSE4.2, plus SSE4.1 where emulated and XSAVE/OSXSAVE — the final policy, see §1.1 and `Cpuid.c:30`; keep the AES/PCLMUL/MOVBE emulators as a safety net for software that executes them without checking. Reconcile `DxeMain.c`'s CPUID self-test (it asserted AESNI/PCLMUL/XSAVE **clear** while `Cpuid.c` set them) | **done** |
| P1-3 | Implement the six instructions exactly (§3), validated by the harness (§4) | open |
| P1-4 | Fix the decoder: REX.B must not suppress SIB; RIP-relative operands; SIB no-base double displacement | **done** — `tests/decoder_matrix.exe`: 168 840/334 740 mismatches (50.4 %) before, **0 after** |
| P1-5 | CPUID: return 0 for every leaf the host does not implement (leaf 7 is done; make it a general whitelist rather than a max-leaf test) | **partial** (`Cpuid.c`) |
| P1-6 | Make `MsrWriteGuestShadow` reject writes to read-only/nonexistent MSRs with `#GP(0)` instead of silently accepting | open |
| P1-7 | Intercept `IA32_MISC_ENABLE` (bit 22 clamps the host's own CPUID max leaf, bit 18 kills MONITOR/MWAIT) and `IA32_APIC_BASE` (guest can disable the shared LAPIC) | open |

**Exit criterion:** Windows boots to desktop on one CPU; the harness reports
0 mismatches for all six instructions over all imm8 values; a 30-minute soak
with a crypto + network workload shows no `#UD`-injection log lines.

### P2 — SMP (per §1.2)

**Exit criterion:** `KeQueryActiveProcessorCount` matches the MADT and the
chosen model; a TLB-shootdown-heavy workload (multi-threaded memset/IO) runs
without `CLOCK_WATCHDOG_TIMEOUT`.

### P3 — performance

Current per-exit costs, in rough order of impact:

1. The whole host address space is mapped **uncached** (`PWT|PCD` on every 2 MiB
   page, `VmxHost.c`), so the exit path, VMCS and page walks run UC. Build the
   identity map from the EFI memory map: WB for RAM, UC for MMIO apertures.
2. A full 4-level software page walk per operand page, no caching. Cache the
   last few translations per vCPU, keyed by CR3+VA page.
3. ~6 `RDMSR` per emulated instruction (`gGuestCurrent` expands to
   `VmxGetCurrentGuestState()`). Cache the slot pointer per CPU.
4. `FXSAVE`/`FXRSTOR` on *every* exit (`XsaveHostFpuSave/Restore`). Remove them
   once XSAVE is no longer advertised; they exist only for the emulated XRSTOR.
5. `DEBUG` prints in the exit path: pin a serial-only DebugLib and compile out
   per-access prints in RELEASE.
6. Unconditional I/O exiting: use the I/O bitmaps for the handful of ports that
   matter (PM1a_CNT, the 0x80 delay port) instead of trapping every IN/OUT.

**Exit criterion:** < 5 µs per external interrupt exit; boot-to-desktop overhead
< 2 s versus the same machine without the driver.

### P4 — reliability and observability

* No `cli; hlt` on anything a guest can trigger. Every unhandled exit must
  become a guest fault (`#UD`/`#GP`) so the failure is a bugcheck the user can
  read, not a silent freeze. Keep halting only for genuine host-state corruption.
* Ring buffer in reserved memory recording the last 64 exits (reason, RIP, CR3),
  dumpable from the next boot.
* Remove `gBS` use from the runtime path (the DRBG seeding still allocates pool
  and is reachable from the ExitBootServices self-test).
* Keep S3 **disabled** until the SIPI decision in §1.2 is settled; the current
  S3 entry path issues INIT-SIPI to APs from the VMM and cannot park them on
  this CPU. Hibernation (S4) and shutdown must be tested separately.

### P5 — platform (not hypervisor code, but part of "production")

* TPM 2.0: the board has a 20-pin TPM 1.2-era header; ASUS's TPM 2.0 modules
  are 14-pin. Either a compatible module is found or the TPM check is bypassed
  in the install media — decide and document.
* Secure Boot: Clover's support is weak; treat "capable but disabled" as the
  supported configuration and document the install procedure.
* UEFI install on GPT through Clover; ICH7 SATA in IDE mode (no AHCI/TRIM).
* Recovery: a documented way to boot the machine with the driver removed
  (rename in `EFI/CLOVER/drivers`), because a bad build means "no boot" on this
  platform — there is no bare-metal fallback that can boot 25H2.

---

## 3. Instruction specification (the six instructions)

Everything below is the contract the emulator must meet. "Must" statements are
guest-visible.

### 3.1 `POPCNT`

| Form | Encoding | Operand size | Destination write |
|---|---|---|---|
| `POPCNT r32, r/m32` | `F3 0F B8 /r` | 4 bytes | `EAX` → zero-extends to 64 bits |
| `POPCNT r16, r/m16` | `F3 66 0F B8 /r` | 2 bytes | 16-bit write, preserves bits 63:16 |
| `POPCNT r64, r/m64` | `F3 REX.W 0F B8 /r` | 8 bytes | full 64-bit write |

* `dest = ModRM.reg`, `src = ModRM.rm` (register or memory).
* Result = number of set bits in the source, zero-extended to the destination width.
* Flags: `ZF = (result == 0)`; `CF = OF = SF = AF = PF = 0`.
* Memory operand: exactly 2/4/8 bytes must be read; a page-crossing operand that
  faults must produce a restartable `#PF` (no partial register write, RIP not advanced).
* `REX.W` takes precedence over `66`.

### 3.2 `CRC32`

| Form | Encoding | Source width |
|---|---|---|
| `CRC32 r32, r/m8` | `F2 0F 38 F0 /r` | 1 byte |
| `CRC32 r32, r/m16` | `F2 66 0F 38 F1 /r` | 2 bytes |
| `CRC32 r32, r/m32` | `F2 0F 38 F1 /r` | 4 bytes |
| `CRC32 r64, r/m64` | `F2 REX.W 0F 38 F1 /r` | 8 bytes |

* The destination register is both the initial CRC and the result; only its low
  32 bits participate, and the architectural destination is 32 bits in all forms
  (writing `EAX` zero-extends).
* Algorithm: CRC-32C (Castagnoli), reflected, polynomial `0x82F63B78`, no final
  inversion, no output reflection. Equivalently: for each source byte, `crc ^= b`,
  then 8 times `crc = (crc >> 1) ^ (0x82F63B78 & -(crc & 1))`.
* Flags: unaffected.
* The 64-bit form must read 8 bytes — a 4-byte read both computes a wrong CRC and
  suppresses a real `#PF` at a page boundary.

### 3.3 `PCMPESTRI` / `PCMPESTRM` / `PCMPISTRI` / `PCMPISTRM`

| Instruction | Encoding | Length source | Result |
|---|---|---|---|
| `PCMPESTRM` | `66 0F 3A 60 /r ib` | `\|EAX\|`, `\|EDX\|` | `XMM0` |
| `PCMPESTRI` | `66 0F 3A 61 /r ib` | `\|EAX\|`, `\|EDX\|` | `ECX` |
| `PCMPISTRM` | `66 0F 3A 62 /r ib` | implicit (null-terminated) | `XMM0` |
| `PCMPISTRI` | `66 0F 3A 63 /r ib` | implicit (null-terminated) | `ECX` |

* Operands: operand 1 = `ModRM.reg` (`xmm1`), operand 2 = `ModRM.rm`
  (`xmm2/m128`). The returned index refers to **operand 2**.
* `imm8` layout — **note: the driver reads this wrong**:

  | bits | meaning |
  |---|---|
  | 1:0 | element size/sign: 0 = ubyte, 1 = uword, 2 = sbyte, 3 = sword |
  | 3:2 | aggregation: 0 = equal-any, 1 = ranges, 2 = equal-each, 3 = equal-ordered |
  | 5:4 | polarity: 0 = positive, 1 = negative, 2 = masked positive, 3 = masked negative |
  | 6 | `*I`: 0 = least-significant index, 1 = most-significant; `*M`: 0 = bit mask, 1 = unit mask |
  | 7 | reserved, must be 0 |

  The **opcode** selects index vs mask output; `imm8[6]` selects the variant within
  that. Writing `imm8[6]` to choose the destination register (as the driver does)
  is wrong in both directions.
* Implicit lengths (`*I`): element count before the first null element
  (`0x00` byte / `0x0000` word), each operand independently.
* Explicit lengths (`*E`): `|EAX|` and `|EDX|`, saturated to 16 (byte) / 8 (word).
  `EAX`/`EDX` are the length inputs — not `XMM0`.
* Output: `*I` → `ECX` = index of the selected set bit, or 16/8 if none.
  `*M` → `XMM0` = the mask, zero-extended over the 16-byte register.
* Flags — measured on silicon (see `tests/`, probe in §4.3):

  | flag | rule |
  |---|---|
  | `CF` | `IntRes2 != 0` |
  | `OF` | `IntRes2[0]` |
  | `ZF` | a null element exists in operand 2 (`*I`), or `\|len2\| < N` (`*E`) |
  | `SF` | a null element exists in operand 1 (`*I`), or `\|len1\| < N` (`*E`) |
  | `AF`, `PF` | 0 |

  (The driver currently sets `CF = (IntRes1 == 0)` and `ZF = (IntRes1 != 0)` — both
  inverted relative to silicon — and never sets `SF`/`OF`.)
* Polarity: positive = `IntRes1`; negative = `~IntRes1` **without** the
  valid-element mask (measured); masked positive/negative AND with the mask.
* Restartability: operand 2 may be memory; a fault must leave `ECX`, `XMM0` and
  RIP unchanged and inject `#PF` with the correct CR2/error code.
* **Open questions to settle with the harness before shipping** (the reference
  implementation in `tests/diff_pcmpstr.c` still disagrees with silicon on these):
  equal-each length gating in the `*I` forms, the partial-match tail rule for
  equal-ordered, the orientation of `ranges` pairs (operand 1 vs operand 2), null
  detection in word forms, and the exact unit-mask layout.

### 3.4 Instructions that should not be advertised at all

`XSAVE`/`XRSTOR`/`XGETBV`/`XSETBV`, `AESENC`/`AESDEC`/`AESIMC`/`AESKEYGENASSIST`,
`PCLMULQDQ`, `MOVBE`, `RDRAND`/`RDSEED`. If any are reinstated later they need
their own exact spec: the current AESIMC/AESKEYGENASSIST read the destination
instead of the source, the emulated `XRSTOR` cannot change MXCSR/x87 (the FPU
restore at the end of the dispatch overwrites it), and the KATs encode the
buggy answers.

---

## 4. Verification

### 4.1 The differential harness

`tests/diff_pcmpstr.c` runs the same inputs through the real instruction (inline
assembly, on a host that has SSE4.2) and through a faithful port of the driver's
`EmuPcmpxstr()`/`PcmpxstrCompute()`, and reports every divergence in `ECX`,
`XMM0` and `CF/ZF/SF/OF`.

```
clang -O2 -o diff_pcmpstr.exe diff_pcmpstr.c
diff_pcmpstr.exe
```

Coverage: 4 opcodes × 256 `imm8` values × 32 input cases (random, ASCII,
null-terminated, equal, all-zero, patterned) = 32 768 comparisons per run.

### 4.2 Measured against silicon (v0.25.10 + audit patch)

```
op            cases   proj-bad    ref-bad proj-imm-ok
pcmpistri      8192       8192       1741       0/256
pcmpistrm      8192       8192       2390       0/256
pcmpestri      8192       8190       1471       0/256
pcmpestrm      8192       8192       2092       0/256
```

**Not one of the 1 024 (opcode, imm8) combinations is byte-for-byte correct.**
The reference implementation agrees fully on 96–112 of 256 values; its residual
disagreements are listed in §3.3 and are exactly the corners the implementer
must pin down. Use `REFDEBUG` (or the dump block in `main`) to print the first
mismatches for a given `imm8`.

### 4.3 Deriving semantics from silicon

When the SDM wording is ambiguous, measure it. The pattern used for the flag
rules above: load operands into fixed globals, execute the real instruction with
a literal `imm8` through a 256-case switch, and dump `ECX`/`XMM0`/`RFLAGS`. Do
not "fix" the reference to match the driver — fix it to match the hardware, and
write the case that showed the difference into the corpus.

### 4.5 SIPI interpreter harness

`tests/sipi_build/` compiles the driver's **real** `Sipi.c` on the host: a 30-line
Python preprocessor replaces the EDK2 include block and redirects the 25
guest-address-to-host-pointer casts into a flat 16 MiB memory model; everything
else is the shipped interpreter. A table of instruction properties drives both
encoding construction and the expected result, so the harness knows the correct
length and next EIP by construction.

```
cd tests/sipi_build
python mk_sipi.py
clang -O1 -o sipi_harness.exe sipi_harness.c sipi_shim.c
sipi_harness.exe
```

It sweeps every one-byte opcode × 4 ModR/M forms × with/without `0x66`, and
checks: execution (dispatch coverage table), next-EIP correctness (including all
16 Jcc conditions), memory safety, and determinism. Current result with C11
applied: **2008 cases, 118 distinct opcodes executed, 0 mismatches, 0
violations, 0 nondeterminism**; before C11, 28 mismatches.


* **Decoder**: instruction-length agreement with a disassembler over a few
  thousand pseudo-random byte strings; targeted cases for `REX.B`+SIB,
  `[r13]`, `[rbp]`, RIP-relative, `66`+`REX.W`, high-byte registers (`AH`).
* **Faults**: operands crossing a page boundary into an unmapped page must fault
  with the right CR2/error code and no partial side effects.
* **Guest-visible regression**: a boot-time self-test that compares `CPUID`
  output against a single source of truth (today the self-test and `Cpuid.c`
  disagree).
* **Soak**: 30 min Driver Verifier + crypto + network + sleep/resume cycles.

---

## 5. Definition of done

A release is "production ready" for this machine when all of the following hold:

1. Every CPU arms VMX or the driver refuses to load (no partial machine).
2. Exactly the advertised feature set is implemented, proven by the harness at
   0 mismatches, with the harness checked into the tree.
3. Windows 11 25H2 installs, boots, reboots, and shuts down 20 times in a row
   with no `#UD` injection and no machine halt.
4. 72-hour soak with Driver Verifier; S4 and shutdown clean; S3 either works on
   all CPUs or is documented as unsupported and hidden from the guest.
5. Boot-to-desktop overhead < 2 s; < 5 µs per interrupt exit.
6. A documented recovery path exists for a bad build, and a serial log can
   explain any hang.
