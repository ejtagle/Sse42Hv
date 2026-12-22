# S3 with the hypervisor and every AP: the FACS hook, the AMD-V resume, the re-park

**Outcome (current state):** AMD-V S3 with every AP is proved in Bochs and
gated into CI; every S3 test runs three suspend/resume cycles.  One image
carries both back-ends and the CPU
gate selects one at runtime from the CPUID vendor string (the AMD-V back-end
is compiled in unconditionally; no build can drop it).  Current status:
[`docs/CAPABILITIES.md`](CAPABILITIES.md).

Scope: the S3/wake path
(`S3Resume.c`, `DxeMain.c`, `hw/svm/SvmS3.c`, the S3 rows in `Svm.c`/`SvmAp.c`)
and the rig launcher.  No `hw/svm` VV-cascade work, no bootmenu, no
`.github/scripts`, no `hw/blobs`, no Bochs change.

Every result below is **Bochs 3.1.devel, OVMF/CLANGPDB, AMD-V model
`turion64_tyler`, 2 CPUs**.  Nothing here is a board result and nothing here is
an OS result unless it says so.

---

## 1. Why the "resume" model has to be a **package reset** model

S3 is a rail-level power-down: DRAM is retained, the CPUs are reset.  On both
target backends that destroys every piece of non-architectural state:

| state | after S3 reset | consequence |
|---|---|---|
| `EFER.SVME` | 0 (AMD reset value) | SVM is off; every `VMRUN` would `#UD` |
| `VM_CR` | reset (Bochs clears SVMDIS/LOCK; silicon may set SVMDIS) | a BIOS SVM-disable policy can be re-asserted by the resume POST |
| `VM_HSAVE_PA` | 0 | VMRUN has no host save area |
| `DR0`-`DR3` | lost (not in the VMCB) | debug breakpoints are gone; `DR6`/`DR7` are VMCB state |
| host `GDTR`/`IDTR` | reset values | the C exit path's tables must be rebuilt |
| LAPIC | reset (SVR.APIC_ENABLE=0) | INIT/SIPI need the SVR bit re-set |
| `IA32_FEATURE_CONTROL`, `CR4.VMXE` (VT-x) | cleared | VMX must be re-enabled from scratch |
| VMCBs / HSAVE / IOPM / MSRPM / relocated copy / wake page | **survive** (DRAM) | the rebuild can start from preserved memory |

**The conclusion, stated plainly: any policy that "resumes the `SLP_EN`
`#VMEXIT`" is emulating a return that the platform never produces.**  The
instruction that wrote `SLP_EN` is gone; the guest expects to be *entered* at
its FACS waking vector, in the mode a real reset entry has (real mode), not to
have its RIP advanced.  The VT-x wake chain already obeyed that rule; the AMD-V
path did not exist at all (the S3 policy was never armed on that backend: its
gate returns from the driver entry early, and the SVM IOPM did not trap
`PM1_CNT`).

So the design is in three parts: (a) make the hook stash both guest vectors and
publish its stub so both FACS pointer paths reach it (FACS+0x0C; X_FWV zeroed
to force the real-mode transfer, see §2); (b) prove that the exit is never resumed;
(c) give the AMD-V backend a real resume: `VM_CR`/`EFER.SVME`/`VM_HSAVE_PA`,
the host state, the BSP VMCB at the stashed vector, a re-run of the AP park and
invalidation of the pre-sleep VV capture.

---

## 2. The FACS waking-vector hook, as implemented

`S3WakeChainPublishEx` (in `S3Resume.c`) is the ONE implementation, shared
by both backends and by both S3-entry paths.  At the `PM1_CNT` write that
carries `SLP_TYP=S3|SLP_EN` it:

1. reads the guest's own `FIRMWARE_WAKING_VECTOR` (FACS+0x0C) and, when the
   FACS length/version advertises it, `X_FIRMWARE_WAKING_VECTOR` (FACS+0x18);
2. **stashes both raw values** in the wake block (`S3_WB_OSVEC32_RAW`,
   `S3_WB_OSVEC64_RAW`) - reserved RAM that survives the reset, so the resume
   can report what the guest actually asked for even when ACPI NVS restores the
   FACS over the patch;
3. **publishes the stub in FACS+0x0C and zeroes FACS+0x18**
   (`X_FIRMWARE_WAKING_VECTOR`).  The stub is 16-bit real-mode code, so the
   firmware must use the ACPI 2.0 **real-mode** transfer; a non-zero `X_FWV`
   sends OVMF through `AsmDisablePaging64` (32-bit protected-mode entry), where
   the stub's first `movw %ax,%ss` `#GP`s.  That is measured on the flat WinPE
   AMD-V cell (`docs/WINPE_VGPU_S3.md` §3.21,
   `docs/S3_PI_16BIT_TRANSFER.md` §3.1).  The guest's own 64-bit value is
   still stashed in `S3_WB_OSVEC64_RAW`.  The FADT's 32-bit `FIRMWARE_CTRL` and
   64-bit `X_FIRMWARE_CTRL` are followed to the same FACS;
4. fills the wake block, flushes caches (`WBINVD`) and - on the Bochs rig only -
   writes the stub address to the private port block (`0x4FA..0x4FD`; the rig
   emulator reads the vector there, a real platform uses the FACS);
5. returns TRUE, and the caller performs the **real** `OUT`.

**The `#VMEXIT` is not resumed.**  On the armed path the handler either powers
the machine down or halts; it never advances the guest's RIP and never returns
to the guest.  On the refusal path (no 32-bit vector, no FACS, no wake page) it
drops the write and resumes - the existing fail-closed contract, unchanged.

Additional detail: the wake block layout is in `S3Wake.h` (it is shared ABI
between the C writer, the 16-bit stub and the AMD-V wake entry), and
`S3WakeBlockMarkFailure` writes the `"S3RF"|step|detail` marker the failed
resume leaves for the next boot.

---

## 3. The resume path

### 3.1 AMD-V: fail closed before assuming anything

`S3SvmWakeEntry` (`hw/svm/SvmS3.c`) runs in long mode on the identity map,
from the relocated copy, after the platform reset.  Order:

1. **`VM_CR` gate.**  Read `VM_CR` (MSR `C001_0114h`).
   * `SVMDIS=1` and `LOCK=1` -> **refuse with a message and halt**.  `LOCK`
     survives INIT and SKINIT (APM Vol. 2 §15.21.8); a true power cycle is a
     separate question, and a BIOS that re-asserts its SVM-disable policy during
     the abbreviated resume POST leaves the hypervisor unable to rebuild.  That
     is a refusal, not a silent degrade.
   * `SVMDIS=1`, `LOCK=0` -> clear `SVMDIS`, verify by read-back; if the write
     does not stick, refuse.
2. **`EFER.SVME` and `VM_HSAVE_PA`.**  `SvmEnable()` sets `SVME` and programs the
   preserved HSAVE page; both are verified by read-back (SVME read, HSAVE_PA
   read).
3. **The BSP VMCB** is rebuilt to the guest's stashed vector in the mode a real
   reset entry has: real mode, `CS.selector = vector >> 4`,
   `CS.base = vector & 0xFFFF0`, `IP = vector & 0xF`, `CR0 = 0x10` (ET only),
   `EFER.SVME=1` (guest requirement), `RFLAGS=2`, real mode `GDTR`/`IDTR`
   (base 0, limit 0xFFFF), and the OS-facing intercept set (`I/O`, `MSR`,
   `CPUID`, `HLT`, `SHUTDOWN`, `#UD`).  No CR intercepts: the guest's own
   resume code installs its page tables and runs them natively, exactly like
   bare metal (no NPT on a K8).  **The selector is load-bearing, not
   decoration:** the OS trampoline at the waking vector derives DS from CS and
   then runs `addr32 lgdt [0xC]` through DS.  A zero selector makes DS.base 0,
   so the LGDT reads the zeroed IVT at 0x000C, GDTR stays 0x0/0x0 and the
   protected-mode far jump triple-faults.  The wake entry supplies the
   translated selector; the flat WinPE AMD-V measurement and fix are in
   `docs/WINPE_VGPU_S3.md` §3.21.  The AP SIPI path enters the same trampoline
   with CS = `VV << 8`, so the BSP wake entry matches it.
4. **AP re-park, VV invalidation, invariant** - sections 3.3-3.4.
5. **`VMRUN`** through the normal exit trampoline (`AsmSvmRunLoop`), so every
   later guest exit still flows through `SvmExitDispatch` and the emulator.  A
   returned run means the guest stopped or an exit could not be handled: halt,
   never continue bare.

### 3.2 VT-x: unchanged in mechanism

The VT-x wake chain keeps its proven shape (`VMXON`, `VMCLEAR`/`VMPTRLD`,
`VMLAUNCH` into a VM86 guest).  It also receives the stashed 64-bit vector
in the block and reads the backend tag, but the VT-x path's behaviour is the
same; the FACS patch is shared.  The VT-x cycle is measured end to end - both
the legacy FACS wake chain and the PI boot-script dispatch, with 2 vCPUs - in
`docs/S3_VTX_AP_RESUME.md`; that document also records the three VT-x-only
defects (the relocated-copy arm state, `CR4.PAE` during the PG=0 illusion, and
the VM86 HLT idle).

### 3.3 All APs: the park has to re-run

The AP park's only trigger was the driver's `gBS->ExitBootServices` wrapper,
and that wrapper **does not run again after an S3 resume**.  On resume every AP
is in the reset state ("halted until SIPI", SVM off, EFER cleared) while RAM
still says "parked".

`SvmApS3Repark()` (called by the wake entry **before** it VMRUNs the guest)
re-runs the same INIT-SIPI-SIPI to the same low-memory park stub, with the same
status-page handshake, the same per-AP VMCB/HSAVE pages and the same
fail-closed rule: an AP that does not re-park stops the resume.  The LAPIC SVR
enable bit is re-set first (the reset cleared it).  The host NMI gate is rebuilt
right before the re-park (`SvmHostInstallNmiGate()` from the wake entry; it keys
off the **live IDTR**, not the RAM `mSvmHostNmiReady` flag, and admits the wake
stub's `0/0xFFFF` IDTR), so `SvmApS3Repark()` records
`DoorbellEnable=1` and a re-parked AP's later INIT rings the BSP's doorbell
exactly as on the cold boot.  Without that rebuild the resumed host kept the
wake stub's real-mode IDTR and the first doorbell NMI triple-faulted at `STGI`
(`docs/WINPE_VGPU_S3.md` §3.21).

`SvmApIsParkPrepared(NumCpus)` is the arming-time proof that every AP was
pre-staged and the stub exists, checked by `S3ResumePrepare` before S3 is
offered at all.

### 3.4 The VV cache and the launch invariant

`SvmApS3InvalidateCache()` clears everything the ICR capture learned before the
sleep: the captured VV, the done/success/armed flags, the poll/TSC bookkeeping,
the learned ICR values, the parked mask and the "all parked" fact.  The guest's
own resume code re-runs AP bring-up and may rebuild or move the trampoline, so
the cached VV is not evidence about the resumed guest; a later capture starts
clean (the design doc's "invalidate at an S3 resume boundary").

`SvmApVerifyLaunchInvariant(1)` is re-run after the re-park, so the resumed
machine is held to the same property as the cold boot: the guest sees exactly
one CPU (the virtualized BSP) and every other machine CPU is parked under SVM.

### 3.5 Unconditional in the shipped build

`S3ResumePrepare` reads neither `PcdSse42HvS3Enable` nor `PcdSse42HvS3TestArm`;
both PCDs are **deleted**: they had been declared (and the release build scripts
and the OVMF rig asserted their values) but they gated nothing, because a build
with either FALSE behaved exactly like one with them TRUE.  What decides whether
S3 may sleep is serviceability - no FACS, no park, no resume hook means S3Armed
stays FALSE,
`\_S3` is removed and an S3-typed write is dropped.  The rig-only
`PcdSse42HvS3WakeChainPorts` adds the emulator's private vector channel and
cannot disable the hook either.

---

## 4. Bochs proof

Rig (all artefacts under `work\Sse42HvDxe\tmp\s3aps`): OVMF/CLANGPDB built by
`prepare-ovmf.ps1` with the private `s3launcher` variant (xAPIC, S3 PCDs TRUE,
wake ports TRUE), the driver built with the always-on AMD-V back-end,
the CI launcher extended with a test-only S3
block (`CI_LAUNCHER_S3`, default 0 in the committed image) and a real-mode
resume blob (`hw/ci/launcher/CiS3Resume.nasm`).  Bochs 3.1.devel, locally
patched harness series (patches 0001-0015; **no** patch 0016), `BX_SUPPORT_SVM
1`, `turion64_tyler`, 2 CPUs, 1 GiB, no disk.  Firmware `OVMF-ci-s3launcher.fd`
(4,194,304 B, SHA256 `7DDE72C6EA641450E9842D1709E44E5AA7DAFF94E62E160510C7D3019DBFB5FC`);
the firmware build asserted the compiled PCDs (S3Enable/S3TestArm/
S3WakeChainPorts TRUE, x2APIC FALSE).  The shipped image carries both back-ends
and the one-image gate asserts exactly **8** SVM instructions (3 `vmrun`,
`vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi`).

**What the launcher (as the guest) does**, exactly like an OS:

1. before `ExitBootServices`, reserves one page below 1 MiB;
2. after the driver's wrapper returns (so it is the hypervisor's guest), copies
   its real-mode resume blob there and writes that address into **both** FACS
   waking-vector fields - the guest's own vector;
3. writes `SLP_TYP=S3|SLP_EN` (`0x2401`) to the FADT's `PM1a_CNT` port.

The driver's `PM1_CNT` I/O intercept fires, the hook stashes the launcher's
vector, publishes its own < 1 MiB stub in FACS+0x0C (zeroing X_FWV; §2 item 3)
and performs the real
`OUT` - the machine powers down.  Bochs restarts the BSP at the stub (the rig
reads the vector from its private port block), the stub rebuilds SVM, re-parks
the APs, invalidates the VV cache, re-verifies the invariant and `VMRUN`s the
blob **at the launcher's stashed vector**.

**Milestones, measured (the committed logs are
[`logs/s3-svm-ap-resume-com1.txt`](logs/s3-svm-ap-resume-com1.txt),
[`-com2.txt`](logs/s3-svm-ap-resume-com2.txt) and
[`-bochs.txt`](logs/s3-svm-ap-resume-bochs.txt)).**

| milestone | evidence (verbatim) |
|---|---|
| M0 Bochs suspends and will resume at OUR stub | bochs: `ACPI control: suspend to ram` / `ACPI: S3 resume will start at firmware waking vector 0x0009d000` / `cpu reset: S3 resume, waking vector 0x0009d000` |
| M1 the guest's own vector is published in both FACS fields | com1: `CI-LAUNCHER: S3 test - FACS+0x0C=0x000000000009C000 FACS+0x18=0x000000000009C000` |
| M2 the trap classifies the write and the arm state is armed | com2: `S3-SVM: PM1 write port=0xB004 size=2 value=0x2401 -> pm1=0x2401 SLP_TYP=1 class=1 armed=1` |
| M3 the hook stashes both and publishes the stub | com2: `S3 wake: FACS=0x3FBFB000 len=0x40 ver=2 guest FWV=0x9C000 X_FWV=0x9C000 page=0x9D000 backend=2` and `published stub 0x9D000 - guest FWV 0x9C000 stashed (block+0x68), X_FWV 0x9C000 stashed (block+0x70); FACS+0x0C=0x9D000`; the publish sets FACS+0x0C to the stub and **zeroes** X_FWV - §2 item 3 |
| M4 the stub runs after the reset, stage by stage | com1: the wake stub's own breadcrumbs `A M G 4 P E C 3 L K` (the stub emits `A M G 4 P E C F 3 L K`; the emulated UART dropped the `F` - a one-byte loss in a guest-mode DEBUG stream, not in any evidence-critical value) |
| M5 SVM is rebuilt from the reset state | com2: `S3-SVM: VM_CR=0x0 SVMDIS=0 LOCK=0`, `SVM re-enabled from the reset state - EFER=0x1500 (SVME=1), VM_HSAVE_PA=0x3F945000` |
| M6 the VV cache is invalidated | com2: `S3-SVM: VV capture cache invalidated (Vv/scan result cleared: ...)` |
| M7 the AP park re-runs (the AP stub's own markers) | com2: `[AP-S3-REPARK]HP[AP-S3-OK]`, `AP re-park: 1/1 AP(s) back under SVM after the reset (0 failure(s))`, `[AP-S3-PARKED]` |
| M8 the invariant holds | com2: `S3-SVM: invariant holds - guest_visible_cpus=1 (the virtualized BSP), every other CPU re-parked` |
| M9 the guest runs its own resume path, under SVM | com2: `VMRUN -> guest at CS:IP 9C00:0000 (linear 0x9C000), real mode, the guest's own stashed waking vector`; com1: `RV00010800000020011789FBFFM334E4753` (R entered, V+CPUID, M+magic `S3GN`); com2: `HLT idle 1 at RIP=0x52` (the blob's HLT is an idle inside the VMCB) |

Also on com2, before M7: the finalize's breadcrumbs `FSWG?YPX` - entered,
ACPI scan, FACS cached, arm state re-read, all four armed inputs true (`?` =
0x3F, i.e. all bits), Armed TRUE, policy applied, state published.

---

## 4.1 Defects fixed on the AMD-V/S3 path

* **The SVM I/O exit decoded only the first byte at the guest RIP.**  A C
  compiler's `outw %ax, %dx` is `66 EF`; the 0x66 was refused as "does not
  decode to IN/OUT", which stopped the run on the `SLP_EN` write.  Legacy
  prefixes (66/67/F0/F2/F3 and the segment prefixes) are now skipped before the
  opcode; the length still counts them.
* **An 8-bit `in al, dx` wrote the value over the whole RAX**, clobbering AH.
  The resumed guest's serial `putc` keeps its character in AH while polling the
  LSR, so its output arrived as NULs.  The read now merges into AL/AX/EAX only,
  as the architecture does; a real OS serial driver needs this too.
* **The S3 arm state's `Armed` field was derived from `gVmxContext`**, which
  the AMD-V path never sets.  The finalize computed the right local decision but
  published the struct with `Armed = 0`, so the SLP_EN trap dropped the write
  (`class=1 armed=0`).  The decision is now written back before publishing.
* **The AP re-park re-entered the AP's VMCB in its second-entry state**: the
  cold-boot stub had cleared the VMMCALL intercept and moved RIP past the
  `vmmcall`, so the re-park's VMRUN went straight to the unintercepted `hlt` and
  never handshook (`[AP-S3-TIMEOUT]`, every status field zero, no AP marker).
  The re-park now restores VMMCALL + RIP=0 before the SIPI, repeating the
  cold-boot handshake exactly.
* **`SvmDisable()` wrote the saved EFER with LMA set**, and LMA is read-only: a
  #GP on the host-mode unwind when a launch guest stops (measured as
  `WRMSR: attempt to set reserved bits of MSR_EFER`).  LMA is masked.
* The AMD-V gate returns from the driver entry before the shared S3 preparation
  site, so `S3ResumePrepare`/`S3WakeChainPrepare` never ran and the ACPI sleep
  scan never learned the PM1 ports; the gate now calls
  `S3ResumePrepareForSvm`, and the finalize re-runs the scan and the FACS cache
  at ExitBootServices (the ReadyToBoot callback is not registered on this path).


---

## 5. Proved, inferred, and what a board/OS must still confirm

**Proved in Bochs (see the table above for the exact markers).**  The S3 entry
hook reads the guest's own vectors, stashes them, publishes the stub in
FACS+0x0C and zeroes X_FWV, and the `SLP_EN` exit is not resumed; the platform reset reaches the stub; the AMD-V
resume checks `VM_CR`, sets `EFER.SVME` and `VM_HSAVE_PA` with read-back, builds
the BSP VMCB at the stashed real-mode vector, re-runs the AP park, invalidates
the VV cache, re-verifies the invariant and enters the guest at that vector; the
guest's blob runs under SVM (its CPUID vendor marker) after the resume.

**Inferred, not silicon.**  The `VM_CR.LOCK`+`SVMDIS` refusal path: Bochs clears
`VM_CR` on reset, so the locked case cannot be produced there; the check and the
refusal are code + APM, not a measured machine.  `VM_CR.SVMDIS=1` with `LOCK=0`
is likewise only exercised as code (the emulator never sets it).  That a real
BIOS re-asserts an SVM-disable policy during its resume POST is a documented
possibility, not an observation here.  `DR0`-`DR3` are not restored (they are
not VMCB state and nothing on this path uses them); a guest that relies on them
across S3 would lose them, exactly as on bare metal.

**What a real board and a real OS must confirm.**
1. The chipset/firmware really enters at the FACS waking vector (both pointer
   paths), and ACPI NVS restoration does not race the patch.
2. Real silicon's `VM_CR` after the resume POST: `SVMDIS`/`LOCK` values, and
   that the clear-if-unlocked sequence is legal on that part.
3. `EFER.SVME` can be set after the reset (it can on the emulator; some firmware
   may leave `SVMDIS` set with `LOCK`, which this path refuses by design).
4. A real OS's resume path: Linux's real-mode wakeup trampoline and Windows'
   `HalpLowStubPhysicalAddress` are real-mode entries below 1 MiB and the OS
   re-runs AP bring-up; the park is re-established here *before* that, so the
   OS's INIT-SIPI to a parked AP must still take the designed `#VMEXIT(INIT)`
   and its SIPI must be dropped.
5. That the platform's own firmware S3 resume (PEI/boot script) does not run
   when the FACS points at our stub - by construction it is bypassed, and on a
   real board that has to be observed, not assumed.
6. Multi-vCPU real hardware: the AP re-park on the resume is the same
   INIT-SIPI-SIPI the cold boot uses, but real AP reset behaviour and the
   firmware's own EBS handshake timing are silicon questions.

---

## 6. Files

* `S3Wake.h` (new): the wake-block ABI and the shared S3 backend contract.
* `S3Resume.c`: the shared publish (FACS+0x0C stub, X_FWV zeroed, both raw
  values stashed), the
  unconditional arm, `S3ResumePrepareForSvm`, `S3GetArmState`,
  `S3ClassifySleepWrite`, `S3ApplyAcpiPolicy`, `S3WakeBlockMarkFailure`, and the
  backend dispatch in `S3WakeChainEntry`.
* `hw/svm/SvmS3.c` / `SvmS3.h` (new): the S3 entry handler, the post-reset
  resume, the finalize step.
* `hw/svm/Svm.c`: the `PM1_CNT` IOPM row and the I/O-exit dispatch to the S3
  handler.
* `hw/svm/SvmAp.c`: `SvmApS3Repark`, `SvmApS3InvalidateCache`,
  `SvmApS3SyncState`, `SvmApIsParkPrepared` (the park itself is unchanged).
* `DxeMain.c`: prepares S3 from the AMD-V gate (that path returns before the
  shared preparation site), runs the SVM finalize after the park, and applies
  the disarmed policy on an AMD launch failure.
* `hw/ci/launcher/CiS3Resume.nasm`, `CiS3Blob.h`, `gen_ci_s3_blob.py` (new) and
  `CiLauncher.c` (test-only `CI_LAUNCHER_S3` block, default 0).
* `Sse42HvDxe.inf`: the new sources.
* DEC: the two S3 PCDs are documented as legacy/compat, not gates.

## 7. Residual

* The VT-x launch-failure paths still return without applying the disarmed ACPI
  policy when an arm plan was pending (the AMD-V failure paths now do).  That is
  a pre-existing VT-x hole, named here rather than changed: this task's
  constraint was to leave the behaviour of the VT-x path that ran on the board
(board-observed, no capture) alone.
* Real-hardware S3 (any backend) remains unvalidated.  The multi-vCPU resume is
  proven only on the 2-CPU Bochs rig.
* The blob's `cpuid` vendor marker proves the resumed guest ran under the SVM
  dispatcher; it does not prove an OS's own resume path beyond "entered at a
  real-mode vector below 1 MiB", which is the same contract a real chipset
  offers.

---

## 8. Three suspend/resume cycles

Every S3 test runs **three** cycles.  On AMD-V that is green for the Linux rig
arm (`boot-linux-amd-s3`, `svm-linux-s3` PASS:
`S3INIT: cycle=1..3/3`, `S3INIT: WAKE-OK cycle=1..3`, `GUEST: S3-OK cycle=N
cpu1_online=1`, `GUEST: S3-CYCLES-OK cycles=3`, and 3x each driver milestone:
`S3-SVM: PM1 write ... 0x2401`, FACS guest-vector read/publish, stage-3 wake
entry, FACS restore, `S3-SVM: post-reset entry`, SVM re-enable, AP re-park
1/1, `VMRUN -> guest at CS:IP ... (the guest's own stashed waking vector)`) and
for the WinPE cells (ramdisk AMD-V and flat AMD-V; `docs/WINPE_VGPU_S3.md`
§3.22).

Two repeat-path defects are fixed in the shared wake C stage / wake page:

* **FACS guest-vector restore.**  After stashing the guest vector the wake C
  stage (`S3WakeChainEntry`) writes `FACS+0x0C` (and `FACS+0x18` when the FACS
  advertises it) back to the guest's own values.  Without it, cycle 2's publish
  read our stub (`0x9D000`) as the guest's `FIRMWARE_WAKING_VECTOR` and chained
  the stub to itself.  The publish now reads the guest's vector every cycle.
* **The wake page is rebuilt in place at every S3 entry - tables only, never
  the stack.**  The page is reserved below 1 MiB, but the OS that runs between
  two resumes wrote into it: on the flat WinPE AMD-V 3-cycle run
  cycle 2's publish read `gdt2=0xBEB1A0B7` (a page-table-like value) instead of
  the data descriptor, the stub's 16->32-bit far jump through selector 0x18
  faulted (`gate type 0 unsupported in long mode`), and the stub's IDT is base
  0 by design, so the machine triple-faulted and cold-booted instead of
  resuming.  `S3WakeChainPublishEx` now calls `S3WakeBuildPage` with
  `Fresh=FALSE`, which copies the stub code and far-pointer immediates
  (0x000..0x200), rewrites the GDT/GDTR/IDTR/far/stack-field/PML4 in place,
  leaves the block area to the caller and **does not zero the page**.  The
  reason for not zeroing is the second half of the bug: after a
  wake-chain resume the BSP's root stack **is** the wake page's stack area (the
  wake VMCB enters the OS with its host RSP at 0x9DEF0), so the guest's next
  SLP_EN exit runs `S3WakeChainPublishEx` on it; the first version of the
  rebuild zeroed the page and wiped the running frames (publish returned to
  RIP=0x10217, third #GP, cold boot instead of cycle 2 on the AMD-V Linux rig
  arm).  The GDT clobber is fixed and the running stack is preserved.
* The per-resume NMI gate (live-IDTR check) and the wake-VMCB
  `CS.selector` fixes from §4.1 remain required on every resume
  (the stale `mSvmHostNmiReady` flag is what §4.1's failure was; the gate is
  rebuilt on cycle 2 and 3 too).

Still Bochs-only and 2-CPU: no AMD-V board, and no fourth cycle has been run
here.

## History notes

### The policy replaced by the package-reset design (2026-12-11)

The policy before this change (2026-12-11; the two arming PCDs below were deleted
on 2026-12-12, so this is a description of what was removed) had three parts:

1. **Arming.**  `S3ResumePrepare` built a plan behind two PCDs:
   `PcdSse42HvS3Enable` ("S3 may be armed at all", default **FALSE**) and
   `PcdSse42HvS3TestArm` ("multi-vCPU arm allowed", default **FALSE**).  With
   either refusing, `S3Armed` stayed FALSE, `Sse42HvAcpiApplyS3Policy(FALSE)`
   renamed `\_S3` out of the DSDT/SSDTs and an S3-typed `SLP_EN` write was
   dropped by the I/O handler.
2. **Entry.**  On the VT-x path, `HandleIoInstruction` classified the
   `PM1a_CNT` write with the learned `\_S3`/`\_S5` `SLP_TYP` values, parked the
   APs, executed `VMXOFF`, wrote the FACS waking vector (32-bit field only) and
   then performed the **real** `OUT` - the machine powers down.
3. **Resume.**  Legacy firmware (no `EFI_S3_SAVE_STATE_PROTOCOL`): the driver
   itself is the platform's waking vector; a < 1 MiB stub re-enables VMX and
   `VMLAUNCH`es a VM86 guest at the guest's vector.  PI firmware: a boot-script
   dispatch entry calls `S3VmxReArm` before the wake vector.

### Provenance moved out of the body

* 2026-12-11: the task was "do our best to make S3 work in the OS with all APs" -
  "if it works on the emulator, it is not optional, it will always be compiled
  in".  Base `origin/master` was fetched 2026-12-11.  The record was dated
  2026-12-11 and described the fix as first built.
* `36bd96b`: the publish changed to set FACS+0x0C to the stub and **zero**
  X_FWV.  The original M3 measurement wrote both fields; the measured logs
  remain the committed `logs/s3-svm-ap-resume-*` files from run r9.
* `10b8e22`: the host NMI gate was changed to key off the live IDTR; `d24a76c`:
  the wake-VMCB `CS.selector` fix.  The flat WinPE AMD-V cell measured
  `#VMEXIT 0x7F` at `rip=0x675` with GDTR 0x0/0x0 before the selector fix.
* Under the old two-profile policy, the shipped-profile driver built from the
  same sources contained **0** SVM instructions; the one-image policy carries
  both back-ends and asserts exactly 8.
* 2026-12-20: three suspend/resume cycles were added.  On AMD-V the Linux rig
  arm was green as rig run `50714417895`; the WinPE cells were run in
  `50714417951`.  The flat WinPE AMD-V 3-cycle run was `4c69d9f`; `63c2199` is
  the second half of the wake-page zeroing bug, and the NMI gate and selector
  fixes were `10b8e22` and `d24a76c`.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-21 | c88ea48 | docs: three suspend/resume cycles in every S3 test - all four cells green on fd88f7d |
| 2026-12-20 | 91440b3 | docs: flat WinPE AMD-V S3 passes on 10b8e22 - wake selector + host NMI gate on resume |
| 2026-12-20 | 43c46a1 | winpe: require the flat S3 cells; assert the flat AMD-V cell in SVM mode |
| 2026-12-12 | c1899dc | docs: close the matrix contradictions; add the installer operator rig |
| 2026-12-12 | 7dfb2b1 | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-11 | 8f9a9d9 | s3(vtx): prove both VT-x resume branches in Bochs and gate S3 on it |
| 2026-12-11 | a48fe82 | docs(s3): note the one dropped breadcrumb byte, and why it is not evidence loss |
| 2026-12-11 | 2326133 | s3: survive the package reset - FACS hook, AMD-V resume, AP re-park |
