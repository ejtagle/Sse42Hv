# Boot screenshots: what each image is, how it was captured, and what it proves

This directory holds the repository copies of the captures used by the page
[`docs/wiki/Booting-under-the-hypervisor.md`](../wiki/Booting-under-the-hypervisor.md)
(for the GitHub wiki: "Booting under the hypervisor").  Every entry below records
what the image shows, the rig, firmware, capture path and run tag that produced
it, and its verification status.

Three rules apply to this directory:

* **Everything here is emulated.**  Bochs 3.1 with
  `cpu: model=core2_penryn_t9600` (a Penryn-class CPU with SSE4.1 but no
  SSE4.2/POPCNT).  Nothing here was captured on real hardware, and no caption
  may be read as a board result.
* **`README.md` §8 is the authority.**  It is the statement of what is and is not
  verified; these notes restate it per image and add no claim beyond it.
* **`symbols/` is not authoritative.**  It is a working directory that has
  already been pruned once; the files here, committed to git, are the durable
  copies.  The captures were copied from `symbols/`, not moved.

| file | bytes | pixels | SHA256 |
|---|---|---|---|
| [`windows-11-25h2-winpe-console.png`](windows-11-25h2-winpe-console.png) | 14,128 | 1280x800 | `31CB49B233AA4AD17E4F1AE4671969DBDE2B469EBFEF6A4EBAD912601639E227` |
| [`panic-graphics-800x600x32.png`](panic-graphics-800x600x32.png) | 12,338 | 800x600 | `278F68345C190912882D2D24D6040E5236FC79EDBA73ABF647508ECA3B4D8678` |
| [`banner-splash-1024x768x32.png`](banner-splash-1024x768x32.png) | 103,867 | 1024x768 | `15B2B7611B6E3C53F4F652FC562A8238BCD55443F910BF89387DB686EDF8BD45` |
| [`banner-support-1024x768x32.png`](banner-support-1024x768x32.png) | 26,466 | 1024x768 | `C755D727708AFE2D03051742351BB09E0BD493BF70CB0B276DF2373784EAC2A2` |
| [`banner-splash-800x600x32.png`](banner-splash-800x600x32.png) | 70,199 | 800x600 | `B410D53646C1DD6735FCF06EDDA739D53156F697120477AE5020EEF4DD214605` |
| [`banner-text-fallback.txt`](banner-text-fallback.txt) | text | 80x25 | the no-VBE COM1 marker and menu state |
| [`bootmenu-1024x768x32.png`](bootmenu-1024x768x32.png) | 188,743 | 1024x768 | `FDC165E0D85A17C5CA013F916AE067E36415A1A3EEFCA4976D6640E9FC6FAA7C` |
| [`bootmenu-800x600x32.png`](bootmenu-800x600x32.png) | 120,827 | 800x600 | `3F157B04D1F135E3F9C0F8C9214E620510117150632C07403F024FFC2FC34251` |
| [`bootmenu-text-fallback.txt`](bootmenu-text-fallback.txt) | text | 80x25 | the no-VBE raw text dump + COM1 markers (footer overwritten by the CSM, stated in the file) |

Neither image contains WinPE media, a `.wim`, a disk image or any other
Microsoft payload: both are framebuffer dumps, and nothing in them can be turned
back into the media they were booted from (`docs/CI.md`, "The licence
boundary").

---

## 1. `windows-11-25h2-winpe-console.png`

### What the image shows

The WinPE command console of **Windows 11 25H2 WinPE** at
`X:\Windows\System32>`, in a colour, windowed desktop: the window title bar
reads `Administrator: X:\windows\system32\cmd.exe`, the line
`X:\Windows\System32>wpeinit` has run, and the prompt has returned.  The guest's
own graphics stack and window manager are painting, so this is not a text-mode
console capture and not a firmware screen.

`README.md` §8 identifies the guest as Windows 11 25H2 WinPE; that is the
authority for the version.  The image is 1280x800, converted from the rig's raw
1280x800x32 framebuffer dump.

### How it was captured

| | |
|---|---|
| **Rig** | Bochs 3.1, the project's five-patch build (`bochs.exe` SHA256 `899EC09DDB3BB826A70046353CE86C43442FB206DE6DF01427A95F763CE3AE30`), `cpu: count=2, model=core2_penryn_t9600, ips=400000000`, `megs: 3072`, `vga: extension=vbe`, `fw_cfg: enabled=1`, `display_library: nogui`, `panic: action=report` |
| **Firmware** | OVMF, project build; the run's own config loads `OVMF_v56g_shell.fd` at `0xffc00000` with a `flash_data` file.  No test launcher is in this boot chain: the component that calls `ExitBootServices` under the driver and the component that starts CPU1 are both Microsoft's own (see the evidence below) |
| **Media** | `winpe_m2_pristine.img`, a 538,804,224 B (1044/16/63) FAT32 MBR disk on `ata0-master`, opened `volatile` (read-only master + per-run redolog).  Master SHA256 before and after the run: `55FD134B05B36B58EFBD92AEE5C46884C8DD545551E5238DB83AAE0AAB7884AD` (unchanged) |
| **Capture path** | framebuffer dump `BX_VGA_RGB` / `BX_VGA_GEOM` (Bochs patch 0003, `hw/bochs/README.md` §2), geometry `1280x800x32,0xC0000000`; 1,305 framebuffer writes, 192 distinct frames, copied by the harness and converted from the raw 4,096,000 B dump with `tools/raw2png.py` |
| **Run / tag** | `v56g_shell`, started 2026-12-04 18:43:27 -03:00, ended 19:23:27 -03:00, 2400 s budget, `stop_reason=budget` (Bochs killed at the budget, `bochs_exit=-1`), `crash_verdict=CLEAN` |
| **Evidence file** | `symbols/kd/v56g_shell/last_frame.png` (working copy, byte-identical to the file here), with `RUN.txt`, `MANIFEST.txt`, `frames_v56g_shell.csv` and the raw `last_frame.bin` |

### The kernel's own values, read with a debugger

The same WinPE profile was booted again with the Kernel Debugger transport
enabled and a KD client attached (`winpe_m2_kd.img`, SHA256
`DDC70CE8...5F13`, tag **`v56g_kd`**, 2100 s).  The client read the guest
kernel's own structures - not a shell echo - at t = 1200.6 s, 1506.1 s and
1807.6 s:

```
KeNumberProcessors=2  Group0=2  KeMaximumProcessors=2
KeActiveProcessors (KAFFINITY_EX) Count=1 Size=32 bitmap0=0x3
KiBugCheckData code=0x0 p1=0x0 p2=0x0 p3=0x0 p4=0x0 initialized=0x0 (no bugcheck)
```

`Count=1` is the number of affinity groups; `bitmap0=0x3` sets bits 0 and 1, so
two processors are online (the probe records that a plain-`KAFFINITY` reading
would give `popcount=2`).  The KD run ended with a wrapper OOM (a known harness
issue) after the third sample had been written.

The shell run's own COM2 capture shows the handoff and the AP launch:

```
[Sse42Hv] exit-summary why=ebs total=84576 ... cpu-exits 0=84525 1=51 ...
[Sse42Hv] CPU1: SIPI vec=0x01 -> launch (activity=3 waitSipi=1 apState=1 sipiPark=0)
```

with zero `MSR-UNKNOWN-GP`, zero `VM86: rejected`, zero `GUEST TRIPLE FAULT`,
zero `VM-entry failure`, zero `FATAL-HALT`, and 0 `Deliver NMI` lines in the
Bochs log.

### Verification status

**Verified in `README.md` §8, emulated only.**  The verified row is:

> OVMF 2-vCPU rig, Windows 11 25H2 WinPE (`v56g_shell`, `v56g_kd`) | WinPE
> console at `X:\Windows\System32>`; KD probe reads `KeNumberProcessors=2`,
> `KeActiveProcessors bitmap0=0x3`, `KiBugCheckData=0`

**What the pair proves.**  A real Microsoft Windows 11 25H2 WinPE session ran
under the hypervisor on this rig: the Windows loader called
`ExitBootServices` under the driver (reason `ebs`, 84,576 exits), Windows
started CPU1 through the driver's SIPI path, WinPE user mode reached its own
command prompt, and the kernel's own data says two processors are installed and
online with no bugcheck pending.

**What it does not prove.**  Nothing about real hardware, the target board, S3,
the USB boot path (this is an emulated ATA disk) or a full Windows 11
installation (WinPE is the deployment environment: no setup, no servicing
stack, no installed OS).  The frame does not show a shell echo of
`NUMBER_OF_PROCESSORS`: this Bochs build reads `BX_KEYINJECT` once at startup,
so the bytes appended after boot were never typed (`docs/V56_AUDIT_FIXES.md`
§6).  The processor count quoted above is the KD probe's read of
`KeNumberProcessors`, which is the same value the shell would echo, but it is
not a shell echo.

### File provenance

Copied (not moved) on 2026-12-07 from
`symbols/kd/v56g_shell/last_frame.png`; byte-identical (same SHA256).

---

## 2. `panic-graphics-800x600x32.png`

### What the image shows

The driver's **panic screen**, painted into a graphics mode: the 80x25 text
shadow rendered as an 8x16 font blit in an **800x600x32** linear framebuffer
(VBE mode **0x143**, base `0xE0000000`), centred at scale 1 with a red border.
It is not a boot.  It is the screen a failing machine stops on so that a
photograph can be decoded later.

The screen reads (this capture, verbatim):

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
`HaveVmcs = 0` before painting (`DxeMain.c`, `Sse42HvExitBootServicesHook`).
The zeros are the test's, not a fault's.

### How it was captured

| | |
|---|---|
| **Rig** | Clover/SeaBIOS, Bochs 3.1 (same five-patch build), `cpu: count=2, model=core2_penryn_t9600, ips=200000000`, `megs: 1024`, SeaBIOS `BIOS-bochs-latest` at `0xfffe0000`, `vga: extension=vbe`, `fw_cfg: enabled=0`, `display_library: nogui`, Clover disk `clover_n_s3_master.img` (640/16/63) opened `volatile`; master SHA256 `7955FD3F...` identical before and after.  (The run's config file header comment still says "1-CPU Clover rig"; its actual `cpu: count=2` line is the operating setting) |
| **Trigger** | forced panic test at the loader's `ExitBootServices`: the test branch sets VBE mode 0x143 itself, then paints and halts.  The loader had loaded a bzImage container, but the test fires at the handoff, so no guest kernel instruction ran in this run |
| **Capture path** | framebuffer dump `BX_VGA_RGB` / `BX_VGA_GEOM`, geometry `800x600x32,0xE0000000`; raw frame `raw/frame_002_21s.bin` (1,920,000 B, SHA256 `68B15582...`), converted with `tools/raw2png.py` to `frame_002_21s.png` |
| **Run / tag** | `v59_gfxproof`, 2026-12-06 15:29:57 -03:00 to 15:32:07 -03:00, 130.1 s wall, 130 s budget, `stop_reason=budget`, `crash_verdict=CLEAN`, 2 distinct frames |
| **Serial record** | `hw/docs/out/Sse42Hv_gfx_panic_serial.txt` (the run's COM2 log) |

The serial record of the mode path, in order (condensed: the per-call
enter/leave pairs are elided):

```
[Gfx] INT 10h AH=0F returned AL=0x3 (thunk works)
[Gfx] TEST 4F02 enter mode=0x143
[Gfx] TEST set VBE mode 0x143
[Gfx] 4F03 enter
[Gfx] 4F03 leave ax=4F bx=143
[Gfx] current mode from VBE: 0x143 800x600x32 base=0xE0000000
[Gfx] panic painted in graphics: 800x600x32 stride=800 base=0xE0000000 scale=1 source=1
```

`source=1` is the VBE query path (the test build's mode), not the GOP cache.

### Why the machine freezes instead of resetting

`Sse42HvPanicHalt()` issues the reset (`out 0x64, 0xFE`) **only** when
`PcdSse42HvPanicReset` is TRUE, and the shipped default is FALSE.  On FALSE it
spins forever, so the screen stays readable and a phone photo can be decoded;
on the hardware profile it toggles POST `0xE0`/`0xE1` at roughly 1 Hz so a POST
card still shows a live, stopped CPU.  The line
`DISABLED (PcdSse42HvPanicReset=FALSE) - screen stays` is the screen stating
which of the two behaviours is in force.

### Verification status

**The forced panic is a verified row in `README.md` §8, emulated only:**

> Forced panic (`PcdSse42HvPanicTest=1`) | the panic screen paints and the
> machine freezes with no reset

This capture is the **graphics-path variant** of that screen
(`PcdSse42HvPanicTest=3`, which sets VBE mode 0x143 first); the no-reset freeze
is the same halt loop.  The graphics path itself is recorded in
[`docs/V59_AUDIT_AND_GFX_PANIC.md`](../V59_AUDIT_AND_GFX_PANIC.md) §3, not as a
separate row in `README.md` §8.

**What it proves.**  In this configuration the panic path describes an
800x600x32 VBE mode (`4F03` read-back `0x143`, `4F01` gives base `0xE0000000`)
and paints the complete 80x25 shadow into that linear framebuffer - the visible
result is the full screen, not a partial blit - and then halts without a reset.
The text screen at `0xB8000` is painted first on every panic, so the same
information survives if the graphics mode cannot be described.

**What it does not prove.**  It is not a boot and no OS ran to completion in
this run.  It is not a real fault: the context is zeroed by the test, so the
screen demonstrates the layout, not a diagnosis.  It does not prove that a mode
an **OS** selected is described correctly: the test sets `0x143` itself, and the
VBE read-back then describes the mode the test just set.  The driver's
`README.md` §8 "Known limitations" still calls graphics-mode panic **best
effort** (the VBE query needs a callable real-mode BIOS; the GOP cache can be
stale; the active probe is off by default), and this capture does not change
that.  Nothing here is real hardware.

### File provenance

The committed original is
[`hw/docs/out/Sse42Hv_gfx_panic_800x600.png`](../../hw/docs/out/Sse42Hv_gfx_panic_800x600.png);
the copy here is byte-identical (SHA256
`278F68345C190912882D2D24D6040E5236FC79EDBA73ABF647508ECA3B4D8678`).  The
working-directory frame `symbols/kd/v59_gfxproof/frame_002_21s.png` has the same
SHA256, and its raw source `raw/frame_002_21s.bin` is what the rig dumped.

---

## 3. `bootmenu-1024x768x32.png`, `bootmenu-800x600x32.png` - the one-screen boot menu

### What the images show

The **boot manager's one-screen menu** from the shipped release-candidate
image: the circular identity logo at the left, the title, the version/build
line, the hypervisor status block (`hypervisor: ACTIVE - KAT passed, VMXON
done, S3 policy applied`, `CPUs: 1 logical (ACPI MADT)`, `S3: armed (ACPI rev
0, \_S3 present in the DSDT)`), the volume/entry table with the payload entry
selected, the key help and the **copyright + Ko-fi footer**, all on one
screen.  The 1024x768 frame also shows the boot countdown (`Booting entry 1 of
1 in 5 s`); the 800x600 frame, `4 s`.

These two frames are the **post-fix** images of the defects this round
addresses:

* **The logo is circular, not squashed.**  The firmware asset is a 256x256
  JPEG generated by a *square crop* centred on the emblem
  (`tools/mk_logo.py`: source 1376x768, emblem bbox `(359,52)-(1018,716)` =
  659x664, square crop `(336,32)-(1040,736)` = 704x704, then resized).
  Measured in the committed JPEG: emblem bbox **240x241**, `|dw| = 1`.
  Measured on the two captures: **240x241** inside the 256x256 logo box at
  1024x768 and **187x188** inside the 200x200 box at 800x600 - circular on
  screen, with the same single `Size` scale on both axes
  (`Sse42HvBootGfxDrawLogo`, and the header refuses a non-square source with
  `#error`).
* **Body text advances proportionally.**  The ISO body face's stored advances
  are all the nominal 6-px cell (its source `.FON` is fixed-pitch), so the
  pitch rule detects a nominal-cell face and advances each visible glyph by
  its own bitmap width + 1.  The build's own layout KAT logs
  `body face proportional, iiii=8 px WWWW=24 px @1.0x` in both captures; at
  the real body scales that is 12 vs 40 px at 1024x768 and 12 vs 32 px at
  800x600.  The word spaces stay real (6 px in the ISO face, 5 px in the
  Marlin title face), so the capture reads `software-emulated SSE4.2/...`
  rather than the collapsed `software-emulatedSSE4.2` of the broken
  intermediate build.

These are real **`BX_VGA_RGB` framebuffer reads of the VBE linear
framebuffer** from the **shipped** boot menu, not a test-only RAM copy: the
rig boots with `pci: enabled=1` so the VBE LFB is a mapped region and Bochs'
patched hook can read it at `0xE0000000`.  The `slot1=pcivga` configuration
(not PCI itself) is the one that used to hang DUET before DUET patch 0007; this
rig keeps Bochs's ISA VGA.
The earlier `banner-*` captures in this directory are from the previous
fixed-cell renderer and used a RAM-copy build; they are kept as history, but
they are not the current menu.

| image | mode (menu's own marker) | raw dump | PNG |
|---|---|---|---|
| `bootmenu-1024x768x32.png` | `gfx menu begin mode=1024x768x32 vbe=0x144 base=0xE0000000` | `frame-bootmenu-1024x768x32.bin`, 3,145,728 B, SHA256 `2B4F59EE671D5248E9B0ABBCEC9BB61921A1E5F48D76CEBB95063D49918EAAD8` | 188,743 B, 1024x768, SHA256 `FDC165E0D85A17C5CA013F916AE067E36415A1A3EEFCA4976D6640E9FC6FAA7C` |
| `bootmenu-800x600x32.png` | `gfx menu begin mode=800x600x32 vbe=0x143 base=0xE0000000` | `frame-bootmenu-800x600x32.bin`, 1,920,000 B, SHA256 `32A0C170054ED8B6E9C0A5D28DCD9A20D617CAC58D7010CC70ECF97CA3F55867` | 120,827 B, 800x600, SHA256 `3F157B04D1F135E3F9C0F8C9214E620510117150632C07403F024FFC2FC34251` |

### How they were captured

| | |
|---|---|
| **Rig** | Bochs 3.1, the project's five-patch build; `cpu: count=1, model=core2_penryn_t9600, ips=400000000`, `megs: 1024`, `display_library: nogui`, `pci: enabled=1, chipset=i440fx`, `vga: extension=vbe`, `vgaromimage` = `bios/VGABIOS-lgpl/VGABIOS-lgpl-latest.bin`, `romimage` = `bios/BIOS-bochs-latest` at `0xfffe0000` |
| **Firmware** | none: the release image's own patched DUET (legacy BIOS) chain - Bochs BIOS boots the image, DUET's BDS starts `\EFI\BOOT\BOOTX64.EFI` |
| **Media** | the two FAT32 images assembled by `hw/release/mk_bootusb.py` from **this fix's** boot menu (the shipped build, no test defines) and the prod driver: `Sse42HvDxe_hw_prod.efi`, 605,888 B, SHA256 `F878379FC6F7C4D52736321A6981C2A9D69C6109DB30B9D1CE48CD6A11714F44`; boot menu `.efi` 95,488 B, SHA256 `890B5F09842932C23B88AC5160C7E788D4022C29BBDFC002C1B65C14BF123899` (1024x768) and `9D01428955A45E5F3A11E5F11EC93B88D495CEB148B06A65CB866211A35064C6` (800x600-capped build).  A second ATA disk (`mk_payload_disk.py`, label `PAYLOAD`) carries the probe payload, so the menu has one real entry to show |
| **Capture path** | `BX_VGA_RGB` + `BX_VGA_GEOM` (`1024x768x32,0xE0000000` and `800x600x32,0xE0000000`; note the geometry separator is a comma), converted with `tools/raw2png.py` |
| **Run / tag** | `bootmenu-1024x768x32` and `bootmenu-800x600x32`, 2026-12-07, 0 hardware resets in each; the container was stopped a few seconds after the menu's `gfx menu end` marker so the frame is the complete painted page |

The 800x600 build is the **test-only** layout cap the boot menu documents
(`-DSSE42HV_BOOTMENU_MAX_WIDTH=800u -DSSE42HV_BOOTMENU_MAX_HEIGHT=600u` applied
to the staged sources by `tools/build_bootmenu_local.ps1 -ExtraDefines`); the
shipped build picks the largest mode up to 1024x768.  The layout code is the
same in both.

`logo=absent` in the menu's `gfx menu begin` line is the readiness probe at the
moment the line is logged - it is written *before* `PaintGfxMenu()` decodes the
JPEG - and the frames show the decoded emblem, so the marker is not evidence
that the logo failed.

### Verification status

**Emulated evidence for the release candidate's own menu, and for the
`BX_VGA_RGB` capture path on a PCI-enabled rig.**  It is not a hardware result:
no board is attached, and the target board's VGA is a PCI device while this rig
deliberately keeps Bochs's ISA VGA.

The same runs' COM1 markers (machine-readable, above the console echo) record
`font KAT passed - 4 faces, 896 glyphs decoded`, the layout KAT measurement,
`driver entry point returned success` and `driver ACTIVE - KAT passed, VMXON
done, protocol installed`.  The driver is the prod profile, whose
`PcdDebugPrintErrorLevel` compiles out the `[KAT] Summary` line, so these
captures prove the KAT *passed*, not its printed total; the source
registration audit (`tools/kat_registration.py`) reports 173 tests and is
unchanged by this work.

### File provenance

Both PNGs were produced by `tools/raw2png.py` from the raw dumps whose SHA256
are in the table above; the PNG SHA256 are in the same table.  Nothing was
retouched.  The `.efi` and image hashes are the inputs recorded by
`hw/release/mk_bootusb.py` for those runs.

## 4. `bootmenu-text-fallback.txt` - the same menu with no VBE at all

With `vga: extension=none` the menu logs
`gfx menu skipped - no GOP/VBE graphics mode, text console kept` and paints the
same words on the 80x25 console, including the copyright/Ko-fi footer
(`Sse42HvBootMenu.c`, the `PaintRow (ROW_SPARE, ...)` call the graphics page
uses too).  The committed file is the raw `BX_VGA_DUMP` of the 80x25 buffer plus
the COM1 marker stream and a note.

This file was regenerated from the **fixed** build (95,488 B menu, same prod
driver).  It carries the new `layout KAT passed - body face proportional,
iiii=8 px WWWW=24 px @1.0x` line, which runs before any graphics mode exists,
and the same `entries=1` / PAYLOAD row as the graphics capture.  The 80x25
renderer itself is unchanged: it draws the same `Sse42HvBootText` lines through
`PaintRow`, and the graphics-face changes do not reach it.

It is **not** a clean picture of the footer: the DUET+CSM console that makes the
disk visible also writes its INT13 lines into the same `0xB8000` buffer and
overwrites the bottom rows before the dump settles, so the footer line is not
legible there.  The footer is proven on screen by the two graphics captures in
this directory.  The limitation is stated in the file itself and in
`docs/CI.md`; the previous round's `banner-text-fallback.txt` had the same
constraint and recorded the COM1 marker stream only.

---

## How to reproduce the captures

The gates and the rig commands are in [`docs/CI.md`](../CI.md): the three
per-push workflows (`verify`, `build`, `rig`), the manual/nightly `winpe` arm,
the local OVMF build (`prepare-ovmf.ps1`), the Bochs build and the debugger
channel smoke test, and `assert-rig.ps1`.  The framebuffer captures need the
patched Bochs (`BX_VGA_RGB` / `BX_VGA_GEOM`) plus `tools/raw2png.py`.

The one capture that does not exist is a **real board**: no board is attached to
any runner, the board has never been recorded running the driver to a booted OS,
and `README.md` §8 still lists the driver on the target board under
"Not verified".  A real-hardware capture is outstanding.

---

## The identity splash and support page (2026-12-07) - previous renderer, kept as history

These three frames are the boot manager's **graphical splash** and its
**support page** from the **pre-fix** build: the old fixed-cell renderer with
the 5x title / 2x body blits, the pre-square-crop logo and the RAM-copy capture
path.  They are kept as the "before" evidence for the logo-aspect and
letter-spacing fixes; the current menu is §3 above.  Bochs 3.1 +
Bochs's own BIOS (`BIOS-bochs-latest`, the BIOS the V59 panic capture used) with
`cpu: model=core2_penryn_t9600`, `vga: extension=vbe`.  The driver is the prod
profile; the boot manager is the release build.

| image | mode | layout | proof |
|---|---|---|---|
| `banner-splash-1024x768x32.png` | 1024x768x32, VBE mode `0x144`, LFB `0xE0000000` | title 5x (40x80 px glyphs), body 2x, logo 256x256 | `SSE42HV-BOOTMENU: splash begin mode=1024x768x32 vbe=0x144`, then `splash end` |
| `banner-support-1024x768x32.png` | same | title 3x, body 2x, 60 columns, 2 pages | `support begin mode=1024x768x32 vbe=0x144 cols=60 pages=2` |
| `banner-splash-800x600x32.png` | 800x600x32, VBE mode `0x143`, LFB `0xE0000000` | title 5x, body 2x, logo 200x200 | `splash begin mode=800x600x32 vbe=0x143` |

`banner-splash-800x600x32.png` is from a **test build** with the splash cap
lowered to 800x600 (`-DSSE42HV_BOOTMENU_MAX_WIDTH=800u
-DSSE42HV_BOOTMENU_MAX_HEIGHT=600u`); the shipped build picks the largest mode
up to 1024x768.  The layout code is the same in both.

**Why a RAM copy, not `BX_VGA_RGB`?**  The pre-PCI Bochs VBE linear framebuffer
is reported to the guest at `0xE0000000` but this Bochs build's `BX_VGA_RGB`
hook reads `0xFF` from it (measured: 3 MiB of `0xFF`); enabling PCI makes DUET
hang on this image, and the pinned SeaBIOS answers INT 10h but not VBE.  The
three frames therefore come from a **test-only** build
(`-DSSE42HV_BOOTMENU_SCREENSHOT=1`) whose finished framebuffer is copied to RAM
at `0x20000000` and dumped with `BX_MEMDUMP` (delay 1200 ticks).  The copy is not
in the shipped image; the pixels are the real framebuffer the boot manager drew.

**How the run was driven.**  `tools/capture_banner.py` builds the bochsrc, starts
Bochs, watches the `SSE42HV-BOOTMENU:` COM1 stream, and (for the support page)
writes `s` to the `BX_KEYINJECT` file as soon as `entries=` appears.  The raw
1.92/3.15 MB dumps are converted with the workspace's `tools/raw2png.py`.

**Text-mode fallback.**  With `vga: extension=none` (no VBE) and no GOP, the same
menu runs in 80x25, logs `splash skipped - no GOP/VBE graphics mode`, and `S`
shows the same support text as a paginated text page; the `BX_VGA_DUMP`
marker is the evidence (see `banner-text-fallback.txt`).
