# V57d — hardware panic screen, entry banner, and the "7" verdict

> **Historical record.** This document records the state of the project as of revision V57 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Round 2026-12-05.  Tree `work\Sse42HvDxe_hw` (branch `hw-serial`, based on
master `7314b38`; previous hardware commit `d25ef66`), private package
`edkenv\edk2\Sse42HvHW` (`tools\build_hw.ps1`).  Deliverable
`out\Sse42Hv_USB_legacy.img`; user-facing README
`out\Sse42Hv_USB_legacy_README.md`.

The report that started this round: on the P5G41T-M LX the stick booted, showed
**"7"**, and the machine **rebooted**.  This round answers three questions:
what the "7" is, whether the reboot is a guest triple fault, and how to make
the next failure survive as evidence.

---

## 1. The "7": Clover's boot7 stage marker, not ours

The `7` is emitted by Clover's own second-stage loader (`\BOOT` = `boot7`) in
its 32-bit protected-mode startup, using BIOS `int 10h` with AH=0Eh:

* `clover_new\CloverBootloader-master\CloverEFI\BootSector\start.nasm`
  (lines 25-31, 173-178):
  ```
  %ifndef CHARACTER_TO_SHOW
    %ifdef X64
      %define CHARACTER_TO_SHOW '7'
    %else
      %define CHARACTER_TO_SHOW '3'
    %endif
  %endif
  ...
  ; Display CHARACTER_TO_SHOW
  mov  bx, 0x000F
  mov  ax, 0x0E00 | (CHARACTER_TO_SHOW & 255)
  int  0x10
  ```
* `...\BootSector\st32_64.S` carries the same constant (`0x37`) and the same
  `int 0x10` display block for the mode-switch path.
* The delivered image's `/BOOT` is byte-identical to Clover release
  `boot7`: 450,048 B,
  `35E78BEAE42111DB4B2974D30E37B8DDF2A1E19F898497EC9FCDDA278DC20063`.
  At file offset `0xA8` the exact code is:
  ```
  66 B8 37 0E 00 00   mov eax, 0x0E37   (AH=0x0E, AL='7')
  66 BB 0F 00 00 00   mov ebx, 0x000F
  66 B9 10 00 00 00   mov ecx, 0x0010
  CD 10               int 0x10
  ```
* Bochs/SeaBIOS reproduces the same screen on the exact image: after
  `Booting from Hard Disk...` the only character is `7`
  (`symbols\kd\legacytext\vga_legacytext.txt` row 17;
  `bochstest\par\vga_legacyexact.txt` shows the same `7` before the driver's
  milestone block existed).

**Consequence for the reboot diagnosis.**  The v57c image had no driver-entry
banner.  A photo showing only `7` therefore cannot prove that `Sse42HvDxe`
executed: the `7` is printed *before* CloverX64, i.e. before the driver can be
loaded.  The old driver's first milestone (`CPU gate PASS`) is written very
early (after `ShouldRunHere`), and the user saw no milestone line at all.  The
most likely reading is therefore that the machine died **before the driver's
first milestone** - either in Clover's boot7/CloverX64 startup or in the
driver's very early entry - not necessarily in a guest triple fault.

Could the milestone block have been invisible even if the driver ran?  The
legacy path is in VGA text mode at driver-load time: the same milestone block
was captured from `0xB8000` in Bochs on the exact v57c image
(`symbols\kd\legacytext\vga_legacytext.txt`, rows 8-14).  Clover's `InitScreen`
runs later (~19 s in the Bochs log) and would clear the screen then, but the
driver holds its block for 15 s.  A driver that reached `VMLAUNCH` would
therefore have been photographable; the user saw nothing.

The v57c driver inside the delivered image (`62ACD4C6…`, 563,584 B) was
reproduced byte-for-byte by building commit `d25ef66` with
`tools\build_hw.ps1 -Profile hw`, so the VGA fallback was definitely in the
image the board ran (its copy of the driver is not a missing-feature build).

The leading hypothesis remains **plausible**: the old `HandleTripleFault`
requested a platform reset with `IoWrite8 (0x64, 0xFE)`; Bochs ignores that
write, real hardware honours it, and the reset destroys the screen.  But it is
**not proven** by the "7".  The new entry banner and panic screen settle it.

---

## 2. JOB 1 — the panic screen

New files `Sse42HvPanic.c` / `Sse42HvPanic.h`, compiled into the driver and
copied into the relocated VMX-root image by the existing whole-image relocation
(`VmxHostPrepare`).  The panicker writes the 80x25 text buffer at `0xB8000`
directly - the same mechanism the hardware milestone block uses and the one
measured to render on the legacy-Clover path - then freezes.

### 2.1 Wiring: every fatal route

| route | site | POST | screen `FATAL:` |
|---|---|---|---|
| guest triple fault | `HandleTripleFault` (paints directly) | 0xEE, reason 2 | `guest triple fault` |
| VM-entry failure, guest state | dispatcher `VmxFatalSink` | 0xDE | `VM-entry failure: guest state` |
| VM-entry failure, MSR load | dispatcher `VmxFatalSink` | 0xDF | `VM-entry failure: MSR load` |
| VMRESUME failure | `VmxResumeFailure`, called from `VmxExitAsm.S` | 0xAD | `VMRESUME failed` |
| root #GP | `VmxHostGpHandler` -> `VmxRootFatalException` | 0xEF | `root #GP in VMX root` |
| root #PF | `VmxHostPfHandler` -> `VmxHostPageFaultFatal` | 0xE2, reason 14 | `root #PF in VMX root` |
| other root exception | `VmxHostFatalException` -> `VmxRootFatalException` | 0xEF | `unexpected root exception` |
| unhandled VM exit | dispatcher default -> `VmxFatalSink` | 0xEE | `unhandled VM exit` |
| machine check | `HandleMachineCheck` -> `VmxFatalSink` | 0xEE, reason 41 | `guest machine check` |
| generic fatal halt / split brain | `VmxFatalSink` | 0xE1/0xE2/0xE3/0xEE | `fail-closed: split brain`, etc. |
| DxeMain split-brain fail-close | `Sse42HvRefuseOrFailStop` | 0xE3 | `fail-closed: split brain` |
| DxeMain ACPI/MADT fail-close | `Sse42HvReadyToBootCallback` / entry | 0xE5/0xE6/0xE7 | `ACPI sleep state untrusted` / `MADT/x2APIC fail-close` |
| S3 park refusal | `S3PerformArmedSleep` | 0xE4 | `S3 refused: AP did not park` |
| S3 wake/re-arm failure | `S3WakeChainEntry` / `S3MarkRearmFailure` | 0xE8 | `S3 wake/re-arm failed` |
| S3 sleep write returned | `S3PerformArmedSleep` | 0xE9 | `S3 sleep did not take` |

The panic painter is idempotent (`gSse42HvPanicInProgress` + `mPanicShown`):
the first detailed paint wins, so `HandleTripleFault`'s own state is not
overwritten by the generic dispatcher sink.  The root-exception stubs read
`gSse42HvPanicInProgress` before calling back into C, so a fault inside the
painter halts instead of recursing.

### 2.2 No reset by default

`HandleTripleFault` no longer calls `IoWrite8 (0x64, 0xFE)`, and
`HandleMachineCheck` no longer calls the reset either.  The reset is now a PCD:

* `PcdSse42HvPanicReset` (FeatureFlag, default **FALSE**): after the screen is
  painted, the BSP pulses `0x64/0xFE` only if this is TRUE.  FALSE = freeze.
* `PcdSse42HvPanicScreen` (FeatureFlag, default **TRUE**): gates the paint
  (compiled in everywhere, so a future profile can disable it deliberately).
* `PcdSse42HvPanicTest` (FixedAtBuild `UINT8`, default 0): 1 forces
  `HandleTripleFault()` once on the first **BSP** VM exit after launch, to prove
  the screen in a private build.

The halt loop never does unbounded I/O; it spins with `CpuPause`.  On the
hardware profile it toggles POST `0xE0`/`0xE1` at about 1 Hz, so a POST card is
an observable even if the screen is in a graphics mode and the text is
invisible.

### 2.3 Screen layout / fields

```
row 0  *** Sse42Hv PANIC - CPU HALTED, PLATFORM NOT RESET ***
row 1  FATAL: <path>
row 2  POST=0x.. field=0x.. cpu=N apic=0x.. reason=N
row 3  vmcs   rip=0x................
row 4  shadow rip=0x................
row 5  rsp=0x................
row 6  cr0=0x................ cr3=0x................
row 7  cr4=0x................ efer=0x................
row 8  LMA=x activity=N cs=0x.... ar=0x.... vmxon=N
row 9  qual=0x........ instrerr=0x........ exits=N
row 10 last exits: XX XX XX XX XX XX XX XX   (oldest first)
row 11 root rip=0x................
row 12 cr2=0x................
row 13 last stage: <last milestone>
row 14 PHOTOGRAPH THIS SCREEN, then power-cycle the machine
row 15 platform reset: DISABLED (PcdSse42HvPanicReset=FALSE) - screen stays
row 17 This is the Sse42Hv driver, not a BIOS/Clover message.
```

The fields are decoded in the user-facing README (§6.2).  The exit-history ring
is updated unconditionally in `VmxExitAccount` (two byte stores per exit); the
"last exits" values are the raw VM-exit reasons.

### 2.4 Forced panic proof in Bochs/SeaBIOS

Built `tools\build_hw.ps1 -Profile panic`
(`bochstest\Sse42HvDxe_hw_panic.efi`, 571,904 B,
`4314869EC77204B4AD1584AFACDE66A2CFBE59E85C5E195FD5D7E346BA5174C3`), inserted
into a legacy USB image (`bochstest\usb_legacy_panic.img`,
`6B723DC1E4CA0686BA2AF3DB8FD6A60CE9ADB537686923B012A73AE944B3716D`), and
booted in Bochs 3.1/SeaBIOS with 1 vCPU (so no AP can interleave VGA writes).
The first BSP VM exit after launch forced the real `HandleTripleFault()`; the
screen froze and the run continued to its time budget with no reset:

```
*** Sse42Hv PANIC - CPU HALTED, PLATFORM NOT RESET ***
FATAL: guest triple fault
POST=0xEE field=0x00 cpu=0 apic=0x00 reason=2
vmcs   rip=0x000000003F934C73
shadow rip=0x000000003F934C73
rsp=0x000000003FD09A30
cr0=0x00000000E0000031 cr3=0x000000003FCE4000
cr4=0x0000000000002628 efer=0x0000000000000500
LMA=1 activity=0 cs=0x0038 ar=0xA09B vmxon=1
qual=0x00000013 instrerr=0x0000000C exits=1
last exits: 1C
root rip=0x0000000000000000
cr2=0x0000000000000000
last stage: KAT PASS
PHOTOGRAPH THIS SCREEN, then power-cycle the machine
DISABLED (PcdSse42HvPanicReset=FALSE) - screen stays
This is the Sse42Hv driver, not a BIOS/Clover message.
```

Captured from the VGA text buffer at `symbols\kd\legacypanic5\vga_legacypanic5.txt`.
The first attempt (2 vCPUs) had the AP paint the screen while the BSP was still
printing milestones, producing a mixed image; forcing the BSP and running one
vCPU gave the clean screen above.  On a real BSP triple fault the BSP is the
only writer, so the clean case is the relevant one; an AP triple fault is
contained by design and the BSP's screen may overwrite it (documented).

### 2.5 If the screen cannot be painted

The text buffer is only visible in the VGA text mode the BIOS/Clover leaves up
at driver-load time.  If the board is already in a graphics mode when the fault
fires, the 0xB8000 write may land in the framebuffer and be invisible.  The
fallback is the POST toggle (`0xE0`/`0xE1`) in the halt loop; a POST card is the
only other channel on this board.  This limitation is stated in the README.

---

## 3. JOB 2 — prove the driver ran

`Sse42HvDxeEntry`'s **first statement** is `Sse42HvPanicBanner ()`, before
`ShouldRunHere`, before the CPU gate and before any VMX work.  On the hardware
profile it writes, straight to the text buffer:

* row 0: `Sse42Hv: driver entry`, with a one-character progress tick at
  column 79 (`0` at entry, then `1`...`7` per milestone);
* row 1: `stage N: <milestone>`;
* POST `0x50` at entry; `0x50 + N` at each milestone.

`Sse42HvPanicRecordInit ()` runs after the CPU gate and before any VMX work.
It tries to reserve one page at a small list of fixed addresses (conventional
low RAM 0x97000-0x9E000 first, then high fallbacks below 1 GiB), reads any
previous-run record found there (magic + version + checksum), displays it on
rows 3-5 before overwriting, and starts this boot's record.  Every milestone
updates the record; the panic screen writes a `PANIC` record with POST, reason,
RIP, CR0/CR3/CR4/EFER.

**Measured limitation:** on the Bochs/SeaBIOS legacy probe every
`AllocatePages (AllocateAddress)` candidate failed (CloverEFI refused or the
pages were not free), so the screen says
`PREVIOUS RUN: no free record page (record disabled)`.  The record is therefore
best effort, not a guarantee; the banner and the panic screen are the primary
evidence.  A cold boot or a BIOS memory-init pass also loses the record.

The entry banner/ticks are visible in the legacy probe on the delivered image
(`symbols\kd\legacyhw2\vga_legacyhw2.txt`):

```
row 0  Sse42Hv: driver entry                                     7
row 1  stage 7: handing off to the OS loader (display held 15000 ms)
row 3  PREVIOUS RUN: no free record page (record disabled)
row 8  Sse42Hv: CPU gate PASS
...
row 14 Sse42Hv: handing off to the OS loader (display held 15000 ms)
row 17 Booting from Hard Disk...
row 18 7
```

The `7` at row 17 is Clover's marker; the banner at row 0 proves the driver
ran in the same frame.

---

## 4. Verification

### 4.1 Exact legacy image in Bochs/SeaBIOS

The delivered image `out\Sse42Hv_USB_legacy.img`
(`BF319291DA3E99C20282D341B30E00353E94168D4743389A8947FC7E2C730A23`) was
booted with Bochs 3.1/SeaBIOS 2 vCPU on a private copy (`legacyfinal2` run).
Evidence:

* VGA text at `symbols\kd\legacyfinal2\vga_legacyfinal2.txt`: driver entry
  banner, stage 7, seven milestone lines, Clover `7`.
* Clover's own log on the copy (extracted from `tmp\legacy_final2_snap.img` ->
  `tmp\clover_final2.log`):
  `Loading sse42hvdxe_hw_hw.efi status=Success`,
  `Checking volume "WINPE" ... match!`,
  `Loader entry created for ...\EFI\Microsoft\Boot\bootmgfw.efi`,
  `Starting ...bootmgfw.efi`, `Loading bootmgfw.efi status=Success`,
  `start image 'bootmgfw.efi'`.
  The 15 s hold is visible as the 3.6 s -> 19.3 s jump in the Clover log.

The probe copy's filesystem cluster layout can differ from the delivered image
(the FAT directory-build order is hash-seeded), but the payload files are
byte-identical; the exact delivered bytes above were the ones probed.

### 4.2 Rig pool

The six serial-on rigs and the two silent-profile arms were run with the new
driver repacked into the `lb_hw_*.bin` containers (kernel/initrd unchanged).
The pool runner wedged once on a transient copy/claim race, so the arms below
were run one at a time with `run_par_probe.ps1`; every arm is a real Bochs run
on the same media the pool uses.  No resets, no VM-entry failures, no triple
faults, no kernel panics, disk/container unchanged.

| tag | rig | wall | KAT | CPUs | result |
|---|---|---|---|---|---|
| `v57d_kat2` | OVMF 2-vCPU diag | 110.8 s | **171/0** | 2 | `Run /init`; 74,000 exits |
| `v57d_lin2` | OVMF 2-vCPU lin | 123.7 s | n/a (prod mask) | 2 | `Run /init` |
| `v57d_x2b` | OVMF 2-vCPU x2APIC | 127.8 s | n/a | 2 | `Run /init` |
| `v57d_clov3` | Clover 2-vCPU | 155.3 s | **171/0** | 1* | `Run /init`; 130,000 exits; kernel `smp: Brought up 1 node, 2 CPUs` |
| `v57d_s3c2c` | Clover 2-vCPU S3 | 158.8 s | **171/0** | 1* | `CPU1 is up`; `WAKE-OK (0x3)`; 132,000 exits |
| `v57d_s3c1c` | Clover 1-vCPU S3 | 165.9 s | **171/0** | 1 | `WAKE-OK (0x3)`; 164,000 exits |
| `v57d_silent2` | OVMF 2-vCPU, serial off | 118.9 s | silent | 2 | `Run /init`; COM2 173 B = OVMF's own BdsDxe only |
| `v57d_clov_silent2` | Clover 2-vCPU, serial off | 125.0 s | silent | 2 | `Run /init`; **COM2 0 bytes** |

\* The Clover rigs' `cpus_detected` metric is 1 in the v57 round too, but the
guest kernel itself reports `smp: Brought up 1 node, 2 CPUs` for the 2-vCPU
arm (checked in `symbols\kd\v57d_clov3\com1_v57d_clov3.out`); the S3 arms prove
CPU1 is up and `WAKE-OK`.  The 2-vCPU/1-vCPU distinction is the Bochs
`cpu: count` setting, and the 1-vCPU S3 arm is the one that must not need a
second CPU.


Container hashes before -> after the repack (kernel 34,698,240 B; initrd
2,013 B in the S3 container, 0 in the others):

| container | before | after |
|---|---|---|
| `lb_hw_kat.bin` | `CED5DE0D9F4128E7…` | `F0842DBC7F7830489981FA26BD291BE7D666901F1F7601B3DC8CA3F5FBADD89F` |
| `lb_hw_lin.bin` | `17D80B34FCF9B00D…` | `DCDD630081689FCF7DBDE220E71A345DC38291E2DB220E0FFC697B8F1E99A695` |
| `lb_hw_x2.bin` | `2B4D024B0DF65E5E…` | `597BAB59FC448410047E43E23DF032B873F2E89193A1260C0688F49156AF248B` |
| `lb_hw_s3.bin` | `74667D6F5A97FBF4…` | `E80DF44B06DB2C2FED8217B45B5B3C418CFCA407076AB441E50590BEAADA6B57` |
| `lb_hw_silent.bin` | `86FF49E63FDF794D…` | `C61A92C8F4FACD30A83BE543F636C3D331AA58A5CAB1E0F152A3647A06C0CD22` |
| `lb_hw_view.bin` | `0EBDD72E8CE3AC02…` | `C61A92C8F4FACD30A83BE543F636C3D331AA58A5CAB1E0F152A3647A06C0CD22` |

Driver hashes used by the arms: `hw_diag` `80401F9D…`, `hw_lin`
`0A5F65B6…`, `hw_x2` `31F4FF60…`, `hw_s3test` `26AF5566…`, `hw`
`4C099B62…`.


---

## 5. Residual / not validated

* Real-hardware S3 (unchanged; see the user README).
* The panic screen's text mode assumption (see §2.5).
* The previous-run record is best effort and was disabled in the Bochs legacy
  probe.
* A guest triple fault on an AP is contained; its panic paint can be
  overwritten by the still-running BSP.  BSP faults are the clean case.
* WinPE reaching `X:\Windows\System32>` is still not observed in Bochs **on the
  legacy/Clover path**; the OVMF 2-vCPU rig reached it in v56g
  (`docs/V56_AUDIT_FIXES.md` §6).
