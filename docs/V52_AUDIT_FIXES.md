# V52 — Sse42HvDxe audit round (C-1/H-1/H-2/H-3/H-3b, M-1..M-6, L-1..L-8)

> **Historical record.** This document records the state of the project as of revision V52 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Worktree: `work\Sse42HvDxe-v52`, branch `v52-audit`, based on master
`d8641e2` (clean). Private build package `edkenv\edk2\Sse42HvV52`
(build script `tools\build_v52.ps1`, untracked — same provenance gap as
previous rounds).

Audit source: `C:\Users\ejtagle\Downloads\Sse42HvDxe_audit.md`.
All findings were re-verified against the on-disk tree; the audit's line
numbers match `VmxExit.c` at `d8641e2`. The audit's "refuted prior findings"
and "accepted design constraints" sections were treated as binding.

**Verdict: every finding is either fixed, refuted with the code that
disproves it, or named as deferred with a concrete reason. KAT 161/0.**

---

## 1. C-1 (CRITICAL) — VM86 guest linear addresses dereferenced as raw host pointers

### What was verified

The audit's mechanism is real: `HandleVm86Privileged` and
`EmulateVm86SoftwareInterrupt` fetched instruction bytes, ModR/M bytes,
descriptor-table pseudo-descriptors and SGDT/SIDT stores at
`CS.base + RIP` / `segment.base + EA` with plain `*(volatile ...)` in VMX
root, and the only bound was "the VM86 base is selector << 4".

Two corrections to the audit's own analysis, both verified in-tree:

1. **The reachable window is larger than the audit's 1 MiB claim when a
   0x67 address-size prefix is used.** `Vm86DecodeDtOperand(Addr32=TRUE)`
   decodes `mod=00 rm=101` as `[disp32]`, so `67 0F 01 05 <disp32>` computed
   an arbitrary 32-bit effective address before this round. The segment
   *base* is bounded (selector << 4 and VM entry enforces it), but the
   old handler never enforced the 64 KiB segment *limit*. That is a genuine
   32-bit CPL0 read/write primitive, not just a 1 MiB-window problem.
2. The audit's "fabricated InsnLen becomes the pushed INT return address"
   claim is not true of this site: `EmulateVm86SoftwareInterrupt` computes
   `ReturnIp = Rip + InsnLen` from its own opcode decode (1 for
   INT3/INTO, 2 for INT imm8), not from the VMCS. See H-3 for the real
   fabricated-length sites.

### The fix

**A. Architectural window predicate** — `Vm86GuestWindowOk()` (`VmxExit.c`
1153, exported in `VmxExit.h`):

- `EA + Length - 1 <= 0xFFFF` (the VM86 16-bit segment limit, including for
  32-bit forms);
- linear end `< 0x110000` (0xFFFF0 + 0xFFFF);
- conventional low RAM (`< 0xA0000`) and the HMA (`0x100000-0x10FFEF`) are
  allowed;
- the VGA (0xA0000-0xBFFFF) and option-ROM/shadow (0xC0000-0xFFFFF) windows
  are allowed **only when the segment the access is relative to already
  lives there** (the VGA BIOS at 0xC0000, a VGA data segment at 0xA0000).
  A segment elsewhere computing into those windows is exactly the C-1
  primitive and is refused.

This closes the arbitrary-32-bit-EA and the "computed into the local
APIC/RCBA/MSI window" classes: the APIC (0xFEE00000), RCBA (0xFED1C000) and
every other chipset aperture are far above the maximum legal VM86 linear
address, so they are unreachable by construction, not by a range check that
could be forgotten.

**B. Checked accessors for every guest-derived access** — `Vm86ReadSeg`,
`Vm86WriteSeg`, `Vm86ReadLinear` (`VmxExit.c` 1266/1293/1321) validate the
window and then go through `Vm86GuestRead`/`Vm86GuestWrite`, which mirror
`Vm86StringIoMemory`'s proven choice: the direct identity-physical accessor
while a firmware thunk runs (`GuestVm86Mode`), the page walker for the
SIPI/S3-wake VM86 guests. A failed access clears any pending emulator fault
and returns FALSE, so the ordinary "skip and resume" policy applies; nothing
halts or faults in root.

**C. Segment-base validation** — `Vm86SegBase()` (`VmxExit.c` 1069) now
reads both the selector and the base fields and refuses the instruction
unless `base == selector << 4` (the architectural VM entry invariant). The
old code read the base field alone and trusted it.

**D. Sites converted** (all in `HandleVm86Privileged` /
`EmulateVm86SoftwareInterrupt` / string-I/O / the I/O path):

| former raw site | now |
|---|---|
| `RawFirst = *(volatile UINT8 *)Lin` | prefix bytes fetched with `Vm86ReadSeg` (up to 6, checked) |
| prefix-scan `Pb = *(volatile UINT8 *)P` | same fetched buffer, pure `Vm86DecodePrefixes` |
| `B0 = *(volatile UINT8 *)Lin`, `B1 = Lin+1` | checked fetches; B1 only when B0 == 0x0F |
| `ModRm = *(volatile UINT8 *)(Lin + 2)` (0F 01) | checked fetch |
| `*(volatile UINT16/32 *)(StoreDs + StoreEa)` (SGDT/SIDT store) | `Vm86WriteSeg` twice |
| `*(volatile UINT16/32 *)(DsBase + ShadowEa)` (LGDT/LIDT shadow read) | `Vm86ReadSeg` twice |
| `GDT[0]/GDT[1]` at `Vm86ShadowGdtrBase` | `Vm86ReadLinear`, low-RAM/diagnostic only |
| `*(volatile UINT16/32 *)(DsBase + Ea)` (real LGDT/LIDT) | `Vm86ReadSeg` through `Vm86FetchDtOperand` |
| `*(volatile UINT16 *)(Lin + 3)` (SIPI dt diagnostic) | checked fetch |
| `*(volatile UINT8 *)(Lin + 2)` in MOV CRn, both directions | checked fetch |
| `*(volatile UINT8 *)(Lin + 1)` (INT n imm8) | checked fetch |
| `*(volatile UINT8 *)(Lin + 1)` (IN/OUT imm8 port) | checked fetch |
| `Vector = *(volatile UINT8 *)(Lin + 1)` (CD imm8) | checked fetch (`Vm86ReadSeg(Lin, 0, ...)`) |
| `EmulatorReadGuestMemory (Vector*4, IVT)` | `Vm86ReadLinear` (absolute low RAM) |
| `EmulatorWriteGuestMemory (SsBase+Sp-Size)` (PUSHF) | `Vm86WriteSeg` |
| `Vm86SegBase` call sites (4) | checked BOOLEAN + output |
| `Vm86DecodeDtOperand` call sites (3, passed a raw pointer at `Lin+2`) | `Vm86FetchDtOperand` (fetches ModR/M+SIB+disp32 into a private buffer, validates the operand fits the segment) |
| `Vm86StringIoMemory (SegBase + Index)` | the REP/one-shot loop now applies `Vm86GuestWindowOk` per element. This form was **not** in the audit: with `0x67` the index is 32-bit, so `seg.base + index` could leave the 16-bit segment and reach arbitrary physical memory below 64 GiB through the root accessor (a read/write primitive, same C-1 class). |

**E. Driver-owned raw dereferences kept, commented, DIAG-asserted** — the
remaining `*(volatile ...)` in the exit path are on addresses the driver
itself allocated, and each is now pinned by `VMX_HOST_OWNED_ASSERT` in DIAG
builds (`Internal.h`, backed by `VmxHostRangeIsHostOwned()` in `VmxHost.c`
867 — relocated image or arena):

- AP-teardown mailbox ack byte (`VmxExit.c` ~833);
- relocated-image exit counter (`mTotalExits`);
- VMCS I/O bitmap A byte (the VMCS names an arena page);
- identity PML4 and the 32-bit PDPT in the VM-entry failure dump;
- the host identity page tables in `VmxIsolateHostRanges`-adjacent paths.

Rig-only diagnostics that used to dereference guest state raw
(`VmxApTraceMem`, `VmxDiagDumpPhys`, `VmxTraceIllusionStack`,
`VmxTraceWinpeThunkSource`, the TF step tracer's stack words) now go through
`VmxHostReadGuestPhysical`, so a bad rig address prints 0 instead of taking
a root #PF.

**KAT:** `KAT_VM86_WINDOW_POLICY` pins own-window/IVT/HMA/own-ROM/VGA-
computed refusal/32-bit-EA refusal/segment-limit refusal/SIPI page.

---

## 2. HIGH

### H-1 — POPF/POP-seg operand size from the first raw byte

**Verified.** `RawFirst` was captured before the prefix loop, so
`2E 66 9D` / `36 66 07` decoded as 16-bit: wrong stack width, ±2 SP drift
per occurrence, and `InsnLen` (1 after the prefixes) re-executed the
prefixes on the RIP write.

**Fix.** The prefix scan is now the pure `Vm86DecodePrefixes()`
(`VmxExit.c` 2388) which records `OpSize32` for a 0x66 **anywhere** in the
run, including after a segment override. All four sites use it:
POPF (2600), pop-seg (2680), the `0x9C` PUSHF `OpSize32` parameter
(`EmulateVm86SoftwareInterrupt` 2163), and the VME gate at the PUSHF/F
dispatch (`if (!Vm86Vme || (B0 == 0x9C && OpSize32))`). `RawFirst` is gone
from the handler.

**KAT:** `KAT_VM86_POPF_PREFIX_ORDER` pins `2E 66 9D`, `36 66 07`,
`66 2E 9D` (same decode regardless of order), `2E 9D` (16-bit), and
`F3 66 6F` (rep o32 OUTSD).

### H-2 — one TSS page and one GDT slot shared by every vCPU and three subsystems

**Verified, then fixed with per-CPU/per-purpose slots.**

What actually aliased at `d8641e2`:

- one `VMX_TSS_64` page was `HOST_TR_BASE` for every CPU (`Vmx.c:1078`),
  `GUEST_TR_BASE` for the initial guest state (`Vmx.c:1259`), the VM86 TR
  (`VmxWriteVm86Tr`), the S3 park/wake guests (`S3Resume.c:580/2155`) and
  the SIPI VM86 guest (`Sipi.c:5654`);
- the VME interrupt-redirection bitmap therefore lived in those same 32
  bytes for every vCPU and every subsystem.

Concurrency: the paths *can* overlap (an AP's SIPI VM86 guest and the BSP's
firmware thunk use different VMCSes on different CPUs; S3 parks APs but the
BSP wake guest still uses TR). Nothing writes the bitmap today, but the
aliasing is real and one write through the VM86 path would change every
vCPU's redirection decisions.

**Fix.** `VmxHostBuildGdtAndTss` now allocates one fixed block of
`2 slots/CPU * 0x80 bytes * 64 CPUs` = 4 pages (`VMX_TSS_SLOT_PAGES`), with
slot `2*Cpu` = host TR and `2*Cpu+1` = guest TR. Every slot is a valid
64-bit TSS with `IomapBase = 0x68`, so its VME bitmap
(`+0x48..+0x67`) is inside its own slot. `VmxHostTssForCpu()`
(`VmxHost.c` 833) is used by:

- `VMCS_HOST_TR_BASE` (`Vmx.c`, per CPU host slot);
- initial guest TR (`Vmx.c`, per CPU guest slot);
- `VmxWriteVm86Tr` (`VmxExit.c`, current CPU's guest slot);
- S3 park guest and S3 wake guest (`S3Resume.c`, that AP's/BSP's slot);
- SIPI VM86 guest (`Sipi.c`, that AP's slot).

The GDT's 0x18 TSS descriptor is still shared: on VM exit the processor
takes the TR **base** from `VMCS_HOST_TR_BASE` and only validates the
descriptor type from the GDT (SDM 26.2.2), so one descriptor plus a per-CPU
base is the architecturally supported split. This is documented at
`VmxHostTssForCpu`.

Static assertions pin the layout: `sizeof(VMX_TSS_64) <= 0x80`, the whole
block fits 4 pages, and `host=2*cpu/guest=2*cpu+1`. The arena budget
accounting was corrected from 70 to 74 infrastructure pages (the old count
also omitted the legacy PAE PDPT page), and `ARENA_BUDGET_ACCOUNTING`
still passes.

**Deferred (named):** real IST stacks for vectors 2/13/14. The audit's IST
concern is a consequence of C-1 (a guest-triggerable root #PF); C-1 is now
closed, and adding per-CPU IST stacks would change #PF/NMI delivery in root
on the Bochs rigs (which have no hardware IST coverage here). It remains a
defence-in-depth follow-up; the per-CPU TSS slots make room for it.

### H-3 — fabricated instruction lengths

**Verified for the names sites; the ReturnIp variant refuted.**

- `HandleStringIo` and five `HandleIoInstruction` sites substituted
  `InsnLen = 2` when the VMCS field was unreadable. A bare `6C/6E/EC/EE`
  (one byte) would then skip the following opcode.
- The CLTS/LMSW path substituted `InsnLen = 2` for a `0F 01 /r` form
  (3 bytes).
- **Refuted:** the value pushed as an emulated `INT n` return address is
  `Rip + InsnLen` with `InsnLen` from the local opcode decode (1 for
  INT3/INTO, 2 for INT imm8), where `Rip` already points past the prefixes.
  It never consumes the VMCS fallback. `IRET` and INT RIP writes are
  decode-derived too.

**Fix.** `VmxIoInsnLengthFromBytes()` (`VmxExit.c` 10965) decodes a real I/O
instruction (legacy/REX prefixes, E4-E7 with imm8, EC-EF, 6C-6F) and
`VmxIoInsnLengthOrZero()` (11014) uses the VMCS field when it is valid and
the decode as the fallback. All six fallbacks call it and return
`ExitActionHalt` with a named log line if even the decode fails — never a
guessed length. The CLTS/LMSW fallback is now the same named hard failure.

**KAT:** `KAT_IO_INSN_LENGTH_DECODE` (E4 60 = 2, EC = 1, 66 E5 imm8 = 3,
F3 6C = 2, 67 66 6F = 3, truncated E4 rejected, 0x90 rejected).

### H-3b — diagnostics/ratchets never reset across VMCS rebuild/VMXOFF/S3

**Verified.** `mPrevExitReason` was written only at the end of the exit
path; the log budgets and per-CPU ratchets (`mVm86SkipCount`,
`mVm86HaltCount`, `mGdtrLogged`, `mVm86MsrUnhandled`, `mDtOperandLogged`,
`mStringIoLogged`, `mParkedEventDrops[]`, `mCr3Reasserts[]`,
`mPdptSanitized[]`, `mBlockedArmDeferrals`, plus the fault-dump/RIP-sample
budgets) had no reset anywhere, and the VMCS is rebuilt at every launch,
including both S3 re-launches. `mEntryRepairUsed`/`mGuestFaultForced` were
reset only on a successful entry, not at rebuild.

**Fix.** `VmxExitResetDiagnostics(CpuIndex)` and
`VmxExitResetAllDiagnostics()` (`VmxExit.c` 12138/12172) clear every
per-CPU tracker and every file-scope log budget. They are called at the top
of `VmxSetupVmcsGuest` — the single funnel for the BSP cold boot, every AP
launch and both S3 re-launches — through `VmxHostGetRelocatedSymbol()`,
because the exit path runs from the relocated image and a direct call would
clear the original image's copies (a two-copy trap this tree has hit
before). CPU 0 resets all CPUs and the global budgets; APs reset only their
own slot, so concurrent AP launches cannot clobber the BSP's counters.
`mBlockedArmDeferrals` also became per-CPU (L-5), removing the unsynchronised
cross-CPU `++`.

**KAT:** `KAT_DIAG_RESET_SEMANTICS` dirties representative fields
(per-CPU ratchet, per-CPU log budget, previous-exit-reason, entry-failure
post/field, global budget) and checks the launch reset clears them.

---

## 3. MEDIUM

| id | verdict | action |
|---|---|---|
| M-1 | **verified** | `GetGuestBytes` wrote `*PfError` unconditionally; four call sites pass NULL, so every VM86 skip diagnostic zeroed the guest's INT 0 vector. Both stores are guarded and `Buffer == NULL` is rejected (`VmxExit.c` 4680). |
| M-2 | **verified accounting risk; already partly fixed in v48, extended** | The 172 KiB tables are still in `.rodata` and copied with the image (nothing changes that without a PCD gate; deliberately not gated — they are the boot gate). The hand-counted arena now has: compile-time asserts for the TSS block, the corrected 74-page infrastructure count (which was silently one page short: the legacy PAE PDPT was never counted; the +1 slack hid it), and the `ARENA_BUDGET_ACCOUNTING` KAT refuses launch if `PER_CPU/INFRA` lose their headroom. |
| M-3 | **verified** | `HandleStringIo` stepped RSI/RDI as 64-bit. The address-size mask (`StringIoCountMask`, already correct for RCX) is now applied to the index too; `StringIoStepIndex()` (`VmxExit.c` 11053) is the pure wrapper. KAT `KAT_STRING_IO_INDEX_WRAP` pins 16-bit `0xFFFF+1 -> 0`, 16-bit `0xFFFF+2 -> 1`, 32-bit `0xFFFFFFFF+4 -> 3`, 64-bit wrap and the in-range case. |
| M-4 | **verified latent** | `S3WakeBuildPage` now refuses to build the page unless `TemplateSize == S3_WAKE_CTX_OFF + 8` (the assembler's own end marker against the C patch offsets), plus three `STATIC_ASSERT`s that the stack/entry/context fields cannot overlap each other or the initial stack top. |
| M-5 | **refuted — legal C, not a defect** | `mKatMsrBitmap` is still declared twice at file scope (4148/4796); C11 6.9.2p2 allows the repeated internal-linkage declaration, the second carries the alignment, and both KATs `SetMem` it before use. No change (the audit itself withdrew the build-break claim). |
| M-6 | **verified** | `SipiVectorPageIsLowRam()` (`VmxExit.c` 8483) requires the whole 4 KiB vector page to be inside `0x00000-0x9FFFF`. Both dispatch sites (sender-side INIT claim and the reason-4 SIPI path) refuse with a named ERROR line and park the AP instead of calling `SipiEmulateAndLaunch`. Measured OS vectors 0x01 and 0x87 are accepted; 0xA0+ is refused. KAT `KAT_SIPI_VECTOR_RANGE`. |

---

## 4. LOW

| id | verdict | action |
|---|---|---|
| L-1 | **verified, deferred** | `VmxHostRead/WriteGuestPhysical` are still bounded only by 64 GiB, not by "is this frame RAM". A full RAM predicate would have to come from the boot-time UEFI map, which is stale for the S3 wake guest (OS-owned resume pages), so using it here would refuse legitimate post-resume accesses. C-1's window check removes the guest-reachable MMIO variant from the VM86 paths; the long-mode software-walker variant (a guest PTE aimed at 0xFEE00000) remains a documented hardening item, not a regression. |
| L-2 | **verified** | Out-of-range *physical* address now returns `EFI_NO_MAPPING` (→ guest #PF with the walker's error code) from both root accessors; `EFI_INVALID_PARAMETER` is reserved for a null buffer/zero length (→ #GP). |
| L-3 | **fixed** | Folded into `VmxExitResetAllDiagnostics` (H-3b). |
| L-4 | **refuted for the shipped configuration** | `SipiReadDword`/`SipiReadByte`/`SipiWriteByte` and `SipiIsHostAddrSafe` are inside `#if !SSE42HV_SIPI_VM86` (`Sipi.c:296`); the shipped build has `SSE42HV_SIPI_VM86=1`, so there are no shipped callers. The interpreter build keeps the `0xFFFFFFFF - size + 1` overflow guard the audit names. |
| L-5 | **fixed** | `mBlockedArmDeferrals` is now per-CPU (`VmxExit.c` 12108) and resets with the CPU's diagnostics. |
| L-6 | **partly fixed** | Added `STATIC_ASSERT(ARRAY_SIZE(mPcmpxstrKat) == PCMPXSTR_KAT_COUNT)` and the same for the SSE4.1 table (a short initializer would otherwise zero-fill into trivially-passing rows). The "160 `Kat*()` functions vs 53 enum ids" part remains a documentation/enumeration gap: the 1:1 runner registration is checked out-of-tree by `tools/kat_registration.py` (clean: 124 definitions, 124 unique calls, no ghost/duplicate) and is not enforceable in C without generating the runner. Named, not silently accepted. |
| L-7 | **confirmed dead; fixed** | `AsmVmfunc` has no callers; the MS x64 file used `%edi` (SysV) instead of `%ecx`. `VmxAsm_ms.S` now uses `%ecx`, with a comment naming the ABI difference; the SysV file was already correct. |
| L-8 | **refuted** | The arena is still capped at `0xFFFFFFFF` (`VmxHost.c`, `ArenaPhys = 0xFFFFFFFF`), so `Pml4Phys` cannot exceed 32 bits and the park stub's `movl %eax, %cr3` is safe. The coupling comment is intact. |

---

## 5. Refuted prior findings — re-verified, still refuted

1. **Relocated image/arena truncation above 2 GiB** — not a defect.
   `AllocateMaxAddress` at `VMX_HOST_PHYSICAL_LIMIT-1`, 64-bit relocation
   delta in `PeCoffApplyRelocations`, arena explicitly capped at
   `0xFFFFFFFF`. The fix adds 4 arena pages and stays under the cap.
2. **S3 wake-stub ABI `%rdi` vs `%rcx`** — not a defect; the stub writes the
   context pointer to `%rcx` and mirrors into `%rdi` (`S3Resume.c`), untouched
   this round (the only S3 stub change is the M-4 layout assertion).
3. **`AsmVmfunc` reads `%edi`** — was present; now fixed under L-7 and still
   has no caller.
4. **`GetGuestBytes` NULL `PfError`** — runtime-only on the four NULL sites
   and manifested as an IVT[0] overwrite, not an immediate crash. Fixed under
   M-1.
5. **Duplicate `mKatMsrBitmap` cannot compile** — wrong; legal C. Verified
   still present and unchanged (M-5).
6. **Relocated `Pml4Phys` truncation at `S3Resume.c`** — not reachable; see
   L-8. Unchanged.
7. **CPUID advertising AES/PCLMUL/MOVBE/RDRAND** — still the opposite:
   `Cpuid.c` deliberately does not advertise what the emulator cannot
   architecturally support. Untouched.

## 6. Accepted design constraints — not touched

- **I-1** identity map U/S=1 below 4 GiB with the N9 acceptance comment:
  unchanged (`VmxHost.c` N9 block intact). C-1 adds a predicate *above* that
  policy; it does not change the page tables.
- **I-2** no EPT, no VPID, no unrestricted guest, 36-bit physical limit:
  unchanged.
- **I-3** `PcdSse42HvVm86GpHalt|FALSE` / halt-on-unhandled-exit FALSE: the
  shipped policy is still skip-and-resume. Every new refusal path returns
  FALSE into that existing skip path; nothing halts in root.
- **I-4** the SIPI software interpreter is still compiled out
  (`SSE42HV_SIPI_VM86=1`).
- **I-5** `Vm86ShadowGdtrBase/IdtrBase` virtualization: unchanged
  architecturally; the diagnostic read of the shadow GDT is now a checked,
  low-RAM-only read.

---

## 7. Evidence

### Builds (CLANGPDB RELEASE, private package, 0 warnings each)

| profile | bytes | sha256 | wall |
|---|---|---|---|
| diag (`0x7`) | 544,992 | `F4AEB07AE61E8DDBCFC2D9F252F7EE61FB13FC079FD87B3CD9138C9CD5AA244D` | 65.8 s |
| lin (`0x6`) | 543,296 | `E996A210B64E2F1AFB28DAE9E0751CB416F1AF9B7E4F7DF5FF7B88C660CBD89F` | 73.6 s |
| x2 (`0x6`) | 543,296 | `E094DF77D0762F7617D14B16E0AA32BCB301DBC6F64D8EA9587DA5FD3A780ECC` | 69.1 s |
| s3test (`0x7`) | 544,992 | `D9097C2A92B5175DBAA4C6B9EC5E0B9E312B6E0F0CF92E6A2D0C40B064DA1534` | 72.5 s |
| prod (`0x6`) | 543,296 | `EE8292B53E650742A775D581F64EA4F2059CB8D8130DA7AB544A5FEDDAB0CD46` | 76.6 s |

Containers were repacked from the hash-verified v50/v51 containers (kernel
`328E60C8…285F`, 34,698,240 B) with the new EFI; every run recorded
`container_unchanged=True` (and `disk_unchanged=True` for Clover).

| container | bytes | sha256 |
|---|---|---|
| `lb_v52_kat.bin` | 35,243,248 | `2041AD5D8DF71B06AB68FA9AD4881E71A1D2D2128BC3F68FB8E7A3A630C7AA15` |
| `lb_v52_lin.bin` | 35,241,552 | `17DEB1D51F5DF37379CF3697536DC7B65125BB582B366FE0FA26C63F870B276B` |
| `lb_v52_x2.bin` | 35,241,552 | `5A36DC9A8702692081393A0926D2191F1CA24C99E8DF8C5FDDAD1E5C30FBEDD9` |
| `lb_v52_s3.bin` | 35,245,261 | `A73DDBCFF53A2EADCA2BC5011FD347E71484F8E40D3B94D144ED27E406A21456` |
| `lb_v52_win.bin` | 543,296 | `EE8292B53E650742A775D581F64EA4F2059CB8D8130DA7AB544A5FEDDAB0CD46` (prod EFI copy) |

### Linux rigs (pool `v52i`, MaxWorkers 2, all exit 0, all container unchanged)

| tag | rig | result |
|---|---|---|
| `v52i_kat` | OVMF 2-CPU diag | KAT **161/0**; `smp: … 2 CPUs`; `/init`; 74,000 exits; 13.06 s |
| `v52i_lin` | OVMF 2-CPU lin | 2 CPUs; `/init`; 11.83 s |
| `v52i_x2` | OVMF 2-CPU x2 | `MADT-REWRITE: ARMED profile=x2apic linux_drop_ioapic=1`; 2 CPUs; `/init`; 12.22 s |
| `v52i_clov` | Clover 2-CPU `/init` | KAT **161/0**; `smp: … 2 CPUs`; `/init`; `cpu1/online = [1`; 144,000 exits; 18.89 s |
| `v52i_s3c2` | Clover 2-CPU S3 | KAT **161/0**; `S3 entry: 1/1 AP(s) parked`; `cpu1/online = [1`; `CPU1 is up`; `S3INIT: WAKE-OK (suspend returned 0x3)`; 146,000 exits; 21.36 s |
| `v52i_s3c1` | Clover 1-CPU S3 | KAT **161/0**; `smp: … 1 CPU`; `cpu1/online = <missing>`; `S3INIT: WAKE-OK`; 164,000 exits; 23.32 s |

All six: 0 VM-entry failures, 0 triple faults, 0 kernel panics, 0 resets,
`run_init=1`. (The diag/s3 profiles print their own MSR-UNKNOWN-GP / EXC#
diagnostics for guest behaviour — a guest #UD dump is not a driver exception;
the Windows prod counts below are the strict ones.)

### Windows (shipping prod image `EE8292…CD46`, 2 vCPU, both media volatile)

| tag | media | result |
|---|---|---|
| `v52j_shell` | `winpe_m2_pristine.img` `55FD134B…84AD` | exit 0, wall 1500.2 s (budget); `crash_verdict=CLEAN`; 687 frame writes / 123 distinct / 31 stored; last frame is the WinPE prompt `X:\Windows\System32>` after `wpeinit`; media hash before = after = `55FD134B05B36B58EFBD92AEE5C46884C8DD545551E5238DB83AAE0AAB7884AD`; container unchanged |
| `v52j_kd` | `winpe_m2_kd.img` `DDC70CE8…5F13` | kd_ack probe: kernel base `0xFFFFF801E8800000`, `KiBugCheckData` = 0 read twice, CR4 `0x6E8`; exit 3 is the known wrapper `RESULT.json` OOM (all evidence intact); media before = after |
| `v52k_kd` | `winpe_m2_kd.img` `DDC70CE8…5F13` | **cpuprobe** (kernel-authoritative): `KeNumberProcessors=2 Group0=2 KeMaximumProcessors=2`; `KeActiveProcessors (KAFFINITY_EX) Count=1 Size=32 bitmap0=0x3`; cpu0/cpu1 PRCB number 0/1, `idleHalt=1`, clkInt 17364/17364; `KiBugCheckData code=0x0`; `VERDICT: installed=2 online_bitmap0=0x3`; exit 3 = same known wrapper OOM, media hash before = after = `DDC70CE8…5F13`, container unchanged |

Windows com2 counts (both arms, 18,560 B each): `0 MSR-UNKNOWN-GP`,
`0 Deliver NMI`, `0 EXC#`; `0 VM86: rejected`. The Bochs log of the KD arm
carries 3 `[APIC1] Deliver NMI` lines, identical to the accepted
v49c/v50/v51 KD arms (com2 count is 0). `NUMBER_OF_PROCESSORS` is not echoed
on the shell console because the Bochs key injector reads `key_<tag>.txt`
once at startup (rig limitation, same as v51); the kernel's
`KeNumberProcessors=2` is the authoritative processor evidence.

### New KATs (runtime, all PASS in `v52g_kat`)

`VM86_WINDOW_POLICY`, `VM86_POPF_PREFIX_ORDER`, `IO_INSN_LENGTH_DECODE`,
`STRING_IO_INDEX_WRAP`, `SIPI_VECTOR_RANGE`, `DIAG_RESET_SEMANTICS`.
Measured total 161 = v51's 155 + 6.

### Provenance note

The build script `tools\build_v52.ps1` and the rig specs live in the
workspace (untracked), the established pattern for this project; the driver
sources and the doc above are in the `v52-audit` worktree.
