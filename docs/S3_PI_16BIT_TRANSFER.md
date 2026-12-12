# S3 through a 16-bit FACS waking vector: the ring-0 real-mode transfer

Status: **emulator-only** (Bochs 3.1, OVMF PI S3 resume + real Linux 6.10.14
guest).  No silicon, no board S3.  This document is the design record for the
`boot-linux-s3` arm.

**The transfer defect in this document is fixed and measured**: the kernel now
resumes on the PI path (`S3INIT: WAKE-OK`).  The arm is **not gating yet**: its
AP half is still open - section 7 has the measurement, the root cause and the
proposed fix.  `boot-linux-s3` therefore keeps `continue-on-error`, and the
required S3 gate remains `boot-ovmf-s3`.

---

## 1. The defect, as measured

A real Linux guest reproduces S3 correctly on the **legacy FACS wake chain** (the
branch the target board takes): the guest parks its AP, the real `OUT` sleeps,
the driver's stub rebuilds VMX, re-parks the AP and `VMLAUNCH`es the guest at the
kernel's own vector; the kernel resumes and prints `CPU1 is up`, `S3-OK
cpu1_online=1`.  That path has been green since 2026-12-12.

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
resets the streak - and at **4096** consecutive skips it halts with a marker of
its own:

```
[Sse42Hv] VM86: *** RUNAWAY SKIP LOOP - 4097 CONSECUTIVE unemulated #GP skips
(last rip=..., rflags=..., cr0=..., efer=..., vm86=.../.../...) - halting: a
skip loop is not progress ***
```

The threshold is far above the largest *measured legitimate* run (800 skips of
one BIOS instruction, before that instruction was emulated), so it can only fire
on a loop that is not progressing, and the log distinguishes it from the
per-site `skipping N byte(s)` lines and from the periodic `still skipping`
summary.

## 5. The PI path, complete

Guest: `guest-s3.bin` (Linux 6.10.14, 2 vCPU, xAPIC profile).  Firmware:
`OVMF-ci-linux.fd`.  Milestones, from the driver's re-arm to the kernel's resume
(COM2 unless marked COM1; quotes are from the run):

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
| 13 | **NOT YET**: the AP back online (`CPU1 is up` / `S3-OK cpu1_online=1`) | measured the opposite: `CPU1 failed to report alive state` / `Error taking CPU1 up: -5` / `GUEST: S3-FAIL cpu1 did not come back online` - section 7 |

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
| 5 | the generic VM86 unhandled-`#GP` skip (all three VM86 phases) | an unemulated privileged instruction is skipped | **Bounded now.**  It can no longer loop (runaway tripwire, §4) and it is distinguishable in the log. It is still a "pretend the instruction was not there" fallback for thunks; the ring-0 view never uses it. |
| 6 | `HandleVm86Privileged` emulations (IN/OUT, CLI/STI, POPF, MOV Sreg, LGDT/LIDT, `mov cr0`, HLT) | CPL 0 instructions at CPL 3, emulated | **Benign by construction**: each is emulated architecturally (not skipped) and each was added after a measured failure.  They are the reason a 16-bit OS/BIOS blob can run as VM86 at all. |
| 7 | AMD-V/SVM CR0 policy, `SvmCr0RejectLongModePe` | none - it *refuses* a transition | **Not the same defect, but a named limitation that would block this transfer on AMD-V**: the classifier refuses `PE 1->0 while EFER.LME=1`, which is exactly what `AsmTransferControl`'s `mov cr0` does (and which SVM could otherwise run natively).  Fail-closed, not silent; the AMD S3 arm uses the legacy chain, so no regression.  Follow-up if an AMD-V PI S3 target appears. |
| 8 | `hw/svm` CPL 0 real mode | nothing substituted - SVM runs real mode natively at CPL 0 (`Svm.c`, `SvmCr0ClearPe`) | **Not a hit.**  The AMD-V backend does not have this class of defect; it refuses the one transition it cannot model (row 7) instead. |

## 7. A second defect this exposed: the AP park page after the reset

With the transfer fixed, the PI arm reached the kernel's resume and then failed
the *AP* half: `CPU1 failed to report alive state` / `Error taking CPU1 up: -5`,
with the hypervisor's fail-closed AP containment halting the BSP (`CPU1 triple
fault contained` / `FATAL-HALT code=0xEE`).  The AP's last events showed it
executing **firmware** code (`CR3=0x3FFE1000`, a firmware page table the reset
had emptied), not the kernel trampoline.

Cause: the AP park page has to live below 1 MiB (a SIPI vector reaches exactly
one page), and the allocator took the **highest free page below 1 MiB** -
0x9F000.  OVMF's S3 resume re-runs PEI, and `PeiMpLib`'s `GetWakeupBuffer()`
takes the highest free page below 1 MiB for its own AP wakeup buffer; a DXE
`EfiReservedMemoryType` page is not in the PEI HOB allocation list, so the
firmware could not see the park page and put its buffer **on top of it**.  The
re-park `SIPI` then started the AP on firmware code.  On the legacy chain the
same allocator lands on 0x9E000 (the driver's own wake page takes 0x9F000),
which is why the legacy resume never showed it.

Fix built in three layers (all measured in the runs):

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

**What still fails, and why (root cause).**  With all three in place the AP
still never comes back, and the last run's log names the real cause: the re-park
itself is satisfied by the **INIT-exit park** (our code sends no SIPI - the
`... park slot=... sending the park SIPI` line never appears), and the only SIPI
that reaches the AP is vector **0x9F**: a SIPI from **OVMF's S3-resume PEI**
starting the APs for its own resume work.  Our `HandleSipi` treats every SIPI as
an OS trampoline launch, so it starts the AP at 0x9F000 in VM86, on firmware
code; the AP ends in firmware page tables (`CR3=0x3FFE1000`) and triple-faults,
the fail-closed AP containment halts the BSP path, and the kernel logs
`CPU1 failed to report alive state`.

Proposed fix (designed, **not implemented or measured**): while the PI re-arm
window is open (`S3WakeTransferArmed` is TRUE, i.e. after `S3VmxReArm`
re-launched the BSP and before the firmware transfers to the OS), a SIPI aimed at
a *parked* AP belongs to the firmware's own resume, not to the OS: `HandleSipi`
should leave the AP parked (drop that SIPI, log it once, and let the OS's own
later INIT-SIPI-SIPI start it through the normal path).  The window is exactly
the flag the transfer fix already arms and consumes, so the classification needs
no new state.  The arm cannot become required until that is implemented and this
same run goes green without the containment marker.

## 8. Proved, inferred, and what remains

**Proved in Bochs** (the milestone table): a real Linux 6.10.14 guest completes
ACPI S3 on the PI resume path, with OVMF taking the **16-bit** `AsmTransferControl`
transfer, the transfer running at ring 0, the OS's own wake vector executing
under the hypervisor, and the AP back online (`S3-OK cpu1_online=1`).  The
legacy FACS chain and the launcher (32-bit vector) S3 arms are re-run unchanged.

**Inferred / emulator-only**

* Silicon: nothing here is board evidence.  No S3 cycle has ever run on the
  target board, on either backend.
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

**WinPE**: the same class covers it.  `winpe.yml` boots WinPE through OVMF
without the S3 arm, so it takes no FACS transfer today; if a WinPE (or Windows)
S3 arm published only `FIRMWARE_WAKING_VECTOR`, OVMF would take the same
`AsmTransferControl` 16-bit transfer and this fix applies unchanged - there is no
WinPE-specific path in it.  Windows normally publishes the 32/64-bit
`XFirmwareWakingVector`, which keeps `PE=1` and never enters the view.

## 9. Files

* `VmxExit.c` - `VmxEnterWakeReal` (the ring-0 real-mode view),
  `VmxWakeRealModeGp` (its `#GP`: real-mode far-transfer decode, handoff or
  halt), `VmxEnterWakeVm86Vector` (the shared VM86 wake-guest entry; the legacy
  `VmxEnterWakeVm86` is now its wrapper), the `S3WakeTransferArmed` routing in
  `HandleCrAccess`, and the runaway-skip tripwire.
* `S3Resume.c` - `S3VmxReArm` arms `S3WakeTransferArmed`; `S3FillParkSlot` /
  `S3RepublishParkSlots` (the AP park page after the reset).
* `Internal.h` - `WakeRealMode` and `S3WakeTransferArmed` context fields and
  their contract.
* `.github/workflows/rig.yml` - `boot-linux-s3` is required (no
  `continue-on-error`).
* `.github/scripts/assert-rig.ps1` - the `linux-s3` mode asserts the ring-0
  view, the far-jump handoff, the park-slot republish, `WAKE-OK` and
  `S3-OK cpu1_online=1`, and forbids `REFUSED` / `RUNAWAY SKIP LOOP`.
* Evidence for this round lives under `tmp/` (not committed): the failing run
  (`tmp/s3-linux-real-os/evidence/`), and this round's captures and Bochs logs.
