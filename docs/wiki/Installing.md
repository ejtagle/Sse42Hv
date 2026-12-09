# Installing

This page is a summary.  The **authoritative procedure** - what each step looks
like on screen, every refusal and its reason, the verdict matrix and the
recovery table - is
[`docs/INSTALL_FLOW.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/INSTALL_FLOW.md);
the design record and the per-arm evidence are
[`hw/install/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/install/README.md).
Neither is duplicated here.

> **Status: verified in emulation only.**  Every measured result behind this flow
> is Bochs 3.1 + SeaBIOS with `cpu: model=core2_penryn_t9600`.  No board has run
> the install feature, no ESP created by Windows Setup or `MBR2GPT` has been
> installed to, and no full Windows 11 installation has been completed on any
> hardware.  [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status)
> stays authoritative.

The goal is an installed OS that boots **from the disk** through this project's
chain - no stick in the drive afterwards.  Two media are involved and they are
not interchangeable: the **hypervisor stick** (the release image, written in raw
mode) and the **OS installer**.  The installer must install in **UEFI** mode and
create a **FAT32 ESP**.

## The six steps

| # | You do | What happens |
|---|---|---|
| 1 | boot the hypervisor stick from the BIOS boot menu | the boot manager appears: splash, the hypervisor status block (`ACTIVE - KAT passed, VMXON done`), the volume/entry table and the key line |
| 2 | boot the OS installer from that menu | the manager loads `\Sse42HvDxe.efi` **before** starting the installer, so Setup runs under the firmware the driver has prepared |
| 3 | install the OS normally, choosing the blank disk | the installer partitions **GPT** (ESP + MSR + OS partition) and copies the OS, then reboots |
| 4 | let it reboot | **nothing boots.**  The disk has no legacy boot path yet - see below |
| 5 | boot the stick again, press `A`, select the disk, press `I`, type `INSTALL` | the installer backs up, writes stage 1 into bytes 0..445 of LBA 0, writes the ESP boot sector and the four files, reads every byte back and requires the `healthy` verdict |
| 6 | reboot and remove the stick | the disk boots on its own: stage 1 -> ESP VBR -> `\EFILDR20` -> DUET -> boot manager -> `\Sse42HvDxe.efi` -> the OS loader you select |

![Step 1: the boot menu at 1024x768 - logo, hypervisor status block, volume/entry table and key line](../screenshots/bootmenu-1024x768x32.png)

*Step 1.*  The current menu at `23318bd`, captured through Bochs patch `0008`
(the same `[A] Install` / `[C] Config` key line as the screens below).

![Step 1 bypass: the red HYPERVISOR BYPASSED band above the key line and the warning-red entry row](../screenshots/bypass-banner-1024x768x32.png)

*Step 1, the bypass warning.*  An attached disk with this project's chain but
a replaced `\EFI\BOOT\BOOTX64.EFI` gets the `!` row and the red band; the menu
will not make it the silent timeout choice.

![Step 5: the install screen - rows 0/1 are the stick, row 2 is the GPT disk with verdict healthy](../screenshots/install-disks-80x25.png)

*Step 5, the disk list.*  Rows 0 and 1 are the stick itself (`MBR`, `not
installable`); row 2 is the GPT/ESP disk the installer created (`stage1
present`, `files match`, **`healthy`**).  Press `Down` to row 2, then `I` to
install/repair or `V` to verify.

![Step 5: the same table with a replaced \EFI\BOOT\BOOTX64.EFI - row 2 reads differ BYPASSED](../screenshots/install-bypassed-80x25.png)

*Step 5, a bypassed loader.*  Same screen after `\EFI\BOOT\BOOTX64.EFI` was
replaced with a same-size, one-byte-different file (the Windows feature-update
case).  Row 2 reads `differ  BYPASSED` - the `HYPERVISOR BYPASSED` verdict;
`I` from the stick repairs it.

![Step 5 verify: VERIFY ONLY, Verdict now: healthy](../screenshots/verify-healthy-80x25.png)

*Step 5, verify.*  `V` on the installed disk's own menu.  The independent
check is the same operation from the stick (the reason line then names the
comparison rather than the incomplete backup).

Step 3 is only the installer's first phase: Windows Setup partitions and copies,
reboots, and continues from the booted OS.  Steps 4-6 are what happens in that
gap - the installer needs a bootable disk for its second phase, and providing one
is exactly what step 5 does, so the second phase runs with the hypervisor
already active.

## Why step 4 boots nothing

The installed disk is GPT/UEFI, and a legacy BIOS does not read a GPT: it loads
LBA 0 and executes bytes 0..445, which on a UEFI-created disk are **zeroes**.  The
ESP exists and contains a perfectly good `\EFI\BOOT\BOOTX64.EFI`, but on a legacy
boot nothing executes it.  The missing piece is the path from LBA 0 to the ESP,
and on this machine only this project's stage 1 provides it.  The symptom varies
by board - "no bootable device", a hang, or the disk not being offered as a boot
device at all - and none of them is a fault in the installer or the disk.

## Attach both media at power-on

The menu is a **volume browser**, not a device manager, but its rescan is no
longer just an enumeration.  `R`/`Esc` on the menu (and `R` on the install
screen) run two passes, in this order:

1. a **connect-all**: `ConnectController(handle, NULL, NULL, TRUE)` on every
   handle in the handle database - the same "connect all" pass BDS runs at boot -
   so a driver binding can attach to a handle that is already present;
2. a **volume remount**: `DisconnectController()` followed by
   `ConnectController()` on every `SimpleFileSystem` handle.  Stopping the FAT
   driver frees the volume it cached, including the root directory it read when
   the volume was mounted, and starting it reads the medium again.

The second pass is what changed the measured verdict.  A device that stays
present while its **contents change** is now picked up: after a swap the volume
label **and** the entry list follow the new medium, and the stale-entry case is
gone.  Measured 2026-12-08 in Bochs with the harness's `usbswap` command, at
commit `914ea23` (hosted `rig` run `47987774896`): in both directions the label
and the entries follow the swapped-in image - forward the new
`\shellx64.efi` entry appears and `Enter` boots it through the re-mounted volume,
reverse the old entry disappears.  The probe's verdict moved from `label-only`
to `deep-rescan`, and its old `--expect label-only` now fails.

That is still **not a device hot-plug**, and the difference matters:

* a forced remount is not a USB disconnect/connect - the experiment replaces the
  backing file of an **already-enumerated** device and leaves the USB topology
  alone;
* a **newly attached** device additionally needs the firmware's USB stack to
  notice and bind the port after the connect-all.  The menu now asks every driver
  binding, so the menu side of that question is implemented, but whether the
  board's firmware re-enumerates a freshly plugged port is **unmeasured on the
  board** - no emulated arm can answer it.

The practical guidance is therefore unchanged, for a reason that is now
different:

* **attach both media at power-on** - the hypervisor stick and the OS installer,
  on two ports or through a hub - then select the installer from the menu.
  Until a board session says otherwise this remains the reliable path: the
  rescan mechanism is now in the image, but the firmware half of a real plug is
  unverified;
* the menu does not need the installer present at first paint, and a rescan can
  pick up a volume that has appeared in the firmware's handle database since the
  last scan;
* the installer **does** need to be attached and enumerated by the firmware
  before you press `Enter` on its entry - do not expect a rescan to invent a
  device the firmware's USB stack has not bound.

Which volumes the board's menu actually lists is one of the first things a board
session has to write down, because it decides whether the installer can come from
a second stick, from the ESP of the hypervisor stick itself, or from an internal
disk.  The same session has to answer whether a stick plugged in after power-on
ever appears.

## Repair requires the stick

The install screen's `I` copies the four files **from the volume the boot manager
was loaded from**, falling back to any volume that carries `\EFILDR20` and
`\Sse42HvDxe.efi`.  Booted from the installed disk's own menu, the source and the
destination are the same ESP, so identical files count as unchanged and a
*missing* file cannot be repaired (the screen says `the running volume has no
<file> to install`).  The recovery procedure is therefore always: boot the
**stick**, `A`, select the disk, `V` to see what is broken, `I` to repair, `U` to
uninstall.  `V` and `U` do not need the source volume.

`V` compares the three executable ESP files by **size and digest** against the
volume the menu booted from - the running stick.  A `\EFI\BOOT\BOOTX64.EFI`
replaced by a Windows loader (a feature update or `bcdboot`) is therefore **not**
reported as healthy.  It is its own verdict, in white on red:

> **HYPERVISOR BYPASSED**: `\EFI\BOOT\BOOTX64.EFI` was replaced (size/digest
> mismatch) - this disk will boot without the hypervisor; `[I]` repairs it

The menu itself makes the same check on every volume it enumerates: a disk that
carries this project's other ESP files but whose `\EFI\BOOT\BOOTX64.EFI` is not
the running menu gets the red `HYPERVISOR BYPASSED` banner, a `!` in its table
row, and is **not auto-booted** by the timeout.  `[I]` from the stick repairs it,
and the second verify reports `healthy` again.

`V` still cannot see two things, and `I` fixes one of them:

* a differing ESP boot sector: `V` reports `healthy` with the reason line
  `the ESP boot sector is not this build's: run repair`;
* booted from the installed disk's own menu, the source is that same ESP, so the
  content comparison is degenerate and the reason line says so.  Boot the stick
  for an independent check.

`U` restores the pre-install bytes from `\SSE42HV\backup\` but deliberately does
**not** restore the partition table: it may have changed legitimately, and
restoring it is the one way this feature could destroy a partition table.

## Settings travel with the medium

`C` on the menu opens a settings screen for the two things the menu decides:
the **timeout** before it boots an entry, and the **default entry** it boots.
They are stored in a plain-text file on **the medium the menu was loaded from**:

```
\SSE42HV\BOOTMENU.CFG      # Timeout=10 / DefaultEntry=1, human-editable
```

![The settings screen in the 80x25 build: Timeout (seconds) 10, Default entry (1) 1](../screenshots/settings-80x25.png)

*The `[C]` page, captured at `23318bd` from a test-only proof build that paints
it without a keyboard; the screen, strings and save path are the shipped code,
and the values shown are the defaults.*

A stick and an installed disk each have their own file, so changing the stick's
settings does not change the disk's.  The file survives reboots; the values also
fall back to their defaults (logged) if the file is missing or a line is wrong,
so a broken settings file can never stop a boot.  The save path is written for a
power cut: a verified temp file, the previous generation kept as
`BOOTMENU.OLD`, and the reader falls back to it.  On a read-only medium the
screen says the values apply to this session only.

The full format, the exact write strategy and the measured round trip are in
[`docs/INSTALL_FLOW.md` §9](https://github.com/ejtagle/Sse42Hv/blob/master/docs/INSTALL_FLOW.md#9-persistent-settings-sse42hvbootmenucfg).

## Windows 11: the bypass is the user's choice

Windows 11 Setup checks three things this machine cannot satisfy: **TPM 2.0**,
**Secure Boot** and a **supported-CPU list**.  The project does not implement a
virtual TPM or a virtual Secure Boot, and the reason is that it would not help:

* Setup reads the processor's family/model and brand string and compares them
  with its supported list, and the driver changes neither - `Cpuid.c` patches the
  **feature bits** and passes the brand string and the real family/model through
  unchanged.  A Core 2 fails the CPU check whatever a virtual TPM or variable
  store would answer, so emulating them would buy a larger attack surface and
  nothing else.  That is a decision, not an omission;
* the **instruction-level** requirements (POPCNT/SSE4.2, and XSAVE/OSXSAVE for the
  loader) are the hypervisor's job and are emulated - that is why Windows can run
  under this driver on a part that has none of them.

The recommended route is an installer prepared to skip the checks (Rufus's
*"Extended Windows 11 Installation"* option, whose wording and exact behaviour
vary by Rufus version), or the documented `HKLM\SYSTEM\Setup\LabConfig`
`Bypass*Check` DWORDs typed in at Setup's `Shift+F10` prompt.  Either way it is
**your informed choice, and the project does not make it for you**: Setup is
Microsoft's, the bypass turns its checks off, and what you get is an unsupported
configuration that a future feature update may refuse to service.  The exact
registry values and the caveats are in
[`docs/INSTALL_FLOW.md` §4](https://github.com/ejtagle/Sse42Hv/blob/master/docs/INSTALL_FLOW.md#4-windows-11-tpm-20-secure-boot-and-the-cpu-check).

## What the flow will not do

* **It does not partition a blank disk.**  A disk with no partitions comes back
  `not installable` ("no EFI System Partition").  Creating a partition table,
  formatting an ESP and deciding what to do with the rest of the disk are writes
  whose worst failure is data loss, and they need their own safety review
  (`hw/install/README.md`, "Phase 2 is not implemented").  The supported
  partitioner is the **OS installer**: install in UEFI mode, then use `A`.  For an
  existing MBR Windows disk the supported conversion is Microsoft's
  `MBR2GPT /convert /allowFullOS`.
* **It does not convert or repair a partition table.**  It writes bytes 0..445 of
  LBA 0, the ESP's boot sector and four files; the partition table at 446..509 and
  `0x55AA` are read, compared and **never written**.
* **It does not touch another boot manager.**  It refuses a disk whose MBR code
  area is neither all zeroes nor exactly this build's stage 1.
* **It does not support a FAT16 ESP.**  It refuses it by name (`FATSz16=...`):
  DUET's FAT16 boot sector loads `EFILDR16` - which this project does not build
  or ship - and uses CHS reads.  Windows creates FAT32 ESPs, so the Windows story
  is unaffected.
* **It does not support a 4K-native disk, a read-only device, a hybrid MBR, a
  dynamic disk, or BitLocker** - each is refused with the value that caused it.

The last four refusals and the full list are in
[`docs/INSTALL_FLOW.md` §7](https://github.com/ejtagle/Sse42Hv/blob/master/docs/INSTALL_FLOW.md#7-what-is-not-available-installing-to-a-blank-disk).

## The NV-store caveat on a shared ESP

`\EFIVAR.BIN` is DUET's 16 KiB variable store, and the driver's runtime flush
walks its cluster chain into a fixed 8-entry array.  On the stick the store is
preallocated as four contiguous 4 KiB clusters, so the walk fits.  A real
Windows ESP uses 1 KiB clusters, so 16 KiB is 16 clusters and the
contiguous-chain check refuses **before any write**: the runtime flush safely
disables.  That is **degraded persistence, not corruption** - variables the OS
writes after `ExitBootServices` stay in RAM and are lost at reset, and the boot
chain itself is unaffected.  The exact wording and the install-time rules for
`\EFIVAR.BIN` are in
[`docs/INSTALL_FLOW.md` §6](https://github.com/ejtagle/Sse42Hv/blob/master/docs/INSTALL_FLOW.md#the-nv-store-caveat-on-a-shared-esp).

---

## NVMe disks: install stage 1 where the firmware can start it

An NVMe disk can hold every byte of this chain and still never run it.  The
install writes stage 1 into **LBA 0** and the machine's **BIOS** executes that
sector (`INT 19h` -> `INT 13h`), but a 2008-era BIOS has no NVMe driver and no
option ROM for the drive: it never enumerates it, so an MBR written there is
dead code.  That is a **firmware limitation, not a limitation of this project**.

NVMe stays useful - it is a fine place for the **system**: by the time this
menu runs, the UEFI world it was installed from provides the driver.  What the
installer refuses to do is install there **silently**.

When you select an NVMe disk and press `I`, you get this advisory before the
confirmation, then `Enter` and the typed word `INSTALL` continue anyway:

```
This disk is an NVMe drive. This machine's firmware cannot start from NVMe:
it has no driver for it, so a boot loader written here would never run. You
can still use this disk for the system itself. Recommended: install the boot
loader on a disk the firmware can start (marked below), and this menu will
then start your system from the NVMe.
```

The install table marks every disk with `fw`: `boot` means the firmware can
start a loader from it, `NO` means it cannot (NVMe), `?` means there is no
evidence either way and the screen does not guess.  The advisory screen lists
the `boot` disks, and `\SSE42HV\NONBOOTABLE.TXT` is written on the target when
you continue, so the decision is recorded.  **Nothing is forbidden**: a disk
with an existing OS on it keeps working, and you can still install to it.

### The two-stage arrangement

1. Install stage 1 (`A`, then `I`) on an **IDE/SATA/USB** disk marked `boot`.
2. Install the OS on the **NVMe** disk as usual (UEFI mode).
3. Boot from the stage-1 disk: the menu lists the NVMe volume too, marked
   `[NVMe]` as a payload, and `C` -> `Default entry` points the countdown at
   it.  That choice is stored in `\SSE42HV\BOOTMENU.CFG` on the stage-1 medium
   as `<volume label>@nvme`, which keeps resolving to the NVMe entry even when
   a stick appears or both ESPs share a label.

The store is the **file on the stage-1 ESP**, not DUET's `\EFIVAR.BIN`: the
NV-store runtime flush only matches IDE channels, so a variable written after
`ExitBootServices` on an NVMe-only machine would not persist.  Limits: the
settings belong to the medium that boots stage 1; the NVMe volume must be
visible to the menu (a driver must publish it); and if the payload disk is
absent, the menu falls back to entry 1 and logs it.  The full rules, the
evidence and the Bochs arm (a synthetic NVMe device path, because Bochs has no
NVMe controller) are in
[`docs/INSTALL_FLOW.md` §10](https://github.com/ejtagle/Sse42Hv/blob/master/docs/INSTALL_FLOW.md#10-nvme-disks-the-firmware-cannot-start-them-and-the-two-stage-arrangement).

---

*Sources:* [`docs/INSTALL_FLOW.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/INSTALL_FLOW.md),
[`hw/install/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/install/README.md),
[`hw/release/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/release/README.md),
[`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status),
[`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md).

*Sse42Hv wiki: [Home](Home) | [Booting under the hypervisor](Booting-under-the-hypervisor) | [Architecture](Architecture) | [Emulated instructions](Emulated-instructions) | [Boot chain](Boot-chain) | [Installing](Installing) | [Tools](Tools) | [Verification](Verification) | [Limitations](Limitations) | [FAQ](FAQ)*
