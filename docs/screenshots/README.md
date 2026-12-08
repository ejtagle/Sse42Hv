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
| [`bootmenu-1024x768x32.png`](bootmenu-1024x768x32.png) | 194,359 | 1024x768 | `EB8A82FC4259E48F7571E69042B64D0369A37821612269EA57CC506402B10DB9` |
| [`bootmenu-800x600x32.png`](bootmenu-800x600x32.png) | 123,926 | 800x600 | `AF3283B6431FED27EC8E995B962D1332B9A58E18ADF193D61566F0FDE9EB4901` |
| [`bootmenu-text-fallback.txt`](bootmenu-text-fallback.txt) | 6,561 | 80x25 | the no-VBE raw text dump + COM1 markers + the 0xB8000 attribute rows (table rows overwritten by the CSM, stated in the file) |

Neither image contains WinPE media, a `.wim`, a disk image or any other
Microsoft payload: both are framebuffer dumps, and nothing in them can be turned
back into the media they were booted from (`docs/CI.md`, "The licence
boundary").

**There is no Linux guest screenshot, and the reason is now measured.**  The
guest side works: since 2026-12-08 the CI 2-CPU Linux arm boots the real kernel
to `/init` on a real framebuffer console - the kernel logs `fb0: VESA VGA frame
buffer device` and `Console: switching to colour frame buffer device 160x50`
(`docs/logs/rig-linux-2cpu-run-48081617616-com1.txt`) - so the screen exists.

The **host-side capture hook** used to return `0xFF` for the whole frame, and
that was Bochs patch `0003` reading a **stale address**: `BX_VGA_RGB` read the
VBE linear framebuffer with `DEV_MEM_READ_PHYSICAL()`, which walks the
memory-handler chain and answers `0xFF` when nothing decodes the address.  On
this arm the guest moves the address: at tick 85,422,258,804 Linux re-assigns the
VGA's PCI BAR, and `bochs.log` (rig run **48081617616**) records
`Memory access handlers unregistered: 0x80000000 - 0x80ffffff`, then
`Register memory access handlers: 0xc0000000 - 0xc0ffffff` /
`BAR #0: mem base address = 0xc0000000`.  The geometry carried the base the
loader published before the move (`0x80000000`), so the read answered `0xFF` for
all 4,096,000 bytes - at that base and, in a PCI configuration, at Bochs'
legacy `0xE0000000` as well (nothing decodes it there).

**Bochs patch `0008` fixes the hook** (`hw/bochs/README.md` section 3): it reads
through the adapter's own `mem_read()`, asks the adapter for its live LFB window
(`get_lfb_base()`), follows the window when the geometry's base is stale
(`BX_VGA_RGB: 0x80000000 is not served by the VGA adapter ... read the adapter's
live window 0xc0000000-0xc0ffffff instead`), and **fails by name** on a flat
frame (`capture FAILED (FLAT-FRAME)`, no file written) rather than publishing a
plausible-looking picture of nothing.  Measured on the run's own firmware and
guest container: the frame after the move is no longer `0xFF` (4,096,000 bytes,
**106 distinct byte values**).

That frame is **not** the Linux console, though: it is the firmware's TianoCore
splash, and it never changes (a checksum over the frame changes once, early, and
never again), so the kernel's `fbcon` output is not reaching the emulated
adapter after the BAR re-assignment.  The capture step therefore publishes the
frame only as "the adapter's framebuffer", never as "the guest's console", and no
Linux-guest screenshot is claimed.  The remaining defect is guest-side (the
kernel's framebuffer writes stop landing in the device), not in the hook, and it
needs its own arm.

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

1. **The supported-keys line is styled per run.**  The exact line is

   ```
   [Up/Down/+/-]: Select  [Enter] Boot  [S] Support  [R/Esc] Rescan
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
| key runs width | 474 of 672 | 367 of 525 |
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

The camera is the repository's **test-only RAM-copy build**, the same one the
`banner-*` captures documented: `-DSSE42HV_BOOTMENU_SCREENSHOT=1` makes the
boot manager copy its finished framebuffer to physical `0x20000000`, and
`-DSSE42HV_BOOTMENU_SCREENSHOT_HOLD=1` stops it after the page is painted so
`BX_MEMDUMP` can read the copy at leisure.  (This round the hold waits for the
*painted-with-entries* page instead of the pre-enumeration splash, so the
captured page is the one with the PAYLOAD row.)  **The shipped build does not
contain the copy or the hold.**

Why the RAM copy this time: the committed previous round's frames were LFB
reads, but the hook of that build returned `0xFF` for the whole 3 MiB after the
menu paints (measured: the dump file was 3,145,728 bytes of `0xFF`, and the
1024x768 mode line reported `base=0xE0000000`).  The RAM-copy path reads the
pixels the menu actually drew and does not depend on the LFB being mappable by
the hook.  The copy is a plain `CopyMem` of the framebuffer; nothing is
retouched.

Since Bochs patch `0008` the LFB hook works on this rig too, and it was verified
against this camera: the 1024x768 page captured through `BX_VGA_RGB` /
`BX_VGA_GEOM` at `0xE0000000` is **byte-identical** to the camera frame
(SHA256 `2D4F01909050A0333720117726C8BB3DB40281CDA3E2B26B4854E5DDDF0D1D04`) -
37,905 distinct RGB colours, page-background mean luminance 0.3 against 66.3 in
the title band (max 255).  The camera build is kept for the committed frames
because it is the build they were made with, not because the hook needs it.

| | |
|---|---|
| **Rig** | Bochs 3.1, the project's five-patch build (`bochs.exe` SHA256 `899EC09DDB3BB826A70046353CE86C43442FB206DE6DF01427A95F763CE3AE30`), `cpu: count=1, model=core2_penryn_t9600, ips=400000000`, `megs: 1024`, `display_library: nogui`, `pci: enabled=1, chipset=i440fx` (Bochs ISA VGA), `vga: extension=vbe`, `fw_cfg: enabled=0` |
| **BIOS** | `bios/BIOS-bochs-latest` at `0xfffe0000` + `VGABIOS-lgpl-latest.bin` |
| **Media** | the menu image built by `hw/release/mk_bootusb.py` from the **camera** build (`95,712 B`, the test-only screenshot/hold defines) and the prod driver `Sse42HvDxe_hw_prod.efi` 605,888 B; a second ATA disk (the `PAYLOAD` disk, SHA256 `89140E34...`) supplies the one real entry |
| **Camera build** | the same sources with `-DSSE42HV_BOOTMENU_SCREENSHOT=1 -DSSE42HV_BOOTMENU_SCREENSHOT_HOLD=1` (plus the 800x600 caps for the second frame): **95,712 B**, SHA256 `899A4EF0545237DE84D28CF686850412E613DD41E4B6DA4B93F1AC0F7624DA46` (1024x768) and `90519078A7F3E81F173970F6224DE963B73A7EA37A31AA60AA12AF3FA303E771` (800x600-capped).  The build id on screen is `c7b69ce`: the camera bakes that commit string so the re-capture is byte-comparable with the previous round's frame.  The sources are the font-unlink tree (the four legacy ISO/Marlin blobs are not linked; the runtime KAT covers 2 faces) |
| **Shipped build** | the same tree with no test defines: **95,456 B** (was 104,384 B before the legacy-font unlink; `docs/fonts/README.md` §6) |
| **Capture path** | `BX_MEMDUMP=0x20000000,<W*H*4>,<raw>,4000` (one shot at 80 s, after the hold), geometry recorded by the run's `vga-*.txt`; raw frames converted with `tools/raw2png.py` |
| **Run tags** | `bootmenu-1024x768x32` and `bootmenu-800x600x32`, 2026-12-07, both stopped by the hold (no reset, no boot of the payload) |

| image | mode (menu's own marker) | raw dump | PNG |
|---|---|---|---|
| `bootmenu-1024x768x32.png` | `gfx menu begin mode=1024x768x32 vbe=0x144 base=0xE0000000` | `frame-bootmenu-1024x768x32.bin`, 3,145,728 B, SHA256 `1878EA5E2C0F77E02E11F2B15475D44A854D2061783ECD84473EEC78CFCB4D9C` | 194,359 B, 1024x768, SHA256 `EB8A82FC4259E48F7571E69042B64D0369A37821612269EA57CC506402B10DB9` |
| `bootmenu-800x600x32.png` | `gfx menu begin mode=800x600x32 vbe=0x143 base=0xE0000000` | `frame-bootmenu-800x600x32.bin`, 1,920,000 B, SHA256 `1B16B8415FA11F774D44C2EC93C107ADD4429B599E97299B83B9AA715D7ABFD4` | 123,926 B, 800x600, SHA256 `AF3283B6431FED27EC8E995B962D1332B9A58E18ADF193D61566F0FDE9EB4901` |

The menu images themselves (both 269,980,672 B): SHA256
`73D5DEE7938829D5C4D75F863641A11C1B69089644C849D9F29296B2B0560DF6` (1024x768)
and `6B669EF2D934D8B09EB217F3B76D55EE74235C1F2C49B62F2716F4CD11FC4055`
(800x600).  The payload disk is `89140E3487A7FEA0E9EEAE5E55E57CD68F572A8EDF7E24904CC1393F34230A50`
(the same PAYLOAD disk the previous round used).

The 800x600 build is the **test-only** layout cap the boot menu documents
(`-DSSE42HV_BOOTMENU_MAX_WIDTH=800u -DSSE42HV_BOOTMENU_MAX_HEIGHT=600u`
applied to the staged sources); the shipped build picks the largest mode up to
1024x768.  The layout code is the same in both.

### Verification status

**Emulated evidence for this round's menu, from a real RAM copy of the
framebuffer it drew.**  It is not a hardware result: no board is attached, and
the framebuffer camera is test-only.  The same run's COM1 markers record
`font KAT passed - 2 faces, 190 glyphs decoded`, the layout KAT
(`iiii=20 px WWWW=68 px @1.0x`), the measured column geometry, the key-run
widths and the centring positions quoted above.  The driver is the prod profile
(its own KAT passed in the chain: `driver entry point returned success`,
`driver ACTIVE - KAT passed, VMXON done, protocol installed`).

**Re-captured after the legacy-font unlink, and pixel-identical.**  The four
legacy GfxPack faces were removed from the boot menu executable and from its
runtime font KAT (104,384 B -> 95,456 B, 8,928 B reclaimed;
`docs/fonts/README.md` §6).  Both frames were then re-captured from the new
build with the same rig, the same driver, the same `PAYLOAD` disk and the same
camera defines (build id `c7b69ce` forced so the version line is comparable):
the raw frames and the PNGs are **byte-identical** to the committed ones -
1024x768 frame `1878EA5E...`, PNG `EB8A82FC...`; 800x600 frame `1B16B841...`,
PNG `AF3283B6...`.  The only COM1 differences are the intended ones:
`self image ... size=95712` and `font KAT passed - 2 faces, 190 glyphs
decoded`.  The layout KAT is unchanged (`iiii=20 px WWWW=68 px @1.0x`), which
is the point: the menu draws with the same two faces, so the removed blobs were
never visible.

### File provenance

Both PNGs were produced by `tools/raw2png.py` from the raw RAM dumps whose
SHA256 are in the table above; the PNG SHA256 are in the same table.  Nothing
was retouched.  The menu `.efi` hashes: camera build 95,712 B
`899A4EF0545237DE84D28CF686850412E613DD41E4B6DA4B93F1AC0F7624DA46`
(1024x768) and `90519078A7F3E81F173970F6224DE963B73A7EA37A31AA60AA12AF3FA303E771`
(800x600-capped).  The shipped build (no test defines) is 95,456 B: SHA256
`FEBDF70D711E49AA10DC956131950A68BDE2D377A88F3F3C12FFA9B506BCFB39` (1024x768)
and `A08E1DC5A093BEABE51D35D245F3119F2BC9C6EFC318491F4A31C219A69A67F6`
(800x600-capped); the 1024x768 one is the binary the text-mode run in §4
booted.

## 4. `bootmenu-text-fallback.txt` - the same menu with no VBE at all

**Provenance note:** this capture is from the **previous** shipped menu
(104,384 B, build `c7b69ce`).  The legacy-font unlink changed neither the
text-mode strings nor this code path, so it was deliberately not re-run; the
current shipped menu is **95,456 B** and logs
`font KAT passed - 2 faces, 190 glyphs decoded` (the numbers quoted inside the
capture's COM1 stream are that build's own).  The graphics captures in this
directory are the re-captured ones (§3).

The current shipped menu was nonetheless booted in the same
`vga: extension=none` rig - 95,456 B, SHA256
`FEBDF70D711E49AA10DC956131950A68BDE2D377A88F3F3C12FFA9B506BCFB39` - and its
COM1 stream records `self image ... size=95456`,
`font KAT passed - 2 faces, 190 glyphs decoded`, the unchanged layout KAT
(`iiii=20 px WWWW=68 px @1.0x`) and `entries=1`.  So the text path still
works; the raw dump and attribute evidence below remain the previous build's
capture, and the attribute code was not touched.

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

## How to reproduce the captures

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
