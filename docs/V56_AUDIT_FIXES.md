# V56 — adjudication and fixes for three new audits

> **Historical record.** This document records the state of the project as of revision V56 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Round: three independent source audits (v40-style `hypervisor_audit_report.md`,
`msr-cpuid-apic-madt.md`, `AUDIT_REPORT.md`) adjudicated against the v54 merged
tree (`f09e7da`).  Worktree `work\Sse42HvDxe_v56` (branch `v56-audit`), private
package `edkenv\edk2\Sse42HvV56` (`tools\build_v56.ps1`).  Every finding below
was checked in the tree before acting; the three C findings were all real, and
two of the three audits' *proposed corrections* were themselves wrong (see §5).

## 1. The three C findings — all confirmed, all fixed

### C-1 — VM86 `IN/OUT imm8` read the opcode as the port (CONFIRMED)

`HandleVm86Privileged` fetched the immediate with
`Vm86ReadSeg (Lin, 0, &PortByte, 1)`.  `Vm86ReadSeg (SegBase, Ea, ...)` reads
`SegBase + Ea`, and `Lin` is the opcode's linear address, so every `E4..E7`
access was the opcode byte: `E6 70` (out 0x70,al) went to port **0xE6**,
`E4 60` (in al,0x60) read port **0xE4**, etc.  The v52 hardening made the read
memory-safe but anchored it one byte short.

Fix: a single exported pure helper, `Vm86Imm8OperandOffset (Opcode)` returns 1
for `E4..E7` and `CD`, 0 otherwise; both sites read at
`CS.base + Rip + offset` through the checked accessor (so the 16-bit CS limit
covers the immediate).  `VmxExit.c`, `VmxExit.h`.

### C-2 — VM86 `INT n` read the opcode as the vector (CONFIRMED)

Same anchor: `EmulateVm86SoftwareInterrupt (0xCD)` read
`Vm86ReadSeg (Lin, 0, &Vector, 1)`, i.e. IVT entry **0xCD** for every software
interrupt (the return-address computation `Rip + 2` was already right).
Fix: the function now takes `CsBase` and reads the vector at
`CS.base + Rip + Vm86Imm8OperandOffset (Opcode)`.

**KAT (independently derived, `VM86_IMM8_OPERAND_OFFSET`)**: the exact
encodings `E6 70`, `E4 60`, `E7 80`, `E5 64`, `CD 10`, `CD 13` must decode the
immediate, and `EC/ED/EE/EF/CC/CE/9C/CF/F4/6C/6F` must take no imm8.  The old
code returns offset 0 for every case and fails the KAT.

### C-3 — AESKEYGENASSIST (CONFIRMED, and worse than reported)

The SDM (Vol. 2A, verified against the published pseudocode) defines **four**
lanes:

```
DEST[31:0]   := SubWord(X1)
DEST[63:32]  := RotWord(SubWord(X1)) XOR RCON
DEST[95:64]  := SubWord(X3)
DEST[127:96] := RotWord(SubWord(X3)) XOR RCON      X1=SRC[63:32], X3=SRC[127:96]
```

The v55 code wrote zeros to lanes 0 and 2 and `SubWord(X1)` (no RotWord/RCON)
to lane 1, with a comment quoting a zero-lane pseudocode that does not exist in
the SDM.  Both in-tree KATs encoded exactly that bug.

Adjudication found a **second defect the audit missed**: the implementation
computed X1/X3 from `State` (the *destination* XMM register) instead of
`RoundKey` (the xmm2/m128 source).  The in-tree KATs put the input in the
destination, so the wrong-operand read was invisible.  Both are fixed:

* lanes are now `SubWord(X1)`, `RotWord(SubWord(X1))^RCON`, `SubWord(X3)`,
  `RotWord(SubWord(X3))^RCON` (byte-order rotation `[a b c d] -> [b c d a]`,
  the direction that reproduces FIPS-197's `RotWord(09 cf 4f 3c)=cf 4f 3c 09`);
* the source is `RoundKey`; the old value of the destination is ignored.

**KATs, independently derived**:

* `AESKEYGENASSIST_rcon01` (existing label, constant corrected): input
  `12 34 56 78 9A BC DE F0 12 34 56 78 9A BC DE F0`, imm8=1 — X1=X3=`9A BC DE F0`,
  SubWord=`B8 65 1D 8C`, so the four lanes are
  `B8 65 1D 8C | 64 1D 8C B8 | B8 65 1D 8C | 64 1D 8C B8`.
  The input is now in xmm1 and xmm0 is poisoned with `0xFF`, so both the lane
  wiring and the source-operand bug fail it.
* `AESKEYGENASSIST_EXPAND` (new): expands the FIPS-197 Appendix A.1 key
  `2b7e1516…09cf4f3c` through ten real `AESKEYGENASSIST` executions and the
  standard shift/XOR cascade, comparing all ten round keys against the
  **published** FIPS-197 A.1 words `w4..w43`.  A wrong lane cannot produce the
  published schedule.  (The expectations were also cross-checked against the
  published A.1 ciphertext `3925841d02dc09fbdc118597196a0b32` with an
  independent AES implementation; the earlier draft of this KAT had three
  incorrect FIPS words of my own, caught by the run before merge — see §5.)
* `AESKEYGENASSIST_FIPS197` (the crypto self-test) now loads the key into the
  source and poisons the destination, so it too pins the operand direction.

## 2. H-1 — XGETBV CPL check: a v53 F-13 regression, reverted

Verified against the SDM: XGETBV's #GP list is "invalid XCR in ECX" only (plus
#UD for XSAVE/OSXSAVE=0 or LOCK).  There is **no CPL condition**; ring-3
`XGETBV(0)` is how glibc/OpenSSL probe AVX.  XSETBV is the ring-0 instruction
and its `EmulatorGuestCpl() != 0` check is correct and retained.

v53's F-13 added a CPL check to `XsaveXgetbvAllowed` and a KAT that asserted
ring-3 must #GP.  Reverted: `XsaveXgetbvAllowed (Selector)` now validates the
selector only.  `XGETBV_CPL` is now a real instruction-level KAT: at CPL 3,
`XGETBV(0)` must return XCR0 (0x3) and retire by 3 bytes, and `ECX=1` (XSS,
XG1 not advertised) must still take #GP(0) with RIP unretired.  CPL-3 XSETBV
remains rejected (covered by `XSAVE_XSETBV_CPL3`).

## 3. H-2, H-3, H-4 and the CR4/VMXE issue

### H-2 — self-start whole-slot re-sync after launch (CONFIRMED)

`DxeMain.c` re-wrote `ApState=0/SipiPark=TRUE/WaitForSipi=TRUE` and called
`VmxHostSyncCpuState (Cpu)` **after** `Sse42HvApSelfStart` returned, i.e. after
the AP had already VMLAUNCHed.  That whole-slot copy could publish a cold AP
state over a CPU a SIPI had launched in the window (`HandleSipi` updates the
relocated copy), re-opening a double launch through `SipiEmulateAndLaunch`.

Fixes: the post-start whole-slot sync and the redundant field writes are
**removed**.  They were redundant by construction: `Sse42HvApSelfStart`
publishes `Present`/`ApicId`/`SipiPark`/`WaitForSipi` before the INIT-SIPI-SIPI,
and `VmxInitializeForCpu` calls `VmxHostSyncCpuState` itself immediately before
its VMLAUNCH.  The BSP now only records `mApLaunchStatus[Cpu]` and verifies the
park state survived `VmxInitializeForCpu` (refusing the AP if not), so a future
regression of the preserve-across-ZeroMem contract is caught instead of
silently mis-classifying a live AP.

### H-3 — swallowed #GP-bitmap VMWRITE on the VM86 SIPI launch (CONFIRMED)

`SipiSetupVm86Guest` ignored both the bitmap VMREAD and VMWRITE status and still
set `SipiVm86Guest`, which suppresses the dispatcher's RIP/RFLAGS/RSP
write-back; with #GP interception off, every VM86 privileged opcode vectors to
the host's fatal #GP sink (AP dies in root).  Now a failed read, failed write,
or a readback without `EXCEPTION_BITMAP_GP` refuses the launch
(`EFI_DEVICE_ERROR`), and the pure predicate `SipiVm86GpInterceptArmed` is pinned
by the `SIPI_VM86_GP_INTERCEPT` KAT (accepts bit 13 / all-ones, rejects 0 and a
16-bit mask without it).

### H-4 — leaf-1 EBX vs leaf-0xB identity (REFUTED as stated)

The audit says "there is no runtime guard tying them together".  There is:
`KatCpuidLeaf0B` (unconditional, since v41/V43) drives the real `CpuidHandle`
and fails the boot if `CPUID.1 EBX[31:24]` (host data, deliberately not
overlaid) disagrees with `MSR 0x802` / leaf 0xB EDX (`ApicCpuApicId`), and it
also checks sub-leaf 0/1/2 layouts and EBX `= 1<<EAX`.  On a host where the
firmware MADT/MP identity differs from CPUID.1's initial APIC ID, that KAT
refuses the launch — the fail-closed behaviour the audit asked for, without
reintroducing the V43 leaf-1 overlay.

What *was* real in audit-2 F-3: `ApicMsrRead(0x802)` (and 0x80D) fell back to
the host CPUID ID when the current CPU index was unresolvable.  Both now fail
closed (`ApicTryCurrentCpu`; `EFI_UNSUPPORTED` → guest #GP per Msr.c's
contract), so MSR 0x802 can no longer report a host identity that disagrees with
MADT/leaf-0xB.

### CR4 read shadow published VMXE on the S3 wake path (CONFIRMED, audit-3 F-1/H-5)

`VmxSetupWakeVm86Guest` wrote `GuestCr4` (which contains `CR4_VMXE` via
`CR4_FIXED0`) into `VMCS_CR4_READ_SHADOW`, so the OS resume stub read
`CR4.VMXE=1`.  All launch paths now build the shadow with one function,
`VmxGuestCr4Shadow (Cr4Real, Cr4Requested)`:

```
(Cr4Real & ~(CR4_VMXE | CR4_OSXSAVE)) | (Cr4Requested & CR4_OSXSAVE)
```

used by boot (`VmxSetupVmcsGuest`), S3 park (`VmxSetupVmcsParkGuest`),
SIPI/VM86 (`SipiSetupVm86Guest`, including the compiled-out interpreter path) and
S3 wake (`VmxSetupWakeVm86Guest`).  VMXE can never appear; a guest/trampoline
OSXSAVE request survives in the shadow (the real field cannot hold it on this
host).  Pinned by `CR4_READ_SHADOW_VMXE`.

## 4. M / L / F findings

| ID | Verdict | What was done |
|---|---|---|
| M-1 | real | triple-fault "phys bytes" dump uses `VmxHostReadGuestPhysical` instead of a raw guest-derived host pointer; prints "not mapped" on refusal |
| M-2 | real | native trapped-port IN/OUT now uses the byte-splitting `VmxPortRead/Write` (renamed from the VM86 helpers); an unaligned `in ax,dx` can no longer hit the IoLib ASSERT in root |
| M-3 | real | `Sse42HvAcpiApplyS3Policy`'s rename pass re-validates each recorded table's length+checksum before writing; an invalid table is skipped and the sleep state is marked UNTRUSTED (fail closed) |
| M-4 | partially | `ApicCpuApicId` fail-open fixed via F-3 (0x802/0x80D fail closed).  FADT APIC_PHYSICAL moved above the profile gate (F-10) |
| M-5 | real | `SipiSetupVm86Guest` refuses when `Pdpt32Phys == 0` instead of using PML4[0] as a PDPT |
| M-6 | real | VM86 prefix buffer 6 → 15 (architectural max); a 15-byte all-prefix run is refused as an illegal encoding |
| M-7 | real | `S3ReArmApsForOs`'s two polls (5 ms / 100 ms) and the self-start handshake (2 s) are now TSC-bounded as well as iteration-capped |
| L-1 | real (latent) | MS-ABI trampoline reserves the 32-byte home area around `VmxLaunchGuestForCpu` |
| L-2 | real | VMCS setup fails closed when procbased ctrls lose CR3-load/store exiting (bits 15/16), instead of only logging |
| L-3 | **REFUTED** | `VMX_FETCH_PHYS_MASK = 0xFFFFFFFFF` is a 36-bit mask, so it keeps bits 11:0; the audit's "drops bits 11:0" is wrong.  The existing `GUESTMEM_PAE_CR3` KAT already fills 0x1020 and requires a miss for 0x1040.  No change |
| L-4 | real | MOVBE `Mod==3` returns `EFI_UNSUPPORTED` (#UD), not `EFI_DEVICE_ERROR` (#GP) |
| L-5 | real | relocated arena lock is published while the original lock is still held (no NextOff race window) |
| L-6 | real | serial base > 0xFFFF (MMIO UART) is refused (`MARK('B')`, port disabled) instead of silently truncated to 16 bits |
| F-2 | real | `ApicMsrWrite(0x808)` updates the CR8 shadow itself at the choke point (Msr.c's update is idempotent) |
| F-3 | real | `ApicMsrRead(0x802/0x80D)` fails closed when the CPU index cannot be resolved (see H-4) |
| F-4 | informational | ICR read decode = write decode (one `ApicIcrTargetMask`); no change |
| F-5 | informational | 0x48B/0x48C pass-through is architecturally equivalent on this part and documented in-code; no change |
| F-7 | real | MP floating-pointer checksum now rejects a structure that does not fit inside 0xE0000-0xFFFFF (no 1 MiB+ read) |
| F-8 | real | one `ACPI_MAX_SDT_ENTRIES` (128) for `AcpiLocateTable` and `AcpiDumpSurface` |
| F-9 | refuted-as-defect | `AllParked` excluding `Ap == CpuIndex` is correct-by-construction (self-INIT must reach hardware); no change |
| F-10 | real | `AcpiClaimPhysicalApic()` moved above the xAPIC-profile early return, so the FADT APIC_PHYSICAL claim really applies to both profiles as its comment says |
| audit-3 H-3 | not reachable | `SSE42HV_WINPE_THUNK_SRC` is a source `#define` = 0 (not a PCD/build knob); the rig constants are compiled out of every shipped image.  Documented here, no code change |
| audit-3 H-6/H-7/H-8/H-10 | stale comments | fixed: "continue bare" branch (= fail-closed halt since F-07), "around line 535", three `S3ResumeInit` references (now Prepare/Arm/Finish), two AcpiSleep forward-reference line numbers |
| audit-3 H-9 | real (hygiene) | `STATIC UINTN Calls` moved out of `S3WakeChainPrepare` to file scope (`mS3WakePrepareCalls`) |
| audit-3 H-1/H-2 | stale comments | "depth-8 ring" → 64-entry ring in both sites |
| audit-3 H-11/H-12 | stale comments | MSR list now says 0xCF for IA32_CORE_CAPABILITIES (0x4E row marked reserved); EFER call-site note says the trace arms are gated |
| audit-3 L-1/L-2 (Sipi tautologies, interpreter drift) | deferred | not in this round's scope (both compiled out / latent); noted for a consolidation round |

## 5. Audit claims that were wrong (with evidence)

1. **Audit-1's "correct" AESKEYGENASSIST vector** for the 1234 input is wrong:
   it says lane 1 is `65 1d 8c b8`; the SDM's lane 1 is
   `RotWord(SubWord(X1)) ^ RCON` = `64 1d 8c b8`.  Lanes 0/2 are `b8 65 1d 8c`,
   lanes 1/3 `64 1d 8c b8`.  Derived from FIPS-197's S-box/key schedule, then
   confirmed end-to-end by reproducing the published A.1 round keys and the A.1
   ciphertext `3925841d…` with an independent AES implementation.
2. **Audit-1 L-3 ("FetchCache CR3 key drops bits 11:0") is wrong.**
   `0xFFFFFFFFF` is 36 bits *wide*; it masks bits 63:36, not 11:0.  CR3 0x1020
   and 0x1040 produce different keys, and `KatGuestMemPaeCr3` has asserted
   exactly that since v41.  `git grep VMX_FETCH_PHYS_MASK` shows the mask is
   applied with `&`, not a shift.
3. **Audit-2 F-1 / H-4 ("no runtime guard ties leaf 1 EBX to 0xB/0x802") is
   wrong**: `KatCpuidLeaf0B` fails the boot on any disagreement between
   `CPUID.1 EBX[31:24]` and `MSR 0x802`/leaf-0xB EDX.  The residual is the
   deliberate V43 policy that leaf 1 EBX is host data (not overlaid).
4. **Audit-2's premise that 0x48B must trap on Wolfdale** (F-5) is a
   consistency note, not a defect: the bitmap passes it through and the guest
   receives the hardware's own #GP, which the code documents.  No change.
5. **Audit-3 H-3** ("rig-specific constant baked into a shipped file") is
   present in source but not in any shipped image: it sits under
   `#if SSE42HV_WINPE_THUNK_SRC`, a source `#define` of 0 with no PCD/DSC
   override.  Not reachable in a normal boot and cannot be enabled by a build
   flag.
6. **My own first FIPS round-key table was wrong** (three words of round 9, and
   the B.1/C.1 ciphertext pair was mixed up).  Caught before merge by running
   the KAT (round 2 failed) and re-deriving from the published schedule plus an
   independent AES implementation.  Recording it here because it is the same
   "expectation generated from the wrong model" failure class as C-3.

## 6. Verification

### Builds (CLANGPDB RELEASE, rc=0, 0 compiler warnings each)

| profile | bytes | sha256 |
|---|---|---|
| diag (`PcdDebugPropertyMask=0x7`) | 562,976 | `0253F4B8A1F7CB21BAE2BA83EFDCE6BDE8340BD2B8AF070B12D758BD49EDE85B` |
| prod (`0x6`) | 561,280 | `7E2069266EC58B0025AAD474BA42386D6308D3496B8ABC27A98EF6632D03E584` |
| lin (`0x6`) | 561,280 | `08975AC852B64B6239256F4A43648553F9C8DB4F76038B57DCAB3A550E110854` |
| x2 (`0x6`) | 561,280 | `884EB57379FE7A283151DB09B21D6D9CAB57BECA532E72CB188AD0F1248F5105` |
| s3test (`0x7`) | 562,976 | `05980D943BA604B8B8A28E40E717BFFA3E5793791252B7D641D425F5A9398444` |

The build is reproducible: a clean rebuild of this tree produced these same
five hashes.  Every INF/DSC in the private package was re-rooted
(`Sse42Hv/` -> `Sse42HvV56/`; 0 stale references left) and the PCD table used
was 0x6 for prod/lin/x2 and 0x7 for diag/s3test.

Containers (repacked from the hash-verified v54 containers, kernel/initrd
unchanged; each run recorded `container_unchanged=True`):

| container | bytes | sha256 |
|---|---|---|
| `lb_v56_kat.bin` | 35,261,232 | `D164212C51E5F4649D0988B1AB8694E10AEDC55C907360D426EC02F40F51E4D9` |
| `lb_v56_lin.bin` | 35,259,536 | `91311FCB77CE6855DE22AE13AF14D9F1B4E18DACE885130766C2EFD3B59485A4` |
| `lb_v56_x2.bin` | 35,259,536 | `0B7D309568B885555C6B108DD59EDA56E47940DB37295D73452974190B9A7A40` |
| `lb_v56_s3.bin` | 35,263,245 | `FCD84C2213B9D6A855E8945E4C61D1B8928409A01758A2A0B33B951F2F17CFCC` |
| `lb_v56_win.bin` | 561,280 | `7E2069266EC58B0025AAD474BA42386D6308D3496B8ABC27A98EF6632D03E584` |

### Linux rigs — pool `v56f` (2 workers, pool wall 463.1 s)

| tag | rig | exit | wall | result |
|---|---|---|---|---|
| `v56f_kat` | OVMF 2-CPU diag | 0 | 126.7 s | KAT **171/0**; `smp: Brought up 1 node, 2 CPUs`; `Run /init`; 74,000 exits |
| `v56f_lin` | OVMF 2-CPU lin | 0 | 115.2 s | 2 CPUs; `Run /init` |
| `v56f_x2` | OVMF 2-CPU x2APIC | 0 | 97.6 s | 2 CPUs; `Run /init` |
| `v56f_clov` | Clover 2-CPU `/init` | 0 | 139.0 s | KAT 171/0; `smp: Brought up 1 node, 2 CPUs`; `cpu1/online = [1`; `Run /init`; 122,000 exits |
| `v56f_s3c2` | Clover 2-CPU S3 | 0 | 161.5 s | KAT 171/0; `cpu1/online = [1`; **`CPU1 is up`**; `S3INIT: WAKE-OK (suspend returned 0x0000000000000003)`; 122,000 exits |
| `v56f_s3c1` | Clover 1-CPU S3 | 0 | 195.5 s | KAT 171/0; `smp: Brought up 1 node, 1 CPU`; `cpu1/online = <missing>`; `S3INIT: WAKE-OK (0x3)`; 164,000 exits |

All six: `container_unchanged=True` and `disk_unchanged=True` (the Clover
master was hashed before and after every arm: `7955FD3F...`), with no reset,
VM-entry-failure or triple-fault line in any COM2 capture.  The KAT grew from
167 to **171** (four new labels: `AESKEYGENASSIST_EXPAND`,
`VM86_IMM8_OPERAND_OFFSET`, `CR4_READ_SHADOW_VMXE`,
`SIPI_VM86_GP_INTERCEPT`); `kat_registration_v56.py`: 171 definitions,
registration audit clean.  The KAT rig's PASS list contains all four new
labels, and the two Clover arms exercise the VM86 imm8 path live (CPU1 SIPI
launch, VM86 `LIDT`/`LGDT`, protected-mode transition) with both CPUs online.

### Windows — pool `v56g` (prod image, 2 vCPU, both media volatile)

| tag | media | wall | exit | result |
|---|---|---|---|---|
| `v56g_shell` | `winpe_m2_pristine.img` `55FD134B...84AD` | 2400.0 s | 0 | budget; `crash_verdict=CLEAN`; **the final frame shows the WinPE console at `X:\Windows\System32>`**; COM2: 0 `MSR-UNKNOWN-GP`, 0 `EXC#`, 0 `VM86: rejected`; Bochs log: 0 `Deliver NMI`; media hash before = after, container unchanged; EBS reached (`exit-summary why=ebs total=84576`) and CPU1 was launched by the OS (`SIPI vec=0x01 -> launch (apState=1 sipiPark=0)`) |
| `v56g_kd` | `winpe_m2_kd.img` `DDC70CE8...5F13` | 2100 s | wrapper OOM (known) | KD cpuprobe, 3 samples (t=1200.6 / 1506.1 / 1807.6 s): `KeNumberProcessors=2 Group0=2 KeMaximumProcessors=2`; `KeActiveProcessors (KAFFINITY_EX) Count=1 Size=32 bitmap0=0x3`; `KiBugCheckData code=0x0 ... initialized=0x0 (no bugcheck)` in every sample; COM2: 0 `MSR-UNKNOWN-GP`, 0 `EXC#` |

`NUMBER_OF_PROCESSORS` is the kernel's `KeNumberProcessors` (2 here).  The
shell echo itself was not captured because the instrumented Bochs reads
`BX_KEYINJECT` once at startup (the V49 rig limitation), so the 780 bytes
appended after boot were never typed; the shell arm does capture the visible
prompt and the kernel-authoritative count is the same value.  The KD arm's
Bochs log has 5 `Deliver NMI` lines, all from the probe's own break-ins (the
kernel freezes the other CPUs by NMI when the debugger stops it); the shell
arm, with no debugger attached, has 0.

## 7. Residual / deferred

* audit-3 L-1 (tautological `Sipi` fixed-bit checks) and L-2 (interpreter path
  drift) remain latent/compiled-out; deferred to a consolidation round.
* Physical-destination IO-APIC routing on the Clover rigs is exercised by the
  Linux rigs; the FADT claim change (F-10) touches the default profile, so the
  Windows arms above are the evidence that it is harmless there.
* Real-Wolfdale S3 remains unvalidated, unchanged from v54.
