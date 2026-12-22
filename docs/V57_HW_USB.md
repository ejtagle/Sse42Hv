# V57 — real-Wolfdale hardware profile: silent serial, ConOut milestones, S3, USB image

> **Historical record.** This document records the state of the project as of revision V57 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Round 2026-12-04.  Tree `work\Sse42HvDxe_hw` (branch `hw-serial`, based on
master `7314b38`), private package `edkenv\edk2\Sse42HvHW`
(`tools\build_hw.ps1`).  The target board has **no serial ports at all**, so
every change below answers "how does this behave when nobody can read COM2".

## 1. JOB 1 — serial transport switch (`PcdSse42HvSerialLog`)

New `FeatureFlag` PCD (DEC token `0x00000024`, default TRUE).  FALSE is the
hardware profile.  The library checks it **first** in every entry point:

* `SerialPortWrite()` returns 0 before the NULL/size checks, before the ring
  selection, before UART programming, before any LSR/THRE/TEMT poll and before
  the timeout/self-disable state machine (`Sse42HvSerialLib.c`,
  `SerialLogEnabled()`).
* `SerialPortInitialize()` (the library constructor) returns SUCCESS without
  touching `PcdSerialRegisterBase`; `Read`/`Poll` likewise.
* The rig memory ring is gated by the same switch, so a hardware image can
  never announce on the Bochs-only `0x4E0..0x4EC` ports.  Ring transport stays
  `PcdSse42HvDebugTransport = 0` in the profile.

**`PcdDebugPropertyMask` is untouched at `0x6`** (PRINT+CODE, ASSERT off).
The v34 mistake was setting it to `0x4`, which cleared PRINT and silenced every
`DEBUG()` *and* changed the compiled ASSERT machinery; the v35 correction is
kept.  DEBUG() still compiles, still evaluates its arguments, and the KAT gate,
refusal paths and POST codes are byte-for-byte the same code.

### Proof that only the transport changed

* Generated `AutoGen.h` (hw): `_PCD_VALUE_PcdSse42HvSerialLog ((BOOLEAN)0U)`,
  `PcdDebugPropertyMask 0x6`, `PcdDebugPrintErrorLevel 0x80000000`,
  `PcdSse42HvS3Enable/TestArm = 1`, `ForceX2ApicPlatform = 0`,
  `S3WakeChainPorts = 0`, `DebugTransport = 0`, `DebugRingBase = 0`.
* Disassembly of the hw image: `SerialPortWrite` starts with
  `cmpb $0x0, <PcdSerialLog>(%rip)` / `je return0`; the return path is
  `xor ebx,ebx; mov rbx,rax; epilogue`.  The PCD byte initialised in `.data`
  is 0.
* **A/B build**: `prod` (SerialLog TRUE) and `silent` (FALSE) are otherwise the
  same PCD set.  Same size (563,360 B); **exactly three bytes differ in the
  whole PE**, all of them the RIP-relative displacement of the feature-PCD load
  (the 1-byte PCD lands 0x14 bytes apart in `.data` in the two links).  No code
  byte changes and no other data byte changes.
* Six-rig regression with SerialLog TRUE: KO (§4).
* Serial-off build on the rigs: OVMF 2-CPU and Clover 2-CPU both reach
  `Run /init` with `smp: Brought up 1 node, 2 CPUs`; the Clover arm's COM2
  capture is **0 bytes** (the OVMF arm's 177 B is OVMF's own
  `BdsDxe: No bootable option...` message, present in every serial-ON OVMF run
  too).  A KAT failure would refuse the launch, so reaching `/init` also proves
  the KAT gate passed silently.

### Other UART touchpoints (grep audit)

* `DxeMain.c` guest-mode self-test writes markers to `0x3F8`; it runs only
  behind `PcdSse42HvVerbose` (FALSE in every profile, not overridden), so it is
  unreachable in a normal boot.
* `S3Resume.c` wake stub breadcrumbs write COM1 (`0x3F8`) from 16/32-bit stub
  code.  These are not library calls and cannot see the PCD without patching a
  pre-C stub, so they were left in place; instead **all three unbounded LSR
  polls were bounded** (16-bit stage already had a counter; the 32-bit and both
  64-bit sites now count 0xFFFF iterations).  On a board with no UART an
  absent/`0x00` LSR can no longer hang the wake stub.  The S3 rigs
  (`WAKE-OK`, CPU1 up) exercise the modified stub live.
* `Vmx.c` `VMX_MARK` writes Bochs port `0xE9` only under
  `SSE42HV_PORT_E9_MARKERS` (0).  Guest COM1 forwarding in `VmxExit.c` is
  guest I/O, not driver logging.  POST writes on `0x80` are unchanged.
* Ring transport (`PcdSse42HvDebugTransport`) is 0 in every profile here and is
  additionally gated by the serial switch.

## 2. JOB 2 — visual channel (ConOut milestones) and POST codes

New FeatureFlag `PcdSse42HvHwConsole` (default FALSE; hardware TRUE) and
FixedAtBuild `PcdSse42HvHwConsoleHoldMs` (default 0; hardware 15000).
`Sse42HvHwConsole()` formats with `UnicodeVSPrint` and writes through
`gST->ConOut->OutputString`; `Sse42HvHwConsoleHold()` is a bounded
`gBS->Stall`.  Nothing is written from the VM-exit path and nothing inside the
root-mode window (`RaiseTPL..VMLAUNCH`).

Lines and sites:

| line | site |
|---|---|
| `CPU gate PASS` / `CPU gate NOT PASSED - driver NOT installed, booting native` | entry, after `ShouldRunHere()` |
| `KAT PASS` / `KAT FAILED (%r)` / `crypto KAT FAILED (%r)` | entry, around `EmulatorKAT()` / `EmuCryptoKnownAnswerTest()` |
| `VMX up on N of M CPU(s)` | entry, after AP bring-up, from the Present flags |
| `launching guest (VMLAUNCH)...` | entry, last boot-service output before `RaiseTPL` |
| `launch OK - guest running in VMX non-root` | guest mode, after `RestoreTPL` |
| `S3 ARMED ...` / `S3 NOT ARMED ...` | guest mode, after `S3ResumeFinish`/policy |
| `handing off to the OS loader (display held N ms)` | end of entry, then the hold |

Failure paths print one line and hold too (`Vmx init FAILED`, `VMLAUNCH
FAILED`, `launch gate REFUSED`).  Control flow is unchanged: a refusal still
returns/continues native exactly as before, only with a visible line.

POST codes are unchanged (all `IoWrite8 (0x80, ...)` sites); the README on the
USB image documents the complete table (0xDE/0xDF, 0xAD, 0xEE, 0xE1, 0xE2,
0xE3, 0xE4, 0xE5, 0xE6, 0xE7) and what each screen means.

Rig visibility: under OVMF the firmware console is a GOP graphics console, so
the block renders on the framebuffer but is not in the VGA text dump or in
COM2; the hardware-profile run in the rig is nevertheless proven to reach the
block and the hold (wall +57 s vs the same run without the hold/console).  On
real hardware the firmware GraphicsConsole renders it on screen, which is the
intended channel.

## 3. JOB 3 — S3 armed in the hardware profile

Hardware profile only: `PcdSse42HvS3Enable = TRUE` **and**
`PcdSse42HvS3TestArm = TRUE` (multi-vCPU park allowed).  `S3WakeChainPorts`
stays FALSE (never touch `0x4FA..0x4FD` on real hardware), xAPIC stays
(`ForceX2ApicPlatform = FALSE`), `LinuxDropIoApic = FALSE`.

Risk statement (also in the user-facing README, prominently): real-hardware S3
is unvalidated; the 2-CPU green result is Bochs/Clover only.  The port-`0x92`
A20 fix (`andb $0xFC` before the A20 set) is untested on a real ICH7 and on an
affected chipset can **reset the machine instead of sleeping**.  Multi-vCPU S3
requires every AP to park; since v53 a failed park **halts with POST 0xE4**
instead of sleeping - "the machine stops instead of suspending" is the designed
fail-closed outcome.  Test S3 last, after a successful boot; expect the first
attempt may reset the box.

## 4. Verification (pool `v57hw`, 2 workers, pool wall 650.7 s, all exit 0)

Containers repacked from the hash-verified v56 containers with
`tools\repack_container.py` (kernel/initrd bytes unchanged; each run recorded
`container_unchanged=True`; Clover master `7955FD3F…EA237D` unchanged).

| tag | rig | wall | KAT | CPUs | result |
|---|---|---|---|---|---|
| `hwv_kat` | OVMF 2-CPU diag | 123.5 s | **171/0** | 2 | `Run /init`; 72,000 exits |
| `hwv_lin` | OVMF 2-CPU lin | 109.0 s | n/a (prod mask) | 2 | `Run /init` |
| `hwv_x2` | OVMF 2-CPU x2APIC | 112.2 s | n/a | 2 | `Run /init` |
| `hwv_clov` | Clover 2-CPU | 174.9 s | **171/0** | 2 | `Brought up 1 node, 2 CPUs`; `Run /init`; 132,000 exits |
| `hwv_s3c2` | Clover 2-CPU S3 | 182.9 s | **171/0** | 2 | `CPU1 is up`; `WAKE-OK (0x3)`; 132,000 exits |
| `hwv_s3c1` | Clover 1-CPU S3 | 198.7 s | **171/0** | 1 | `WAKE-OK (0x3)`; 164,000 exits |
| `hwv_silent` | OVMF 2-CPU, serial OFF | 114.6 s | silent | 2 | `Run /init`; COM2 177 B = OVMF's own BdsDxe only |
| `hwv_clov_silent` | Clover 2-CPU, serial OFF | 153.1 s | silent | 2 | `Run /init`; **COM2 0 bytes** |

Every run: 0 resets, 0 VM-entry failures, 0 triple faults, 0 kernel panics,
disk unchanged, container unchanged.  A separate `v57view` pool ran the actual
hardware-profile EFI (serial OFF, S3 armed, ConOut ON, 15 s hold) on OVMF and
Clover: both reach `Run /init`; the hold is visible in the +57 s wall.

Build reproducibility: after a comment-only edit in `S3Resume.c` every profile
was rebuilt and reproduced its recorded hash exactly (hw `E3C0A8E6…`,
diag `A6A4A29D…`, lin `60BE425B…`, x2 `8FE3AC2C…`, s3test `EFAD7F53…`,
silent `F1639C1C…`).  `prod` (SerialLog TRUE A/B control) `43ED36AA…`.

## 5. JOB 4 — USB image

`out\Sse42Hv_USB.img` — 538,804,224 B (513.8 MiB),
sha256 `155B95CA4898BC74E92678940B0C2A2EE56DDF364C420A326499100ADEA7DAEC`.
`out\Sse42Hv_USB.iso` — same size, sha256
`6F6BEB47D03255F0B06EA40CDEA6328BC7F51C48ACF8BFB871B63F992DE10322`.
README `out\Sse42Hv_USB_README.md`.

Derivation: MBR type-0x0C FAT32 (volume label `SSE42HV`, LBA 2048) built from
the Clover tree of `bochstest\clover_n_s3_master.img` (minus the rig's
Bochs-container loader `drivers/BIOS/SelfTest.efi`) plus the WinPE tree of
`bochstest\winpe_m2_pristine.img` (byte-identical), plus the hw driver at
`EFI/CLOVER/drivers/UEFI/Sse42HvDxe.efi`, `EFI/BOOT/BOOTX64.EFI` = CloverX64,
and a `config.plist` with `Timeout=3`, `DefaultVolume=SSE42HV`,
`DefaultLoader=\EFI\Microsoft\Boot\bootmgfw.efi` and one WinPE GUI entry.
The `.iso` adds an oscdimg ISO9660/UDF header (`CD001` PVD, UDF `BEA01`) in
sectors 0..1247, an MBR in sector 0, and the same FAT32 partition at LBA 2048.
Write mode: **DD only** (Rufus DD image mode; Etcher/dd verbatim); not an El
Torito disc, no legacy/CSM path, Secure Boot must be off.

Verification of the image: MBR/BPB fields, volume label, 37 files; driver,
WinPE files and CloverX64 hashed byte-identical to their sources; config
parsed and checked; Clover loader excluded.

UEFI boot probe (`tmp\bc_usbtest.txt`, OVMF_v56w_shell firmware, 2 vCPU): the
firmware enumerated the MBR/FAT volume and started its
`\EFI\BOOT\BOOTX64.EFI` (Clover).  Clover loaded the driver from
`EFI\CLOVER\drivers\UEFI` - the milestone block appeared on COM2, all seven
lines:

```
Sse42Hv: CPU gate PASS
Sse42Hv: KAT PASS
Sse42Hv: VMX up on 2 of 2 CPU(s)
Sse42Hv: launching guest (VMLAUNCH)...
Sse42Hv: launch OK - guest running in VMX non-root
Sse42Hv: S3 NOT ARMED - the guest is offered no suspend state
Sse42Hv: handing off to the OS loader (display held 15000 ms)
```

Clover then auto-booted its detected "Boot Microsoft EFI Boot" entry and
`\EFI\Microsoft\Boot\bootmgfw.efi` opened successfully (Clover debug log:
`Loader entry created for ...\EFI\microsoft\Boot\bootmgfw.efi`; COM1:
`[Bds]Booting UEFI Generic 1234 BXHD00011`, `FSOpen: Open
'\EFI\microsoft\Boot\bootmgfw.efi' Success`).  `S3 NOT ARMED` on this OVMF is
the documented PiDxeS3BootScriptLib failure under Bochs/OVMF, not the driver's
own arming decision; on Clover/legacy the wake chain arms (rig `WAKE-OK`).

Two caveats about the probe:

* The probe copy was writable, so OVMF wrote its own `\NvVars` + Clover log
  into it before booting; the delivered image is the same payload without
  those runtime files.  The 37 payload files and their cluster numbers are
  identical between the probe copy and the rebuilt image.
* Adding a FAT root-directory volume-label entry (so Clover's `DefaultVolume`
  matches the stick by name) correlated with an early exit during OVMF BDS in
  the probe harness, so it was **reverted**: the shipped image relies on
  Clover's auto-detected Microsoft entry, which the probe shows boots the same
  `bootmgfw.efi`.  On a multi-disk machine, pick the USB entry in Clover's
  menu if it appears.
* Re-running the probe with the final rebuilt blob could not be reproduced in
  this environment (OVMF/Bochs exits during BDS on fresh NVRAM regardless of
  the image); the boot-chain evidence above is from the payload-identical
  probe copy.

## 6. audit-3 H-3 — `SSE42HV_WINPE_THUNK_BASE 0x557000`

**Not reachable in a normal boot.**  `git grep` shows exactly one definition
(`Internal.h:154`, plain `#define … 0`, not `#ifndef`-guarded) and four
references, all inside `#if SSE42HV_WINPE_THUNK_SRC` blocks in `VmxExit.c`
(4519/4632/10559/12622).  No `.dsc/.inf/.dec/.ps1` references the symbol, so
no build flag can enable it.  The built hw image's map has no
`VmxTraceWinpeThunkSource` symbol and no WinPE string.  No change needed; the
address is a rig diagnostic constant compiled out of every shipped image.

## 7. Residual / not validated

* Real-hardware S3 (see §3).  The 2-CPU cycle is Bochs/Clover only.
* The ConOut block is not capturable in Bochs (GOP console); it is proven to
  run and hold, but the visible text is only verifiable by photographing the
  board.  A UART-free board has no other capture channel.
* The S3 wake-stub breadcrumbs still write COM1 (`0x3F8`) and are not gated by
  `PcdSse42HvSerialLog`; their polls are bounded so an absent UART cannot hang
  them, and the writes are harmless on a board with no COM1.
* File-based logging is still not available post-EBS; the in-memory ring needs
  a post-mortem dumper.  Next step if a hardware failure needs more than the
  screen + POST card.
* The delivered image was boot-proven on OVMF up to the Windows boot manager
  with a payload-identical probe copy (§5); a boot on the target board is the
  remaining unknown, and re-probing the exact rebuilt blob in the Bochs/OVMF
  harness was not reproducible in this round.

## 8. V57b correction — the target board is legacy-BIOS only

The P5G41T-M LX has no UEFI firmware at all, so the UEFI image above cannot boot
it.  A second artifact was built for the legacy BIOS from the same driver and
the same two rig media:

`out\Sse42Hv_USB_legacy.img` — 639,959,040 B (610.3 MiB), sha256
`DB86AAB97F8C0DFF8125F9761CC3AB021C695777F805CC79E7B5DE2FFFA52CD1`.
README `out\Sse42Hv_USB_legacy_README.md`; driver in it
`62ACD4C66CAAEE3888CCD563D8A90BCD6252F195F9FCE3CD3DD9FA6AA40D0042`
(563,584 B).

Layout: MBR `boot0af` + two FAT32 (0x0C) partitions, because Clover's BIOS
chain loads a FILE named `\BOOT` while WinPE owns a DIRECTORY of that name:

* partition 1 (96 MiB, ACTIVE): VBR = Clover `boot1f32`; `\BOOT` = boot7
  (450,048 B); the CloverEFI tree; `drivers/BIOS/Sse42HvDxe.efi`;
  `config.plist` with `Timeout=3`, `Fast=true`, `DefaultVolume=WINPE`,
  `DefaultLoader=\EFI\Microsoft\Boot\bootmgfw.efi`.
* partition 2 (514 MiB): the WinPE rig partition, byte-identical except its
  BPB hidden-sectors/label and a root-directory `WINPE` label entry (Clover
  reads the label from the directory, not the BPB).

There is no Windows PBR and no BIOS `bootmgr` in this image: CloverEFI is a
UEFI environment built on the legacy BIOS, so it loads bootmgfw.efi as an EFI
application — exactly the mechanism the Clover rigs use for the Linux container.

Evidence (SeaBIOS + Bochs, the same firmware path as the rigs):

* **Exact delivered image**, Bochs 3.1 SeaBIOS: Clover's own log on the stick
  says `Loading sse42hvdxe_hw_hw.efi status=Success`, `label : WINPE`,
  `Checking volume "WINPE" ... match!`, `Loader entry created for
  ...\EFI\Microsoft\Boot\bootmgfw.efi`, `Starting ...
  bootmgfw.efi`, `Loading bootmgfw.efi status=Success`,
  `start image 'bootmgfw.efi'`.  So BIOS -> boot0af -> boot1f32 -> boot7 ->
  CloverEFI -> our driver -> WinPE boot manager is proven on the delivered
  bytes.
* The 15 s milestone block is visible on screen: the driver now also writes each
  line straight into the 80x25 VGA text buffer at 0xB8000 (rows 8..14), because
  CloverEFI loads drivers *before* its own console is initialised - measured:
  the VGA text dump still showed the SeaBIOS screen and the framebuffer was
  blank while the driver ran, so `gST->ConOut` alone had no visible surface.
  The captured text dump during the hold contains all seven lines, including
  `S3 ARMED`.
* WinPE reaching `X:\Windows\System32>` was not observed in Bochs **on this
  legacy/Clover path** (WinPE boots for tens of minutes there); the OVMF
  2-vCPU rig reached it in v56g (`docs/V56_AUDIT_FIXES.md` section 6).
* Earlier runs with a serial-enabled build of the same structure gave KAT
  171/0 (224,000 VM exits in a 200 s run), so the hypervisor is fully alive on
  this path.

The UEFI image (`Sse42Hv_USB.img`/`.iso`) is kept but is NOT for this board.

## 9. V57d � panic screen, entry banner, and the "7" verdict (2026-12-05)

The v57c image's real-hardware symptom ("a `7`, then reboot") is documented in
`docs/V57D_PANIC_AND_ENTRY.md`.  The `7` is Clover's boot7 stage marker
(`CHARACTER_TO_SHOW '7'`, written with BIOS `int 10h` before CloverX64 runs);
it is not the hypervisor and not a POST code.  The v57c image had no
driver-entry banner, so the photo could not prove the driver ran.

v57d changes:

* `Sse42HvPanic.c/h`: every fatal route paints an 80x25 text panic screen at
  `0xB8000` and freezes; the 8042 reset (`0x64, 0xFE`) is gone from
  `HandleTripleFault`/`HandleMachineCheck` and is PCD-gated
  (`PcdSse42HvPanicReset`, default FALSE).
* Driver entry's first instruction paints `Sse42Hv: driver entry` on row 0, a
  stage line on row 1 and a top-right progress tick; POST `0x50..0x57` are the
  same ticks.
* Best-effort previous-run record in a reserved page (shows `record disabled`
  when no fixed page is free; that is what the Bochs/Clover probe does).
* PCDs `PcdSse42HvPanicScreen` (TRUE), `PcdSse42HvPanicReset` (FALSE),
  `PcdSse42HvPanicTest` (0; 1 forces `HandleTripleFault` once in a private
  build).  `PcdDebugPropertyMask` stays 0x6 in the hardware profile.

Evidence: panic screen forced and captured in Bochs/SeaBIOS
(`symbols\kd\legacypanic4\vga_legacypanic4.txt`); exact delivered legacy image
booted with banner + milestones and Clover reaching `bootmgfw.efi`; eight rig
arms green (KAT 171/0, both S3 WAKE-OK, Clover silent COM2 = 0 B).  Full
details and hashes in `docs/V57D_PANIC_AND_ENTRY.md`.
