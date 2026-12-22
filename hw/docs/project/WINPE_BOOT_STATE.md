# Windows 11 25H2 (WinPE) under the hypervisor — how far it got, 2026-11-30

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


> **Round 3 update (supersedes the "blocker 2 is open" status below):**
> blocker 2 was fixed in `cf7a3da`, and blocker 3 is closed in
> `docs/WINPE_BLOCKER3_FIX.md` (diagnostics committed as `e22d8e4`).  Summary:
> the thunk's `pop rax; call rax` got 0 because the **guest itself** pushed
> RCX=0 (the bounded `SPSTK` trace shows an identical RSP and identical stack at
> the CR0-write and EFER-write exits, and the pushed RAX/RDX match the caller's
> live values), and RCX was **winload.exe's BIOS-call gate**, which was null.
> winload.exe was running because `tools/mk_winpe_usb.py` had installed the
> media's **PCAT** BCD as `\EFI\Microsoft\Boot\BCD`, so the UEFI boot manager
> started the *BIOS* OS loader.  With the UEFI BCD (`winpe_usb3.img`, sha256
> `55FD134B…`) the boot manager loads the UEFI loader, **the loader reaches
> ExitBootServices** and the Windows kernel starts its AP bring-up.  The screen
> still never leaves the firmware splash, so no Windows UI/load message is
> claimed.  A **1-CPU control run** (same image and driver) gets to the same
> ExitBootServices point and then also goes silent with no AP path at all, so the
> next blocker is "the kernel stops right after the handoff", not the AP launch;
> getting past it needs a Windows-side channel (KD over serial), which this
> session could not enable because `bcdedit /store` requires elevation.


Status: **Windows Boot Manager runs under the hypervisor; the kernel has not
been reached yet.**  Two blockers were measured, the first one is fixed and
committed (`8992f33`), the second is diagnosed to a guest triple fault and is
still open.

Target: `C:\WinPE_amd64\WinPE_25H2.iso`, sha256
`F4803EC30F6F3023285F0F50339E4BD3A01CE7A31DE5686E4673D99E6424EC32`.
Rig: OVMF (private build, see below) + Bochs 3.1 VMX=2, 2x core2_penryn_t9600,
3072 MB RAM, 400 MIPS, guest console COM1, host DEBUG (driver) COM2.

## 1. The evidence channel: the guest screen, made to work

The brief's first priority was any reliable Windows-side signal.  Three
channels now exist; the first one had to be repaired because it had never
actually worked in this rig:

* **VGA frame dumps (primary).**  The instrumented Bochs writes the VBE linear
  framebuffer to a host file once a second (`BX_VGA_RGB` + `BX_VGA_GEOM`), and
  `tools/raw2png.py` turns it into a PNG.  This was dead for a reason that had
  nothing to do with Windows: **the Bochs VGA was never on the PCI bus**.  Its
  legacy device needs an explicit slot (`pcivga`), so OVMF's `QemuVideoDxe`
  never bound it, there was no GOP, ConOut fell back to a serial-only console
  and the LFB stayed disabled (reads 0xFF).  With
  `pci: enabled=1, chipset=i440fx, slot1=pcivga` in the private bochsrc:

  ```
  QemuVideo: QEMU Standard VGA detected
  QemuVideo: Using mmio bar @ 0xC1008000
  GraphicsConsole video resolution 1280 x 800
  FrameBufferBase: 0xC0000000, FrameBufferSize: 0x3E8000
  ```

  The console then renders to the framebuffer at **0xC0000000, 1280x800x32**
  (BAR0, assigned by OVMF — *not* the 0xE0000000 dispi window), and
  `bochstest/wpe_shots/01_bds_no_bootable_device.png` is a real screenshot of
  the firmware's console text taken this way.

* **Firmware console on COM2** (`TerminalDxe`).  With no GOP this carried every
  BDS/bootmgr message as ANSI text; with the GOP it goes quiet, so the screen
  is now the channel.  `tools/ansi2txt.py` reconstructs the 80x25 screen or the
  ordered text from a capture.

* **The driver's own COM2 log** (host DEBUG, `PcdSerialRegisterBase 0x2F8`):
  self-tests, KATs, exit histogram, VM-entry failure dumps.  This is the
  virtualisation side, not the Windows side.

* **Keyboard injection** (`BX_KEYINJECT`) is how the optical "Press any key to
  boot from CD or DVD" prompt is answered; without it the CD boot times out.

Windows' own text output (BCD errors, bugchecks) is not yet on a channel we
can read: WinPE prints to its own graphical console once the kernel starts.
That is the case for EMS/`/debug` later; it was not needed to reach the point
described below, and it is *not* claimed anywhere in this report.

## 2. How far Windows 11 25H2 gets

Measured, in order, with the firmware/OS messages quoted:

1. **Firmware → boot option.** OVMF's BDS enumerates the WinPE media as a boot
   option and starts `\EFI\BOOT\BOOTX64.EFI` (the Windows Boot Manager built as
   an EFI application, subsystem 10):
   ```
   BdsDxe: loading Boot0002 "UEFI Generic 1234 BXHD00011" from PciRoot(0x0)/Pci(0x1,0x1)/Ata(Primary,Master,0x0)
   Loading driver at 0x00010000000 EntryPoint=0x00010034B00 bootmgfw.efi
   ```
2. **`bootmgfw.efi` runs.** It probes the storage security protocol
   (`EFI Storage Security Protocol - Read`, then the ATA layer logs a benign
   `CheckRegisterStatus()-- 04 : Error : Abort` for the unsupported command),
   reads `\Boot\BCD`, and starts loading the WIM: the graphical console shows
   `Loading files...` with the progress bar (800x600 text-mode UI mirrored on
   the serial terminal in the first CD runs).
3. **It does not reach `winload.efi`.**  No `LoadImage` of winload appears on
   any run.  Instead, after the WIM load, the CPU is taken to a **32-bit PAE
   context** (`EFER=0`, `CR0=0x80010033`, `CR4=0x2668`, `CS=0x20`, D/B=1) at
   RIP 0x6D0FA5 / RSP 0x1A6CBC / CR3 0x1AB000, and that is where it dies:
   * without the hypervisor: the guest executes at physical 0xA0000 and Bochs
     panics (`prefetch: getHostMemAddr vetoed direct read, pAddr=0x000a0000`);
   * with the hypervisor: the first VM entry in that state was rejected
     (blocker 1, below, now fixed); after the fix the entry succeeds and the
     guest **triple-faults at the same RIP** (blocker 2, open).

What is *proven* is therefore: firmware, Windows Boot Manager, BCD, and the
WIM load all work on this rig and (with the driver loaded) under VMX.  The
Windows kernel is not reached.

## 3. Blocker 1 (fixed, `8992f33`): legacy-PAE VM entry rejected

Driver log (`bochstest/com2_w_hv1.out`):

```
[Sse42Hv] exits=48000 top: 0=1161 1=2794 7=14 10=23626 28=10199 31=7721 32=2485
[Sse42Hv] VMWRITE field=0x2806 err=2 insnerr=12
[Sse42Hv] LMA set while shadow paging was on: deferred CR3=0x1AB000 committed, PG=0 illusion ended
[Sse42Hv] LMA derived from CR0.PG=1 EFER.LME=0: guest EFER 0xC00 -> 0x800
[Sse42Hv] VM-entry failed; previous exit reason 32, this one 33
[Sse42Hv]   entry ctls = 0x11FB  guest CR0 = 0x80010033  guest CR3 = 0x1AB000
[Sse42Hv]   guest CR4 = 0x2668   guest EFER = 0x0   guest RIP = 0x6D0FA5
[Sse42Hv] VM-entry failure: basic=33 (InvalidGuestState) instr_error=0xC
```

and Bochs named the failing check itself (`bochstest/bochs_w_hv1.log`):

```
[CPU0] VMENTER: Guest State PDPTRs Checks Failed
```

Root cause: for a non-IA-32e guest with CR4.PAE and CR0.PG, every VM entry
re-loads the four PDPTEs from the CR3 page and rejects the entry when a
*present* PDPTE has bits 1-2 or 5-8 set (SDM Vol. 3C 26.3.1).  The guest's
PDPTE0 was `0x1AE023` = P|A and the failure dump showed CR3[0]=0x1AE023:
a CPU that has walked those tables sets A (bit 5) in memory, so the *second*
entry fails although the guest changed nothing.  The hypervisor must keep the
reserved bits clear - the same thing the existing VM86 path already does for
its private PDPT32.

Fix: `VmxSanitizeLegacyPdpt()` clears bits 1-2 and 5-8 of each present PDPTE in
the guest's CR3 page from `VmxPrepareGuestEntryMode()`'s non-IA-32e branch.  The
paging walk ignores those bits, so the guest sees no change.

Verified: the same run now reports `legacy-PAE PDPTE sanitizations on this CPU
= 1`, CR3[0] = 0x1AE001 in the dump, **no** `VMENTER` failure anywhere in the
Bochs log, and the machine proceeds to blocker 2.

## 4. Blocker 2 (open): guest triple fault at 32-bit RIP 0x6D0FA5

After the fix (`bochstest/com2_w_hv2.out`):

```
[Sse42Hv] VMWRITE field=0x2806 err=2 insnerr=12
[Sse42Hv] LMA derived from CR0.PG=1 EFER.LME=0: guest EFER 0xC00 -> 0x800
[Sse42Hv] *** GUEST TRIPLE FAULT *** rip=0x6D0FA5 rsp=0x1A6CBC cr0=0x80010033 cr3=0x1AB000 cr4=0x2668
[Sse42Hv]   faulting insn @0x6D0FA5: unreadable
[Sse42Hv]   legacy-PAE PDPTE sanitizations on this CPU = 1
[Sse42Hv]   CR3[0] = 0x1AE001
```

Facts established:

* the failing guest state is 32-bit protected mode with PAE paging
  (EFER=0, CS.L=0, CR4.PAE=1), a valid-looking stack, and page tables that walk
  (the driver prints CR3[0..3] and the PDPTE addresses);
* the last exit before it is an **MSR write (reason 32)** that takes the shadow
  `EFER 0xC00 -> 0x800`, i.e. the guest clears **EFER.LME while CR0.PG=1** -
  architecturally illegal, and the driver accepts it and follows the guest out
  of long mode;
* the faulting instruction at 0x6D0FA5 is **not readable through the guest's
  own page tables**, so the driver cannot decode it and cannot inject a clean
  #PF/#UD; the fault escalates to a triple fault and the machine resets
  (a second firmware boot follows in the same capture).

What is not yet established: which Windows component owns 0x6D0FA5, and
whether the guest is legitimately leaving long mode or has already been
corrupted.  The strongest clue is that the guest is executing at an address
**its own page tables do not map** (`faulting insn @0x6D0FA5: unreadable` with
CR3=0x1AB000): RIP/CS/CR3 are mutually inconsistent, which points at the
hypervisor's own deferred-CR3 / PG=0-illusion path (the one that produced
`deferred CR3=0x1AB000 committed`) rather than at a Windows bug.  That path
exists for the Linux AP trampoline and Clover's BIOS thunks; OVMF/Windows has
neither, so it should not be engaging at all here.

Next experiment (did not complete in this window): `BX_MEMDUMP` of 0x6D0000
and of the PDPT page 0x1AB000.  Note for whoever runs it: Bochs' dump delay is
counted in **emulated** 20 ms ticks, so a "140 s" delay does not arrive inside
a 240 s wall-clock budget on a contended host; use a small delay (a few hundred
ticks) and dump early.

Leads worth testing next, in order:
1. **Find out why the PG=0 illusion / deferred CR3 engages on the Windows boot
   path at all.** If it is a mis-detection (e.g. a CR0 write from the boot
   manager that clears PE/PG transiently, or a VM86-thunk trigger that only
   Clover should hit), disabling that interpretation for this guest is the fix.
2. **EFER.LME=0 while CR0.PG=1 must be rejected** (architectural #GP) rather
   than followed: the driver currently derives LMA=0 and drops out of long
   mode.  If the write is illegal, emulating the #GP is the faithful behaviour
   and keeps the guest in long mode.
3. The `VMWRITE field=0x2806 err=2` lines (GUEST_IA32_EFER is not implemented by
   Bochs' VMCS; the value travels in the VM-entry MSR-load list) are benign by
   design, but they mean the VMCS's EFER field is stale; anything that reads it
   must use the software shadow (the code does).

## 5. Rig changes made for this work (all private)

| What | Why |
|---|---|
| `bochstest/OVMFW.fd` (sha256 `231C9D41…`) | private OVMF build from `OvmfPkg/OvmfPkgX64W.dsc` + `.fdf`: **`SataControllerDxe` restored** (modern EDK2 dropped the legacy PIIX3 IDE init; without it OVMF installs no BlockIo at all and cannot read any disk or CD) and `Sse42Hv/SelfTest` kept for the driver container. |
| `bochstest/bc_w_ovmf.txt`, `bc_w_disk.txt` | private bochsrcs: ISO on `ata0-slave` as CD; FAT image on `ata0-master`; `pci: … slot1=pcivga`; 3072 MB; 2 CPUs. |
| `bochstest/winpe_usb2.img` (513 MB, sha256 `C9C28782…`) | WinPE on FAT32 (MBR, type 0x0C) built by the new `tools/mk_winpe_usb.py`: `EFI/BOOT/BOOTX64.EFI` + `EFI/MICROSOFT/BOOT/{BOOTMGFW.EFI,BCD}` + `BOOT/{BCD,BOOT.SDI,FONTS}` + `SOURCES/BOOT.WIM`.  Needed because **BDS will not load the ISO root's `BOOTMGR.EFI`**: that file is subsystem 16 (WINDOWS_BOOT_APPLICATION) and EDK2's `BmIsLoadOptionPeHeaderValid` only accepts subsystem 10/11/12 for boot options - measured, with the exact `Expand … -> <null string>` / `Not found` sequence. |
| `bochstest/wpe_run.ps1` | run harness: budget + wall/exit recording, private copies of firmware and disk image, frame capture, timed key injection, RIP trace. |
| `bochstest/wpe_build.ps1` | builds the driver from the repo in a private EDK2 package (`Sse42HvWin`) because the shared `edkenv/edk2/Sse42Hv` package is **stale** (13 of its sources differ from HEAD). |
| `tools/iso_extract.py` | one-line bugfix: the PVD root-directory record's extent is at offset **158**, not 156 (the old value read the record length, so every path lookup returned "not found" — this is why `tc_iso_container.py` "returned nothing" for the WinPE ISO). |
| `tools/mk_winpe_usb.py`, `tools/ansi2txt.py` | new helpers (USB image builder, ANSI capture reducer). |

## 6. Linux rigs — still green with the same commit

Built from the same tree (`8992f33`) with `PcdSse42HvLinuxDropIoApic=TRUE`
(committed default is FALSE, which is Windows-correct and panics Linux), in a
private package, and run on the unchanged Linux rigs:

| rig | wall | result |
|---|---|---|
| OVMF, 2 CPUs (`run_p_Ovmf_wl_ovmf`) | 94.6 s, marker stop | `Run /init`, `smp: Brought up`, `switching to x2apic ops`, **KAT PASS 73 / FAIL 0**, `x2APIC self-test OK`, `S3 ARMED`, `MADT built: 2 type-9`, no VM-entry failure, no triple fault, no panic, no reset |
| Clover, 2 CPUs (`run_wl_Clover_wl_clover`) | 113.3 s, marker stop | `Run /init`, `smp: Brought up`, `smpboot: Total of 2 processors activated`, **KAT PASS 73 / FAIL 0**, `x2APIC self-test OK`, `S3 ARMED`, `MADT built: 2 type-9`, no VM-entry failure, no triple fault, no reset |

Driver artifact for the Linux rigs: `bochstest/Sse42HvDxe_wl.efi`, 270,880 B,
sha256 `BB589CA603519F361FECA63FB1EA31C8FE52769A990A8EBE40E0921D647B4173`,
container `bochstest/lb_wl.bin` sha256 `120B2811EFC0DA80DE54379D693E517AC750E112D09724F2C90E8FD8A236DF3D`.

(The first Clover attempt in this session died in 1.6 s with Bochs
`PANIC: Identify: Sector Size of 0 is in error`: two agents' Clover runs both
use `run_p.ps1`'s shared `clover_p.img`, so the image was being copied while
Bochs read it.  The green Clover run above uses a private config/image
(`bc_wl_clover.txt`, `clover_wl.img`, `wpe_clover_run.ps1`) and is unaffected.)

## 7. Artifacts

| file | sha256 |
|---|---|
| `out/Sse42HvDxe_RELEASE.efi` — canonical `tools/build_efi.ps1 -Target RELEASE` from `8992f33` (production PCDs: `LinuxDropIoApic=FALSE`, S3 armed) | `307A4433B1B3EE4FF09543016CD114C00E6FE2A358D8F6578C2BABFC9B63A257` |
| `bochstest/Sse42HvDxe_w2.efi` — the binary actually exercised by the WinPE runs (same sources, private package path, so the embedded build path differs) | `F7DE216F8AFA90E8375123561043E5829DBEE78AD6ED3EE3099A41CB7C9EA36D` |
| `bochstest/lb_w2_drv.bin` — container (hv only, kernel_size=0) used by the WinPE runs | `6E5C36A9CB4AC7613CE02CD112606993FE450C0F830316B3AFC89B6513048569` |
| `bochstest/Sse42HvDxe_wl.efi` — Linux rig build (`LinuxDropIoApic=TRUE`) | `BB589CA603519F361FECA63FB1EA31C8FE52769A990A8EBE40E0921D647B4173` |
| `bochstest/lb_wl.bin` — Linux container (hv + kernel) | `120B2811EFC0DA80DE54379D693E517AC750E112D09724F2C90E8FD8A236DF3D` |
| `bochstest/OVMFW.fd` (private OVMF with SataControllerDxe) | `231C9D414682EA34CE8C04C4FD39215702E965F97B11715CDC53EC59FE058F82` |
| `bochstest/winpe_usb2.img` | `C9C28782DD4FF998C4F7769CBB968EBD2A5CAED3CBFA042F2DFF072B12D94E2C` |
| WinPE ISO | `F4803EC30F6F3023285F0F50339E4BD3A01CE7A31DE5686E4673D99E6424EC32` |

Run records (wall time + exit code + budget state beside every log):
`bochstest/wpe_<tag>.meta.txt`, with the serial captures and Bochs logs tagged
by the same `<tag>`:

| tag | wall | exit | outcome |
|---|---|---|---|
| `sata2` | 240.0 s | -1 (budget) | ISO/CD: BDS → cdboot → key injected → `Loading files...` → bootmgr returns `Time out` |
| `disk1` | 150.2 s | -1 (budget) | FAT disk, first image: BDS rejects subsystem-16 `BOOTMGR.EFI` (`Expand … -> <null string>`, `Not found`) |
| `disk2` | 220.7 s | **-1073741819** | FAT disk, subsystem-10 boot manager: `bootmgfw.efi` runs, then guest executes at 0xA0000 → Bochs `>>PANIC<< prefetch: … vetoed direct read` |
| `hv1` | 300.2 s | -1 (budget) | with driver: **blocker 1** — `VM-entry failure: basic=33`, Bochs `VMENTER: Guest State PDPTRs Checks Failed` |
| `hv2` | 360.5 s | -1 (budget) | with the fix: **blocker 2** — `GUEST TRIPLE FAULT rip=0x6D0FA5`, machine resets and boots again |
| `wl_ovmf` | 94.6 s | -1 (marker) | Linux OVMF green (table above) |
| `wl_clover` | 113.3 s | -1 (marker) | Linux Clover green (table above) |

## 8. What this report does *not* claim

* It does **not** claim the Windows 11 kernel ever executed.  There is no
  Windows-side kernel output at all: WinPE's kernel/`winload` never announced
  itself on any channel, and the only Windows-side evidence is the boot
  manager's own firmware-console text and the screen.
* The panic/triple-fault analysis of blocker 2 is from the hypervisor's dump
  plus Bochs' log.  The Windows side could not confirm it (nothing to confirm
  it with yet: no EMS, no KD, no kernel).
* Bochs' VMX is not hardware: the `VM_ENTRY_LONG_MODE` bit lives at bit 9 in
  this model (as our `Vmx.h` already encodes), and `GUEST_IA32_EFER` (VMCS
  field 0x2806) does not exist, so its VMWRITE always fails by design.  Every
  conclusion above is tagged with which of the two produced it.
