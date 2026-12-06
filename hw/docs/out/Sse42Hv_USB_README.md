# Sse42Hv — real-Wolfdale hardware USB image (UEFI, no serial)

> **NOT FOR THE P5G41T-M LX.** That board has a legacy BIOS only (no UEFI), so
> this image cannot boot it. Use `out\Sse42Hv_USB_legacy.img` and
> `out\Sse42Hv_USB_legacy_README.md` instead. This image is for machines with
> UEFI firmware only.

Build round 2026-12-04 from master `7314b38` + the hardware-profile changes.
**Read the S3 section before you suspend anything.** S3 is the one change in
this image that can lose the machine.

---

## 1. What you got

| file | bytes | sha256 |
|---|---|---|
| `out\Sse42Hv_USB.img` (write this) | 538,804,224 (513.8 MiB) | `3D0467117533D10EAAEA8B17099A6AA09BD4F5E79BC54E8A0DCA0643D4C8B273` |
| `out\Sse42Hv_USB.iso` (same image + ISO9660 header; write this the same way) | 538,804,224 (513.8 MiB) | `B63A50C228D5D5B56C41409A7702F93E110BB1E5DE2199D9B5F34D8B67F57125` |
| `bochstest\Sse42HvDxe_hw_hw.efi` (the driver inside both) | 563,584 | `62ACD4C66CAAEE3888CCD563D8A90BCD6252F195F9FCE3CD3DD9FA6AA40D0042` |

Derived from the two rig-proven media, not built from scratch:

* `bochstest\clover_n_s3_master.img` (`7955FD3F…EA237D`) — the Clover EFI tree,
  `CLOVERX64.EFI` and `config.plist`.  Its `\EFI\CLOVER\drivers\BIOS\SelfTest.efi`
  (the Bochs-container loader the Linux rigs use) is deliberately **excluded**;
  on a real board it would try to read ports `0x4F0..0x4F9`.
* `bochstest\winpe_m2_pristine.img` (`55FD134B…88AD`) — the WinPE 25H2 payload,
  byte-identical (`\BOOT`, `\BOOTMGR.EFI`, `\SOURCES\BOOT.WIM`,
  `\EFI\Microsoft\Boot`).

Structure: one MBR partition, type `0x0C` FAT32, at LBA 2048, volume label
`SSE42HV`.  `\EFI\BOOT\BOOTX64.EFI` is CloverX64 (the firmware's removable-media
path boots Clover), Clover loads
`\EFI\CLOVER\drivers\UEFI\Sse42HvDxe.efi`, then chainloads
`\EFI\Microsoft\Boot\bootmgfw.efi` (WinPE).  No legacy/CSM path exists: the
`\BOOT` file Clover's BIOS chain would need is not present because WinPE owns
that name.  **UEFI only.**

The `.iso` is a hybrid: sector 0 is an MBR, the ISO9660/UDF volume (oscdimg) is
in the low sectors, and the FAT32 partition is the same one the `.img` uses.
It is **not** an El Torito optical disc — do not burn it.

---

## 2. How to write it — DD MODE, NOT ISO MODE

This is the single most common way a "bootable ISO" fails to boot.

* **Rufus**: select the file, and when Rufus asks choose **"Write in DD image
  mode"**.  If you let it use ISO mode it will build a different filesystem and
  the board will not find the FAT partition.
* **balenaEtcher**: it always writes the image verbatim — fine.
* **Linux/macOS**: `sudo dd if=Sse42Hv_USB.img of=/dev/sdX bs=4M status=progress conv=fsync`
  (the `.iso` works identically; confirm the device name, this erases it).
* A 1 GiB stick is just big enough; use 2 GiB or larger.

After writing, the stick must show **one FAT32 partition labelled `SSE42HV`**
containing `EFI\`, `BOOT\`, `SOURCES\`.  If Windows offers to format it, you
wrote it in the wrong mode — rewrite it.

---

## 3. Board settings

* **UEFI boot only** (CSM/legacy/Legacy OPROM off).  This image has no BIOS boot
  path.
* **Secure Boot OFF**.  `Sse42HvDxe.efi` and Clover are unsigned; with Secure
  Boot on the firmware will refuse to run them and you will see nothing.
* **Fast Boot OFF** if the option exists: some 2008–2010 UEFI implementations
  skip USB enumeration with Fast Boot.
* Boot from a **USB 2.0 port** on the board itself.  Add-in USB 3 cards are
  usually not bootable on this generation.
* SATA/IDE mode does not matter for reaching the WinPE prompt (WinPE needs no
  disk to boot); leave the board's normal setting.

---

## 4. A good boot, screen by screen

1. Firmware logo / boot menu → you pick the USB stick (or it is first).
2. **Clover** starts (it is the `\EFI\BOOT\BOOTX64.EFI` on the stick).  You may
   see Clover's menu for up to 3 s; after the timeout it boots the Windows
   entry, which chainloads `\EFI\Microsoft\Boot\bootmgfw.efi`.  (The config
   also names a "Windows PE (Sse42Hv)" entry for the same loader.  On a
   firmware where Clover does not resolve the volume label it falls back to
   the auto-detected "Boot Microsoft EFI Boot" entry, which chainloads the
   same file.)
3. During Clover's driver pass the hypervisor loads and prints this block, then
   **holds it on screen for 15 s** so it can be photographed:

   ```
   Sse42Hv: CPU gate PASS
   Sse42Hv: VMX up on 2 of 2 CPU(s)
   Sse42Hv: KAT PASS
   Sse42Hv: launching guest (VMLAUNCH)...
   Sse42Hv: launch OK - guest running in VMX non-root
   Sse42Hv: S3 ARMED - suspend enabled (RISK: real-HW S3 unvalidated)
   Sse42Hv: handing off to the OS loader (display held 15000 ms)
   ```

   On a 1-CPU or 2-CPU board the "of N" numbers differ; that is expected.
4. Clover redraws, then WinPE starts: "Windows is loading files…", the Windows
   logo/spinner, then the **WinPE console at `X:\Windows\System32>`**.
5. **That `X:\Windows\System32>` prompt is the success criterion.**  It means
   the CPU gate passed, the KAT passed, VMX is up on every CPU the guest sees,
   and Windows booted *under* the hypervisor.

Do not judge the boot by how long it takes: WinPE on this hardware can spend
several minutes at the spinner.

---

## 5. What the milestone lines mean

| line | meaning |
|---|---|
| `CPU gate PASS` | GenuineIntel, family/model in scope, VT-x and the driver's VMX controls are present. |
| `CPU gate NOT PASSED - driver NOT installed, booting native` | The driver refused or is not needed (e.g. the CPU already has SSE4.2). The machine continues to Windows **without** the hypervisor. This image is for a Wolfdale-class CPU (family 6, model < 0x25, no SSE4.2); a newer CPU will show this. |
| `VMX up on N of M CPU(s)` | N of the M CPUs the guest will be told about reached VMX non-root. N < M is a failure of AP virtualization. |
| `KAT PASS` | The 171-vector emulator KAT and the crypto KAT passed. A failure refuses the launch. |
| `KAT FAILED (…) - guest NOT launched` | Emulator defect; the guest was not launched (POST path unchanged). Photograph the line: the status code names the failing vector class. |
| `launching guest (VMLAUNCH)...` | Last line printed before the CPU enters VMX root for the launch. **If the screen stops here, the CPU never came back from VMLAUNCH/VMRESUME — the guest never ran.** |
| `launch OK - guest running in VMX non-root` | VMLAUNCH returned as the guest; the hypervisor is live. |
| `S3 ARMED - suspend enabled` | The S3 wake path is armed and `\_S3` is left in ACPI, i.e. the OS may suspend. **See §7.** |
| `S3 NOT ARMED` | S3 was refused (park failure, untrusted ACPI, or not armed); the OS is offered no suspend state. |
| `handing off to the OS loader` | The driver is done; Clover continues and then boots WinPE. |
| `VMX init FAILED (…)` / `VMLAUNCH FAILED (…)` / `launch gate REFUSED` | The driver refused the launch and the machine continues **natively**. Windows will still boot — but not under the hypervisor. Photograph the line. |

There is no serial port on this board; these lines are the only hypervisor
output.  The POST codes in §6 are the other channel.

---

## 6. POST codes (port 0x80) — for a POST card

The driver already wrote these before this round; nothing changed.  A POST card
that latches port `0x80` shows the last value written.  Codes overlap between
subsystems, so read them with the screen.

| code | written by | meaning |
|---|---|---|
| `0xDE` | VM-exit dispatcher | VM-entry failure (bad guest state). `0xDF` when the failure is MSR loading. |
| `0xAD` | launch trampoline | VMRESUME failed (VMCS instruction error). |
| `0xEE` | fatal-halt tail | generic fatal halt with no more specific class. |
| `0xE1` | dispatcher | exit with a NULL guest-state pointer. |
| `0xE2` | dispatcher / root #PF | bad CPU index, **or** a page fault in VMX root (host identity map hole). |
| `0xE3` | dispatcher / DxeMain | VMREAD of the exit reason failed, **or** fail-closed: APs already in VMX non-root while the BSP is not (split brain). |
| `0xE4` | S3 entry | an AP did not park; the driver **refused to sleep** and halted instead. |
| `0xE5` | DxeMain / AP teardown | ACPI sleep state untrusted while S3 is disarmed, **or** an AP completed a teardown self-halt. |
| `0xE6` | ReadyToBoot | a CPU still advertised in the final MADT could not be un-virtualized/disabled. |
| `0xE7` | ReadyToBoot | x2APIC-profile MADT rewrite failed after launch (not used by this xAPIC image). |

A frozen screen at `launching guest (VMLAUNCH)...` with no further line means
the CPU never returned from the launch; the last POST code before the freeze is
the useful one.

---

## 7. S3 — enabled, and the risk

**This hardware profile sets `PcdSse42HvS3Enable = TRUE` and
`PcdSse42HvS3TestArm = TRUE`.**  The second is what allows the multi-vCPU park;
the shipped default refuses it.  The result: the guest is offered S3 and the
driver arms its wake path (PI boot script if the firmware has one, else the
legacy FACS wake chain).

**What is validated:** the 2-CPU S3 cycle is green **only on Bochs/Clover**
(`WAKE-OK`, `CPU1 is up`, KAT 171/0).  Real-hardware S3 is **unvalidated**.

**What can go wrong, in the documented order of likelihood:**

1. **A reset instead of a sleep.**  The wake stub clears A20 through port
   `0x92` (`andb $0xFC` before setting A20).  On a chipset where bit 0 of
   `0x92` reads back 1 (many ICH7-era parts), the old code could re-assert
   FAST RESET while enabling A20.  The fix is in this image but has **never run
   on a real ICH7**.  If an affected board resets when you suspend, that is the
   documented failure mode — not a new bug.  Note whether it reset at the
   moment of suspend and report it.
2. **The machine stops instead of suspending.**  Multi-vCPU S3 requires every
   AP to park.  Since v53 a failed park **halts with POST `0xE4`** rather than
   sleeping with a live AP.  A dead-looking machine after a suspend request,
   with `0xE4` on a POST card, is the designed fail-closed outcome.
3. **Wake hangs.**  The resume stub breadcrumbs ('A','M','G','4','P','E','C',
   '3','L','K') are written to COM1 — which this board does not have.  Their
   UART polls are bounded in this image, so an absent UART cannot hang the
   stub, but the breadcrumbs cannot help you either.  A black screen after the
   power LED comes back is a wake-path failure.

**Test S3 last, after a successful WinPE boot, and expect the first attempt may
reset the box.**  Before suspending, photograph the milestone screen (it proves
`S3 ARMED`) and note the machine model and CPU.

**How to actually request S3.**  WinPE does not offer a reliable suspend, and
this stick's Clover config boots WinPE only.  To exercise S3 you need an OS that
requests it:

* Either add a Clover entry for the OS installed on the board's disk (same
  Clover, same driver — this is the realistic test), or
* boot a Linux live system through this Clover and run
  `echo mem > /sys/power/state`.

If neither is available, the most you can prove from WinPE is the `S3 ARMED`
line — the arm, not the cycle.  Do not claim S3 works from that line alone.

---

## 8. Failure matrix — what you will see and what it means

| screen | meaning | what to report |
|---|---|---|
| Black, firmware logo, no Clover | firmware did not boot the stick: CSM on, Secure Boot on, or written in ISO mode | firmware mode, Security page, how you wrote the stick |
| Clover menu, no milestone block | Clover ran but did not load `Sse42HvDxe.efi` (driver list, or the file is missing from the partition) | photo of the Clover menu, `dir \EFI\CLOVER\drivers\UEFI` |
| Milestones end at `KAT FAILED` / `VMX init FAILED` / `VMLAUNCH FAILED` / `launch gate REFUSED` | driver refused; Windows will boot **natively** | photo of the full block |
| Frozen at `launching guest (VMLAUNCH)...` | CPU never came back from the launch — the guest never ran | last line + POST code |
| Milestones complete, then WinPE prompt `X:\Windows\System32>` | **success**: Windows PE booted under the hypervisor | photo of the prompt |
| Milestones complete, then BSOD | we got to Windows; a bugcheck under VMX | photo of the stop code (e.g. `0x0000005C`) and the line above |
| Reboot at suspend | the port-`0x92` A20 path on this chipset | machine model, whether the LED went out, POST code if any |

Known-good reference (measured on the Bochs OVMF rig with the Penryn CPU model -
**not** on real hardware): the CPU gate prints `PASS`, the KAT `PASS`, and
WinPE reaches `X:\Windows\System32>`.  No real board has been recorded reaching
the driver banner or the prompt; the board's furthest recorded result is
Clover's `7`, then a reset (README §8).

---

## 9. How to report back

1. Photos of: the **milestone block** (during the 15 s hold) and the **final
   screen** (`X:\Windows\System32>`, a BSOD, or the frozen point).
2. The **last milestone line** visible and, if a POST card is fitted, the
   **POST code**.
3. Board model, CPU model (or the CPU gate/last line), BIOS mode
   (UEFI/CSM), Secure Boot state.
4. Whether the machine **reset** at suspend, and at which step.
5. For a KAT/VMX refusal: the full block text (the status code in
   `KAT FAILED (…)` is the failing class).

---

## 10. What this round does NOT provide

* No serial output: `PcdSse42HvSerialLog = FALSE` makes `SerialPortWrite()` a
  transport-level no-op (no I/O to `0x2F8`/`0x3F8`, no THRE/TEMT polling, no
  timeout state machine).  `PcdDebugPropertyMask` stays `0x6`, so `DEBUG()`
  still compiles and the KAT/refusal/POST logic is unchanged — it just has
  nowhere to print.
* No file-based logging.  Post-ExitBootServices file I/O is not available to
  the driver, and the in-memory log ring needs a post-mortem tool.  **Next step
  if a hardware failure needs more than a photo:** add a small reserved-memory
  ring plus a UEFI application that dumps it after a failure, or a POST-card
  sequence that encodes the failing stage.
* Real-hardware S3 remains unvalidated (see §7).  The 2-CPU S3 green result is
  Bochs/Clover only.
* The `.iso` is not an El Torito optical disc; USB DD only.

---

## Appendix — how the image was assembled (for the record)

1. `bochstest\Sse42HvDxe_hw_hw.efi` built by
   `tools\build_hw.ps1 -Profile hw` from worktree `work\Sse42HvDxe_hw`
   (branch `hw-serial`, based on `7314b38`).  Profile values verified in the
   generated `AutoGen.h`: `PcdDebugPropertyMask=0x6`,
   `PcdDebugPrintErrorLevel=0x80000000`, `PcdSse42HvSerialLog=FALSE`,
   `PcdSse42HvHwConsole=TRUE`, `PcdSse42HvHwConsoleHoldMs=15000`,
   `PcdSse42HvS3Enable=TRUE`, `PcdSse42HvS3TestArm=TRUE`,
   `PcdSse42HvS3WakeChainPorts=FALSE`,
   `PcdSse42HvForceX2ApicPlatform=FALSE`, `PcdSse42HvDebugTransport=0`.
2. WinPE tree + Clover tree extracted from the two rig images above; the
   Clover `config.plist` keeps everything except the boot selection, which is
   now `Timeout=3`, `DefaultVolume=SSE42HV`,
   `DefaultLoader=\EFI\Microsoft\Boot\bootmgfw.efi`, and one GUI entry.
3. FAT32 volume assembled at LBA 2048 (spc 8, volume label `SSE42HV` in the
   boot sector), MBR type `0x0C`; payload verified byte-identical to the
   sources.
4. `.iso` = oscdimg ISO9660/UDF header (with `README.TXT`) in sectors 0–1247,
   MBR in sector 0, same FAT32 partition at LBA 2048.
