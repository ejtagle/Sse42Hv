# V30 audit fixes (A-H)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Status: committed on `v30-fixes` (merge of `cr-state` + the fixes), all three
rigs green, KAT 111/0. Branch tip and evidence below.

Base: `8798c5d` (master). `cr-state` (`3f0048d`, FS/GS/KERNEL_GS_BASE RDMSR
fix + 0xD1 diagnostics) is merged first; the V30 changes are applied on top and
the two overlaps (CR8 access handling, `VmxExitDispatch` tail) were hand-audited
- see "Merge notes".

## Per item

| # | verdict | change | commit |
|---|---|---|---|
| A | fixed (confirmed) | leaf A/D set only after the permission checks; write preflight is A/D-free | `4b50fef` |
| B | fixed (confirmed) | partial XRSTOR keeps the emulated XMM image | `4b50fef` |
| C | fixed (hazard is real; the audit's named mechanism is not) | save/restore the guest's physical CR8 around the exit handler | `4b50fef` |
| D | fixed (confirmed duplicate) | one `VmxPrepareGuestEntryMode` per exit | `4b50fef` |
| E | fixed (reachable with 5 prefixes) | 14-prefix cap + 15-byte limit | `4b50fef` |
| F | documented + bounded diagnostic | single write-back invariant; a literal equality assertion would be wrong | `4b50fef` |
| G | fixed | SplitMix64 mix for the DRBG contention fallback | `4b50fef` |
| H | documentation only | xAPIC-MMIO blind-spot comment rewritten precisely | `4b50fef` |

### A - PTE_A before the permission checks (GuestMemory.c)

The walker called `UpdateEntryBits(..., PTE_A)` for every level before the
`Leaf:` permission checks, so a translation that faulted on U/S, R/W or NX still
claimed the access; `GuestMemoryTransferLinear`'s multi-page write preflight had
the same effect (plus D) on pages the transfer never wrote.  A is now set on
non-leaf directory entries during the walk and on the leaf only after all
permission checks pass, as `A | (write ? D : 0)`.  The preflight walks with
`UpdateAd = FALSE`, so a later-page fault leaves no A/D behind anywhere.

Verified with a host-side harness that drives the real walker against a
synthetic 4-level page table (`tmp/test_guestmem.c`): the pre-fix walker fails
both checks (leaf A set on a permission fault; A|D left on a page whose
preflight only probed it), the fixed walker passes.  The same cases are pinned
on target as KATs `GUESTMEM_AD_READ`, `GUESTMEM_NO_A_ON_FAULT`,
`GUESTMEM_PREFLIGHT_NO_AD`.

### B - Partial XRSTOR clobbers emulated XMM (Xsave.c)

`XsaveApplyLegacy` FXSAVEd the live hardware XMM registers and copied them back
into `gGuestCurrent->Xmm[]`, so an `XRSTOR` with RFBM = x87 only silently
overwrote all sixteen emulated XMM registers.  The authoritative software image
(`X86GetXmm`) is now overlaid into the FXSAVE buffer immediately after
`AsmFxSave`, before the restore mask is applied - the same overlay
`XsaveBuildLegacy` already performs in the XSAVE direction, so save and restore
now agree.  KAT `XSAVE_XRSTOR_PARTIAL_XMM` installs deliberately different
hardware and emulated patterns and requires all sixteen emulated registers
unchanged.

### C - Physical CR8 shared between root and non-root (VmxExit.c)

CR8 is not in the VMCS guest-state area and this CPU class has no TPR shadow, so
root and non-root share one physical CR8 (and CR8 aliases the xAPIC TPR at LAPIC
offset 0x80).  The exit path now saves the guest's CR8 at dispatch entry and
restores it as the last architectural write before returning to the trampoline;
`HandleCrAccess`'s CR8 write/read path keeps the shadow in step, so arming CR8
exiting later cannot fight the restore.

The audit's named mechanism - a root-mode UEFI service raising TPL/CR8 - is
**not** how this firmware changes CR8: EDK2 DxeCore implements TPL with
interrupt enable/disable (`MdeModulePkg/Core/Dxe/Event/Tpl.c`, `CoreRaiseTpl` ->
`gCpu->DisableInterrupt`), never with CR8/TPR.  What is real is the shared
register itself: any root code that writes CR8 or the MMIO TPR alias leaks into
the guest.  The fix is cheap and closes the class.  CR8-load/store exiting is
*not* armed and must not be armed without TPR shadow/virtual-APIC, so no
behaviour change is introduced there.

### D - Redundant VmxPrepareGuestEntryMode per exit

Confirmed: the C dispatcher called it and `VmxExitAsm.S` called it again after
the dispatcher returned.  The asm call is removed; the C call's failure still
becomes `ExitActionHalt` (the trampoline's old `test %eax,%eax` semantics).
Nothing between the two calls changed any input (write-back, entry-info clear,
FPU restore).  Per exit the removal is 2 VMREADs (`GUEST_CR0`, entry controls)
plus ~5 stores.  Measurement: an OVMF `/init` boot performs ~12 000 exits
(6 heartbeats of 2000), i.e. ~24 000 VMREADs saved over the whole boot; the
wall-clock effect is far below this rig's run-to-run variance (the *same*
baseline build/container measured 100.0 s in the V26-1 block and 81.5 s here).
The heartbeat cadence itself is unchanged (same 2000-exit period; same guest
work).

### E - Legacy prefix cap (Emulator.c)

The decoder stopped after 4 legacy prefixes, so a legal 5-prefix encoding of an
emulated instruction was mis-parsed (the fifth prefix consumed as the opcode)
and the guest received a #UD for an instruction real hardware executes.  The
cap is now 14 prefix bytes; the decode scratch area is larger than the 15-byte
architectural limit so a pathological decode cannot read past it, and any decode
whose length exceeds 15 bytes is rejected instead of emulated.  Reachability is
real: the #UD intercept feeds arbitrary guest bytes to the decoder, so any
5-prefix encoding reaches it.  KATs `DECODE_REDUNDANT_PREFIXES` (5x 66 +
PCMPEQQ executes and produces the right XMM result) and
`DECODE_OVERLONG_REJECTED` (18-byte encoding rejected, RIP not retired).

### F - VmxExitDispatch write-back centralisation

Documented the invariant at the write-back: `OrigRip/OrigRflags/OrigRsp` are the
single source of truth, this block is the only writer of the three VMCS fields
on the resume path, and a handler that VMWRITEs them must mirror the value into
the shadow or its write is discarded.  A literal "VMCS == Orig*" assertion would
be **wrong** - updating only the shadow is the documented contract, and the
default/CPUID/XSETBV failure paths rely on exactly that disagreement - so the
diagnostic added is the sound one: sampled (first 512 exits per CPU, then 1 in
4096), it reports a VMCS field that *changed since exit entry* and still differs
from the shadow, i.e. a direct write the write-back is about to discard.  No
diagnostics fired on any of the three rigs.

### G - PrngNext TSC fallback (EmulatorCrypto.c)

The DRBG lock-contention fallback returned raw `AsmReadTsc()`; it now returns
`SplitMix64(TSC ^ (per-CPU sequence << 32) ^ cpu)`.  Still a pure computation:
no lock, no firmware call, no recursion.  Cosmetic; no functional risk.

### H - xAPIC MMIO blind spot (Msr.c, documentation only)

Rewrote the comment to state precisely what the default profile
(`PcdSse42HvForceX2ApicPlatform = FALSE`) relies on: the guest's ICR store is an
untrapped MMIO write to the physical xAPIC, so the hypervisor never sees the
INIT/SIPI and cannot withhold or redirect it; hardware delivers them, the
mandatory reason-3 INIT exit still reaches `HandleInit`, and a SIPI delivered to
a processor in `WAIT_FOR_SIPI` is exit reason 4, so `HandleSipi` still runs for
CPUs this driver parked.  What is lost is only sender-side ownership of the ICR
write, which the x2APIC profile gets from the trapped MSR 0x830.  Documented as
an accepted limitation of the default profile; no code change.

## KATs

105 -> 111 (all pre-existing vectors unchanged and still passing):

| KAT | pins |
|---|---|
| `XSAVE_XRSTOR_PARTIAL_XMM` | RFBM=x87 XRSTOR leaves all 16 emulated XMM registers untouched |
| `DECODE_REDUNDANT_PREFIXES` | five 66 prefixes + PCMPEQQ executes correctly |
| `DECODE_OVERLONG_REJECTED` | an 18-byte encoding returns EFI_UNSUPPORTED, RIP not retired |
| `GUESTMEM_AD_READ` | successful read sets leaf A (not D); successful write sets A|D |
| `GUESTMEM_NO_A_ON_FAULT` | permission fault leaves the leaf A/D clear, #PF error 0x3 |
| `GUESTMEM_PREFLIGHT_NO_AD` | multi-page write whose later page faults leaves the earlier page A/D clear |

## KAT hygiene

`XSAVE_XRSTOR_PARTIAL_XMM` initially built its synthetic FXSAVE image from a
zeroed buffer, which tripped EDK2's `AsmFxRestore` marker assertion
(`X86FxRestore.c(37)`: the last four bytes of an `IA32_FX_BUFFER` must be
`0xAA5555AA`) once per boot.  The synthetic image is now derived from the real
`AsmFxSave` output, so the marker is present and no assertion is printed;
re-verified on all three rigs (`ASSERT` count 0 in every COM2 log).  Commit
`1a750d0`.

## Build

Private package `edkenv\edk2\Sse42HvV30` (shared `Sse42Hv` package never
written); `tools\build_v30.ps1 -Target RELEASE -Profile lin|prod`, CLANGPDB,
0 warnings.

| artifact | size | sha256 |
|---|---|---|
| `bochstest\Sse42HvDxe_v30lin.efi` (Linux rig) | 317,888 B | `509DEBA04C2612866DF150924250B510A35B38F17FA52DA65B69029D1F4B43D5` |
| `bochstest\Sse42HvDxe_v30prod.efi` (Windows) | 317,888 B | `4F8F3BF2DD4423C6C488122CFDF836F06DD3E905F1184C929BC86D0BBA081EC0` |
| `bochstest\lb_v30.bin` (normal boot) | 35,016,144 B | `EFB6ADCA438045614574D639E96DAE74F8E43F4156FC511F2A3F311097EE011B` |
| `bochstest\lb_v30s3.bin` (S3) | 35,018,157 B | `45FD96C447613167AAEA9EBC5F3568CF71BEDBB02B59DC03B2DAE6B6B7A6BFA2` |
| `bochstest\lb_v30win.bin` (WinPE) | 317,904 B | `2F5847CB364715D93EC1B5012BDB59F0700D0629090D7F62DF6EB97549D1FAE7` |

Containers repacked from `lb_xcr0.bin` / `lb_xcr0s3.bin` / `lb_xcr0win.bin`
with `tools\repack_container.py`; kernel and initrd bytes unchanged (only the
driver blob differs).

## Rig verification (private runner `bochstest\run_v30.ps1`)

| rig | wall | result |
|---|---|---|
| OVMF 2 CPU `/init` | 83.4 s | KAT **111/0**, detected 2 CPUs, `S3 ARMED`, VM-entry failure 0, triple fault 0, resets 0, panic 0 |
| Clover 2 CPU `/init` | 116.4 s | KAT **111/0**, `S3 ARMED`, `check_CR0` 0, gate flood 0, resets 0, panic 0; CPU1 SIPI launched |
| Clover 1 CPU S3 | 180.2 s | **`S3INIT: WAKE-OK`** (entry/writing/WAKE-OK = 1/1/1, FAIL 0), KAT **111/0**, `S3 ARMED`, resets 0, `suspend to ram` 1, `S3 resume, waking vector` 1 |
| OVMF 2 CPU `/init` (v26-1 baseline artifacts, D A/B) | 83.5 s | KAT 105/0, same markers - wall delta is inside run-to-run noise (see D) |

All three V30 runs show `V30-F=0`, `SLOT MISMATCH=0`, `CR8 EXIT=0`, `ASSERT=0`,
`FATAL=0`, `PANIC=0` in COM2.  COM2 log sha256:
`0673E0C8…` (OVMF), `A9AF3A7E…` (Clover), `FDE494B3…` (S3).  Bochs reports
`exit -1` in the three V30 runs because the runner kills it at the stop marker
(`budgetState = marker-stop-within-budget`), which is the runner's designed
behaviour.  Artefacts: `symbols\kd\v30_v30ovmf`, `v30_v30clover`,
`v30_v30s3c1`, `v30_v30base`, summary in `symbols\kd\v30_block\SUMMARY.txt`.

## Merge notes (cr-state + v30)

* `Msr.c` auto-merged; `cr-state`'s RDMSR read-through is untouched by V30.
* `VmxExit.c` had one textual conflict at the dispatcher tail
  (`VmxWriteCr8(...)` vs `mInFlightGuest[...] = NULL`), resolved by keeping both
  in order: FPU restore, CR8 restore, in-flight-slot clear.  Both hunks are
  independent.
* Hand-audited overlap: `cr-state`'s CR3 trace sits before V30's CR8 branch in
  `HandleCrAccess` (no interaction); `cr-state`'s slot publish is before V30's
  CR8/write-back snapshots (same independent ordering); `cr-state`'s
  `VmxFlightProbe` explicitly watches for a CR8 exit and V30 keeps
  `mGuestCr8` in step in case one ever appears.

## Windows (KD)

One attempt, on the free rig after `cr-state-bug` handed it over:
`bochstest\d1_run.ps1 -Tag v30win -Seconds 1000 -Container lb_v30win.bin`
(KD-on WinPE media `tmp\kd\winpe_usb4.img`, firmware `OVMFW.fd`, KD client
`tools\kd_ack.py` on `\\.\pipe\kdcom1`).  Driver in that run was the
`lb_v30win.bin` of the immediately preceding build (`Sse42HvDxe_v30prod.efi`
sha256 `1C692C3A…`, i.e. this branch with the KAT FXSAVE-marker hygiene commit
still pending; that commit only changes a KAT-internal buffer, no guest
behaviour).  Wall 1008.8 s, budget exhausted by the runner, Bochs killed by it.

* KD attached and probed at 319.4 s (`KiBugCheckData = [0,0,0,0,0]`, MZ header
  readable, `Cr3=0x1AD000`, `Cr0=0x80050033`), so the driver was live
  (`com2_w_v30win.out` shows `KAT summary: 111 passed, 0 failed`).
* **No `0xD1`.**  At **457.3 s**, after 146 000 VM exits, the guest bugchecked
  **0x1E (KMODE_EXCEPTION_NOT_HANDLED)**:
  `KiBugCheckData = [0x1E, 0xFFFFFFFFC00000FF, 0xFFFFF8078549A96F, 0, 0]`.
  `p2` resolves to `ntoskrnl!RtlRaiseStatus+0x4F`; the stack shows
  `KiDispatchException+0xBAD -> KeBugCheckEx`, i.e. a kernel exception raised
  by `RtlRaiseStatus` that found no handler.  `p1 = 0xC00000FF` is not a
  plausible NTSTATUS for that call (same "impossible low byte 0xFF" shape as
  the `0xD1`'s `p2 = 0xFF`), so this is best read as the same guest-state
  corruption class, not as a v30 regression: none of A-H writes guest GPRs or
  exception state, and the driver-side diagnostics were silent
  (`V30-F=0`, `SLOT MISMATCH=0`, `CR8 EXIT=0`, no flight dump - the bugcheck
  path produced no I/O exit).
* This is one intermittent attempt: it neither confirms nor refutes a `0xD1`
  improvement, and it shows the merged tree still has an intermittent
  Windows-side failure.  A controlled A/B (baseline vs merged, repeated runs on
  the same media) is the next step; the flight recorder is already in place.
  Artefacts: `symbols\kd\v30win` (`RUN.txt`, `kdclient\BUGCHECK.txt`,
  `kdclient\VERDICT.txt`, `com2_w_v30win.out`, VGA frames).
