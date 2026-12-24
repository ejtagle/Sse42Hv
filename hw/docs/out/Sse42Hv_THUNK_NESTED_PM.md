# Nested 32-bit protected mode inside the firmware thunk - implementation and evidence

> **Status update (2026-12-23).**  `PcdSse42HvThunkNestedPm` and
> `PcdSse42HvLaunchAtEntry` are now both **TRUE** in the shipped defaults (VT-x
> backend; the AMD-V backend keeps the ExitBootServices launch).  The transition
> table has since gained the paged 32-bit phase (`VmxThunkCr0ToPaged`; a `PG=0`
> write re-arms the illusion) and the KAT now pins **19** cases.  The statements
> below describing the 2026-12-06 state - default FALSE, 17 cases, paging
> refused - are the report of that date.  Current state: `README.md` "Firmware
> thunks" and section 4.4.

Date: 2026-12-06.  Worktree `work\Sse42HvDxe_hw`.  PCD
`PcdSse42HvThunkNestedPm` (BOOLEAN, token 0x2B, DEC/DSC default **FALSE**).

**Verdict: implemented, KAT-pinned and measured.**  The thunk guest can now leave
real mode, run 32-bit protected mode with paging off, come back, and finish -
each switch is modelled, counted and logged; the one transition that is *not*
modelled (paging on inside the thunk) is refused with a POST code and a panic
instead of being guessed.  With it, the DUET+CSM entry-time launch
(`PcdSse42HvLaunchAtEntry=TRUE`) runs the SeaBIOS INT 13h handler, loads
`bootmgfw.efi` and Windows Boot Manager prints `Loading files...` - the exact
test that failed before - **when the boot disk is ATA**.  Booting the same image
through USB still dies, in Bochs's own SMM+VMX restore path, not in this code
(section 5).

---

## 1. How the thunk enters and leaves VM86 today (before this change)

| what | where |
|---|---|
| enter VM86 on the guest's `mov cr0` with PE=0 | `VmxExit.c:12133` (the `(NewCr0 & CR0_PE) == 0` branch of `HandleCrAccess`) -> `VmxEnterVm86RealMode` `VmxExit.c:10442` |
| long-mode snapshot taken on the way in | `VmxSnapshotLongMode` `VmxExit.c:10262` (~40 VMCS fields: CR0/CR3/CR4 real, the CR0/CR4 *read shadows*, RIP/RSP/RFLAGS, all six segments, TR, GDTR/IDTR, the EFER shadow, the IA-32e entry control) |
| the guest's `mov cr0` **inside** VM86 | in VM86 `mov cr0` is privileged, so it arrives as a `#GP` and `HandleVm86Privileged` `VmxExit.c:2790` decodes it (`0F 22 /r`, `VmxExit.c:3797-4000`) |
| classification of that write | until now only two cases existed: PE=0 -> "already true, retire" (`VmxExit.c:3851`), **any** PE=1 -> `VmxLeaveVm86RealMode` (`VmxExit.c:3855`) |
| the "long-mode snapshot restore" | `VmxLeaveVm86RealMode` `VmxExit.c:10713`: puts back CR0/CR4/CR3 (real fields), the CR0/CR4 read shadows (from the guest-visible snapshot), all segments, TR, GDTR/IDTR, RSP/RFLAGS, EFER, re-derives the IA-32e entry control, drops the `#GP` intercept |

The gap: `VmxLeaveVm86RealMode` cannot tell the BIOS's own `mov cr0` (PE=1, PG=0)
from the thunk's return, so it restored the UEFI caller's snapshot **inside
SeaBIOS's protected-mode entry stub** (`entry_13` -> `transition32`, linear
`0xFCF85`: `lidt` / `lgdt` / `mov eax,cr0` / `and ecx,0x1FFFFFFF` / `or ecx,1` /
`mov cr0,ecx` / `jmp far 0x08:0x000FCFA9`).  The guest then executed its 32-bit
flat code with the caller's GDT/CR0/EFER and Bochs panicked at
`pAddr=0x000aAFA1`.

## 2. What was built

New per-CPU state (`Internal.h:667-706`):

* `ThunkGuest` - a thunk guest exists (VM86 **or** nested PM).
* `ThunkPm` - the thunk guest is in the nested protected-mode phase.
* `ThunkCallerCr0` - the CR0 the caller saw **before** it cleared PE, i.e. what
  EDK2's Thunk16 saved with `mov rax,cr0` and writes back in its epilogue.
  (Not `Vm86SavedGuestCr0`: that field is read after the same VM exit already
  mirrored the PE=0 write into the read shadow, so it holds the *new* value.
  Using it made the epilogue's return unrecognisable - measured.)
* `ThunkSavedShadowPaging` / `ThunkSavedShadowCr3` - the caller's PG=0-illusion
  bookkeeping, saved once and put back so a thunk is transparent to it.
* transition counters + a one-shot POST mask (`0xD0..0xD3`).

Transition table - `VmxThunkCr0Action()` `VmxExit.c:10931`, pure and pinned by
`VmxThunkNestedPmSelfTest()` `VmxExit.c:7367` (17 cases, run at every boot from
`DxeMain.c:3843`; a failure refuses the launch):

| guest `mov cr0` | state | modelled as | code |
|---|---|---|---|
| PE=0 | VM86 | already true, retire the write | `VmxExit.c:3977` |
| **PE=1, PG=0** | VM86 | **enter nested 32-bit PM**: leave VM86, publish the GDTR/IDTR the guest installed, CS stays 16-bit ring-0 at its real-mode base, SS/DS/ES/FS/GS become ring-0 data, CR0 read shadow = what it wrote, real CR0 keeps PE\\|PG on the identity PDPT (PAE), paging-off illusion armed, `#GP` intercept off | `VmxEnterThunkPm` `VmxExit.c:11091` |
| PE=1, PG=0 | nested PM | ordinary CR0 update, illusion stays armed | `VmxExit.c:11961` (`ToPm`) |
| **PE=0** | nested PM | **back to VM86** at the current CS:IP; the guest's GDTR/IDTR are preserved (real hardware keeps them across a PE toggle), segments become paragraphs (base = sel<<4), TR re-programmed, `#GP` intercept on | `VmxReenterThunkVm86` `VmxExit.c:11265` |
| **PG=1 == the caller's own CR0** | either | **the thunk returns**: full snapshot restore + the thunk's GDT for its epilogue far jump + the caller's illusion bookkeeping back + flags cleared | `VmxThunkReturnToCaller` `VmxExit.c:11449` |
| PG=1, caller was **unpaged**, different CR0 | nested PM | the caller re-enabling paging for itself: the thunk is over, take the normal shadow-paging commit (installs the caller's deferred CR3) | `VmxExit.c:11961` (`EndPaging`) |
| **PG=1 any other case** | either | **REFUSED**: `VmxThunkRejectLoud` (POST 0xE4 + panic screen + halt).  A BIOS turning paging on inside the thunk is not modelled | `VmxExit.c:11068` |
| `LMSW` clearing PE | nested PM | **REFUSED** (same sink): that path has no real-mode transition | `VmxExit.c:12199` |
| PE=0 at a CS:IP real mode cannot express | nested PM | **REFUSED**: real mode addresses memory as `paragraph<<4:offset`, so the CS base must be a 16-byte-aligned value below 1 MiB and RIP must fit in 16 bits (`VmxThunkVm86ReentryOk` `VmxExit.c:10907`) | `VmxExit.c:11290` |

Supporting fixes that the nested phase needs:

* `MOV SS, r/m16` (`8E /r`) emulation in VM86 (`VmxExit.c:3077`).  In VM86 only
  SS (and CS) are privileged, and real-mode epilogues do
  `xor cx,cx; mov ss,cx` (SeaBIOS `transition16`) before returning to their
  caller; skipping it left SS at the previous paragraph and every following
  pop/retf read the wrong stack slot.
* the thunk's own GDT/IDT are applied on the PM entry and preserved on the way
  back, instead of being discarded (they used to be published only on the old
  "leave" path).
* the CR0 read shadow at VM86 entry is the caller's *pre-write* value in
  `ThunkCallerCr0` (`VmxExit.c:12125`).

Everything is behind `FeaturePcdGet (PcdSse42HvThunkNestedPm)`; with it FALSE the
old path runs byte-for-byte as before.  The SIPI VM86 path
(`SipiSetupVm86Guest`, `Sipi.c:5490`) is untouched: its CR0 writes take the
existing forward-continuation branch (`VmxExit.c:3902+`) and never reach the
thunk code, which is gated on `GuestVm86Mode`/`ThunkGuest`.

The `cf7a3da` invariant is **not** weakened: the guest's own `mov cr0` is still
the only way out of the PG=0 illusion (`SSE42HV_GUEST_CR0_HOST_MASK` keeps
PE|PG host-owned, `Internal.h:214`), `VmxSyncGuestLma` still derives LMA from the
*guest-visible* CR0 (`Vmx.c:2451`), and the commit of the deferred CR3 is still
the guest's PG=1 write.  The nested phase *uses* that machinery: it arms the
same illusion with the caller's own saved shadow-paging state.

Memory: the identity map already covers the BIOS's 4 GB flat view (2 MiB pages,
0-64 GiB, `VmxHostBuildIdentityPageTables` `VmxHost.c:230`; the 32-bit PAE PDPT
covers 0-4 GiB, `VmxHost.c:464-479`).  I/O: ports are native in protected mode,
and the ACPI sleep-write policy still applies because PM1_CNT/PM1b_CNT stay
trapped in the I/O bitmap (`HandleIoInstruction` `VmxExit.c:13300+`).
SMM: untouched (see section 5).

The KAT earned its keep on the first boot after it was added - it refused the
launch with a real defect in the table (`work\duet\probe_csm\npm3`):

```
[Sse42Hv] KAT thunk nested PM: FAIL (1/17 cases wrong) - a BIOS that leaves
          real mode would be mistaken for the thunk's return
[Sse42Hv] *** thunk nested-PM KAT failed - refusing to launch the guest ***
```

(the wrong case was the test vector, not the code: PE=1/PG=0 is `ToPm`, not
`ToVm86`).  That failure path is deliberately loud and refuses the launch; the
PASS line prints at DEBUG_INFO, so it is visible on the INFO rigs
(`npm_kat`/`npm_clov`/`npm_s3c*` build and boot with it) and a green `/init` on
those rigs is the proof it passed.

## 3. Measured - entry-time launch, DUET+CSM, Bochs/SeaBIOS

### 3.1 Nested PM transition entered (USB probe, `work\duet\probe_csm\npmide1`/`npm5`)

```
[Sse42Hv] thunk: ENTER VM86 #1 at 9E00:00CE cs.ar=0xF3 cs.lim=0xFFFF cs.base=0x9E000
          cr0.real=0x80010031 cr0.view=0x10030 shadowPaging=0 cr3=0x3FE79000 efer=0x500
[Sse42Hv] VM86: HLT with IF=0/VIF=0 at rip=0x7D6A -> no-op ...
[Sse42Hv] thunk: VM86 -> nested 32-bit PM at rip=0xCFA1 (cr0=0x10031 real=0x80010031
          gdtr=0xF6180/0x37 idtr=0xF61BE/0x0, 1 PM entries)
```

`0xF6180/0x37` and `0xF61BE/0x0` are exactly SeaBIOS's `rombios32_gdt_48` and
`pmode_IDT_info` (verified against `bios.bin-1.16.0`), i.e. the BIOS's own tables
are now live when its flat 32-bit code starts - the thing the old code threw
away.

### 3.2 bootmgfw loads and Windows Boot Manager runs (ATA probe, `work\duet\probe_csm\npmide3`)

Same driver (`Sse42HvDxe_hw_entry_npm.efi`, sha256 `F29157B3…C0D5`), same DUET+CSM
image, boot disk attached to `ata0` instead of `usb_ohci` (see section 5 for why):

```
COM1: Sse42Hv launcher: loading \Sse42HvDxe.efi BEFORE bootmgfw
      [Sse42Hv] thunk nested protected mode: ENABLED (PcdSse42HvThunkNestedPm)
      Sse42Hv launcher: driver entry returned OK (KAT done) - starting bootmgfw.efi
      Loading driver at 0x00010000000 EntryPoint=0x00010034B00 bootmgfw.efi
      ... "Loading files..."  (Windows Boot Manager, twice, progress bar drawn)
COM2: thunk: ENTER VM86 #1..#8, #1024 ... (>=1024 thunk round trips, no refusals,
      no FATAL-HALT; wall 240 s, exit 1 = budget)
```

The old binary on the same image died at the first INT 13h (Bochs
`>>PANIC<< prefetch ... pAddr=0x000aAFA1`).  1024+ CSM disk transactions complete.

## 4. Six rigs (nested-PM build, `-NestedPm`, PCD TRUE)

`bochstest\par\specs\npm_rigs6.json`, pool `npmrigs1`,
`symbols\kd\npmrigs1\POOL.txt`:

| rig | mode | exit | stop | KAT | /init | S3 WAKE-OK |
|---|---|---|---|---|---|---|
| `npm_kat` | OVMF diag 2 CPU | 0 | Run /init | 171/0 | yes | - |
| `npm_lin` | OVMF lin | 0 | Run /init | (INFO off) | yes | - |
| `npm_x2` | OVMF x2APIC | 0 | Run /init | (INFO off) | yes | - |
| `npm_clov` | Clover 2 CPU | 0 | Run /init | 171/0 | yes | - |
| `npm_s3c2` | Clover 2 CPU S3 | 0 | S3INIT: WAKE-OK | 171/0 | yes | 1/1 |
| `npm_s3c1` | Clover 1 CPU S3 | 0 | S3INIT: WAKE-OK | 171/0 | yes | 1/1 |

Pool wall 177.5 s, 3 workers, 6 instances, no retries.  `171/0` is unchanged
(the nested-PM KAT is a separate 17-case line that prints on INFO rigs; a failure
refuses the launch, which is why a green `/init` proves it passed).

## 5. The USB probe still fails - in Bochs's SMM+VMX restore, not here

With the USB (OHCI) boot disk the same driver gets through the nested-PM entry
and then dies inside **Bochs**:

```
[CPU0] Enter to System Management Mode
[CPU0] enter_system_management_mode: temporary disable VMX while in SMM mode
[CPU0] RSM: Resuming from System Management Mode
[CPU0] SMM Restore: enable VMX host mode            <-- guest mode lost
[CPU0] check_CR0(0x00010010): attempt to clear CR0.NE in vmx mode !
[CPU0] SMM restore: CR0 consistency check failed !
[CPU0] >>PANIC<< RSM: Incorrect state when restoring CPU state - shutdown !
```

* The SMI storm is **not** ours: the known-good EBS image, booted natively
  (VMX deferred) for 120 s, logs **978,695** SMM entries on the same Bochs build
  and boots fine (`work\duet\probe_csm\hwbase1`).  SeaBIOS's USB-legacy support
  drives SMM constantly.
* The failure is Bochs's RSM path restoring "VMX host mode" for an SMM entered
  from a VMX guest, and then rejecting its own composed CR0 (the value
  `0x10010` is not any CR0 this driver writes).
* On real silicon SMM/RSM is coherent; this is an emulator limitation, and the
  ATA probe isolates it: same driver, same image, same thunk, same hypervisor.

`run_ide_probe.ps1` (new, `work\duet\`) is the ATA variant used for the passing
run; it boots the identical image, so the thing under test
(`bootmgfw -> CSM block I/O -> INT 13h -> transition32/16`) is unchanged.

## 6. Hashes

Built with `tools\build_hw.ps1` (private package `Sse42HvHW`, CLANGPDB RELEASE,
0 warnings).  The two flags that matter are `-NestedPm`
(`PcdSse42HvThunkNestedPm=TRUE`) and `-EntryLaunch`
(`PcdSse42HvLaunchAtEntry=TRUE`); builds are reproducible (the same flags
rebuilt to the same sha256 twice).

| file | bytes | sha256 | flags |
|---|---|---|---|
| `bochstest\Sse42HvDxe_hw_entry_npm.efi` - **the probed entry-time + nested-PM driver** | 581,248 | `F29157B30790E28B6722FBE57BB794780E2D8DE36FF7EA7950622D19BC75C0D5` | `-Profile lin -NestedPm -EntryLaunch` |
| `bochstest\Sse42HvDxe_hw_hw.efi` - shipped EBS driver, **unchanged** | 574,784 | `F0C59473CFA9FA22CE1264530288E3F28487B6F0E3388D3CC206BA231117FC88` | `-Profile hw` |
| `out\Sse42Hv_DUET_csm_final.img` - fallback image (regenerated, see below) | 639,959,040 | `D1E656ED8B718C2DA59D41902FE604B19E5F882C7DBF3465D217F80E779F11BD` | contains `hw_hw.efi` |

Rig binaries actually run in the `npmrigs1` pool (build flags
`-Profile <p> -NestedPm`, `PcdSse42HvLaunchAtEntry=FALSE`):

| profile | bytes | sha256 |
|---|---|---|
| diag (`npm_kat`) | 583,008 | `D222F76E83642F9A3E464A5C2932F61D34CB17952F2C7896676AEB8714E28B1F` |
| lin (`npm_lin`) | 581,248 | `3759954B39DD4DC8A250070F3E3EBFA6CC47409A60C1DE4D4A8E3A93CB0280CD` |
| x2 (`npm_x2`) | 581,248 | `C76ADB3DA574B60993725F9B05898C04ED9A7E15C318B5D0A05AD1B646EEF4B2` |
| s3test (`npm_clov`/`npm_s3c2`/`npm_s3c1`) | 583,008 | `2C89D4D8BAA5DEEF01107475249D841297A3D0EA67368769B17F33E1D4AF5234` |

The four `bochstest\Sse42HvDxe_hw_{diag,lin,x2,s3test}.efi` files on disk are
now the *PCD-FALSE* builds of the current source (`B024533D…`, `A972F6CF…`,
`47264DA6…`, `109D59DB…`): with the PCD off the old behaviour is selected, but the
binaries are not byte-identical to the pre-change ones because the source itself
grew (the new code is present but not selected, plus the always-on KAT).  The
hashes in `out\Sse42Hv_DUET_csm_final_README.md` for those four profiles are
therefore stale; the image and `hw_hw.efi` it contains are untouched.

### The known-good image

At the start of this session `out\Sse42Hv_DUET_csm_final.img` measured
`C144E6AB…6F02`.  The baseline probe I ran (to compare the SMM behaviour of the
shipped image) let DUET write its 16 KiB NV variable store back through Bochs's
flat USB disk; the file then measured `E159F4E3…C82B7`.  It has been regenerated
from the shipped driver (`F0C59473…FC88`), the RELEASE DUET FV and the same
payload; the result boots to `Loading files...` **and** reaches ExitBootServices /
VMLAUNCH (`work\duet\probe_csm\fincheck`), i.e. it is the same functional image,
but its byte hash is now `D1E656ED…11BD`.  Byte-identity with `C144E6AB` could not
be reproduced from the current inputs (the image builder's NV-store contents and
the exact launcher variant used at the time are not recorded anywhere).

## 7. What is proven, and what is still an assumption

Proven in Bochs:

* the VM86 -> nested 32-bit PM switch, with the BIOS's own GDT/IDT live
  (measured against `bios.bin-1.16.0`);
* PM -> VM86 re-entry and the architectural representability check;
* the thunk completing when its epilogue restores the caller's CR0 (1024+
  round trips on one boot), and when the caller re-enables paging itself;
* refusals are loud (POST 0xE4 + panic + halt), never a silent guess;
* the six rigs, KAT 171/0, 2-CPU and 1-CPU S3 WAKE-OK, OVMF /init;
* the shipped EBS-deferred image still loads bootmgfw and reaches VMLAUNCH.

Assumptions / not proven:

* **The target board's AMI BIOS.**  Nothing here has run on the P5G41T-M LX.
  We still do not know whether its INT 13h/INT 10h paths (or its SMI-based USB
  legacy handler) leave real mode at all.  The POST codes 0xD0..0xD3 (VM86
  entry / to PM / back to VM86 / thunk return, posted once each per CPU) and the
  serial `thunk: ...` lines are exactly the measurement that answers it on the
  board; serial is OFF in the `hw` profile, so there the POST codes are the
  channel.
* SMM inside the BIOS is *not* modelled: on hardware an SMI taken while the
  guest runs is handled by the CPU's SMM (transparent to the VMCS), which is why
  the USB failure above is attributed to Bochs rather than to this design - but
  that attribution is reasoning plus the ATA A/B, not a hardware measurement.
* Paging inside the thunk is refused by design; a BIOS that enables its own
  paging in a handler would halt the machine loudly (POST 0xE4) rather than boot.
* The nested PM phase runs with the *caller's* CR3 replaced by the identity PDPT
  and the PG=0 illusion armed; a BIOS that inspects CR3/CPUID in that phase sees
  the hypervisor's values, not the caller's.
* 32-bit flat code assumes the identity map is enough (no paging).  A BIOS that
  maps device memory with its own page tables cannot run in this phase.

## 8. Files changed

* `VmxExit.c`: `VmxThunkCr0Action`, `VmxThunkVm86ReentryOk`, `VmxEnterThunkPm`,
  `VmxReenterThunkVm86`, `VmxThunkReturnToCaller`, `VmxThunkRejectLoud`,
  `VmxThunkPostOnce`, `VmxThunkNestedPmSelfTest`, the two CR0 hooks, the MOV SS
  emulation, the bounded `THUNKPM exit` trace, the entry-state log.
* `VmxExit.h`: the transition enum, the pure predicates, the KAT prototype.
* `Internal.h`: the nested-PM per-CPU state.
* `DxeMain.c`: the KAT call + one boot line naming the PCD state.
* `Sse42HvDxe.dec/.dsc/.inf`: `PcdSse42HvThunkNestedPm` (0x2B, default FALSE).
* `tools\build_hw.ps1`: `-NestedPm` / `-EntryLaunch` switches.
* `work\duet\run_ide_probe.ps1` (new): ATA probe used to isolate the SMM+VMX
  emulator defect.
