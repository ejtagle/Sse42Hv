# Installing an OS on a blank disk, then booting it without a USB stick

This page is the **user-facing procedure**: a machine with no OS, a blank disk,
one Core 2 board, and the goal of an installed OS that boots **from the disk**
through this project's boot chain - no stick in the drive afterwards.

The tool is the boot manager on the hypervisor stick (`A` on its menu).  It
writes the legacy-BIOS half of the chain into the **ESP and protective MBR of a
GPT disk that already has a Windows-style layout**, which is exactly what an OS
installer produces when it installs in UEFI mode.  It does not partition a blank
disk (see [section 7](#7-what-is-not-available-installing-to-a-blank-disk)).

> **Status: this flow is verified in emulation only.**  Every measured result
> behind it is Bochs 3.1 + SeaBIOS with `cpu: model=core2_penryn_t9600`; no
> board has run the install feature, no real Windows-created ESP has been
> installed to, and a full Windows 11 installation has never been completed on
> any hardware.  `README.md` §8 stays authoritative, and
> [`hw/install/README.md`](../hw/install/README.md) is the design record with the
> per-arm evidence.  Section [8](#8-what-is-unproven-and-what-a-first-board-attempt-should-watch)
> lists what a first board attempt should watch for.

---

## 1. The flow, in order

Two media are involved, and they are not interchangeable:

| medium | what it is | what it is for |
|---|---|---|
| **the hypervisor stick** | the release image `Sse42Hv_BootUSB.img`, written in **raw/DD mode** (`README.md`, "Download") | boots the chain on a legacy BIOS; carries `\EFILDR20`, `\EFIVAR.BIN`, `\Sse42HvDxe.efi`, `\EFI\BOOT\BOOTX64.EFI` (this project's boot manager); the manager's `A` screen writes those to the disk |
| **the OS installer** | Windows 11 media (or any UEFI OS installer) | does the partitioning and the file copy; it must install in **UEFI** mode |

The sequence, and what each step should look like:

| # | you do | you should see |
|---|---|---|
| 1 | boot the hypervisor stick (BIOS boot menu: USB-HDD) | this project's boot menu: the `Sse42Hv` logo/splash, `hypervisor: ACTIVE - KAT passed, VMXON done, S3 policy applied`, the volume/entry table, and the key line `[Up/Down/+/-]: Select  [Enter] Boot  [S] Support  [A] Install  [C] Config  [D] Diag  [R/Esc] Rescan`.  If the hypervisor line says `NOT ACTIVE`, the red band above the table names the cause and the driver's own refusal (v60; `D` shows the full record and the CPUID/MSR facts).  If an attached disk carries this project's `\EFILDR20`, `\EFIVAR.BIN` and `\Sse42HvDxe.efi` but its `\EFI\BOOT\BOOTX64.EFI` is not this menu, a red two-line `HYPERVISOR BYPASSED` banner says so (section 5) |
| 2 | boot the OS installer from that menu (select its entry, `Enter`) | the installer's own first screen: Windows Setup, or a Linux distro's boot menu.  The manager loads `\Sse42HvDxe.efi` **before** starting the loader, so the installer runs inside the firmware the driver has prepared, and the deferred VMLAUNCH fires in that loader's own `ExitBootServices` |
| 3 | install the OS normally, choosing the blank disk | the installer partitions as **GPT**: ESP + MSR + OS partition (Windows also adds its recovery partition).  It copies the OS, writes its own EFI boot files, then **reboots** |
| 4 | let it reboot | **nothing boots.**  No OS, no menu, no error attributable to this project - the disk simply has no legacy boot path yet.  This is expected; see below |
| 5 | boot the hypervisor stick again, press **`A`**, select the disk the installer just created, press **`I`**, type `INSTALL` | the install screen with the disk list and the selected disk's details; then the confirmation screen naming every byte range; then the result screen: `SUCCEEDED - every write was read back and compared` and `Verdict now: healthy` |
| 6 | reboot, **remove the stick** | the disk boots on its own: stage 1 -> the ESP's boot sector -> `\EFILDR20` -> DUET -> the boot manager -> `\Sse42HvDxe.efi` -> the OS loader you select.  The OS finishes its own post-reboot installation/OOBE from here |

**The screens, step by step.**  Step 1 is the graphics menu; the install and
verify screens deliberately run on the 80x25 console, so those captures are the
text-mode screen the operator sees.

![Step 1: the boot menu at 1024x768 - the logo, the hypervisor status block, the volume/entry table, the key line and the centred countdown](screenshots/bootmenu-1024x768x32.png)

*Step 1.*  The current menu at `23318bd` (graphics capture through Bochs patch
`0008`; the red `HYPERVISOR BYPASSED` banner is below and in
[`docs/screenshots/README.md`](screenshots/README.md)).  What to look at: the
`hypervisor: ACTIVE` line, the table row you are about to boot, and the key
line.

![The menu when an attached disk's \EFI\BOOT\BOOTX64.EFI was replaced: a red HYPERVISOR BYPASSED band and a warning-red entry row](screenshots/bypass-banner-1024x768x32.png)

*Step 1, the bypass warning.*  If an attached disk carries this project's
chain but its `\EFI\BOOT\BOOTX64.EFI` is not this menu, the menu flags the
entry (`!`), prints the two-line red band, and refuses to make it the silent
timeout choice.

![Step 5: the install screen with the disk list and the verdict column; rows 0 and 1 are the stick, row 2 is the GPT disk (healthy)](screenshots/install-disks-80x25.png)

*Step 5, the list.*  The `[A]` screen as it appears on the stick with the GPT
disk attached: rows 0 and 1 are the stick itself (`MBR`, `not installable`),
row 2 is the disk the installer created (`GPT`, `stage1 present`,
`files match`, **`healthy`**).  Move `Down` to row 2 before pressing `I`/`V` -
the detail pane in this capture shows the stick, because that is where the
selection starts.

![Step 5: the same table when the target's \EFI\BOOT\BOOTX64.EFI has been replaced - row 2 reads differ BYPASSED](screenshots/install-bypassed-80x25.png)

*Step 5, the replaced loader.*  The same screen after the target's
`\EFI\BOOT\BOOTX64.EFI` was replaced in place (same size, one byte different -
the Windows feature-update / `bcdboot` case).  Row 2 now reads
`differ  BYPASSED`: that is the `HYPERVISOR BYPASSED` verdict the table is
meant to surface, and pressing `I` is the repair.

![Step 5 verify: VERIFY ONLY, Verdict now: healthy](screenshots/verify-healthy-80x25.png)

*Step 5, verify.*  `V` on the installed disk's own menu: `VERIFY ONLY (no write
was performed)`, `Verdict now: healthy`, and the reason line for the incomplete
backup.  The independent check is the same operation run from the stick (see
section 5).

Step 3 is only the installer's **first** phase.  Windows Setup partitions and
copies the image, reboots, and continues from the booted OS (specialisation,
then OOBE); Linux installers likewise reboot into the installed system.  Steps
4-6 are what happens in that gap: the installer needs a bootable disk for its
second phase, and giving it one is exactly what step 5 does.  Under the chain
the second phase therefore runs with the hypervisor already active - the point
of the whole exercise.

A note on step 2: the **menu** does not need the installer at first paint, but
it can only list the volumes the firmware has enumerated.  `R`/`Esc` now does a
**connect-all** and then **re-mounts every volume**: `DisconnectController()` +
`ConnectController()` frees the FAT driver's cached volume and root directory
and re-reads the medium, so a same-device **contents** change is picked up
(label and entry list) and the stale-entry case is gone - measured `deep-rescan`
at commit `914ea23` (hosted `rig` run `47987774896`).  It is still not a device
hot-plug - a forced remount is not a USB disconnect/connect - and a **newly
attached** device still depends on the firmware's USB stack, which is unmeasured
on the board; that is why **attach both media at power-on** stays the reliable
path.  See [section 2](#2-the-stick-swap-what-resc-really-does).

### Why step 4 boots nothing

The installed disk is **GPT/UEFI**.  A legacy BIOS does not read a GPT; it
loads LBA 0 and executes the code in bytes 0..445 of the protective MBR.  On a
disk a UEFI installer created, those bytes are **zeroes** - the installer writes
the protective MBR for UEFI firmware to find, not a boot program for a BIOS (it
is also the only state besides this feature's own bytes that the `A` screen
accepts, which is what makes the post-install disk installable in the first
place).  The ESP exists and contains a perfectly good
`\EFI\BOOT\BOOTX64.EFI`, but on a legacy boot **nothing executes it**: the path
from LBA 0 to the ESP is the piece that is missing, and on this machine only
this project's stage 1 provides it.

Depending on the board the symptom varies - "no bootable device", a hang, or the
disk not being offered as a boot device at all - and none of them is a fault in
the installer or in the disk.  The OS is installed; it is just unreachable.

### Why step 6 boots, without the stick

The `A` screen writes the missing path in three parts (the full list of written
byte ranges is on the confirmation screen):

1. **stage 1** into `LBA 0, bytes 0..445` - the MBR code area.  On a stock
   UEFI-created GPT disk that area is zeroes, which the installer accepts; bytes
   446..509 (the partition table) and 510..511 (`0x55AA`) are read, compared and
   **never written**.  Stage 1 is 446 bytes of 16-bit real mode
   (`hw/install/gptstage1.asm`): it requires `INT 13h` extensions, reads LBA 1,
   walks the GPT entry array for the **ESP type GUID**, reads that partition's
   `StartingLBA` and far-jumps to its boot sector.  It only ever reads sectors;
   every failure paints a ten-character code on VGA text row 1 and halts:
   `S1: NO EDD`, `S1: BAD GPT`, `S1: NO ESP!`, `S1: BAD VBR`;
2. **the ESP's boot sector** (`LBA <ESP start>, sector 0`) - DUET's pinned FAT32
   boot sector (`bs32`) with **this ESP's own BPB**, `BPB_HiddSec` forced to the
   ESP's start LBA.  This is what loads `\EFILDR20`; a stock UEFI ESP's boot
   sector does not (UEFI firmware ignores it, so nobody ever needed it to);
3. **four files on the ESP** - `\EFILDR20` (DUET firmware volume),
   `\EFIVAR.BIN` (DUET's 16 KiB NV store, created once and never rewritten),
   `\Sse42HvDxe.efi` (the hypervisor) and `\EFI\BOOT\BOOTX64.EFI` (this
   project's boot manager).

```
before step 5:  LBA 0 = zeroes ............ nothing to run, no legacy path
after  step 5:  LBA 0 (446 B) -> GPT walk -> ESP VBR (bs32) -> \EFILDR20
                -> DUET -> \EFI\BOOT\BOOTX64.EFI (the menu)
                -> \Sse42HvDxe.efi -> the loader you select -> its
                   ExitBootServices -> deferred VMLAUNCH
```

The installer's own safety rules are what make this safe to run on a disk that
already has an OS: it refuses anything it cannot prove (see section 7), it
writes **only** those ranges, and every write is read back and compared before
the screen says OK.  On a disk that is already installed it writes nothing at
all and reports `stage 1 unchanged, ESP boot sector unchanged, 0 written,
4 unchanged` - the same operation is the repair path (section 6).

---

## 2. The stick swap: what `R`/`Esc` really does

The menu is a **volume browser** with a rescan that now does two different
things, in this order:

1. **re-enumeration**: `ConnectAllDrivers()` calls
   `gBS->ConnectController(handle, NULL, NULL, TRUE)` on every handle - the
   same "connect all" pass BDS runs at boot.  This is the half that can bind a
   driver to a device the firmware had not enumerated yet.
2. **remount**: `RemountVolumes()` calls `DisconnectController()` and then
   `ConnectController()` on every `SimpleFileSystem` volume.  `Stop()` frees the
   `FAT_VOLUME` `EnhancedFatDxe` mounted - including the root directory it read
   at mount time - and `Start()` mounts the medium again.

`R` and `Esc` on the menu (`R` on the install screen) run both and then rebuild
the entry list.  On the menu, `Esc` does **not** exit; it is a rescan, because
there is nothing to exit to.  The pass is bounded (one pass per key, at most
512 handles, no loop) and every step is logged.

**What each half fixes - and what it does not.**  These are different questions
and the distinction matters:

* **same device, new contents** (the emulated experiment): the stick stays in
  the port and its contents change.  The **remount** fixes this.  Measured
  2026-12-08 with the harness's `usbswap` debugger command
  (`hw/bochs/README.md` section 3, patch 0007; `hw/bochs/probe_usbswap.py`):
  the menu was booted as an OHCI USB disk, its backing file was replaced while
  the guest was stopped, and `R` was pressed.  Forward (`SSE42HV`, no entry ->
  `INSTALL` with `\shellx64.efi`): the volume line becomes `INSTALL hd0p1`
  **and** entry 1 appears, the menu logs `rescan remount 0 label=INSTALL hd0p1
  disconnect=Success connect=Success` and `rescan done volumes=1 remounted=1
  refused=0 failed=0`, and `Enter` boots that entry through the volume the
  rescan just re-mounted.  Reverse (`INSTALL` -> `SSE42HV`): the
  `\shellx64.efi` entry **disappears** - the stale entry the old rescan kept is
  gone.  The probe's old `--expect label-only` now fails, which is the
  regression proof in the other direction.  Before the deep rescan the same
  arms measured the opposite: the label followed the new image, the entry list
  did not, and the reverse direction offered a file the new medium no longer
  contained.
* **a new device** (a stick plugged into a port that was empty at boot): this
  needs the firmware's USB stack to bind the port after the connect.  The
  re-enumeration asks every driver binding, so the menu is no longer the
  obstacle - but whether the board's firmware notices a freshly plugged port at
  all is **unmeasured on the board**, and no emulated arm can answer it
  (`usbswap` changes a backing file, not the USB topology).

This matters on the target board more than anywhere else.  `DuetPkg` patch 0003
(`hw/duet/README.md`) exists because the assumption was that the board's AMI
BIOS legacy-USB support owns the USB controller before DXE starts, so DUET's own
UHCI/EHCI stack never sees the stick and what the menu can see is the **BIOS
boot disk**, surfaced through a CSM `INT 13h` block-I/O driver.  `README.md` §8
records that attribution as **never proven** (the black screen after DUET's
console now has a better candidate, the PCI-VGA thunk fault fixed by patch
0007).  Which volumes the board's menu actually lists is therefore one of the
first things a board session has to write down - and it decides which of the two
media strategies below is available:

* **media visible at power-on**: what every measured arm does (the stick as the
  boot disk, a second disk or a USB disk with the payload).  This is the
  supported case;
* **second stick plugged in after the menu appears**: **unmeasured on the
  board**.  The menu now asks every driver binding to re-bind
  (`ConnectAllDrivers()`), so if the firmware's USB stack enumerates the new
  port the volume can appear; if it does not, no key press can invent it.
  Nothing in this project can answer that question without the board.

**Practical rule: attach both media at power-on** - the hypervisor stick and
the OS installer, on two ports or through a hub - then select the installer
from the menu.  The deep rescan makes "swap the stick's contents and press `R`"
work for the same device, but it does **not** make the product hot-plug capable:
a device the firmware never enumerated and mounted will still not appear because
a key was pressed, and the board's behaviour on a real disconnect/connect is
still an open question.

> A backing-file swap is not a **device** hot-plug.  The emulator command
> changes the file behind an already-enumerated device; it does not disconnect
> and reconnect a device.  The board-side enumeration question stays separate:
> the re-enumeration half (`ConnectAllDrivers()`) is what a new device would
> need, but whether the firmware's USB stack supports it is unmeasured.  The
> measured result is limited to same-device-new-contents (the remount).

Two more facts about the menu that decide what happens when you are not looking:

* the countdown is **10 s** by default and **configurable** (section 9): the
  settings file on the boot media can set it to any value from 0 to 3600
  seconds, and `0` means "wait for a key".  The timeout boots the **configured
  default entry** - entry 1 when no settings file says otherwise - which is a
  `\EFI\BOOT\BOOTX64.EFI` on one of the volumes, i.e. plausibly the OS
  installer's own boot file.  Any key resets the countdown, so to reach `A` or
  `C` on a machine with an installer attached, press a key promptly;
* the menu **will not auto-boot a bypassed chain**.  If the default entry is the
  disk whose `\EFI\BOOT\BOOTX64.EFI` was replaced, the menu says so
  (`HYPERVISOR BYPASSED`) and either boots the next entry that is not bypassed
  or, when every entry is, keeps the menu up and waits for `Enter` - an explicit
  choice by the user, never a silent one;
* if the entry list is empty the menu does not guess and does not lock up: it
  says `No bootable media - plug one in and press R to rescan` on the status
  line, keeps **every key working** (`R`/`Esc` rescan, `S`, `A`, `C`, `D`) and,
  when the 10 s countdown expires with nothing found, stays up and waits for a
  key instead of halting (v60, first real-hardware boot: the old code printed
  `Halted: no bootable EFI media` and stopped, which made "plug the stick in
  and rescan" impossible).  The sentence is specific when the enumeration can
  name the cause: `Only this menu's own loader is present`,
  `Bootable FAT32 volume found but unbound`, `Volumes found but none carries a
  bootable loader` or `No storage device enumerated by the firmware` - and `D`
  shows the numbers behind it (see below).

The **hypervisor** line is a diagnosis, not a verdict (v60): when it reads
`NOT ACTIVE` it names the cause (`MSR 0x3A=0x1 LOCKED off: enable VT-x in BIOS
setup`, `CPUID.1:ECX[5]=0`, or the driver's own refusal), the red band above
the table quotes the driver's refusal record (stage name + its verbatim
sentence), and `D` opens the read-only detail screen: the driver's reason
first, then the CPU brand, `CPUID.1:ECX/EDX`, `IA32_FEATURE_CONTROL` raw and
decoded, and page 2 with the `EFI_BLOCK_IO` versus `SimpleFileSystem` handle
counts and the FAT32 scan the fallback performed.  Nothing on that path writes:
`rdmsr` 0x3A, CPUID, protocol enumeration and block reads only.  If the
hypervisor is not active the countdown will not start a guest and `Enter`
refuses too: the only way past the gate is the deliberate `O` then `Y`
override, which says on screen and in the log that the guest boots natively,
without SSE4.2/POPCNT/XSAVE emulation, and the armed state is never persisted
and is cancelled by any other key.

The **install screen** has its own keys, and they are not the menu's:
`[Up/Down]` select a disk, `[V]` verify only, `[I]` install/repair, `[U]`
uninstall, `[R]` rescan the disk list, `[Esc]` back to the menu.  `[I]` and
`[U]` both land on a confirmation screen that proceeds only when the word
`INSTALL` (or `UNINSTALL`) is typed and `Enter` pressed - not a `y/n`.
`[C]` is the menu's settings screen (section 9); the install screen does not
take it.
The stick you booted from is listed too, with `MBR` in its `table` column and
`not installable` as its verdict (`MBR partition table, not a GPT: ...` in the
detail pane); the row you want is the **GPT** disk the installer created.

Finally, **where the four files come from**: the volume the boot manager was
loaded from (falling back to any other volume that carries `\EFILDR20` and
`\Sse42HvDxe.efi`).  That is why installing and repairing are done from the
**stick**: booted from the installed disk's own menu, the source and the
destination are the same ESP, so identical files are counted as unchanged and a
*missing* file cannot be repaired (the screen says `the running volume has no
<file> to install`).  **Repair therefore requires booting the stick**; from the
installed disk's own menu a missing file cannot be repaired.

`[V]` reads that same source volume to compare the three executable files by
size and digest, so it is an independent check when it runs from the stick.
Booted from the installed disk's own menu, the source is that same ESP and the
comparison is degenerate - the reason line says `the source volume is this same
ESP: file contents were not independently compared (boot the stick to check
them)`.  `[U]` does not need the source volume.

---

## 3. This is not Windows-specific

The installer never looks at what OS the ESP belongs to.  It looks for one thing:

> **the OS must have been installed in UEFI mode and created a FAT32 ESP.**

Anything that satisfies that works the same way: Windows 10/11, Linux
distributions whose installers create an ESP (`\EFI\ubuntu\shimx64.efi`,
`\EFI\fedora\shimx64.efi`, `\EFI\debian\grubx64.efi`, ...), the BSDs, or a
hand-made ESP - the menu knows the usual Linux/Windows loader paths and always
lists the generic `\EFI\BOOT\BOOTX64.EFI` as well; after step 5 that generic
path on the installed disk is **this project's menu**, and the other OS's own
loader is reached from it as an entry.

The requirement is a hard one, in both directions:

* **an OS installed in legacy/CSM mode onto an MBR disk is not supported by this
  flow, and on a legacy-only board it never will be.**  An MBR-installed OS has
  no ESP; its boot code is a legacy boot sector that starts the OS directly, and
  there is nothing for stage 1 to find or jump to.  The installer refuses such a
  disk with `MBR partition table, not a GPT: convert with Windows' MBR2GPT
  first (this feature never converts a disk)`;
* **the ESP must be FAT32.**  A FAT16 ESP is refused by name
  (`the ESP is FAT16 (FATSz16=...): this release installs to FAT32 ESPs only -
  ...`), because DUET's FAT16 boot sector loads `EFILDR16`, which this project
  does not build or ship.  Windows creates FAT32 ESPs, so the Windows story is
  unaffected; a distro or tool that formats the ESP FAT16 will hit this refusal,
  and the only remedy is a FAT32 ESP, which this feature will not create or
  convert.

Two smaller prerequisites come from the boot sector's own limits and are worth
knowing before a failure surprises you:

* the four entries `EFILDR20`, `EFIVAR.BIN`, `Sse42HvDxe.efi` and
  `EFI/BOOT/BOOTX64.EFI` must be visible in the **first cluster of the ESP's
  root directory**, because `bs32` reads exactly one cluster and scans it.  The
  screen reports the window as `root window <used>/<slots> entries`; a crowded
  ESP root is refused rather than half-written;
* the ESP needs at least **4 MiB free** for the files plus the backup.

---

## 4. Windows 11: TPM 2.0, Secure Boot, and the CPU check

Windows 11 Setup checks three things this machine cannot satisfy: **TPM 2.0**,
**Secure Boot**, and a **supported-CPU list**.  DUET - the UEFI environment this
project's chain runs on a legacy BIOS - provides the first two not at all, and
no firmware can change the third.

**Why the project does not implement a virtual TPM or a virtual Secure Boot.**
Emulating those two would be a large, security-sensitive surface built for one
purpose - getting past a check - and it would still not let Setup proceed.  The
CPU check is the disqualifier: Setup reads the processor's family/model and
brand string and compares them against its supported list, and the driver does
not change either.  `Cpuid.c` patches the **feature bits** (SSE4.1, SSE4.2,
POPCNT, XSAVE, and clears VT-x/AVX/...) and passes the extended leaves
`0x80000000..0x80000004` - the brand string - through unchanged; the
family/model the host reports is the real one.  A Core 2 therefore fails the CPU
check no matter what a TPM or a Secure Boot variable store would answer, so
emulating them would buy nothing but a bigger attack surface.  That is a
decision, not an omission.

It is worth separating two different things that both look like "the CPU":

* the **instruction-level** requirements - Windows 11 24H2+ needs POPCNT/SSE4.2,
  and its loader needs XSAVE/OSXSAVE.  Those are the hypervisor's job, they are
  emulated, and that is why Windows can run under this driver at all on a part
  that has none of them;
* the **policy** check above, which is what refuses a Core 2.  No instruction
  emulation changes it.

**What to do: use an installer that is prepared to skip those checks.**  The
recommended route is the Rufus *"Extended Windows 11 Installation"* image option
(the parenthetical in its label names TPM, Secure Boot and RAM; the wording
differs between Rufus versions), which prepares the media so Setup does not run
those checks.  Whether a given Rufus build also skips the CPU check depends on
its version, so verify at the installer's first compatibility screen: if it
still refuses, the media was not prepared the way you expected, and the registry
step below is the fallback.

On a stock ISO the same bypass can be done by hand while Setup is running:

1. at the first Setup screen press **`Shift+F10`** to open a command prompt;
2. run `regedit`;
3. create the key `HKLM\SYSTEM\Setup\LabConfig`;
4. under it create the DWORD values `BypassTPMCheck`, `BypassSecureBootCheck`,
   `BypassCPUCheck` and `BypassRAMCheck`, each `1`
   (`BypassStorageCheck` = 1 is also read by some builds);
5. close the prompt and retry the check ("back"/re-run Setup without leaving
   WinPE, so the registry survives).

**This is your informed choice, and the project does not make it for you.**
Neither the driver nor the installer touches the compatibility checks: Setup is
Microsoft's, the bypass is a documented registry switch that turns those checks
off, and what you get is an **unsupported configuration**.  It may break on
future feature updates (a later update may re-run the checks, refuse to service
the machine, or the OS may start using an instruction the emulator does not
provide), Microsoft does not support it, and nothing in this repository has
verified a full Windows 11 installation on this hardware - the furthest verified
point is the 25H2 WinPE console on the OVMF rig (`README.md` §8).

---

## 5. Verifying after install

Boot the **stick**, press `A`, select the disk, press `V`.  `V` re-scans and
writes nothing.  The disk table is one row per whole-disk block device:

```
  #  disk                    table   ESP    stage1   files  verdict
> 0  112 GiB rw              GPT     yes    present  match  healthy
```

and the detail block under it is the part to read (the values below describe a
typical installed Windows disk; yours are read from the disk):

```
  Selected : 112 GiB rw
  Path     : PciRoot(0x0)/Pci(0x1F,0x2)/Ata(0x0)/HD(...)
  Table    : GPT, 4 partitions, ESP is partition 1 at LBA 2048..206847
  ESP      : FAT32, 1024 B/cluster, 60123 KiB free, root window 6/32 entries
  State    : stage1 ok, files match (loader ok, NV ok, driver ok, menu ok)
  UEFI     : yes (ESP loader present)
  Verdict  : healthy
```

What to look for, field by field:

* **`Verdict: healthy`** - stage 1 is present **byte-for-byte**, the four ESP
  files exist, and the three executable ones are **this build's**: their size
  and digest match the volume the menu booted from (the stick), and
  `\EFIVAR.BIN` is exactly 16 KiB.  A file that is present but different is
  **not** healthy - it is `HYPERVISOR BYPASSED` when the replaced file is the
  loader (section 5's table) or `ESP files differ` for the other executable
  files;
* **`State: files match`** - the four per-file terms are `loader ok`, `NV ok`,
  `driver ok` and `menu ok`.  `files DIFFER` names the file(s) that are not this
  build's (`menu diff` with the verdict `HYPERVISOR BYPASSED` is the Windows
  feature-update case); `stage1 ok` is the 446 bytes in `LBA 0`, the same row
  shows `other` if another boot manager's code is there instead;
* **`UEFI: yes (ESP loader present)`** - an **independent** field: a UEFI
  machine never executes `LBA 0`; it reads the GPT and loads
  `\EFI\BOOT\BOOTX64.EFI`, so this is the field that decides whether the disk
  boots on a UEFI machine.  `no (no \EFI\BOOT\BOOTX64.EFI)` means the generic
  loader path is gone; `no (no ESP)` means there is no ESP at all.  It is
  independent of the legacy verdict: a disk can be legacy-bootable and not
  UEFI-bootable, or the reverse.  After a Windows update replaces the loader
  with `bootmgfw.efi` this field stays `yes` while the verdict becomes
  `HYPERVISOR BYPASSED`;
* **`loader ok` / `NV ok` / `driver ok` / `menu ok`** - the four files, in the
  order `\EFILDR20`, `\EFIVAR.BIN`, `\Sse42HvDxe.efi`, `\EFI\BOOT\BOOTX64.EFI`.
  The three executable files are compared by **size and digest**; `\EFIVAR.BIN`
  by **size only** (16 KiB), because it is DUET's live variable store and its
  contents change on every boot where DUET writes variables.  A missing file is
  named in the verdict's reason line;
* **`ESP`** - `FAT32`, its cluster size and free space, and the `root window
  <used>/<slots>` that `bs32` will scan;
* **`Table`** - `GPT` and the ESP's partition number and LBA range.

The verdicts and what they mean:

| verdict | meaning | what to do |
|---|---|---|
| `healthy` | stage 1 present, all four ESP files present, and the three executable files are byte-for-byte this build's (size + digest against the running stick); `\EFIVAR.BIN` is 16 KiB | nothing.  If the reason line adds `installed, but the backup ... is incomplete: run repair` or `... the ESP boot sector is not this build's: run repair`, press `I` - a healthy disk can still carry that warning |
| `HYPERVISOR BYPASSED` | stage 1 present and all four files present, but `\EFI\BOOT\BOOTX64.EFI` is **not this build's** (size/digest mismatch) while `\EFILDR20`, `\EFIVAR.BIN` and `\Sse42HvDxe.efi` are.  This is the Windows-feature-update/`bcdboot` case: the disk still boots, but it boots **that** file, so the hypervisor never runs.  The detail pane spells it out: `HYPERVISOR BYPASSED: \EFI\BOOT\BOOTX64.EFI was replaced (size/digest mismatch) - this disk will boot without the hypervisor; [I] repairs it`, in white-on-red, and the menu itself shows the same warning when the disk is attached | `I` from the **stick** compares size+digest, rewrites the loader and re-verifies.  The menu never auto-boots this entry: it shows the banner and, if every entry is bypassed, waits for `Enter` |
| `ESP files differ` | stage 1 present and all four files present, but `\Sse42HvDxe.efi` or `\EFILDR20` fails the size/digest comparison, or `\EFIVAR.BIN` is not 16 KiB (the reason names the file).  The disk would otherwise reach the menu but load a foreign hypervisor/loader | `I` from the **stick** rewrites the differing executable file(s) and re-verifies.  A wrong-size `\EFIVAR.BIN` is refused: the installer never rewrites the live NV store |
| `stage 1 missing` | the ESP is ready but `LBA 0` bytes 0..445 do not hold stage 1 - zeroes after an OS install, or another boot manager's code (the reason line says which) | `I` installs stage 1 (this is the state right after an OS install, i.e. step 4); if the code area holds another boot manager, `I` refuses |
| `ESP files missing` | stage 1 present, but one or more of the four files is absent (the reason names which) | `I` from the **stick** (see section 6) |
| `both missing` | neither: a fresh ESP from this feature's point of view | `I` |
| `not installable` | refused, with the reason that caused it | see section 7; the write path is not reachable for this disk |

`[V]` compares the three executable ESP files by **size and digest** against the
volume the menu booted from - the running stick is the source, exactly as it is
for `[I]` - and `\EFIVAR.BIN` by size (16 KiB).  A replaced boot loader is
therefore a verdict with its own name, `HYPERVISOR BYPASSED`, not a blind spot.
The comparison is read-only and streams about 1.2 MiB (483 KiB `\EFILDR20` +
592 KiB `\Sse42HvDxe.efi` + ~124 KiB menu); measured in the Bochs rig at 200 MIPS
it was **about 26.1 M TSC ticks = 130 ms** for a 1,216,768-byte stream, i.e. the
same read cost as the install's own digest pass.  Booted from the installed
disk's own menu the source is that same ESP, so the comparison is degenerate and
the reason line says so; boot the stick for an independent check.

### The menu's own `HYPERVISOR BYPASSED` check

`[V]` is not the only place the verdict appears.  Every time the menu starts (and
after `R`/`Esc`), it compares the `\EFI\BOOT\BOOTX64.EFI` of each volume it
enumerated against the file the running menu was loaded from, using the same
size+digest comparison.  If that volume also carries `\EFILDR20`, `\EFIVAR.BIN`
and `\Sse42HvDxe.efi` but the loader does not match, the menu paints a red
white-text banner - `HYPERVISOR BYPASSED: \EFI\BOOT\BOOTX64.EFI was replaced
(size/digest mismatch)` / `this disk will boot without the hypervisor - [A] then
[I] repairs it` - marks that entry's row `!` in warning red in the table (and
`BYPASSED` in the install screen's table), and **does not auto-boot it**.  The
80x25 fallback puts the two lines on rows 2 and 6 in white-on-red and marks the
entry row light red; the graphics page draws the same two lines on a red band
above the keys line.  This is what keeps the boot menu itself from silently
continuing as if the disk were fine.

---

## 6. Recovery

The chain survives most things, but four things can break it: a Windows feature
update or `bcdboot` rewriting `\EFI\BOOT\BOOTX64.EFI`, a tool replacing
`\Sse42HvDxe.efi` or `\EFILDR20`, a disk tool rewriting the boot sector or the
MBR code area, and partitioning tools moving or reformatting the ESP.

**Repair requires booting the stick.**  Install/repair takes its source from the
volume the menu booted from; from the installed disk's own menu that source is
the disk itself, so a missing file cannot be repaired there (`the running volume
has no <file> to install`) and a replaced file would only be compared with
itself.  The recovery procedure is always the same:

1. boot the **stick** (the disk will not boot if the chain is broken);
2. `A` -> select the disk -> **`V`**: the verdict names what is missing **or
   what differs**;
3. **`I`** to repair - the same write path as the install, writing only what
   differs, reading everything back and requiring the `healthy` verdict again;
4. **`U`** to uninstall, if you want the disk back the way it was.

What each breakage looks like and what the code does about it:

| symptom | `V` says | what happens |
|---|---|---|
| `\EFI\BOOT\BOOTX64.EFI` replaced by a Windows loader (bcdboot/feature update) | **`HYPERVISOR BYPASSED`**, the white-on-red detail pane spelling out `\EFI\BOOT\BOOTX64.EFI was replaced (size/digest mismatch) - this disk will boot without the hypervisor; [I] repairs it`, and `UEFI: yes (ESP loader present)` | the disk still boots - but `bootmgfw`, **without the hypervisor**, so Windows starts on a bare Core 2.  The menu shows the same warning and will not auto-boot the entry.  `I` from the stick compares size+digest, rewrites the file and restores the menu.  This is the break that used to report `healthy` |
| `\Sse42HvDxe.efi` or `\EFILDR20` replaced (same size or not) | **`ESP files differ`**, the reason naming the file | `I` from the stick rewrites the differing file(s); the disk would otherwise reach the menu but load a foreign hypervisor/loader |
| `\EFIVAR.BIN` is not 16 KiB | **`ESP files differ`** with `\EFIVAR.BIN is <n> bytes, expected 16384` | `I` **refuses**: the live NV store is never rewritten.  Restore a 16 KiB store by hand, or let a fresh ESP install create one |
| the ESP boot sector rewritten (partition tool) | `healthy` with `... the ESP boot sector is not this build's: run repair` | `I` rewrites the boot sector and reads it back |
| the MBR code area rewritten by another boot manager (a BIOS-mode `grub-install`, a `bootrec /fixmbr`, some imaging tools) | `stage 1 missing` with `(it holds another boot manager)` | `I` **refuses** (`the MBR code area holds another boot manager`): the feature never overwrites a third-party MBR.  Decide which boot manager you want; `U` would restore the pre-install bytes from its backup |
| a boot file deleted (ESP repaired/cleaned) | `ESP files missing`, the reason naming the file | `I` from the stick copies it back |
| ESP reformatted or the disk re-partitioned | `not installable` with the reason (no ESP, not FAT32, too little free, root window too small) | re-create the ESP with the OS's own tooling, then `I` |

The UEFI field is independent of the legacy verdict in the table: after a
feature update replaces the loader, `UEFI: yes` means the machine still boots
the disk, and `HYPERVISOR BYPASSED` means it boots **something else** - which is
exactly the failure the user needs to see named, not a generic "missing".

`U` (uninstall) restores, in this order: the **code bytes 0..445** of `LBA 0`
from `\SSE42HV\backup\sector0-33.bin`, the ESP's **original boot sector** (only
while the current one is this build's), and the files it replaced from
`\SSE42HV\backup\files`.  It does **not** restore the partition table, by
design - the table may have changed legitimately since the backup, and restoring
it is the one way this feature could destroy a partition table.  It refuses when
there is no backup.

### The NV-store caveat on a shared ESP

`\EFIVAR.BIN` is DUET's 16 KiB variable store, and the driver's runtime flush
walks its cluster chain into a fixed 8-entry array.  On the **stick** the store
is preallocated as four contiguous 4 KiB clusters, so that walk always fits.  On
a **shared ESP** - a real Windows ESP uses 1 KiB clusters, so 16 KiB is 16
clusters - the contiguous-chain check refuses **before any write**:

> the runtime flush **safely disables**; this is **degraded persistence, not
> corruption**.  Variables the OS writes after `ExitBootServices` stay in RAM
> and are lost at reset, and `\EFIVAR.BIN` keeps whatever was flushed through the
> FAT driver during boot services.  The boot chain itself reads the store
> through the FAT driver and is unaffected; nothing else changes.

The installer also creates `\EFIVAR.BIN` only when it is absent and never
rewrites it (its cluster chain is what the flush walks), and refuses to replace
one whose size is not 16 KiB.

---

## 7. What is not available: installing to a blank disk

**Blank-disk partitioning is deliberately not implemented.**  A disk with no
partitions comes back from the scan as `not installable`, with the reason that
caused it (`no EFI System Partition (type C12A7328-F81F-11D2-BA4B-00A0C93EC93B)`).
Nothing on the `A` screen writes a partition table, a protective MBR or a file
system; the confirmation screen says so explicitly:

```
  NOT written: bytes 446..509 (partition table), 510..511 (0x55AA), any
  partition's size, type or contents, and any file system structure.
```

The reason is risk, not effort.  Creating a partition table for a BIOS that has
never seen the disk, formatting a FAT32 ESP (which means writing a whole file
system) and deciding what to do with the rest of the disk are all writes whose
worst failure is data loss on a disk that had data.  That work needs its own
safety review before it exists; `hw/install/README.md` ("Phase 2 is not
implemented") records the design it would have to satisfy.

**How to get the same outcome today: let the OS installer create the
partitions** - that is step 3 of the flow.  The installer's own partitioning is
the supported partitioner; this feature's job starts when the ESP exists.  For
an existing **MBR Windows** disk the supported conversion is Microsoft's
`MBR2GPT /convert /allowFullOS` (it is destructive and it needs free space for
the ESP - read Microsoft's documentation first); after it, `I` has an ESP to
install to and stage 1 makes the disk legacy-bootable.

The scan's other refusals, so a "not installable" line is never a mystery - each
one names the value that caused it:

| refused because | note |
|---|---|
| legacy MBR partition table | "convert with Windows' MBR2GPT first"; the feature never converts a disk |
| hybrid MBR (`0xEE` plus real entries), dynamic disk (LDM) | ambiguous layout; refused |
| no ESP, more than one ESP | this feature needs exactly one ESP |
| the ESP is not FAT32, its root window is too small, it has less than 4 MiB free | see section 3 |
| the ESP is not mounted by the firmware (no `EFI_SIMPLE_FILE_SYSTEM_PROTOCOL`) | the firmware cannot read it |
| the MBR code area holds another boot manager | refused rather than overwritten |
| BitLocker (`-FVE-FS-` on a data partition) | refused |
| read-only device, block size not 512 (4Kn), disk smaller than 64 MiB | refused |

---

## 8. What is unproven, and what a first board attempt should watch

**Measured** (Bochs 3.1 + SeaBIOS, `core2_penryn_t9600`, the target board's
PCI-VGA topology, the evidence in `hw/install/README.md` and `docs/CI.md`):

* a GPT disk with a FAT32 ESP boots the chain with no stick, as an ATA disk and
  as an OHCI USB disk;
* the install writes the committed stage-1 bytes and the ESP boot sector, reads
  them back byte-identical, and a structural verifier re-parses the disk and
  confirms them; repairing an installed disk is a no-op; uninstall restores the
  code area; a FAT16 ESP is refused;
* the installed disk boots the chain on its own.

**Not measured, and named as such:**

* **anything on the target board.**  No board has run this feature.
* **a real ESP created by Windows Setup or `MBR2GPT`.**  The rig's ESP is built
  by `mkgptdisk.py` from the same layout rules, not by Windows.
* **the flow as a whole**: no OS installer has ever run under this chain on real
  hardware, so steps 2-4 - Setup partitioning the disk, Setup's second phase
  booting from the chain - are unproven end to end.  The furthest Windows result
  is WinPE under the driver on the OVMF rig (`README.md` §8), not an
  installation.
* **hot-plugging a medium after the menu appears** (section 2).
* **the native UEFI boot of an installed ESP.**  The same ESP should boot on a
  UEFI machine as `firmware -> \EFI\BOOT\BOOTX64.EFI -> menu`; that is a design
  consequence of the files the installer writes, not a measured arm.
* **S3 after an install**, and a 4K-native disk (refused), a BitLocker layout
  other than a marker at the start of a basic-data partition, and the NV-flush
  refusal on a real shared ESP (it is a refusal in code, not a board result).

For the first board session, in the order the flow reaches them:

1. **does the stick reach the menu at all?**  The board previously stopped after
   DUET's `WELCOME TO EFI WORLD!`; the current candidate for that black screen
   is the PCI-VGA thunk fault fixed by DUET patch 0007, and the `slot1=pcivga`
   rig now reaches the menu.  If the screen is black again, note whether the
   POST screen reappears (a reset loop - thunk) or the banner stays and nothing
   happens (frozen - USB path).  The board has **no serial port**, so the screen
   is the evidence: photograph the menu, the install screen and the result
   screen.  **v60**: the first board run *did* reach the menu and showed
   `hypervisor: NOT ACTIVE` with an empty list.  Both are now diagnoses instead
   of dead ends: the red band quotes the driver's own refusal record (stage
   name + verbatim sentence) and `D` page 1 has the CPUID/MSR facts, so one
   photograph of that band pins the cause.  `D` page 2 answers "why is the list
   empty?" with `EFI_BLOCK_IO` versus `SimpleFileSystem` handle counts, each
   block device's table/partition/FAT status, and whether a FAT32 volume was
   found that carries `\EFI\BOOT\BOOTX64.EFI` but no file system binding.  Take
   that photograph **before** touching anything else; and note that an empty
   list is now a state, not a halt - plugging the medium in and pressing `R`
   is the intended action;
2. **which volumes does the menu list?**  One stick, the stick twice (the CSM
   block driver can expose the same disk twice), an internal ATA disk, or
   nothing but the boot volume.  This single observation decides whether the
   installer can come from a second stick, from the ESP of the hypervisor stick
   itself, or from an internal disk;
3. **does `A` list the disk Setup created?**  The install screen scans the block
   devices **the firmware** publishes; if the SATA disk is not there, the
   firmware's storage stack does not see it (controller mode, driver), and no
   install to it is possible until it does.  The rig's target is an emulated ATA
   disk;
4. **after `I`, does the disk boot without the stick?**  If the BIOS does not
   offer the disk as a boot device at all, that is a boot-order/BIOS
   observation, not a stage-1 defect - stage 1 never reads the partition table
   and does not care about the active flag (`hw/install/README.md`, "The
   active-partition convention belongs to MBR programs, not firmware");
5. if stage 1 runs and fails, the **`S1:` code** on VGA text row 1 names the
   step (`NO EDD`, `BAD GPT`, `NO ESP!`, `BAD VBR`);
6. **Windows Setup under the hypervisor** is the least-proven part: it runs as a
   UEFI application on DUET and crosses the deferred VMLAUNCH at its own
   `ExitBootServices`, and its compatibility screens and disk driver behaviour on
   this chain have never been observed on silicon.

Where the truth lives: [`README.md` §8](../README.md#8-project-status)
(verified / not verified), [`hw/install/README.md`](../hw/install/README.md)
(the design record and the per-arm evidence), [`CI.md`](CI.md) (what a green
check does and does not prove).

---

## 9. Persistent settings: `\SSE42HV\BOOTMENU.CFG`

The menu's two user-visible parameters - how long the countdown waits, and which
entry it boots - are stored in a **plain-text file on the boot medium**, not in
UEFI variables.  `C` on the menu opens the settings screen; the file is written
when the screen is left with `Enter` or `Esc`.

### Where it lives, and why there

```
\SSE42HV\BOOTMENU.CFG      on the volume the boot manager was loaded from
```

That is **the medium that was booted**, not the target OS volume: boot the stick
and you edit the stick's settings; boot the installed disk's own menu and you
edit that ESP's.  A stick and an installed disk therefore each have their own
file, and neither can change the other's.  The path is derived the same way the
install feature derives its source volume (`InstallSetSelfVolume()` /
`FindSourceVolume()`), so the file always sits on the medium whose files the
menu would install from.

The NVRAM store (`\EFIVAR.BIN`) is deliberately **not** used: on a shared ESP
its contiguous-chain check disables the runtime flush (section 6), so a setting
kept there could silently stop persisting.  A file has no such dependency.

### Format

Key/value lines, `#` comments, CRLF or LF both accepted, a UTF-8 BOM tolerated.
The file the menu writes looks like this:

```
# Sse42Hv boot manager settings - stored on this boot medium.
# Written by the boot manager (C on the menu); safe to edit by hand.
# Timeout: seconds before the default entry boots; 0 = wait for a key.
# DefaultEntry: 1-based menu entry, a volume label, or a boot target path.
Timeout=10
DefaultEntry=1
```

| key | value | default | notes |
|---|---|---|---|
| `Timeout` | seconds, `0`..`3600`; `0` = wait for a key | `10` | an invalid value is logged and the default is used |
| `DefaultEntry` | a 1-based menu index (`2`), a volume label (`PAYLOAD hd2p1`) or a boot target path (`\EFI\ubuntu\grubx64.efi`) | `1` | an index outside the current list, or a label/path that matches nothing, is logged and entry 1 is used |

Unknown keys are **ignored** (and logged once each).  A value that cannot be
used **falls back to its default and is logged** - nothing in this file can
refuse a boot, stop the menu, or change any other setting.  A file that cannot
be read at all is the same as no file: the defaults are used and the log says
so.  The parser is bounded (16 KiB, 64-character values, no fixed offsets), so a
truncated or padded file cannot overrun anything.

### Write strategy: two generations, verified before and after

FAT has no atomic replace, so a save is:

1. create `\SSE42HV` if absent;
2. write the new text to `\SSE42HV\BOOTMENU.TMP`, flush it, read it back and
   compare it byte for byte;
3. move the current `\SSE42HV\BOOTMENU.CFG` to `\SSE42HV\BOOTMENU.OLD` (the
   previous generation);
4. move `BOOTMENU.TMP` to `BOOTMENU.CFG`;
5. read `BOOTMENU.CFG` back and compare it with what was meant to be written;
6. delete `BOOTMENU.OLD`.

At every instant at least one **complete** generation exists under one of the
two names, and the reader tries `BOOTMENU.CFG`, then `BOOTMENU.OLD`, then the
defaults - so a power cut can lose the newest change but cannot leave the menu
without a usable configuration.  Every rename is a directory-entry update; if a
firmware cannot rename, the code falls back to writing the final name directly
after the verified temp write, and the same read-back still proves the bytes.
The step-5 read-back is what makes "saved" mean "the medium holds these bytes".

Both renames and the final read-back were measured on the DUET firmware the
release image ships (`EnhancedFatDxe`, edk2-stable201808): the
`BOOTMENU.CFG` entry carries the data cluster and the full 308-byte size, and a
second boot reads back `timeout=4 default=2` - see `docs/CI.md`, the
configuration round-trip arm.

### Read-only media

If the write fails (a write-protected stick, a CD, a locked adapter), the menu
keeps the new values **in memory for this session** and says so on the screen:

```
COULD NOT SAVE (Device Error) - read-only medium? These values apply to this session only
```

It never fails the boot, never reports "saved", and the log records the status.

### The settings screen (`C`)

![The settings screen in the 80x25 build: Timeout 10 before the default entry boots, Default entry (1) 1, status line and keys](screenshots/settings-80x25.png)

*The `[C]` page, captured at `23318bd` from a test-only proof build that paints
it without a keyboard (`-DSSE42HV_BOOTMENU_SETTINGS_PROOF=1`); the screen,
strings and save path are the shipped code.  The values shown are the defaults
(10 s / entry 1).  The full row model and what survives what are below.*

```
Sse42Hv SETTINGS - stored on the boot medium, not in NVRAM
  File: \SSE42HV\BOOTMENU.CFG on volume SSE42HV hd0p1
  #  setting                 value
  >  Timeout (seconds)       10   before the default entry boots
     Default entry (1)       1    entry 1: SSE42HV hd0p1
  ...
  [Up/Down/Tab] setting  [+/-] change  [0-9] type  [Enter]/[Esc] save and return
```

`Enter` and `Esc` both save and return; a successful save shows
`SAVED to \SSE42HV\BOOTMENU.CFG - it survives a reboot` in the key colour, a
failed one the read-only line above in the alert colour.  The values take effect
immediately on return: the countdown restarts with the new timeout and the new
default entry is selected.  The menu's own keys (`Up/Down`, `Enter`, `S`, `A`,
`C`, `R`/`Esc`) are unchanged, and the install screen's keys (`V`, `I`, `U`,
`R`, `Esc`) do not collide with this page).

### What survives what

* **reboots** - yes: the file is on the medium, so the next boot reads it;
* **moving the stick to another machine** - yes: the settings travel with the
  stick;
* **the same stick written again with the release image** - no: a raw image
  write replaces the filesystem, so the settings file is gone with it.  This is
  the same behaviour as any other file on the medium;
* **installing an OS** - the installed ESP can have its own file; the install
  feature never writes `\SSE42HV\BOOTMENU.CFG` (it creates `\SSE42HV` for its
  backups, and a settings file that is already there is left untouched).

### Tested

Two Bochs runs on the same image, driven by a test-only build that calls the
same save/load code with no keyboard: run 1 plants a broken file, requires the
logged fallbacks and the defaults, then writes `Timeout=4` / `DefaultEntry=2`
and reads it back; run 2 (a power cycle of the emulator, same image) logs
`config: loaded timeout=4 default=2 from \SSE42HV\BOOTMENU.CFG` and
`DefaultEntry=2 -> entry 2`.  The text fallback's white-on-red banner rows and
the warning-red entry row were captured from the 80x25 screen in the same rig;
the settings screen itself is documented by its row model, which the
`[SSE42HV_BOOTMENU_SETTINGS_PROOF]` test build paints (the DUET firmware in the
rig does not accept the emulator's injected PS/2 scancodes after it switches the
controller to scan-code set 2, so the interactive key loop is not driven
headlessly; the state machine is the shipped code and the save/load paths are
exercised).

## 10. NVMe disks: the firmware cannot start them, and the two-stage arrangement

A disk can hold every byte of this boot chain and still never run it.  This
section is the rule, the advisory the installer shows, and the supported
arrangement that makes an NVMe disk useful anyway.

### The firmware limitation, not ours

The install writes stage 1 into bytes 0..445 of the disk's **LBA 0**, and the
machine's BIOS is what executes that sector - through `INT 19h` -> `INT 13h`.
On the board this project targets (a 2008-era Wolfdale machine) the BIOS has
**no NVMe driver and no option ROM for one**: it never enumerates an NVMe disk,
so an MBR written there is dead code that will never run.  The install would
report success and produce a machine that cannot start.

That is a **firmware limitation**, not a defect of this project.  NVMe remains
usable, and is the fastest place to keep the operating system: by the time the
boot menu runs, *our* UEFI world provides the driver, so the system is
reachable.  What must not happen is a **silent** install of the boot loader
there.

### The discriminator: the device path, not a vendor list

`InstallBootClassifyDevicePath()` (`hw/install/Sse42HvInstall.c`) answers one
question per disk - can the firmware start a loader from it? - from the two
facts the firmware exposes:

| device path evidence | class | screen / log | meaning |
|---|---|---|---|
| a Messaging **NVMe namespace** node (`0x03/0x17`) | `cannot` | `NO` | an NVMe driver produced this block device; the firmware has none, so LBA 0 here never executes |
| the **Int13BlockIoDxe** vendor node (the GUID patch 0008 publishes, carrying the BIOS drive number) | `boot` | `boot` | this device object *is* the firmware's own INT 13h view - bootable by construction |
| a Messaging **ATA/AHCI** node (`0x01`/`0x12`) | `boot` | `boot` | the firmware owns the controller in this machine class |
| anything else (native USB mass storage, a virtual or unknown producer) | `unknown` | `?` | **not guaranteed**; the screen says so instead of guessing "bootable" |

The producing driver is also named, best effort, from the driver binding
handle recorded on the `BlockIo` opening (component name), and logged.  It is
evidence for a person; the *class* comes from the device path, so a native USB
stack cannot be reported as firmware-bootable on the strength of a name.

The check runs in the installer's read-only scan, before any byte is written,
and the classification of every disk is logged
(`SSE42HV-INSTALL: scan disk N: ... fw=boot|NO|? (driver, evidence) ...`).

### The advisory, at the moment of install

Selecting an NVMe disk and pressing `I` opens an advisory screen **before** the
confirmation.  It is information, never a block: `Enter` continues to the
ordinary typed confirmation, `Esc` cancels with nothing written.  The text is
one paragraph, shown verbatim:

```
This disk is an NVMe drive. This machine's firmware cannot start from NVMe:
it has no driver for it, so a boot loader written here would never run. You
can still use this disk for the system itself. Recommended: install the boot
loader on a disk the firmware can start (marked below), and this menu will
then start your system from the NVMe.
```

The screen also lists the disks this firmware **can** start a loader from
(`boot` in the install table; `?` is not offered), and says the limitation is
the firmware's, not this project's.  The table marks every disk with its
`fw` class, and the selected disk's detail row says
`Firmware : CANNOT start this disk (NVMe): LBA 0 here would never run`.

The confirmation screen then repeats `NVme: this firmware cannot start this
disk.  Continuing anyway is a choice.` and its prompt is
`Type INSTALL and press Enter to continue anyway.`  The typed word is the
record of the decision; on success the installer writes
`\SSE42HV\NONBOOTABLE.TXT` on the target ESP with the advisory, the evidence,
the producing driver and the consequence, and the result screen says
`NVMe: this firmware will never run the stage 1 just written here.`  The
install itself is complete and verified: on a later boot the menu can start
the system from that disk.

**Default behaviour for a BIOS-bootable disk is unchanged**: no advisory
screen, no extra key, the same one-word confirmation as before.

### Two-stage: stage 1 where the firmware can start it, the system on NVMe

1. Install stage 1 (`A`, then `I`) on an **IDE/SATA/USB** disk marked `boot`.
2. Install the OS on the NVMe disk as usual (its own UEFI ESP and loader).
3. Boot the machine from the stage-1 disk.  The menu enumerates the NVMe
   volume too, marks its entries `[NVMe]` (a *payload*, not a firmware boot
   candidate), and `C` -> `Default entry` can point at it.  The countdown then
   starts the system on the NVMe.

**The store is `\SSE42HV\BOOTMENU.CFG` on the stage-1 medium**, not the DUET
NV variable store.  That is deliberate: `\EFIVAR.BIN`'s runtime flush only
matches IDE channels (`NvRawWriteStore` compares the store's first sector with
each of the four legacy-IDE channels), so a variable written after
`ExitBootServices` on an NVMe-only machine would not persist; a file on the
stage-1 ESP does not have that dependency.  The value written for an NVMe
payload is `<volume label>@nvme` (for example `SYSTEM@nvme`), not a bare index
and not a bare label:

* an **index** moves when a USB stick appears or disappears;
* a bare **label** can match the stage-1 ESP first when both ESPs are called
  `SYSTEM`; the `@nvme` suffix restricts resolution to an entry on a disk the
  firmware cannot start, which is exactly the payload.

Limits, said plainly: the file lives on the medium that boots stage 1, so a
different stage-1 copy has its own settings; the NVMe volume must be visible to
the menu (a driver must publish it - the block-driver/`NvmExpressDxe` work);
and if the payload disk is absent at boot, `DefaultEntry` matches no entry and
the menu falls back to entry 1, logging it rather than refusing to boot.

### What Bochs proves, and what a board must confirm

`hw/install/probe_gptboot.py` arm 15 (`rig.yml`, job `bootmenu-gpt`) boots a
test-only mode-5 build (`-DSSE42HV_BOOTMENU_INSTALL_AUTOTEST=5`).  Bochs 3.1
has **no NVMe controller model**, so the arm publishes the already-booted GPT
disk a second time under an NVMe-namespace device path, forwarding every
read/write to the real ATA block device; PartitionDxe, EnhancedFatDxe and the
installer run their normal code, only the transport label is synthetic.  The
run requires, and the committed excerpt in
`hw/docs/out/Sse42Hv_INSTALL_NVME_ADVISORY.md` records:

* `autotest bootable disk=0 fw=boot advisory=0` - the firmware-bootable disk
  gets **no** advisory;
* `autotest nvme disk=1 fw=NO advisory=1` and the rendered advisory rows - the
  NVMe-class disk does;
* `nonboot-ack=1` - the install still ran and `\SSE42HV\NONBOOTABLE.TXT` was
  written (inform, never forbid);
* `two-stage token=NVME@nvme`, `two-stage save saved=1`,
  `two-stage reload token=NVME@nvme resolved=1 fw=NO` - the choice persists in
  `\SSE42HV\BOOTMENU.CFG` and resolves back to the NVMe-class entry.

What the emulator cannot measure: a real NVMe controller, a real
`NvmExpressDxe` device-path node (the UEFI value is fixed at `0x03/0x17`, and
the synthetic node uses it), NVMe write timing, and whether the board's BIOS
would find an NVMe option ROM (on this machine class it has none).  A first
board attempt should watch: the install screen's `fw` column on the real
disks, the advisory screen on the NVMe disk, `\SSE42HV\NONBOOTABLE.TXT` on the
target, and `entry ... fw=?` in the menu log for the NVMe volume.
