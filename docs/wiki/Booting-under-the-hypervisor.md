# Booting under the hypervisor

![The Sse42Hv project logo: a gold and green circular emblem on a dark circuit-board background](../logo/social-preview.png)

*The project logo (AI-generated with Google Gemini, supplied by the project
author; provenance and licensing in
[`docs/logo/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/logo/README.md)).
It is the same emblem the boot
manager shows on its splash screen; the picture is an asset, not a hardware or
verification result.*

> **Status: all captures are from emulated hardware (Bochs). Nothing on this
> page was captured on real hardware.**  The authoritative statement of what is
> and is not verified is
> [`README.md` §8 "Project status"](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status).
> This page adds no claim beyond it, and if the two ever disagree, §8 is right.

This page exists so that a screenshot from this project cannot be quoted out of
context.  For every image it states the rig, the firmware, the run that produced
it, what the pixels show, what that proves, and the larger set of things it does
**not** prove.

Two facts frame everything below.

* The only environment in which this project has verified anything is **Bochs
  3.1 with `cpu: model=core2_penryn_t9600`**: a Penryn-class CPU with SSE4.1 but
  no SSE4.2 and no POPCNT, which is the point of the driver.  A Bochs screen is
  evidence that the driver (`Sse42HvDxe`) behaves under emulation.  It is not
  evidence about the target board.
* The target board has never been recorded running the driver to a booted OS
  ([`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status),
  "Not verified").  No image on this page is from the board, and a
  real-hardware capture is still outstanding.

---

## Windows 11 25H2 WinPE: the console prompt

![Windows 11 25H2 WinPE console at X:\Windows\System32> under the hypervisor, captured from the Bochs framebuffer](../screenshots/windows-11-25h2-winpe-console.png)

*Figure 1 - Windows 11 25H2 WinPE under the hypervisor on the OVMF/Bochs 2-vCPU
rig: `wpeinit` has run and the prompt `X:\Windows\System32>` has returned.  The
companion KD probe (tag `v56g_kd`) read the kernel's own
`KeNumberProcessors = 2`, `KeActiveProcessors` bitmap `0x3` and
`KiBugCheckData = 0`.  Emulated hardware only.*

### What the frame shows, and what that proves

The frame is the guest's own WinPE console in a colour, windowed desktop: the
title bar reads `Administrator: X:\windows\system32\cmd.exe`, the line
`X:\Windows\System32>wpeinit` has run, and the prompt is back.  The guest's
graphics stack and window manager are painting, so this is neither a text-mode
console capture nor a firmware screen.

The version is Windows 11 25H2 WinPE as recorded in
[`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status)
(the emulated Penryn CPU advertises SSE4.2/POPCNT through the driver, which is
what lets Windows boot at all - there is no bare-metal fallback on that CPU).

### How it was captured

| | |
|---|---|
| **Rig** | Bochs 3.1, the project's nineteen-patch build; `cpu: count=2, model=core2_penryn_t9600, ips=400000000`, 3072 MB, `vga: extension=vbe`, `fw_cfg: enabled=1`, `display_library: nogui` |
| **Firmware** | OVMF, project build (`OVMF_v56g_shell.fd` at `0xffc00000`).  No test launcher is part of this boot chain: the component that calls `ExitBootServices` under the driver, and the component that starts CPU1, are both Microsoft's own |
| **Media** | a 538,804,224 B FAT32 MBR disk image (`winpe_m2_pristine.img`) on the emulated ATA disk, opened `volatile`; the master's SHA256 was identical before and after the run |
| **Capture** | framebuffer dump `BX_VGA_RGB` / `BX_VGA_GEOM` (Bochs patch 0003, [`hw/bochs/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/bochs/README.md) §2), 1280x800x32; the raw dump converted with `tools/raw2png.py`.  1,305 framebuffer writes, 192 distinct frames |
| **Run** | tag `v56g_shell`, 2400 s budget, stopped by budget, `crash_verdict=CLEAN`; media and container unchanged |
| **Probe run** | tag `v56g_kd`, same WinPE profile with the Kernel Debugger transport enabled, 2100 s, three samples at t = 1200.6 s, 1506.1 s and 1807.6 s; the run ended with a wrapper OOM (a known harness issue) after the third sample |

The shell run's COM2 capture records the handoff and the AP launch:

```
[Sse42Hv] exit-summary why=ebs total=84576 ... cpu-exits 0=84525 1=51 ...
[Sse42Hv] CPU1: SIPI vec=0x01 -> launch (activity=3 waitSipi=1 apState=1 sipiPark=0)
```

with zero `MSR-UNKNOWN-GP`, zero `VM86: rejected`, zero `GUEST TRIPLE FAULT`,
zero `VM-entry failure`, zero `FATAL-HALT`, and zero `Deliver NMI` lines in the
Bochs log.  COM2 carries the driver's log; the console itself is on the
framebuffer above.

The debugger probe read the guest kernel's own structures - not a shell echo -
and every sample agreed:

```
KeNumberProcessors=2  Group0=2  KeMaximumProcessors=2
KeActiveProcessors (KAFFINITY_EX) Count=1 Size=32 bitmap0=0x3
KiBugCheckData code=0x0 p1=0x0 p2=0x0 p3=0x0 p4=0x0 initialized=0x0 (no bugcheck)
```

`Count=1` is the number of affinity groups; `bitmap0=0x3` sets bits 0 and 1, so
two processors are online (the probe notes that a plain-`KAFFINITY` reading
would give `popcount=2`).

### What it proves

* A real Microsoft Windows 11 25H2 WinPE session ran under the hypervisor on
  this rig: the Windows OS loader called `ExitBootServices` under the driver
  (exit reason `ebs`, 84,576 exits), Windows started CPU1 through the driver's
  SIPI path, and WinPE user mode reached its own command prompt.
* The kernel's own data says two processors are installed and both are online,
  with no bugcheck pending.  That is a read of `nt!KeNumberProcessors`,
  `nt!KeActiveProcessors` and `nt!KiBugCheckData` through KD, and it is
  stronger than a shell echo would be - but it is not a shell echo (see below).
* `README.md` §8 lists this pair as verified:
  *OVMF 2-vCPU rig, Windows 11 25H2 WinPE (`v56g_shell`, `v56g_kd`) - WinPE
  console at `X:\Windows\System32>`; KD probe reads `KeNumberProcessors=2`,
  `KeActiveProcessors bitmap0=0x3`, `KiBugCheckData=0`*.

### What it does not prove

* **Nothing about real hardware, the target board, or silicon.**  The CPU is
  emulated.
* **Not a full Windows 11 installation.**  WinPE is the deployment environment:
  no setup, no servicing stack, no installed OS, no desktop session in the sense
  a normal installation has.
* **Not S3**, and **not the USB boot path** - the disk is emulated ATA.
* **No shell echo of `NUMBER_OF_PROCESSORS` exists.**  This Bochs build reads
  `BX_KEYINJECT` once at startup, so bytes appended after boot were never typed
  (`docs/V56_AUDIT_FIXES.md` §6).  The count above is the debugger's read of the
  same kernel variable; it is the same value, but the caption says where it came
  from.
* The frame proves that WinPE reached its console on this rig.  It does not
  prove which services `wpeinit` completed, and it says nothing about driver
  quality outside the exit paths the run actually took.

---

## Failure modes: the graphics-mode panic screen

![The Sse42Hv panic screen painted into an 800x600x32 VBE framebuffer](../screenshots/panic-graphics-800x600x32.png)

*Figure 2 - the panic screen in an 800x600x32 VBE mode (0x143).  This is a
forced test, not a boot: the machine halts on this screen by design, because
`PcdSse42HvPanicReset` is FALSE, so the screen can be photographed and
decoded.  Emulated hardware only.*

### What it prints

The screen is 80 columns by 25 rows of 8x16 text, blitted into a linear
framebuffer.  This capture reads, verbatim:

```
*** Sse42Hv PANIC - CPU HALTED, PLATFORM NOT RESET ***
FATAL: PANIC TEST (forced)
POST=0xEF field=0x00 cpu=0 apic=0x00 reason=0
vmcs   rip=n/a (no VMCS current at this fatal path)
shadow rip=0x0000000000000000
rsp=0x0000000000000000
cr0=0x0000000000000000 cr3=0x0000000000000000
cr4=0x0000000000000000 efer=0x0000000000000000
LMA=0 activity=0 cs=0x0000 ar=0x0000 vmxon=0
qual=0x00000000 instrerr=0x00000000 exits=0
(none recorded)
root rip=0x0000000000000000
cr2=0x0000000000000000
last stage:
PHOTOGRAPH THIS SCREEN, then power-cycle the machine
DISABLED (PcdSse42HvPanicReset=FALSE) - screen stays

This is the Sse42Hv driver, not a BIOS/Clover message.
```

Every value is zero because this is the **forced** test path
(`PcdSse42HvPanicTest=3`): the test zeroes the info block and fills in only
`Path = PANIC TEST (forced)`, `PostCode = 0xEF`, `IsBsp = 1` and
`HaveVmcs = 0` before painting.  The zeros are the test's, not a fault's.

### How to decode a photo

| field | meaning |
|---|---|
| `FATAL: <path>` | which fatal path fired.  Production names include `guest triple fault`, `VM-entry failure: guest state`, `VM-entry failure: MSR load`, `VMRESUME failed`, `root #GP in VMX root`, `fail-closed: split brain`, `ACPI sleep state untrusted`, `MADT/x2APIC fail-close`, `S3 refused: AP did not park`.  `PANIC TEST (forced)` exists only in a test build |
| `POST=0x..` | the code latched on port 0x80 (written when the hardware-console PCD is enabled) |
| `field=0x..` | the failure-field class for a VM-entry failure (`VmxEntryFailureField()`), 0 when the path has none |
| `cpu=`, `apic=0x..` | the vCPU index and its APIC ID |
| `reason=` | the path's own numeric reason: the VM-exit reason for an exit-path panic, the failing step for the S3 wake/re-arm paths, the missing count for the MADT fail-close, the failed-AP count for the park refusal |
| `vmcs rip=0x..` | the guest RIP taken from the VMCS current at the fatal path; `n/a` means there was no current VMCS (the pre-launch paths) |
| `shadow rip=0x..` | the RIP from the shadow copy of the guest state |
| `rsp=0x..` | the guest stack pointer |
| `cr0=`, `cr3=`, `cr4=`, `efer=` | the guest control registers and EFER at the failure |
| `LMA=` | `EFER.LMA` as 0 or 1 |
| `activity=` | the guest activity state (0 active, 1 HLT, 2 shutdown, 3 wait-for-SIPI) |
| `cs=`, `ar=` | the guest code selector and its access rights |
| `vmxon=` | 1 if VMX operation was active on this CPU |
| `qual=`, `instrerr=`, `exits=` | VM-exit qualification, the exit-instruction error/length field, and the exit count |
| the line after `exits=` | the last eight VM-exit reasons, oldest first: 2 = triple fault, 12/28 = control-register access, 10 = CPUID; `(none recorded)` if the ring is empty |
| `root rip=`, `cr2=` | the root-mode RIP and the page-fault linear address |
| `last stage:` | the last milestone the driver recorded before failing (empty in this forced test) |
| `PHOTOGRAPH THIS SCREEN...` | the instruction, and `platform reset:` states whether a reset follows |
| footer | attribution: the driver, not the firmware or Clover |

### Why it freezes instead of resetting

The reset (`out 0x64, 0xFE`) happens **only** if `PcdSse42HvPanicReset` is TRUE,
and the shipped default is FALSE.  On FALSE the driver spins forever after
painting, so the evidence cannot be destroyed by a reset before a camera catches
it; on the hardware profile it toggles POST `0xE0`/`0xE1` at roughly 1 Hz so a
POST card still shows a live, stopped CPU.  The line
`DISABLED (PcdSse42HvPanicReset=FALSE) - screen stays` is the screen stating
which behaviour is in force.  A panic screen is a failure report that was
designed to be photographed - it is not a boot and it is not a success path.

### The text-mode fallback

The 80x25 text screen at `0xB8000` is painted **first**, on every panic, before
any graphics work.  The graphics blit is attempted afterwards: the driver asks
VBE `4F03`/`4F01` for the current mode, then falls back to the GOP mode cached at
driver entry / `ReadyToBoot`, then (PCD-gated, default off) to an active
framebuffer probe.  Any failure keeps the text screen and the POST toggle.  On
OVMF there is no callable real-mode BIOS, so the VBE path is unavailable there
and the GOP cache is what the driver can use; on the legacy/Clover rig used for
this capture the INT 10h thunk works (`INT 10h AH=0F` returns `0x03`), which is
why the VBE query could run.

### What this capture proves, and what it does not

The run is tag `v59_gfxproof`, a Clover/SeaBIOS rig
(`cpu: count=2, model=core2_penryn_t9600, ips=200000000`, 1024 MB, SeaBIOS,
`vga: extension=vbe`, 130 s budget).  The test fires inside the
driver's `ExitBootServices` hook - the real failure position - and the serial
record shows the mode path:

```
[Gfx] INT 10h AH=0F returned AL=0x3 (thunk works)
[Gfx] TEST set VBE mode 0x143
[Gfx] 4F03 leave ax=4F bx=143
[Gfx] current mode from VBE: 0x143 800x600x32 base=0xE0000000
[Gfx] panic painted in graphics: 800x600x32 stride=800 base=0xE0000000 scale=1 source=1
```

(condensed from the run's COM2 log, `hw/docs/out/Sse42Hv_gfx_panic_serial.txt`:
the `[Gfx]` records of the mode path, with the per-call enter/leave pairs
elided.  `4F02`/`4F03`/`4F01` are the VBE set-mode, current-mode and mode-info
calls.)

**Proves.**  In this configuration the panic path describes an 800x600x32 VBE
mode, paints the complete 80x25 shadow into that linear framebuffer (centred,
scale 1, red border), and then halts without a reset.  The screen is legible in
graphics mode, which is the case a photograph from a machine that has already
left the firmware's text mode has to handle.

**Does not prove.**

* It is not a boot.  The loader had loaded a kernel container, but the test
  fires at the handoff, before the kernel entry; no guest kernel instruction ran.
* It is not a real fault.  The context is zeroed by the test, so the screen
  demonstrates the layout, not a diagnosis.
* It does not prove that a mode an **OS** selected is described correctly.  The
  test sets `0x143` itself, and the VBE read-back then describes the mode the
  test just set.  The driver's
  [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status)
  still calls graphics-mode panic **best effort**, and this capture does not
  change that.
* Nothing about real hardware.

**Status.**  `README.md` §8 records the forced panic
(`PcdSse42HvPanicTest=1`) as verified - the screen paints and the machine
freezes with no reset.  This capture is the graphics-path variant of the same
screen (`PcdSse42HvPanicTest=3`); the graphics path itself is recorded in
[`docs/V59_AUDIT_AND_GFX_PANIC.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/V59_AUDIT_AND_GFX_PANIC.md)
§3, not as a separate verified row.

---

## Linux: no visual capture exists

**There is no Linux screenshot in this repository and none on this page.**
Nothing below is a Linux boot image, and nothing here should be read as one.

### Why there is no image yet

The Linux arms of the CI rig boot a raw ELF64 `vmlinux` built from
`linux-6.10.14.tar.xz`.  The gating 2-CPU arm boots the real 6.10.14 kernel: the
arm is green; its assertion checks the console text in the run's
captured frame (a CI artifact, not committed here).  The x2APIC Linux boot and
x2APIC+S3 arms are gating; the boot-matrix Linux cell remains
`continue-on-error` / EXPERIMENTAL and is not part of the required gate
([`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md),
"Still not verified").  There is no committed Linux frame from those runs.

### The verified Linux rows are serial, not visual

[`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status)
does record its Linux 6.10 guests reaching `/init` on the older local
`fin`/`v57d` rigs (the OVMF and Clover 2-vCPU arms), booted as a **`bzImage`**
with `console=ttyS0`; the guest's own banner in that capture reads
`Linux version 6.10.14`, and the Clover arm's kernel reports
`smp: Brought up 1 node, 2 CPUs`.  Those results were read from the COM1
capture, and the framebuffer capture of those runs is blank (the guest is built
for `console=ttyS0`, so the kernel never writes to the emulated screen), which
is why there is no Linux image to publish from them.  They do not make the CI
`vmlinux` arms verified, and no CI arm has reproduced them on the current loader
path.

### What a Linux capture will show when it exists

The Linux guests are built for a serial console (`console=ttyS0,...`), so the
kernel's own output lands on COM1, not on the emulated screen; a framebuffer
photograph of a CI Linux boot would prove little by itself.  The caption will
therefore be carried by the guest's serial text, published next to the frame
from the same run (and if the framebuffer is blank, the caption will say so).
That text has a specific shape, and anything less is not a Linux boot:

```
[SELFTEST] vmlinux: jump -> 0x0000000010000000 (e_entry=0x0000000010000000)
[SELFTEST] ExitBootServices done
[SELFTEST] vmlinux: boot_params ready, jumping to the kernel entry (paging on)
[    0.000000] Linux version 6.10.14 ...
...
Run /init
```

with `smp: Brought up 1 node, 2 CPUs` on the 2-vCPU arm, and `x2apic: enabled
by BIOS` plus `GUEST: madt type9=2 type0=0` on the x2APIC arm.  A kernel banner
and `/init` from the libc-free initramfs are the minimum; a loader marker or a
synthetic `PHYSKERNEL`/`ABCDEFGH` line is not a Linux boot and will never be
captioned as one.

---

## How to reproduce

The four workflows - the three per-push gates (`verify`, `build`, `rig`) and the
manual/nightly Windows guest arm (`winpe`) - and exactly what a green check does
and does not prove are in
[`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md).  The
short version of the rig commands, from that page's "Running the same checks
locally":

```powershell
# rig firmware (Windows, after edk2 BaseTools)
powershell -File .github/scripts/prepare-ovmf.ps1 -EdkRoot C:\edk2 -RepoRoot . -OutDir out\ci-rig

# rig firmware (Linux, CLANGPDB is the boot firmware)
pwsh -File .github/scripts/prepare-ovmf.ps1 -EdkRoot edk2 -RepoRoot . -OutDir out/ci-rig `
    -Toolchain CLANGPDB -PythonCommand python3 -Threads 4

# the rig assertion over the captures
pwsh -File .github/scripts/assert-rig.ps1 -Com1 out/ci-rig/com1.out -Com2 out/ci-rig/com2.out `
    -BochsLog out/ci-rig/bochs.log -KatAudit out/ci-rig/kat-audit.txt -Mode launcher
```

```sh
# Bochs + the remote debugger channel (Linux)
cd Bochs && git -c core.autocrlf=false apply -p1 ../hw/bochs/patches/0001-*.patch
# ...then the configure line in hw/bochs/README.md section 5.2, make, and:
BX_DBG_REMOTE=1 ./bochs -q -debugger -f rig.bxrc &
python3 .github/scripts/dbg-channel-smoke.py --path /tmp/bochsdbg
```

The screenshots themselves need the patched Bochs's framebuffer variables
(`BX_VGA_RGB` / `BX_VGA_GEOM`), plus `tools/raw2png.py` to convert the raw
dump; the WinPE console and the panic screen above were captured that way.

The Windows guest arm is `workflow_dispatch` (or nightly) on `windows-2025`:
`docs/CI.md` records the ADK pin, the `copype`/DISM steps, the boot budget, the
`require_loader`/`require_console` inputs and the rule that the WinPE media is
built on the runner and deleted there.

**A real board capture is still outstanding.**  No board is attached to any
runner ([`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md),
"What CI deliberately does not cover"), the board has never been recorded
running the driver to a booted OS, and
[`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status)
still lists the driver on the target board, S3 on silicon, a full Windows 11
installation and real-hardware validation of anything under "Not verified".
No image on this page changes that.

---

## Provenance of the files on this page

The per-image record - source path, SHA256, rig, firmware, capture script, run
tag and verification status - is kept beside the images in
[`docs/screenshots/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/screenshots/README.md).
Both images are committed in this repository under `docs/screenshots/`; the
`symbols/` working directory they were captured into is not authoritative and
has been pruned once already.

| image | file | SHA256 |
|---|---|---|
| Windows 11 25H2 WinPE console | `docs/screenshots/windows-11-25h2-winpe-console.png` | `31CB49B233AA4AD17E4F1AE4671969DBDE2B469EBFEF6A4EBAD912601639E227` |
| Panic screen, 800x600x32 | `docs/screenshots/panic-graphics-800x600x32.png` | `278F68345C190912882D2D24D6040E5236FC79EDBA73ABF647508ECA3B4D8678` |

The panic PNG is byte-identical to the committed original
`hw/docs/out/Sse42Hv_gfx_panic_800x600.png` and to the converted frame
`v59_gfxproof/frame_002_21s.png`.  If an image here and its caption ever
disagree, the image is right and the caption is the defect.

---

*Sources:* [`docs/screenshots/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/screenshots/README.md),
[`docs/logs/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/logs/README.md),
[`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md),
[`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status).

*Sse42Hv wiki: [Home](Home) | [Booting under the hypervisor](Booting-under-the-hypervisor) | [Architecture](Architecture) | [Emulated instructions](Emulated-instructions) | [Boot chain](Boot-chain) | [Installing](Installing) | [Tools](Tools) | [Verification](Verification) | [Limitations](Limitations) | [FAQ](FAQ)*

## Document history

Notes moved from the body:

The Linux `vmlinux` path failed before entering the real kernel:

* `harness/SelfTest.c` subtracted the kernel-map base from an already
  **physical** `e_entry`.  A Linux x86-64 vmlinux is linked with
  `ENTRY(phys_startup_64)`, so `e_entry` is `0x10000000` for
  `CONFIG_PHYSICAL_START=0x10000000`; the loader jumped to `0x90000000`, an
  address outside the guest's RAM and covered by no `PT_LOAD` segment, so no
  kernel instruction was ever fetched and the guest triple-faulted:
  `*** GUEST TRIPLE FAULT *** rip=0x90000000 rsp=0x30FF0 ...`,
  `FATAL-HALT: code=0xEE reason=2 field=0`.  This was a harness defect, not a
  hypervisor or kernel defect: the guest executed exactly what it was told to
  execute.  It is fixed in commit `e83edd7` (`ElfEntryToPhysical()`, a
  `PT_LOAD` coverage check before the jump, the validated address used for both
  the jump and `boot_params.code32_start`, a loader self-test on every boot, and
  `tools/loader_entry_check.py` in the required `verify` gate).
* **Since the fix, only synthetic images have run.**  They are ELF64 files built
  to the CI kernel's metadata (physical `e_entry`, `phnum=5`, `PT_LOAD` segments
  at their physical addresses) with a stub in place of the kernel:
  `PHYSKERNEL` (an entry fetch at `0x10000000`) and `ABCDEFGH` (a
  `startup_64`-shaped stub: `wrmsr MSR_GS_BASE`, its own CR3, a jump to the
  kernel-map virtual alias, CR4, EFER, CR0 and a CPUID).  COM2 in both runs has
  no `GUEST TRIPLE FAULT`, no `FATAL-HALT` and no `VM-entry failed`.  A marker
  is not a kernel.

Run 48081617616 was the first green kernel-to-`/init` run, and the arm is green
at `a555ded` after the emulated ACPI PCI-window fix.

### Provenance moved out of the body

* The `v56g_shell` run was taken on 2026-12-04, 18:43:27 to 19:23:27 (-03:00).
* The `v59_gfxproof` capture was taken on 2026-12-06, on a Clover/SeaBIOS rig with `vga: extension=vbe` and a 130 s budget.
* The gating 2-CPU Linux arm was green at `a555ded`, after the emulated ACPI PCI-window fix.

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | rig/x2apic-linux-s3 | x2APIC Linux arm fixed (guest MADT entry offset 44) and promoted to required; new required x2APIC+S3 Linux arm; docs updated. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-14 | 0b7393b | hw/bochs: patch 0018 - the virtio-gpu 2D device (viogpudo binding + D3/S3) |
| 2026-12-12 | 97dac2c | docs: the Bochs series is seventeen patches everywhere, and NVMe is proved in the model |
| 2026-12-09 | c126c0b | feat(svm): phase 5b - the IOPM at every CPL, the I/O exit proved, and the next blocker |
| 2026-12-09 | ffa4d29 | docs: the fourth firmware family, the HP correction, and the 15-patch wiki |
| 2026-12-09 | 071d015 | fix(ci,docs): usbswap idle queue, wiki republish, capabilities refresh |
| 2026-12-07 | a35e401 | docs(wiki): the guided tour - Home, architecture, instructions, boot chain |
| 2026-12-07 | 2b190ff | feat(banner): identity banner, graphical splash with the project logo, support page |
| 2026-12-07 | 2f86a26 | docs(screenshots): version the boot captures and the wiki page with per-image claims |
