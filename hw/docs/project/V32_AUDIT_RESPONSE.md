# V32 audit response — VM86-only interrupt exiting, production debug level, decode/sync/FPU fixes

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Branch: `v32-interrupts` in `work\Sse42HvDxe-v32`, rebased onto `47a7ba4`
(master after the sse41-full merge + `PcdSse42HvS3TestArm`).
Private package/build: `edkenv\edk2\Sse42HvV32` via `tools\build_v32.ps1`
(profiles `prod`, `diag`, `lin`, `s3test`, `base`).  No shared package, DSC,
container or output directory is written by it.

This document records WHAT changed, WHY it is safe, and the evidence.  It is a
decision record: read the "not exercised" section at the end before relying on
any of it.

## A1. External-interrupt exiting is now a VM86-only feature

### Premise check (done first, as required)

There is no `HOST_RFLAGS` VMCS field: VM exit loads RFLAGS with `0x2`
(IF=0) by architecture, and the host root-image code never executes STI.  The
only POPF/IRET instructions in `VmxExitAsm.S` are the #GP and NMI handlers
restoring the flags the CPU pushed while IF was already 0.  So a maskable
interrupt arriving during root stays pending in the local APIC's IRR and the
next VM entry lets the guest take it natively.

Verified empirically as well: the diag build samples the root RFLAGS once per
exit (`VmxRootRflags`, `PcdSse42HvExitStats` only).  Across the diag runs
(~178,000 exits in `v32_diagclover2` + `v32_diagovmf2`) the counter
`ROOT-IF-SET` is **0**.  The old comment's justification ("otherwise an
interrupt during VMX root is delivered to the host IDT, whose fatal sink
halts the machine") only holds with IF=1 and is wrong for this root context.

### Change

* `VmxSetupVmcsControls`: `PIN_EXTERNAL_INTERRUPT_EXITING` is no longer
  requested; `EXIT_CTRL_ACK_INTR_ON_EXIT` is no longer set at setup.
  `PIN_NMI_EXITING` stays unconditional (NMI is not maskable by IF).
* New `VmxSetVm86InterruptArming(CpuIndex, Enable)` (Vmx.c): moves the pin bit
  and the ACK-on-exit bit together, all-or-nothing, verified by read-back.
* The dispatcher tail arms them when any of `GuestVm86Mode`,
  `SipiVm86Guest`, `WakeVm86Phase` is true and disarms when the last one goes
  false (cached in `Ctx->IntrExitArmed`; steady-state cost is one compare).
  A queued ACKed vector is NOT abandoned on the way out: interrupt-window
  exiting stays armed until the queue drains.
* The S3 wake path calls the arming helper explicitly before its VMLAUNCH
  (it bypasses the dispatcher tail).
* Capability-driven fallbacks: a part that forces the pin bit on is reported
  once and keeps the old intercept-everything behaviour; a part without
  ACK-on-exit leaves both off rather than ACK-less.

### Evidence

* Rig VMCS read-back: initial pin ctrls `0x1E` (NMI bit 3 set, ext-int bit 0
  clear); during VM86 `pin=0x1F exit=0x3EFFB` (ACK bit 15 set); on leave back to
  `pin=0x1E exit=0x36FFB`.  `v32_diagclover2` logged 6 arm/disarm cycles,
  `v32_diagovmf2` logged the AP SIPI-VM86 arming.
* Exit-reason heartbeats with the feature armed show **no reason-1 exits**
  (reasons seen: 0,3,4,10,12,28,30,31,32).
* Motivation measured on the previous build: the last Windows heartbeat
  (`symbols/kd/v31w2/com2_w_v31w2.out`) had **46,700 reason-1 exits out of
  450,000** (10.4%) during one 900 s boot; those exits, their ACK, queue and
  re-inject path are now off the long-mode path.
* Windows A/B (fixed vs pristine `329eaf8` baseline, same media/recipe,
  900 s, content-aware crash detector): see the final section / the task
  report for counts.

## A2. Production debug level and hot-path printing

* `PcdDebugPrintErrorLevel` was `0x80000040`.  Verified against
  `MdePkg/Include/Library/DebugLib.h`: `DEBUG_INFO = 0x40`, `DEBUG_WARN = 0x02`,
  `DEBUG_ERROR = 0x80000000`.  So the old value enabled ERROR **and INFO**
  (not WARN) — the earlier note "WARN is filtered" was right, "INFO is off"
  was wrong.  Shipped value is now `0x80000000`.
* New feature PCDs (default FALSE): `PcdSse42HvExitStats` gates the per-2000-
  exits heartbeat, the root-RFLAGS.IF sampling and the storm dump;
  `PcdSse42HvHotPathTrace` gates the CR3 read/write trace that used to print
  at DEBUG_ERROR every 4096th CR3 access.  A production image contains no
  periodic exit-path output.
* Removed/bounded other VM86-path floods found while measuring:
  * the benign `GUEST_IA32_EFER` VMWRITE failure was logged on every EFER/LMA
    transition (2,522 lines per S3 cycle).  The write is still attempted every
    time (support differs per VMCS — a global "unsupported" cache broke CPU1
    cold boot and was caught by the rigs); only the repeated log is suppressed.
  * the per-LGDT/LIDT VM86 trace (775–1,300 lines per Clover boot) is bounded
    to 8 + 1/1024.
  * periodic "still skipping" VM86 #GP repeats are INFO now; the first 8 sites
    stay ERROR.
* Measured effect (serial time = bytes x 10 bits / 115200):
  * Clover 1-CPU S3 cycle: COM2 293,072 B -> 52,566 B (25.4 s -> 4.6 s of root
    serial), wall 150.6 s -> 92.1 s, same `S3INIT: WAKE-OK`.
  * Clover 2-CPU /init: COM2 348,413 B -> 49,584 B, wall 136.0 s -> 101.6 s.
  * Windows boot (fixed arm): 48,489 B COM2, no heartbeat lines and no CR3
    trace lines (baseline had 225 heartbeats / 26 CR3-trace lines in 76,156 B).

## B1. Real 32-bit compatibility decode mode

The decoder had two modes (16-bit vs long); `CS.L=0, D=1` (32-bit compat /
WOW64 / the firmware's 32-bit SIPI and S3 phases) fell into the long-mode
decoder, where `mod=00 rm=101` is RIP-relative.  A 32-bit `popcnt eax,[abs]`
style instruction therefore read the wrong address.

* `X86_DECODE_MODE_64/16/32`, derived from CS.L/CS.D per exit.
* 32-bit mode: default operand 32 / address 32, `67` selects the 16-bit
  addressing forms, **no REX** (0x40..0x4F are INC/DEC), `mod=00 rm=101` is an
  absolute `[disp32]`, base/index/offset truncate to 32 bits, and DS/SS bases
  are read from the VMCS (real in legacy 32-bit mode).
* KATs added and passing (126 PASS / 0 FAIL total): `POPCNT32_MEM_ABS_MODE32`
  and `POPCNT32_MEM_ABS_DSBASE_MODE32`.  On master, the same encoding decodes
  through the RIP-relative branch (`Emulator.c:820` in `329eaf8`).

## B2. Field-wise publication after APs are live

`S3ResumeInit` called `VmxHostSyncState()` after `StartupAllAPs`, copying all
64 whole contexts over the relocated copy that already owns live AP state
(`WaitForSipi`, `SipiPark`, `ApState`, shadow fields).  Replaced with
`S3PublishArmState()`, which publishes exactly the fields the S3 arming owns
(wake-chain addresses, S3Armed, S3NumCpus, Present, ApicId, park slot/VMCS
addresses).  `HandleSipi`'s activity-state fallback is untouched.

The 2-CPU S3 recipe on `47a7ba4 + v32` still reproduces the pre-existing
`cf7a3da` regression (`WAKE-OK`, `CPU1 failed to report alive state`,
`GUEST TRIPLE FAULT rip=0xFF65`), so B2 is **not** the fix for that bug; what
it does verify is that AP cold boot and the wake arm are unaffected (2 CPUs at
cold boot, arm lines present).  Recorded in
`docs/S3_REAL_HARDWARE_UNVALIDATED.md`.

## B3. Instruction-boundary state after emulation

* After a successful emulation the STI/MOV-SS shadow
  (`GUEST_INTERRUPTIBILITY` bits 0:1) is cleared — the CPU would have cleared
  it when the emulated instruction retired.
* `RFLAGS.TF` is honoured: a #DB is delivered at that boundary with TF cleared
  first (a trap, so RF is not set).
* When a fault is re-injected for an emulated instruction (#PF/#GP/#UD from the
  guards or the walker), RF is set in the delivered RFLAGS image, matching what
  hardware pushes for a fault.  Written through both the shadow and the VMCS
  because the VM86 phases are exempt from the generic write-back.

## B4. FXSAVE64 / FXRSTOR64

EDK II's `AsmFxSave`/`AsmFxRestore` are the legacy 32-bit forms even on x64;
used around every VM exit they truncated the guest's x87 FIP/FDP to 32 bits.
Added `VmxFxSave64`/`VmxFxRestore64` (fxsave64/fxrstor64) and use them for the
exit-entry snapshot, XSAVE/XSAVEOPT/XGETBV emulation and the KATs.  The legacy
region is built in the guest's layout: 64-bit guest -> 64-bit FIP/FDP and
XMM0..15 at 0xA0..0x19F; 32-bit compat guest -> 32-bit FIP/FDP, 0x10..0x17
reserved zero, XMM8..15 window zeroed and never read back.

## C. Smaller audit items

* C2.3 CR0.CD/NW: the read shadow now carries exactly what the guest wrote
  (previously the host-owned CD/NW were preserved in the shadow too, so a
  guest read-back disagreed with its write; Windows' MTRR/PAT sequence cares).
  The REAL CR0 still keeps the host value.
* C2.4 VMCS address fields: MSR-load/store list and I/O + MSR bitmap addresses
  are translated with `VmxHostVaToPa` instead of being stored as virtual
  addresses that only work because DXE happens to be identity-mapped.
* C2.5 IDT-vectoring info re-injection: **not implemented**.  It is
  unreachable in long-mode production and would need a delivery-order rework
  in the VM86 #GP path; left as a documented gap rather than a guess.
* C1.4 per-exit CPUID overhead: **not measured** this round (no number, so no
  change).  The concrete hot-path number produced is A2's serial volume.
* INVLPG exiting: **refuted**.  The primary controls read back as
  `0x1601E172` on the rigs — bit 10 (INVLPG exiting) is clear; CR3 load/store
  are the only memory-management exits armed.  There is no per-INVLPG exit to
  remove.

## D. The `IA32_VMX_MISC` bit-8 hardware claim

The code (four comments) asserted that real Penryn/Wolfdale has
`IA32_VMX_MISC` bit 8 = 0, i.e. that the WAIT_FOR_SIPI activity state is
"Bochs only".  The audit reads a real Wolfdale value of `0x403C0` (bits 6/7/8
set -> WAIT_FOR_SIPI supported).  That claim is second-hand and was NOT used to
change behaviour; the driver already reads the MSR and implements both
branches.  What was fixed is the documentation: `Vmx.c`, `VmxHost.c`,
`VmxExit.c`, `Internal.h` and the S3/hand-off docs now state a capability test
and record the contradiction and its unverified status (see
`docs/S3_REAL_HARDWARE_UNVALIDATED.md`, "Hardware fact check").

## Verification summary

* Builds: `prod`, `diag`, `lin`, `s3test` — rc=0, 0 compiler warnings each.
* KAT: 126 PASS / 0 FAIL (includes the two new B1 tests and all XSAVE ones).
* Rigs on the final tree (`47a7ba4 + v32`):
  * OVMF 2-CPU `/init`: GREEN, 2 CPUs up (91.9 s).
  * Clover 2-CPU `/init`: GREEN, 2 CPUs up (101.6 s).
  * Clover 1-CPU S3: GREEN, `S3INIT: WAKE-OK` (92.1 s).
  * Clover 2-CPU S3 (test arm): RED-CPU1-LOST, the known `cf7a3da` signature
    (`rip=0xFF65`), unchanged by v32.
* Windows A/B (same media `55FD134B...`, same config `bc_w_run_shell3.txt`,
  same 900 s budget, content-aware `crash_detect.py`):
  * **fixed arm (329eaf8 + A1/A2), frozen container `CF041EF2...`: 0 crashes
    in 3 boots** — `v32a1` CLEAN (900.1 s), `v32a2` CLEAN (905.4 s), `v32a3`
    CLEAN (910.4 s).
  * **baseline arm (pristine 329eaf8), frozen container `0CB03C90...`: 1 boot,
    CLEAN** (`v32b1`, 900.3 s).  The shared master image
    `bochstest\winpe_usb4_ctl.img` was deleted by another agent at ~19:20, so
    the planned N=3 baseline arm could not be completed (only guest-written
    copies of the media remain, and there is no ISO to rebuild it).
  * Recorded baseline on the same media/recipe from the afternoon campaign:
    `v31w1` CRASH, `v31w2` CRASH, `v31w3` CLEAN — **2 crashes in 3 boots**
    (the task's 2/3 baseline).  Pooled same-media pre-fix evidence is therefore
    **2 crashes in 4 boots** (50%).
  * Honest reading: 0/3 vs 2/3 is suggestive, not significant (Fisher exact,
    one-sided, ~0.2); the 2-CPU S3 and rig results above are independent
    evidence about correctness, not about this crash.
  * Caveat on "CLEAN": the detector's contract is "no bugcheck appeared".  The
    fixed-arm VGA frames end on a black screen (changes stop 620 s / 714 s /
    ~876 s into the 900 s budget), while the recorded clean baseline run
    (`v31w3`) ends on the still-animating TianoCore splash and the two crash
    runs end on a blue bugcheck.  The probe never booted to an instrumented
    desktop, so 0/3 means "no observed bugcheck", not "Windows reached a known
    good desktop"; a hang cannot be fully excluded from these frames.

## Not exercised / open

* Real silicon: nothing here ran on real hardware.
* The 2-CPU S3 `cf7a3da` regression is still open and is not addressed.
* C2.5 (IDT-vectoring) and C1.4 (CPUID-cost measurement) are deliberately not
  done.
* `PcdSse42HvS3TestArm` stays FALSE in the shipped profile; the 2-CPU S3
  experiment used a private `s3test` profile with it TRUE.
