# V46: S3 hardware-hazard hardening and audit follow-ups

> **Historical record.** This document records the state of the project as of revision V46 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-12-03.  Worktree `work\Sse42HvDxe-v46` (branch `v46-audit`, base
`48abf61`).  Private package `edkenv\edk2\Sse42HvV46`, private build script
`tools\build_v46.ps1`.  Containers `bochstest\par\lb_v46_*.bin`; rig pool
`bochstest\par\launch_par.ps1` (spec `v46_rigs.json`).

Every finding in this batch was checked against the code and, where one was
cited, against the authority before anything was changed.  Two of the cited
claims did not survive that check and are named in §5 rather than "fixed".

---

## 1. Priority 1 — the three S3 hazards

### A. The S3 park stub wrote the port-0x92 fast-reset bit back (CONFIRMED, fixed)

**Code (before):** `S3Resume.c`, the `S3ParkStubTemplate` `__asm__` block:

```
inb  $0x92, %al
orb  $0x02, %al
outb %al, $0x92
```

with the comment "Port 0x92 bit 0 reads back 0 (it is the reset strobe), so the
read-modify-write cannot reset the machine."

**Authorities (all three say the same thing):**

* Linux `arch/x86/boot/a20.c` `enable_a20_fast()`:
  `port_a |= 0x02; port_a &= ~0x01; /* Do not reset machine */`
  (<https://raw.githubusercontent.com/torvalds/linux/v6.10/arch/x86/boot/a20.c>).
* OSDev "A20 Line", Fast A20 Gate example:
  `in al,0x92 / test al,2 / jnz after / or al,2 / and al,0xFE / out 0x92,al`,
  i.e. test bit 1 first **and** mask bit 0 before the write (the live wiki is
  Cloudflare-gated; the quoted sequence is from the wiki's own revision-diff
  pages, e.g. `wiki.osdev.org/index.php?title=A20_Line&diff=30499&oldid=15604`).
* H. Peter Anvin's obsolete `a20-test12-pre5.diff`
  (<https://cdn.kernel.org/pub/linux/kernel/people/hpa/obsolete/a20-test12-pre5.diff>):
  `orb $0x02,%al` followed by `andb $0xfe,%al # Don't reset CPU!`.
* Andries Brouwer, "A20 - a pain from the past": "Since bit 0 sometimes is
  write-only, and writing a one there causes a reset, it must be a good idea
  to add the line `andb $0xfe, %al`".

**Consequence:** on a chipset whose port-0x92 bit 0 is write-only and reads
back 1 (or 0xFF), the stub re-asserts FAST RESET.  The machine resets inside
the 16-bit stub, before any log line: on an affected G31/G41+ICH7 board,
entering S3 reboots instead of parking.

**Fix:** test bit 1 and skip the write when A20 is already on; otherwise
`andb $0xFC` (clear bit 0 **and** bit 1) then `orb $0x02`:

```
inb   $0x92, %al
testb $0x02, %al
jnz   3f
andb  $0xFC, %al
orb   $0x02, %al
outb  %al, $0x92
3:
```

The misleading comment was replaced with the authority chain above.

**Proof (bytes, not runtime):** `tools/v46_stub_proof.py` reads the built EFI
image, finds `S3ParkStubTemplate`/`End` through the linker map, maps the RVA
through the PE section table, and disassembles the 16-bit stage.  Result on
`Sse42HvDxe_v46_s3test.efi` (`symbols\kd\v46a_stub\stub_proof.txt`):

```
00002E11  E492              in al,byte 0x92
00002E13  A802              test al,0x2
00002E15  7506              jnz 0x2e1d
00002E17  24FC              and al,0xfc
00002E19  0C02              or al,0x2
00002E1B  E692              out byte 0x92,al
```

`RESULT: PASS`; the raw bytes are
`FA 8C C8 8E D8 E4 92 A8 02 75 06 24 FC 0C 02 E6 92`.  The same rule is
pinned at runtime by `KAT S3_PARK_A20_STUB`, which scans the template bytes for
the exact sequence, the `jnz`, and "no `0C 02` before the `24 FC`".

### B. The legacy wake chain armed S3 with more CPUs than it parked (CONFIRMED, fixed)

**Code (before), two independent holes:**

1. `S3ResumePrepare` legacy branch: if `S3AllocateParkSlots` failed it logged
   "wake chain armed WITHOUT park slots", set `ApCount = 0`, forced
   `EFI_SUCCESS`, published `S3NumCpus = NumCpus` and returned `Enabled`.
2. `S3ResumeArm` legacy branch: if `S3BuildParkVmcs` failed it logged the same
   message, set `ApCount = 0`, and **fell through** to the arming loop that
   set `S3Armed = TRUE` and `S3NumCpus = mS3Plan.NumCpus`.

`S3PerformArmedSleep` then loops `i = 1 .. S3NumCpus`, skips every CPU with
`ParkSlotAddr == 0`, logs `S3 entry: %lu/%lu AP(s) parked`, and still tears
down VMX and writes SLP_EN.  The machine suspends with N CPUs claimed and
fewer parked; an un-parked AP is still running guest code when the chipset
cuts power, and the OS resumes believing every CPU returned.

**Fix:** both legacy failure points now refuse the arm (`Enabled = FALSE` /
`return`), exactly like the PI path.  Two belt-and-braces guards refuse to arm
unless `ApCount + 1 == NumCpus`.  `S3Armed` is never set on a failure path, so
`\_S3` is removed at ReadyToBoot and S3-typed SLP_EN writes are dropped.

**Test:** the failing arms are not reachable on the rigs by construction
(the park page below 1 MiB is available); the pin is code shape plus the
`S3NumCpus`/`S3Armed` contract.  The 1-CPU S3 rig still arms and wakes
(`S3INIT: WAKE-OK`), which is the regression that would catch an over-eager
refusal.

### C. `S3TypValid = FALSE` fell through to the chipset on an unarmed platform (CONFIRMED in part, fixed)

**Code:** `Sse42HvAcpiClassifySleepWrite` returned `SSE42HV_SLEEP_NONE` for
any SLP_EN write whose SLP_TYP matched neither learned value when `S3Armed`
was FALSE.  `ParseSxPackageTyp` can only parse
`Name(\_S3, Package({<literal>}))`; a legal, real-firmware
`Method(\_S3) { Return (...) }` leaves `S3TypValid = FALSE`.  A table the
rename cannot reach (bad checksum at ReadyToBoot, a table added later) does the
same.

**Fix:** `VMX_CPU_CONTEXT.S3Found` records "any `\_S3` definition was seen"
(published from `mS3FoundTotal` into both image instances).  The classifier is
now `S3Armed || S3Found -> REFUSE` for an unmatched SLP_EN, and pass-through
remains only when no `\_S3` exists at all.  `ScanSleepAml` counts
`Method(_S3)` definitions and `Sse42HvAcpiScanAndPatch` logs them
(`Method(_S3) definition(s) ... SLP_TYP is computed at runtime`).  The
classifier KAT gains the exact row: unarmed + found + unparsed must REFUSE,
plain unarmed + not-found stays NONE.

**Refuted sub-claim:** "the rename rewrites only a `Name(\_S3, Package(...))`
definition".  It does not: `SleepAmlNameSegIsDefinition` matches `MethodOp`
(plus its 1..3-byte PkgLength), and the existing entry-time self-test already
renames all four forms (`Name`/`Method`, plain/root-prefixed) and asserts that
no `_S3_` NameSeg survives.  What the rename does not touch is a *reference*
to `\_S3` elsewhere in the table; that is deliberate (only definitions are
advertisement, and rewriting code references would corrupt control methods).
The real gap was the unlearnable SLP_TYP, which is what the classifier fix
closes.

---

## 2. Priority 2

### CR writes faulted at the wrong RIP (CONFIRMED in part, fixed)

`HandleCrAccess` wrote the guest's CR3 value into `VMCS_GUEST_CR3` verbatim and
then advanced RIP.  A value with reserved bits above MAXPHYADDR is a native
`#GP(0)` at the instruction, but here it became a reason-33 VM-entry failure,
and `VmxForceGuestFaultOnEntryFailure` injects the #GP at the current RIP -
after the handler had advanced it (verified by reading the two functions).

**Fix:** `VmxCr3ValueIsLegal` (exported for the KAT) rejects bits above
`CPUID.80000008H:EAX[7:0]` in IA-32e mode; the CR3 write path validates before
touching the VMCS and calls `VmxInjectGuestGp0()` with RIP unadvanced.  The
same path now truncates a 32-bit `mov cr3` operand to 32 bits: writing a dirty
RAX upper half into the 64-bit VMCS field was itself a reason-33 source.

**Refuted sub-claim: "alignment under the current mode".**  SDM Vol. 3A
Table 4-7 ("Use of CR3 with PAE Paging") says CR3 bits 4:0 are **Ignored**, not
reserved.  A misaligned PAE CR3 is not a #GP in silicon and must not be made
one by the VMM; the KAT pins that direction explicitly.  The real faults are the
reserved high bits (and the operand-width truncation).

### Debug-register semantics (CONFIRMED, fixed)

`#UD`-emulation success path: `if (RFLAGS.TF) { clear TF; write RFLAGS; inject
#DB }`.  #DB from TF is a trap: the processor pushes the EFLAGS image **with TF
set** and clears TF only for the handler (Bochs `cpu/exception.cc` pushes
`read_eflags()` then calls `clear_TF()`), so clearing TF in the VMCS made the
pushed image lose TF and silently ended single-stepping.  A synthetic injected
#DB does not update DR6 either, so `DR6.BS` was never set (hardware sets it
from its internal debug-trap state; Bochs `dr6.val |= debug_trap & 0x4000`).

**Fix:** leave TF in the VMCS (VM-entry event delivery clears it for the
handler after pushing the architectural image), and set `DR6.BS` with
`VmxDr6AfterSingleStep(AsmReadDr6())` before injecting the #DB.  The KAT pins
DR6.BS + preservation of B0-B3/BD/BT.  **Documented limit:** data/instruction
breakpoints on memory touched by *emulated* instructions still cannot fire -
the emulator never executes the memory access through the CPU's debug
registers - and this fix does not pretend otherwise.

### `VmxHostAtomicOrGuestPhysical64` CAS unbounded (CONFIRMED, fixed)

The callback had `for (;;)`.  A guest rewriting the same PTE from another vCPU
can make every CAS fail forever, in VMX root with IF=0; the page walker above
has an 8-attempt budget and returns `EFI_DEVICE_ERROR` onward.  The loop is now
bounded to 64 attempts and returns `EFI_DEVICE_ERROR` without reporting a value
it did not observe atomically.

### `ApicCurrentCpu` clamped to 0 (CONFIRMED, fixed)

It returned 0 for an unresolvable index, so an unknown AP adopted the BSP's
APIC_BASE/x2APIC state/LDR.  It now returns the sentinel
(`SSE42HV_MAX_VCPU`); every caller fails closed: `ApicGetBaseMsr` reports the
live MSR without touching a per-CPU slot, `ApicSetBaseMsr` drops the write,
`ApicX2ApicMode` is FALSE, `ApicSetX2ApicMode` is a no-op, the 0x802/0x80D
reads derive from the executing CPU's real CPUID ID (no BSP aliasing), and an
unresolvable sender drops self/all-but-self IPIs instead of delivering them to
the BSP/all CPUs.

---

## 3. Priority 3

* **`PcdSse42HvS3WakeChainPorts`** defaulted TRUE and wrote the wake vector to
  unassigned ports 0x4FA..0x4FD.  DEC/DSC now default **FALSE**; only
  `build_v46.ps1 -Profile s3test` flips it TRUE in its private DSC copy, which
  is the only rig that reads those ports.
* **`PcdSse42HvVm86GpHalt`**: DEC and DSC both ship FALSE; only the comment in
  `VmxExit.c` claimed TRUE was the "V41 shipping default".  The comment is
  corrected to say what ships (FALSE, skip + resume) and why, and a boot line
  `[KAT] PASS VM86GP_HALT_POLICY (PcdSse42HvVm86GpHalt=0: ...)` now answers the
  profile from the log.  No behaviour change.
* **Copy-sync drift check** (`SSE42HV_DEBUG_CHECKS`): `VmxHostCheckCopySync`
  compares a 20-field manifest of `VMX_CPU_CONTEXT` between the original image
  and the relocated copy at ReadyToBoot (or at the post-launch site when the
  ReadyToBoot callback precedes relocation, which is the Bochs ordering),
  emits `COPY-SYNC DRIFT` per differing field, and a `[KAT] PASS COPY_SYNC`
  line otherwise.
* **RIP-progress detector** (`SSE42HV_DEBUG_CHECKS`): tracks
  `(entry RIP, exit reason, qualification)` for the instruction-retiring exits
  (CPUID, INVLPG, CR access, RDMSR, WRMSR, XSETBV), compares the post-handler
  VMCS RIP, and emits one `DEBUG_ERROR` + halt on the 64th identical
  no-advance repeat.  A `[KAT] PASS RIP_PROGRESS` line reports how many exits
  were checked, so a disabled detector cannot look like a clean one.
* **CPUID leaf 0BH**: `EAX = ceil(log2(Cpus))` with `EBX = Cpus` was
  inconsistent for non-power-of-two counts.  `EBX` is now `1 << EAX`
  (`CpuidTopologyCoreCount`), identical for 1/2/4 and coherent for 3; pinned by
  `KAT CPUID_LEAF_0B_CORE_COUNT` and the updated leaf-0B KAT.
* **`PcmpxstrAggregate` word-mode polarity**: already documented in this tree
  by `444e3c2` ("fix(emu): PCMPxSTRx aggregation matches the SDM/Bochs
  model").  The consumer warning was sharpened: the internal word-mode
  aggregate keeps bits 15:8 zero and is not the SDM 16-bit IntRes2, so a future
  PCMPxSTRM-style consumer must apply the architectural width/polarity itself.

---

## 4. Verification

### 4.1 Five Linux rigs (`v46p_rigs_c`, final binaries)

`bochstest\par\launch_par.ps1`, spec `v46_rigs_c.json`, 3 workers, pool wall
**233.2 s**.  Every arm exit 0; 0 VM-entry failures; 0 triple faults.

| tag | rig | result |
|---|---|---|
| `v46c_kat` | OVMF 2-CPU, diag | **KAT 146/0**, 2 CPUs, `Run /init`, 72,000 exits |
| `v46c_ovmf` | OVMF 2-CPU, lin | `smp: Brought up 1 node, 2 CPUs`, `Run /init` |
| `v46c_x2` | OVMF 2-CPU, x2APIC | `MADT-REWRITE: ARMED profile=x2apic`, `CPU1: SIPI vec=0x99 -> launch`, 2 CPUs, `Run /init` |
| `v46c_clov` | Clover 2-CPU, s3test | KAT 146/0, `smp: ... 2 CPUs`, `Run /init` |
| `v46c_s3c1` | Clover 1-CPU S3, s3test | **`S3INIT: WAKE-OK (0x3)`**, KAT 146/0, `Run /init` |

KAT arithmetic: 142 (base) + `S3_PARK_A20_STUB`, `CR3_VALUE_POLICY`,
`DR6_SINGLE_STEP_BS`, `CPUID_LEAF_0B_CORE_COUNT` = **146**.

Debug-build startup lines on the KAT arm (all PASS):

```
[KAT] PASS S3_PARK_A20_STUB
[KAT] PASS CR3_VALUE_POLICY
[KAT] PASS DR6_SINGLE_STEP_BS
[KAT] PASS CPUID_LEAF_0B_CORE_COUNT
[KAT] === Summary: 146 passed, 0 failed ===
[KAT] PASS VM86GP_HALT_POLICY (PcdSse42HvVm86GpHalt=0: unhandled VM86 #GP -> skip instruction + resume (shipped))
[KAT] PASS COPY_SYNC (40 field(s) in sync across 2 CPU(s))
[KAT] PASS RIP_PROGRESS (110 tracked instruction-retiring exits, 0 no-advance stalls)
[KAT] PASS COPY_SYNC (40 field(s) in sync across 2 CPU(s))
[KAT] PASS RIP_PROGRESS (2276 tracked instruction-retiring exits, 0 no-advance stalls)
```

(The second pair is the ReadyToBoot re-check, after every ACPI/S3 publish; the
first is the post-launch check.  2,276 CPUID/MSR/CR/INVLPG exits across BDS were
verified to advance RIP.)

### 4.2 The 1-CPU S3 cycle (finding A/B regression)

`v46c_s3c1` (Clover 1-CPU, s3test):

```
[Sse42Hv] S3 park: 0 SIPI page(s) below 1 MiB (no APs to park)
[Sse42Hv] S3 ARMED (wake chain): ... stub page 0x84000, 1 CPU(s).
[Sse42Hv] S3 wake: published stub 0x84000 (OS vector 0x8F1D0 saved in block 0x84200)
[Sse42Hv] S3 ENTRY: parking 0 AP(s) before BSP teardown
[Sse42Hv] S3 entry: BSP VMX off, issuing real sleep OUT 0x2401 -> port 0xB004
...
S3INIT: WAKE-OK (suspend returned 0x0000000000000003)
S3INIT: ALIVE after resume - this process is executing again
```

The refusal path (B) does not fire on this rig: 0 APs is the correct count for
1 CPU and the arm proceeds.  The 2-CPU park-stub byte path is covered by the
disassembly proof in §1.A; the AP-parking runtime path needs the v45 Sipi fix
(not in this branch) and was not run here.

### 4.3 Binary/container hashes (final)

| profile | sha256 | bytes |
|---|---|---|
| prod | `32B1DC55A3D424E7D2B6C0857D4D342B96B38AB6F2E8006077814AC8A755FE2B` | 518,176 |
| lin | `D724D1C4A92448932FCDFF245975CF5FDA0A6294F5EB1A6011DA6DB5C7B2487B` | 518,176 |
| x2 | `CA479195577949C3767DCA2BFCD6238430182378B91217DDD4C4AF274D9920E8` | 518,176 |
| diag (`SSE42HV_DEBUG_CHECKS=1`) | `EF3A184B3B43C0ECF4449883BA1D51343276B73D5EB5B72E1EE1FCBA92AC81A9` | 520,416 |
| s3test (`SSE42HV_DEBUG_CHECKS=1`, S3 armed, wake ports) | `CCCA62CBBF7DF8EEB48578ECB41CAA52D1C5357EA193E991FAA845314AD2F0E3` | 520,416 |

Containers: `lb_v46_kat.bin` `4243D4B4…C9737A3D`, `lb_v46_lin.bin`
`442BFDBB…628383A3`, `lb_v46_x2.bin` `74571F11…249233A6`, `lb_v46_s3.bin`
`00EBA87D…38B2CB31`, `lb_v46_win.bin` `F75167CA…CA988EF5`,
`lb_v46_wind.bin` `9C7F482B…E1677601`; each repacked from the matching v44
container with the v46 EFI (kernel/initrd payload unchanged).

The S3 park-stub byte proof is `symbols\kd\v46c_stub\stub_proof.txt` (final
`s3test` image, located by its entry signature because the linker map is
overwritten by the next profile's build; `RESULT: PASS`, raw bytes
`FA 8C C8 8E D8 E4 92 A8 02 75 06 24 FC 0C 02 E6 92`).  The KAT rig reports
the same rule at runtime as `KAT PASS S3_PARK_A20_STUB`.

### 4.4 Windows 2-CPU regression

Pristine media `winpe_m2_pristine.img` sha256
`55FD134B05B36B58EFBD92AEE5C46884C8DD545551E5238DB83AAE0AAB7884AD` (hashed
before and after the arms: unchanged).  Prod EFI
`32B1DC55…A755FE2B` in `lb_v46_win.bin` (`F75167CA…CA988EF5`), 2 vCPUs.

**Shell arm `v46cw1`** (pristine media, frames on, 1800 s budget): exit 0,
`stop_reason=budget`, `crash_verdict=CLEAN` (174 distinct frames, no dominant
blue field).  The final frame (`symbols\kd\v46cw1\last_frame.png`) is the WinPE
console at `X:\Windows\System32>` after `wpeinit`.  Driver log
(`com2_v46cw1.out`, 24,825 B): **0** `MSR-UNKNOWN-GP`, **0** VM-entry failures,
**0** triple faults, **0** "MOV CR3 reserved bits" faults; CPU1 was launched by
the firmware (`SIPI vec=0x87`) and again by the OS (`SIPI vec=0x01`), then the
AP HLT watch retired (`this CPU is owned by the OS`).

**KD arm `v46ckd1`** (KD copy `DDC70CE8…5F13`, late attach at t=1200 s, 2 vCPUs,
`tools\kd_cpuprobe.py`): three samples at t=1331/1578/1914 s, all identical on
the counts (`symbols\kd\v46ckd1\kdclient\cpu_probe.txt`):

```
KeNumberProcessors=2  Group0=2  KeMaximumProcessors=2
KeActiveProcessors (KAFFINITY_EX) Count=1 Size=32 bitmap0=0x3  <-- KERNEL ONLINE SET
cpu0 prcb=0xFFFFF8001BFF3180 number=0 idleHalt=1 ...
cpu1 prcb=0xFFFF9F818A2C0180 number=1 idleHalt=1 ...
KiBugCheckData code=0x0 p1=0x0 p2=0x0 p3=0x0 p4=0x0 (no bugcheck)
VERDICT: installed=2  KeActiveProcessors.Count=1  online_bitmap0=0x3
```

The arm's pool result is **exit=3 (pool deadline, wall 2658.8 s)**: bochs itself
exited at the 2200 s budget, then the runner spent the remaining time in the
known `ConvertTo-Json` pathology and never wrote `RESULT.json` (the same failure
v44 recorded for its KD arm).  All raw evidence was copied before that point and
the KD media's sha256 was re-verified unchanged after the arm
(`DDC70CE8…5F13`).

`NUMBER_OF_PROCESSORS` is derived by WinPE from `KeNumberProcessors`, so the
kernel probe is the authoritative value (2).  The shell frame in this arm shows
the prompt but the injected `set N` keystrokes did not echo - Bochs reported
`internal keyboard buffer full, ignoring scancode` during early boot, and the
late injections never reached the console window.  The literal
`NUMBER_OF_PROCESSORS=2` line was captured by v45's pristine-media shell arm on
the sibling tree (its report), not re-captured here; this arm proves the shell,
the 2-CPU online mask and the absence of a bugcheck on the v46 binary.

---

## 5. Claims checked and REFUTED (not "fixed")

1. **"The `\_S3` rename rewrites only a `Name()` definition."**  False: the
   definition matcher includes `MethodOp` (1..3-byte PkgLength), and the
   existing entry self-test renames all four plain/root-prefixed
   Name/Method forms and asserts no `_S3_` NameSeg survives.  The genuine gap
   was the unlearnable SLP_TYP, fixed via `S3Found`/REFUSE.
2. **"MOV CR3 must validate alignment under the current mode."**  False as
   stated: SDM Vol. 3A Table 4-7 marks CR3[4:0] **Ignored** in PAE paging, so a
   misaligned value is not a #GP.  The real native fault is reserved bits above
   MAXPHYADDR (plus the 32-bit operand truncation), and that is what was fixed.
3. **"The rename leaves references byte-identical."**  True in code, but not a
   defect: only definitions advertise a sleep state, and rewriting code
   references would corrupt control methods.  The reference case is covered by
   the classifier refusal, not by a byte rewrite.
4. **"`PcdSse42HvVm86GpHalt` ships TRUE."**  False: DEC and DSC both ship
   FALSE and every private build forces FALSE; only the comment was wrong.
