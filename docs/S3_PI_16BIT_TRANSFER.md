# S3 through a 16-bit FACS waking vector: the ring-0 real-mode transfer

Status: **emulator-only** (Bochs 3.1, OVMF PI S3 resume + real Linux 6.10.14
guest).  No silicon, no board S3.  This document is the design record for the
`boot-linux-s3` arm.

**Outcome: the transfer defect in this document is fixed and measured** - the
kernel resumes on the PI path (`S3INIT: WAKE-OK`).  The AP half is fixed too, and
measured end to end: the firmware's own relocated AP loop runs under VMX, its
`mov cr3` is honoured, its halt is turned into the `WAIT_FOR_SIPI` park before
the OS resumes, and the OS's own `INIT-SIPI-SIPI` brings CPU1 back
(`GUEST: S3-OK cpu1_online=1`, `online now = [0-1]`).  `boot-linux-s3` is a
**required** `rig` job, and the fail-closed AP containment is still reachable
elsewhere but is not in this path.  Section 7 records the park-page fix (7.1),
the firmware requirements that falsify the SIPI-drop approach (7.2-7.4), the
prescription (7.5), and the measured fix (7.8).

**Three suspend/resume cycles.**  `boot-linux-s3` runs three
cycles (`S3_CYCLES=3`): `S3INIT: cycle=N/3`, `S3INIT: WAKE-OK cycle=N`,
`GUEST: S3-OK cycle=N cpu1_online=1`, `GUEST: S3-CYCLES-OK cycles=3`, with the
ring-0 real-mode view entered on **every** resume (the wake C stage restores
the FACS to the kernel's vector after each wake so the next S3 republishes the
stub; the PI relaunch re-arms the BSP VMCS host state/controls and the live
EFER, see `docs/S3_VTX_AP_RESUME.md` §8).  The `16-bit FACS transfer -> RING-0
real-mode view` log line can be split by an interleaved CPU1 firmware-AP-loop
line on COM2 (cycle 1 clean, cycles 2/3 split), so
`assert-rig.ps1`'s `linux-s3` mode requires it at least once and proves each
cycle's ring-0 transfer by the far-jump handover, the VM86 wake-guest entry and
the forward continuation lines (3x each).  The three-cycle arm is green in
`rig`.

---

## 1. The defect, as measured

A real Linux guest reproduces S3 correctly on the **legacy FACS wake chain** (the
branch the target board takes): the guest parks its AP, the real `OUT` sleeps,
the driver's stub rebuilds VMX, re-parks the AP and `VMLAUNCH`es the guest at the
kernel's own vector; the kernel resumes and prints `CPU1 is up`, `S3-OK
cpu1_online=1`.  That path is green.

On the **PI/OVMF path** the same guest died one step later, at OVMF's transfer to
the kernel's 16-bit FACS vector.  `BootScriptExecutorDxe`'s `AsmTransferControl`
does what the architecture says to do for a 16-bit waking vector:

```
    mov eax, cr0
    and eax, ~0x80000001        ; PE <- 0, PG <- 0   (real mode)
    mov cr0, eax
    mov ecx, 0C0000080h
    rdmsr                       ; EFER
    and ah, ~1                  ; LME <- 0
    wrmsr
    mov cr4, ebx                ; PAE <- 0
    jmp  0:<FirmwareWakingVector>
```

Clearing `PE` returns the CPU to **real mode, which is CPL 0**, so `rdmsr`,
`wrmsr` and `mov cr4` are legal there.  The hypervisor substituted **VM86** for
that transition (the firmware-thunk entry, `VmxEnterVm86RealMode`), and VM86 is
**CPL 3**: the first `rdmsr` raised `#GP`, the generic VM86 fallback skipped one
byte and resumed, and the next byte faulted again.

Measured (evidence: `tmp/s3-linux-real-os/evidence/`, `REPORT.md`):

* COM1: `Transfer to 16bit OS waking vector - 991D0` (the last firmware act);
* COM2: `VM86: unhandled #GP #1 at cs=0x0 rip=0x3FB31044 ... bytes=66 B9 80 00
  00 C0 0F 32` and then **721,800 `#GP` in 550 s**, every one of them a single
  byte of OVMF's own transfer;
* the kernel executed **zero** wake instructions; the guest never printed
  `WAKE-OK`, `S3-OK` or `DONE`.

It was not the guest (its container hashes to the CI artifact), not the kernel
(it resumed fully on the legacy branch) and not OVMF's logic (standard EDK2).
It was the hypervisor's choice of guest mode.

## 2. The two wrong models

| model | why it is wrong here |
|---|---|
| **VM86 (CPL 3)** | It is not the machine real mode is.  Real mode is ring 0; VM86 is ring 3 with a virtual-IF layer.  `rdmsr`/`wrmsr`/`mov cr4` are exactly the instructions a ring-0 transfer needs, and in VM86 they fault.  Worse, the linear address of the firmware's transfer (0x3FB31xxx) is not representable in a 16-bit VM86 segment at all. |
| **skip the faulting byte** | Skipping is "advance RIP without doing what the instruction says".  For a BIOS thunk whose skipped instruction is optional that is a pragmatic fallback; for a **control transfer** it fabricates an instruction stream out of the middle of the firmware's code.  That is how 721,800 skips produced no progress. |

The skip fallback stays for the firmware-thunk phases (Windows boots through
Claro/SeaBIOS thunks whose skipped instructions are individually harmless), but
it is now bounded by a **runaway tripwire** (§4) so it can never again be
mistaken for progress, and the 16-bit transfer never reaches it.

## 3. The model chosen: a ring-0 real-mode view

A #VMEXIT policy, not a new guest kind:

* the transfer is recognised (see §3.1) and enters **`VmxEnterWakeReal`**;
* the CPU runs in the **same 16-bit protected-mode guest `VmxLeaveWakeGuest`
  already builds for the other direction** (PE=1), used with a `PE=0` read
  shadow:
  * real `CR0` = `RequestedCr0 | PE | PG | CR0_FIXED0` (VM entry needs `PE|PG`
    on a part without Unrestricted Guest - there is no EPT/UG on a Penryn),
  * `CR0_READ_SHADOW` = exactly what the guest wrote (`PE=0`, `PG=0`), so its
    own `mov r,cr0` returns the real-mode value,
  * real `CR4` keeps `PAE` (the identity tables are 32-bit PAE), `CR3` is the
    identity PDPT and the guest's own CR3 waits in `ShadowCr3` - the same
    "paging is off" illusion the firmware-thunk and SIPI paths use,
  * `CS` is untouched: the S3Resume GDT's `0x28` descriptor is 16-bit code at
    **CPL 0** (base 0, limit 4 GiB), so the transfer resumes at its own linear
    RIP and `rdmsr`/`wrmsr`/`mov cr4` execute with **the CPU's own privilege
    rules** - no emulation, no skip;
* the guest's `GDTR` is emptied for the duration, so a real-mode **selector**
  operation cannot silently resolve as a protected-mode one;
* the transfer's real-mode far jump (`EA`) therefore `#GP`s, and
  **`VmxWakeRealModeGp`** decodes it and hands the guest to
  **`VmxEnterWakeVm86Vector`** at that vector - the *one* VM86 wake-guest
  construction the legacy chain has been proving with this kernel;
* from there everything is the legacy path: the kernel's `wakeup_start` runs in
  VM86 (its LGDT/LIDT/`mov cr0` are the emulations that path already has), and
  `VmxLeaveWakeGuest` continues forward into the kernel's own protected mode,
  page tables and long mode.

Why this matches hardware: the instructions the transfer executes run at ring 0
with the architecture's own privilege check, reached through a transition the
CPU also allows (`mov cr0` clearing `PE`; the hypervisor honours the write
instead of refusing it).  The only thing not modelled natively is a real-mode
selector lookup, which is exactly what the VM86 wake guest *does* model - and
the handoff happens at the one instruction where the two machines differ.

### 3.1 How the transfer is recognised

`S3VmxReArm` (the PI boot-script dispatch, after it has re-launched the BSP)
sets **`S3WakeTransferArmed`**.  `BootScriptExecutorDxe` ends the resume with
exactly one transfer, chosen from the FACS:

* `FirmwareWakingVector != 0 && X_FirmwareWakingVector == 0` -> `AsmTransferControl`
  (the 16-bit path above: the first CR0 write after the re-arm clears `PE`);
* `X_FirmwareWakingVector` (or the 64-bit FACS fields) -> `AsmDisablePaging64`
  / `SwitchStack` (the first CR0 write keeps `PE=1`).

The **first CR0 write after the re-arm consumes the flag**: a `PE=0` write enters
the ring-0 view, any other write clears the flag so a later firmware thunk still
gets the VM86 thunk machinery.  One shot, no window that outlives the transfer.

The legacy chain does not use this flag at all: `VmxSetupWakeVm86Guest` is
unchanged, and its `PE=0` re-entries still take `VmxEnterWakeVm86`.

## 4. The runaway tripwire (the fallback cannot loop)

The VM86 unhandled-`#GP` skip policy is still the fallback for firmware thunks.
It now counts **consecutive** skips per CPU - any exit that is not itself a skip
resets the streak - and at **65536** consecutive skips it halts with a marker of
its own:

```
[Sse42Hv] VM86: *** RUNAWAY SKIP LOOP - 65537 CONSECUTIVE unemulated #GP skips
(last rip=..., rflags=..., cr0=..., efer=..., vm86=.../.../...) - halting: a
skip loop is not progress ***
```

The threshold is 80x the largest *measured legitimate* run (800 skips of one
BIOS instruction, before that instruction was emulated) so another board
firmware's longer legitimate sequence passes, and well below the 721,800
one-byte skips of the S3 defect it exists to stop.  The log distinguishes it
from the per-site `skipping N byte(s)` lines and from the periodic `still
skipping` summary.

## 5. The PI path, complete

Guest: `guest-s3.bin` (Linux 6.10.14, 2 vCPU, xAPIC profile, sha256
`CA31F970902664A7CD5C1ECBFF5BE708D1E4E996E046A326A9D2520F9AB6BF47`).  Firmware:
`OVMF-ci-linux.fd`, 4,194,304 B, sha256
`4FA2687DD1F3E953CDD1EDADB9BA8237F3C85694CA3D7614AF25E825F7415857` (the
attempted-fix build of section 7.3; the tree as committed builds
`6E23B3BE5960DE1765253F0CC75058C247384E8BCB0C811F588A5ABF4650B1DA`, which is
what the counterfactual run used).  Both are the same
`prepare-ovmf.ps1 -Variant linux` the CI builds; their AutoGen PCDs were
asserted by the build.  Emulator: the harness Bochs 3.1.devel build, sha256
`0C8D1F7F0116D5342F83C5BEE5B5D0B88F1213D371686A56ABE6CF0901752F05`, 2 x
`core2_penryn_t9600`, 1024 MB, 400 MIPS.  Milestones, from the driver's re-arm
to the kernel's resume (COM2 unless marked COM1; quotes are from the run):

| # | milestone | evidence |
|---|---|---|
| 1 | the SLP_TYP write is trapped and the AP is parked before teardown | `S3 IO: OUT 0xB004 <- 0x2401 ... class=1` / `S3 ENTRY: parking 1 AP(s) before BSP teardown` / `S3 entry: 1/1 AP(s) parked` |
| 2 | the real `OUT` executes; the platform resets as an S3 resume | `S3 entry: BSP VMX off, issuing real sleep OUT 0x2401` |
| 3 | OVMF replays the boot script and calls the registered dispatch hook | COM1 `BootScriptExecuteDispatch`; COM2 `S3 RESUME: boot-script dispatch - re-arming the hypervisor` |
| 4 | every AP is re-parked under the rebuilt hypervisor, and its park slot is re-published | `S3 resume: 1/1 AP(s) parked under the hypervisor` / `S3 park: re-published 1 AP slot(s) after the reset` |
| 5 | the BSP is re-launched into VMX non-root | `S3 resume: BSP re-launched into VMX non-root - wake vector will run as a guest` |
| 6 | OVMF completes the script and takes the 16-bit transfer | COM1 `S3BootScriptDone - Success` / `Transfer to 16bit OS waking vector - 991D0` |
| 7 | the transfer enters the **ring-0 real-mode view** (not VM86) | `S3 WAKE: 16-bit FACS transfer -> RING-0 real-mode view at cs.base=0x0 rip=0x3FB31044: cr0.real=0x80000033 cr0.view=0x32 ...` |
| 8 | `rdmsr`/`wrmsr`/`mov cr4` retire **without a fault** (they were the defect) | no `#GP` between (7) and (9); the EFER/CR4 exits are normal MSR/CR exits |
| 9 | the far transfer to the OS vector is handed to the wake guest | `S3 WAKE: ring-0 real-mode transfer: far jmp at rip=0x3FB31054 -> 991D:0000 - handing over to the VM86 wake guest (the legacy chain's construction)` |
| 10 | the OS's real-mode wake code runs under the hypervisor | `S3 WAKE: ring-0 real-mode transfer -> VM86 wake guest at 991D:0000 (linear 0x991D0), cr0=0x80000031 cr3=...` |
| 11 | the kernel resumes | COM1 `ACPI: PM: Low-level resume complete` / `ACPI: PM: Restoring platform NVS memory` |
| 12 | the kernel resumes: `WAKE-OK` - the OS half is complete | COM1 `S3INIT: WAKE-OK (suspend returned 0x0)` |
| 13 | **NOT YET**: the AP back online (`CPU1 is up` / `S3-OK cpu1_online=1`) | measured the opposite: `CPU1 failed to report alive state` / `Error taking CPU1 up: -5` / `GUEST: S3-FAIL cpu1 did not come back online` - section 7.  The approved fix was implemented and reverted: with it the resume does not reach the transfer at all (`NotifyOnEndOfS3Resume` stall, section 7.3) |

## 6. Audit: where else does the hypervisor substitute a mode or a privilege
level that hardware would not?

The class is "a guest state that cannot execute what the same code may legally
do on hardware".  Every hit in the tree, with a verdict:

| # | site | what it substitutes | verdict |
|---|---|---|---|
| 1 | `VmxEnterVm86RealMode` (BSP firmware thunk, `PcdSse42HvVm86RealModeThunks`) | real-mode BIOS thunk -> VM86 CPL 3 | **Same defect class, benign today, needs a follow-up.** EDK2's `AsmThunk16._ToUserCode` clears `PE` and then runs `rdmsr/wrmsr/mov cr4`; in VM86 those `#GP` and are **skipped** (the same instructions, the same shape, as the S3 transfer).  It is benign because the skipped effect (EFER.LME/SCE and PAE clear) is not needed by a 16-bit BIOS call that returns to protected mode, and the measured Windows path through Clover works.  A thunk that *depended* on the write would silently misbehave; the fix is the same ring-0 view here once thunk segment loads are modelled.  Recorded, not changed: the thunk path is the strongest Windows evidence and is not this task's to disturb. |
| 2 | `SipiSetupVm86Guest` (AP SIPI trampoline) | AP reset state -> VM86 CPL 3 | **Benign and measured.** The SIPI trampoline sets `PE` (its `mov cr0`) *before* any ring-0-only instruction, so it leaves VM86 into 16-bit protected mode and its `rdmsr/wrmsr/mov cr4` run natively (log: `CPU1 left VM86 at rip=0x35 -> protected mode`).  This round's runs re-exercise it on every cold boot and every S3 resume. |
| 3 | `VmxSetupWakeVm86Guest` / `VmxEnterWakeVm86` (legacy S3 wake guest) | OS real-mode wake vector -> VM86 CPL 3 | **Benign and proved with the real kernel**, and unchanged by this fix.  The OS's real-mode prologue uses only instructions the `#GP` handler emulates architecturally (LGDT/LIDT, `mov cr0`, CLI/STI, POPF, `mov ss`), which is why the legacy chain completes with `CPU1 is up`.  An OS whose real-mode wake code used `rdmsr` in real mode would hit defect #1's shape - the ring-0 view now exists for that class. |
| 4 | `VmxEnterWakeReal` / `VmxWakeRealModeGp` (this fix) | firmware 16-bit transfer -> **16-bit CPL 0 protected mode with a PE=0 view** | **The fix.**  Privileged instructions run natively; the one operation that cannot be modelled (a real-mode selector) is handed to the proven VM86 wake guest at the exact instruction where the two differ. |
| 5 | the generic VM86 unhandled-`#GP` skip (all three VM86 phases) | an unemulated privileged instruction is skipped | **Bounded.**  It cannot loop (runaway tripwire, §4) and it is distinguishable in the log. It is still a "pretend the instruction was not there" fallback for thunks; the ring-0 view never uses it. |
| 6 | `HandleVm86Privileged` emulations (IN/OUT, CLI/STI, POPF, MOV Sreg, LGDT/LIDT, `mov cr0`, HLT) | CPL 0 instructions at CPL 3, emulated | **Benign by construction**: each is emulated architecturally (not skipped) and each was added after a measured failure.  They are the reason a 16-bit OS/BIOS blob can run as VM86 at all. |
| 7 | AMD-V/SVM CR0 policy, `SvmCr0RejectLongModePe` | none - it *refuses* a transition | **Not the same defect, but a named limitation that would block this transfer on AMD-V**: the classifier refuses `PE 1->0 while EFER.LME=1`, which is exactly what `AsmTransferControl`'s `mov cr0` does (and which SVM could otherwise run natively).  Fail-closed, not silent; the AMD S3 arm uses the legacy chain, so no regression.  Follow-up if an AMD-V PI S3 target appears. |
| 8 | `hw/svm` CPL 0 real mode | nothing substituted - SVM runs real mode natively at CPL 0 (`Svm.c`, `SvmCr0ClearPe`) | **Not a hit.**  The AMD-V backend does not have this class of defect; it refuses the one transition it cannot model (row 7) instead. |

## 7. The AP half of the PI resume: the park page, the firmware's own SIPI, and the fix

### 7.1 The AP park page after the reset

The AP park page has to live below 1 MiB (a SIPI vector reaches exactly one
page), and the allocator took the **highest free page below 1 MiB** - 0x9F000.
OVMF's S3 resume re-runs PEI, and `PeiMpLib`'s `GetWakeupBuffer()` takes the
highest free page below 1 MiB for its own AP wakeup buffer; a DXE
`EfiReservedMemoryType` page is not in the PEI HOB allocation list, so the
firmware could not see the park page and could put its buffer **on top of it**.
On the legacy chain the same allocator lands on 0x9E000 (the driver's own wake
page takes 0x9F000), which is why the legacy resume never showed it.

Fixed in three layers (all measured):

* the **PI path reserves the top page below 1 MiB (0x9F000) as a dummy
  `EfiReservedMemoryType` page** before the OS boots, and caps the park-page
  allocation at 0x9EFFF.  That settles the race between the firmware's PEI
  wakeup buffer (invisible to the PEI HOBs, so it takes the top page), the OS's
  SIPI trampoline (takes the highest free page the memory map offers it - which
  the dummy page denies) and our park page;
* **`S3RepublishParkSlots`** rewrites every park page from the CPU context just
  before the re-park SIPIs, on both chains (`S3ReArmApsForOs`), so a firmware
  that reuses the page cannot leave a stale stub behind.  The slot content is
  position-independent and its parameters live in the context, so the repair is
  a rewrite of the same bytes.  Logged as
  `S3 park: re-published N AP slot(s) after the reset`;
* the legacy chain keeps the 1 MiB cap - its firmware has no PI PEI phase to
  re-run, and its proven address there is 0x9E000 already.

### 7.2 What still failed: the firmware's own SIPI was launched as the OS's

With the park page fixed, the PI arm reached the kernel's resume and then failed
the *AP* half: `CPU1 failed to report alive state` / `Error taking CPU1 up: -5`
(COM1), with the hypervisor's fail-closed AP containment halting the BSP
(`CPU1 triple fault contained` / `FATAL-HALT code=0xEE`, COM2).  The AP's last
events showed it executing **firmware** code (`CR3=0x3FFE1000`, a firmware page
table the reset had emptied), not the kernel trampoline.

The measured failing run (counterfactual, same guest and firmware with only this
fix removed) names the cause in four lines:

```
S3 resume: AP1 park slot=0x9E000 (SIPI vector 0x9E) ... - sending the park SIPI
S3 resume: 1/1 AP(s) parked under the hypervisor
S3 resume: BSP re-launched into VMX non-root - wake vector will run as a guest
CPU1: SIPI vec=0x9F -> launch (activity=3 waitSipi=1 apState=0 sipiPark=1)
```

After `S3VmxReArm` has re-parked the AP and re-launched the BSP, the firmware
replays the rest of the S3 boot script, and **OVMF's own resume code starts its
APs for that replay** with a SIPI at its wakeup buffer - the highest free page
below 1 MiB, 0x9F000 on this firmware.  That SIPI is delivered to the AP the
driver has just parked and produces a reason-4 exit, and `HandleSipi` treated
every reason-4 exit as the OS's trampoline launch: the AP was started at the
firmware's wakeup buffer, on the firmware's page tables, and triple-faulted.
The driver's own re-park vector is 0x9E (the park page) and the OS's own later
trampoline is 0x98/0x99 on this guest - the 0x9F one was neither.

### 7.3 The approved fix: implemented, measured, and reverted

The approved design: while `S3WakeTransferArmed` is TRUE (the flag the transfer
fix already arms and consumes - no second flag), a SIPI aimed at a *parked* AP
belongs to the firmware's own resume; `HandleSipi` drops it, leaves the AP
parked, logs one line per AP per window, and the OS's later INIT-SIPI-SIPI starts
the AP through the ordinary path.  It was implemented exactly that way, with:

| what | when |
|---|---|
| **sets** `S3WakeTransferArmed` | `S3VmxReArm`, after `AsmVmxLaunchTrampoline` put the BSP into VMX non-root; the same statement armed a deadline and cleared each AP's log latch |
| **clears** it (normal) | the **first CR0 write on the BSP** after the arm (`HandleCrAccess`): `PE=1 -> 0` is the 16-bit transfer, any other write is the 32/64-bit one; both clear the flag and the deadline |
| **clears** it (expiry) | `VmxExitDispatch`, on the BSP's first VM exit past `SSE42HV_S3_WAKE_TRANSFER_WINDOW_MS` (30 s of platform time), evaluated against the BSP's **own** TSC so no cross-CPU clock is assumed - a stuck flag cannot outlive one BSP exit past 30 s, and it cannot silently swallow an OS SIPI forever |

and the drop itself re-parked the AP (`GUEST_ACTIVITY_STATE =
WAIT_FOR_SIPI`, else the HLT park, plus `VmxClearEntryInterruptInfo`) because
delivering a SIPI has already marked the CPU ACTIVE and moved its `CS:IP` to the
vector - "resume and do nothing" is not a park, and no later SIPI could start
the AP.

**It does not work, and the measurement says why.**  With it, the PI arm never
reaches the transfer:

* COM2 ends at `S3 resume: BSP re-launched into VMX non-root` followed by
  `CPU1: S3 WAKE: firmware SIPI vec=0x9F ... dropping it and leaving the AP
  parked`; there is no `S3 WAKE: 16-bit FACS transfer` line and no expiry line;
* COM1 ends at
  `Notify: PPI Guid: 96F5296D-05F7-4F3C-8467-E456890E0CB5, Peim notify entry
  point: 865598` - the `NotifyOnEndOfS3Resume() done!` line, the
  `Transfer to 16bit OS waking vector - 981D0` line and every kernel line never
  appear;
* the same is measured on `boot-ovmf-s3`'s PI arm (the launcher guest): it stops
  at the same point, i.e. a **required** gate goes red.

The firmware code this stalls in is `UefiCpuPkg/Library/MpInitLib/PeiMpLib.c`:

```c
mNumberToFinish = CpuMpData->CpuCount - 1;
WakeUpAP (CpuMpData, TRUE, 0, RelocateApLoop, NULL, TRUE);
while (mNumberToFinish > 0) {
  CpuPause ();
}
DEBUG ((DEBUG_INFO, "%a() done!\n", __func__));
```

`WakeUpAP` is the INIT-SIPI-SIPI to every AP (`Deliver INIT IPI` /
`Deliver Start Up IPI` in the Bochs log); `mNumberToFinish` is decremented by
the AP itself, in the *relocated* loop
(`UefiCpuPkg/Library/MpInitLib/X64/MpFuncs.nasm`):

```asm
AsmRelocateApLoopGenericStart:
    mov        rax, r9           ; CountTofinish
    lock dec   dword [rax]       ; (*CountTofinish)--
    mov        rax, [rsp + 40]   ; Cr3
    mov        cr3, rax
    ...
```

**There is no timeout in the wait**: `NotifyOnEndOfS3Resume` returns only when
every AP has executed that `lock dec`.  Dropping the firmware's SIPI guarantees
the AP never does, so the BSP spins forever and the transfer is never reached.
The design's premise - "the firmware does not need its AP; the OS will start it
later" - is false for this firmware.  **This is why the change is not in the
tree**: it would make the required PI arm red.  The AP half instead uses section
7.5's prescription, implemented in section 7.8.

Two related facts were measured on the way and are worth keeping:

* The SIPI really is the firmware's: dropping it left the firmware's *own*
  later INIT-SIPI-SIPI with `CPU 1 started up by APIC, but was not halted at
  that time`, i.e. the SIPI came from the firmware's MP start, not from the OS.
* With the drop, the OS never runs, so the firmware-SIPI classification cannot
  be tested against the OS's own SIPI in the same window from this side; the
  window/expiry design above is sound, but its *usefulness* is moot until the
  firmware's wait is satisfied.

### 7.4 Why the unfixed run reaches the OS at all - and why the AP is dead after

The unmodified behaviour launches the firmware's SIPI as if it were the OS's:
the AP runs the firmware's real-mode stub under the VM86 emulation, reaches
protected mode, runs the relocated loop, **executes the `lock dec`** (the
firmware's wait then completes, which is why the unmodified run does reach
`Transfer to 16bit OS waking vector - 981D0`), and then dies at the `mov cr3`
that follows: the firmware's own page table is not honoured by the launch's
shadow-paging state, the fetch after the CR3 switch faults, and the AP
triple-faults.  The fail-closed containment then parks the AP for good, so the
OS's later CPU1 bring-up has no AP to start (`CPU1 failed to report alive
state`, `Error taking CPU1 up: -5`).

That is the precise shape of the remaining defect: **the firmware's AP needs to
run its relocated loop to completion (or at least through the decrement and the
CR3 switch) and then survive as a halted, virtualized CPU that the OS's INIT can
re-park.**  The counterfactual log shows both halves of that sentence: the
decrement happens, the survival does not.

### 7.5 What the next attempt must do

The prescription below was written after the SIPI-drop attempt and is kept
verbatim because the fix in section 7.8 follows it and the failure it predicts
("the AP is dead after the decrement") is exactly what the reproduction shows.

Not a document fix, and not specific to that attempt:

1. **Make the firmware's relocated AP loop run under VMX** - the `mov cr3` to
   the firmware's AP page table must be honoured (the tables are valid firmware
   memory and guest physical == host physical, so pass-through is available),
   and the AP must reach its `cli; hlt` in a state our HLT handling can keep
   (`HandleHlt` parks it).  Then the firmware's wait completes *and* the AP is a
   live virtualized CPU.
2. **Then, and only then, the SIPI classification matters**: with the AP
   surviving, the window/expiry design in section 7.3 can be re-applied (or the
   OS's INIT can simply re-park the halted AP), and the containment becomes
   unreachable instead of load-bearing.
3. The containment stays as it is either way: a CPU that triple-faults must
   still be parked, not recovered by fabricating state.

### 7.7 Named limitations (recorded, not fixed)

The same audit found two behaviours that are **not** this task's to change.
Both were already verdicts in section 6; they are restated here as standing
limitations so that neither is an undiscovered risk and neither is mistaken for
the defect above.

**L1 (audit row 1) - `VmxEnterVm86RealMode` has the same instruction shape, and
today those instructions are skipped.**  The BSP firmware-BIOS thunk
(`PcdSse42HvVm86RealModeThunks`) runs as a CPL-3 VM86 guest.  EDK2's
`AsmThunk16._ToUserCode` clears `PE` and then executes `rdmsr`/`wrmsr`/`mov
cr4` - the same sequence, in the same order, as `AsmTransferControl` - and in
VM86 those `#GP` and the generic fallback **skips** them.  It is benign for a
16-bit BIOS call that does not need LME/PAE: the measured Windows path through
Claro/SeaBIOS works and is the strongest Windows evidence in the tree.  **But a
thunk that depended on the effect would silently misbehave** - the skip is
invisible to the thunk.  Not changed here on purpose (that path is not this
task's to disturb); the ring-0 view built for the S3 transfer is the model that
would fix it, once thunk segment loads are modelled.  A follow-up, not an
undiscovered risk.

**L2 (audit row 7) - the AMD-V PI path cannot work today:
`SvmCr0RejectLongModePe` refuses exactly the write `AsmTransferControl`
makes.**  The AMD-V CR0 classifier refuses `PE 1 -> 0` while `EFER.LME=1`, and
that is the 16-bit transfer's `mov cr0` (`PE=0, LME=1`).  It is fail-closed and
by name, not silent, and it does not block the shipping AMD-V path: the AMD S3
arm uses the **legacy** FACS wake chain (measured, `docs/S3_SVM_AP_RESUME.md`
section 4), so there is no regression.  An AMD-V PI S3 target would need that
classifier taught the same real-mode transition - a follow-up if such a target
ever matters.

### 7.8 The fix: the firmware's AP page table is transient - park the AP at its halt

Implemented and measured on the real Linux guest (`boot-linux-s3`, required).

**What the AP actually does (reproduced first).**  On the unmodified tree the
firmware's SIPI at vector 0x9F starts the AP, the VM86 stub leaves into
protected mode, and the relocated loop runs:

```
CPU1: SIPI vec=0x9F -> launch
CPU1 left VM86 at rip=0x35 -> protected mode
AP1: CR3 access=0 reg=1 value=0x800000   rip=0x3FFE5043   ; funnel
AP1: CR3 access=0 reg=0 value=0x3FFE1000 rip=0x3FFE200B   ; the loop's mov cr3
```

`0x3FFE200B` is `AsmRelocateApLoopGenericStart + 0x0B`:
`lock dec [mNumberToFinish]` at +0x03 (the firmware's
`NotifyOnEndOfS3Resume` wait is satisfied there), `mov cr3, [rsp+40]` at +0x0B,
`mov rsp, r8` at +0x0E.  The triple-fault register dump proves the rest ran:
`RSP=0x3FFE3F80` is exactly `mReservedTopOfApStack - 1*AP_SAFE_STACK_SIZE`
(0x3FFE4000 - 0x80, `AP_SAFE_STACK_SIZE=128`), so the stack was switched, and
`RIP=0x3FFE2030` is the loop's `jmp` after `cli; monitor; mwait`.  The loop took
the **MWAIT** path: EDK II's `RelocateApLoop` passes
`MwaitSupport = IsMwaitSupport()` (CPUID.01H:ECX.MONITOR), *not*
`CpuMpData->ApLoopMode` (which reads "AP Loop Mode is 1", the HLT mode), so on
this CPU the loop never reaches its HLT.  The AP is then natively halted in the
MWAIT state under the firmware's page table.

**Why it then dies.**  ~0.8 s later - after `S3INIT: WAKE-OK` and *before* the
kernel's INIT to CPU1 (Bochs log timestamps: the fault precedes
`Deliver INIT IPI`) - the AP's next fetch at RIP=0x3FFE2030 faults, and the
firmware IDT cannot take the fault: the page table's `PML4[0]` is **0** by then
(the driver's entry-failure dump printed `CR3[0..3] = 0`), and the IDT at
`0x3FFF80F0` is not mapped by that CR3 either, so the #PF double-faults and
triple-faults.  The fail-closed AP containment parks the CPU, and the OS's later
INIT-SIPI-SIPI has no AP: `CPU1 failed to report alive state`,
`Error taking CPU1 up: -5`, `GUEST: S3-FAIL`, `S3-OK` never printed.

The page table is *gone* because it is **transient firmware memory that the OS
overwrites**: the S3-resume PEI allocates it from ACPI NVS (e820:
`0x3FF70000-0x3FFFFFFF` is ACPI NVS; the loop/stack is at 0x3FFE2000, the page
table at 0x3FFE1000), and Linux snapshots ACPI NVS before suspend and writes the
snapshot back on resume - `ACPI: PM: Saving platform NVS memory` /
`ACPI: PM: Restoring platform NVS memory` (COM1, 6.673 s).  The allocation did
not exist when the snapshot was taken, so the restore zeros it.  The AP is left
executing under a page table that is not its own and does not survive the OS.

**The fix.**  The `mov cr3` is honoured exactly as the prescription requires -
no refusal, no skip; the AP runs the firmware's own page table and its own
stack.  What changes is where it stops: while the BSP's `S3WakeTransferArmed`
window is open (i.e. the SIPI *is* the firmware's own S3-resume MP wake),
`SipiEmulateAndLaunch` arms **HLT and MWAIT exiting** instead of retiring the
firmware HLT watch (`VmxArmS3FirmwareApHalt`), and the first HLT/MWAIT becomes
the `WAIT_FOR_SIPI` park (`VmxParkS3FirmwareAp`):

* the `lock dec` already satisfied the firmware's wait - nothing here delays the
  transfer;
* the parked CPU executes nothing, so the firmware page table is never
  dereferenced again; the park keeps the guest-visible state the loop produced
  (`CR3`, `CR0`, `CR4`, RIP retired past the halt), which is why nothing is
  falsified guest-side - the difference is only that a halted CPU is
  virtualized instead of natively halted, and a halted CPU has no observable
  difference;
* the state machine is put in the cold-boot park shape (`ApState=0`,
  `SipiPark`, `WaitForSipi`), so the OS's INIT keeps the park and its
  `INIT-SIPI-SIPI` starts the CPU through the proven `Sipi.c` path - the SIPI
  classification of section 7.3 is **not needed**;
* the fail-closed containment is untouched: a CPU that triple-faults is still
  parked and the platform is not reset.

If the processor refuses the HLT/MWAIT exiting bits the launch says so by name
and the AP would halt natively - the defect returns loudly, not silently.

**Measured chain on this tree** (`boot-linux-s3`, 2 vCPU, real Linux 6.10.14,
OVMF built from the fixed tree; the official `assert-rig.ps1 -Mode linux-s3` passes
on these captures):

```
CPU1: SIPI vec=0x9F -> launch                       (firmware's own AP wake)
CPU1: S3 firmware AP: HLT/MWAIT exiting armed for the firmware's relocated loop
AP1: CR3 access=0 reg=0 value=0x3FFE1000 rip=0x3FFE200B   (the loop's mov cr3)
CPU1: S3 firmware AP: firmware loop halted at rip=0x3FFE2030 -> WAIT_FOR_SIPI park
S3 WAKE: 16-bit FACS transfer -> RING-0 real-mode view   (wait completed)
CPU1: SIPI vec=0x98 -> launch                       (the OS's own trampoline)
smpboot: Booting Node 0 Processor 1 APIC 0x1
CPU1 is up
S3INIT: WAKE-OK (suspend returned 0x0)
GUEST: S3-OK cpu1_online=1 online=[0-1]
GUEST: DONE
```

No `triple fault contained`, no `FATAL-HALT`, no `CPU1 failed to report alive
state`, no `GUEST: S3-FAIL`.  `assert-rig.ps1` reports
`RIG ASSERTION: PASS - KAT 269/0, Linux 6.10 guest, 2-vCPU ACPI S3
suspend/resume through the Bochs wake-vector patch, AP parked and cpu1 back
online, no crash markers`.

**Hosted run of the required arm**: green on every step, with the arm's own
annotation:
`KAT 269/0 | smp: Brought up 1 node, 2 CPUs | GUEST: entry build=s3 |
S3INIT: WAKE-OK (suspend returned 0x0) | GUEST: S3-OK cpu1_online=1
online=[0-1] | ... | RIG ASSERTION: PASS`.  `boot-ovmf-s3` (both chains) is
green in the same run; the AMD-V S3 cycle also passes locally.

## 8. Proved, inferred, and what remains

**Proved in Bochs**: a real Linux 6.10.14 guest completes ACPI S3 on the PI
resume path - OVMF takes the **16-bit** `AsmTransferControl` transfer, the
transfer runs at ring 0, the OS's own wake vector executes under the hypervisor
(`S3INIT: WAKE-OK`), the firmware's own relocated AP loop runs under VMX, its
halt is parked for the OS, the OS's `INIT-SIPI-SIPI` brings CPU1 back
(`CPU1 is up`, `GUEST: S3-OK cpu1_online=1`, `online now = [0-1]`), and the
fail-closed containment marker is absent.  The legacy FACS chain and the
launcher (32-bit vector) S3 arms were re-run green, and the **AMD-V S3 cycle**
was re-run green on `turion64_tyler` with a locally built `BX_SUPPORT_SVM=1`
Bochs (`VMRUN -> guest at CS:IP 9C00:0000`, guest marker reached) - no
regression on either S3 backend.

**Inferred / emulator-only**

* Silicon: nothing here is board evidence.  No S3 cycle has ever run on the
  target board, on either backend.
* **The ACPI-NVS overwrite is measured on the OS side, not traced to the byte**:
  the page table is inside the kernel's ACPI-NVS range (e820 and the two PM
  messages), the allocation postdates the snapshot, and the page is zero by the
  time of the fault.  Which write zeroed it is not instrumented; the fix does
  not depend on it (the AP does not execute under that table at all).
* `EFER.LME` during the transfer window: hardware has `LME=1, LMA=0, PE=0,
  PG=0` for the few instructions between the `mov cr0` and the `wrmsr`.  The
  view presents `LME=0` (the same choice the VM86 thunk and wake entries make),
  because the real `CR0.PG` cannot be 0 without Unrestricted Guest.  The
  transfer's read-modify-write ends in the state hardware reaches, but the value
  its `rdmsr` *reads* differs in that one bit.  A guest that inspected LME in
  that window would notice.
* `RFLAGS.IF` is forced to 0 in the window (the platform enters a wake vector
  with interrupts disabled; real-mode IVT delivery is not modelled there).  The
  log names the case if the guest had `IF=1`.
* A real chipset/firmware entering at the FACS vector, ACPI-NVS restoration
  racing the FACS patch, and a real OS's own wake trampoline remain silicon
  questions (`docs/S3_VTX_AP_RESUME.md` §6).
* The AP park page address is chosen by the firmware allocator; the republish
  makes the content right, but a firmware that reuses the page *after* the
  re-park (between the republish and the OS's own INIT-SIPI) would still win.
  Not observed, not impossible.
* **Attribution of the 0x9F SIPI to the firmware is by vector and by timing**,
  not by a stack trace: it is neither the driver's park vector (0x9E) nor the
  OS's trampoline (0x98/0x99 this guest), it arrives after the re-arm and before
  the transfer, and OVMF is the only code running on the BSP at that moment.
* **The firmware's requirement is code, not inference**:
  `UefiCpuPkg/Library/MpInitLib/PeiMpLib.c` `NotifyOnEndOfS3Resume` waits with
  no timeout for every AP's `lock dec` in `X64/MpFuncs.nasm`
  `AsmRelocateApLoopGenericStart`.  That is why "leave the AP parked" cannot
  work, and why the unfixed run reaches the OS at all: the AP decrements before
  the `mov cr3` that kills it.
* The window/expiry design in section 7.3 is sound in itself, but implementing
  it on top of a firmware that needs its AP is not: it was measured, not
  shipped.

**WinPE**: the flat WinPE S3 arm measures the same
class.  The real WinPE guest (flat `winpe off`, 2 vCPU) published
`FACS+0x0C=0x1000` and `FACS+0x18=0` - the legacy 16-bit form Linux publishes -
and the shared publish sets FACS+0x0C to the stub and **zeroes**
X_FWV, so OVMF's `S3Resume2Pei` takes `AsmTransferControl` and enters the stub
in real mode.  On VT-x that is the ring-0 real-mode view above; on AMD-V the
stub is entered natively (real mode at CPL 0).  So the statement that Windows
normally publishes the 64-bit `XFirmwareWakingVector` does not hold for this
WinPE guest: it takes the 16-bit transfer.  The passing cycle is in
`docs/WINPE_VGPU_S3.md` §3.21.

## 9. Files

* `VmxExit.c` - `VmxEnterWakeReal` (the ring-0 real-mode view),
  `VmxWakeRealModeGp` (its `#GP`: real-mode far-transfer decode, handoff or
  halt), `VmxEnterWakeVm86Vector` (the shared VM86 wake-guest entry; the legacy
  `VmxEnterWakeVm86` is now its wrapper), the `S3WakeTransferArmed` routing in
  `HandleCrAccess`, and the runaway-skip tripwire.  **Section 7.8:**
  `VmxArmS3FirmwareApHalt` (keep/arm HLT+MWAIT exiting for the firmware's S3
  AP), `VmxParkS3FirmwareAp` (its first HLT/MWAIT becomes the WAIT_FOR_SIPI
  park), and the two dispatcher hooks (`HandleHlt`, the MWAIT case).  **The
  section-7.3 AP-SIPI-drop change (`VmxS3ParkedSipiIsFirmware`, the expiry check
  in `VmxExitDispatch`) is not in this tree**; section 7.8 does not need it.
* `Sipi.c` - `SipiEmulateAndLaunch`: an OS launch still retires the firmware HLT
  watch; a launch inside the BSP's `S3WakeTransferArmed` window arms it instead.
* `S3Resume.c` - `S3VmxReArm` arms `S3WakeTransferArmed`; `S3FillParkSlot` /
  `S3RepublishParkSlots` (the AP park page after the reset).
* `Internal.h` - `WakeRealMode`, `S3WakeTransferArmed` and `S3FirmwareAp`
  context fields and their contract.
* `.github/workflows/rig.yml` - **`boot-linux-s3` is required from section 7.8**
  (`continue-on-error` removed): the AP half is green and measured, so the arm
  gates; `boot-ovmf-s3` remains required for both resume chains.
* `.github/scripts/assert-rig.ps1` - the `linux-s3` mode asserts the ring-0
  view, the far-jump handoff, the park-slot republish, `WAKE-OK` and
  `S3-OK cpu1_online=1`, and forbids `REFUSED` / `RUNAWAY SKIP LOOP` /
  `GUEST: S3-FAIL`.
* Evidence lives under `tmp/` (not committed): the reproduction and
  section-7.8 runs in `tmp/fix-s3-firmware-ap-loop/out/`; the counterfactual and
  attempted-fix runs in `tmp/fix-s3-ap-sipi-window/`; the OS-half proof in
  `tmp/s3-linux-real-os/evidence/`.

## History notes

### Measured result of the SIPI-drop attempt (previous round)

`boot-linux-s3`, `boot-ovmf-s3` (both chains) and the AMD-V cycle on the
SIPI-drop tree:

* `boot-linux-s3` on the unmodified tree: unchanged from the previous round -
  `S3INIT: WAKE-OK`, then `CPU1 failed to report alive state`,
  `GUEST: S3-FAIL`, `triple fault contained`, `FATAL-HALT code=0xEE`.  This is
  the counterfactual of the attempted fix and the reason the arm was not then
  gating.
* `boot-ovmf-s3` **legacy FACS chain**: green - the guest's own resume blob runs
  (`AMG4PEC3LKRV346573534476483200006578M334E4753`), no containment line.
* `boot-ovmf-s3` **PI chain**: green on the reverted tree (`M334E4753` reached;
  the run that stalled in `NotifyOnEndOfS3Resume` was the fix, and was
  reverted).
* **AMD-V S3 cycle** (`turion64_tyler`, 2 vCPU, legacy chain, a locally built
  Bochs with `BX_SUPPORT_SVM=1`): green - `S3-SVM: VM_CR=0x0 SVMDIS=0 LOCK=0`,
  `SVM re-enabled ... EFER=0x1500 (SVME=1)`, `VV capture cache invalidated`,
  `AP re-park: 1/1 AP(s) back under SVM`, `invariant holds - guest_visible_cpus=1`,
  `VMRUN -> guest at CS:IP 9C00:0000` and the guest marker
  `AMG4PEC3LKRV00010800000020011789FBFFM334E4753`.  No regression there.
* `boot-ovmf-s3`'s PI arm is the gate that would have caught this: it did.

The hashes of every firmware, the guest and the emulator used are in section 5;
the captures and Bochs logs live under `tmp/fix-s3-ap-sipi-window/out/` (not
committed).  The section-7.3 AP-SIPI-drop change was implemented in a previous
worktree and reverted; `boot-linux-s3` stayed `continue-on-error` for that round,
and the AP half stayed open until section 7.5's prescription was implemented in
section 7.8.

### Provenance moved out of the body

* 2026-12-20: three suspend/resume cycles were added; the three-cycle arm was
  green as rig run `50714417895`.  The split COM2 line was measured on run
  `4c69d9f` (cycle 1 clean, cycles 2/3 split).  The legacy FACS path had been
  green since 2026-12-12.
* The first hosted run of the required arm was `rig` run `49025087348`, job
  `150799479104`, green on every step; `boot-ovmf-s3` was green in the same
  run and the AMD-V S3 cycle was re-run green locally.
* 2026-12-20: the flat WinPE S3 arm measured the same class.  The earlier
  counterfactual was the `a763bb0`/`36bd96b` flat AMD-V chain, where the
  publish still wrote the stub into both fields: OVMF took `AsmDisablePaging64`
  and the stub died on its first `movw %ax,%ss` (`load_seg_reg(SS): not
  writable data segment`).  The passing cycle, including the AMD-V BSP
  wake-VMCB selector defect the 16-bit transfer exposed (`d24a76c`), is in
  `docs/WINPE_VGPU_S3.md` §3.21.
* The park-page fix in 7.1 was made in the same round as the 7.8 fix; the
  SIPI-drop attempt and its reverted fix in 7.2-7.5 and the history note above
  are from the previous round, whose prescription was implemented in 7.8.
* An earlier run took the other re-park shape - the INIT-exit park satisfied the
  re-park and no `sending the park SIPI` line appeared - and failed identically
  on the same 0x9F SIPI; the re-park shape was not the defect, the
  classification was.
* The 7.8 fix was landed with `boot-linux-s3` required from that commit.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-21 | c88ea48 | docs: three suspend/resume cycles in every S3 test - all four cells green on fd88f7d |
| 2026-12-20 | 43c46a1 | winpe: require the flat S3 cells; assert the flat AMD-V cell in SVM mode |
| 2026-12-12 | fc88c59 | docs(s3): record the required arm's first hosted run; scope the 7.3 tense to that round |
| 2026-12-12 | c162994 | S3: park the firmware's relocated AP at its halt so the PI resume's AP survives |
| 2026-12-12 | d301372 | docs(s3): record why the PI AP-SIPI window cannot work, and two audit limitations |
| 2026-12-12 | ec1b9bc | S3: run OVMF's 16-bit FACS transfer in a ring-0 real-mode view |
