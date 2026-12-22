# Feature coverage: what is proved, where, and what is not

Evidence snapshot: `origin/master` = `c1899dc` (2026-12-12), read after
`git fetch`.  This document is analysis only: no product code was changed by
the survey that created it.  Every status below is current as of
**2026-12-21**.

**Current state (2026-12-21).**  All four S3 cells are green with **three
suspend/resume cycles each** (`rig` run 50714417895, winpe run 50714417951, both
at `fd88f7d`); S3 works in WinPE on both back-ends.  The two required AMD-V
real-OS arms (`boot-linux-amd`, `boot-linux-amd-s3`) pass on their own captures
(2 CPUs and the full Linux S3 cycle - D13/D14/D16).  The image copy is made once
at the first instruction of the driver entry and the driver runs from it
(`docs/wiki/Architecture.md` §4; commits `13339be`/`adcf029`).  The WinPE-arm
driver image must stay at `SizeOfImage <= 0x126000` (`0x127000` fails the VT-x
cell deterministically; the current image is `0x126000`, `.text` `0x569a8`).
**No AMD silicon exists and no row is upgraded to board evidence.**  The
2026-12-16/18/20/21 change notes are in the History section at the end.

## How to read the matrix

**The three rig kinds**, with the synthetic one split into its two forms so the
`OS/guest` column cannot blur them:

1. **the synthetic CI launcher** - `hw/ci/launcher/CiLauncher.c`, a test-only
   guest that runs under the hypervisor and prints markers.  It proves the
   hypervisor mechanism, not an OS.
2. **the CI payload / release probe** - `harness/SelfTest.efi` or
   `Sse42HvProbePayload.efi`, a bare EFI loader that calls `ExitBootServices`.
   It proves the chain and the deferred launch, not an OS.
3. **the real-OS guests** - Linux 6.10.14 (`hw/ci/guest/`) and Windows 11 25H2
   WinPE (built at run time by `winpe.yml`).  These prove an OS accepts what
   the driver presents.
4. **the board** - ASUS P5G41T-M LX, E7500 (Wolfdale/Penryn, 45 nm), G41 +
   ICH7, AMI legacy BIOS, **no serial port**.  Only the Intel VT-x backend is
   selected there.

**The two board evidence classes**, kept exactly as the project marks them:

* **recorded board result** - a quoted screen, photograph or measurement in a
  committed doc (`docs/V60_KAT_XSAVE_LEGACY_FDP.md`,
  `docs/INT13_BOARD_PROBE.md` section 1-2, `docs/PCI_USB_ENUMERATION.md`).
  "Proved on hardware" is used only for these.
* **† board-observed** - seen in a board session, **no committed capture or
  log**.  It is never upgraded here; rows that rest on it are *partially
  proved*.

**The status vocabulary used below:**

| status | meaning in this document |
|---|---|
| **proved on hardware** | a recorded board result of the feature itself (not †). |
| **proved in Bochs** | an emulated run with committed evidence (a CI job, a committed log, or a committed screenshot) in which the feature itself executed.  The guest may be an OS, the synthetic launcher or a test-only build; the `OS/guest` column says which. |
| **real OS in Bochs** | a stricter subset of the above: the feature executed with a **real operating system** as the guest (Linux 6.10.14 or WinPE), not the synthetic launcher or a test-only build.  It is still Bochs, and the row's CPU column names the model. |
| **proved in CI only** | only a CI assertion exercises it; there is no committed log/screenshot and no real-OS guest.  It is still Bochs, but the evidence is the workflow, not an artifact in the tree. |
| **partially proved** | the row names the part that is proved and the part that is not. |
| **not tested** | no rig, no CI arm, no log, no board result. |
| **unprovable in the emulator** | the model lacks the device/register needed; the row says what is missing. |

**One number to keep straight.**  The boot KAT has **265 `KAT_PASS` sites**;
the `KAT_PCMPXSTR_GROUP` macro expands to six labels, so a run reports
**269**.  The rig asserts `0 failed` and `N >= 265`; it does **not** hard-code
269 (`docs/CI.md`, "The KAT total").  Older committed logs carry older totals.

## The matrix

| feature | what it is | tested how (evidence) | OS/guest | CPU model / board | status |
|---|---|---|---|---|---|
| **B1** boot menu: graphical page and 80x25 fallback | the `\EFI\BOOT\BOOTX64.EFI` menu: logo, hypervisor status, CPU/S3 lines, volume table, key line, countdown, footer; graphics mode when a GOP/VBE mode exists, text mode otherwise | required CI `rig.yml` `bootmenu-pcivga` and `bootmenu-gpt` boot it; `bootmenu-linux` (experimental) boots it as the release-candidate medium.  Committed captures: `docs/screenshots/bootmenu-1024x768x32.png`, `bootmenu-800x600x32.png`, `bootmenu-text-fallback-80x25.png` (menu page at `23318bd`, graphics read through a `-DSSE42HV_BOOTMENU_SCREENSHOT=1` capture build, text read from `0xB8000`).  Text path also exercised by every SeaBIOS/DUET arm.  Board: menu ran, screen reported (`docs/INT13_BOARD_PROBE.md`) - **†** | none (menu application) | core2_penryn_t9600 + SeaBIOS/DUET; board: P5G41T-M LX / E7500, AMI legacy BIOS (†) | proved in Bochs |
| **B2** driver-first fail-closed: `DRIVER FAILED` / `DRIVER MISSING` never boots | the menu loads and starts `\Sse42HvDxe.efi` first, checks the status and the presence of the hypervisor protocol, and refuses to boot any entry when that fails | required CI `rig.yml` `bootmenu-gate`: images built with `PcdSse42HvCpuGateFault=1`; Arm 1 requires `GATE: the timer will not boot a guest natively` and forbids `timeout - booting entry` and the payload's `started` marker; Arm 2 requires Enter refused; Arm 4 requires `REFUSED by the driver: CPU gate` on `[D]`.  `bootmenu-pcivga` requires `driver ACTIVE - KAT passed` | none | core2_penryn_t9600 + SeaBIOS; board: v60 showed `hypervisor: NOT ACTIVE` (†) | proved in CI only |
| **B3** `[Enter]` Boot a loader | `BootSelected()` -> `LoadImage` + `StartImage` of the selected `\EFI\BOOT\BOOTX64.EFI` (or `\EFI\Microsoft\Boot\bootmgfw.efi`); the deferred `VMLAUNCH` fires in that loader's `ExitBootServices` | release gate `.github/workflows/release.yml` `probe` arms `usb-release`, `usb-payload`, `ata-release` (required; `usb-payload` requires a real `LoadImage`/`StartImage` and `exit-summary why=ebs`); `rig.yml` `bootmenu-gate` Arm 3 `[O]` then `[Y]` starts the probe payload; nightly `winpe.yml` `bootmenu-winpe` stages the Windows Boot Manager from a second disk and records its own `ExitBootServices` (`docs/logs/bootmenu-winpe-run-47867737029-com2.txt`).  `bootmenu-linux` starts the CI loader but its kernel cell is experimental | synthetic probe payload; CI launcher; Windows Boot Manager (WinPE).  No full OS boot | core2_penryn_t9600 + SeaBIOS/OVMF; board: image reached the Windows boot logo then hung (**†**) | proved in Bochs |
| **B4** volume/entry table and multi-medium enumeration | one row per EFI volume that carries a loader; label, size, path, `what`; the menu skips its own copy; a second disk is found and listed | required `bootmenu-gpt` install scan selects the GPT target through the native ATA path (`docs/CI.md`, "Current status (2026-12-11)"); nightly `winpe.yml` lists the WinPE disk (`volume 2 label=CLOVER hd2p1 512M`, entries = 2); `bootmenu-linux` (experimental) enumerates `volume 2 label=LINPAY`; committed captures show the table (`install-disks-80x25.png`, `bootmenu-1024x768x32.png`).  Two ATA disks -> two volumes, not four: `hw/duet/README.md` "The Bochs proof of the unified volume" | none; Windows Boot Manager (WinPE) | core2_penryn_t9600 + SeaBIOS; board: table empty with the shipped image (no second loader) - **†** | proved in Bochs |
| **B5** the 10 s countdown (expiry) | `MENU_TIMEOUT_SECS 10`; `AutoBootEntry()` selects the configured default (or the first non-bypassed entry) after the countdown; `Timeout=0` waits for a key | `bootmenu-linux` (experimental) requires `SSE42HV-BOOTMENU: timeout - booting entry 1`; `bootmenu-gate` Arm 1 (required) requires the expiry path to refuse when the hypervisor is not active.  The **exact 10 s** is not asserted anywhere | none | core2_penryn_t9600 + SeaBIOS | partially proved - expiry is exercised; the 10 s duration is not asserted |
| **B6** countdown reset by any key | `MenuArmCountdown()` re-arms the timer on any key, cursor movement included; logs `timer reset to N s at Nms by key scan=.. char=..` and repaints the status row | source only (`Sse42HvBootMenu.c` ~12224-12240).  No CI arm, no test-only build (`SSE42HV_BOOTMENU_TIMER_PROOF` exists but no workflow sets it), no log | none | none | not tested |
| **B7** medium-identity dedupe (one `BlockIo` per medium) | `DuetPkg/Int13BlockIoDxe/Int13Dedup.c` reads sector 0 through INT 13h and each legacy ATA channel; a full match suppresses the INT13 drive so the native stack owns the medium; an unmatched drive stays exposed | required `bootmenu-gpt` Arm 14 (NVF) requires `INT13: DEDUP disk 0x80 == ATA 1F0:master .* native BlockIo wins`; `tools/fv_block_producers.py` asserts the producers/depex; committed local proof: two ATA disks -> `suppressed=2 exposed=0`, two volumes, `hw/duet/README.md` "Two ATA disks -> two volumes, not four" | none | core2_penryn_t9600 + SeaBIOS | proved in Bochs |
| **B8** `[R]` / `[Esc]` re-walk (live re-enumeration) | `DeepRescan()`: `ConnectAllDrivers()` then `DisconnectController`/`ConnectController` and re-mount of every volume; picks up a same-device contents change; not a device hot-plug | required `bootmenu-gpt` `usbswap` arms: a swapped OHCI backing file must change the label **and** the FAT entry list forward, and must drop the stale entry in reverse (`RESULT_swap-forward.json` / `RESULT_swap-reverse.json`; `docs/CI.md`, "Rescan vs backing-file swap").  Measured `deep-rescan` at `914ea23`, run `47987774896`; green step 8 at `071d015` | none | core2_penryn_t9600 + SeaBIOS | proved in CI only |
| **B9** `[A]` Install - the write path | `ShowInstall()` -> `InstallScan()` then `InstallApply()` / `InstallUninstall()`: backup (`\SSE42HV\backup\sector0-33.bin` 17,408 B, `esp-vbr.bin` 512 B, existing files), 446 B at LBA 0 bytes 0..445, the ESP boot sector (512 B, `bs32` + this ESP's BPB, `BPB_HiddSec` = start LBA), then `\EFILDR20`, `\EFIVAR.BIN` (create once), `\Sse42HvDxe.efi`, `\EFI\BOOT\BOOTX64.EFI`; read-back, re-scan, `healthy`; idempotent on an installed disk; uninstall restores code area/VBR/files.  The 512-byte sector-0 write is a read-modify-write: bytes 446..511 (partition table and `0x55AA`) are preserved byte-for-byte and compared after the write. | **required** CI `rig.yml` `bootmenu-gpt`: Arm 3+4 install + `mkgptdisk.py --verify --require installed`; Arm 5 installed disk boots with `stage1=0 vbr=0 files=0`; Arm 10 same-size rewrite -> `HYPERVISOR BYPASSED` -> repair -> `healthy`; Arm 6+7 uninstall -> `restored_mbr=1 restored_vbr=1` -> `--require absent`; Arm 8+9 FAT16 refusal.  All use **test-only** `-DSSE42HV_BOOTMENU_INSTALL_AUTOTEST=1/2/4` builds that call the same `InstallScan/Apply/Uninstall` entry points with no keyboard (`docs/CI.md`, "The GPT/ESP install arm"; `hw/install/README.md` measured matrix) | none (DUET/SeaBIOS; no OS) | core2_penryn_t9600 + SeaBIOS; **no board, no real Windows ESP** | proved in CI only |
| **B10** `[A]` Install - the operator path (`[A]` screen, select, `[I]`/`[U]`, typed confirmation) | `ShowInstall()` key loop: Up/Down selects a disk, `V` = verify-only, `I` = confirm screen then type `INSTALL`, `U` = confirm then type `UNINSTALL`, `R` rescan, Esc back; every row is mirrored on COM1 as an `SSE42HV-INSTALL:` line | `tools/install_operator_rig.py` drives the **shipped** menu by Bochs key injection (`BX_KEYINJECT`, patch `0003`; boot A uses OVMF from the target ESP because the no-stage-1 input disk is not BIOS-bootable, boot B uses SeaBIOS on the installed disk): `[A]` -> `I` -> type `INSTALL` + Enter -> the raw image is parsed offline (stage 1 is the committed 446 B, `\SSE42HV\backup\sector0-33.bin` equals the 34 pre-run sectors, `esp-vbr.bin` equals the original VBR, and the loader/driver/menu are byte-identical; `\EFIVAR.BIN` is DUET's live NV store, checked by size); `[A]` -> `V` -> `healthy`; `[A]` -> `U` -> type `UNINSTALL` + Enter -> stage 1 is zeroes again and the backup still holds the pre-run bytes; `[A]` -> `V` -> `stage 1 missing` (the verify screen reads the disk, not a canned string); then `[A]` -> `I` -> a wrong word -> refused with no write.  Committed run: `docs/logs/install-operator-rig.txt`.  The `[A]` table screenshots are still the `23318bd` text captures (`docs/screenshots/README.md`) | none (no OS; OVMF then SeaBIOS boot the shipped menu from the target disk) | core2_penryn_t9600 + OVMF/SeaBIOS; board: never | proved in Bochs (local rig with a committed log; not a CI gate) |
| **B11** installer safety refusals | refuses FAT16 (`FATSz16 != 0`), 4Kn/read-only, BitLocker (`-FVE-FS-`), hybrid MBR, dynamic/foreign table, another boot manager in the MBR, no/too-small ESP, root window too small | FAT16 is measured: required `bootmenu-gpt` Arm 8+9 requires `verdict=not installable` and the `FATSz16=100` reason; the negative control boots the FAT16 ESP and requires `BError!`.  The 4K/BitLocker/hybrid/foreign-MBR/foreign-boot-manager refusals exist in code but **no arm constructs those disks** (`hw/install/README.md`, "What is measured" lists a 4K-native disk and BitLocker as not measured) | none | core2_penryn_t9600 + SeaBIOS | partially proved - only the FAT16 refusal is exercised |
| **B12** `[C]` Config - settings screen and persistent `\SSE42HV\BOOTMENU.CFG` | `ShowSettings()` edits `Timeout` and `DefaultEntry`; `ConfigSave()` writes two generations and verifies them; `ConfigLoad()` fails open on a broken file | required `bootmenu-gpt` Arm 13: a `-DSSE42HV_BOOTMENU_CONFIG_AUTOTEST=1` build plants a broken file (requires the fallbacks and `defaults kept`), writes `timeout=4 default=2`, reads it back; a second boot requires `config: loaded timeout=4 default=2` and `DefaultEntry=2 -> entry 2`.  The settings **screen** is captured only from a test-only `SETTINGS_PROOF` + `TEXT_ONLY` build (`docs/screenshots/settings-80x25.png`); the shipped key loop is not driven | none | core2_penryn_t9600 + SeaBIOS | partially proved - persistence is proved in CI; the shipped `[C]` key loop is not |
| **B13** `[S]` Support page | `ShowSupport()`: the full "Support the Project" text (intro, e-waste sentence, Ko-fi URL, "Where do donations go?", two bullets) paginated in the body face; any key next page, Esc back; text-mode fallback | `tools/capture_banner.py` can press `s` and wait for `support begin mode=` / `support begin text-mode` (a rig script, not run in CI).  The only committed support capture is `docs/screenshots/banner-support-1024x768x32.png`, from the **pre-fix** renderer and marked history.  No CI arm, no current-build capture, no board result | none | core2_penryn_t9600 (rig script only) | not tested |
| **B14** `[D]` diagnostics - page 1 (verdict, refusal, CPUID, MSR, policy) | driver verdict first; the driver's own refusal `StageName`/`Detail` and values; CPU family/model/brand; host `CPUID.1:ECX`; the guest word published by the driver (or "not published", never re-derived); the policy names; `MSR 3Ah`; the VT NVRAM headline; driver status/reason | required `bootmenu-pcivga` Arm 2 and `bootmenu-gate` Arm 4 assert `VERDICT: hypervisor`, `REFUSED by the driver: CPU gate`, `CPUID.1:ECX=0x`, `MSR 3Ah=0x`, `driver: ... stage=`; committed `[D]` captures `docs/screenshots/diag-page-gfx-800x600.png`, `diag-page-gfx-fixed.png` (test-only `DIAG_AUTOTEST`, `pages=3 lines=60`, later 62); board host word `0x0408E3BD` recorded (`commit 87c664b`, `README.md` section 8) | none | core2_penryn_t9600 + SeaBIOS; board host word recorded | proved in Bochs |
| **B15** `[D]` media page - `VOLDIAG`, per-driver counts, `PciIo`, the `1d` mask, media rows and `same=` | counts (`BlockIo/DiskIo/SimpleFs/Partition`), opened/rejected/duplicates, `blockio int13=N usb=N ata=N other=N total=N`, `PciIo=N`, `1d fn0-7=PPPP---P`, one row per block device and volume (size, RO/removable/media-present/`sfs`/`lp`/DiskIo, MBR/GPT, `same=blkN` when an INT13 and a native view agree), and the fallback verdict | `bootmenu-pcivga` Arm 2 asserts `EFI_BLOCK_IO`, `VOLDIAG: BlockIo=`, `VOLDIAG: blockio int13=`, `VOLDIAG: 1d fn0-7=`; committed captures above; local USB claim-only logs show the full rows incl. `same=none` (`hw/duet/README.md`, media/no-media arms).  Board: `1d fn0-7=PPPP---P`, `with-pciio=5` recorded from the board's own photograph (`docs/PCI_USB_ENUMERATION.md`, "Board result") | none | core2_penryn_t9600 + SeaBIOS; board mask recorded | proved in Bochs |
| **B16** `[D]` INT13 probe | `DiagAddInt13Probe()` reads LBA 0 of each BIOS drive through INT 13h (read-only) and prints the per-drive result, before/after | required `bootmenu-pcivga` Arm 2 requires `int13 .*d80`, `int13 readable before=` and `readable before=.*after=` with `SSE42HV_BOOTMENU_INT13_PROBE=1`; forbids `probe did not run`.  The board's INT13 enumeration itself is a recorded result (`docs/INT13_BOARD_PROBE.md` section 2), but not this screen | none | core2_penryn_t9600 + SeaBIOS | proved in CI only |
| **B17** `[D]` USB controllers page | PCI config reads only: controller list (UHCI/OHCI/EHCI/XHCI, VID:PID, BDF, BAR), EHCI `USBLEGSUP`/`USBLEGCTLSTS` (BIOS-owned/OS-owned, SMI enables), UHCI `USB_LEGKEY` at `0xC0`; "no USB host controller" branch | source only (`DiagAddUsbProbe()`, ~10159).  No CI arm requires `USB CONTROLLERS`; the `bootmenu-pcivga` rig has no USB controller and never opens this page; the USB diagnostic image (`UsbDiagDxe`) is a **different** application and is not this page.  Board: the PCI `1d` mask and the five `PciIo` handles are recorded, but not this page's `[D]` rendering | none | none | not tested |
| **B18** `[U]` native USB - claim, enumeration, volume | confirmation, then `gSse42HvUsbNativePolicyProtocolGuid`, `gDS->Dispatch()` of the five depex-gated USB drivers, Clover-grade EHCI/UHCI ownership handoff, connect-until-stable, rescan/remount; one-way door: BIOS USB emulation and INT13 USB stop for the boot | local Bochs, **test-only** build (`SSE42HV_BOOTMENU_USB_NATIVE_AUTOTEST` and `..._CLAIM_ONLY_AUTOTEST`) on an FV with INT13 removed: `claim status=Success controllers=2`, `connect-until-stable ok passes=1 usbio=1 blockio=4`, `rescan remount 1 label=USBTARGET`, `volume 1 label=USBTARGET`, `USB native OK` (`hw/duet/README.md`, "The `[U]` path, end to end"); no-media arm: `blk04` 512 B, `mp=0`, `read: No Media`, `dio=1` (the `BlockSize=0` fix, commit `2a56b09`); board: `[U]` produced block devices `blk 11 -> 13`, no partition/SimpleFileSystem (**recorded board result, no capture**) | none | core2_penryn_t9600 + SeaBIOS (test-only FV); board: P5G41T-M LX / E7500 (block devices only) | proved in Bochs |
| **B19** recovery after `[U]` (reboot restores BIOS emulation) | the design says a warm reset/POST restores the BIOS's SMM USB ownership, so the next boot is the ordinary INT13 boot; the confirmation and failure lines say "REBOOT" | prose only (`docs/USB_NATIVE_RELEASE_NOTES.md`; the confirmation screen text).  No rig performs `[U]` and then reboots and asserts the INT13 volume is back; no board result | none | none | not tested |
| **B20** `[V]` enable-virtualization flow (branch B: NVRAM) | `VtxEnableDecide()` over CPU facts, the ROM analyser result and a 256-byte CMOS image; offer text; `[Y]` -> dump CMOS, verify checksums, re-read target, write one bit + covered checksum, read back, re-verify, cold reset, `VTX_ATTEMPT.TXT`; next boot reports `reverted` / `took effect` / `ALREADY_ATTEMPTED` | required CI `rig.yml` `bootmenu-vtx` (8 arms: offer, write, read-back, cold reset, `reverted`, second-process `took effect`, checksum mismatch, `ALREADY_ATTEMPTED`, decline, TOCTOU, failed read-back + restore; zero writes on refusal arms) with `BX_FEATURE_CONTROL=locked`, `BX_ICH7_SPI`, `BX_CMOS_SEED/SAVE`; committed log `docs/logs/vtx-enable-bochs-local.txt`; host test `tools/bios/test_vtx_enable.py` in `verify.yml` `vtx-enable-flow`; design `docs/VTX_ENABLE_FLOW.md`.  **No board has run it** | none | core2_penryn_t9600 + SeaBIOS | proved in Bochs |
| **B21** branch A self-enable - Intel (`IA32_FEATURE_CONTROL`) | the driver's CPU gate preserves the word, sets `VMXON-outside-SMX` plus `LOCK`, requires the read-back; logs `VT-x SELF-ENABLED: ... read back and verified` | code `hw/platform/DxeMain.c:1938`; Bochs patch `0012` can model `BX_FEATURE_CONTROL=unlocked` (FC=0x0).  **No rig sets `unlocked`**: every committed log shows `VT-x already enabled by firmware: IA32_FEATURE_CONTROL=0x5` (`docs/logs/two-model-penryn-com2.txt`, `docs/logs/rig-linux-2cpu-run-48081617616-com2.txt`).  `docs/VTX_ENABLE_FLOW.md` section 7 points at "docs/logs/ (Bochs `BX_FEATURE_CONTROL=unlocked`)" but no such log is committed | none | core2_penryn_t9600 (model available, not used) | not tested |
| **B22** branch A self-enable - AMD (`VM_CR.SVMDIS` / `EFER.SVME`) | `SvmSelfEnableVmcr()`: already-on, locked (refuse), clear-if-unlocked, read-back; `SvmEnable` later | code `hw/platform/DxeMain.c:593-681`; the one-image Turion run reads `VM_CR=0x0 (SVMDIS=0 LOCK=0)` and `EFER=0x500`, i.e. **already enabled**, so the write branch is not reached (`docs/logs/two-model-tyler-com2.txt`).  `docs/VTX_ENABLE_FLOW.md` says the pinned Bochs is `BX_SUPPORT_SVM=0` for this flow and does not model `VM_CR`; the S3 doc adds that Bochs clears `VM_CR` on reset, so the locked/SVMDIS cases cannot be produced | none | turion64_tyler (already-on path only) | unprovable in the emulator - the pinned VT-enable model has no `VM_CR`, and the SVM model only ever reports it zero |
| **B23** `[O]` then `[Y]` hypervisor-bypass override | arms only when the hypervisor is not active; `[Y]` states the cost and boots the entry natively (no SSE4.2/POPCNT/XSAVE); any other key cancels | required `bootmenu-gate` Arm 3: `--keys 'oy'` requires `GATE OVERRIDE ARMED`, `GATE OVERRIDE: booting entry 1 NATIVELY`, `WITHOUT SSE4.2/POPCNT/XSAVE emulation`, and the payload's `started` marker; Arm 1/2 forbid the override path | synthetic probe payload | core2_penryn_t9600 + SeaBIOS | proved in CI only |
| **B24** no-media state keeps the key loop | an empty list prints `no bootable media - plug one in and press R` and keeps running; the countdown does not start | required `bootmenu-pcivga` requires `no bootable media - the timeout expired` and forbids `Halted`; `bootmenu-gpt` phase0 arms require `begin` + `driver ACTIVE` with no payload | none | core2_penryn_t9600 + SeaBIOS | proved in CI only |
| **B25** `HYPERVISOR BYPASSED` banner and refusal to auto-boot | the menu compares each volume's `\EFI\BOOT\BOOTX64.EFI` with its own image (size+digest); a replaced loader gets `!`, a red banner, `the timeout will not boot one`, and is not the timeout choice | required `bootmenu-gpt` Arm 12 on the **shipped** menu requires `HYPERVISOR BYPASSED: entry 1 ... was replaced`, `bypass banner drawn`, `the timeout will not boot one`, `timeout - every entry is bypassed`, and forbids `timeout - booting entry`; committed capture `docs/screenshots/bypass-banner-1024x768x32.png` | none | core2_penryn_t9600 + SeaBIOS | proved in Bochs |
| **B26** panic screen (text and graphics) | every fatal route paints an 80x25 screen into `0xB8000` and, when a mode can be described, blits it into the linear framebuffer; freezes unless `PcdSse42HvPanicReset` | forced panic (`PcdSse42HvPanicTest`) in a local Bochs: committed `docs/screenshots/panic-graphics-800x600x32.png` and serial record `hw/docs/out/Sse42Hv_gfx_panic_serial.txt`; `README.md` section 8 "Forced panic" row.  No CI arm; no board result | none (loader context) | core2_penryn_t9600 + OVMF | proved in Bochs |
| **B27** `\EFIVAR.BIN` runtime NV store | DUET's 16 KiB preallocated store, contiguous 4 KiB clusters, walked by the runtime flush (`NV_MAX_CHAIN` 8); variables written after `ExitBootServices` survive a cold reset | required `bootmenu-gpt` Arm 14 (`-DSSE42HV_BOOTMENU_NVF_AUTOTEST=2`, three boots in one Bochs run): requires `NVTEST: PROVEN`, `NVF: flush called rt=1`, `NVF: flush dirty=1 raw=[1-9]`, `INT13: DEDUP disk 0x80 == ATA ... native BlockIo wins`, and forbids `Raw=0`/`store signature mismatch`; structural check in `verify_bootusb.py` (16 KiB, contiguous, 8-cluster chain) | none | core2_penryn_t9600 + SeaBIOS | proved in CI only |
| **B28** driver-entry identity banner and milestone block | five banner lines on VGA rows 2-6 (project, version/build, copyright, "emulated features" disclosure, Ko-fi) plus seven hardware milestone lines, written to `ConOut` and `0xB8000` before the OS loader | `build.yml` greps all five `.efi` files for the banner strings (project name, Ko-fi URL, copyright holder, ASCII or UTF-16LE); `hw/release/README.md` "Identity banner, splash and support page"; the **rendering** and the milestone block have no assertion and no committed capture from the board | none | core2_penryn_t9600 (string gate); board: not captured | partially proved - the strings are gated at build time; the on-screen banner and milestones are not |
| **D1** SSE4.1 emulation | the 49-mnemonic SSE4.1 set on parts that lack it; every operand form has a KAT vector | boot KAT (`hw/emu/EmulatorKATSse41.h`, 1,048 oracle rows replayed before `VMXON`) on core2_penryn_t9600 and core2_duo_merom_t7700; required `rig.yml` `boot` (269/0, floor 265) and `boot-merom` (the 65 nm model has no SSE4.1, so the `#UD` trap->emulate->resume path runs); guest self-test in VMX non-root; `tools/kat_form_coverage.py` in `verify.yml`.  Board: the KAT ran and caught `XSAVE_LEGACY_FDP` (`V60`); the guest path is not captured | synthetic CI launcher; Linux 6.10.14 (Penryn guest: SSE4.1 is native there); board: KAT only | core2_penryn_t9600; core2_duo_merom_t7700 | proved in Bochs |
| **D2** SSE4.2 / CRC32 emulation | PCMPESTRI/M, PCMPISTRI/M, PCMPGTQ, PCMPEQQ, CRC32 r8/r16/r32/r64 forms | boot KAT (`hw/emu/EmulatorKAT.c` labels `CRC32_*`, `PCMP*`, `PCMPXSTR*`; 1,049-row PCMPxSTRx table); guest self-test; SVM guest reads `SSE4.2=0` and gets `popcnt=13`/`crc32c=0x92A950E4` from the emulator (`docs/logs/svm-k8-osap-proof-com1.txt`); Merom arm | synthetic CI launcher; Linux 6.10.14; board: not captured | core2_penryn_t9600; core2_duo_merom_t7700; turion64_tyler | proved in Bochs |
| **D3** POPCNT emulation | POPCNT r16/r32/r64, register and memory, FS/GS, `67`, repeated REX/F3, every accepted and every `#UD` form | dedicated 17-row per-encoding KAT table (`hw/emu/EmulatorKATPopcnt.h`, `docs/EMULATED_POPCNT.md`); KAT `POPCNT_ENCODINGS` + 12 POPCNT tests; SVM M2/guest proof `popcnt(0x12345678)=13`; Merom arm | synthetic CI launcher; Linux 6.10.14; turion64_tyler | core2_penryn_t9600; core2_duo_merom_t7700; turion64_tyler | proved in Bochs |
| **D4** XSAVE/OSXSAVE emulation | XSAVE/XRSTOR/XSAVEOPT/XGETBV/XSETBV, XCR0 `0x3`, 576-byte area, `#GP` for components 2..63; OSXSAVE follows guest CR4 | the XSAVE/XRSTOR/XGETBV/XSETBV/XSAVEOPT KAT labels (`XSAVE_*`, `XRSTOR_*`, `XGETBV_*`, `XSETBV_*`, `XSAVEOPT*`), including the `XSAVE_LEGACY_FDP` row fixed after the board found an invalid vector (`V60`); guest self-test; Merom arm | synthetic CI launcher; board: KAT | core2_penryn_t9600; core2_duo_merom_t7700 | proved in Bochs |
| **D5** boot KAT gate | the battery runs before any `VMXON`/AP bring-up; one mismatch refuses the launch (no warn-and-continue); 265 `KAT_PASS` sites -> 269 runtime labels | required `rig.yml` `boot` and `boot-merom` assert `0 failed` and `N >= 265`; `verify.yml` `kat_registration`, `kat_row_counts`, `kat_form_coverage`; `kat-profiles` compares prod vs diag labels.  Board: the published image's KAT refused 1 of 174 (`XSAVE_LEGACY_FDP`), recorded in `V60`; the fixed 269 battery has **not** re-run on the board | synthetic CI launcher; board: gate refusal recorded | core2_penryn_t9600; core2_duo_merom_t7700; board: P5G41T-M LX / E7500 | partially proved - the gate's refusal ran on the board; the current battery has not |
| **D6** CPUID overlay - advertised set | SSE4.1/4.2/POPCNT/XSAVE set; OSXSAVE derived; max basic leaf raised to `0x0D`; leaf `0x0B` topology and `0x0D` synthesized | guest word measured through a real VM exit in `boot`/`boot-merom`/`boot-linux-2cpu` (`SSE42HV-BOOTMENU: diag cpuid1 ecx=`; `guest CPUID.1H:ECX=0x...`); CPUID KATs (`CPUID_LEAF_0B`, `CPUID_LEAF_0D`, `CPUID_XSAVE_OSXSAVE`, `CPUID_MAXPHYADDR`, `CPUID_TOPOLOGY_SHIFT`); Linux guest sees 2 CPUs and boots.  Board: host word `0x0408E3BD` recorded, guest word **†** | synthetic CI launcher; Linux 6.10.14; board: host word recorded, guest word † | core2_penryn_t9600; core2_duo_merom_t7700; board P5G41T-M LX | partially proved - guest word in Bochs; on the board only the host word is recorded |
| **D7** CPUID overlay - hidden set and four-state policy | VMX, PDCM/leaf `0A`, PCID, TSC_DEADLINE, x2APIC (shipped), AVX/AVX-512, AES-NI, PCLMULQDQ, MOVBE, RDRAND, RDSEED, leaf `0C`/out-of-range, hypervisor leaf = 0; each with a tier and a reversal condition | `hw/cpuid/Cpuid.c`; `[D]` prints host vs guest vs policy; `docs/CAPABILITIES.md` "The hides, and why"; tier-2 instructions have KATs (`AES*`, `PCLMULQDQ*`, `MOVBE*`, `RDRAND*`); guest CPUID observed in CI.  The **policy itself** has no runtime assertion beyond the guest word; the board word is consistent | synthetic CI launcher; Linux 6.10.14 | core2_penryn_t9600; core2_duo_merom_t7700 | proved in Bochs |
| **D8** VT-x launch (`VMXON`, `VMLAUNCH`, deferred at `ExitBootServices`) | driver entry runs KAT/CPU gate/VMXON/MADT/S3 policy; the BSP stays native until the selected loader's `ExitBootServices`, where a wrapper `VMLAUNCH`es the guest | required `rig.yml` `boot` (KAT, `initialising VMX`, `launching BSP guest (VMLAUNCH, deferred)`, guest CPUID vendor, no crash), `boot-merom`, `bootmenu-pcivga`, `bootmenu-gpt`, `bootmenu-gate`; release `probe` arms; Linux 2-CPU and WinPE arms.  Board: the driver ran and the launch is **†** (reached the Windows logo, then hung) | synthetic CI launcher; Linux 6.10.14; WinPE; board † | core2_penryn_t9600; core2_duo_merom_t7700; board P5G41T-M LX | partially proved - full mechanism in Bochs; the board launch is board-observed only |
| **D9** SVM launch (`VMRUN`) | AMD-V install, identity map, relocated deferred launch, `VMRUN` at `ExitBootServices`, M1/M2/M3 markers | required `rig.yml` `boot-amd` on turion64_tyler (3 vCPU): `the SVM backend is INSTALLED`, `SVM: deferred launch ARMED`, `SVM identity map: PASS`, `SVM: ExitBootServices handoff`, `SVM M3: payload CPUID.40000000H reached - launch exits=...`, `[AP-PARKED]`; **required `boot-linux-amd` launches the pinned Linux 6.10.14 payload on turion64_tyler**: `SVM identity map: PASS ... cpuid=1 hlt=1 other=0`, `SVM: ExitBootServices handoff`, `SVM: launch guest's first #VMEXIT code=0x72`, the loader's boot_params/e820 handoff and the jump to the kernel entry, where **Linux 6.10.14 itself now boots** (version banner, e820/memblock, the firmware ACPI tables, PCI, the 8250 console, `i8042`) to t=2.10 s after the `SVM: VMRUN PDPTR check failed` defect was diagnosed and fixed (`VMCB.Save.Efer` is now the authority for the guest's EFER; `docs/CI.md`).  The boot reaches user mode and prints `GUEST: DONE` (the post-`Run /init` double fault was the guest's first `syscall` with zero STAR/LSTAR, not a Bochs TR/FS/GS gap; the MSRs are now written through - `docs/CI.md`, "The AMD-V real-OS arms"), the OS brings its own AP up (`smp: Brought up 1 node, 2 CPUs`, `GUEST: online=[0-1]`) and the S3 arm completes the S3 cycle (D16); both required AMD arms pass their assertions on their own captures.  The WinPE AMD-V cell's identity-map PDPT defect is fixed in the worktree, CI pending (`docs/SVM_IDENTITY_MAP_PDPT.md`); local logs `svm-k8-*`; `svm-profiles.yml` proves exactly 8 SVM instructions are compiled in | synthetic CI launcher; **Linux 6.10.14** | turion64_tyler (K8 rev G) | real OS in Bochs - required `boot-linux-amd`; no board |
| **D10** SVM `VV` cascade (scan -> cache -> capture -> pin) | four tiers resolve the AP's STARTUP vector: scan the guest's page table, cache the result, capture the sender's ICR write on one exit, pin (leave the AP parked) as fail-closed | local Bochs proofs with test-only `CI_LAUNCHER_VV_CASCADE` modes 1..4 and committed logs `docs/logs/svm-ap-cascade-scan.txt`, `-cache`, `-pin`, `-linux`; the CI `boot-amd` arm exercises scan+cache on 3 vCPUs (`[AP-VV] source=Scan`, `source=Cache`, `[AP-VV-DB] keep` - the NMI intercept stays armed).  Capture and pin are local-only; no board | synthetic CI launcher; no OS | turion64_tyler | proved in Bochs |
| **D11** runtime vendor selection (one image, both backends) | one firmware; `ShouldRunHere()` selects GenuineIntel -> VT-x, AuthenticAMD -> SVM, otherwise a named refusal; each backend refuses if entered unselected | required `rig.yml` `boot-amd` boots **one** `OVMF-ci-amd.fd` on `core2_penryn_t9600` (SELECTED=VMX, `SVM-entry-calls=0`, no SVM line), `turion64_tyler` (SELECTED=SVM, `VMX-entry-calls=0`, no `initialising VMX`/`VMLAUNCH`) and `p4_prescott_celeron_336` (`CPUID.1H:ECX.VMX=0` refusal, no launch); **required `boot-linux-amd` boots ONE `OVMF-ci-linuxlegacy.fd` on both models with the same OS payload** (VT-x control: 2 CPUs online; AMD: SELECTED=SVM, no VMX line, the Linux loader and kernel running); committed logs `docs/logs/two-model-*.txt`; `svm-profiles.yml` on the compile side | synthetic CI launcher; **Linux 6.10.14** | core2_penryn_t9600; turion64_tyler; p4_prescott_celeron_336 | real OS in Bochs |
| **D12** APs under VT-x (park + OS bring-up) | APs are virtualized at driver entry; the OS's own INIT-SIPI-SIPI bring-up runs through the SIPI emulation; the BSP guest is launched at EBS | required `boot-linux-2cpu` (real Linux: `smp: Brought up 1 node, 2 CPUs`, guest `online=[0-1]`) and `boot`/`boot-merom`; WinPE KD sample: `KeNumberProcessors=2`, `KeActiveProcessors bitmap0=0x3`, CPU1 clock-interrupt count 28121 (`docs/V40_CPU1_ONLINE.md` section 5.3); local `vtx-2cpu-apwake-fixed-*.txt`; `svm-k8-osap-vtx-2cpu-*.txt` control | Linux 6.10.14; WinPE 25H2; synthetic CI launcher | core2_penryn_t9600; core2_duo_merom_t7700 | proved in Bochs |
| **D13** APs under SVM (park, re-park, start, invariant) | INIT intercept parks each AP in a stub below 1 MiB; the launch advertises the virtualized CPU set; the OS's SIPI starts a parked AP as a VMRUN guest at the guest's own vector (the stub hands the AP to the VMM's 64-bit host loop after the INIT); a later INIT re-parks it; S3 re-parks every AP | required `boot-amd` requires `[AP-PARKED]`; **required `boot-linux-amd` shows the OS-started AP: `[AP-PARKED]`, `[AP-INIT-REPARK]`, `[AP-RUN]`, `[AP-START]`, `smp: Brought up 1 node, 2 CPUs`, `GUEST: online=[0-1]`**; local logs `svm-k8-phase-a-park-*`, `svm-ap-park-placement-*`, `svm-k8-osap-cpupin-*`, `svm-k8-m3-2cpu-*`; invariant `guest_visible_cpus <= virtualized_cpus`, launch refused if unprovable.  No board | synthetic CI launcher; **Linux 6.10.14** | turion64_tyler | proved in Bochs |
| **D14** multi-CPU guest set and OS-started APs under SVM (`guest_visible_cpus <= virtualized_cpus`) | the SVM launch advertises exactly the CPUs it pre-staged: the MADT keeps the BSP and every pre-staged AP enabled, disables any other processor entry, repairs the checksum, and refuses unless the enabled count equals the virtualized set.  The OS's own INIT-SIPI-SIPI then starts each AP: the INIT is `#VMEXIT(0x63)`, the VV cascade resolves the SIPI vector, and the AP is `VMRUN` as a guest at `VV << 12` with the architectural INIT reset state (`hw/svm/SvmAp.c`, `docs/SVM_AP_START.md`).  A machine where the AP path cannot be armed falls back to the one-CPU pin (BSP only), which stays the fail-closed answer | **`boot-linux-amd` (required, turion64_tyler, 2 vCPUs), local reproduction: `SVM: guest CPU pin - MADT enabled=2 of 2 virtualized CPU(s)`, `SVM AP invariant: launch allowed - guest_visible=2`, `[AP-PARKED]`, `[AP-VV] source=Scan vv=0x97`, `[AP-START] ... csbase=0x97000`, `[AP-VECTOR]` = Linux's `trampoline_start` bytes, 16 recorded `[AP-EXIT]`s, the kernel's own `smp: Brought up 1 node, 2 CPUs`, guest `GUEST: cpuinfo processors=2`, `GUEST: online=[0-1]`, `GUEST: SMP-OK`, `GUEST: DONE`**; the fallback and the one-CPU pin remain proved by the local `svm-k8-osap-cpupin-1cpu-com2.txt` / `...-2cpu-com2.txt` / `svm-k8-osap-proof-com1.txt` logs and by every earlier `boot-linux-amd` run.  The two defects this arm found are named in `docs/SVM_AP_START.md` section 3 (`MSR_IA32_APICBASE.BSP` dropped from the guest view -> Linux's "crash kernel, limiting to one CPU"; and the start VMCB's INIT intercept, which must be clear on the entry that consumes the pending INIT) | synthetic CI launcher; **Linux 6.10.14** | turion64_tyler | **real OS in Bochs: 2 CPUs, the OS starts its own AP under SVM** |
| **D15** S3 on VT-x (suspend + resume, APs, both resume chains) | FACS waking-vector hook (stub in FACS+0x0C, X_FWV zeroed, both raw values stashed), AP park, VMX rebuild, PI boot-script dispatch and legacy FACS wake chain; unconditional arm | **required** `rig.yml` `boot-ovmf-s3` (two dedicated firmwares, 2 vCPU): asserts the SLP_EN exit is trapped and not resumed, every AP parked/re-parked, the platform reset, VMX rebuilt, guest entered at its own stashed vector under VMX; evidence `docs/S3_VTX_AP_RESUME.md`, `docs/logs/s3-vtx-legacy-measured.txt`, `s3-vtx-pi-measured.txt`; required since 2026-12-11.  No board, no real OS | synthetic 2-vCPU S3 launcher; WinPE 25H2 (2 vCPU, 2026-12-13) arms the policy and parks the AP but **refuses S3 itself** (`powercfg /a`: "Windows Preinstallation Environment does not support this standby state"), so the Windows FACS waking vector stays unmeasured - `docs/WINPE_S3.md`.  Since 2026-12-16 the two required ramdisk WinPE S3 cells (VT-x and AMD-V) run the device-gated virtio-gpu ladder and gate its guest journal (`VGPU-LADDER-START`, `VGPU-BEFORE-SLEEP`, `VGPU-AFTER-SLEEP rc=0`, `VGPU-LADDER-DONE`, `=== powercfg /a ===`); under a WIM boot the guest still refuses S3, so those cells are ladder evidence.  Since 2026-12-20 the two required **flat** (`winpe off`) WinPE cells - VT-x (`23d23d4`) and AMD-V (`d24a76c` wake selector, `10b8e22` host NMI gate on resume) - complete a real `SLP_EN` + S3 resume in WinPE on both back-ends (`VGPU-AFTER-SLEEP rc=0`, `VGPU-LADDER-DONE`, `WINPE ASSERTION: PASS`; `docs/WINPE_VGPU_S3.md` sections 3.20, 3.21) | core2_penryn_t9600 + OVMF | proved in Bochs |
| **D16** S3 on SVM (suspend + resume, APs) | package-reset model: FACS hook, `VM_CR`/`EFER.SVME`/`VM_HSAVE_PA` rebuild, BSP VMCB at the stashed vector, AP re-park, `VV` cache invalidated, invariant re-checked | local Bochs: `docs/logs/s3-svm-ap-resume-bochs.txt`, `-com1.txt`, `-com2.txt`, `docs/logs/S3_SVM_AP_MEASURED.md`, `docs/S3_SVM_AP_RESUME.md` section 4.  `boot-linux-s3` now completes the **whole** PI resume (the real Linux guest takes OVMF's 16-bit FACS transfer and resumes, `S3INIT: WAKE-OK`, and the firmware's own relocated AP loop is parked for the OS so its INIT-SIPI-SIPI brings CPU1 back, `S3-OK cpu1_online=1`); the arm is **required** since that fix (`docs/S3_PI_16BIT_TRANSFER.md` sections 7.5 and 7.8).  The AMD-V **PI** path is a named limitation, not a regression (L2 below): `SvmCr0RejectLongModePe` refuses the transfer's `PE 1->0` write, and the AMD S3 arm uses the legacy chain.  The AMD arm (`boot-linux-amd-s3`, required) is now a **two-CPU** OS S3 cycle: the OS brings its AP up under SVM, suspends, the package resets, the wake entry re-parks the AP with `SvmApBuildParkVmcb()` (the builder the cold boot used - a started AP's VMCB holds the OS-start state, and patching it left the stub's handshake unrun: measured `[AP-S3-REPARK]` -> `[AP-S3-TIMEOUT]`, `0/1 AP(s)`), then the resumed OS brings its own AP back under SVM (`[AP-START]` after the resume): `SVM: AP re-park: 1/1 AP(s) back under SVM after the reset (0 failure(s))`, `S3-SVM: invariant holds - guest_visible_cpus=2`, `VMRUN -> guest at CS:IP 971D:0000`, `CPU1 is up`, `S3INIT: WAKE-OK`, `GUEST: S3-OK cpu1_online=1 online=[0-1]` (local reproduction, 2 vCPUs, `guest-s3.bin`; `docs/SVM_AP_START.md` section 5).  The ramdisk WinPE S3 / AMD-V cell (required from 2026-12-16) runs the ladder; the **flat** (`winpe off`) AMD-V cell (required since 2026-12-20) completes the real Windows S3 cycle in WinPE (wake-VMCB selector `d24a76c`, host NMI gate on resume `10b8e22`; `docs/WINPE_VGPU_S3.md` section 3.21).  Its first gated run (**49913034330**) was red at stages 4-5 (history: `docs/SVM_IDENTITY_MAP_PDPT.md`).  No board | synthetic S3 launcher; real Linux 6.10.14 (both OS arms); WinPE ladder only | turion64_tyler; core2_penryn_t9600 | proved in Bochs |
| **D17** HLT: resume after interrupt (SVM) and the VT-x/VM86 HLT policy | a guest `HLT` is an idle, not a stop: the intercept is dropped, the guest halts natively until an interrupt and resumes at the next instruction; the VM86 thunk's `HLT` with `IF=0`/`VIF=0` is retired | SVM: local Bochs `docs/logs/svm-hlt-resume-com1/2.txt`, `docs/SVM_HLT_RESUME.md` (6 HLTs, `ticks>=1` read immediately after each HLT, guest still running); VT-x/VM86: KAT `KAT: VM86 HLT policy: PASS (12/12)` in the driver log (`docs/logs/two-model-penryn-com2.txt`).  No CI arm for the SVM run, no board | synthetic CI launcher | turion64_tyler; core2_penryn_t9600 | proved in Bochs |
| **D18** MSR virtualization / policy | pass-through of the Wolfdale MSRs; trap and emulate absent/newer ones; shadow EFER/PAT/APIC_BASE/MCG; absent MSR -> `#GP(0)`; MTRR/PERF pass-through documented as a host exposure | KAT `MSR_CORE2_PASSTHROUGH`, `MSR_DEVIATION_ALLOWLIST`, `MSR_WRITE_BITMAP`; real Linux 6.10.14 and WinPE boot under the hypervisor (they program EFER/STAR/LSTAR/APIC_BASE); x2APIC MSR path is opt-in | synthetic CI launcher; Linux 6.10.14; WinPE | core2_penryn_t9600; core2_duo_merom_t7700 | proved in Bochs |
| **D19** xAPIC and INIT/SIPI emulation | the guest drives the real `0xFEE00000` LAPIC; INIT/SIPI exits are caught on the receiving CPU, the AP trampoline runs in software, then the AP is launched under VMX | required `boot-linux-2cpu` (2 CPUs online), WinPE 2-CPU; KAT `APIC_SELF_IPI_DECODE`, `APIC_SELF_IPI_ROUTES`, `SIPI_VECTOR_RANGE`, `SIPI_VM86_GP_INTERCEPT`; local logs `vtx-2cpu-apwake-fixed-*.txt` | Linux 6.10.14; WinPE 25H2; synthetic CI launcher | core2_penryn_t9600 | proved in Bochs |
| **D20** x2APIC opt-in profile | `PcdSse42HvForceX2ApicPlatform=TRUE` (the `x2` build profile): MSRs `0x800`-`0x8FF` trapped/forwarded, ICR writes intercepted, MADT type-9 rewrite | `boot-linux-x2apic` is **EXPERIMENTAL** (`continue-on-error: true`), guest boot unverified; local rigs report green (`v40r_x2`, `v57d_x2b` reach `/init` with the x2 profile); `hw/cpuid/MadtX2Apic.c`; no required gate | Linux 6.10.14 (x2 profile) | core2_penryn_t9600 + OVMF | partially proved - local/experimental Bochs only; not a required gate |
| **D21** MADT rewriting / CPU set | truncates or trims the processor list to the virtualized CPUs; x2APIC profile converts/drops type-0/4/5 and emits type-9; SVM enables exactly the pre-staged set (BSP + every staged AP) and disables anything else, repairing the checksum | Linux 2-CPU arm sees `madt type9=0 type0=0` (xAPIC); **SVM launch: `MADT enabled=2 of 2 virtualized CPU(s) ... disabled 0 entr(ies)` and a guest-visible MADT with two enabled type-0 entries (APIC IDs 0 and 1, valid checksum), dumped from guest physical memory at 0x3FB7A000**; the one-CPU fallback logs (D14); x2 profile local; `hw/cpuid/MadtX2Apic.c` and S3 docs | Linux 6.10.14; synthetic CI launcher | core2_penryn_t9600; turion64_tyler | proved in Bochs |
| **D22** shadow paging / `PG=0` illusion | keeps real `PG=1`, switches to an identity PML4, reports `PG=0`/`PAE=0`/`LME=0` through the shadows, commits the deferred CR3 on the guest's `PG=1` | KATs `CR3_VALUE_POLICY`, `VMX_PDPT_PREDICATE`, `CR0/CR4` masks, `EFER fallback`; the Windows 25H2 boot manager's unpaged thunk and the DUET/CSM paths clear paging and complete; required boot/Linux/WinPE arms | WinPE; synthetic CI launcher; none | core2_penryn_t9600 | proved in Bochs |
| **D23** VM86 / CSM firmware thunks (PCI VGA) | once launched, code that clears `CR0.PE` runs as a VM86 guest; with `PcdSse42HvThunkNestedPm` a thunk may enter 32-bit protected mode with paging off and return; a thunk that enables paging is refused with POST `0xE4` | required `bootmenu-pcivga` boots the release image with `slot1=pcivga`, the topology that makes DUET's `BiosVideoThunkDxe` call the VGA BIOS `INT 10h` through `AsmThunk16`; patch 0007 fixes the uninitialised `EFLAGS` that triple-faulted; local `hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md`, `Sse42Hv_THUNK_NESTED_PM.md` | none | core2_penryn_t9600 + SeaBIOS/DUET | proved in CI only |
| **D24** ACPI sleep classifier (S3/S5) and S5 forward | `Sse42HvAcpiClassifySleepWrite`: learned `\_S3`/`\_S5` SLP_TYP, armed/trusted rules, S3 trap-and-park, unknown-on-armed refusal, S5 forwarded (power loss -> cold boot) | KAT `SLEEP_IO_FORMS` (all widths/ports, high-byte, PM1b, untrusted, S5); S3 arms exercise the S3 branch.  **No guest is run to S5**; the WinPE arm's guest wrote `SLP_TYP=0` and the run ended there, not a tested shutdown; no board | synthetic S3 launcher; Linux S3 (experimental) | core2_penryn_t9600; turion64_tyler | partially proved - the classifier and the S3 branch are proved; a guest-driven S5 has no arm |
| **D25** shutdown / triple-fault intercept | `SVM_INTERCEPT_SHUTDOWN` and the VMX SHUTDOWN exit keep a guest triple fault from resetting the host; the refusal path reports it | constants and comments in `hw/svm/Svm.h`/`Svm.c`, `docs/SVM_DESIGN.md` (the intercept is set in every launch VMCB); **no test injects a guest triple fault or asserts the SHUTDOWN exit**; no log | none | turion64_tyler (compiled only) | not tested |
| **D26** CPU-gate refusals and fail-stop | named refusals by CPU/firmware, no half-launch; a failed deferred launch tears down launched APs and POST-halts `0xE3`; `PcdSse42HvTestForceRefuse` injects the deferred gate | `bootmenu-gate` uses `PcdSse42HvCpuGateFault=1` and asserts the refusal + refusal record (one of the four fault values); `README.md` section 8 "CPU-gate fault injection (1..4)" and "Deferred-gate failtest" are **local** Bochs rows; `p4_prescott_celeron_336` arm proves the no-backend refusal | synthetic CI launcher; none | core2_penryn_t9600; p4_prescott_celeron_336 | partially proved - fault=1 in CI, 1..4 and the fail-stop locally |
| **D27** TSC calibration | boot-time ticks/ms from the ACPI PM timer (FADT `PM_TMR_BLK`), fallback CPUID.15H/16H then 3.2 GHz; rejects out-of-band values; publishes into the relocated runtime image | KAT `TSC_CALIBRATION`; the rig keeps the conservative constant (the virtual TSC is rejected by the 0.5-5 GHz band); logs the path in the driver log (`README.md` section 8); required boot arms | synthetic CI launcher; Linux; WinPE | core2_penryn_t9600 | proved in Bochs |
| **D28** platform tables preserved (SMBIOS, ACPI DSDT/SSDT, MCFG/IOMMU surface, PCI enumeration) | the driver must not remove what the machine had: SMBIOS, ACPI tables, the PCI device set; it only edits MADT/`\_S3` where required | indirectly: Linux and WinPE boot, `bootmenu-pcivga` PCI topology, `docs/PCI_USB_ENUMERATION.md` ICH7 evidence; **no dedicated assertion** compares SMBIOS/DSDT/SSDT before and after the driver; no board | Linux 6.10.14; WinPE; none | core2_penryn_t9600 | partially proved - implied by OS boots and PCI enumeration, not directly asserted |
| **D29** BIOS ROM analyser (four families) | `hw/bios/vtx_rom_analyse.c`: AMI AMIBIOS8, Award 6.00PG item record, Award record-offset route, Phoenix/TrustedCore; derives one CMOS byte/bit/mask + checksum records or refuses by name; read-only | `verify.yml` `bios-vtx-analyser` (synthetic fixtures, refusals, LH5 differential, read-ladder mock) and `vtx-enable-flow` host test; corpus acceptance 1,287 Intel images (1,228 answer) and 33/34 AMD ROMs, `docs/VTX_ROM_CORPUS_VALIDATION.md`; TrustedCore refuses `REFUSED_TC_GATE_NOT_VM_CR`.  Never run against a live setup menu, CMOS dump or `rdmsr` on a board | host tool; none | host x86-64; none | proved in CI only |
| **D30** SPI flash reader (rungs 0-3) | `VtxReadRom()`: memory alias, ICH7, AMD SB, nVidia MCP; read-only, marker-validated, refuses by name | required `rig.yml` `boot-spi` (two arms): the emulated ICH7 controller returns the exact ROM bytes and refuses PAGE PROGRAM; the unmodified reader reaches rung 1 against a synthetic 1 MiB AMI flash and its dump is byte-identical; rungs 2/3 are local/`verify.yml` mocks (`docs/SPI_ROM_BACKENDS.md` section 5).  No real flash read | none | core2_penryn_t9600 + Bochs ICH7 model | proved in Bochs |
| **S1** storage: the BIOS INT13 path | `DuetPkg/Int13BlockIoDxe`: the BIOS's INT 13h drives become `BlockIo`, read **and write** (`AH=43h`, CHS fallback, reset after write); unmatched USB/legacy drives stay exposed | required `bootmenu-gpt` phases boot the image as an ATA disk and as an OHCI USB disk and require the menu + driver; Arm 14 requires `INT13: DEDUP ... native BlockIo wins`; release `probe` `usb-release`/`ata-release`.  Board: the INT13 driver published a drive and the FAT32 volume was read - **recorded board result** (`docs/INT13_BOARD_PROBE.md` section 2) | none; board | core2_penryn_t9600 + SeaBIOS; board P5G41T-M LX | proved on hardware |
| **S2** storage: native ATA / SCSI | the unified DUET volume carries `AtaAtapiPassThru -> AtaBus -> ScsiBus -> ScsiDisk`; the installer writes through it; the dedup rule makes it own a matched medium | required `bootmenu-gpt` install arm selects `PciRoot(0x0)/Pci(0x1,0x1)/Ata(Secondary,Master,0x0)` (native `ScsiDisk`, not `VenHw`), writes/reads back/re-scans `healthy`; installed disk boots; `docs/CI.md` 2026-12-11 status; `hw/duet/README.md` "The installer picks the native path" | none | core2_penryn_t9600 + SeaBIOS | proved in Bochs |
| **S3** storage: NVMe | `NvmExpressDxe` is in the FV; patch **0017** adds a small Bochs NVMe 1.3 model (one PCI function, admin + two I/O queue pairs, one 512-byte namespace backed by an image file, no MSI) | `hw/bochs/nvme/run-nvme.ps1` boots the DUET chain with the model attached: the driver binds (`Identify Controller`, `Identify Namespace`, `Create I/O CQ/SQ`), the namespace enumerates as `PciRoot(0x0)/Pci(0x4,0x0)/NVMe(0x1,...)`, the install autotest writes stage 1 and one ESP file through it and reads back `verified=1`, and the host re-reads the backing image (stage 1 `ours`, the rewritten ESP file's SHA256 equals the source).  Without `BX_NVME=1` the same arm sees no GPT disk (`autotest no installable disk`) - the must-fail.  **A model, not a controller**: polling only, no MSI/MSI-X, one namespace, two queues, no async events/log pages/resets/SGL/metadata, and the arm runs on Bochs' rombios because SeaBIOS 1.16's own NVMe INT13h path conflicts with the DUET driver; no board | `nvme-rig` (manual, `hw/bochs/nvme/README.md`) | core2_penryn_t9600 + Bochs rombios | proved in Bochs only |
| **S4** storage: USB mass storage (native stack) | `UsbMassStorageDxe` over UHCI/EHCI/OHCI; depex-gated on the native-USB policy; publishes `BlockIo`, `DiskIo`, then partition/FAT; no-media LUN must publish a sane `BlockSize` | local Bochs test-only builds: claim-only arm over a READ CAPACITY(16) no-media fixture -> `blk04 512B last=0 ... mp=0 dio=1`, `read: No Media`; media arm -> `blk04/05`, `FAT32 "USBTARGET" 100MiB`, 104,857,600 B (`hw/duet/README.md`; `docs/out/USBMASS_BLOCKSIZE_AB.md`).  Board: block devices appeared, no file system (recorded) | none | core2_penryn_t9600 + SeaBIOS (test-only FV); board partial | proved in Bochs |
| **S5** GPT/ESP legacy boot chain (stage 1 + ESP VBR) | 446-byte stage 1 in the protective MBR walks the GPT to the ESP and far-jumps to its VBR; the VBR is DUET `bs32` + this ESP's BPB with `BPB_HiddSec`; then `\EFILDR20` -> DUET -> menu | required `bootmenu-gpt` phase0 arms: GPT/FAT32 ESP boots the whole chain with no stick, over ATA **and** OHCI USB, requiring `begin` + `driver ACTIVE - KAT passed`; structural `mkgptdisk.py --verify`; `hw/install/README.md` measured matrix (`gpt-ata`, `gpt-usb`).  No board | none | core2_penryn_t9600 + SeaBIOS | proved in CI only |
| **S6** the release image (layout, compressed assets, publishing) | 257.5 MiB raw image: MBR + active FAT32 partition, `\EFILDR20`, `\EFIVAR.BIN`, `\Sse42HvDxe.efi`, `\EFI\BOOT\BOOTX64.EFI`; `.img`, `.sha256`, `.zip`, `.xz` with their own hashes; nine assets | `.github/workflows/release.yml` (triggered by `workflow_run` of verify/build/rig; refuses unless all three green for the same commit): builds from source, `verify_bootusb.py`, probes USB and ATA, decompresses both archives and compares hashes, publishes and reads the release back; `rig.yml` `bootmenu-*` boot the release candidate; `docs/CI.md`, `hw/release/README.md`.  Board: the published image ran (reached the Windows logo) - **†** | none; board † | core2_penryn_t9600 + SeaBIOS/OHCI USB; board P5G41T-M LX (†) | proved in CI only |
| **S7** the `\EFIVAR.BIN` loader / NV store in the image | the VBR loads `\EFILDR20` only after it has seen the NV-store entry; the image preallocates 16 KiB contiguous as 4 x 4 KiB clusters so the runtime flush's 8-entry chain works | `verify_bootusb.py` requires 16 KiB, contiguous, within the 8-cluster chain; `bootmenu-gpt` Arm 14 proves persistence across cold resets (`NVTEST: PROVEN`, `raw!=0`); `hw/duet/patches/0001`; `hw/release/README.md` | none | core2_penryn_t9600 + SeaBIOS | proved in CI only |
| **S8** DUET FV/loader pins and reproducibility | `hw/blobs/SHA256SUMS` pins `Efildr20`/`DUETEFIMAINFV.Fv`; the FV is rebuilt from the 13-patch series and must equal the committed blob; the loader is not byte-reproducible across paths (PE debug paths) | `build.yml` `duet-fv` (gating since run `47943729662`) rebuilds with Python 2.7 + MSVC 14.29 + NASM 3.02 and compares; `verify.yml` applies all 13 patches and runs `tools/fv_block_producers.py`; `bootmenu-pcivga` proves the booted image's `EFILDR20` equals the pin; `docs/INT13_BOARD_PROBE.md` section 1 records the LZMA decompression of the released loader to the committed FV | none | core2_penryn_t9600 + SeaBIOS | proved in CI only |
| **H1** USB hot-plug while the menu is up | attaching a device after boot and re-walking it | `[R]` is a connect-all + remount of **already enumerated** media, not a USB disconnect/connect; `docs/INSTALL_FLOW.md` section 2 and `docs/CI.md` say hot-plug is unmeasured on the board; `usbswap` swaps a backing file, not a device | none | none | not tested |
| **H2** a full Windows 11 installation | setup from Windows media onto a GPT disk and OOBE under the chain | furthest result is WinPE 25H2 user mode (`winpe.yml`; `docs/CI.md` "The Windows guest"); no setup, driver store, servicing stack or desktop; no board | WinPE 25H2 (not a full install) | core2_penryn_t9600 + OVMF; no board | not tested |
| **H3** a real Windows-created ESP (Windows setup / `MBR2GPT`) | install/repair on an ESP produced by Windows rather than by `mkgptdisk.py` | `hw/install/README.md` "What is measured, and what is not" lists it as **not measured**; the rig ESP is built by `mkgptdisk.py` from the same layout rules; no board | none | none | not tested |

**AMD-V real-OS status (2026-12-12).**  The required `boot-linux-amd` and
`boot-linux-amd-s3` arms (`rig.yml`) are the first real-OS runs on the AMD-V
backend.  The launch path runs a real Linux payload - install, identity-map
self-test, `VMRUN`, the loader's boot_params/e820 handoff and the kernel's own
instructions - and six real defects were found and fixed on the way
(`docs/CI.md`, "The AMD-V real-OS arms"): the missing emulator paging provider on
the deferred launch, `LMA = LME & CR0.PG` derivation on the EFER write, the
per-CPU VMCB/HSAVE block allocated as OS-reusable memory, a `SvmEnable()`
out-parameter that was left unwritten on refusal, the one-CPU initramfs that was
a UTF-16LE text file instead of a gzip stream, and the stop-unwind that read the
caller's stack after the guest had used it.

The `SVM: VMRUN PDPTR check failed` blocker that this paragraph used to record as
open is **diagnosed and fixed**: the guest's RDMSR of EFER was answered from a
stale software mirror (`0x0`) instead of the VMCB's architectural field
(`0x1D01`), so Linux's `rdmsr / bts SCE,NX / wrmsr` read-modify-write dropped LME
and wrote `0x801` back; the read now derives from `VMCB.Save.Efer`.  With that
fixed the kernel boots - version banner, e820/memblock, ACPI tables read from the
firmware, PCI, the 8250 console, `i8042` - and, after the initrd and HLT fixes,
**into user mode**: `Run /init as init process` at t=2.40 s.

**The remaining blocker was not the model's task-state path.**  The earlier
round attributed the post-`Run /init` double fault to Bochs' SVM not
saving/loading TR/FS/GS in `VMRUN`/`#VMEXIT`.  That is not the architecture:
`VMRUN`/`#VMEXIT` handle the ES/CS/SS/DS records plus GDTR/IDTR, EFER,
CR0/2/3/4, DR6/7, RFLAGS, RIP/RSP/RAX and CPL, while FS, GS, TR, LDTR,
KernelGsBase, STAR, LSTAR, CSTAR, SFMASK and SYSENTER_CS/ESP/EIP are the
VMSAVE/VMLOAD set (APM Vol. 2 section 15.5.2; KVM's `vmenter.S` does exactly
that vmload/vmrun/vmsave sequence).  Measured instead: the ring-3 -> ring-0
transition works, and the failure is the guest's first `syscall`, which landed
at CS=0:RIP=0 because STAR/LSTAR were still zero.  `hw/svm/Svm.c` now writes
those intercepted MSRs through to the live register (the VT-x backend's own
choice for the same MSRs), and the AMD guest reaches user mode and prints
`GUEST: DONE` (docs/CI.md, "The AMD-V real-OS arms").  The S3 arm completes
the full cycle: `/init` runs, the kernel prints `PM: suspend entry (deep)`,
writes `mem`, the SLP_EN trap fires, the package resets, the wake entry
rebuilds SVM and re-parks the AP, the guest resumes at its own vector
(`GUEST: S3-OK cpu1_online=1 online=[0-1]`) and brings its AP back under SVM
(`docs/CI.md`, "The AMD-V real-OS arms"; `SVM_AP_START.md` section 5).

Both required arms pass their assertions on their own captures (measured
locally on the firmware this branch builds), so the rows whose feature needs a
completed boot are upgraded exactly where the matrix rows above record the
completed evidence: D13/D14 (2 CPUs, the OS starts its own AP under SVM) and
D16 (the full S3 cycle).  What the row now includes: WinPE on AMD - the required
WinPE S3 / AMD-V cell (new 2026-12-16) **passes all five stages** in run
**50361762297** (2026-12-18): 2-CPU WinPE, console, marker
`...-AMD2-11247-26510`, `NPROC=2`, and the guest's own S3 ladder journal (five
markers then; nine markers for three cycles since 2026-12-21, and the flat
WinPE AMD-V cell passes three real resumes - `docs/WINPE_VGPU_S3.md` §3.22)
(`docs/SVM_IDENTITY_MAP_PDPT.md` §5: the provider-lifetime fix
`0bd941f` and the NMI-doorbell intercept fix `8c1df88`; the earlier kernel
triple fault, identity-map and CPUID-overlay defects were fixed before them).
The WinPE S3 / VT-x cell passes all five stages in the same run.  What is
**not** upgraded: the WinPE guest still refuses to sleep (`docs/WINPE_S3.md`,
`docs/WINPE_VGPU_S3.md`), so no Windows S3 resume is proved; and the board
column stays untouched - no AMD silicon exists.

**`[D]` is three pages.**  `MENU_DIAG_PAGE_ROWS` is 21 and `Pages` is
`(mDiagLineCount + 20) / 21`, so the number is derived from the line count and
not a constant - but on every build measured it is **3**.  The 2026-12-12
`bootmenu-features` `screens` arm logs `diag screen begin pages=3 lines=55` and
pages through all three; both stored 2026-12-08/10 test-only captures log
`diag-autotest PASS pages=3 lines=60` (the v4 build `lines=62`).  The content,
in order, is (1) the hypervisor verdict/refusal plus CPUID/MSR/policy, (2) the
virtualization NVRAM report, (3) `MEDIA` - `VOLDIAG`, per-driver counts,
`PciIo`, the `1d` mask and the `same=` rows, (4) the `BIOS INT13` live probe and
(5) `USB CONTROLLERS`.  Those five blocks are packed by the pager into three
pages; an earlier revision of this note called the result "five pages", which
was the block count mistaken for a page count.

## The Install answer, explicitly

**What `[A]` Install actually does.**

`A` is handled in `RunMenu()` (`Sse42HvBootMenu.c:12288`) and calls
`ShowInstall()` (line 9535).  That opens a **read-only scan** first:
`InstallScan()` walks every whole-disk `EFI_BLOCK_IO_PROTOCOL` device, reads
its MBR/GPT and its ESP, and classifies each disk (`healthy`,
`HYPERVISOR BYPASSED`, `ESP files differ`, `stage 1 missing`,
`ESP files missing`, `both missing`, `not installable`) with a reason.  The
screen is the install/verify/repair screen, not a one-key installer: `Up/Down`
selects, `V` verifies only (no writes), `I` opens the confirmation screen and
requires the typed word `INSTALL`, `U` requires `UNINSTALL`, `R` re-walks,
`Esc` returns to the menu.

On `I` + `INSTALL`, `InstallRunOperation()` (line 9499) calls `InstallApply()`
(`Sse42HvInstall.c`), which does, in order, **with every write read back and
compared**:

1. back up once into `\SSE42HV\backup\`: `sector0-33.bin` (17,408 B = the first
   34 sectors), `esp-vbr.bin` (512 B), and `files\<name>` for each file it will
   replace;
2. write **446 bytes** to LBA 0, bytes 0..445 (the stage-1 GPT walker), as a
   read-modify-write of the 512-byte sector; bytes 446..509 (partition table)
   and 510..511 (`0x55AA`) are preserved byte-for-byte and compared after the
   write;
3. write the ESP's boot sector (512 B): DUET's pinned `bs32` plus **this ESP's**
   BPB, with `BPB_HiddSec` forced to the ESP's `StartingLBA`;
4. write the four files on the ESP: `\EFILDR20`, `\EFIVAR.BIN` (created once,
   never rewritten), `\Sse42HvDxe.efi`, `\EFI\BOOT\BOOTX64.EFI` (identical ones
   are skipped, differing ones are replaced and re-read);
5. re-read the raw ESP root to require `EFILDR20` and `EFIVAR  BIN` inside the
   one-cluster window `bs32` scans;
6. re-scan the disk and require `healthy`.

It refuses rather than writing when the ESP is FAT16, the block size is not
512, the media is read-only, BitLocker is present, the table is hybrid/dynamic/
foreign, another boot manager occupies the MBR code area, there is no ESP, or
the root window is too small.  `U` (`InstallUninstall()`) restores the code
area, the ESP boot sector and the backed-up files.  `V` (`InstallVerifyOnly()`)
compares size **and digest** against the running stick.

**Is it tested?  Yes: the engine is a required CI arm, and the shipped keyboard
path is now driven end-to-end in Bochs by a local rig.**

| layer | evidence | status |
|---|---|---|
| install / verify / repair / uninstall **write path** | **required** CI `rig.yml` `bootmenu-gpt`: `-DSSE42HV_BOOTMENU_INSTALL_AUTOTEST=1`, `=2` and `=4` test-only builds call `InstallScan()`/`InstallApply()`/`InstallVerifyOnly()`/`InstallUninstall()` with no keyboard; `autotest install verified=1`; `mkgptdisk.py --verify --require installed` proves the 446-byte stage 1 and the VBR; installed disk boots; repair is a no-op; uninstall `--require absent`; FAT16 refused.  `docs/CI.md` "The GPT/ESP install arm"; `hw/install/README.md` measured matrix | **proved in CI only** (no OS, no board) |
| `[A]` screen, disk table, verdict column | committed 80x25 text-buffer captures of the **shipped** menu with `a` key injection: `docs/screenshots/install-disks-80x25.png`, `install-bypassed-80x25.png`, `verify-healthy-80x25.png` (`tools/capture_screens.py`, tags `install-disks`, `install-target`, `install-bypassed`, `verify-healthy`, at `23318bd`) | **proved in Bochs** (local capture; not CI) |
| `[I]` and `[U]` key handling and the typed `INSTALL` / `UNINSTALL` confirmation | `tools/install_operator_rig.py` boots the shipped menu (OVMF for the no-stage-1 input, then SeaBIOS on the installed disk) and injects real scancodes with Bochs patch `0003`: `[A]` -> `I` -> typed `INSTALL`; the raw disk image is parsed offline (stage 1 = the committed 446 B, the backup equals the 34 pre-run sectors, the VBR backup and the loader/driver/menu match; `\EFIVAR.BIN` is the live NV store and is checked by size); `[A]` -> `V` -> `healthy`; `[A]` -> `U` -> typed `UNINSTALL` -> stage 1 zeroes, original VBR; `[A]` -> `V` -> `stage 1 missing`; a wrong word -> refused, no write.  Committed log `docs/logs/install-operator-rig.txt` | **proved in Bochs** (local rig with a committed log; not a CI gate) |
| a real Windows ESP (`MBR2GPT` / Windows setup) | explicitly listed as not measured (`hw/install/README.md`, `README.md` section 8) | **not tested** |
| the target board | no board has ever run `[A]`; `README.md` section 8 "Not verified" | **not tested** |

So the honest answer is: **the Install feature is tested.**  The
install/verify/repair/uninstall engine is a required CI arm (Bochs/SeaBIOS,
test-only builds), and the shipped operator path - `[A]`, `[I]` + typed
`INSTALL`, `[V]`, `[U]` + typed `UNINSTALL`, and a wrong-word refusal - is now
driven by `tools/install_operator_rig.py`, which asserts the resulting disk
bytes rather than the key acceptance.  What remains untested is a real
Windows-created ESP and any board run; the code compiled into the shipped `[A]`
screen is the same code both paths exercise.

## The gaps, ordered by risk

**High - the product's core claim or a user's data/disk**

1. **H3 - Install on a real Windows ESP, and the board run.**  The operator
   confirmation path is now covered (B10) and the write engine is a required CI
   arm, but no real `MBR2GPT`/setup ESP and no board have been installed to.
   The key-loop defect class that used to reach users with the engine green is
   narrowed, not closed for those two inputs.
2. **D8 - VT-x launch and OS boot on the board.**  Full mechanism in Bochs;
   the board is † only (Windows logo, then hang).  The product's purpose is
   unproved on the machine it ships for.
3. **D15/D16 - S3 on silicon.**  The VT-x cycle is a required Bochs gate and
   the SVM cycle is Bochs-proved, but no board has suspended and resumed; a
   machine that cannot wake is a regression the project treats as serious.
4. **D6/D1-D4 - the emulator servicing a real guest on the board.**  The KAT
   gate ran on the board; the guest path is †.  The oracle answers are
   Bochs-pinned, not board-pinned.
5. **B22/B21 - the self-enable write paths.**  Intel's `IA32_FEATURE_CONTROL`
   write has a Bochs model (`BX_FEATURE_CONTROL=unlocked`) but **no rig uses
   it**; AMD's `VM_CR` write has no model that can produce the
   writable-but-disabled state (the SVM model only ever reports it zero).
   `docs/VTX_ENABLE_FLOW.md` cites a log that does not contain the line.
6. **B20 (on the board) / D29 - the NVRAM bit.**  The whole `[V]` flow is
   Bochs-green, but no board CMOS write and no live-ROM comparison exists; the
   analyser has never been checked against a real setup menu or `rdmsr`.
7. **B18/B19/S4 - native USB.**  Claim and enumeration are proved in Bochs
   with a test-only FV; the board produced block devices but no file system,
   and the recovery-after-reboot path has no test at all.  `[U]` is a one-way
   door with no runtime undo.
8. **D25 - shutdown/triple-fault intercept.**  Compiled into every launch VMCB,
   never exercised; a guest triple fault is the case it exists for.
9. **S3 (NVMe).**  The boot driver's bind/enumerate/read/write is proved in
   Bochs against the patch-0017 model.  A real NVMe controller (MSI/MSI-X,
   multiple namespaces, resets, async events, SGL/metadata, a real link) and
   the board remain untested; the model also runs on Bochs' rombios rather
   than SeaBIOS (see `hw/bochs/nvme/README.md`).
10. **D24 - a real S5 shutdown.**  The classifier KAT and the S3 branch are
    proved; no guest is driven to S5.

**Medium - a feature that is visible and could regress**

11. **B5/B6 - countdown.**  Expiry is exercised; the exact 10 s and the
    reset-by-any-key contract are untested.
12. **B12 - the shipped `[C]` key loop.**  Persistence is gated; the screen is
    captured from a proof build only.
13. **B11 - installer refusals other than FAT16.**  4Kn, BitLocker, hybrid,
    dynamic/foreign tables and foreign boot managers are code-only.
14. **B14/B15/B16/B17 - the `[D]` pages.**  Pages 1-3 are asserted; the
    USB-controller page has no test, and the board's `[D]` rendering is not
    captured.
15. **D20 - x2APIC.**  Experimental, no required gate; a regression would not
    fail CI.
16. **D26 - the CPU-gate fault matrix.**  One value in CI; the others local.
17. **D28 - preserved platform tables.**  Inferred from OS boots; no direct
    assertion on SMBIOS/DSDT/SSDT.
18. **B13 - the `[S]` support page.**  A rig script exists; nothing runs it and
    the only capture is pre-fix.
19. **B28 - the driver-entry banner and milestones.**  Build-time string greps
    only; the rendered banner and the board's own copy are not captured.

**Low - cosmetic or already documented as out of scope**

20. **B7/B8/B2/B23/B24/B25/B27** are proved in CI only: strong, but no
    committed artifact in the tree; a CI change could weaken them silently.
21. **H1 - USB hot-plug** and **H2 - a full Windows install** are out of scope
    and documented as such; they remain untested rather than "proved".
22. **B1/B25 screenshots** predate the v60 `[D]`/`[U]` key line (see
    "Contradictions").

## Named limitations (recorded, not fixed)

Two behaviours the S3 round's audit found and deliberately did **not** change.
Both were rows in the audit table of `docs/S3_PI_16BIT_TRANSFER.md` section 6;
they are repeated here as standing limitations so that neither is an
undiscovered risk and neither is mistaken for the S3 defect that was fixed.

| # | site | what it does today | why it is benign now | what would break, and the follow-up |
|---|---|---|---|---|
| **L1** (audit row 1) | `VmxEnterVm86RealMode` - the BSP firmware-BIOS thunk (`PcdSse42HvVm86RealModeThunks`) | Runs the thunk as a CPL-3 VM86 guest.  EDK2's `AsmThunk16._ToUserCode` clears `CR0.PE` and then executes `rdmsr`/`wrmsr`/`mov cr4` - **the same instruction shape** as OVMF's 16-bit FACS transfer - and in VM86 those `#GP` and the generic fallback **skips** them. | The skipped effect (EFER.LME/SCE and PAE clear) is not needed by a 16-bit BIOS call that returns to protected mode; the measured Windows path through Claro/SeaBIOS works and is the strongest Windows evidence in the tree (D23). | A thunk that **depended on the effect** of those writes would silently misbehave - the skip is invisible to it.  The ring-0 real-mode view built for the S3 transfer is the model that would fix it (once thunk segment loads are modelled).  Not changed here on purpose: it is not this task's path to disturb. |
| **L2** (audit row 7) | `SvmCr0RejectLongModePe` (AMD-V CR0 classifier) | **Refuses `PE 1 -> 0` while `EFER.LME=1`** by name.  That is exactly the write `AsmTransferControl` makes (`PE=0, LME=1`), so the **AMD-V PI S3 path cannot work today**. | Fail-closed, not silent: the classifier refuses and the caller is told.  The AMD-V S3 arm uses the **legacy** FACS wake chain (D16), which is measured and unaffected, so there is no regression. | An AMD-V PI S3 target (a UEFI/OVMF S3 stack on AMD-V) would need this classifier taught the same real-mode transition the VT-x ring-0 view models.  Follow-up if such a target ever matters; nothing in the shipped path hits it. |

## Hardware-only: what can only be closed on silicon

The board has **no serial port**, so every item below needs either a
photograph, a PCI/header serial card for COM1, or a PC with a serial port.  The
emulator cannot close any of them: its devices, firmware and reset behaviour
are models.

| row | why the emulator cannot close it | what the first board session needs |
|---|---|---|
| **D8** VT-x launch + a guest OS on the P5G41T-M LX | the board's firmware, chipset and real CPU are the target; Bochs + OVMF/SeaBIOS is not them | a boot of the published image to a real loader, a **COM2 capture** if a header/card is fitted, or a photo of the screen; the current high-water mark (Windows logo, then hang) is † |
| **D6/D1-D4** the guest CPUID word and emulated instructions in a real guest | Bochs pins the oracle, not silicon; the board's guest path was never captured | a guest that executes POPCNT/SSE4.2 (Linux or Windows) plus a **COM2 capture** of the driver's exit trace, or the `[D]` page photographed |
| **B21/B22/B20** the self-enable and NVRAM writes | no board CMOS/MSR write has been made; Bochs models FC/CMOS/NVRAM | a board boot with `[V]`, a CMOS dump before/after, `rdmsr(0x3A)` / `rdmsr(0xC0010114)`, and the next-boot report |
| **D15/D16** S3 suspend + resume, both backends | no real chipset FACS read, ACPI-NVS restore or firmware resume POST | a 2-CPU board S3 cycle with **COM2**, the FACS wake chain and, on AMD, `VM_CR`/`EFER.SVME` read back |
| **B18/B19/S4** native USB claim, filesystem, recovery | Bochs' USB BOT model stalls the deep rescan; the board's SMM ownership is real | `[U]` on the board with a stick, `[D]` before/after photos, a **reboot** to prove the BIOS path returns, and a real filesystem mount |
| **S1** the board's INT13 path | the board's AMI BIOS is the producer | already recorded from a quoted screen; a capture/photograph would make it board-verified rather than recorded |
| **B10/H3** Install on a real Windows ESP, and the disk booting without the stick | Windows' own ESP layout and the board's BIOS boot-device choice | a Windows setup/MBR2GPT ESP, `[A]`/`I`/`INSTALL` on the board, then remove the stick and boot the disk |
| **H2** a full Windows 11 installation | no Microsoft media in CI; the board's real boot is the target | Windows 11 installation media, setup, OOBE and a driver/servicing pass |
| **D9-D14** AMD-V on a K8/K10 machine | no AMD board has ever run the backend; Bochs' K8/K10 are models | an AMD K8/K10 machine (SVM enabled in its BIOS), **COM2**, the same image, and the M1-M3c markers |
| **S3 (NVMe)** | a model-backed boot-driver test proves the DUET driver against patch 0017; real controllers, MSI, resets and a board do not | a real NVMe controller on a supported board (not the G41) and a boot/read/write test |
| **D30** real flash read | Bochs models ICH7/SB/MCP, not the real chipset | a board read with the SPI reader, compared with a known ROM image, plus a write-protect check |
| **D25/D24** shutdown/triple fault and S5 | a guest-driven reset/power-off on real firmware | a guest that triple-faults and one that writes S5, observed on the board |
| **D23** the board's own IGD VGA BIOS return | the rig uses Bochs's VGA BIOS, not the G41 IGD option ROM | a photo/capture of the board booting the PCI-VGA thunk path |


## Evidence index

| what | where |
|---|---|
| CI jobs and assertions | `.github/workflows/verify.yml`, `build.yml`, `rig.yml`, `svm-profiles.yml`, `release.yml`, `winpe.yml` |
| CI contract, per-arm history | `docs/CI.md` |
| committed boot logs | `docs/logs/` and its `README.md` |
| board results | `docs/V60_KAT_XSAVE_LEGACY_FDP.md`, `docs/INT13_BOARD_PROBE.md`, `docs/PCI_USB_ENUMERATION.md` |
| installer | `hw/install/README.md`, `docs/INSTALL_FLOW.md`, `Sse42HvInstall.c` |
| installer operator path (keys + disk assertions) | `tools/install_operator_rig.py`, `docs/logs/install-operator-rig.txt` |
| boot menu source | `hw/release/bootmenu/Sse42HvBootMenu.c` (14,019 lines) |
| emulator and KAT | `hw/emu/EmulatorKAT.c`, `hw/emu/EmulatorKATForms.h`, `hw/emu/EmulatorKATSse41.h`, `hw/emu/EmulatorKATPcmpxstr.h`, `hw/emu/EmulatorKATPopcnt.h` |
| SVM design and proofs | `docs/SVM_DESIGN.md`, `docs/SVM_AP_CASCADE.md`, `docs/SVM_HLT_RESUME.md`, `docs/S3_SVM_AP_RESUME.md` |
| VT-x S3 | `docs/S3_VTX_AP_RESUME.md`, `docs/logs/s3-vtx-*-measured.txt` |
| enable-virtualization flow | `docs/VTX_ENABLE_FLOW.md`, `docs/logs/vtx-enable-bochs-local.txt`, `tools/bios/test_vtx_enable.py` |
| screenshots and provenance | `docs/screenshots/README.md` |
| release image | `hw/release/README.md`, `hw/release/verify_bootusb.py`, `hw/blobs/SHA256SUMS` |
| warnings / known limits | `docs/wiki/Limitations.md`, `README.md` section 8, `AGENTS.md` sections 1, 4, 9 |

---

*Scope note.*  This document deliberately does not count "the code exists" as a
test, does not upgrade a † observation, and does not count a Bochs result as a
board result.  The only "proved on hardware" row is the board's INT13
enumeration, which the project records from a quoted board screen; everything
else that has run on the board is marked partially proved and says which part.


## History (dated records)

These are the dated update notes that produced the current state above;
they are kept because they name the runs and fixes that the body now
states as fact.

### 2026-12-16

**Update (2026-12-16).**  Since this snapshot: the two required AMD-V arms
(`boot-linux-amd`, `boot-linux-amd-s3`) pass their assertions on their own
captures (2 CPUs and the full Linux S3 cycle - D13/D14/D16); the two WinPE S3
cells (VT-x and AMD-V) are required and gate the guest's own S3-ladder journal
(`CI.md`, "The four-cell S3 matrix (2026-12-16)"), but the WinPE guest still
refuses to sleep (`WINPE_S3.md`, `WINPE_VGPU_S3.md`); and the WinPE AMD-V
cell's first defect - the identity-map PDPT window (`SVM_IDENTITY_MAP_PDPT.md`)
- is fixed in the worktree with its CI run pending.  No AMD silicon exists and
no row is upgraded to board evidence.


### 2026-12-18

**Update (2026-12-18): the four-cell S3 matrix is green.**  The image copy is
made once at the first instruction of the driver entry and the driver runs from
it (`docs/wiki/Architecture.md` §4; commits `13339be`/`adcf029`).  WinPE run
**50361762297** (`8c1df88`) passes **both** WinPE cells' five stages: VT-x
(KAT 269/265, `NPROC=2`, console + marker `...-VTX2-7988-14737`, five-marker S3
journal) and AMD-V (`NPROC=2`, console + marker `...-AMD2-11247-26510`,
`[AP-PARKED]` + `[AP-START]`, five-marker S3 journal); the Linux S3 cells are
green in the same commit's rig run **50361762326**.  The AMD-V cell was red at
its first post-launch `POPCNT` `#UD` until the paging-provider fix (`0bd941f`)
and then at `NMI_HARDWARE_FAILURE` until the NMI-doorbell intercept fix
(`8c1df88`) (`docs/CI.md`, "The WinPE S3 cells"; `docs/SVM_IDENTITY_MAP_PDPT.md`
§5).  The WinPE-arm driver image must stay at `SizeOfImage <= 0x126000`:
`0x127000` fails the VT-x cell deterministically; the current image is
`0x126000` (`.text` `0x569a8`).  No AMD silicon exists and no row is upgraded
to board evidence.


### 2026-12-20

**Update (2026-12-20): S3 now works in WinPE on both back-ends.**  The two
flat (non-ramdisk, `winpe off` + offline `Control\MiniNT`) WinPE cells are
required in `winpe.yml` and complete a real `SetSuspendState` -> `SLP_EN` ->
platform reset -> hypervisor re-arm -> guest-resume cycle: VT-x (`23d23d4`) and
AMD-V (`10b8e22`, winpe run 50643103693).  The flat AMD-V leg needed two post-wake hypervisor fixes -
the wake-VMCB CS selector (`d24a76c`; the guest triple-faulted at `rip=0x675`
with `GDTR 0x0/0x0`) and the host NMI gate rebuilt from the live IDTR on
resume (`10b8e22`; the first required run, `43c46a1`, resumed the guest and
then host-triple-faulted in the AP's NMI doorbell because `mSvmHostNmiReady`
survived S3 while the wake stub's IDTR `0/0xFFFF` stayed live).  Both flat
assertions report `WINPE ASSERTION: PASS` with the guest's five-marker S3
journal; the ramdisk WinPE cells remain the required ladder/device cells and
the Linux S3 arms stay green (`docs/WINPE_VGPU_S3.md` §3.20, §3.21; `CI.md`).
No row is upgraded to board evidence.


### 2026-12-21

**Update (2026-12-21): every S3 test runs three suspend/resume cycles.**  `rig`
run **50714417895** (`fd88f7d`) is green for the synthetic VT-x legacy-FACS
and PI arms (3x `RVM...M334E4753`, `S3-CYCLES-DONE`), the Linux VT-x PI arm and
the Linux AMD-V arm (`S3-CYCLES-OK cycles=3`, `S3INIT: WAKE-OK cycle=N`);
`winpe` run **50714417951** (`fd88f7d`) is green for all four WinPE cells, each
journal carrying the nine markers (`VGPU-BEFORE-SLEEP` / `VGPU-AFTER-SLEEP
rc=0` cycle 1..3 + `VGPU-LADDER-DONE`), with three real resumes on the flat
cells and a clean `VGPU-FINAL-START` snapshot read-back.  The repeat paths
needed the FACS-to-guest-vectors restore, the WAIT_FOR_SIPI-parked AP
handling, the PI BSP re-arm (host state/controls + live EFER, PG=0 illusion
dropped), the VM86 wake guest's S3 write and the in-place wake-page rebuild
(never zeroing the BSP root stack).  `docs/WINPE_VGPU_S3.md` §3.22,
`docs/S3_VTX_AP_RESUME.md` §8, `docs/S3_SVM_AP_RESUME.md` §8, `CI.md`.  No row
is upgraded to board evidence; three cycles are Bochs evidence only.

It answers one question per row: **is this feature tested, by what, on which
guest, on which CPU, and how strong is that evidence?**  A feature existing in
the source is not evidence that it was tested; a row with no rig, no CI arm and
no log is marked *not tested* even when the code is large.


### Contradictions found in the tree, and how they were closed

## Contradictions found in the tree, and how they were closed

The matrix found eleven places where a document asserted something the tree
contradicts.  This round fixes them (commit after `a1ecf74`); where the honest
fix was a test rather than a sentence, the test is the installer operator-path
rig described above.  The list is kept so a reader can see what was wrong; the
tense is historical.

1. **`docs/CI.md` said the `[U]` opener was not in this branch.**  Fixed: the
   shipped menu handles `[U]` (`Sse42HvBootMenu.c`, `UsbNativeClaimAndRescan()`)
   and `hw/duet/README.md` records the end-to-end proof.
2. **`README.md` said the CI rig tests neither S3 nor a real OS.**  Fixed: it
   tests both, in Bochs - required `boot-ovmf-s3` and required
   `boot-linux-2cpu` - and the sentence now says so.
3. **`docs/CI.md` said the required gate still ran only the single-vCPU
   launcher.**  Fixed: `boot-linux-2cpu` (2 vCPU) and `boot-amd` (3-vCPU
   Turion) are required; only the x2APIC and Linux-S3 arms stay experimental.
4. **The KAT total was attributed to runs whose committed logs show an older
   total.**  Fixed by attribution, not by a new claim: the committed logs for
   `48081617616` show **174/0** and for the two-model Penryn run **215/0**;
   those are what `docs/CI.md` now quotes.  The current source is **265
   `KAT_PASS` sites -> 269 runtime labels**, stated as the current number and
   not attributed to either run (`tools/kat_registration.py` prints the site
   count).
5. **`hw/release/README.md` said a failed driver "halts".**  Fixed: v60 keeps
   the page up and refuses to boot; `DRIVER FAILED` is a message and `[D]` shows
   the cause; only `[O]` then `[Y]` boots natively.
6. **"Proved on hardware" for the VT-x launch and the CPUID guest word.**  Fixed
   to **partially proved** in `README.md` and `docs/CAPABILITIES.md`; the launch
   and the guest word are board-observed (†) with no committed capture, which is
   the project's rule (`AGENTS.md` section 1).  The same overstatement in
   `docs/logs/README.md` ("the board-proven VT-x path") was corrected too.
7. **`docs/screenshots/README.md` called the `23318bd` captures "current".**
   Fixed: they are labelled as predating the shipped v60 `[D] Diag`/`[U] USB`
   key line, and the CI text probes are named as the current-menu evidence.
8. **`docs/V60_KAT_XSAVE_LEGACY_FDP.md` called the board a 65 nm Core 2 Duo.**
   Fixed to 45 nm Wolfdale/Penryn (E7500).
9. **`docs/VTX_ENABLE_FLOW.md` cited self-enable log lines that do not exist.**
   Fixed to what the logs show: every committed run reads
   `IA32_FEATURE_CONTROL=0x5`, no log contains `VT-x SELF-ENABLED`, and the
   `BX_FEATURE_CONTROL=unlocked` model has no rig (B21 stays *not tested*).
10. **`docs/CAPABILITIES.md` described the installer row as the operator path.**
    Narrowed: the engine and FAT16 are measured; the `[A]`/`[I]`/`[U]`/typed-word
    path is now the B10 rig; a real Windows ESP and the board remain untested.
11. **The same row claimed 4K/BitLocker/hybrid refusals as measured arms.**
    Narrowed: there is no such arm (only FAT16, `bootmenu-gpt` Arm 8+9).  A
    4K-native disk needs a 4K block-device model; the BitLocker/hybrid/
    foreign-MBR refusals are read-only scan paths that a `mkgptdisk.py` flag plus
    one `bootmenu-gpt` assertion could close cheaply.



## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11: consolidated the four stacked Update blocks into one current-state opening; moved the dated records (incl. the closed-contradictions list) to the History section. |
| 2026-12-21 | `c88ea48` | docs: three suspend/resume cycles in every S3 test - all four cells green on fd88f7d |
| 2026-12-20 | `91440b3` | docs: flat WinPE AMD-V S3 passes on 10b8e22 - wake selector + host NMI gate on resume |
| 2026-12-20 | `43c46a1` | winpe: require the flat S3 cells; assert the flat AMD-V cell in SVM mode |
| 2026-12-18 | `bf7baf8` | docs: the four-cell S3 matrix is green on 8c1df88; record the two AMD-V fixes |
| 2026-12-16 | `06430c3` | docs: record the first gated WinPE S3 / AMD-V run (49913034330): 3 green / 1 red |
| 2026-12-16 | `dc623d3` | svm: map the PDPT entry for the block's 1-GiB window; gate SHUTDOWN on its exit code; promote WinPE S3 / AMD-V to a required CI cell |
| 2026-12-13 | `ed734da` | docs: record the two-CPU AMD-V OS evidence - D13/D14/D16, the S3 arm, SVM_AP_START |
| 2026-12-13 | `a9d2568` | hw/svm: start the OS's AP as a VMRUN guest - two CPUs on the AMD-V arm |
| 2026-12-13 | `8b8f9b8` | docs(winpe): a real Windows guest refuses S3, and where the 44 minutes go |
| 2026-12-12 | `3a757f0` | build: move the guest/platform/gfx modules into hw/ (source-tree step 4/4) |
| 2026-12-12 | `a4a850b` | build: move CPUID/APIC and ACPI/S3 into hw/cpuid/ and hw/s3/ (source-tree step 3/4) |
| 2026-12-12 | `81c8884` | build: move the instruction emulator into hw/emu/ (source-tree step 2/4) |
| 2026-12-12 | `00db2c4` | docs: record the AMD-V user-mode entry and the model's task-state gap |
| 2026-12-12 | `797ca4d` | hw/svm: fix the EFER read that dropped LME, and the two defects behind it |
| 2026-12-12 | `c162994` | S3: park the firmware's relocated AP at its halt so the PI resume's AP survives |
| 2026-12-12 | `1697ae3` | docs: record the AMD-V real-OS arms, the two fixes and the open PDPTR blocker |
| 2026-12-12 | `57b03c0` | hw/svm: boot a real Linux guest on AMD-V, and fix the two defects it found |
| 2026-12-12 | `57be7e1` | install: back up the TARGET's files, not the stick's; [D] is three pages |
| 2026-12-12 | `d301372` | docs(s3): record why the PI AP-SIPI window cannot work, and two audit limitations |
| 2026-12-12 | `c9b6aca` | hw/bochs: add a simple NVMe controller (patch 0017) and prove the DUET driver |
| 2026-12-12 | `ec1b9bc` | S3: run OVMF's 16-bit FACS transfer in a ring-0 real-mode view |
| 2026-12-12 | `c1899dc` | docs: close the matrix contradictions; add the installer operator rig |
| 2026-12-12 | `a1ecf74` | docs: add the feature coverage matrix |
