# V45: the 2-CPU S3 wake AP (cf7a3da's exit) and the x2APIC AP launch

> **Historical record.** This document records the state of the project as of revision V45 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-12-03.  Worktree `work\Sse42HvDxe` (master, child of `48abf61`).
Private package `edkenv\edk2\Sse42HvV45`, private build script
`tools\build_v45.ps1`.  Containers `bochstest\par\lb_v45*.bin`; rig specs
`bochstest\par\specs\v45_*.json`.

Scope: close the two known-red defects of the v44 round -

1. **2-CPU S3 resume loses CPU1** (`cf7a3da`, v21-era) - RED on the Clover
   2-CPU `S3TestArm` rig: the BSP suspends and resumes, then CPU1 dies with
   `*** GUEST TRIPLE FAULT *** rip=0xFF65 rsp=0x94020 cr0=0x80050033 ...`
   and the guest logs `CPU1 failed to report alive state`.
2. **x2APIC profile: Linux boots 1 CPU** (`CPU1 failed to report alive
   state`) - reported as RED with no sender-side `SIPI vec=` line.

Outcome: **defect 1 found, fixed and verified green** (2 CPUs online after the
resume, `CPU1 is up`, KAT 143/0).  **Defect 2 does not reproduce on this
master**: it was fixed by `515aa97` (2026-11-29) before the v38 round; the
current tree and the historical evidence are both reproduced below.

---

## 1. DEFECT 1 - the S3-woken AP's `mov cr0` never exited

### 1.1 Symptom and bisect attribution

Clover 2-CPU `S3TestArm` build (`-Profile s3test`: `S3Enable=TRUE`,
`S3TestArm=TRUE`, `LinuxDropIoApic=TRUE`, diag print level).  The guest boots
with 2 CPUs, the test writes `mem` to `/sys/power/state`, the BSP suspends and
resumes (`S3INIT: WAKE-OK (0x3)`), and CPU1 is lost.  Reproduced on this tree
before any change (`v45b_s3c2`, 126 s wall, exit 0):

```
[Sse42Hv] CPU1: SIPI vec=0x8F -> launch (activity=3 waitSipi=1 apState=0 sipiPark=1)
[Sse42Hv] CPU1: AP launched in VM86 at 0x8F000:0 (...)
[Sse42Hv] SIPI/VM86: shadow paging ON at the PE transition (guest PG=0, real CR3=0x3FB61000 stays identity)
[Sse42Hv] SIPI/VM86: CPU1 left VM86 at rip=0x1044 -> protected mode (cr0.real=0x80050033 view=0x50033 shadowPaging=1)
[Sse42Hv] *** GUEST TRIPLE FAULT *** rip=0xFF65 rsp=0x94020 cr0=0x80050033 cr3=0x3FB61000 cr4=0x20B0
[Sse42Hv]   VMCS rip=0xFF65 cs=10 ar=A09B base=0x0 sh0=0x50033 sp=1 scr3=0x92000 cs.l/d=1/0
[Sse42Hv] CPU1 triple fault contained: AP parked, platform NOT reset; the BSP keeps running
```

and on COM1: `[   30.6] CPU1 failed to report alive state`, then
`S3INIT: WAKE-OK`.  The bisect (10 steps, endpoints re-verified) names
`cf7a3da` *"leave the PG=0 illusion coherent across a 64->32-bit mode
switch"*.

### 1.2 What `cf7a3da` changed on this path

`cf7a3da` rewrote the **exit** from the PG=0 illusion ("shadow paging"):

* `VmxSyncGuestLma()` now derives LMA from the **guest-visible** CR0 (read
  shadow) while the illusion is armed, so the guest's "unpaged" state really
  has LMA=0;
* the old **deferred-CR3 commit at LMA** was deleted.  It used to fire inside
  `VmxSyncGuestLma` when the guest's `wrmsr EFER` set LME with the illusion
  armed - i.e. **on the WRMSR exit**, which always happens;
* the EFER VM-entry MSR-load list now loads `EFER & ~(LME|LMA)` while the
  illusion is armed (`VmxRefreshEferMsrList`).

After the change the architectural commit point is only the guest's
`mov cr0` that sets PG: `HandleCrAccess` installs `ShadowCr3` and the
following `VmxSyncGuestLma` derives LMA=1.  That relies on the write
**producing a CR-access exit**, which requires the CR0 guest/host mask to
host-own PE|PG.  The boot launch and the S3 wake-guest launch install
`PE|PG|CD|NW`; `VmxSetupVmcsParkGuest()` (the S3 AP park) installs
**CR0 mask 0** and nothing restored it when the wake SIPI re-launched the same
VMCS.

### 1.3 Measured: the AP trace and the single-step trace

A new bounded probe (`SSE42HV_AP_TRACE`, default 0; ring of the last 40 exits
per CPU with reason / RIP / real CR0 / CR0 read shadow / CR3 / guest EFER /
EFER load value / shadow-paging state, dumped with the low-memory pages on a
triple fault) shows the S3-woken AP's last exits (`v45at3_s3c2`):

```
A36 r=28 ... rip=0x90036 ... cr0=0xE0050033 sh0=0x50033 cr3=0x3FB61000 efer=0x0 ld=0x0 qual=0x3 sp=1 scr3=0x3FB61000
A37 r=31 ... rip=0x9003E ... (RDMSR EFER)
A38 r=32 ... rip=0x9005B ... msr=0xC0000080 (WRMSR EFER = 0x901)
A39 r=2  ... rip=0xFF65 ... cr0=0x80050033 sh0=0x50033 cr3=0x3FB61000 efer=0x901 ld=0x801 sp=1 scr3=0x92000
APTRACE ctl: cr0mask=0x0 cr4mask=0x42000 entry=0x11FB
```

`cr0mask=0x0` is the whole defect: with PE|PG unowned, the `mov cr0,
0x80050033` at `rip=0x90062` produces **no VM exit at all** (A38 -> A39
directly), so no `CR3s`->`SPof` commit happens (real CR3 stays the identity
PAE PDPT `0x3FB61000`, the guest's `0x92000` remains in `ShadowCr3`) and the
EFER load value stays `0x801` (SCE|NXE, LME=LMA=0).

The step trace (`SSE42HV_STEP_TRACE`, armed one-shot on an S3-armed non-BSP
whose CR0 mask lost PE|PG) then shows the exact RIP path (`v45st2_s3c2`):

```
STEP049 rip=0x90062   (after mov eax,0x80050033)
STEP050 rip=0x90065   (after mov cr0,eax      <- NO CR exit; A38 -> A39 in the ring)
STEP051 rip=0x900F0   (after ljmp 0x10:0x900F0 into the 64-bit CS)
STEP052 rip=0xFF53
STEP053 rip=0xFF55 ... STEP059 rip=0xFF65
*** GUEST TRIPLE FAULT *** rip=0xFF65 ...
```

### 1.4 What `0xFF65` actually is

**Data in the firmware's low-ROM shadow window (0xF0000-0xFFFFF), not code,
not a wake vector and not a stack return address.**  The bytes are

```
0xFF60: 00 02 00 00 00 | 07 00 00 00 | 07 00 00 00 | 00 00 00 00
0xFF70: 2E 08 00 00 A2 FF 2B 93 00 00 00 07 65 7C 92 FF
```

i.e. `0xFF65` = `07 00 ...` (a firmware/OS handoff data structure).  The
guest reaches it because the 64-bit entry is mis-executed:

* `0x900F0` is the 64-bit entry **inside the trampoline code page** - the
  `startup_64` copy Linux's `trampoline_64.S` places there and reaches through
  the page's own jump table, not the `trampoline_start64` field of the
  boot_params trampoline header at `P+0x2100`: `FF 25 0A 2F 00 00` =
  `jmp qword ptr [rip+0x2F0A]` -> `[0x93000]` = `0xFFFFFFFFA742D840`
  (`startup_64`; verified in the same dump: `mem 0x93000: 40 D8 42 A7 FF FF
  FF FF`).  That instruction only has that meaning in 64-bit mode.
* with EFER.LMA=0 (the illusion never exited) the CPU has loaded CS=`0x10`
  (`ar=A09B` -> L=1, D=0) but is **not** in long mode, so the decode of
  `FF 25 ...` is the legacy form; the branch does not reach `startup_64` and
  RIP lands in `0xFF53`, then walks the firmware data as instructions until
  `0xFF65`, where the bytes are not a valid instruction; the IDT is the
  stub's `base=0 limit=0` (`LIDT` in 16-bit mode read six zero bytes at
  `0x8E060`), so delivery fails and the guest triple-faults there.

`rsp=0x94020` is **correct**: the 16-bit stub runs on segment `0x8E00` with
SP=0x6020, and Linux's 32-bit stage re-bases it (`addl $0x8E000, %esp` ->
`0x94020`); the dump of `0x94020` shows the stub's return-offset chain
(`63 12 00 00 60 12 00 00 69 12 00 00`).  So the stack was never the problem -
the trap that would have committed the page tables was missing.

### 1.5 The fix

`SipiSetupVm86Guest()` (Sipi.c) re-installs the launch's guest/host masks
before every VM86/SIPI launch and reads them back:

```c
VmxWrite (VMCS_CR0_GUEST_HOST_MASK, (UINTN)SSE42HV_GUEST_CR0_HOST_MASK);
VmxWrite (VMCS_CR4_GUEST_HOST_MASK, (UINTN)SSE42HV_GUEST_CR4_HOST_MASK);
...
if (VmxRead (VMCS_CR0_GUEST_HOST_MASK, &Cr0MaskBack) != EFI_SUCCESS ||
    !VmxCr0MaskOwnsPaging ((UINT64)Cr0MaskBack)) { ...refuse the launch... }
```

Supporting changes:

* `Internal.h`: `SSE42HV_GUEST_CR0_HOST_MASK` (PE|PG|CD|NW) and
  `SSE42HV_GUEST_CR4_HOST_MASK` (OSXSAVE|VMXE) - one definition used by
  `VmxSetupVmcsControls` (Vmx.c), the S3 wake-guest setup and the SIPI launch
  (S3Resume.c/Sipi.c), so the three launch paths cannot drift apart again;
* `VmxExit.c/h`: `VmxCr0MaskOwnsPaging()` - the rule the readback judges;
* `EmulatorKAT.c`: **`VM86_LAUNCH_MASKS`** pins the shared mask (owns PE|PG
  and CD|NW; CR4 owns OSXSAVE|VMXE) and pins the predicate in both
  directions (mask 0, PE-only, cache-only are rejected).  A future launch
  that forgets the mask now fails a KAT instead of losing an AP;
* diagnostics kept (compiled out by default, `-DApTrace 1` in the private
  build): `SSE42HV_AP_TRACE` (exit ring + low-memory dump in
  `HandleTripleFault`) and the `SSE42HV_STEP_TRACE` one-shot arm for an S3
  wake AP (`VmxStepTraceArmWakeAp`).

Nothing re-adds the deleted deferred-CR3 commit: the PG=1 write *is* the
architectural commit point, and re-adding the old hack would re-break the
Windows `bootmgfw.efi` 64->32-bit thunk that `cf7a3da` fixed.

### 1.6 Proof (2-CPU S3, fixed tree)

`v45f1_s3c2b` (Clover 2-CPU, `S3TestArm`, same container/kernel; 132.8 s
wall, exit 0, KAT **143/0**):

```
COM1: [   10.98] smp: Brought up 1 node, 2 CPUs
      S3INIT: writing 'mem' to /sys/power/state (deep = ACPI S3)
      S3INIT: WAKE-OK (suspend returned 0x0000000000000003)
      /sys/devices/system/cpu/online = [0-1
      /sys/devices/system/cpu/cpu1/online = [1
      [   20.24] CPU1 is up
COM2: (no "GUEST TRIPLE FAULT", no "triple fault contained")
      CPU1: SIPI vec=0x8F -> launch ...   (twice: the wake and the OS re-online)
```

The pre-fix run of the same rig is RED with the same binary layout
(`v45b_s3c2`: `CPU1 failed to report alive state`, triple fault at 0xFF65),
so the A/B is on the same rig, container and kernel.

---

## 2. DEFECT 2 - x2APIC: "CPU1 failed to report alive state"

**Status on this master: not reproducible; fixed by `515aa97`
(2026-11-29, "fix(sipi): kick a WAIT_FOR_SIPI AP with a SIPI, not an INIT").**

### 2.1 The evidence trail

The symptom (Linux 1 CPU, `CPU1 failed to report alive state` at 17.5-18.7 s,
no `SIPI vec=` line) is the v34-v37 era.  From the evidence directories:

| tag | time (12-02) | guest |
|---|---|---|
| `v34x2` | 02:02 | `CPU1 failed to report alive state`, `Brought up 1 node, 1 CPU` |
| `v35x2`, `v35x2b` | 09:22 / 09:30 | same |
| `v37r1_x2`, `v37r2_x2`, `v37r3_x2` | 13:50 / 15:09 / 16:03 | same |
| `v38a3_x2` | 17:42 | 2 CPUs |
| `v39r_x2`, `v40r_x2`, `v41r1/r2/r4/r9_x2`, `v43r_x2`, `v44r_x2` | 18:33 -> 05:54 | 2 CPUs |

Those RED logs are production-level (only `DEBUG_ERROR` is printed), so the
absence of a `SIPI vec=` line there is not by itself evidence that the
sender-side path did not run - but in that era it genuinely did not, because
of the INIT-in-WAIT_FOR_SIPI kick: `515aa97`'s message records exactly this
symptom ("OVMF 2 CPU ... `CPU1 failed to report alive state`, `smp: Brought
up 1 node, 1 CPU` (deterministic)") and the mechanism (a firmware-started AP
parked in WAIT_FOR_SIPI was kicked with an INIT, which Bochs holds
pending/masks; the guest's SIPI was then withheld as "owned" and the AP never
took a reason-3 exit).

### 2.2 Measured on this master

Same profile as the report (`PcdSse42HvForceX2ApicPlatform=TRUE` +
`LinuxDropIoApic=TRUE`), diag print level so every sender-side line is
visible - `v45x2d_ovmf`, 103 s wall, exit 0, **KAT 143/0**:

```
COM1: x2apic: enabled by BIOS, switching to x2apic ops
      smp: Brought up 1 node, 2 CPUs
      Run /init as init process
COM2: APIC capability: CPUID.1:ECX[21]=1, APIC_BASE[10]=1, MADT type-9 (x2APIC platform profile)
      MADT-REWRITE: ARMED profile=x2apic linux_drop_ioapic=1
      INIT: physical delivery suppressed to 1 AP(s) the driver owns ...
      AP 1: SIPI 0x99 claimed 1 -> 2 (vector published before the claim)
      SIPI: physical delivery suppressed to 1 AP(s) the driver owns ...
      CPU1: SIPI vec=0x99 -> launch (activity=3 waitSipi=1 apState=2 sipiPark=1)
      SIPI: CPU1 vector=0x99 recorded -> SIPI kick to APIC 1 (sender-side launch, WAIT_FOR_SIPI park)
      AP1: CR0 access=0 reg=0 value=0x80050033 rip=0x9A062   <- the trampoline commits
```

The production `x2` build is green too (`v43r_x2` 05:08, `v44r_x2` 05:54,
`CPU1: SIPI vec=0x99 -> launch`, 2 CPUs).  The sender-side launch is the only
path in this profile (the guest's ICR is `MSR 0x830`) and it runs, decodes
the destination (`dest=0x1`), claims the AP and kicks it with a SIPI.

### 2.3 Residual

The kick-selection rule (`WAIT_FOR_SIPI -> SIPI`, `HLT -> INIT`) has no KAT:
it lives inline in `HandleMsrWrite`'s `0x830` branch and can only be pinned
by extracting a pure helper.  That was not done here (defect 2 needed no code
change, and the tested binaries must equal the committed source).  Named as
residual work.

---

## 3. Verification

### 3.1 Rigs (fixed tree, final binaries)

| tag | rig | result |
|---|---|---|
| `v45r_kat` | OVMF 2-CPU, diag | KAT **143/0** (`VM86_LAUNCH_MASKS` included), `smp: Brought up 1 node, 2 CPUs` @9.6 s, `/init` |
| `v45r_lin` | OVMF 2-CPU, lin | `smp: Brought up 1 node, 2 CPUs` @9.2 s, `/init` @12.8 s |
| `v45r_x2` | OVMF 2-CPU, x2APIC (prod) | `x2apic: enabled by BIOS`, `MADT-REWRITE: ARMED profile=x2apic`, `CPU1: SIPI vec=0x99 -> launch`, 2 CPUs @9.2 s, `/init` |
| `v45r_s3c2` | Clover 2-CPU, s3test | `WAKE-OK (0x3)`, `online=[0-1`, `cpu1/online=[1`, `CPU1 is up` @20.24 s, no triple fault, KAT 143/0 |
| `v45f1_s3c2b` | Clover 2-CPU, s3test (repeat) | identical: `WAKE-OK`, `online=[0-1`, `cpu1/online=[1`, `CPU1 is up` @20.24 s, no triple fault, KAT 143/0 |
| `v45r_s3c1` | Clover 1-CPU, s3test | `online=[0`, `WAKE-OK (0x3)`, KAT 143/0 |
| `v45w1` | WinPE pristine shell, prod | `crash_verdict CLEAN`, `set N` -> `NUMBER_OF_PROCESSORS=2` in the final frame (§3.3) |
| `v45kd1` | WinPE + KD, prod | 3 samples: `KeNumberProcessors=2`, `KeActiveProcessors` bitmap0=0x3, `KiBugCheckData=0` (§3.3) |

A/B on the same rig/container/kernel: the pre-fix `v45b_s3c2` is RED
(`CPU1 failed to report alive state`, triple fault at `rip=0xFF65`), the
post-fix `v45r_s3c2` / `v45f1_s3c2b` are green, twice each.

(The pool's summary column reports `cpus=1` for the S3 arms and 0/1 for
`v45r_lin`/`v45r_x2`: that field is parsed from a single marker line and is
not reliable on these logs - the `smp: Brought up` lines quoted above are the
guest's own.)

### 3.2 Artifacts

`-Profile` builds from the fixed tree (CLANGPDB RELEASE, 0 compiler warnings,
513,664 bytes each; rebuilt after the last comment-only edit and byte-identical
to the binaries the rigs ran):

| profile | sha256 | container (sha256) |
|---|---|---|
| prod | `C1CCD336E8431A502269E98D933D0C033A3E914A891526852A07BBC71409B452` | `lb_v45_win.bin` (`B5D043FD3BD22CCA551C07EDBB5E6059D306F25A339CD9CC69B09F1ED7DF7C90`) |
| lin | `C2510E6372738213144FBAB1BB3B4159DFCD6A8432AE8B9D11F37C3FD40508DA` | `lb_v45_lin.bin` (`6CFA56A6852C6EE4C26B633756714E7ED27CE1D50C0DA95BE410A9495342A2B0`) |
| diag | `CDFFEC03417B6E99C34E3FA4951183FCF78363B389D8B1EBE7F3D4094F8094AE` | `lb_v45_kat.bin` (`246BBCDE4C2ABE724B5E405A3836DC2E3ECB6B9D4CCE15448FBA7D7177B18413`) |
| s3test | `64C26AB47E7735B2A4881DFE62126C3CC3CF9CFFD141CC642E5412352A600354` | `lb_v45fix_s3.bin` (`077BB0556750A63763562C9E9F3AF105F78C085149A18C2E8D8B4A790F393A21`) |
| x2 | `511D9B7CC174A85A6034F154EDD3271972E5F688573962DB2C47979BDC7870CE` | `lb_v45_x2.bin` (`886FCB9289D5B36A60F4A2593DD02F25C1F312C523479246BAB9EF1639C42394`) |

Diagnostic-only builds (not quoted as artifacts): `x2diag`
`D281CC1AF0297849696370F14945899B7EBFD540EDC876B86A2068F7F742A7CA`
(`lb_v45x2d.bin`) and the `-ApTrace 1` builds
(`lb_v45at_s3.bin`, `lb_v45st_s3.bin`, `lb_v45st2_s3.bin`) used to find and
prove the defect; they are compiled from the same sources with the
diagnostics on.

The kernel/initrd payload is unchanged from the verified source
(`328e60c8…`, 34,698,240 bytes): only the `hv` blob of each `SSE4` container
was replaced (`tools\repack_container.py`).

### 3.3 Windows regression check

Method `docs\V40_CPU1_ONLINE.md` §5.3: pristine media
`55FD134B05B36B58EFBD92AEE5C46884C8DD545551E5238DB83AAE0AAB7884AD` (hashed
before and after, both times unchanged), the prod build
(`C1CCD336…9B452`), 2 vCPUs, `bc_w_run_shell3.txt`.

**`v45w1` - normal media, pristine image, frames on, 1800 s** (exit 0,
`stop_reason=budget`, wall 1801 s):

* `crash_verdict = CLEAN` - "no dominant blue field (50.1%); last changed
  frame 4.6 s before the run ended; the screen was still changing at the
  end", 1150 frame writes / 206 distinct frames / 48 stored.
* The final frame (`symbols\kd\v45w1\last_frame.png`) is the WinPE console at
  `X:\Windows\System32>` with ten `set N` / `NUMBER_OF_PROCESSORS=2` pairs:
  **the guest's own answer is 2 processors**.
* Driver log: `CPU1: SIPI vec=0x87 -> launch` (firmware handoff) and
  `CPU1: SIPI vec=0x01 -> launch` (the OS), **0** `MSR-UNKNOWN-GP`, 0
  VM-entry failures, 0 triple faults, 0 resets, and the Bochs log has **0**
  `Deliver NMI`.

**`v45kd1` - the KD-enabled byte copy (`winpe_m2_kd.img`,
`DDC70CE8…5F13`), late attach at t=1200 s, 2200 s**: the break-in latched and
the probe sampled (`symbols\kd\v45kd1\kdclient\cpu_probe.txt`):

```
--- sample at t=1311.3s ---
  nt_base=0xFFFFF800E4600000
  KeNumberProcessors=2  Group0=2  KeMaximumProcessors=2
  KeActiveProcessors (KAFFINITY_EX) Count=1 Size=32 bitmap0=0x3  <-- KERNEL ONLINE SET
  (raw first 8 bytes 0x200001; a plain-KAFFINITY reading would be popcount=2)
  cpu0 prcb=0xFFFFF80071CD3180 number=0 idleHalt=1 ...
  cpu1 prcb=0xFFFFDE80E90C0180 number=1 idleHalt=1 ...
  KiBugCheckData code=0x0 p1=0x0 p2=0x0 p3=0x0 p4=0x0 (no bugcheck)
  VERDICT: installed=2  KeActiveProcessors.Count=1  online_bitmap0=0x3
```

i.e. the kernel's own online set contains both processors
(`KeActiveProcessors` bitmap0 = 0x3), two live PRCBs, and no bugcheck - the
same measurement v44 recorded, reproduced on the fixed tree.  The KD probe's
own bookkeeping: `packets=120 acks=60 continues=9`, all three samples
identical, no bugcheck after any of them.

The KD arm's `RESULT.json` is **missing**: the runner reached
`ConvertTo-Json` and threw `OutOfMemoryException` there, the same
`ConvertTo-Json` pathology `docs\V44_CONSOLIDATION.md` §4.1 and
`docs\V40_CPU1_ONLINE.md` §6.4 record (the bochs run itself ended normally
at its 2200 s budget; wall 2665 s includes the KD client's sample window).
All raw evidence was copied before that point: `kdclient\cpu_probe.txt/.csv/
.json`, `kdclient\kd_events.txt`, `kdclient\serial.log`, `com2_v45kd1.out`,
the Bochs log and `frames_v45kd1.csv`.  The measurement above is from those
files.  The KD media's sha256 is unchanged (`DDC70CE8…5F13`).

---

## 4. Residual

1. The S3 wake AP fix restores the mask on every SIPI/VM86 launch; the park
   guest itself still runs with CR0 mask 0 by design (`VmxSetupVmcsParkGuest`
   must not take CR0 exits).  The invariant is now pinned by
   `VM86_LAUNCH_MASKS`, but a future *third* launch path that reuses a parked
   VMCS would have to install the masks itself.
2. `SSE42HV_AP_TRACE` / `SSE42HV_STEP_TRACE` are diagnostics: compiled out of
   every shipped profile, enabled only by the private build script
   (`-DApTrace 1`).  `VmxStepTraceArm` still prints the Windows rig's
   addresses when armed (pre-existing diagnostic behaviour).
3. The kick-selection rule has no KAT (see §2.3).
4. The KD arm's `RESULT.json` is missing (the runner's `ConvertTo-Json` OOM,
   §3.3); the files that carry the measurement are intact.
5. Real-hardware S3 remains unproven: the shipped default is
   `PcdSse42HvS3Enable=FALSE` and only the s3test build exercises the cycle.
6. The 2-CPU S3 arm is a test-only configuration (`S3TestArm=TRUE`); the
   shipping split is unchanged.
