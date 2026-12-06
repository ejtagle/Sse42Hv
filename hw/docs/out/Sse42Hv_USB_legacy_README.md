> **SUPERSEDED - DO NOT BURN.** This describes the v57d image (`Sse42Hv_USB_legacy.img`,
> now renamed `Sse42Hv_USB_legacy_v57d-SUPERSEDED.img`). It has the panic screen but
> **not** the load fix, and it is no longer the production artifact. Burn
> `Sse42Hv_USB_boot7trace_lo.img` next and use `Sse42Hv_USB_v60.img` as production;
> read `Sse42Hv_USB_v60_README.md`.
# Sse42Hv â€” legacy-BIOS USB image for the ASUS P5G41T-M LX (no UEFI)

Build round 2026-12-05 (v57d).  This is the **legacy-BIOS** image for the
G41/ICH7 board (no UEFI firmware, no Secure Boot, no CSM switch).  The previous
UEFI image (`Sse42Hv_USB.iso` / `Sse42Hv_USB.img`) cannot boot this board and is
not used here.  **Read Â§8 before you suspend anything.**

This round exists because the v57c image booted on real hardware, showed a
single **"7"** on screen, and then the machine **rebooted**.  This build makes
that failure visible instead of destructive: an entry banner proves whether the
driver ran, and a frozen panic screen replaces the old 8042 reset.

---

## 1. What you got

| file | bytes | sha256 |
|---|---|---|
| `out\Sse42Hv_USB_legacy.img` (**write this**) | 639,959,040 (610.3 MiB) | `BF319291DA3E99C20282D341B30E00353E94168D4743389A8947FC7E2C730A23` |
| driver inside the image, `/EFI/CLOVER/drivers/BIOS/sse42hvdxe_hw_hw.efi` | 571,296 | `4C099B62ECC063DBFB68B0F2A995043A7091F4930F70F58F5E3AAFB9E4CF12AF` |

The driver file name inside the FAT partition is
`sse42hvdxe_hw_hw.efi` (the private build's tag name); older text that says
`Sse42HvDxe.efi` refers to the same file.  The image has two FAT32 partitions
(the CloverEFI partition is the active one) and is written in **DD mode** only.

Derived from the two rig-proven media, not built from scratch:

* `bochstest\clover_n_s3_master.img` (`7955FD3Fâ€¦`) â€” the CloverEFI tree and its
  `boot0af` / `boot1f32` / `boot7` BIOS chain, plus `CLOVERX64.EFI` and
  `config.plist`.  The rig's Bochs-container loader `drivers/BIOS/SelfTest.efi`
  is excluded.
* `bochstest\winpe_m2_pristine.img` (`55FD134Bâ€¦`) â€” the WinPE 25H2 payload
  (`\BOOT`, `\BOOTMGR.EFI`, `\SOURCES\BOOT.WIM`, `\EFI\Microsoft\Boot`),
  byte-identical.

Layout: MBR `boot0af` + **two** FAT32 partitions (type `0x0C`), because the
Clover BIOS chain loads a **file** named `\BOOT` while WinPE owns a **directory**
named `\BOOT`:

| # | size | role | contents |
|---|---|---|---|
| 1 (active) | 96 MiB | CloverEFI | `\BOOT` = boot7, `\EFI\CLOVER\â€¦` incl. `drivers\BIOS\sse42hvdxe_hw_hw.efi`, `config.plist` |
| 2 | 514 MiB | WinPE | `\EFI\Microsoft\Boot\bootmgfw.efi` + BCD, `\BOOT\â€¦`, `\SOURCES\BOOT.WIM` |

---

## 2. First: what the "7" on screen was

It was **not** the hypervisor, not a POST code, and not a partial VGA-text
render.  It is **Clover's own `boot7` stage marker**, printed by the 32-bit
loader before CloverX64 starts.  Evidence:

* Clover source, `CloverEFI/BootSector/start.nasm`, lines 25â€“31 and 173â€“178:
  `CHARACTER_TO_SHOW` defaults to `'7'` for the X64 loader (`'3'` for the IA32
  loader) and is written with BIOS `int 10h`, AH=0Eh:
  ```
  mov  ax, 0x0E00 | (CHARACTER_TO_SHOW & 255)
  int  0x10
  ```
  The 32-bit equivalent is in `st32_64.S` (`.equ CHARACTER_TO_SHOW, 0x37` and
  the same `int 10h` block).
* The delivered image's `/BOOT` (450,048 B) is byte-identical to Clover's
  release `boot7` (`sha256 35E78BEAE42111DB4B2974D30E37B8DDF2A1E19F898497EC9FCDDA278DC20063`).
  At file offset `0xA8` the exact code is present:
  `66 B8 37 0E 00 00` (`mov eax,0x0E37`) / `66 BB 0F 00 00 00` /
  `66 B9 10 00 00 00` / `CD 10`.
* Bochs/SeaBIOS runs of the same image show the identical screen: after
  `Booting from Hard Disk...` the only character is `7` â€” at row 17, before
  CloverX64's screen init (`symbols\kd\legacytext\vga_legacytext.txt`).

**What that means for the real-hardware reboot:** the v57c image had no
driver-entry banner, so a photo showing only `7` cannot tell whether
`Sse42HvDxe` ever executed.  The driver's first milestone (`CPU gate PASS`) was
the first thing that could have appeared, and it did not.  The reboot therefore
happened **before the driver's first milestone** â€” either in Clover's
boot7/CloverX64 startup, or in the driver's very early entry.  The leading
hypothesis (a guest triple fault whose old `HandleTripleFault` pulsed the 8042
reset line, `IoWrite8 (0x64, 0xFE)`, which Bochs ignores but real hardware
honours) is **plausible but not proven** by the "7" alone.  This build's first
instruction paints an unmistakable banner, so the next photo answers it.

---

## 3. How to write it â€” DD MODE

This is a raw disk image, not an ISO9660 file.  Do not burn it and do not let a
tool treat it as an ISO.

* **Rufus**: select the file; when asked choose **"Write in DD image mode"**.
* **balenaEtcher**: writes it verbatim â€” fine.
* **Linux/macOS**: `sudo dd if=Sse42Hv_USB_legacy.img of=/dev/sdX bs=4M status=progress conv=fsync`
  (confirm the device name: this erases it).
* A 1 GiB stick is just big enough; use 2 GiB or larger.

After writing, the stick has **two FAT32 partitions**; the first is the active
one.  If Windows offers to format anything, you wrote it in the wrong mode.

---

## 4. Board settings (P5G41T-M LX)

* **Boot â†’ Boot Device Priority**: put **USB-HDD** (your stick's model) first.
  If the stick is not listed, enable **Legacy USB Support** in the USB
  configuration page, save, and re-enter the BIOS.
* This board has **no UEFI/CSM option** â€” nothing to switch; do not look for
  "Secure Boot", it does not exist here.
* SATA mode (IDE/AHCI) does not matter for reaching the WinPE prompt; WinPE
  contains both storport and the AHCI driver.
* Leave "Quick Boot"/"Full Screen Logo" alone; if the stick is not tried at
  all, disable Quick Boot.
* Use a USB 2.0 port on the back panel (the G41 has no USB 3).

---

## 5. A good boot, screen by screen

1. BIOS POST â†’ it boots the stick.
2. Clover's boot7 prints the `7` (see Â§2).  **Ignore it**; it is Clover's own
   stage marker and stays at row 17 for the rest of this screen.
3. **The driver's first instruction** writes an entry banner **directly into
   the 80Ã—25 VGA text buffer** (no `gST->ConOut`, no boot services):
   * **row 0**: `Sse42Hv: driver entry`, and a one-character progress tick in
     the **top-right corner** (column 79).  The tick changes at every
     milestone: `0`, `1`, `2`, â€¦ `7`.
   * **row 1**: `stage N: <last milestone>`.  On a good boot this ends at
     `stage 7: handing off to the OS loader (display held 15000 ms)`.
   * This banner is the answer to "did our code run at all?"  If a photo shows
     `Sse42Hv: driver entry`, the driver executed.  If it shows only Clover's
     `7`, the driver never reached its first instruction.
4. **Rows 3â€“5 are the previous-run record** (best effort): if a fixed record
   page could be reserved and the previous boot left a valid record, this says
   which stage the previous run reached, its POST code and its RIP.  On the
   Bochs/SeaBIOS legacy probe no candidate page was free, so it printed
   `PREVIOUS RUN: no free record page (record disabled)`.  That is an expected
   best-effort outcome, not a failure; skip it if your board shows it too.
5. **Rows 8â€“14** are the milestone block, written both to `0xB8000` and to the
   firmware console.  It is held on screen for **15 s** (`PcdSse42HvHwConsoleHoldMs`)
   so it can be photographed:

   ```
   Sse42Hv: CPU gate PASS
   Sse42Hv: KAT PASS
   Sse42Hv: VMX up on 2 of 2 CPU(s)
   Sse42Hv: launching guest (VMLAUNCH)...
   Sse42Hv: launch OK - guest running in VMX non-root
   Sse42Hv: S3 ARMED - suspend enabled (RISK: real-HW S3 unvalidated)
   Sse42Hv: handing off to the OS loader (display held 15000 ms)
   ```

   The CPU count depends on the installed CPU (Wolfdale E8xxx/Q9xxx = 2 cores;
   a single-core Celeron prints 1 of 1).
6. Clover then boots the WinPE entry: "Windows is loading filesâ€¦", the Windows
   logo/spinner, then the **WinPE console at `X:\Windows\System32>`**.
7. **That prompt is the success criterion.**  It means the CPU gate passed, the
   KAT passed, VMX is up on every CPU Windows sees, and WinPE booted under the
   hypervisor on a machine with no UEFI.

WinPE on this hardware can spend several minutes at the spinner; do not judge
by wall time.

### Measured in Bochs (legacy SeaBIOS, the same path as the board)

The exact delivered image was booted in Bochs 3.1 with SeaBIOS.  The VGA text
dump during the hold shows the banner, the stage line, the record status and all
seven milestone lines; Clover's own log on the stick shows:

* `Loading sse42hvdxe_hw_hw.efi status=Success`
* `label : WINPE`, `Checking volume "WINPE" ... match!`
* `Loader entry created for ...\EFI\Microsoft\Boot\bootmgfw.efi`
* `Starting ...\EFI\Microsoft\Boot\bootmgfw.efi`
* `Loading bootmgfw.efi status=Success`, `start image 'bootmgfw.efi'`

So BIOS â†’ boot0af â†’ boot1f32 â†’ boot7 â†’ CloverEFI â†’ our driver â†’ WinPE boot
manager is proven on the delivered bytes.  WinPE reaching
`X:\Windows\System32>` is not observed in Bochs **on this legacy/Clover path**
(it boots for tens of minutes there); the board is the remaining check.  The
prompt has been observed only on the OVMF rig (`docs/V56_AUDIT_FIXES.md` §6).

### Rigs (serial-on and silent)

The same driver was exercised on the eight-arm rig pool: OVMF diag/lin/x2APIC,
Clover 2-vCPU, Clover 2-vCPU S3, Clover 1-vCPU S3, and the two serial-off arms.
Result: **KAT 171/0**, kernel `smp: Brought up 1 node, 2 CPUs`, both S3 arms
**`WAKE-OK (0x3)`** (2-vCPU and 1-vCPU), and the Clover serial-off arm reached
`Run /init` with **COM2 = 0 bytes**.  Full table and container hashes in
`work\Sse42HvDxe_hw\docs\V57D_PANIC_AND_ENTRY.md`.

---

## 6. The panic screen

Every fatal route now paints the same 80Ã—25 text screen and then **freezes**.
The old behaviour â€” pulsing the 8042 reset line (`out 0x64, 0xFE`) â€” made the
machine reboot and destroyed the only evidence a serial-free board has.  The
reset is still available but **off by default** (`PcdSse42HvPanicReset = FALSE`).

Fatal routes covered: guest triple fault, VM-entry failure after repair
(0xDE/0xDF), VMRESUME failure (0xAD), root #GP (0xEF), root #PF (0xE2),
any other root exception, unhandled VM exit, machine check, the generic
`VmxFatalSink`, split-brain/AP-teardown fail-close (0xE3), S3 park refusal
(0xE4), untrusted ACPI (0xE5), MADT/x2APIC fail-close (0xE6/0xE7), S3 wake
failure (0xE8) and "S3 sleep did not take" (0xE9).

### 6.1 Layout (row by row)

```
row 0  *** Sse42Hv PANIC - CPU HALTED, PLATFORM NOT RESET ***
row 1  FATAL: <which path fired>
row 2  POST=0x.. field=0x.. cpu=N apic=0x.. reason=N
row 3  vmcs   rip=0x................
row 4  shadow rip=0x................
row 5  rsp=0x................
row 6  cr0=0x................ cr3=0x................
row 7  cr4=0x................ efer=0x................
row 8  LMA=x activity=N cs=0x.... ar=0x.... vmxon=N
row 9  qual=0x........ instrerr=0x........ exits=N
row 10 last exits: XX XX XX XX XX XX XX XX
row 11 root rip=0x................
row 12 cr2=0x................
row 13 last stage: <the last milestone the driver reached>
row 14 PHOTOGRAPH THIS SCREEN, then power-cycle the machine
row 15 platform reset: DISABLED (PcdSse42HvPanicReset=FALSE) - screen stays
row 17 This is the Sse42Hv driver, not a BIOS/Clover message.
```

### 6.2 What each field means

| field | meaning |
|---|---|
| `FATAL:` | The fatal-path class.  Read this first. |
| `POST` | Failure class latched on port `0x80`.  A POST card shows the same value. |
| `field` | VM-entry-failure field class (0xDE path), or the error code for root #GP. |
| `cpu` / `apic` | Logical vCPU index and its APIC ID. `cpu=0` is the BSP. |
| `reason` | VM-exit reason (2 = triple fault, 33 = invalid guest state, 34 = MSR loading, 41 = machine check, etc.). |
| `vmcs rip` | Architectural guest RIP from the VMCS at the exit. |
| `shadow rip` | The driver's software shadow (`gGuestCurrent->OrigRip`); a mismatch with `vmcs rip` is itself a finding. |
| `rsp` | Guest RSP. |
| `cr0`, `cr3`, `cr4`, `efer` | Guest control registers / EFER at the fault (EFER may be the software shadow on this CPU class; see the `LMA` bit). |
| `LMA` | `EFER.LMA` (1 = the guest was in long mode). |
| `activity` | VMCS guest activity state: 0 = active, 1 = HLT, 2 = shutdown, 3 = wait-for-SIPI. |
| `cs` / `ar` | Guest CS selector and access rights (`ar` bits 13/14 are CS.L / CS.D). |
| `vmxon` | 1 = VMX operation was on for that CPU when the screen was painted. |
| `qual` | VM-exit qualification (meaning depends on `reason`). |
| `instrerr` | VM-instruction error (meaningful for `VMRESUME failed`; 0 is "valid"). |
| `exits` | Total VM exits handled by this driver copy before the fault. |
| `last exits` | The last eight VM-exit reasons on that CPU, **oldest first**, in hex.  This is the shape that led to the fault. |
| `root rip` | Interrupted root-mode RIP for a root #GP / #PF / unexpected exception; 0 otherwise. |
| `cr2` | Faulting linear address for a root #PF; 0 otherwise. |
| `last stage` | The last `Sse42Hv:` milestone the driver wrote, i.e. the last thing the normal path did before the fault. |

### 6.3 If the screen is blank or unreadable

The panic screen writes the 80Ã—25 **text** buffer at `0xB8000`, which is the
mode the BIOS/Clover leaves up at driver-load time (the same mechanism that
renders the milestone block).  If Clover has already switched the display to a
graphics mode when the fault happens, the text write may be invisible.  In that
case the halt loop toggles POST `0xE0` / `0xE1` at roughly 1 Hz on the hardware
profile: a POST card showing an alternating `E0/E1` proves the CPU is alive and
frozen in the panic path.  There is no serial port on this board.

### 6.4 How to force the panic screen for testing

A private test profile sets `PcdSse42HvPanicTest = 1` (FixedAtBuild):

```
powershell -ExecutionPolicy Bypass -File tools\build_hw.ps1 -Profile panic
python tmp\build_usb_legacy.py bochstest\Sse42HvDxe_hw_panic.efi bochstest\usb_legacy_panic.img
```

Boot that image: the **first VM exit on the BSP after the guest launch** calls
the real `HandleTripleFault()` once.  The panic screen is painted and the
machine freezes â€” it must **not** reboot.  This was run in Bochs 3.1/SeaBIOS on
the legacy image; the captured VGA text (`symbols\kd\legacypanic5\vga_legacypanic5.txt`)
is:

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

The run then continued to its time budget with the screen frozen and no reset.
`PcdSse42HvPanicReset = TRUE` would pulse `0x64/0xFE` after painting; it is
FALSE in every shipped image.

---

## 7. Milestones, progress ticks and POST codes

The milestone lines are the same as in the UEFI image (see Â§5).  In addition:

* **POST `0x50..0x57`** are the driver's progress ticks: the value written by
  the last milestone.  A POST card that ends at `0x50` means the driver entered
  but never passed the CPU gate; `0x52` means it stopped around the KAT;
  `0x55` means the guest was launched; `0x57` means the handoff line was
  reached.  The top-right on-screen tick (`0..7`) is the same count.
* **`0xDE`/`0xDF`** VM-entry failure (guest state / MSR loading), **`0xAD`**
  VMRESUME failure, **`0xEE`** generic fatal halt or triple fault, **`0xE1`**
  no guest state, **`0xE2`** bad CPU state or root #PF, **`0xE3`** split-brain
  fail-close, **`0xE4`** S3 AP-park refusal, **`0xE5`** untrusted ACPI,
  **`0xE6`/`0xE7`** MADT/x2APIC fail-close, **`0xE8`** S3 wake/re-arm failure,
  **`0xE9`** S3 sleep write returned, **`0xEF`** root #GP / unexpected root
  exception.
* **`0xE0`/`0xE1` toggling** is the panic halt loop (see Â§6.3).

---

## 8. Failure matrix

| screen | meaning | report |
|---|---|---|
| BIOS does not try the stick | boot order / Legacy USB / stick written wrongly | boot order page, how you wrote it |
| Black screen after "Booting from USBâ€¦" | MBR/`boot1f32`/`\BOOT` chain failed | photo, whether Clover ever appears |
| Only `7`, no row-0 banner, then reboot | the driver never reached its first instruction (or the image is not this one) | photo; this is a Clover/boot7-level failure, not a hypervisor fault |
| Row-0 `Sse42Hv: driver entry` present, then reboot before any milestone | the driver ran but died before `CPU gate PASS` | photo of row 0 + the stage line |
| Milestones end at a `FAILED`/`REFUSED` line | driver refused; WinPE boots natively | full block text |
| Frozen at `launching guest (VMLAUNCH)...` | CPU never returned from the launch | last line + POST code |
| **Panic screen** (Â§6) | a fatal route fired; the screen names it and freezes | full-screen photo; the `FATAL:` and `POST` lines are the key |
| Milestones complete, then `X:\Windows\System32>` | **success** | photo of the prompt |
| Milestones complete, then BSOD | Windows started under VMX and bugchecked | stop-code photo |
| Reboot at suspend | port-`0x92` A20 path on this chipset | model + POST code |

---

## 9. S3 â€” enabled, and the risk

The hardware profile sets `PcdSse42HvS3Enable = TRUE` and
`PcdSse42HvS3TestArm = TRUE` (multi-vCPU park allowed).  **Real-hardware S3 is
unvalidated**; the 2-CPU green result is Bochs/Clover only.  On this G41/ICH7
board:

* The wake stub clears A20 through port `0x92` (`andb $0xFC` before setting
  A20).  That fix has never run on a real ICH7; on an affected chipset
  entering S3 can **reset the machine instead of sleeping**.  That is the
  documented failure mode, not a surprise.
* Multi-vCPU S3 requires every AP to park; since v53 a failed park **paints the
  panic screen with POST `0xE4`** and freezes instead of sleeping.  "The machine
  stops instead of suspending" is the designed fail-closed outcome.
* **Test S3 last, after a successful WinPE boot, and expect the first attempt
  may reset the box.**  WinPE itself does not reliably suspend, so a real S3
  test needs an OS that requests it (e.g. boot the installed OS through the
  same Clover by adding an entry, or a Linux live system) â€” the `S3 ARMED`
  line only proves the arm, not the cycle.

---

## 10. What this image does not provide

* No serial output: `PcdSse42HvSerialLog = FALSE` makes `SerialPortWrite()` a
  transport-level no-op (no I/O to `0x2F8`/`0x3F8`, no THRE/TEMT polling, no
  timeout state machine); `PcdDebugPropertyMask` stays `0x6`, so the KAT,
  refusal paths and POST codes are unchanged.
* No file-based logging; the in-memory ring needs a post-mortem dumper.
* Real-hardware S3 remains unvalidated.
* The panic screen assumes the VGA text mode present at driver-load time.  In a
  graphics mode the text may not render; the POST toggle is the fallback.
* The previous-run record is best effort: it needs a free fixed page and a
  warm reset that preserves DRAM.  The Bochs/legacy probe had no free candidate
  page, so it printed `record disabled`; a board may behave the same.
* This is not a UEFI image: it will not boot on a UEFI-only machine unless that
  machine has CSM/legacy boot enabled.

---

## 11. What to photograph on the next hardware attempt

Take photos in this order; each one answers a different question:

1. **The `7` and the rows above it.**  In particular **row 0**:
   * `Sse42Hv: driver entry` present â†’ the driver ran; go to the stage line.
   * No row-0 banner, only `7` â†’ the driver never executed; the fault is in
     Clover's boot7/CloverX64 startup, not in the hypervisor.
   * The **top-right tick** (column 79) tells you the last milestone: `0` entry,
     `1` CPU gate, `2` KAT, `3` VMX up, `4` launch, `5` launch OK, `6` S3,
     `7` handoff.
2. **Row 1**, `stage N: â€¦` â€” the last milestone reached.
3. **Rows 3â€“5**, `PREVIOUS RUN: â€¦` â€” if present, it names the previous run's
   last stage and POST code; if it says `record disabled`, that is expected on
   this build.
4. **Rows 8â€“14**, the full milestone block (during the 15 s hold).
5. **If the machine stops with a panic screen**: the whole screen.  The
   `FATAL:` line and the `POST=` line are the most important; `last stage`,
   `last exits` and `cr0/cr3/cr4` follow.
6. **If it reboots**: a photo immediately before the reboot and the POST-card
   value, if one is fitted.  The alternating `0xE0/0xE1` means it froze in the
   panic path; any other last POST is the last milestone.

Report: CPU model, BIOS boot order entry, whether the row-0 banner appeared,
the last stage/tick, the full panic text if any, and whether the machine
rebooted or froze.

---

## Appendix â€” how the image was assembled

1. `bochstest\Sse42HvDxe_hw_hw.efi` built by `tools\build_hw.ps1 -Profile hw`
   from worktree `work\Sse42HvDxe_hw` (branch `hw-serial`, based on `7314b38`);
   PCD values verified in the generated `AutoGen.h`:
   `PcdDebugPropertyMask=0x6`, `PcdSse42HvSerialLog=FALSE`,
   `PcdSse42HvHwConsole=TRUE`, `PcdSse42HvHwConsoleHoldMs=15000`,
   `PcdSse42HvS3Enable=TRUE`, `PcdSse42HvS3TestArm=TRUE`,
   `PcdSse42HvS3WakeChainPorts=FALSE`, `PcdSse42HvForceX2ApicPlatform=FALSE`,
   `PcdSse42HvDebugTransport=0`, `PcdSse42HvPanicScreen=TRUE`,
   `PcdSse42HvPanicReset=FALSE`, `PcdSse42HvPanicTest=0`.
2. Partition 1 built from the Clover rig image tree with Clover's own
   `boot1f32` VBR and the `boot7` `\BOOT` file; partition 2 is the WinPE rig
   partition (files byte-identical) with a `WINPE` volume label.
3. MBR `boot0af`; four MBR slots, two used.

### Container / rig notes for this round

The six serial-on rigs are run with the hardware driver profiles repacked into
the `lb_hw_*.bin` containers (kernel/initrd bytes unchanged; each repack logs
the sizes).  The exact container hashes and the eight-run pool results are in
`work\Sse42HvDxe_hw\docs\V57D_PANIC_AND_ENTRY.md`.

