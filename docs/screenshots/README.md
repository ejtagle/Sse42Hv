# Boot screenshots: what each image is, how it was captured, and what it proves

> **Milestone record.** This is the evidence index: every entry records a dated
> capture and keeps its date, commit, run tag and capture identifiers. For the
> current state see [`docs/CAPABILITIES.md`](../CAPABILITIES.md) and
> [`docs/CI.md`](../CI.md).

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
| [`bootmenu-1024x768x32.png`](bootmenu-1024x768x32.png) | 194,359 | 1024x768 | `EB8A82FC4259E48F7571E69042B64D0369A37821612269EA57CC506402B10DB9` |
| [`bootmenu-800x600x32.png`](bootmenu-800x600x32.png) | 123,926 | 800x600 | `AF3283B6431FED27EC8E995B962D1332B9A58E18ADF193D61566F0FDE9EB4901` |
| [`bootmenu-text-fallback.txt`](bootmenu-text-fallback.txt) | 6,561 | 80x25 | the no-VBE raw text dump + COM1 markers + the 0xB8000 attribute rows (table rows overwritten by the CSM, stated in the file) |
| [`diag-page-gfx-before.png`](diag-page-gfx-before.png) | 193,347 | 1024x768 | `0909D328F513CB213AAE523115B0E1D6A50E31E51EE1A400A97763CD98B56CFD` |
| [`diag-page-gfx-fixed.png`](diag-page-gfx-fixed.png) | 27,206 | 1024x768 | `E8428836E6DF776D229C265BDA478FFF3160D1EF461CA5F2189C48D280D5DB10` |
| [`diag-page-gfx-800x600.png`](diag-page-gfx-800x600.png) | 19,995 | 800x600 | `843E4991405E03F2A5DAD2F65B1E4024A50F46F93F2406B8883C1FFD3A2A2A7D` |

The `diag-page-gfx-*` frames are the `[D]` visibility proof (Bochs 3.1,
`-DSSE42HV_BOOTMENU_DIAG_AUTOTEST=1 -DSSE42HV_BOOTMENU_SCREENSHOT=1`, the
test-only RAM camera at `0x20000000`).  **Before** (1024x768): the old
`ShowDiagnostics()` ended the graphics mode and painted the 80x25 text buffer,
so the framebuffer still holds the menu - the page was never on the surface.
**After** (1024x768): the same page painted through `InstallPaint()` is on the
menu's own framebuffer (red header band, every indented body row, blue key
band); the run also shows that the graphics painter used to skip any row whose
first character was a space.  Both stored 1024x768 runs log
`diag-autotest PASS pages=3 lines=60`; the 2026-12-10 v4 build adds two
VOLDIAG producer/PCI lines and logs `lines=62`, which is why the check is
[`tools/diag_visibility_check.py`](../../tools/diag_visibility_check.py) on the
frame, not the marker stream (`docs/CI.md`, "The [D] visibility check").

`diag-page-gfx-800x600.png` is the **live 800x600** capture of the same page,
added because the check used to sample the 1024x768 key-band row and reported
that band missing on this frame.  Build: the same menu source with
`-DSSE42HV_BOOTMENU_MAX_WIDTH=800u -DSSE42HV_BOOTMENU_MAX_HEIGHT=600u` added
(menu `1A03166D...B27B`), assembled by `hw/release/mk_bootusb.py` into
`Sse42Hv_Diag800.img` (`0AB0304A...4132`) with the shipped `Efildr20`
(`C27A16BF...7DEE`); rig: the project's USB-enabled Bochs 3.1,
`pci: enabled=1, chipset=i440fx, slot1=pcivga`, `vga: extension=vbe`.  COM1
records `SSE42HV-BOOTMENU: gfx menu begin mode=800x600x32 gop
base=0xC0000000`, `screenshot present end bytes=1920000 pages=469
buffer=0x20000000 h=600 stride=800 bpp=4`, `diag screen page=1..3 of=3` and
`diag-autotest PASS pages=3 lines=60`; the v4 build logs `lines=62`.  The raw BX_MEMDUMP is 1,920,000 B
SHA256 `E9EB178B...B8B3`; the PNG is the conversion of exactly those bytes.
The 800x600 layout derives `line=14`, key rows **313..326**; the old row-410
check fails this frame, the resolution-independent check passes it.
[`tools/diag_visibility_selftest.py`](../../tools/diag_visibility_selftest.py)
runs the committed 1024x768 frame, this live 800x600 frame and a 640x480
synthesis (key rows 291..303), and asserts the moved-band failure message.

None of these images contains WinPE media, a `.wim`, a disk image or any other
Microsoft payload: all are framebuffer dumps, and nothing in them can be turned
back into the media they were booted from (`docs/CI.md`, "The licence
boundary").

**No Linux guest screenshot is committed here; the CI arm captures one per run
and asserts its content.**  The CI 2-CPU Linux arm boots the real kernel to
`/init` on a real framebuffer console - the kernel logs
`fb0: VESA VGA frame buffer device` and
`Console: switching to colour frame buffer device 160x50`
(`docs/logs/rig-linux-2cpu-run-48081617616-com1.txt`).

The **host-side capture hook** reads the adapter's own live window (Bochs patch
`0008`, `hw/bochs/README.md` section 3): it reads through the adapter's own
`mem_read()`, asks the adapter for its live LFB window (`get_lfb_base()`),
follows the window when the geometry's base is stale, and **fails by name** on a
flat frame (`capture FAILED (FLAT-FRAME)`, no file written).  A plain
`BX_VGA_RGB` read of the address the guest started with
(`DEV_MEM_READ_PHYSICAL()`, patch `0003`) walks the memory-handler chain and
answers `0xFF` for the whole frame once the guest moves the VGA BAR.  On this
arm the guest moves the address, and `bochs.log` (rig run **48081617616**)
records `Memory access handlers unregistered: 0x80000000 - 0x80ffffff`, then
`Register memory access handlers: 0xc0000000 - 0xc0ffffff` /
`BAR #0: mem base address = 0xc0000000`.  With the hook following the adapter
the frame is no longer `0xFF` (4,096,000 bytes, **106 distinct byte values**);
without patch `0015` it is the firmware's TianoCore splash, because the kernel's
`fbcon` output did not reach the emulated adapter.

**The emulated ACPI window is sized from the RAM (patch `0015`).**  Bochs'
pre-compiled DSDT hard-coded the PCI0 `_CRS` 32-bit window at
`0xC0000000-0xFEBFFFFF` - the 3 GB aperture - while this arm runs 1 GB of RAM,
for which OVMF's aperture (and therefore the VGA BAR it assigns) starts at
`0x80000000`.  Linux trusting `_CRS` logs `BAR 0 ... can't claim; no compatible
bridge window`, re-assigns the BAR to `0xC0000000`, and `vesafb` keeps painting
`screen_info.lfb_base = 0x80000000`, which then decodes nothing.  Patch `0015`
rewrites the DSDT's `_CRS` window from the RAM size (3 GB keeps `0xC0000000`);
the kernel leaves the BAR where the firmware put it and its console text lands
in the captured frame.  `docs/CI.md` ("The actual cause was the emulated ACPI
window") has the log lines and the both-directions measurement.

The 2-CPU arm publishes two real frames per run in its `rig-output-linux-2cpu`
artifact: `vga-before.png` (the firmware screen) and `vga.png` (the kernel's
fbcon screen at `GUEST: DONE`), and step 11 asserts that the kernel's text is in
the final frame and absent from the pre-console one.  No image is committed here:
these frames are run artifacts, and this directory keeps its standard (a
committed image names the run that produced it, its capture path and its
SHA256).  A future capture can add `linux-fbcon-<mode>.png` with that provenance;
until then the artifact is the evidence and this page does not claim a shipped
screenshot.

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

> **From `23318bd` (2026-12-08) - it predates the shipped key line.**  The
> capture reads the fixed framebuffer hook (Bochs patch `0008`).  The key line
> in this build includes `[A] Install` and `[C] Config` but **not** the
> `[D] Diag`/`[U] USB` pair the shipped v60 menu adds; the build's version line
> reads `build 23318bd`.  The `HYPERVISOR BYPASSED` banner is
> `bypass-banner-1024x768x32.png` below.

The **boot manager's one-screen menu** from the build this page documents: the
circular
identity logo at the left, the title, the version/build line, the hypervisor
status block, the volume/entry table with the payload entry selected, the key
hints, the countdown and the two-line footer, all on one screen.

The type is the two **Adobe Helvetica Bold BDF faces** imported by `gfxpack`
(section 9 of [`docs/fonts/README.md`](../fonts/README.md)): `helvB14` for body
text (cell 21) and `helvB24` for the title (cell 35).  Both carry real per-glyph
`DWIDTH` advances (`i` 5 px, `W` 17 px at 1.0x), so the menu's proportional
layout is the font's own design, not a fallback.

The three things the user asked for in this round, visible in both frames:

1. **The supported-keys line is styled per run.**  The exact line in these
   frames is

   ```
   [Up/Down/+/-]: Select  [Enter] Boot  [S] Support  [A] Install  [C] Config  [R/Esc] Rescan
   ```

   Each `[...]` run (brackets included) is **white `#FFFFFF` on blue
   `#0000A0`**; the words between them are **grey `#A0A0A0` on the black page
   background `#000000`**.  The split is produced by
   `Sse42HvBootGfxDrawTextRuns()` - a general array of `{text, fg, bg}` runs
   drawn by the same antialiased blitter - not by a global text colour.
2. **The countdown is centred on the mode width from its measured width.**
   `Booting entry 1 of 1 in 10 s (any key cancels)` is drawn at
   `(Width - Sse42HvBootGfxTextWidth(...)) / 2`; the status repaint
   (`PaintGfxStatus`) uses the same Y and the same centring, so a tick cannot
   move it.
3. **The footer is two independently centred lines**: the copyright in light
   yellow `#FFE87C` and the support appeal in light orange `#FFA64D`:

   ```
   Copyright (c) 2026 Eduardo Jose Tagle
   If this program is useful to you, PLEASE consider supporting us: https://ko-fi.com/ejtagle
   ```

   Nothing is truncated: the support line is 663 px wide at 1024x768 and 517 px
   at 800x600, inside the 960/750 px available, so it needs neither a smaller
   scale nor a split.

The palette is the requested one, and it was checked against **RGB565**
quantisation (the framebuffer path expands 565 to 888, which can shift a
"light" colour noticeably).  These are the nominal values and what 565 turns
them into - the shift is at most two levels, so the nominal values are used:

| role | request | RGB565 round trip | used |
|---|---|---|---|
| key run background | `#0000A0` | `#0000A2` | `#0000A0` |
| key run foreground | `#FFFFFF` | `#FFFFFF` | `#FFFFFF` |
| hint text | `#A0A0A0` | `#A2A2A2` | `#A0A0A0` |
| screen background | `#000000` | `#000000` | `#000000` |
| copyright | `#FFE87C` | `#FFEB7B` | `#FFE87C` |
| support line | `#FFA64D` | `#FFA64A` | `#FFA64D` |

### The layout defect this round fixes, measured

The previous round put the table columns at fixed offsets: the label at
`X + (BodyLine + 6)` and the size + boot target at `X + TextW / 5`.  At
1024x768 that made the label column **110 px** wide (`TextW/5 = 134` minus the
24-px label offset), while the label it had to hold, `PAYLOAD hd2p1`, was
**127 px** at that build's body scale (the old ISO face at 1.745x).  The index
column was worse: `> 1` measured **26 px** against a 24-px offset.  So the
index painted over the label's first character and the label's tail was
overwritten by the size column - exactly the truncated row in the previous
capture ("`> 1PLAYLOAD hd2p1 821M`" instead of `> 1  PAYLOAD hd2p1  258M`).

The columns are now **measured** with `Sse42HvBootGfxTextWidth()` from the
strings the page actually draws, laid out left to right with a gap:

```
index @ X,  label @ X + max(index) + gap,  size @ ... + max(label) + gap,
boot target @ ... + max(size) + gap          (target keeps >= TextW/4)
```

The firmware logs the result, so each capture carries its own proof.  Measured
in the two captured runs:

| | 1024x768 | 800x600 |
|---|---|---|
| text column x / width | 320 / 672 | 250 / 525 |
| body scale | 54471/65536 = 0.831 | 42555/65536 = 0.649 |
| index column width | 29 | 22 |
| label column x | 358 | 279 |
| label column width | 128 | 98 |
| size column x / width | 495 / 37 | 384 / 28 |
| boot target x / remaining | 541 / 451 | 419 / 356 |
| key runs width (12 runs, incl. `[C] Config`) | 637 of 672 | 493 of 525 |
| `PAYLOAD hd2p1` row width | 475 of 672 | 368 of 525 |
| `LINPAY hd0p1` row width | 455 | 352 |
| `CLOVER hd0p1` row width | 463 | 359 |
| `WINPE hd0p1` row width | 448 | 347 |
| `MYVOLUME1 hd0p1` (9-char label) row width | 496 | 384 |

Every realistic label - the three the user named and a 9-character label with
` hd0p1` - fits with the whole row inside the text column, and no column can
overlap its neighbour: each starts after the previous one's widest string plus
a gap.  A label or the target is shortened with `...` only if it genuinely does
not fit; neither happens here.

The same measurement proves the centring.  Ink extents read back from the
committed PNGs (not from the firmware log):

| line | 1024x768 ink x | centre | 800x600 ink x | centre |
|---|---|---|---|---|
| countdown | 348..676 (329 px) | **512.0** | 273..527 (255 px) | **400.0** |
| copyright | 369..657 (289 px) | 513.0 | 288..512 (225 px) | 400.0 |
| support line | 182..843 (662 px) | 512.5 | 142..657 (516 px) | 399.5 |

(The copyright/support centres land within a pixel of the mode centre because
the ink's left bearing is not the advance's; the advance boxes are centred
exactly, as the firmware log states: copyright 290 px -> x=367 and support
663 px -> x=180 at 1024x768; 226 px -> x=287 and 517 px -> x=141 at 800x600.)

### How they were captured

The frames are **real adapter pixels**, read through the fixed framebuffer hook
(Bochs patch `0008`): `BX_VGA_RGB` + `BX_VGA_GEOM` asks the VGA device for the
window it currently serves and reads it through the adapter's own `mem_read()`,
substituting the live window when the geometry's base is stale.  The menu is
the **hold** build (`-DSSE42HV_BOOTMENU_SCREENSHOT=1
-DSSE42HV_BOOTMENU_SCREENSHOT_HOLD=1`) only so the page stays on screen after
`entries=`; the hold build's RAM copy is not used by these frames.  The
shipped build contains neither define.

| | |
|---|---|
| **Rig** | Bochs 3.1, **baseline + patches 0001-0008** (the capture build: 2,464,256 B, `bochs.exe` SHA256 `E567D63D26DD22AFB06FA78761E9E3A2481EC1317B9D3EBC7ABB654D7B860302`; patch `0008` is the capture fix), `cpu: count=1, model=core2_penryn_t9600, ips=400000000`, `megs: 1024`, `display_library: nogui`, `pci: enabled=1, chipset=i440fx` (Bochs ISA VGA), `vga: extension=vbe` |
| **BIOS** | `bios/BIOS-bochs-latest` at `0xfffe0000` + `VGABIOS-lgpl-latest.bin` |
| **Driver** | the prod profile built at `23318bd`: 608,832 B, SHA256 `830B245F365D308AB659F196FFB5572842CF913CF8517C52A0D76DEB42FCA4AA` |
| **Menu (1024)** | the camera/hold build at `23318bd`: 143,584 B, SHA256 `FF9106F9D18F1BB89ABFEDECA61D3DEED791C20F5073362E43EAD1D034FCBE5F` |
| **Menu (800)** | the same sources with the test-only layout cap (`-DSSE42HV_BOOTMENU_MAX_WIDTH=800u -DSSE42HV_BOOTMENU_MAX_HEIGHT=600u`): 143,200 B, SHA256 `4658005A81C2D6CED2A545B3FF499163A9423911D854C5A9FF1D6AA3D5F7D7E6` |
| **Shipped build** | no test defines: 142,912 B, SHA256 `2DAC02A3866B3B8584D683EC3D40D5E55B94A0570D77C564541E4222160E22AE` |
| **Media** | the stick built by `hw/release/mk_bootusb.py`; the `PAYLOAD` disk by `hw/release/mk_payload_disk.py` (SHA256 `89140E3487A7FEA0E9EEAE5E55E57CD68F572A8EDF7E24904CC1393F34230A50`) |
| **Capture path** | `BX_VGA_RGB=<raw>` + `BX_VGA_GEOM=<W>x<H>x32,0xE0000000` - patch `0008` reads the adapter's live LFB window (the 1024 frame logs `frame 0xe0000000 1024x768x32 = 3145728 bytes, 256 distinct byte values`); raw frames converted with `tools/raw2png.py` |
| **Run tags** | `bootmenu-1024x768x32`, `bootmenu-800x600x32` and `bypass-banner-1024x768x32`, 2026-12-08, all stopped by the hold (no reset, no boot of the payload) |

| image | mode (menu's own marker) | raw dump | PNG |
|---|---|---|---|
| `bootmenu-1024x768x32.png` | `gfx menu begin mode=1024x768x32 vbe=0x144 base=0xE0000000` | `frame.bin`, 3,145,728 B, SHA256 `C846BF5FB7ECD387416E865042EAD820F90A201C24EF51079784C239F5B9D2F1` | 195,121 B, 1024x768, SHA256 `E15582FF0D7477048464E046D5D0476563813550812726CE8A5DFB623BCBDD33` |
| `bootmenu-800x600x32.png` | `gfx menu begin mode=800x600x32 vbe=0x143 base=0xE0000000` | `frame.bin`, 1,920,000 B, SHA256 `87048379E3233C1E4E415EABFF30369503F92426BB115F1D633C54FBFC4AB89E` | 124,530 B, 800x600, SHA256 `8AFA742CECD0543C5F87AF51D1DC1F56669FD1069F163AE0BE565FD6C23013BB` |
| `bypass-banner-1024x768x32.png` | same mode as the 1024 frame, with a bypassed entry | `frame.bin`, 3,145,728 B, SHA256 `2340187CCA328B9B803D0640A6E16F44D4953683D818B2627AFF22CCAB9FBA71` | 199,906 B, 1024x768, SHA256 `B0481B3B3204D7565C5EACF4BD6A390B0377F74450CA5FAC12CA0FE08EACEA21` |

`bypass-banner-1024x768x32.png` is the same page with a GPT/ESP target attached
whose `\EFI\BOOT\BOOTX64.EFI` is this menu with one byte changed in its PE DOS
stub (same size, still loadable, different digest; `hw/install/patch_espfile.py`
rewrites only that file's data bytes).  The menu's own check flags the volume:
the entry row starts `!` in warning red, the two-line red band reads
`HYPERVISOR BYPASSED: \EFI\BOOT\BOOTX64.EFI was replaced (size/digest
mismatch)` / `this disk will boot without the hypervisor - [A] then [I]
repairs it`, and the status line says `Every entry is bypassed - press Enter to
boot one anyway`.  It is a real screen from the same hold run; the target's
boot files were never executed.

The `bochs.exe` with patches 0001-0008 used for these three frames was built with the
recipe in [`hw/bochs/README.md`](../../hw/bochs/README.md) §5.1 (baseline + the
committed patches in `patches/series`, including `0008-vga-lfb-capture-through-
the-adapter.patch`, MSVC x64 Release); the capture tool takes its path with
`--bochs`.

### Verification status

**Emulated evidence from the adapter's own framebuffer, at `23318bd`.**  It is
not a hardware result: no board is attached.  The run's COM1 stream records
`gfx menu begin mode=...`, `entries=1`, the font KAT (`font KAT passed - 2
faces, 190 glyphs decoded`), the layout KAT (`iiii=20 px WWWW=68 px @1.0x`), the
measured column geometry, the key-run widths and the centring positions quoted
above; the driver is the prod profile (`driver ACTIVE - KAT passed, VMXON done,
protocol installed`).  The new Bochs' patch `0008` reads the adapter window
through `mem_read()`, so the bytes are what the device served, not a RAM copy
written by the menu; patch `0008`'s own measurement records the 1024 page as
byte-identical (`2D4F0190...`) to the same page captured through the old RAM
copy on the previous build.

**What it does not prove.**  Emulation only; no board, no USB transport, no
real-hardware VBE.  The 800x600 build is the test-only layout cap; the shipped
build picks the largest mode up to 1024x768 and the layout code is the same.


## 4. `bootmenu-text-fallback.txt` - the same menu with no VBE at all

**Provenance note:** this capture is from the **previous** shipped menu
(104,384 B, build `c7b69ce`).  The legacy-font unlink changed neither the
text-mode strings nor this code path, so it was deliberately not re-run; the
`23318bd` menu is **142,912 B** and its text-mode key line
is `[Up/Down] Select [Enter] Boot  [S] Support [A] Install [C] Config [R/Esc]`
(the bracketed runs white-on-blue, the words grey-on-black).  That line also
predates the shipped v60 `[D] Diag`/`[U] USB` pair.  The `23318bd` 80x25
screen is captured as `bootmenu-text-fallback-80x25.png` in §5; this
`.txt` remains the `c7b69ce` raw dump with its COM1 stream and the row-by-row
attribute evidence.

The `23318bd` menu was nonetheless booted in the same
`vga: extension=none` rig at `23318bd` and its COM1 stream records
`self image ... size=142912`, `font KAT passed - 2 faces, 190 glyphs decoded`,
the unchanged layout KAT (`iiii=20 px WWWW=68 px @1.0x`) and `entries=1`.  So
the text path still works; the raw dump and attribute evidence below remain the
previous build's capture, and the attribute code was not touched.

With `vga: extension=none` the menu logs
`gfx menu skipped - no GOP/VBE graphics mode, text console kept` and paints the
same words on the 80x25 console.  This round the fallback carries the styled key
hints too: the 80x25 path has one attribute byte per cell, so
`[Up/Down/+/-]`, `[Enter]`, `[S]` and `[R/Esc]` are **white on blue
(VGA attribute `0x1F`)** and the words between them are **light grey on black
(`0x07`)** - the exact split the graphics page draws with the run primitive.
The two footer rows use **`0x0E` (yellow)** for the copyright and **`0x06`
(brown, the 16-colour palette's closest colour to the light orange; VGA has no
orange)** for the support line, because the text mode cannot express `#FFE87C`
or `#FFA64D` exactly.  The support appeal is 89 characters and does not fit the
79-column console, so the fallback keeps the URL on its own line
(`Support us: https://ko-fi.com/ejtagle`) rather than truncating it.

The committed file is the raw `BX_VGA_DUMP` of the 80x25 buffer plus the COM1
marker stream, and this round also carries the **attribute evidence**: a
one-shot `BX_MEMDUMP` of `0xB8000` (4,000 bytes, character + attribute per
cell) from a second run, decoded row by row.  It shows row 21 with exactly 30
cells at `0x1F` (the 13 + 7 + 3 + 7 bracketed characters) and 50 at `0x07`, and
the two footer rows at `0x0E` and `0x06`.

It is **not** a clean picture of the whole screen: the DUET+CSM console that
makes the disk visible writes its INT13 lines into the same `0xB8000` buffer
and overwrites rows 8-20 before the dump settles, so the table rows (and part of
row 23) are not legible there.  The key row and the two footer rows are ours and
are legible; the graphics captures in this directory prove the full page.  The
limitation is stated in the file itself and in `docs/CI.md`; the previous
round's `banner-text-fallback.txt` had the same constraint.

---

## 5. The install / verify / settings screens (2026-12-08, commit `23318bd`)

These five are the **`23318bd`** install-flow screens and the 80x25 menu, captured
at commit `23318bd` (`feat(bootmenu): name the bypassed hypervisor, and keep
settings on the media`).  They predate the shipped v60 key line, which adds
`[D] Diag` and `[U] USB`; the CI text probes exercise the current menu, these
committed PNGs do not.  They are **text-mode** screens, because the boot
manager's install, verify and settings pages deliberately leave the graphics
mode and paint the 80x25 console (the same rows on a text-only board and on a
graphics one).  There is no framebuffer to photograph: the capture is the live
`0xB8000` character+attribute buffer, decoded by `tools/text_screen_png.py`
with the emulator's own `bx_vgafont` 8x16 face and the standard VGA palette,
on 9x16 cells (720x400 scaled 2x to 1440x800).

| file | bytes | pixels | SHA256 |
|---|---|---|---|
| [`install-disks-80x25.png`](install-disks-80x25.png) | 32,368 | 1440x800 (80x25 text) | `E5F46105E1BCE975EC59F4E80206249395A15223ED449518F17AA792E1342873` |
| [`install-bypassed-80x25.png`](install-bypassed-80x25.png) | 32,444 | 1440x800 (80x25 text) | `B9306BE4DB5D97F9BFD56F5DCD80FFCBB3399B9FAFC5DD7D267FC6D7AE1E7E37` |
| [`verify-healthy-80x25.png`](verify-healthy-80x25.png) | 25,949 | 1440x800 (80x25 text) | `0228962E307B473C5065818072245C9E2DF8341026E41B8B7AD9253DFD913A40` |
| [`settings-80x25.png`](settings-80x25.png) | 26,793 | 1440x800 (80x25 text) | `2EA425D1324CC98A2E3F224247B33D9C044759FC06ECED739FAE296BE7ADBF0C` |
| [`bootmenu-text-fallback-80x25.png`](bootmenu-text-fallback-80x25.png) | 47,029 | 1440x800 (80x25 text) | `C7FE86A8CBD6CF7B32D1B29141BA03D3AA1F79F71B60A617530C375648A0A6AF` |

### What each image shows

* **`install-disks-80x25.png`** - the `[A]` screen on the stick with the GPT
  disk the installer created attached.  Rows 0 and 1 are the stick itself (DUET
  exposes the boot disk through both its CSM block driver and its ATA driver),
  `MBR`, `not installable`; row 2 is the GPT/ESP disk, `stage1 present`,
  `files match`, **`healthy`**.  The selected row is the stick (row 0), so the
  detail pane shows that refusal; the row the operator wants is row 2 - press
  `Down` twice, then `I` (or `V`).  The key row is the install screen's own
  (`[Up/Down] select  [V] verify only  [I] install/repair  [U] uninstall  [R]`
  and, clipped at 80 columns, `Esc` back).
* **`install-bypassed-80x25.png`** - the same screen with the target's
  `\EFI\BOOT\BOOTX64.EFI` replaced in place by one byte-different, same-size
  copy (the Windows feature-update / `bcdboot` case).  Row 2 now reads
  `differ  BYPASSED`; that is the new `HYPERVISOR BYPASSED` verdict in the
  table.  The file was rewritten with `hw/install/patch_espfile.py`, which
  touches only that file's data bytes - the disk's stage 1, GPT and FAT are
  unchanged.
* **`verify-healthy-80x25.png`** - `V` on the installed disk's own menu:
  `VERIFY ONLY (no write was performed)`, `Verdict now: healthy`, and the
  reason line `installed, but the backup in \SSE42HV\backup is incomplete: run
  repair` (the target was built by `mkgptdisk.py`, which writes the files but
  not the installer's backup).  This capture booted the **installed disk**
  (so its row 0 is selected without a keyboard and the comparison is against
  the same ESP); booting the stick for the independent comparison produces the
  same verdict with the file contents compared.
* **`settings-80x25.png`** - the `[C]` settings page in the 80x25 build:
  `Timeout (seconds) 10 before the default entry boots`, `Default entry (1) 1
  entry 1: PAYLOAD hd2p1`, the status line, and the keys.  This is a
  **test-only proof build** (`-DSSE42HV_BOOTMENU_SETTINGS_PROOF=1
  -DSSE42HV_BOOTMENU_TEXT_ONLY=1`) so the page is painted without a keyboard;
  the screen, strings and save path are the shipped code, only the key loop is
  skipped.  The values are the defaults (10 s / entry 1) - no
  `\SSE42HV\BOOTMENU.CFG` was seeded.
* **`bootmenu-text-fallback-80x25.png`** - the `23318bd` menu with
  `vga: extension=none`: the same page on the 80x25 console, including the
  white-on-blue `[Up/Down]`/`[Enter]`/`[S]`/`[A]`/`[C]`/`[R/Esc]` runs and the
  yellow/brown two-line footer.  The image carries the same DUET+CSM trace that
  the old `bootmenu-text-fallback.txt` does: the CSM's `Primary Secondary
  Floppy HD(...)` debug lines overwrite rows 0/2/6/9-20 of the *same* `0xB8000`
  buffer, so the table and the top of the page are not legible; the key row
  (21), countdown (22) and footer (23/24) are this application's and are
  legible.  It is kept because it is the only committed capture of the attribute
  split from this build; the graphics page (§3) is the clean full-page evidence.

### How they were captured

| | |
|---|---|
| **Rig** | Bochs 3.1, the project's five-patch build (`bochs.exe` SHA256 `899EC09DDB3BB826A70046353CE86C43442FB206DE6DF01427A95F763CE3AE30`), `cpu: count=1, model=core2_penryn_t9600, ips=400000000`, `megs: 1024`, `display_library: nogui`, `pci: enabled=1, chipset=i440fx` (Bochs ISA VGA), `vga: extension=vbe` (or `none` for the fallback) |
| **BIOS** | `bios/BIOS-bochs-latest` at `0xfffe0000` + `VGABIOS-lgpl-latest.bin` |
| **Driver** | the prod profile built at `23318bd`: 608,832 B, SHA256 `830B245F365D308AB659F196FFB5572842CF913CF8517C52A0D76DEB42FCA4AA` |
| **Menu** | the shipped build at `23318bd`: 142,912 B, SHA256 `2DAC02A3866B3B8584D683EC3D40D5E55B94A0570D77C564541E4222160E22AE`; settings proof: 143,008 B, SHA256 `9CDAB2F5C7E3CBA1FC1E8A0FE6D487103A02533B849FABA8E3C51AFE65898932` |
| **Media** | stick built by `hw/release/mk_bootusb.py` (SHA256 of the four images in `out/screen-capture/manifest.json`); GPT target built by `hw/install/mkgptdisk.py`; payload disk by `hw/release/mk_payload_disk.py` |
| **Camera** | `BX_VGA_RGB` + `BX_VGA_GEOM=80x25x16,0xB8000` - the patched Bochs' physical-memory read of the 4,000-byte text buffer, rewritten every ~1 s; `tools/capture_screens.py` waits on `SSE42HV-BOOTMENU:` / `SSE42HV-INSTALL:` markers and on the expected text before copying |
| **Raw dumps** | `install-disks` 4,000 B `51457C7BAF3806729E996089AF127B6C1EBFA35ADE42D8709C6FBBD7A42FF8DC`; `install-bypassed` `10270F90408F1D422A731252E7667645122FB6DFC52A95B5EECDE1F3C89BAA4E`; `verify-healthy` `25C8052FE3E999F62FB803CB16026A30F50D51177D6DA165B9EC3591218CB994`; `settings` `17D8060D2E51CBA6E96075E4CE6B876DAB2547EABA5B8CA54E6B7EEED95F9DB0`; `text-fallback` `D34008E513A4EB512DCE813A0170360A85F4C607F8954D008EE5BDABA1B214E0` |
| **Run tags** | `install-disks-80x25`, `install-bypassed-80x25`, `verify-healthy-80x25`, `settings-80x25`, all 2026-12-08 |

### What these images prove, and what they do not

They prove that **these bytes were on the emulated VGA text screen** in a real
Bochs run of the shipping binaries at `23318bd`: the install table and its
verdict column, the `BYPASSED` verdict for a replaced loader, the verify
result's `Verdict now: healthy`, and the settings page's values.  They do not
prove anything about a board, and they are not a framebuffer photograph - the
font and colours are the adapter's text-mode font and attributes decoded, not a
VBE image.

**The graphics page is from the same build.**  `bootmenu-1024x768x32.png`,
`bootmenu-800x600x32.png` and `bypass-banner-1024x768x32.png` in §3 are
the `23318bd` pages, captured 2026-12-08 through the fixed framebuffer hook
(Bochs patch `0008`); they show the same `[A] Install`/`[C] Config` key line as
these text screens, and like them they **predate** the shipped v60
`[D] Diag`/`[U] USB` pair.  `tools/capture_screens.py --lfb-capture` is the one
command that re-runs both sets.

---



The gates and the rig commands are in [`docs/CI.md`](../CI.md): the three
per-push workflows (`verify`, `build`, `rig`), the manual/nightly `winpe` arm,
the local OVMF build (`prepare-ovmf.ps1`), the Bochs build and the debugger
channel smoke test, and `assert-rig.ps1`.  The framebuffer captures need the
patched Bochs: `BX_VGA_RGB` / `BX_VGA_GEOM` reads the live LFB through the
adapter (Bochs patch `0008`, which follows the adapter's window if the guest
moved it and refuses to write a flat frame), or the test-only RAM-copy build
plus `BX_MEMDUMP`; both convert with `tools/raw2png.py`.

The one capture that does not exist is a **real board**: no board is attached to
any runner, the board has never been recorded running the driver to a booted OS,
and `README.md` §8 still lists **the driver completing an OS boot** on the
target board under "Not verified" - the board has run the driver, it has not
completed an OS boot.  A real-hardware capture is outstanding.

---

## The identity splash and support page (2026-12-07) - previous renderer, kept as history

These three frames are the boot manager's **graphical splash** and its
**support page** from the **pre-fix** build: the old fixed-cell renderer with
the 5x title / 2x body blits, the pre-square-crop logo and the RAM-copy capture
path.  They are kept as the "before" evidence for the logo-aspect and
letter-spacing fixes; the `23318bd` menu is §3 above (it predates the shipped
v60 `[D]`/`[U]` key line).  Bochs 3.1 +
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

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Labelled a milestone record; history row added. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11: history table added. |
| 2026-12-12 | `c1899dc` | docs: close the matrix contradictions; add the installer operator rig |
| 2026-12-12 | `7b01247` | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-10 | `55f5618` | fix(duet): keep the diagnostic report visible after BDS leaves VGA text |
| 2026-12-10 | `91fbb8e` | tools(diag): derive the visibility geometry; build the 17-block diagnostic image |
| 2026-12-10 | `4d1fb23` | fix(duet,bootmenu): enumerate a hidden PCI function 0; paint [D] on the menu's surface |
| 2026-12-09 | `a555ded` | fix(ci): the ACPI PCI window, so the Linux console reaches the capture |
| 2026-12-08 | `2719d22` | feat(bochs): ICH7 SPI flash controller, and the rung-1 readback arm that proves it |
| 2026-12-08 | `b7eead9` | docs(screenshots): current menu and install-flow screens, captured through the fixed hook |
| 2026-12-08 | `95a8778` | fix(bochs): the framebuffer capture reads the adapter, and a flat frame fails by name |
| 2026-12-08 | `7e53955` | fix(linux-guest): publish type_of_loader, and gate the 2-CPU arm on an observed boot |
| 2026-12-07 | `55ec662` | docs(screenshots): record the post-unlink re-capture and current sizes |
| 2026-12-07 | `1db7019` | feat(bootmenu): unlink the four legacy font faces from the binary |
| 2026-12-07 | `6695971` | docs(screenshots): this round's menu captures, measured layout and palette |
| 2026-12-07 | `c3d198d` | fix(duet): initialise the BiosVideo thunk IRET EFLAGS word |
| 2026-12-07 | `f625d6f` | fix(bootmenu): circular logo crop and a proportional body face |
| 2026-12-07 | `f20a1f4` | docs(screenshots): the missing boot-menu captures, from a real BX_VGA_RGB read |
| 2026-12-07 | `4837231` | docs(screenshots): record the text-mode fallback marker |
| 2026-12-07 | `2b190ff` | feat(banner): identity banner, graphical splash with the project logo, support page |
| 2026-12-07 | `2f86a26` | docs(screenshots): version the boot captures and the wiki page with per-image claims |
