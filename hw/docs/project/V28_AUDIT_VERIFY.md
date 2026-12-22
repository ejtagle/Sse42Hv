# V28 audit: adjudication and fixes

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Status: complete on branch `v28-verify` (head `428bd7e`), based on `master`
`1a750d0`.  Four private Linux rigs green, KAT 113/0.  Branch/worktree:
`work\Sse42HvDxe-v28`; private package `edkenv\edk2\Sse42HvV28`.

## Per-item verdicts

| # | claim | verdict | change |
|---|---|---|---|
| 1 | `CPUID.1:ECX[21]` (x2APIC) causes the Windows 0x5C | **REFUTED** | none |
| 2 | `S3BuildParkSlots` packs several AP slots into one page | **verified, latent** (3+ CPUs only) | one 4 KiB SIPI page per AP |
| 3 | dedicated EFER controls and the EFER MSR-load list are both active | **latent**: not active on this CPU class, but the code arms both when the controls exist | never request the dedicated trio |
| 4 | `SipiPark`/`WaitForSipi` published after `Sse42HvApSelfStart` starts the AP | **latent ordering hazard** (bit 8 = 1 here) | publish pre-launch + preserve across `ZeroMem` |
| 5 | `CPUID.80000008H` passes a host MAXPHYADDR > 36 | **real, latent**; the "Bochs reports > 36" half is **wrong** (Bochs is built 32-bit) | clamp EAX[7:0] to 36 + KAT |
| 6 | `HandleMsrWrite` consults `MsrBitmapReadBit` | **verified**; behaviourally latent because both bitmap halves are programmed identically | write-half getter + KAT |
| 7a | `S3_WB_CR4` omits `CR4_OSFXSR` | **real, latent** (same class as the AP bring-up bug) | add `OSFXSR\|OSXMMEXCPT` |
| 7b | `VmxSanitizeLegacyPdpt` does not mask `Cr3` to 32 bits | **verified** (hygiene) | mask to 32 bits |
| V28-1 | `MadtX2Apic.c:270/:346` SDT-length underflow | **half real**: `:270` fixed; `:346` was already guarded at `:341` | length bound at `AcpiLocateTable` |
| V28-2 | flight-recorder probe indexes `mInFlightGuest[CpuIndex]` vs pointer `SlotIdx` | **verified** | probe uses `SlotIdx` |
| low | XSAVE full-area access over-approximates the fault footprint | **REFUTED** at page granularity | none |
| low | over-long encoding raises `#UD`, SDM says `#GP` | **verified** | pending `#GP` + KAT update |
| low | entry-failure retry can drop an armed type-3/6 event | **REFUTED** (synchronous; RIP not advanced; re-executes) | none |
| low | KAT fail paths leak the CPL override | **REFUTED** (all four set/clear pairs clear before any conditional return) | none |
| low | stale `KERNEL_GS_BASE` comments | **verified** | comments corrected |

## Detail and evidence

### 1 - x2APIC capability bit (REFUTED)

`Cpuid.c:436` sets `CPUID_FEATURE_X2APIC` **unconditionally** (not gated on
`ApicX2ApicPlatformLocked()`), and has been while Windows boots past HAL init
into user mode.  x2APIC is a capability, not a platform claim: the HAL's model
comes from the MADT plus `IA32_APIC_BASE[10]`.  The 0x5C was fixed by the
platform change - default profile keeps the firmware's type-0 MADT entries
(`MadtX2Apic.c:611`, `:791`) and `ApicLockX2ApicPlatform()` leaves
`APIC_BASE[10] = 0` unless `PcdSse42HvForceX2ApicPlatform`
(`Apic.c:473-475`).  Hiding ECX[21] would break the Linux x2APIC profile, which
enables x2APIC only after seeing the bit.  No change.

### 2 - park slots (verified, latent)

`S3Resume.c` allocated one page and placed slot `i` at
`LowPage + (i-1)*0x200`, while the SIPI vector is `page >> 12` and every AP
starts at offset 0.  With 3+ CPUs every AP entered AP1's slot and
`VMPTRLD`/`VMLAUNCH`ed AP1's park VMCS; the 2-CPU rigs have one AP and cannot
show it.  Each AP now gets its own reserved, identity-mapped, SIPI-reachable
4 KiB page (`S3Resume.c:2375-2455`, slot at page base `:2545`); `PageOut` is the
first page (0 with no APs).  The 256-byte slot layout is unchanged.

### 3 - EFER (latent; both mechanisms would be armed together)

`VmxSetupVmcsControls` requested `VM_ENTRY_LOAD_IA32_EFER` /
`VM_EXIT_SAVE+LOAD_IA32_EFER` and also called `VmxEnableEferMsrLists`, which
puts IA32_EFER in the entry/exit MSR-load lists.  SDM Vol. 3C 26.4 makes that
combination invalid (VM-entry reason 34).  The old code cleared the trio only
after a VMCS-field probe; had the fields existed, both would stay armed.

Determined for this CPU class from the rig logs: the probe never printed its
success line (Bochs COM2 has `VMX: EFER via MSR-load lists` but no
`guest/host IA32_EFER switching enabled`; the failure line is DEBUG_WARN and is
filtered at `0x80400040`), i.e. the tree ran **list-only by accident**.  Fix:
never request the trio; the lists are the only EFER path (`Vmx.c:2180-2235`),
and `Internal.h` comments were corrected.  No behavioural change on the rigs.

### 4 - park-state publication order (latent)

`Sse42HvApSelfStart` published `SelfStarted`/`SelfStartVector` before
INIT-SIPI-SIPI but `SipiPark`/`WaitForSipi` only after the AP had already been
launched (DxeMain, after the call returned).  An AP can take the latched
self-start INIT as its first VM exit and `HandleInit` classifies it from those
flags, so they are now published in the same pre-launch block
(`S3Resume.c:882-883`) and preserved across `VmxInitializeForCpu`'s `ZeroMem`
(`Vmx.c:1172-1183`).  Latent here: IA32_VMX_MISC bit 8 is 1 on the rig (and on
an E8400), and the generic INIT path happened to produce the same state.

### 5 - MAXPHYADDR (real, latent; the Bochs premise is wrong)

`CpuidHandle` passed leaf 0x80000008 through from the host, while the identity
map (`VmxHost.c: VMX_HOST_PHYSICAL_LIMIT = 1 << 36`) and the walker
(`GuestMemory.c PhysicalMask`, 36-bit default) cannot represent more.
`CpuidClampMaxPhyaddr()` (`Cpuid.c:300`) clamps EAX[7:0] to 36 (narrower host
values pass through; EAX[15:8] untouched) and is applied after the switch
(`:763`) so an unimplemented extended leaf stays zero.

Measured counter-evidence to the claim: this Bochs is built with
`BX_PHY_ADDRESS_LONG 0`, so CPUID.80000008H reports **32** bits here.  The
mismatch needs a 40/52-bit host or a 64-bit-address Bochs build; hence latent.

### 6 - WRMSR bitmap half (verified)

`HandleMsrWrite`'s fallback used `MsrBitmapReadBit()` - the READ half - even
though the exit was caused by the WRITE half.  The halves are programmed
identically by `MsrBitmapSetup` today, so it is invisible; a future
read-passthrough/write-trap MSR would be forwarded to the host MSR.
`MsrBitmapTrapsOnWrite()` (`Msr.c:340`) reads offsets 2048/3072; the handler
uses it (`Msr.c:1866`).  STAR/LSTAR/FMASK/KERNEL_GS_BASE are in
`mInterceptMsrs[]` and never reach this fallback, so their passthrough
reasoning is unaffected.

### 7 - S3 wake CR4 and PAE CR3

* `S3WakeChainPublish` built `S3_WB_CR4` from `CR4_FIXED0|PAE`, without
  `OSFXSR`.  The 64-bit wake stage is compiled C and the VM-exit trampoline
  spills XMM with `MOVDQU`; both are `#UD` without `OSFXSR`.  It is the same
  defect class that killed AP bring-up; the path only escaped because
  `HOST_CR4` in the preserved VMCS already had the bit before the first exit.
  Fixed at `S3Resume.c:1747-1748`.
* `VmxSanitizeLegacyPdpt` now masks `Cr3` to 32 bits before alignment and the
  RAM/MMIO range checks (`VmxExit.c:8180`); stale high bits could otherwise
  take the "not RAM" early return (unsanitized PDPT -> VM-entry reason 33) or
  alias a device.

### V28-1 - SDT length

`AcpiLocateTable` computed `Count = (Length - 36)/EntrySize` with no lower
bound; a table shorter than its header underflowed to a huge count.  Bound and
1 MiB cap added (`MadtX2Apic.c:270-281`).  `AcpiDumpSurface`'s `:346` use is
already guarded by `:341`, so that half of the claim is refuted.

### V28-2 - flight-recorder slot probe

`VmxExitDispatch` publishes `mInFlightGuest[SlotIdx]` from the trampoline
pointer, but `VmxFlightProbe` gated on `mInFlightGuest[CpuIndex]` (CPUID-derived).
The two are exactly the pair that can disagree, so the mismatch detector was
disabled in the failure case.  The probe now takes `SlotIdx` and indexes with it
(`VmxExit.c:8691`, call `:8828`), so `gGuestCurrent != Guest` is reported
regardless of index drift.

### Low batch

* **Over-long encoding**: Decode returned `EFI_UNSUPPORTED` (re-injected `#UD`)
  for >15 bytes; SDM Vol. 2A 2.3.11 says `#GP(0)`.  Now sets a pending `#GP` and
  returns `EFI_DEVICE_ERROR` (`Emulator.c:1067-1070`); KAT updated.
* **XSAVE fault footprint**: refuted at page granularity.  The 576-byte area is
  64-byte aligned, so a page crossing always falls on a 64-byte boundary and
  the XSAVE header (always accessed) occupies the second page; the defensive
  read adds no page.  What remains is a read-vs-write `#PF` error-code nuance on
  a faulting XSAVE destination, which a guest page-fault handler resolves on
  re-execution; not changed.
* **Entry-failure retry type 3/6**: refuted.  All type-3/6 injections leave
  guest RIP at the faulting instruction, so a cleared injection is re-raised by
  re-execution; only asynchronous type 0/2 can be lost, and those are re-queued
  (`VmxExit.c:9167-9200`).
* **KAT CPL override leak**: refuted.  The four `EmulatorSetTestCpl()` sites
  (`EmulatorKAT.c:1629/1770/1788/1817`) each call `EmulatorClearTestCpl()`
  before the first conditional return; there is no other override site.
* **KERNEL_GS_BASE comments**: corrected (`Msr.c:210-216, 558-579, 847-855`):
  `0xC0000103` is IA32_TSC_AUX; KERNEL_GS_BASE is intercepted and read live
  because SWAPGS changes the hardware MSR without a VM exit.

## Commits (branch `v28-verify`, base `1a750d0`)

| commit | content | files / blast radius |
|---|---|---|
| `ef2173e` | items 2, 4 (publication half), 7a | `S3Resume.c` |
| `51ddd29` | item 3 + item 4 (`ZeroMem` preserve) | `Vmx.c`, `Internal.h` |
| `34ffc88` | item 5 | `Cpuid.c`, `Emulator.h` |
| `033c57f` | item 6 + KERNEL_GS_BASE comments | `Msr.c`, `Msr.h` |
| `5d06f79` | item 7b + V28-2 | `VmxExit.c` |
| `d3638d0` | V28-1 | `MadtX2Apic.c` |
| `1ee16a1` | over-long `#GP` | `Emulator.c` |
| `8c65e85` | KATs: MAXPHYADDR, MSR write half, over-long `#GP` | `EmulatorKAT.c` |
| `428bd7e` | EDK2 `%a` format fix in the new park log line | `S3Resume.c` |

Total: 11 files, +450/-182.  The three behaviour fixes that touch guest-visible
state are item 5 (CPUID width, latent), item 6 (write-bitmap selection, latent)
and item 7a (wake CR4, latent); the rest are S3/park and diagnostic paths.

## Verification (final artifacts, 2026-12-01)

Private package `Sse42HvV28`, CLANGPDB RELEASE, 0 warnings.

| rig | wall | result |
|---|---|---|
| OVMF 2 CPU `/init` | 105.5 s | KAT **113/0**, detected 2 CPUs, `S3 ARMED` (1 AP page 0x9F000), VM-entry failure 0, resets 0, panic 0 |
| Clover 2 CPU `/init` | 168.4 s | KAT **113/0**, firmware 1 CPU + self-started CPU1, `MADT 0 type-9 / 2 type-0`, `check_CR0` 0, gate flood 0, resets 0 |
| Clover 1 CPU S3 | 214.8 s | **`S3INIT: WAKE-OK`** (entry/writing/WAKE-OK 1/1/1, FAIL 0), KAT **113/0**, `S3 ARMED`, `S3 park: 0 SIPI page(s) (no APs to park)`, suspend to ram 1, S3 resume vector 1, resets 0 |
| OVMF 2 CPU `/init`, x2APIC profile | 99.1 s | KAT **113/0**, `MADT built: 2 type-9, 0 type-0`, Linux `x2apic: enabled by BIOS, switching to x2apic ops` 2, 2 CPUs, `S3 ARMED` |

All four: `KAT] FAIL` 0, `ASSERT` 0, `FATAL` 0, `VM-entry failure:` 0,
`GPR SLOT MISMATCH` 0.  Bochs `exit -1` in every run is the runner killing it
at the stop marker (`budgetState = marker-stop-within-budget`), as designed.
KAT total is 111 (V30 baseline) + 2 new = **113**.

| artifact | size | sha256 |
|---|---|---|
| `bochstest\Sse42HvDxe_v28lin.efi` | 319,968 B | `012E93AC8A22BE4169B14EED914DE1228AE1A97485A40A5B51E0E9B3B75F9266` |
| `bochstest\Sse42HvDxe_v28x2apic.efi` | 319,968 B | `8712E172BFBC681A8149314C2989C568040D53F1AF1496D75D9DE5DDDCD4BD88` |
| `bochstest\lb_v28.bin` | 35,018,224 B | `5C61293E896EBFF27B554D0D1A4BD76081A4DB928B1634EECF1BEE567441844F` |
| `bochstest\lb_v28s3.bin` | 35,020,237 B | `75560A86EC70576D831E176D43A005DF94E20DC63A5CB1C9858A6AE042B47857` |
| `bochstest\lb_v28x2.bin` | 35,018,224 B | `E9BA1DE7BE5B97E5F151993FD5584BE0BBC148F637C2AEFD5CCDFEAEA21E425A` |

Evidence: `symbols\kd\v28_v28ovmf`, `v28_v28clover`, `v28_v28s3c1`, `v28_v28x2`,
summary `symbols\kd\v28_block\SUMMARY.txt`.  COM2 log sha256:
OVMF `713B3255…`, Clover `76592714…`, S3 `F3B420B0…`, x2APIC `C9496DEB…`.

Runner/containers: `bochstest\run_v28.ps1`, `tools\verify_v28.ps1`,
`tools\build_v28.ps1`; containers repacked from `lb_v30*.bin` with
`tools\repack_container.py` (kernel/initrd bytes unchanged).
