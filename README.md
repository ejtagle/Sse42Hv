# Sse42HvDxe

[![Ko-fi](https://img.shields.io/badge/Ko--fi-Support%20me-FF5E5B?logo=ko-fi&logoColor=white)](https://ko-fi.com/ejtagle)

![The Sse42Hv project logo: a gold and green circular emblem on a dark circuit-board background](docs/logo/social-preview.png)

*Project logo, AI-generated with Google Gemini and supplied by the project
author; provenance and the licensing caveat are in
[`docs/logo/README.md`](docs/logo/README.md).  It is an asset, not a
verification result.*

![The Sse42Hv boot manager at 1024x768: the logo, the hypervisor status block, the volume/entry table, the styled key line and the centred countdown](docs/screenshots/bootmenu-1024x768x32.png)

*What the boot manager looks like on a legacy-BIOS machine: one screen, the
two Helvetica faces, the volume/entry table, the countdown and the two-line
footer, with the `[A] Install` / `[C] Config` key runs of the current build.
Captured through Bochs patch `0008`; provenance and the
`HYPERVISOR BYPASSED` banner are in
[`docs/screenshots/README.md`](docs/screenshots/README.md), and the install,
verify and settings screens are embedded in
[`docs/INSTALL_FLOW.md`](docs/INSTALL_FLOW.md).*

A hypervisor that runs as a UEFI DXE driver and uses virtualization to present a
CPU that looks newer than the silicon actually is.  There are **two backends in
one image**: the **Intel VT-x** backend is the shipping one (Core 2, 45/65 nm,
and the NetBurst family the gate admits); the **AMD-V (SVM)** backend for K8/K10
is selected at runtime on an AuthenticAMD CPU (`hw/platform/Sse42HvBackend.h`; the CPU gate
reads the CPUID vendor string and installs exactly one backend).  Under AMD-V
the required `boot-linux-amd` arm boots Linux 6.10.14 to `/init` with 2 CPUs
(the OS starts its own AP, `GUEST: online=[0-1]`), `boot-linux-amd-s3` completes
the full S3 cycle, and the WinPE S3 / AMD-V cell is required; the launch reaches
the payload marker on 1 and 2 CPUs in Bochs, and the launched guest intercepts
`#UD`, so the emulator is active on the OS-facing CPU.  **No AMD board has run
it**: the backend is Bochs-only.

> The processor features this driver advertises are provided by **software
> emulation, not by the hardware**.  `NOTICE` lists them one by one, and
> condition 3 of the driver licence requires a distributor to disclose that.
> See [Emulated features and disclosure](#9-emulated-features-and-disclosure).

**[`docs/CAPABILITIES.md`](docs/CAPABILITIES.md) is the single current answer to
"what does this do today"**: every component by the four states *shipping ·
board-verified · emulation-proven · unproven-on-hardware*.  This README is the
front page; where it and the capability page disagree on a component's state,
the capability page and the evidence it links win.

> **The board has run the driver and the VT-x path; it has not booted an OS.**
> The recorded board results are the KAT gate refusal and its fix
> ([`docs/V60_KAT_XSAVE_LEGACY_FDP.md`](docs/V60_KAT_XSAVE_LEGACY_FDP.md)), the
> native-USB `[U]` block devices and the `BlockSize=0` fix,
> the INT13 volume ([`docs/INT13_BOARD_PROBE.md`](docs/INT13_BOARD_PROBE.md))
> and the PCI/USB enumeration
> ([`docs/PCI_USB_ENUMERATION.md`](docs/PCI_USB_ENUMERATION.md)).  There is
> still no board result for a CMOS write, a real `rdmsr` confirmation, a real
> flash read, an S3 cycle or a completed OS boot.  The two-track table in
> [§8](#8-project-status) says which column each claim belongs to.

The **project wiki** (<https://github.com/ejtagle/Sse42Hv/wiki>) is a guided tour
of the design and the current status: the architecture, the emulated
instructions, the boot chain, the install flow, the tools, and what verification
does and does not prove.  Its sources are in [`docs/wiki/`](docs/wiki/README.md)
and are reviewed and diffed with the code; where the wiki and this file disagree,
this file is authoritative.

## Download: the legacy-BIOS USB boot image

Every green `master` publishes a **bootable USB image** for legacy-BIOS
machines, built by CI from that commit and probed in Bochs/SeaBIOS (as a USB
mass-storage device and as an ATA disk) before it is attached:

**[github.com/ejtagle/Sse42Hv/releases/latest](https://github.com/ejtagle/Sse42Hv/releases/latest)**
- asset `Sse42Hv_BootUSB.img` (+ `.sha256`), tag `usb-<date>-<short-sha>`.
- the same image compressed, `Sse42Hv_BootUSB.img.zip` or
  `Sse42Hv_BootUSB.img.xz` (each with its own `.sha256`), for a ~1 MiB download
  instead of 257 MiB.  Rufus writes either archive directly in DD mode; the
  plain `.img` stays the canonical artifact, and `.img.sha256` describes the
  uncompressed bytes.  Both routes are spelled out in
  [`hw/release/README.md`](hw/release/README.md) ("Compressed downloads").

Write it **in raw/DD mode** (Rufus: choose the `.img`, keep *DD image*; Linux:
`dd if=Sse42Hv_BootUSB.img of=/dev/sdX bs=4M conv=fsync`).  Rufus also accepts
the `.zip`/`.xz` archives directly - it decompresses them into the same DD
write - and extracting an archive and writing the `.img` it contains is always
safe.  The chain is

```
BIOS -> MBR -> FAT32 boot sector -> EFILDR20 (patched DUET, our firmware) ->
Sse42Hv Boot Manager (\EFI\BOOT\BOOTX64.EFI) -> loads \Sse42HvDxe.efi FIRST ->
the boot loader you select -> its ExitBootServices -> deferred VMLAUNCH
```

The boot manager refuses to boot anything if the hypervisor does not come up
(`DRIVER FAILED - not starting anything`), then lists every bootable EFI loader
it can find (`\EFI\BOOT\BOOTX64.EFI`, Windows, Ubuntu/Fedora/Debian/openSUSE
shims and grubs, rEFInd, systemd-boot, a UEFI shell) with its volume, size and
path, and boots the first entry after a 10 s timeout.  The status block above
the menu shows the hypervisor as live (KAT passed, VMXON done), the logical CPU
count from the MADT and whether S3 is armed (`\_S3` still in the DSDT).

The image contains **only this project's code plus BSD-licensed DUET**: no
WinPE, no Microsoft file, freely redistributable.  It is 257.5 MiB because
FAT32 requires at least 65525 clusters and the driver's NV store needs 4 KiB
clusters - the arithmetic is in [`hw/release/README.md`](hw/release/README.md).

## What works today

The one-page answer is [`docs/CAPABILITIES.md`](docs/CAPABILITIES.md).  The
short version separates what ships from what has only been proven in the
emulator, from what the board has actually done, and from what no board has
done yet:

| Component | Shipping | Emulation-proven | Unproven on hardware |
|---|---|---|---|
| Intel VT-x backend | **yes** (all five profiles) | KAT `269/0`, deferred VMLAUNCH, BIOS/UEFI boots, Linux and WinPE guests, install/repair/uninstall | **partly**: the board ran the driver and the VT-x path, and reached Windows' boot logo, then hung (`§8`, board-observed).  No completed OS boot |
| AMD-V (SVM) backend | **Bochs-only, runtime-selected**: one image carries it (the AMD-V back-end is compiled in unconditionally; no supported build omits it); the CPU gate installs it on a usable AMD-V part | minimal `VMRUN`, M2/M3a/M3b, `EVENTINJ`, decoder, CR policy, MSR/I/O policy and the M3 marker on 1 and 2 CPUs (`launch exits=809`; 2-CPU `=1171`) in Bochs; the launch VMCB intercepts `#UD` (`BIT6`), so the guest-side proof gets `enabled=1 of 2` MADT entries, `SSE4.2=0`, `popcnt=13`, `crc32c=0x92A950E4` and `AP proof PASS` from the emulator; the required `boot-linux-amd` / `boot-linux-amd-s3` arms boot Linux 6.10.14 to `/init` with 2 CPUs and complete an S3 cycle; the WinPE S3 / AMD-V cell is required | NMI/SMI delivery beyond the measured timer path, a fourth suspend/resume cycle, the VT-x LAPIC-base assumption, no K8/K10 board |
| Instruction emulation | **yes** | per-encoding KATs and the VMX guest self-test; POPCNT/CRC32 through the SVM path | **partly**: the KAT ran on the board and caught a bad vector (`XSAVE_LEGACY_FDP`, `V60`); the guest path's use on silicon is not independently captured |
| Installer and boot menu | **yes** | GPT/ESP install, repair, uninstall, FAT16 refusal, deep rescan | no real ESP, and the installer has not run on the board; the **menu** has, and the reported screen is analysed in `INT13_BOARD_PROBE.md` (its `[D]` page has not been photographed) |
| VT-enable flow (`[V]`, then `[Y]`) | **yes** | offer, one-bit write, cold reset, both `reverted` and `took effect` reports | **no CMOS write, no `rdmsr` confirmation** |
| BIOS analyser | **yes** (inside the boot menu) | four firmware families: AMI, Award (25-byte item record and record-offset route) and Phoenix/TrustedCore; 1228/1287 Intel images and 33/34 AMD ROMs answer; TrustedCore is recognised, unpacked and refused by name (`REFUSED_TC_GATE_NOT_VM_CR`) | the derived bit has never been compared with a live menu; the TrustedCore token→CMOS map is not decoded |
| SPI reader (rungs 0-3) | **yes** (inside the `[V]` flow) | ICH7, AMD SB and nVidia MCP each read a synthetic flash byte-identically | **no real flash read** |
| Release image | **yes**, from a green `master` | built from the commit, structurally verified, booted over OHCI USB and ATA | the published image **has** run on the board (`V60`); no physical stick has been written by CI |

> **No board result exists for: a CMOS write, a real `rdmsr` confirmation, a
> real flash read, an S3 cycle or a completed OS boot.**  The board results that
> do exist are the ones listed above and in [`§8`](#8-project-status).

## Installing: from no OS to a disk that boots without the stick

The image above boots a machine that has no OS.  Getting an OS **installed** and
then booting it **from the disk** through this project's chain - no stick in the
drive afterwards - is a second, separate flow: the OS must install in **UEFI**
mode (GPT plus a FAT32 ESP), and then the boot manager's `A` screen writes stage
1 into the disk's protective MBR, DUET's boot sector into the ESP and the four
chain files onto it, reading every byte back before it reports success.

The procedure, what each step looks like, and what the feature deliberately does
**not** do (Windows 11 Setup's TPM 2.0 / Secure Boot / CPU checks, and why this
project does not emulate them; blank-disk partitioning) is
[`docs/INSTALL_FLOW.md`](docs/INSTALL_FLOW.md).  It is not Windows-specific: any
OS that installs in UEFI mode and creates a FAT32 ESP works the same way.  The
flow is verified in **emulation only** - see
[Project status](#8-project-status) for the authoritative list of what has and
has not run on hardware.

## 1. What it is

`Sse42HvDxe` is a single X64 UEFI driver (`Sse42HvDxe.inf`, module type
`DXE_DRIVER`, entry point `Sse42HvDxeEntry`).  It enters VMX root before the
operating system loader starts, keeps the booting CPU there through the firmware
boot, and launches the operating system as a VMX guest on hardware that has no
EPT, no VPID and no Unrestricted Guest; it intercepts the `#UD` exceptions the
real CPU raises for instructions it does not implement, emulates those
instructions, and synthesizes the CPUID leaves and MSRs the guest expects.  The
result is a guest-visible CPU with POPCNT, SSE4.2, XSAVE/OSXSAVE and (on parts
that lack it) SSE4.1, while the host is a 2008-era Core 2.  The driver hides
VT-x from the guest, sets the hypervisor-present bit, and identifies itself as
`Sse42HvDxe` (`hw/cpuid/Cpuid.c`, `hw/platform/Internal.h`).

### The two backends

The product is the instruction emulator and the policy around it; the backend is
the container that enters a guest, saves its state, dispatches exits and restores
the host.  There are two containers:

* **Intel VT-x (shipping).**  VMCS, `VMXON`/`VMLAUNCH`, EPT-less shadow paging,
  the `CR0.PG` illusion, INIT/SIPI handling and the relocated host image.  This
  is what the five shipping profiles build and what every release image boots.
* **AMD-V / SVM (Bochs-only, runtime-selected).**  `VMCB`, `VMRUN`, the
  architectural `VM_HSAVE_PA` host-state page, `EVENTINJ`, the instruction-length
  decoder, the CR intercept policy, the MSR/I/O permission maps, the deferred
  launch and the OS-AP CPU-set pin (`docs/SVM_DESIGN.md` §15.12-§16).  The work
  is merged on `master` and the **one image carries both back-ends**
  (the AMD-V backend is compiled in unconditionally; no supported build
  omits it): the CPU gate selects the AMD-V backend on a usable
  AuthenticAMD part and installs it.  The `SSE42HV_SVM_SELFTEST=1` evidence
  build runs the M1..M3c cascade on the Bochs K8/K10 models and reaches the
  payload marker on 1 CPU (`launch exits=809 = 9/796/4`) and 2 CPUs
  (`=1171 = 20/1142/9`), with `MpInitChangeApLoopCallback() done!`.  **The
  launch VMCB
  intercepts `#UD`** (`InterceptExceptions` bit 6), so a `POPCNT` in the
  OS-facing guest takes the emulator, not the firmware's X64 `#UD` dump.  The
  guest-side proof, run as the launched guest, reads `enabled=1 of 2`,
  sees `CPUID.1H:ECX[20]=0` and still gets `popcnt(0x12345678)=13` and
  `crc32c(0x9ABCDEF0,0x11223344)=0x92A950E4`, then prints `AP proof PASS`.  The
  required Linux and WinPE CI cells pass; no K8/K10 board has run it.  The VT-x
  2-CPU arm completes as well (`why=ebs total=155`, marker).

The emulator, the KAT battery, the CPUID/MSR overlays, the guest page-table
walker, the APIC/MADT/S3 policy, the panic screen and the whole boot/install
toolchain are CPU-agnostic and reused by both backends.  The honest split, with
line counts, is [`docs/SVM_DESIGN.md`](docs/SVM_DESIGN.md) §3.

### The installer and the boot menu

The release image boots to a **boot manager**, not directly to an OS.  The menu
loads `\Sse42HvDxe.efi` first, checks that the hypervisor is live, and refuses to
start anything if it is not (`DRIVER FAILED - not starting anything`).  Only then
does it list the volumes and loaders it can find and boot the selected entry
after a 10 s timeout.  Its keys are:

| Key | What it does |
|---|---|
| `A` | **Install**: scan the GPT disks, refuse anything it cannot prove safe, write stage 1 (446 bytes of the protective MBR), the ESP's boot sector and the four chain files, reading every byte back. |
| `V` | **Verify only** on the install screen; install/repair never writes without the operator's confirmation. |
| `I` / `U` | **Install/repair** and **uninstall** from the stick; repair is a no-op when nothing differs. |
| `R` / `Esc` | **Deep rescan**: `ConnectAllDrivers()` then `RemountVolumes()`, so a medium whose contents changed under a live device is re-read. |
| `C` | **Settings**: timeout and default entry in `\SSE42HV\BOOTMENU.CFG` on the menu's own medium. |
| `D` | **Diagnostics**: the enumeration facts (block devices, simple-file-system handles, FAT32/FAT16, loaders, bypass verdict). |
| `[V]` then `[Y]` | **Enable virtualization**: show the derived NVRAM bit and plan; `[Y]` writes, `[Esc]` cancels.  See below. |
| `[O]` then `[Y]` | **Hypervisor-bypass override**: a separate, deliberate pair that boots the selected entry *natively* when the driver refused.  It is not the VT-enable flow, and its status line says the emulation is not active. |

The **enable-virtualization flow** exists for the branch where the CPU has
hardware virtualization but the firmware has locked it off.  It reads the BIOS
ROM through the read-only ladder and derives the setup bit from the image (AMI's
setup token → MSR-`0x3A` writer, Award's item record or record-offset table,
Phoenix/TrustedCore's `TEMPLAT` token — which on the measured HP images writes
`0xC0011000`, not `VM_CR`, so it refuses by name — or AMD's `VM_CR` writer),
dumps the 256-byte CMOS to `\SSE42HV\CMOS_<date>_<time>.BIN`, verifies every
checksum it will rewrite, re-reads the target bytes, prints the dry-run plan and
writes **one derived CMOS bit plus the checksum bytes that cover it** only after
`[Y]`.  It then reads back, re-verifies, writes an attempt record and performs a
**cold reset**, never a warm one.  The next boot reports one of three outcomes:
the NVRAM change took effect, the firmware reverted it, or the firmware cleared
the bit and reloaded defaults.  The offer text says this is **best-effort** and
that a firmware that rejects the change will load its defaults and revert it
without harming data.  The full contract is
[`docs/VTX_ENABLE_FLOW.md`](docs/VTX_ENABLE_FLOW.md); the decisions and refusals
are in [`docs/CMOS_TOGGLE_DESIGN.md`](docs/CMOS_TOGGLE_DESIGN.md).

> **The flow has never written a real CMOS byte.**  Its evidence is Bochs, with
> `BX_FEATURE_CONTROL=locked` and patch 0013's `BX_CMOS_SEED`/`BX_CMOS_SAVE`
> NVRAM model: the offer, write, read-back, cold reset and both `reverted` and
> `took effect` reports are measured, but on a model, not on the board.

### The BIOS analyser

The `[V]` flow is driven by a pure C analyser
([`hw/bios/vtx_rom_analyse.c`](hw/bios/vtx_rom_analyse.c)) fed by a read-only
flash reader with four rungs
([`hw/bios/vtx_rom_read.c`](hw/bios/vtx_rom_read.c)):
rung 0 the `4 GiB - size` memory alias, rung 1 Intel ICH7 (`RCBA + 0x3020`),
rung 2 AMD SB (`0:14.3` FIFO) and rung 3 nVidia MCP (SMBus/GPIO bit-bang).
Rung 0 is preferred; if no alias candidate validates, the PCI IDs select
**exactly one** SPI backend, and an unknown chipset is a named refusal with no
MMIO write.  The analyser turns the image into `(CMOS bank, index, bit, mask)`
and a checksum status, or refuses by name; it never guesses.

It recognises **four firmware families**, and the outcome differs by family:
**AMI AMIBIOS8** (the setup token followed to the MSR-`0x3A` writer), the
**Award 6.00PG 25-byte item record** (in the F-segment), the **Award
record-offset route** (the image's own `_ITEM.BIN`/`_EN_CODE.BIN` and the
embedded page table, with no F-segment) and **Phoenix/TrustedCore** (the
WinPhlash `.WPH` image, its BCP module chain, LZINT decompression and the
`TEMPLAT`/`STRINGS` setup item).  AMI and Award
derive a wide coverage of the corpus.  TrustedCore is implemented, but it
**refuses with evidence rather than deriving a bit**: on the three HP `sp48125`
images the real `Virtualization Technology` item's token `0x0120` is consumed by
code that writes MSR `0xC0011000` bit 12, and no `VM_CR` (`0xC0010114`) access
exists in the 34 decoded modules or in the raw 1 MiB — so the "HP locks
AMD-V with `SVMDIS|LOCK`" claim is not supported by these images, and the
analyser returns `REFUSED_TC_GATE_NOT_VM_CR` instead of a guessed bit.  The
TrustedCore token→CMOS map is not decoded, so a TrustedCore image that *did*
write `VM_CR` would stop at `REFUSED_TC_TOKEN_UNRESOLVED`; that is the open gap.
The evidence and the reason codes are in
[`docs/TRUSTEDCORE_VTX_ANALYSIS.md`](docs/TRUSTEDCORE_VTX_ANALYSIS.md).

The measured Intel corpus is **1287 in-scope legacy BIOS images (1288 cores) from
10 vendors**: **1228 images (95.4%) answer**, **59 refuse** — 13 evidenced true
negatives, 2 defective ORIG images and 44 named gaps, 28 of them one
conservative AMI width gate.  The K8/K10 AMD batch answers **33 of 34** ROMs.  No
ROM, decoded module or F-segment dump is committed, and the hardware comparison
(the live menu, a CMOS dump, `rdmsr(0x3A)` or `rdmsr(0xC0010114)`) has not been
made on any board.  The numbers and every refusal:
[`docs/VTX_ROM_CORPUS_VALIDATION.md`](docs/VTX_ROM_CORPUS_VALIDATION.md) §13-§15,
[`docs/VTX_ROM_ANALYSER.md`](docs/VTX_ROM_ANALYSER.md),
[`docs/AMD_SVM_ROM_ANALYSIS.md`](docs/AMD_SVM_ROM_ANALYSIS.md).

### Startup banner, splash and support page

The driver's entry point prints a five-line ASCII identity banner on rows 2-6,
straight to `gST->ConOut` **and** to the `0xB8000` text buffer on every profile,
with one `DEBUG_ERROR` mirror so a COM2 capture shows the same identity:

```
Sse42HvDxe - software-emulated SSE4.2/POPCNT/XSAVE for Intel Core 2
Version 0.59 build <commit>
Copyright (c) 2026 Eduardo Jose Tagle
Emulated features, not hardware capabilities - see NOTICE
Support the project: https://ko-fi.com/ejtagle
```

The version is the static phase label `0.59` plus the short commit that the
CI/release build scripts bake from `git rev-parse --short HEAD`; a build that
does not run those scripts says `unversioned` rather than inventing a version.
The banner adds no stall and runs before the CPU gate and before any VMX work.
It cannot mask a failure: a CPU-gate refusal, KAT failure or panic paints its
own screen over the whole display.

The boot manager shows a **graphical splash** only after it has loaded the
driver and checked its status (driver-first, fail-closed), then a support page
on `S` with the full "Support the Project" text.  The logo is the real project
asset (cropped and reduced by `tools/mk_logo.py`), 256 px at 1024x768 and
200 px at 800x600; below 800x600 the scaled text is kept and the logo omitted.
Without GOP or VBE the menu and the support page stay in the 80x25 text
console.  The support text is ASCII: the heart and coffee emoji are replaced by
an `=` rule and `*` bullets, and the accented `e` is transliterated, because
the console code page and the 8x16 font cannot render them.

The support page keeps the requested **Windows 11 24H2+** wording.  Sections 7
and 8 identify the verified Windows target as **25H2 WinPE**, and no full
Windows installation has been verified; the banner itself makes no OS-support
claim.  The two statements are reported here, not silently reconciled.

## 2. Why it exists

The concrete goal is to run **Windows 11 25H2 x64** on a **2008-era Core 2 Duo
(Wolfdale)** — the target board is an ASUS P5G41T-M LX (G41 + ICH7, AMI legacy
BIOS, no UEFI), and the board used for the hardware runs carries an **E7500**
(Wolfdale-3M, 45 nm Penryn core, 2.93 GHz, a 2009 part).  E8400/E8500/E8600 are
the same Wolfdale/45 nm class and are the parts
`hw/docs/project/PRODUCTION_PLAN.md` names as the target; the E7500 is the CPU
that was actually used.

Windows 11 25H2 treats **POPCNT** and **SSE4.2** as hard requirements, and its
loader also requires **XSAVE/OSXSAVE** and does not reach the kernel without
them (`hw/cpuid/Cpuid.c`, `hw/emu/Xsave.c`).  A Wolfdale has **SSE4.1** but none of POPCNT,
SSE4.2 or XSAVE; the silicon predates the whole XSAVE architecture and raises
`#UD` for XSAVE/XRSTOR/XGETBV/XSETBV.  It does have Intel 64 and VT-x.

So the problem is not "run an OS in a VM".  The problem is that the OS's own
instruction stream contains instructions the CPU cannot execute, before any OS
driver could possibly work around them.  The driver's approach is to let those
instructions fault, emulate them, and tell the OS through CPUID that they exist —
which is only honest because the emulator implements the whole feature set it
advertises.  A bare Wolfdale cannot boot Windows 11 25H2; under this driver the
25H2 kernel has reached a WinPE command prompt, which is the furthest verified
point (see [Project status](#8-project-status)).  A full Windows 11 installation
has not been demonstrated on any hardware.

The same problem exists on the AMD side.  A K8 rev F (Windsor/Orleans/Brisbane/
Tyler) or an early K10 has AMD-V but no POPCNT on K8, and no SSE4.1/SSE4.2 on
either; K10 adds POPCNT but still no SSE4.1/SSE4.2.  The instruction emulator and
the CPUID/MSR policy are exactly the same; only the container changes from a
VMCS to a VMCB.  That is why the AMD-V backend is being built as a twin rather
than a second product: [`docs/SVM_DESIGN.md`](docs/SVM_DESIGN.md) is the design
and the honest status.  It **ships as code** in the same image - the CPU gate
installs it on an AuthenticAMD part with usable AMD-V - but it has only ever
run in Bochs and has never run on a K8/K10 board.

The AVX-class register file is deliberately *not* part of the claim: XSAVE is
advertised with an x87+SSE state model only (XCR0 mask `0x3`, 576-byte area,
XSAVEOPT), and `XSETBV` of XCR0 bit 2 or 3 raises `#GP` (`hw/emu/Xsave.c`).  The driver
will not promise YMM/ZMM state the silicon cannot hold.

### The design contract: add, preserve, hide

The goal is the author's own, and it is a constraint on every change, not a
slogan:

> *"allow booting adding the missing features, trying not to remove or hide
> anything that the hardware already offered, unless it is impossible to offer,
> or it collides with making newer OSes boot and work reliably"*

> *"It adds missing features, does not remove them (unless it is absolutely
> impossible to support them, but, until now, that was never the case)"*

Read as a contract, it has **three tiers**, and each tier has a check:

| Tier | What it covers | How a change is checked |
|---|---|---|
| **1. Add** | What the OS requires and the hardware lacks: SSE4.2, POPCNT and XSAVE/OSXSAVE everywhere, SSE4.1 on 65 nm parts. | The boot KAT replays oracle-pinned vectors for every emulated instruction (the SSE4.1 and PCMPxSTRx tables come from a separate model and are audited against hardware), the guest self-test runs in VMX non-root, and an OS accepts the CPUID bits and boots.  A bit is advertised only when the mechanism behind it exists - the "withdrawn" list in `hw/cpuid/Cpuid.c` is the other half of this rule. |
| **2. Preserve** | Everything the machine already had: **S3, every CPU, USB, the BIOS's INT13 path, the ACPI tables** (MADT/DSDT/SSDT/FACS), **SMBIOS**, the **ACPI MCFG/IOMMU surface** (none on this platform) and **device enumeration**. | The feature still works **with the hypervisor active** - the same marker, log line or screen the bare machine produces, with the backend named.  The `[D]` page, `docs/CAPABILITIES.md` §2 and its two-track table name the observable for each one. |
| **3. Hide** | The machine's own features that collide with booting or reliability, plus the emulated extras deliberately not published for performance (the four-state taxonomy below separates the two); each with its reason written down next to it. | The test is "does the OS **and** the machine still work", not "is the bit clear".  Hiding a feature the OS would otherwise use and then fault on is a **bug**, not a policy - which is why PCID and TSC_DEADLINE are masked instead of left advertised-but-unhonoured. |

The three tiers are what the project owes the machine.  The state of one
**CPUID bit** is a separate question with four answers, and the answer fixes the
reversal condition - a hide is not automatically a collision:

| State | Why the bit is where it is | Which bits | What would change it |
|---|---|---|---|
| **1. Publish** | The OS **requires** it and cannot substitute for it. | SSE4.1/4.2, POPCNT, XSAVE/OSXSAVE. | Nothing - there is no choice. |
| **2. Hide for performance, and still emulate** | The OS does not require it and applications have their own implementations, which are much faster than a path that takes a VM exit per instruction, so publishing the bit would steer them onto this driver's emulated path.  The emulation stays as a **safety net** for software that runs the instruction without checking CPUID, which would otherwise `#UD`. | AES-NI, PCLMULQDQ, MOVBE, RDRAND. | A **performance** decision, so it is reversible - but only by a path that removes the per-instruction exit: the instruction executes natively on the host, an architectural or hardware assist, or a VMM mechanism that lets it through.  A faster emulator cannot qualify, because the exit remains on the path. |
| **3. Hide for conflict** | Publishing it would break the OS, the machine, or the promise the bit itself makes: a **named** collision. | VMX (no nesting), PDCM (no MSR `0x345`), x2APIC (no IOMMU; measured `0x5C`), PCID and TSC_DEADLINE (promised, then contradicted or `#GP`), RDSEED (an entropy promise the DRBG cannot keep). | Remove the named collision. |
| **4. Absent** | The silicon does not have it and no mechanism exists behind it. | V_NMI, AVIC, AVX/AVX-512 beyond XCR0 `0x3`. | A CPU/board that has it **and** a backend that can hold its state. |

A tier-2 hide and a tier-3 hide are different claims.  Tier 3 is **correctness**:
publishing the bit without removing its collision is a bug.  Tier 2 is
**performance**, and the performance claim is not an assumption: it is
arithmetic.  Every instruction of a hidden feature that a program executes is
trapped, so it costs **at least one VM exit**; a VM exit/entry round trip costs
thousands of cycles on any implementation of the architecture, while the native
instruction it stands in for costs a handful.  The comparison is decided by the
exit, not by the emulator's efficiency, and the tree's recorded exit figure
points the same way: **204.1 µs of host wall time per emulated `PCMPISTRI` exit**
on the Bochs/OVMF rig, with 28,174 guest emulated ticks per exit
([`docs/V35_EXIT_PROFILE.md`](docs/V35_EXIT_PROFILE.md) §3).  That figure is a
Bochs measurement, not silicon, and is cited only as corroboration - the
conclusion **does not require a silicon measurement to hold**.  A silicon
measurement would quantify the gap, not decide it.

One consequence is stated in full in
[`docs/CAPABILITIES.md`](docs/CAPABILITIES.md): with the tier-2 instruction sets
hidden, a byte sequence that raised `#UD` on a real Penryn can execute.
That is architecturally acceptable, because `#UD` on an unimplemented opcode is
**not a contract**: CPUs evolve by adding instructions, so no OS may rely on a
specific encoding staying invalid, and software must test the CPUID bit.  What
*would* be a deviation is changing the behaviour of a **documented** instruction,
or returning a wrong result from one - that is a correctness bug, and the KATs
exist to catch it.

The hides in force, their collision or performance reason and what would expose
each one are tabulated, with its tier, in
[`docs/CAPABILITIES.md`](docs/CAPABILITIES.md#the-hides-and-why).  The two cases
that remove something this silicon actually offers are `VMX` (no nesting) and
`PDCM` (MSR `0x345` is not emulated); the AES-NI/PCLMULQDQ/MOVBE/RDRAND group is
tier 2 - features the silicon never had, emulated, and deliberately left
unpublished.

### No impossibility has been accepted

Every apparent impossibility so far was resolved without giving up a feature the
project needs - by finding the mechanism, or by moving the claim to where it is
true:

| apparent impossibility | what resolved it |
|---|---|
| SVM has no SIPI/`STARTUP` intercept | `INIT` **is** interceptable (`00Ch` bit 3, exit `0x63`), and the parked AP is started from the sender's resolved `VV` (scan -> cache -> capture -> pin); the dropped follow-up SIPI is the designed `[AP-INIT-63-SIPIDROP]` (`docs/SVM_AP_CASCADE.md`, `AGENTS.md` §3). |
| no IOMMU, therefore no x2APIC | x2APIC is a **platform** claim, made only where the MADT and the APIC MSRs really are x2APIC (the opt-in `x2` profile); the shipped profile keeps the firmware's type-0 MADT and the real `0xFEE00000` page, with bit 21 clear.  On G41 with Windows the claim is a measured collision (`0x5C`, component `"Iommu"`), i.e. a justified tier-3 hide: the platform cannot provide remapping, which is a hardware fact, not a missing mechanism in the driver (`Sse42HvDxe.dec`). |
| the AP's start vector cannot be read on demand | the sender's ICR write is captured on **one** exit ("one exit buys the capture", `docs/SVM_ICR_CLOCK.md`), and the cascade falls back if it is missed. |
| S3 on SVM | the FACS waking-vector hook and a **package-reset** model: the stub rebuilds `VM_CR`/`EFER.SVME`/`VM_HSAVE_PA`, re-parks every AP, invalidates the `VV` cache and `VMRUN`s at the guest's own stashed vector (`docs/S3_SVM_AP_RESUME.md` §2-§3). |

So **a claim of impossibility needs evidence, not a failed attempt** - and, by
the same rule, "the bit is clear" is never evidence that a hide is right: the
collision has to be named.

## 3. What it does

### CPUID virtualization

Every guest CPUID exits and is answered from the host's real CPUID with the
feature bits patched (`hw/cpuid/Cpuid.c`): SSE4.1 (bit 19), SSE4.2 (20), POPCNT (23) and
XSAVE (26) are set; OSXSAVE (27) is derived from the guest's virtual
`CR4.OSXSAVE`; VT-x (5), AES-NI (25), PCLMULQDQ (1), MOVBE (22), RDRAND (30) and
the AVX/AVX-512 bits are cleared.  The maximum basic leaf is raised to `0x0D` so
the synthesized topology leaf `0x0B` and XSAVE state leaf `0x0D` can be read.
*Why:* the OS makes its instruction-set decisions from these bits, and a bit
that is advertised but not implemented becomes a `#UD` in code that CPUID told
the OS was legal; leaving VT-x visible would make Windows try to nest Hyper-V/VBS
on a CPU that cannot.  The clears are not one policy: the four-state taxonomy in
[§2](#the-design-contract-add-preserve-hide) separates the collision hides
(VT-x, PCID, TSC_DEADLINE), the absent AVX state, and the tier-2 performance
hides whose emulation is kept (AES-NI, PCLMULQDQ, MOVBE, RDRAND).

### MSR virtualization

The MSR bitmap passes through the MSRs Wolfdale really has (EFER, STAR/LSTAR/
CSTAR/FMASK, FS/GS/KERNEL_GS, SYSENTER, TSC, MISC_ENABLE, MTRR_*, PERF_*, MCG_*,
FEATURE_CONTROL, ...) and traps the ones it does not (IA32_SPEC_CTRL,
IA32_PRED_CMD, IA32_ARCH_CAPABILITIES, IA32_FLUSH_CMD, IA32_CORE_CAPABILITIES,
IA32_TSX_CTRL, IA32_UMWAIT_CONTROL, IA32_XSS, IA32_XFD, ...), which are
emulated conservatively so the guest sees an honest 2008 CPU.  EFER, PAT,
APIC_BASE and the machine-check globals are shadowed rather than passed through,
and an MSR that is neither present nor explicitly emulated raises `#GP(0)` like
absent silicon (`hw/guest/Msr.c`).  *Why:* the guest has to get architectural answers for
its MSR probes — absent registers must fault, present ones must read real
hardware — and a bare access to an absent MSR would fault inside VMX root where
the guest never sees it.

### Instruction emulation

The `#UD` exit decodes the faulting instruction, reads the saved GPR/XMM state,
emulates the instruction and resumes the guest.  Implemented: POPCNT r16/r32/r64
in register and memory forms (FS/GS overrides, the `67` address-size prefix and
redundant REX/F3 prefixes included), CRC32 r8/r16/r32, PCMPESTRI/M,
PCMPISTRI/M, PCMPGTQ, the complete 49-mnemonic SSE4.1 set (43 table entries in
`hw/emu/Emulator.c` plus the instructions handled elsewhere), and
XSAVE/XRSTOR/XGETBV/XSETBV.  AES-NI, PCLMULQDQ, MOVBE and RDRAND/RDSEED are
emulated but **not advertised**, as a safety net for software that executes
them without checking CPUID.  Memory operands are translated by walking the
guest's own page tables in software (`hw/guest/GuestMemory.c`, cached by
`hw/guest/FetchCache.c`) because VMX root runs on the driver's identity CR3.

The emulated instruction set is pinned **per encoding, not per mnemonic**.
POPCNT has its own per-encoding KAT table (`hw/emu/EmulatorKATPopcnt.h`, documented in
[`docs/EMULATED_POPCNT.md`](docs/EMULATED_POPCNT.md)): every accepted form is a
row (r16/r32/r64, register and memory, FS/GS, `67`, repeated REX/F3, `REX.R`)
and so is every form that must raise `#UD` (missing `F3`, `LOCK`).  The SSE4.1
path is replayed from the 1,048 rows of its generated oracle table
(`hw/emu/EmulatorKATSse41.h`; one instruction replay per row, every implemented opcode
in register and memory form, with the interesting `imm8` and rounding
variants).  The separate PCMPxSTRx table has 1,049 rows and is replayed by its
own KATs.  Every row runs before VMXON, and one mismatch refuses the launch.
*Why:* the OS does not execute a mnemonic name, it executes an encoding, and a
decoder that silently drops a prefix or an operand width produces a wrong count
with no fault at all; a mnemonic-level test cannot see that.  *Why these
instructions:* they are exactly the ones the silicon cannot execute, and the OS
executes them long before any of its own error handling exists.

### Interrupts and APIC (xAPIC, x2APIC, INIT/SIPI, ICR)

In the default profile the guest drives the real xAPIC MMIO page; the driver
catches the INIT and SIPI the guest sends on the **receiving** CPU (VM exits 3
and 4), runs the AP's real-mode startup trampoline in software until the AP
switches to protected mode, and then launches it under VMX (`hw/guest/Sipi.c`,
`hw/vmx/VmxExit.c`).  In the opt-in x2APIC profile
(`PcdSse42HvForceX2ApicPlatform=TRUE`) MSRs `0x800`-`0x8FF` are trapped and
forwarded to the real xAPIC, ICR writes are intercepted, and the MADT is
rewritten with type-9 records (`hw/cpuid/Apic.c`, `hw/cpuid/MadtX2Apic.c`).  *Why:* this CPU has no
APIC virtualization and no Unrestricted Guest, so a SIPI cannot start a
real-mode guest by itself, while Windows and Linux both bring APs up with
INIT-SIPI-SIPI and wait for them.  x2APIC is not the default because Windows'
HAL makes interrupt remapping mandatory for native x2APIC and this machine has
no IOMMU; the measured result is a `0x5C` bugcheck (`Sse42HvDxe.dec`).

### ACPI interception and S3

The FADT is parsed at driver entry and the PM1a_CNT port is placed in the I/O
bitmap, so a sleep write traps.  **S3 is armed whenever the platform can
service it.**  There is no S3 build switch: the legacy `PcdSse42HvS3Enable` and
`PcdSse42HvS3TestArm` PCDs do not exist, and `hw/s3/S3Resume.c` reads no such
switch.  When the platform cannot service S3 (no FACS, no park
slot, no resume hook) the driver removes `\_S3`
from the DSDT/SSDTs and drops the SLP_EN write; when it can, it registers a PI
S3 boot-script dispatch entry that points at `S3VmxReArm` in the relocated
image, re-enables VMX and re-launches the boot-script executor before the wake
vector, and parks the APs in a stub below 1 MiB.  On firmware without the PI S3
stack it takes over the FACS wake vector instead
(`hw/s3/AcpiSleep.c`, `hw/s3/S3Resume.c`).  *Why:* an OS that resumes on bare metal will
execute emulated instructions on hardware that raises `#UD` for them; resume
has to happen under VMX or not at all.

### MADT rewriting

The MADT processor list is truncated to the CPUs this driver actually
virtualized, and in the x2APIC profile type-0 (Local APIC), type-4 (Local APIC
NMI) and type-5 (Local APIC Address Override) records are converted or dropped
(`hw/cpuid/MadtX2Apic.c`).  *Why:* a guest that is told about a CPU the driver did not
virtualize will try to start it natively, and the first POPCNT on that CPU
faults on bare metal.

### Shadow paging and the `PG=0` illusion

`IA32_VMX_CR0_FIXED0` contains PG and this CPU has no Unrestricted Guest, so a
VM entry with `CR0.PG=0` is rejected.  When the guest clears PG, the driver
keeps real `PG=1`, switches the real CR3 to its identity PML4, remembers the
guest's value in `ShadowCr3`, and reports `PG=0`/`PAE=0` through the CR read
shadows and `LME=0` through the EFER shadow.  The guest's later `PG=1` write
commits the deferred CR3 and ends the illusion (`hw/vmx/VmxExit.c`, `hw/vmx/Vmx.c`).
*Why:* legacy boot protocols and the Windows 11 25H2 boot manager's own
64-bit-to-32-bit "call unpaged code" thunk clear paging; without the illusion
the VM entry is invalid or the guest runs on the wrong page tables.

### Firmware thunks (VM86, including nested 32-bit protected mode)

Once the launch has happened, code that clears `CR0.PE` and expects real mode —
Clover's BIOS video/disk thunks, DUET's CSM block I/O — runs as a VM86 guest with
the long-mode state snapshotted and restored on return.  The thunk guest is a
small emulated machine that may switch modes at any point: VM86 real mode,
32-bit protected mode with paging off (SeaBIOS's USB `INT 13h` handler does,
through `LIDT`/`LGDT`/`mov cr0`), 32-bit protected mode with paging on (the
guest's own CR3/CR4.PAE are committed; a `PG=0` write re-arms the `PG=0`
illusion) and back; the caller's own `CR0` with `PG=1` ends the thunk.  The
transition table is pure and pinned by the `VmxThunkNestedPmSelfTest` KAT; a
thunk `PG=1` from VM86 (unmodelled) is refused loudly with POST `0xE4` and the
panic screen (`hw/vmx/VmxExit.c`).  *Why:* the firmware executes real-mode
transitions that a guest without Unrestricted Guest cannot make, and the
firmware's real-mode INT 10h/INT 13h thunks switch modes themselves.

### The known-answer-test gate

At driver entry, before any VMXON or AP bring-up, the driver runs the emulator
KAT suite (`hw/emu/EmulatorKAT.c`): hand-written corner cases plus dense vector tables
generated from Bochs oracles (`hw/emu/EmulatorKATSse41.h`, `hw/emu/EmulatorKATPcmpxstr.h`),
the XSAVE/XRSTOR state model, decode and exception-guard corners, the guest
page-table walker, the APIC ICR paths, the S3 stubs, the CPU-gate decode, the
MSR shadows and the arena budget.  Additional self-tests (crypto KATs,
x2APIC forwarding, VM86 descriptor decoding, HLT policy, nested-PM transitions)
run in the same phase.  A failure returns from the driver entry point, so
nothing is launched; there is no "warn and continue" path for the emulator.
*Why:* an instruction emulator is correctness-critical — a wrong CRC32 or
PCMPxSTRx result corrupts the OS silently — and refusing to launch is better
than booting a guest on an emulator whose answers stopped matching the oracle.

### The panic screen

Every fatal route paints an 80x25 text screen directly into the VGA text buffer
at `0xB8000`, with the failing path, POST code, CPU, VMCS/shadow RIP, CR0/CR3/
CR4/EFER, the last exit reasons and the last boot milestone, then freezes; the
paint is always compiled in and enabled, and the platform reset is gated by
`PcdSse42HvPanicReset` (FALSE), so a fault leaves the evidence on screen.

The text buffer is only visible while the display is in a VGA text mode.  After
`ExitBootServices` the guest has usually selected a graphics mode, so the same
80x25 screen is also blitted into the linear framebuffer with the embedded 8x16
font, a filled background and a red border (`hw/gfx/Sse42HvGfxPanic.c`).  The mode is
discovered in this order, each step failing through to the next:

1. **VBE at panic time** — `INT 10h AX=4F03` (current mode) + `AX=4F01` (mode
   info), issued through EDK2's 16-bit real-mode thunk whose buffer/stack/register
   block were reserved below 1 MiB at driver entry.  This is the only source that
   describes the mode the OS actually selected.  It is entered only when the
   firmware still looks like a legacy BIOS (IVT[0x10]/[0x08] and the BIOS data
   area word at 0x413), so a UEFI-only machine fails closed before any real-mode
   transition.
2. **The GOP mode cached at driver entry**, refreshed at `ReadyToBoot` while boot
   services are still live (the driver can load before the firmware's video
   driver, measured on the legacy Clover path), validated against absurd
   base/width/height/stride/bpp/size before a pixel is written.
3. **The VBE mode observed at entry**, if the GOP was text-only or absent.
4. `PcdSse42HvPanicGfxProbe` (default **FALSE**): a bounded write/read/restore
   probe of the cached base.  Off by default because a stale base can point into
   RAM; it is a last resort, not part of the shipped posture.
5. Nothing above works: the VGA text screen and the POST code toggle remain.

The glyph data is an 8x16 crop of EDK2's GraphicsConsole font
(`hw/gfx/Sse42HvGfxFont.h`, generated by `tools/gen_panic_font.py`; provenance and
licence in the header and in `NOTICE`).  On the hardware profile a driver-entry
banner and seven milestone lines are written the same way before the OS loader
starts (`hw/platform/Sse42HvPanic.c`, `hw/platform/DxeMain.c`).  *Why:* the target board has no serial
port, so a photograph of the screen is the only evidence a failure there can
produce.

## 4. How it works

### 4.1 VMX root and non-root

After `VMLAUNCH` the machine has two worlds:

* **VMX root** runs the driver: the exit trampoline, the VMCSs, the page tables,
  the bitmaps and the per-CPU host stacks.  VM exits load host state from the
  VMCS — host CR3 is the driver's identity PML4, host RSP a per-CPU stack, host
  RIP `VmxAsmHostEntry` in the relocated image, host GDT/IDT/TSS the driver's
  own (`hw/vmx/Vmx.c`, `hw/vmx/VmxExitAsm.S`).
* **VMX non-root** runs the guest: the APs from driver entry, then — after the
  launch — the OS loader and the kernel.  Guest `#UD`, CPUID, RDMSR/WRMSR, CR
  accesses, I/O port accesses and the INIT/SIPI delivery exits switch to root;
  the dispatcher handles the exit (for an exit form it does not implement, it
  advances the guest RIP and counts it; `PcdSse42HvHaltOnUnhandledExit=TRUE`
  makes that fatal instead), then executes `VMRESUME`.

The exit set is deliberately small: `#UD` is the primary intercept, CPUID exits
unconditionally, and the MSR and I/O bitmaps, CR3 load/store exiting, the
CR0/CR4 guest/host masks and the INIT/SIPI exits provide the rest.  NMI exiting,
HLT/MWAIT exiting and the preemption timer are optional — the gate reads the VMX
capability MSRs, refuses only when a required control is missing, and otherwise
degrades or disables the dependent diagnostic (`hw/docs/project/CPU_COMPATIBILITY.md`).

### 4.2 No EPT: guest-physical equals host-physical

This CPU generation has no EPT, no VPID, no Unrestricted Guest and no APIC-access
virtualization, and the driver needs none of them.  Without EPT there is no
second-level address translation: **a guest-physical address is a
machine-physical address**.  While the guest runs, its own CR3 is loaded; on
every exit the CPU switches to the host CR3, the driver's identity map, so root
code sees physical memory 1:1.  When the emulator has to read a memory operand
it walks the guest's page tables in software, with a small translation cache;
the walker enforces the part's 36-bit physical width (`hw/guest/GuestMemory.c`,
`hw/vmx/VmxHost.c`).

This property is the source of every memory-isolation limitation in this
document: there is no boundary between guest memory and hypervisor memory, and
the driver makes no attempt to fake one.

### 4.3 The single-image early copy

UEFI loads the driver into `EfiBootServicesCode`/`EfiBootServicesData` memory.
At `ExitBootServices` the OS takes ownership of the memory map and may reuse
those pages — but the VMCS `HOST_RIP` (and the AMD-V exit path) points at code
inside that image.  The driver therefore copies itself at the **very start of
its entry point**, before any other initialization (`VmxHostRelocateSelfEarly`,
called from `Sse42HvDxeEntry`):

1. allocates a runtime-surviving copy of the whole loaded PE/COFF image (code,
   data, BSS) as `EfiReservedMemoryType` below 4 GiB.  It is not
   `EfiRuntimeServices*` on purpose: a loader's e820 conversion reports runtime
   memory as usable RAM, and the OS would then hand the pages out and overwrite
   the VMX/SVM state;
2. byte-copies the image and walks the PE base-relocation directory, applying
   the delta to every absolute address in the copy;
3. tail-jumps to the copied entry point.

Everything that follows — CPU gate, KATs, protocol installs, event registration,
AP bring-up, the deferred launch and every VM exit — runs from the copy.  There
is no second copy and no snapshot to synchronize: a global or callback
registered after the jump already holds the copy's address.  The few values
captured before the copy (the original image base/size) are mapped by
`VmxHostGetRelocatedSymbol`/`VmxHostCopyOf`; once the driver runs from the copy
those helpers are identity operations, as are `VmxHostSyncScalar` and the
copy-sync comparison (kept for the pre-copy window).

The per-CPU VMX arena (VMXON regions, VMCSs, MSR/I/O bitmaps, host stacks) and
the identity page tables are allocated separately below 4 GiB in
`EfiReservedMemoryType` by `VmxHostPrepare()`; the AMD-V backend builds its own
identity map and adopts the shared copy through `SvmHostAdoptImageCopy()`.  The
late-copy fallback does not exist: the entry point returns before
the body when the early copy fails, so the two-image design has no remnant.

**Layout sensitivity (measured).**  The WinPE-arm build is a DEBUG OVMF build of
the driver, and its loaded image size has a hard effect on the WinPE VT-x cell:
every run whose `SizeOfImage` was `0x127000` failed stage 4 at the same guest
point (CPU0 XGETBV, then a broadcast NMI; no console, no marker, no ladder) and
every run whose `SizeOfImage` was `<= 0x126000` passed.  The failing layout puts
the copy at `0xBEACE000` (original image `0xBEBF5000..`); the passing layout
puts it at `0xBEAD0000` (original `0xBEBF6000..`).  The mechanism behind the
boundary is still unknown (the failing and passing guest logs are identical up
to the crash); the working rule is to check the WinPE-arm image's
`SizeOfImage` after a change and bisect before calling a crossing a regression.
See `docs/CI.md`.

### 4.4 Launch point: driver entry (entry-time launch)

UEFI boot time is full of real-mode BIOS callbacks: CloverEFI's video/disk
thunks and DUET's CSM block driver clear `CR0.PE`, far-jump to a 16-bit stub and
issue `INT 10h`/`INT 13h`.  On a CPU without Unrestricted Guest those
transitions cannot be represented in a VMX guest, so the driver emulates the
thunk guest's modes itself (see "Firmware thunks" above): VM86 real mode, then
32-bit protected mode with paging off and on, and back; the caller's own CR0
restores its long-mode state.  `PcdSse42HvLaunchAtEntry=TRUE` (default) and
`PcdSse42HvThunkNestedPm=TRUE` (default) launch the BSP at driver entry; the
DUET+CSM boot reaches the boot menu and `bootmgfw.efi`
(`hw/docs/out/Sse42Hv_THUNK_NESTED_PM.md`).

Entry-time launch is the default for **both** back-ends.  On VT-x the BSP's
`VMLAUNCH` runs at driver entry; on AMD-V the same launch point is the SVM
capture (`SvmDeferredLaunch`, `VMRUN`) called from the AMD gate at driver
entry.  The AMD-V guest runs the firmware's real-mode and protected-mode phases
natively (AMD-V has no Unrestricted Guest restriction), so the VT-x
VM86/nested-PM thunk model has no AMD-V counterpart; the shared emulator
(SSE4.1/SSE4.2/POPCNT/XSAVE) is active from the first guest instruction.  The
AMD-V-specific handoff work stays at ExitBootServices, inside the guest: the
MADT CPU-set pin (`SvmEntryLaunchPinGuestCpuSet` - the ACPI tables do not exist
at driver entry), the AP park and the S3 finalize.

On real silicon an SMI taken in VMX non-root is handled by SMM and RSM returns
to the guest.  Bochs's pinned RSM restore does not follow the architectural
VMX rule for a guest without Unrestricted Guest: it skips forcing the fixed
CR0.NE bit (and the PE/PG fixed bits) required by Intel SDM Vol. 3C sections
26.7, 26.8 and 34.14.2, then panics on its own consistency check.  Stock
SeaBIOS 1.16 uses an SMM call32 trampoline for USB-legacy INT 13h and hits that
emulator defect.  The release probe builds SeaBIOS 1.16.0 from pinned source
with `CONFIG_CALL32_SMM=n` and boots the shipped entry-time image through its
conformant direct 16/32-bit path.  On the nested-PM return to VM86 the VMM
preserves the full 32-bit ESP (as a CR0.PE clear does architecturally), so
SeaBIOS's `call16` stack-segment adjustment does not underflow.  The exact
release image therefore exercises entry-time launch over an OHCI USB disk in
Bochs; see `docs/CI.md`.  The GPT/ESP rig's three OHCI arms still use the
test-only deferred prod driver (`build-profiles.ps1 -DeferredLaunch`); its
other arms and the OVMF probes boot the shipped default.

`PcdSse42HvLaunchAtEntry=FALSE` keeps the previous design for both back-ends:
the BSP stays in VMX root (or SVM host) through the firmware boot and launches
when the OS loader calls `ExitBootServices`.  The standard ExitBootServices
notification is not sufficient: EDK2 queues it and dispatches it only when the
TPL unwinds below `TPL_CALLBACK`, which does not happen on every
firmware/loader combination.  The driver installs a thin wrapper in the
`gBS->ExitBootServices` pointer, runs the deferred launch first — it is VMX
instructions or the SVM capture, with no allocation, protocol call or
memory-map key change — and then calls the firmware's own implementation.  The
APs are brought up and parked in VMX non-root at driver entry; the BSP joins
them at this point (`hw/platform/DxeMain.c`).  The EBS wrapper is installed in
both modes and is one-shot: it never launches a second time.

### 4.5 Boot chain

Legacy BIOS (the target board), with the Clover path that the delivered images
use:

```
BIOS POST
  -> MBR            boot0af
  -> VBR            boot1f32 (FAT32)
  -> \BOOT          Clover boot7          prints '7', enters long mode
  ->                CloverX64.efi         a UEFI environment running on the BIOS
  ->                EFI/CLOVER/drivers/BIOS/Sse42HvDxe.efi
                      driver entry: copy and run from the relocated image,
                      CPU gate, KAT, VmxHostPrepare, AP bring-up, MADT
                      truncation, S3 arming, wrapper on gBS->ExitBootServices
  ->                bootmgfw.efi -> winload -> ntoskrnl
                      VMLAUNCH / VMRUN happens at driver entry on both
                      back-ends (or inside the ExitBootServices wrapper with
                      LaunchAtEntry=FALSE); everything from here on runs as a
                      guest
```

The DUET variant replaces the Clover stages with the DUET firmware volume and a
small launcher: `\EFI\BOOT\BOOTX64.EFI` loads `Sse42HvDxe.efi`, lets its entry
point run, and only then starts `bootmgfw.efi` (`hw/duet/README.md`).  On a
UEFI machine (OVMF, or Clover in UEFI mode) the firmware loads the driver
directly and the chain starts at "UEFI boot option".

A **GPT disk** can carry the same chain without a stick, which is what the
install feature (`A` on the boot menu, `hw/install`) is for:

```
BIOS POST
  -> LBA 0, bytes 0..445     stage 1 (446 B, protective MBR; the partition
                             table at 446..509 and 0x55AA are never written)
  -> the ESP's boot sector   DUET's patched FAT32 VBR + this ESP's own BPB
  -> \EFILDR20               DUET firmware volume
  -> DUET BDS -> \EFI\BOOT\BOOTX64.EFI (the boot manager) -> \Sse42HvDxe.efi
  -> the loader you select -> its ExitBootServices
  -> VMLAUNCH / VMRUN (entry-time by default on both back-ends; at
     ExitBootServices with LaunchAtEntry=FALSE)
```

The same image boots the same way as an ATA disk and as a USB disk; stage 1 and
stage 2 are the same bytes either way.

### 4.6 Root/non-root layout

```
VMX root (the driver; the firmware until EBS)             VMX non-root (the guest)
  relocated image copy (one image; the driver has          the APs, parked from driver entry
    run from it from the first instruction of entry)      after EBS: bootmgfw -> winload ->
    EfiReservedMemoryType: code/data/BSS, exit             ntoskrnl and the guest itself
    trampoline, emulator, dispatcher                       run natively except...
    original image: never executed after the copy            #UD          (vector 6)
  per-CPU arena                                                 CPUID        (reason 10)
    EfiReservedMemoryType: VMXON, VMCS,                         RDMSR/WRMSR  (31/32)
    MSR/I/O bitmaps, host stacks                                CR access    (28)
  identity page tables (PML4, 2 MiB pages)                      I/O port     (30)
    real PG=1, PAE=1, 0-64 GiB                                  INIT / SIPI  (3/4)
  host CR3 = identity PML4
```

### 4.7 What is allowed to launch

The driver refuses to launch rather than run on state it cannot vouch for.  The
CPU gate refuses before any allocation or VMXON; the KAT suite and the other
self-tests run before any VMX work; and the MADT and S3-trust checks run
immediately before `VMLAUNCH` and set a refusal flag (the copy-sync comparison
is an identity check in the single-image model).  A refused launch is
logged and, on the hardware profile, painted; the guest is not launched.  For
the CPU-gate refusals the firmware continues to boot natively (on this hardware
that means Linux survives and Windows cannot boot).  There is no path that
launches the guest on an emulator whose KAT failed.

## 5. Hardware requirements

**Read this table as the *Intel VT-x* back-end's list, not as "the driver needs
Intel".**  Both back-ends are compiled into every profile and the CPU gate picks
one from the CPUID vendor string at driver entry, so what a machine must have
depends on what it is: a `GenuineIntel` part must have usable VT-x (below); an
`AuthenticAMD` part must have usable AMD-V (§6, "AMD-V (SVM) parts"); anything
else is refused by name.  Neither list is an option that a build flag can turn
off.

### Required - Intel VT-x back-end

| Requirement | Why |
|---|---|
| Intel CPU with VT-x (`CPUID.1H:ECX[5]`) and a usable `IA32_FEATURE_CONTROL` | the VT-x back-end cannot start otherwise; VT-x must be enabled by firmware.  A machine without it is refused by name - it is never silently dropped into the AMD-V path |
| Intel 64 / IA-32e guest support: the VM-entry "IA-32e mode guest" allowed-1 bit, and host address-space size on exit | every guest here is 64-bit; a 32-bit-only VT-x part is refused before any VMXON |
| External-interrupt exiting, MSR bitmaps, I/O bitmaps, CR3 load/store exiting, settable `CR4.VMXE` | the exit set the design depends on; checked against the capability MSRs |
| 64-bit DXE firmware | the module is X64-only and cannot be loaded by a 32-bit UEFI |
| Firmware that leaves VT-x on | a BIOS "Virtualization Technology" switch must be enabled; a locked `IA32_FEATURE_CONTROL` with VMXON outside SMX clear is a refusal |
| The VMX arena below 4 GiB, and the relocated image below the 36-bit physical limit | the S3 park/wake stubs load the arena's PML4 with a 32-bit `mov cr3`; the image copy is allocated with `AllocateMaxAddress` at `2^36` |
| For S3: a page below 1 MiB and a usable firmware S3 path | the AP park stub is reached by an 8-bit SIPI vector |

### Not required

EPT, VPID, Unrestricted Guest, APIC virtualization/APICv, hardware x2APIC,
hardware XSAVE/XCR0, hardware SSE4.2/POPCNT (their absence is the point),
AES-NI, PCLMULQDQ, MOVBE, RDRAND/RDSEED, and an IOMMU/VT-d.  NMI exiting,
HLT/MWAIT exiting and the VMX preemption timer are optional: the driver reads
their allowed-1 bits and degrades or disables the dependent diagnostic
(`hw/docs/project/CPU_COMPATIBILITY.md`).

**One image, both back-ends, selected at runtime.**  Both back-ends are compiled
into every shipped profile; nothing is `#if`-gated out, and no build flag can
drop one - a build that tries is a compile error (`hw/svm/SvmBuildFlags.h`).  At
driver entry the CPU gate reads the CPUID vendor string and installs exactly one:
`GenuineIntel` -> VT-x, `AuthenticAMD` -> SVM, anything else -> a named refusal
(`hw/platform/Sse42HvBackend.h`, `ShouldRunHere()` in `hw/platform/DxeMain.c`).  The requirements above
are the VT-x list; the AMD-V list is in §6.  The evidence vocabulary is separate
per back-end and per claim: **shipped** means "in every profile"; **proved in
Bochs** names the model; **proved on hardware** is the P5G41T-M LX VT-x board
only, and covers driver entry, the KAT gate and the launch attempt - never a
completed OS boot; **not tested** is where no board of that kind has run.

The gate refuses by name in both directions, and the refusal is code-enforced
before any allocation or VMXON/VMRUN:

* **no VT-x** - `CPUID.1H:ECX[5]=0`, or `IA32_FEATURE_CONTROL` locked with the
  VMXON-outside-SMX bit clear, or a missing required VMX control;
* **no SVM** - `CPUID.80000001H:ECX[2]=0`, or AMD without long mode;
* **SVM present but disabled by firmware** - `VM_CR.SVMDIS=1`.  When `LOCK=0`
  the driver clears `SVMDIS` itself and reads both fields back; when `LOCK=1`
  only firmware can change it and the gate refuses with that reason.  This path
  is **code-enforced but not measurable in Bochs**, whose SVM model does not
  present a locked `VM_CR`: the refusal is proved by reading the code, and the
  two-model rig (`docs/logs/two-model-*.txt`) proves only that each back-end
  refuses when it is entered without being the selected one.

The AMD-V container, its Bochs bring-up tests and its design are in §6 and
[`docs/SVM_DESIGN.md`](docs/SVM_DESIGN.md).

### Chipset, board, RAM and firmware notes

* **Tested board:** ASUS P5G41T-M LX, G41 + ICH7, AMI legacy BIOS, **no UEFI**,
  no serial ports.  It boots from a USB stick in `USB-HDD` mode with legacy USB
  support enabled; there is no UEFI/CSM option and no Secure Boot on it.
* **Tested rigs:** Bochs 3.1 (MSVC x64 build with `VMX=2`, SMP, APIC/IOAPIC)
  with `cpu: model=core2_penryn_t9600`, 2 vCPUs (or 1 for the S3 runs),
  3072 MB of guest RAM, and either OVMF or Clover/SeaBIOS as firmware.  A Linux
  test guest has also run with 1 GB (`hw/docs/project/BOCHS_TEST_RIG.md`,
  `hw/docs/project/LINUX_BOOTS_TO_USERSPACE.md`).  The AMD-V work uses the
  stock `turion64_tyler` K8 model (and the K10 model for the NPT-capable
  checks) with the SVM harness patch 0011; those arms run only the backend's
  bring-up tests, not an OS.
* **Firmware:** legacy BIOS needs a UEFI environment on top of it — CloverEFI
  (boot0af/boot1f32/boot7) or DUET (`edk2-stable201808` plus the thirteen patches in
  `hw/duet/patches`).  UEFI firmware works directly.  A 32-bit UEFI firmware
  cannot load the driver regardless of the CPU.
* **Boot media:** a raw disk image written to a USB stick in DD/image mode (not
  ISO mode, not a file copy); 2 GiB or larger is recommended, because the
  largest images are just over 1 GiB.  The Bochs rigs boot the same images from
  a virtual disk.
* **RAM:** the driver reserves its relocated image, a per-CPU VMX arena
  (`VMX_HOST_ARENA_PER_CPU_PAGES` = 29 pages per CPU, i.e. 116 KiB) and
  `VMX_HOST_ARENA_INFRA_PAGES` = 74 pages of shared infrastructure; it does not
  otherwise size the machine.  The 64 GiB identity map is a mapping, not an
  allocation.

## 6. Supported CPUs

The gate splits on the **CPUID vendor string first**, then runs one of two
candidate filters.  `GenuineIntel` (`hw/platform/CpuGate.h`, `ShouldRunHere()` in
`hw/platform/DxeMain.c`) accepts **family 6 with model < 0x25** and **family 0xF (NetBurst)
with model <= 6** as candidates, rejects a CPU that already advertises SSE4.2,
and then requires VT-x and the VMX controls above **at runtime**;
`AuthenticAMD` runs the AMD-V list below.  Family/model is only a candidate
filter: the deciding evidence is `CPUID.VMX` / `CPUID.80000001H:ECX[2]`,
`IA32_FEATURE_CONTROL` / `VM_CR` and the capability MSRs read on the actual
part.

**Which CPU is on which side of "proved".**  Nothing in the table below is a
hardware-support claim for an unlisted part.  The only board is a 45 nm E7500
(Wolfdale, `6/0x17`): it has run the driver, the KAT gate and the VT-x launch
attempt - **proved on hardware, partial** (no completed OS boot).  The 65 nm
Merom model is **proved in Bochs** only.  The AMD-V list is **proved in Bochs**
only: **not tested** on any K8/K10 board.

| CPU family (family/model) | VT-x | SSE4.1 in hardware | SSE4.2 / POPCNT in hardware | XSAVE in hardware | What the driver replaces |
|---|---|---|---|---|---|
| Core 2 65 nm — Merom, Conroe, Kentsfield (`6/0xF`) | model/S-Spec dependent; many mobile steppings have none | no | no | no | POPCNT, SSE4.2, XSAVE/OSXSAVE **and the whole SSE4.1 set**; VT-x is hidden |
| Core 2 45 nm — Penryn, Wolfdale (`6/0x16`, `6/0x17`) | model/S-Spec dependent: E7xxx/E8xxx/T8xxx/T9xxx have it, many E5xxx/P7350 have it fused off | yes | no | no | POPCNT, SSE4.2, XSAVE/OSXSAVE; SSE4.1 runs natively; VT-x is hidden |
| Core i7 / Nehalem (`6/0x1A`) | yes | yes | yes | not needed | nothing — skipped because SSE4.2 is present |
| Sandy Bridge and later (`6/>= 0x25`) | yes | yes | yes | not needed | nothing — skipped |
| Atom Bonnell (`6/0x1C`) and other non-VT-x family-6 parts | no | — | — | — | nothing — refused (no VT-x) |
| NetBurst (`0xF/<= 6`): Prescott-2M, Cedar Mill, Presler, Pentium D 9xx | S-Spec dependent; Pentium D 8xx has none | no | no | no | same set as 65 nm Core 2, but no hardware has run it |

The gate decodes family/model, not marketing names; the repository names Merom,
Conroe, Kentsfield, Penryn and Wolfdale.  Other Core 2 SKUs in the same
family/model ranges fall under the same rule but are not individually named or
tested here.

**AMD-V (SVM) parts.**  The second back-end targets K8 rev F (family `0xF`,
models `0x40`-`0x6F`) and K10 (family `0x10`, models `0x00`-`0x0A`): AMD-V via
`CPUID.80000001H:ECX[2]`, long mode, and `VM_CR.SVMDIS` either already clear or
clearable by this driver.  An AMD part whose firmware set `SVMDIS` **and**
`LOCK` is refused by name - that refusal is code-enforced and cannot be
exercised in Bochs, whose SVM model does not present a locked `VM_CR`.  K8 has
no POPCNT and neither K8 nor K10 has SSE4.1/SSE4.2, so the same emulator and KAT
battery apply.  The back-end is **Bochs-only and runtime-selected**: one image
carries it and the CPU gate installs it on a usable AMD-V part; no K8/K10 board
has run it (**not tested**).  The Bochs K8/K10
arms use `turion64_tyler` and run the phases documented in
[`docs/SVM_DESIGN.md`](docs/SVM_DESIGN.md); the one-image, two-model arm is
`rig.yml`'s `boot-amd`.  The required `boot-linux-amd` / `boot-linux-amd-s3`
arms boot Linux 6.10.14 to `/init` with 2 CPUs and complete an S3 cycle in
Bochs; no AMD board has run it.

**What is tested.**  Two Bochs CPU models run the driver:

* **Board-target, `core2_penryn_t9600`**: family 6, model `0x17`, stepping
  `0xA`, with SSE4.1 and without SSE4.2/POPCNT.  **SSE4.1 executes natively on
  this model, so these arms do not exercise the SSE4.1 emulator.**  (The Bochs
  model enables XSAVE even though a real Penryn has none; the driver keeps the
  guest's real `CR4.OSXSAVE` clear, so the guest's XSAVE instructions still
  `#UD` and are emulated.)
* **Emulator-coverage, `core2_duo_merom_t7700`** (`hw/bochs` patch 0006): a
  65 nm Core 2 model with no SSE4.1, no SSE4.2, no POPCNT and no XSAVE.  The
  `boot-merom` job runs the same launcher firmware and the shipped image here,
  so every one of those features comes from the emulator.  The KAT battery
  reports its full total with `0 failed`, the guest
  self-test reports `15 passed, 0 failed`, the guest CPUID overlay is identical
  to the Penryn run (`ecx=0x84B8639D`), and the `ExitBootServices` exit summary
  has four more exception exits than Penryn (`r0=11` vs `7`) - the SSE4.1
  instructions Penryn executed natively.

The decode and classification of Merom (`0x000006F6`), Penryn (`0x00010676`),
Nehalem (`0x000106A5`), Prescott (`0x00000F43`), Presler (`0x00000F62`) and
Northwood (`0x00000F29`), the family-`0x10` rejection and the `0x24`/`0x25`
boundary are exercised by the `CPU_GATE_CORE2`, `CPU_GATE_NETBURST` and
`CPU_GATE_BOUNDARIES` KATs on every boot (`hw/emu/EmulatorKAT.c`,
`hw/docs/project/CPU_COMPATIBILITY.md`).

**What is expected, not tested.**  Real 65 nm Core 2 silicon: the Merom model
proves the trap -> emulate -> resume path end to end **in Bochs**, but the
model is a reconstruction (it omits SMX/TXT and is not cycle-accurate) and no
65 nm part has run this driver.  NetBurst support is code-reviewed and
capability-gated but has never run on any hardware or model.  Any real
silicon is in this category: see [Project status](#8-project-status).

**The classic false positives.**  Core 2 Duo T5500/T5600 (Merom) and Core 2 Duo
P7350 (Penryn) are in the family/model range but usually have VT-x fused off;
Wolfdale E5xxx and Celeron E3xxx are the same trap on the desktop.  A CPU that
passes the family/model filter but reports `CPUID.VMX=0` is refused, not
installed.  Nehalem has SSE4.2 and is skipped even though its model is in range.

## 7. Software requirements

### To build

| Component | Version / role |
|---|---|
| EDK II | the driver builds in an EDK II tree with `MdePkg`, `MdeModulePkg`, `UefiCpuPkg`; the tree used for the published builds is `edkenv/edk2` and its exact revision is **not pinned in this repository** |
| EDK II for DUET | `edk2-stable201808`, plus the thirteen patches in `hw/duet/patches` (applied in `series` order) |
| Driver toolchain | **CLANGPDB** (clang + `lld-link` + `llvm-lib`) or the GCC family (`GCCNOLTO` in the pinned edk2; the System V assembly variant is selected automatically). MSVC cannot build the driver: the assembly is GNU-as syntax, 24 sites use GNU inline asm, and 11 use GCC attributes (`hw/docs/project/BUILD.md`) |
| MSVC | only to build EDK II BaseTools/`GenFw` for the driver link step; for DUET, Visual Studio 2019 BuildTools with the v142 toolset (`vcvarsall.bat x86_amd64`) |
| NASM | 3.02 (EDK II assembly and DUET) |
| GNU make | 3.82 |
| Python | Python 3 for the EDK II build driver; **Python 2.7 for DUET `GenFds`/`PostBuild`** (`hw/duet/scripts/build_fv.cmd`) |
| Microsoft WinPE 25H2 media | required input to `hw/duet/scripts/mkduet.py` and `tools/mk_winpe_usb.py`; proprietary and not redistributable (`MANIFEST.md` §2.5) |

The scripts that reproduce the published artifacts are under `tools/`
(`build_efi.ps1`, `build_hw.ps1`, `build_v*.ps1`, `build_ovmf.ps1`,
`build_bochs_ring.ps1`) and `hw/duet/scripts/` (`build_duet_rel.cmd` →
`build_fv.cmd` → `build_image.cmd`, `build_csm.cmd`).  They are preserved as
used and hard-code the original workspace root and the private worktree
`work\Sse42HvDxe_hw`; adjust `ROOT`/`WORKSPACE`/`-Repo` or recreate that layout
(`hw/README.md`, `hw/duet/README.md`).  `tools/build_efi.ps1` builds the
DEBUG/RELEASE driver from a standard EDK II tree.

### To run

* An OS that can live with this virtual CPU.  **Windows 11 25H2 x64** is the
  target; the verified Windows result is the 25H2 **WinPE** image, not a full
  installation.  **Linux 6.10 (x86-64)** is the secondary test guest and has
  booted to userspace under the driver.
* The guest must not need AVX or anything above the advertised XSAVE state:
  YMM/ZMM state is refused, not hidden.
* Windows needs POPCNT/SSE4.2/XSAVE from the virtual CPU, so it only boots
  under the driver on this hardware — there is no bare-metal fallback.

## 8. Project status

This section has two axes that are genuinely different, and keeping them apart
is the cheapest rule in the project:

* **which backend** - Intel VT-x is the backend the board runs; AMD-V/SVM is
  compiled into every shipped image and selected at run time on an AuthenticAMD
  CPU, but it has only ever run in Bochs (`AGENTS.md` §2);
* **how strong the evidence is** - emulated (a committed Bochs run), the weaker
  *board-observed* (seen on the board, no committed capture, marked **†**), or
  board-verified (recorded in a committed doc).

### The two tracks

| | **Intel VT-x** - the board actually used: ASUS P5G41T-M LX, E7500, G41 + ICH7, AMI legacy BIOS | **AMD-V (SVM)** - the other target: K8 rev F / K10 |
|---|---|---|
| **hypervisor launches** | **partially proved.**  The driver enters VMX root and `VMLAUNCH`es the guest at the loader's `ExitBootServices`; the board is where that path ran - [`V60`](docs/V60_KAT_XSAVE_LEGACY_FDP.md) records the board's own driver run and KAT gate.  But the launch itself has no committed capture: it is **board-observed** (†), and under the project's rule that is not "proved on hardware" (`AGENTS.md` §1).  The image also carries the AMD-V backend, which the gate does not select on this CPU. | **Bochs only, real OS included.**  `VMRUN` on the K8/K10 models; one image carries both back-ends and the gate selects SVM on an AuthenticAMD CPU, then installs it (install, AP park, `VV` cascade, deferred `VMRUN`).  The required `boot-linux-amd` arm boots Linux 6.10.14 to `/init`, prints `GUEST: DONE` and has the OS start its own AP (`GUEST: online=[0-1]`); the required WinPE S3 / AMD-V cell is the Windows guest (`docs/CI.md`, "The four-cell S3 matrix").  No AMD board has run it. |
| **CPUID overlay** | **partially proved.**  The board's own `CPUID.1:ECX` host word (`0x0408E3BD`; VMX and PDCM set) is a recorded board result, and the driver publishes the *guest* word it will hand over through `CpuidLogGuestLeaf1()` (`hw/cpuid/Cpuid.c`), which the `[D]` page prints instead of re-deriving it.  That the **guest** word - the overlay's output, which is what this row is about - was observed on the board is board-observed (†), not captured. | **Bochs only.**  The guest word is measured through a real VM exit in Bochs, never on silicon. |
| **an OS booted** | **reached the Windows logo, then hung - undiagnosed** (†), also with the WinPE 25H2 stick mounted through native USB; no completed OS boot and no capture. | **Bochs only.**  Linux 6.10.14 boots to `/init` and user mode under SVM (`boot-linux-amd`, required; `GUEST: DONE`); the required WinPE S3 / AMD-V cell passes all five stages (2-CPU WinPE, console, marker, `NPROC=2`, the guest's own S3 ladder journal), as does the WinPE S3 / VT-x cell.  No AMD board has run it. |
| **APs under the hypervisor** | **VT-x park path.**  The APs are parked in VMX non-root at driver entry and the OS's own INIT-SIPI bring-up runs through the SIPI emulation ([`docs/V40_CPU1_ONLINE.md`](docs/V40_CPU1_ONLINE.md)).  The one-CPU pin (`guest_visible_cpus <= virtualized_cpus`) is the **SVM** property, not VT-x. | **park + `VV` cascade + OS-started APs.**  Scan -> cache -> capture -> pin, all four tiers proved in Bochs, including a decoy the scan must reject ([`SVM_AP_CASCADE.md`](docs/SVM_AP_CASCADE.md) §4).  On AMD the OS's own INIT-SIPI-SIPI starts the parked AP as a `VMRUN` guest: the required `boot-linux-amd` arm measures 2 CPUs online and the S3 arm re-parks and restarts it ([`SVM_AP_START.md`](docs/SVM_AP_START.md)). |
| **S3** | **policy implemented**: FACS waking-vector hook (stub in FACS+0x0C, X_FWV zeroed, both raw values stashed), unconditional arm ([`S3_SVM_AP_RESUME.md`](docs/S3_SVM_AP_RESUME.md) §2-§3.5).  The VT-x cycle completes in Bochs on **both** resume mechanisms - the legacy FACS wake chain (the branch this board takes) and the PI boot-script dispatch - and `boot-ovmf-s3` is a **required** `rig` job ([`S3_VTX_AP_RESUME.md`](docs/S3_VTX_AP_RESUME.md); `docs/CI.md`, "The VT-x S3 cycle is a required gate").  The real 2-CPU Linux S3 arm `boot-linux-s3` is required too, and the flat WinPE `winpe off` cell completes a real S3 sleep/resume in WinPE (`docs/WINPE_VGPU_S3.md` §3.20).  No real-hardware S3. | **full cycle proved in Bochs**: suspend, reset, `VM_CR`/EFER rebuild, AP re-park, `VMRUN` at the guest's vector (§4 there; `docs/logs/s3-svm-ap-resume-*.txt`).  The required `boot-linux-amd-s3` arm runs it with a real 2-CPU Linux guest (`S3INIT: WAKE-OK`, `GUEST: S3-OK cpu1_online=1 online=[0-1]`; [`SVM_AP_START.md`](docs/SVM_AP_START.md) §5).  The Windows-guest cells are required: the ramdisk cells gate the ladder, and the flat (`winpe off`) VT-x and AMD-V cells complete a real S3 sleep/resume in WinPE on both back-ends (wake selector and host NMI gate on resume; `docs/WINPE_VGPU_S3.md` §3.20-§3.21).  No real-hardware S3.  See `docs/CI.md`, "The four-cell S3 matrix". |
| **native USB** | **mounts a stick on the board**: after `[U]` the volume is listed; a WinPE 25H2 stick swapped in is enumerated and its two bootable entries appear - the board re-test of the no-media `BlockSize=0` fix (†, no capture).  Bochs: a 100 MiB FAT32 stick mounts through the claim and a no-media LUN publishes `512B` with `DiskIo` bound.  UAS is unsupported. | **the same code.**  The boot manager, DUET and the USB drivers are backend-agnostic; no AMD board has run them. |

**† Board-observed, not yet captured.**  Seen on the P5G41T-M LX in a board
session, with no committed photograph or log yet.  It is the weakest evidence
class here, and it is marked rather than upgraded: the board results that are
recorded follow, and a cell becomes board-verified when a capture lands.

#### Board results recorded in this tree

| result | where |
|---|---|
| the published legacy-BIOS image ran on the board; the CPU gate passed and the KAT refused 1 of 174 checks (`XSAVE_LEGACY_FDP`) because the vector was architecturally invalid | [`docs/V60_KAT_XSAVE_LEGACY_FDP.md`](docs/V60_KAT_XSAVE_LEGACY_FDP.md) |
| the board's `CPUID.1:ECX` is `0x0408E3BD` (the host word: `VMX`, `PDCM`, `SSE4.1`, `XSAVE` set; SSE4.2 and POPCNT clear) | `hw/release/bootmenu/Sse42HvBootMenu.c` |
| native USB `[U]` mounts the stick on the board: the volume is listed after the claim, and a WinPE 25H2 stick swapped in is enumerated and lists its two bootable entries - the board re-test of the `BlockSize=0` fix; a UEFI memtest86 stick booted through the menu with the hypervisor active | [`docs/USB_NATIVE_HARVEST.md`](docs/USB_NATIVE_HARVEST.md) |
| the board's INT13 driver published a drive (the reported board screen, analysed in [`docs/INT13_BOARD_PROBE.md`](docs/INT13_BOARD_PROBE.md) §1-§2; the quote itself is the evidence, so the drive number is inferred) | [`docs/INT13_BOARD_PROBE.md`](docs/INT13_BOARD_PROBE.md) |
| all five ICH7 USB functions answer and are published as `PciIo` handles (`1d fn0-7=PPPP---P`, BARs assigned) | [`docs/PCI_USB_ENUMERATION.md`](docs/PCI_USB_ENUMERATION.md), "Board result" |

> **Backend attribution rule.**  *A defect in SVM code cannot explain a symptom
> on the Intel board: one image carries both back-ends, but the CPU gate selects
> VT-x on that CPU and the SVM entry point refuses if it is ever reached without
> the selection.  Establish which backend the machine ran - board vs rig, the
> gate's own `[Sse42Hv] backend: ... SELECTED=` line, and the refusal record -
> before attributing anything to code.*
> (`AGENTS.md` §2; a whole round was lost to the opposite conclusion about
> `HLT`, [`docs/SVM_HLT_RESUME.md`](docs/SVM_HLT_RESUME.md) "Scope".)

### Emulated evidence

**Every green result in the table below was measured under Bochs 3.1**, with
`cpu: model=core2_penryn_t9600` for the board-target arms and
`cpu: model=core2_duo_merom_t7700` for the `boot-merom` coverage arm.  The
right-hand column asks "has *this row* also been shown on the board?" - the
per-track picture is the table above, and the two are not interchangeable: a
row can be Bochs-green and board-red (the boot KAT is `269/0` in Bochs and
`173/174` on the board in `V60`, where one vector was architecturally invalid).

| What | Proven in emulation | Also on the board? |
|---|---|---|
| Intel VT-x boot: driver entry, KAT, deferred VMLAUNCH, guest CPUID | **yes** - Bochs/OVMF and Bochs/SeaBIOS, Penryn and Merom models | **partly** - driver entry and the KAT gate ran (`V60`); the launch is board-observed (†) |
| Instruction emulation: SSE4.1/SSE4.2/POPCNT/XSAVE and their KATs | **yes** - 269 passed / 0 failed, floor 265; guest self-test 15/0 in VMX non-root | **partly** - the KAT ran on the board and found the bad vector (`V60`) |
| Linux 6.10 guest to `/init`; WinPE 25H2 console | **yes** - local rigs and the required CI arms: Linux on both backends (`boot-linux-2cpu`, `boot-linux-amd`) and the 2-CPU Linux S3 arms (`boot-linux-s3`, `boot-linux-amd-s3`); the WinPE 25H2 2-CPU console + ladder passes all five stages on **both** WinPE cells.  The 2-CPU Linux arm is required | **no** |
| GPT/ESP installer: install, verify, repair, uninstall, FAT16 refusal | **yes** - Bochs/SeaBIOS, ATA and OHCI USB | **no** - no real ESP, and the installer has not run on the board |
| VT-enable flow: offer, one-bit write, cold reset, both reports | **yes** - Bochs with the ICH7 SPI, FEATURE_CONTROL and NVRAM models | **no** - no CMOS write, no `rdmsr` |
| BIOS analyser: derived bit on real ROM images | **yes** - four families: 1228/1287 Intel images and 33/34 AMD ROMs answer; TrustedCore is recognised and refused by name (`REFUSED_TC_GATE_NOT_VM_CR`) | **no** - the bit has never been compared with a live menu |
| SPI reader: rungs 0-3 on a modelled controller | **yes** - ICH7, AMD SB, nVidia MCP dumps byte-identical to the synthetic flash | **no** - no real flash read |
| S3 resume, a full Windows installation, 65 nm silicon, NetBurst | S3 is a required Bochs gate on VT-x (`boot-ovmf-s3`) and a real 2-CPU Linux S3 cycle on both backends (`boot-linux-s3`, `boot-linux-amd-s3`); the two ramdisk WinPE S3 cells gate the guest's ladder journal; the two flat (`winpe off`) WinPE cells complete a real S3 sleep/resume in WinPE on both back-ends (`docs/WINPE_VGPU_S3.md` §3.20, §3.21); local rigs cover the Merom model; **no full Windows install** | **no** |

> **No board result exists for: a CMOS write, a real `rdmsr` confirmation, a
> real flash read, an S3 cycle, or a completed OS boot.**  The board results
> that do exist are the ones tabulated above.

CI (`docs/CI.md`) requires **four** gates on every push: repository invariants,
the five-profile build, an emulated OVMF/Bochs boot of the driver on both CPU
models (`boot`/`bootmenu-*` on Penryn, `boot-merom` on Merom, the `boot-amd`
two-model arm, the Linux arms and the synthetic S3 arms), and the Windows
`winpe` arm.  Those are *emulated* results of the same kind as the table above,
not board validation.  The release gate requires all four green for the same
commit; the current run evidence is in [`docs/CI.md`](docs/CI.md).

The `winpe` arm runs on `windows-2025`, installs the Windows ADK at run time,
builds a WinPE image with `copype`, boots it in Bochs, and deletes the image
before the job ends - it is never committed, cached or uploaded.  It is on the
push path because a release cannot be gated by a nightly-only arm.  Its OVMF
work is two required cells, **WinPE S3 / VT-x** and **WinPE S3 / AMD-V**, each
a 2-CPU WinPE boot with the virtio-gpu device and the guest's own S3 ladder
(stage 5 gates the journal's nine markers across three cycles), plus the
boot-menu cell.  Those ramdisk cells gate the ladder only (under a WIM boot
WinPE refuses S3 and `SetSuspendState` returns rc=0 without an `SLP_EN`
write); two further required cells - the **flat** (non-ramdisk, `winpe off` +
offline `Control\MiniNT`) 2-CPU VT-x and AMD-V boots - complete a real
`SLP_EN` + S3 resume in WinPE on both back-ends (`docs/WINPE_VGPU_S3.md`
§3.20, §3.21).  It changes no row below: it is emulated evidence of the same
kind, and the board remains unvalidated for all of it.  The `rig` gate runs on
`ubuntu-latest`, where Bochs builds with `configure && make` and the firmware
with EDK II's CLANGPDB toolchain.  The rig boot reports
`[KAT] === Summary: 269 passed, 0 failed ===` on Penryn and the same total on
Merom, where every SSE4.1/SSE4.2/POPCNT/XSAVE
probe is emulated.  The verbose guest self-test runs in VMX non-root (its
CPUID.0BH.1 expectation is derived from the published vCPU set - one vCPU
means shift 0 - not hard-coded to 4), as do
the deferred VMLAUNCH, the launcher's `Sse42HvDxe` CPUID vendor leaf and the
no-crash check.

The root-mode busy-wait budgets (AP teardown, S3 park, ICR handshakes) calibrate
the ticks-per-millisecond figure at boot against the ACPI PM timer (FADT
`PM_TMR_BLK`, the fixed 3.579545 MHz counter), falling back to CPUID.15H/16H
and then to the conservative 5 GHz constant (the top of the band); the path
taken is logged, a measured reference outside 0.5-5 GHz is rejected, and the
value is published into the relocated runtime image before the OS handoff so
the S3 code can read it after ExitBootServices.  The CI rig's virtual TSC
advances at its instruction rate (~100 MHz), which the band rejects, so the rig
keeps the conservative constant by design.

The CI rig also builds a real Linux 6.10.14 guest from the pinned kernel.org
tarball plus `hw/ci/guest/x86_64_ci.config`, with a libc-free initramfs built
from `hw/ci/guest/init.c`.  The 2-CPU arm is **gating**: the real kernel boots
under VMX to `/init`, brings both vCPUs up and the guest prints `GUEST: DONE`;
the arm asserts the console text is *in* the captured frame (`docs/CI.md`,
"The Linux guest booted").  The x2APIC arms are gating too: `boot-linux-x2apic`
(the kernel on the x2APIC profile with a type-9-only MADT) and
`boot-linux-x2apic-s3` (three ACPI S3 cycles on that profile).

The loader and rig that make the Linux guest boot are described in `docs/CI.md`
("The Linux guest booted").  In the current tree the kernel is built with
`CONFIG_MCORE2`, the loader passes its physical entry, initramfs and
`type_of_loader`, and `console=tty0` paints on the PCI VGA that
`run-rig.sh --pci-vga` gives Bochs; the arm asserts the kernel's text is in the
captured frame.  No screenshot is published for the boot-menu chain: that
firmware offers only **VGA text**, so the capture hook fails by name
(`FLAT-FRAME`) instead of writing a blank PNG.

The CI rig does not test any hardware, and it does not change any row in this
section; see [`docs/CI.md`](docs/CI.md) before reading a green check as a
hardware result.  It **does** test S3 and a real OS, in Bochs: the required
`rig.yml` job `boot-ovmf-s3` runs the 2-vCPU suspend/resume cycle, and the
required `boot-linux-2cpu` job boots a real Linux 6.10.14 guest on 2 vCPUs.

### Verified

| Configuration | Result |
|---|---|
| OVMF 2-vCPU rig, Linux 6.10 (`fin_kat`/`fin_lin`, `v57d_kat2`/`v57d_lin2`) | reaches `/init`; the diag arm prints KAT `171/0`; 0 VM-entry failures, 0 triple faults, 0 resets |
| Clover/SeaBIOS 2-vCPU rig, Linux 6.10 (`fin_clov`, `v57d_clov3`) | reaches `/init`; guest kernel reports `smp: Brought up 1 node, 2 CPUs`; KAT `171/0` |
| Clover/SeaBIOS 1-vCPU S3 rig (`fin_s3c1`, `v57d_s3c1c`) | `S3 ARMED`; `S3INIT: WAKE-OK (0x3)`; KAT `171/0` |
| Clover/SeaBIOS 2-vCPU S3 rig, test-arm build (`fin_s3c2`, `v57d_s3c2c`) | `S3INIT: WAKE-OK`; `CPU1 is up`; KAT `171/0` |
| OVMF 2-vCPU x2APIC-profile rig, Linux (`fin_x2`, `v57d_x2b`) | reaches `/init`; the x2APIC-only platform profile (`PcdSse42HvForceX2ApicPlatform=TRUE`) is active, with the MSR-path APIC and the type-9 MADT rewrite |
| OVMF 2-vCPU **CI** rig, Linux 6.10 guest | the real kernel boots under VMX from the loader's `boot_params` + initramfs, brings 2 CPUs up, runs `/init` and the guest prints `GUEST: DONE`; COM2 reports KAT `174/0`, the deferred VMLAUNCH inside `ExitBootServices` and no triple fault/VM-entry failure.  The arm is **gating** |
| **VT-enable flow**, Bochs | offer with the derived bit, one-bit + checksum write, read-back, cold reset, `reverted` report; second process seeded with the persisted NVRAM reports `took effect`; checksum mismatch, `ALREADY_ATTEMPTED`, decline, TOCTOU and failed-read-back all refuse or restore with zero writes.  Eight arms, all steps green |
| **BIOS analyser corpus**, local acceptance (analysis version 5) | 1287 Intel-legacy images / 1288 cores: 1228 images (95.4%) answer, 59 refuse (13 true negatives, 2 defective ORIG images, 44 named gaps); K8/K10 batch 33/34 AMD ROMs answer.  Every common field is byte-identical to the version-4 baseline and the 19 `tc_*` fields are zero on all 1288 Intel cores.  Version 5 adds Phoenix/TrustedCore: the three HP `sp48125` images decode to 34 modules (21 LZINT) each and are refused `REFUSED_TC_GATE_NOT_VM_CR` — the item token `0x0120` writes MSR `0xC0011000`, not `VM_CR`.  No ROM committed; every hash unchanged (`docs/VTX_ROM_CORPUS_VALIDATION.md` §15.1, `docs/TRUSTEDCORE_VTX_ANALYSIS.md` §9) |
| **SPI reader**, Bochs `boot-spi` (`patch 0009`/`0010`) | the unmodified `VtxReadRom()` reaches rung 1 (ICH7), rung 2 (AMD SB) and rung 3 (nVidia MCP); each 1 MiB dump is byte-identical to the synthetic flash (`sha256 41fc069c...fdddf`); a deliberate program opcode is refused (`docs/SPI_ROM_BACKENDS.md` §5) |
| **AMD-V (SVM) bring-up**, Bochs K8/K10 models | minimal `VMRUN`, M2 POPCNT+CRC32 on 1 and 2 CPUs, M3a guest page-table resolution, `EVENTINJ`, decoder 100/100, M3b CR intercepts and `CR0.PG` illusion, MSR/I/O policy, the OS-AP CPU-set pin, and the deferred launch/M3 marker on 1 CPU (`launch exits=809 = 9/796/4`) and 2 CPUs (`=1171 = 20/1142/9`; `MpInitChangeApLoopCallback() done!`, `M2: PASS on 2 CPU(s)`); the launch VMCB intercepts `#UD`, so the launched guest's `POPCNT`/`CRC32` are emulated (`popcnt=13`, `crc32c=0x92A950E4`, `AP proof PASS`) while the guest-visible MADT/CPUID advertise the CPUs the launch pre-staged; VT-x 2 CPUs also completes (`why=ebs total=155`, marker); the backend is **Bochs-only and runtime-selected** (one image, gate chooses SVM on an AuthenticAMD part); the required `boot-linux-amd` / `boot-linux-amd-s3` arms boot Linux 6.10.14 to `/init` with 2 CPUs and complete an S3 cycle in Bochs; no board ran it |
| OVMF 2-vCPU rig, Windows 11 25H2 WinPE (`v56g_shell`, `v56g_kd`) | WinPE console at `X:\Windows\System32>`; KD probe reads `KeNumberProcessors=2`, `KeActiveProcessors bitmap0=0x3`, `KiBugCheckData=0` |
| Bochs/SeaBIOS GPT+ESP rig (`gpt-ata`, `gpt-usb`, `gpt-install`) | a GPT disk with a FAT32 ESP boots the whole chain through stage 1 (446 B of the protective MBR) with **no USB stick**, as an ATA disk and as an OHCI USB disk; the installer writes the committed stage-1 bytes and the ESP VBR, its read-back verifies, repair is a no-op (`stage1=0 vbr=0 files=0`), uninstall restores the code area, and a FAT16 ESP is refused (`hw/install/README.md`) |
| DUET+CSM ATA probe, entry-time launch (the default) | the boot menu runs the BIOS INT 10h/INT 13h thunks as guests; `bootmgfw.efi` prints `Loading files...`; 1024+ thunk round trips; no refusals |
| CPU-gate fault injection (`PcdSse42HvCpuGateFault` = 1..4) | each refusal/degrade branch executes; refusals show no VMXON, no VMCS, no KAT, no launch |
| Forced panic (`PcdSse42HvPanicTest=1`) | the panic screen paints and the machine freezes with no reset |
| Deferred-gate failtest (`PcdSse42HvTestForceRefuse=TRUE`, OVMF 2-vCPU) | the deferred final gate runs the fail-stop: `FAIL-CLOSED (deferred launch gate refused (final machine description))`, AP1 `leaving VMX operation (VMXOFF)`, `every launched AP left VMX`, BSP `POST 0xE3`; the launcher never gets control back (audit N-3) |

The `171/0` rows are the last recorded full-battery figures from the
`fin`/`v57` runs; they are kept as history.  The current tree measures
**269 passed, 0 failed**, and the CI rig asserts the measured total against the
source floor of **265** rather than a pinned figure; the count includes
table-driven vectors, so it is never treated as a compile-time constant
(`hw/emu/EmulatorKAT.c`, `docs/CI.md` "The KAT total").  The same battery runs on the
Merom model; the SVM build runs it before the AMD gate and adds its own
CR-policy (35/35), decoder (100/100) and M2/M3b checks, but the full VT-x
parity list in `docs/SVM_DESIGN.md` §13.7 is still open.

### Not verified

* **The install feature on a real disk.**  Everything in `hw/install` -
  stage 1's GPT walk, the ESP boot-sector graft, the install/repair/uninstall
  write path and its read-back - was measured only in **Bochs 3.1 + SeaBIOS**
  (`gpt-ata`, `gpt-usb`, `gpt-install`, `hw/install/README.md`).  No board has
  run it and no real Windows ESP (Windows setup or `MBR2GPT`) has been installed
  to.  The active-partition convention is **not** a dependency: the firmware
  executes the MBR code we write, and stage 1 parses the GPT itself - the
  "active partition" check belongs to MBR *programs*, and stage 1 replaces that
  program (`hw/install/README.md`).  A 4K-native disk, a BitLocker metadata
  block that is not at the start of a basic-data partition, and the NV-flush
  consequence on a real shared ESP are likewise unproven; the code refuses the
  first two.
* **The driver completing an OS boot on the target board.**  The board has run
  the driver ([`docs/V60_KAT_XSAVE_LEGACY_FDP.md`](docs/V60_KAT_XSAVE_LEGACY_FDP.md))
  and reached Windows' boot logo and then hung - undiagnosed, and
  board-observed (†) rather than captured; that is the current high-water mark.
  No completed OS boot, no photo of the driver-entry banner, the milestone
  block or the panic screen from the board is recorded.  The *pre-driver* boot
  chain reaches DUET's DXE console (`WELCOME TO EFI WORLD!` in text mode), not an
  OS.  On this board the graphics device is a **PCI** VGA (Intel G41 IGD), and a
  PCI VGA makes DUET's `BiosVideoThunkDxe` bind and call `INT 10h` through its
  16-bit thunk at BDS, where, without the fix, the thunk's return path pops an
  uninitialised `EFLAGS` with `TF=1` and triple-faults BDS; DUET patch 0007
  initialises that word, the rebuilt loader is in the shipped image, and the
  `slot1=pcivga` rig reaches the boot menu (`hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md`).  A triple fault
  at BDS happens *after* `WELCOME TO EFI WORLD!` and looks exactly like the black
  screen the pre-driver chain showed.  The board's own IGD VGA BIOS return has
  not been observed, so a board reset loop versus a freeze is still the way to
  tell a thunk fault from a USB-path stop without a serial port; no such capture
  exists yet.  Also run on the board: the `bigstub450k` image (printed
  `load=12345678 E820=0Be A20=K`, proving the BIOS's USB-HDD INT 13h path works)
  and the boot7 trace images (full trace plus Clover's banner).  The prebuilt
  **old-Clover r4428 and r4961 images have never run on hardware** - they are
  Bochs-proven candidates only, not a validated fallback.  No completed OS boot
  on the board is recorded, and the boot-logo observation above has no capture
  yet.
* **S3 on real silicon.**  Every `WAKE-OK` result is from a Bochs rig.  No S3
  cycle on the board is recorded.
* **A full Windows 11 25H2 installation.**  The furthest Windows result is the
  25H2 kernel in WinPE reaching its command prompt, on the OVMF rig.
* **65 nm Core 2 silicon.**  The SSE4.1 `#UD` path runs end to end in
  Bochs on the reconstructed Merom model (`boot-merom`), but no 65 nm part
  has run this driver, and the model is not silicon.  **NetBurst** has had no
  execution at all; it is implemented and KAT-covered only.
* **Entry-time launch over USB on real hardware.**  The exact release image is
  exercised in Bochs with the source-built no-SMM SeaBIOS (`docs/CI.md`); the
  board still has no recorded USB boot.  The emulator proof is not a hardware
  measurement.
* **Real-hardware validation of anything.**  The project's rule is that an
  unverified claim is named as unverified; this section is that rule applied.
* **The VT-enable flow on a board.**  No CMOS write and no `rdmsr` confirmation
  has been made.  The flow's evidence is Bochs with the FEATURE_CONTROL, ICH7 SPI
  and NVRAM models; the board's firmware may accept the bit, revert it, or clear
  it, and the offer says so.  The first board run is the experiment.
* **The BIOS analyser against a live setup menu.**  The derived bit is read from
  the image's own token, item record and checksum loops.  For the 1228 answering
  Intel images (and 33/34 AMD ROMs) that is **[proved from the image]**, not a
  menu trace, a CMOS dump, `rdmsr(0x3A)` or `rdmsr(0xC0010114)` on the board.
  The 44 named gaps are refusals, not guesses, and closing them is parser work,
  not a tolerance.
* **Real flash.**  The ICH7, AMD SB and nVidia MCP readers have only run against
  Bochs models.  Real ROM Armor/IMC state, GPIO routing, part size and read
  timing are unproven; the reader refuses rather than guessing when it can.
* **AMD-V on real hardware.**  The SVM backend has not run on a K8/K10 board
  (`docs/CI.md`; no AMD machine exists here).  One image carries it and the CPU
  gate installs it on a usable AMD-V part.  In Bochs the required
  `boot-linux-amd` arm boots Linux 6.10.14 under SVM - the OS starts its own AP
  and reaches `GUEST: DONE` - and `boot-linux-amd-s3` completes the full S3
  cycle.  The required WinPE S3 / AMD-V cell passes all five stages (2-CPU
  WinPE, console, marker, `NPROC=2`, the guest's own S3 ladder journal), and
  the **flat** `winpe off` AMD-V cell completes real S3 sleep/resume cycles in
  WinPE, as does the flat VT-x cell.  Every S3 test runs three suspend/resume
  cycles; all four cells are green with three cycles each (`docs/WINPE_VGPU_S3.md` §3.22).
  All of that is Bochs evidence; the board remains open.

### Known limitations

* **The VT-enable flow is best-effort, not a promise.**  It writes one derived
  CMOS bit plus the checksum bytes that cover it, then cold-resets.  A firmware
  that rejects the change loads its defaults and reverts it; the next boot says
  so, and `ALREADY_ATTEMPTED` suppresses a second offer so the menu cannot loop.
  It never writes when the image's checksums do not verify, when the battery bit
  is clear, or when `[Y]` is not pressed.
* **AMD-V is Bochs-only.**  One image carries both back-ends and the gate
  installs AMD-V on a usable AuthenticAMD part; no K8/K10 board has run it, and
  the Bochs evidence is not a hardware-supported claim.  On the OS-AP path the
  SVM launch advertises only the CPUs it pre-staged, and the OS's own
  INIT-SIPI-SIPI starts the parked AP as a `VMRUN` guest; the required
  `boot-linux-amd` / `boot-linux-amd-s3` arms measure 2 CPUs online and a full
  S3 cycle under a real Linux guest (D13/D14/D16 in `docs/FEATURE_COVERAGE.md`).
  Still unproven: **no AMD board**, a Windows S3 sleep/restore on **silicon**
  (the flat WinPE AMD-V cell completes it in Bochs: `docs/WINPE_VGPU_S3.md`
  §3.21), a fourth suspend/resume cycle, and NMI/SMI delivery beyond the
  measured timer path.  The ramdisk WinPE S3 / AMD-V cell is required and
  **passes all five stages** (see `docs/SVM_IDENTITY_MAP_PDPT.md` §5); the flat
  AMD-V cell is required too and completes the S3 cycle (wake selector and host
  NMI gate on resume).  The WinPE S3 / VT-x cells pass as well.  Three cycles
  are proved in Bochs for all four cells (`docs/WINPE_VGPU_S3.md` §3.22,
  `docs/S3_VTX_AP_RESUME.md` §8).
* **No EPT isolation.**  Guest-physical memory is host-physical memory, and a
  guest kernel can read or write the hypervisor.  This is a compatibility shim
  for a trusted single-tenant guest, not a security boundary
  (`docs/V48_AUDIT_FIXES.md`).  The VM86 thunk map even grants CPL3 write access
  to all of 0-4 GiB, including the hypervisor image and page tables, because the
  firmware's own thunks write low memory; that is an accepted design constraint
  (the `N9` comment in `hw/vmx/VmxHost.c`), not an accident.
* **MTRR and PERF pass-through.**  A guest `WRMSR` to an MTRR or to
  `IA32_PERF_STATUS`/`IA32_PERF_CTL` reaches the real MSRs and changes the host's
  memory types or performance requests.  This is documented as a host-integrity
  exposure in `hw/guest/Msr.c` and accepted on this CPU class.
* **No VPID.**  Guest translations are not tagged; CR3 load/store exiting is
  requested, so every address-space switch is a VM exit (`hw/vmx/Vmx.c`).
* **The half-armed edge if `ExitBootServices` is never called** (the
  `PcdSse42HvLaunchAtEntry=FALSE` path only: with the shipped entry-time
  default the BSP is already a guest).  The APs are already in VMX non-root at
  driver entry, while the BSP is still native.  A loader that never calls
  `ExitBootServices` leaves a split machine: native BSP, virtualized APs.  This
  is fail-open and cannot be detected by a timer; it is documented in
  `hw/docs/out/Sse42Hv_EBS_DEFERRAL_AUDIT.md` §4.
* **Bochs RSM/VMX restore is non-conformant for a guest without Unrestricted
  Guest.**  It skips fixed CR0.NE and PE/PG that Intel SDM Vol. 3C 26.7/26.8
  and 34.14.2 require RSM to force.  Stock SeaBIOS 1.16 uses that SMM call32
  path for USB-legacy INT 13h; the release probe avoids it by building pinned
  SeaBIOS with `CONFIG_CALL32_SMM=n`, which uses the conformant direct
  transitions.  The GPT/ESP rig's three OHCI-USB arms still boot a deferred
  prod build (`-DeferredLaunch`, `PcdSse42HvLaunchAtEntry=FALSE`); entry-time
  USB is covered by the release probe and remains unproven on the board.
* **A refused/failed deferred launch is not the same edge.**  If the launch
  fails (or a gate refuses) and any AP is already virtualized,
  `Sse42HvRefuseOrFailStop` tears the APs down and POST-halts (0xE3) rather than
  returning a split machine; only a machine with no AP launched continues
  natively.  The final gate inside `Sse42HvDeferredLaunch` calls
  `Sse42HvRefuseOrFailStop` itself, so an AP-virtualized machine POST-halts on
  either refusal point.  The test-only `PcdSse42HvTestForceRefuse` injects
  at the deferred gate (the entry-time gate does not shadow it) and the failtest
  image proves the AP teardown + POST 0xE3 there; the shipped PCD value stays
  FALSE.
* **Graphics-mode panic is best effort.**  The VBE query describes the mode the
  OS selected only when the firmware's real-mode BIOS is still callable; the GOP
  cache describes the mode at entry/ReadyToBoot and can be stale if the loader
  changes geometry later.  A mode that cannot be described falls through to the
  VGA text screen and the POST toggle.  The active framebuffer probe is off by
  default (`PcdSse42HvPanicGfxProbe=FALSE`).
* **The previous-run record page is best effort.**  It is validated against the
  UEFI memory map and, if none of the fixed candidates is free, discovered from
  the map (`hw/platform/Sse42HvPanic.c`); but there is no persistent storage that could make
  the same page be chosen after a cold boot, so a cold boot normally shows no
  previous record and a warm reset usually does.
* **A wedged VM86 device wait spins instead of parking.**  The HLT no-op
  policy (see §3) retires a thunk `HLT` with `IF=0`/`VIF=0` so the BIOS polling
  loop can make progress; if the device never responds, the guest spins at 100%
  CPU rather than sitting in a park.  The bounded POST 0xEA storm marker is the
  only observability.  This is the deliberate trade for the DUET+CSM hang; real
  hardware with the same `HLT` would also sit forever, but it would not burn
  power doing so.
* **Multi-vCPU S3 is armed, but its real-hardware resume is unvalidated.**  S3
  has no build switch - the legacy `PcdSse42HvS3Enable`/`PcdSse42HvS3TestArm`
  PCDs do not exist - and every build arms S3 when the platform can service it.  A multi-vCPU resume re-parks every AP.  The 2-CPU cycle is
  proved in Bochs on both resume mechanisms (`docs/S3_VTX_AP_RESUME.md`,
  `docs/S3_SVM_AP_RESUME.md`); real-hardware resume is unvalidated on either
  backend.
* **No AVX.**  XSAVE is limited to x87+SSE; `XSETBV` of XCR0 bit 2/3 raises
  `#GP`.  Software that requires AVX will not run.
* **X64 firmware only.**  A 32-bit UEFI firmware cannot load the module.
* **Emulated features must be disclosed.**  Condition 3 of the driver licence is
  a distribution obligation; see the next section.
* **Cost.**  Every emulated instruction is a VM exit.  The measured cost under
  Bochs is ~204 µs per emulated PCMPISTRI exit (`docs/V35_EXIT_PROFILE.md`);
  that figure is an emulator instruction-count measurement, not silicon
  performance, and it is why the exit path is so carefully bounded.

## 9. Emulated features and disclosure

The features below are provided by **software emulation** and are **not
provided by the hardware**.  This is the user-visible statement that `NOTICE`
requires and that condition 3 of `LICENSE-Sse42HvDxe` makes a distribution
obligation:

* **POPCNT** (`CPUID.01H:ECX[23]`) — emulated on every processor the driver
  accepts.
* **SSE4.2** (`CPUID.01H:ECX[20]`) — CRC32, PCMPESTRI/M, PCMPISTRI/M, PCMPGTQ
  and the rest of the set, emulated on every accepted processor (no Core 2 has
  it).
* **SSE4.1** (`CPUID.01H:ECX[19]`) — native on 45 nm Core 2, emulated on 65 nm
  Core 2.
* **XSAVE / OSXSAVE** (`CPUID.01H:ECX[26]/[27]`) — emulated, with an x87+SSE
  state model: XCR0 mask `0x3`, 576-byte area, XSAVEOPT.  AVX and above are
  neither advertised nor accepted.
* **x2APIC** (`CPUID.01H:ECX[21]`) — only in the opt-in
  `PcdSse42HvForceX2ApicPlatform` profile; the default is the firmware's xAPIC.

AES-NI, PCLMULQDQ, MOVBE and RDRAND are emulated but deliberately not
advertised (`NOTICE` §2).  This is a **performance** decision, not a missing
mechanism: the OS does not require them, applications carry their own
implementations, and publishing the bits would make those applications take the
driver's emulated path - at least one VM exit per instruction, against a handful
of cycles for the native instruction.  The emulation stays in the tree as a
**safety net** for software that runs the instruction without checking CPUID,
which would otherwise `#UD`.  The bits become publishable only when the
per-instruction exit is removed - native execution on a host that has the
feature, an architectural or hardware assist, or a VMM pass-through - not when
the emulator gets faster, because the exit stays on the path (see the four-state
taxonomy in [§2](#the-design-contract-add-preserve-hide)).  No silicon
measurement is needed to reach that conclusion; one would only quantify the gap.
RDSEED is the different case: emulated from the same DRBG but
architecturally an entropy source, and the fallback is not one, so its bit stays
clear for a reason of correctness, not performance.  The guest is not lied to
about being virtualized:
`CPUID.01H:ECX[31]` is set and `CPUID.40000000H` reports the vendor signature
`Sse42HvDxe`; VT-x is hidden because the firmware's hypervisor is using it.

`NOTICE` is the authoritative list, with the CPUID bit, the guest-visible
behavior and the source file for each entry.  Reproducing `NOTICE` unmodified in
the product documentation satisfies condition 3 (see
`LICENSE-Sse42HvDxe` §3(d)).

## 10. Building and testing

```bat
:: the driver only (DEBUG and RELEASE), from a standard EDK II tree
powershell -ExecutionPolicy Bypass -File tools\build_efi.ps1

:: the hardware-profile images (private package; -Repo points at the worktree)
powershell -ExecutionPolicy Bypass -File tools\build_hw.ps1 -Profile hw
powershell -ExecutionPolicy Bypass -File tools\build_hw.ps1 -Profile hw ^
    -NestedPm -EntryLaunch

:: the DUET/CSM images
call hw\duet\scripts\build_duet_rel.cmd
call hw\duet\scripts\build_fv.cmd
call hw\duet\scripts\build_image.cmd

:: the released legacy-BIOS USB image (driver + boot manager + DUET firmware)
powershell -ExecutionPolicy Bypass -File .github\scripts\build-profiles.ps1 ^
    -EdkRoot C:\edk2 -RepoRoot . -OutDir out\release-efi -Profiles prod
powershell -ExecutionPolicy Bypass -File .github\scripts\build-bootmenu.ps1 ^
    -EdkRoot C:\edk2 -RepoRoot . -OutDir out\bootusb
python hw\release\mk_bootusb.py --driver out\release-efi\Sse42HvDxe_prod.efi ^
    --bootmenu out\bootusb\Sse42HvBootMenu.efi --out out\Sse42Hv_BootUSB.img ^
    --json out\bootusb_layout.json
python hw\release\verify_bootusb.py out\Sse42Hv_BootUSB.img --layout out\bootusb_layout.json
:: and the emulator proof (Bochs + SeaBIOS, USB mass storage or ATA)
python hw\release\probe_bootusb.py --bochs <bochs.exe> --bios <bios.bin> ^
    --vgarom <vgabios.bin> --image out\Sse42Hv_BootUSB.img --mode usb ^
    --out-dir out\probe --tag usb-release
```

[`hw/release/README.md`](hw/release/README.md) documents the image layout, the
257.5 MiB floor, the write mode, the probe and exactly what the image contains;
`.github/workflows/release.yml` is the pipeline that publishes it.

The **GPT/ESP install** path has its own tools and probe
([`hw/install/README.md`](hw/install/README.md)):

```bat
:: stage 1 (446 bytes), from source; --check re-assembles and fails on drift
python hw\install\mk_gptstage1.py
python hw\install\mk_gptstage1.py --check
python hw\install\mk_gptvbr.py

:: a GPT disk with a FAT32 ESP: the Phase-0 proof image, and its re-parse
python hw\install\mkgptdisk.py --out out\gpt\esp32.img ^
    --driver out\release-efi\Sse42HvDxe_prod.efi ^
    --bootmenu out\bootusb\Sse42HvBootMenu.efi --json out\gpt\esp32.json
python hw\install\mkgptdisk.py --verify out\gpt\esp32.img

:: boot it (ATA, or as a USB disk with --usb) and assert the menu/driver markers
python hw\install\probe_gptboot.py --bochs <bochs.exe> --bios <SeaBIOS> ^
    --vgarom <VGABIOS> --target out\gpt\esp32.img --out-dir out\probe --tag gpt-ata ^
    --require "SSE42HV-BOOTMENU: begin" --require "driver ACTIVE - KAT passed"

:: the installer without a keyboard (TEST build; the shipped image has no autotest)
powershell -File .github\scripts\build-bootmenu.ps1 -EdkRoot C:\edk2 -RepoRoot . ^
    -OutDir out\gpt\autotest1 -Defines SSE42HV_BOOTMENU_INSTALL_AUTOTEST=1
```

On the machine itself the feature is the **`A`** key of the boot menu: it scans
every disk read-only, refuses anything it cannot prove safe, and writes only
after the word `INSTALL` has been typed.

The EDK II module is also buildable directly from its DSC (`Sse42HvDxe.dsc`,
X64, CLANGPDB or the GCC family).  The build helper scripts are the ones that
reproduce the published profiles; see `hw/README.md` and `hw/duet/README.md`
for the upstream trees, toolchain versions and absolute paths they expect.

**Calling convention.** The hand-written `.S` files (`hw/vmx/VmxAsm_ms.S`,
`hw/vmx/VmxAsm_sysv.S`, `hw/vmx/VmxExitAsm.S`, `harness/BootProtocolAsm.S`) are assembled
with the compiler's default x86-64 convention, and that default differs
between Microsoft x64 (MSVC, clang-cl, MinGW: `rcx, rdx, r8, r9`) and System
V AMD64 (GCC and clang on ELF: `rdi, rsi, rdx, rcx`).  `hw/vmx/VmxAsmAbi.h` makes the
choice from the toolchain and each file asserts which variant it is;
`docs/ASM_ABI.md` is the inventory.  A mismatch **compiles and links cleanly
and fails only at run time** - VMXON with a garbage region address, VMFUNC
with a garbage EPTP index (audit L-7), or an EFIAPI callee entered with the
wrong registers at the first VM exit.  Before changing a register in a `.S`
file, read the two-ABI table at the top of that file.

**The KAT gate runs on every boot.**  The driver entry point runs the emulator
KAT suite and the other self-tests before any VMXON or guest launch; a failure
returns an error from the entry point and the guest is not launched.  The pass
or failure is visible in the log as:

```
[KAT] === Summary: <N> passed, <M> failed ===
[KAT] *** <M> EMULATOR DEFECT(S) DETECTED - refusing to launch guest ***
```

On the hardware profile the same decision is also written to the screen as
`Sse42Hv: KAT PASS` / `Sse42Hv: KAT FAILED (<status>) - guest NOT launched`.
The KAT is the reason a regression in the emulator becomes a boot failure rather
than silent data corruption in the guest.

The same three gates run in CI: `verify.yml` (repository invariants, no build,
including the ASM ABI audit), `build.yml` (the five profiles, warning-free, on
Windows) and `rig.yml` (the driver built into OVMF and booted under Bochs on
Linux, with the KAT total and the deferred-launch handoff asserted).  [`docs/CI.md`](docs/CI.md) states exactly what those checks
do and do not prove, and its "Current status" section records which of them
have actually run green; they are emulated evidence, never hardware
validation.

## 11. Licence and credits

This repository is **not under a single licence** (`LICENSE` is the map):

* **The driver** — the sources and build metadata listed in `LICENSE` — is under
  the **Sse42Hv Emulation Disclosure License 1.0**,
  `SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0`: BSD-2-Clause-
  Patent plus the mandatory emulation-disclosure condition.  Full text:
  `LICENSE-Sse42HvDxe`.
* **Everything else written for this project** — `tools/`, `hw/duet/`,
  `hw/docs/`, `scripts/`, `docs/`, `harness/`, and the `out/*.md` evidence files
  in the development workspace — is **BSD-2-Clause-Patent**.
* **Third-party material** (EDK II/DuetPkg, Clover, Bochs, ACPICA, NASM,
  Perl/Cygwin, the test payloads) keeps its own licence; see `NOTICE` §5.  That
  section also records one open item: the two Bochs-transcribed oracle scripts
  and the KAT headers generated from them are derivative works of Bochs (LGPL)
  and carry no SPDX header yet.

The author and copyright holder is **Eduardo José Tagle**
`<ejtagle@hotmail.com>` (`AUTHORS`).  Tools and reviewers who assisted are
credited, as assistance only, in `CREDITS`.

## 💖 Support the Project

Bringing clean, unmodified **Windows 11 24H2+** support to **Intel Core 2** processors takes countless hours of reverse engineering, low-level debugging, and testing across different chipsets.

If this project saved your old machine from becoming e-waste or helped you in your workflow, please consider supporting my work:

* ☕ **[Buy me a coffee on Ko-fi](https://ko-fi.com/ejtagle)** *(One-time tips via PayPal)*

### Where do donations go?
* **Test Hardware:** Sourcing specific LGA 775 motherboards, Core 2 Duo/Quad/Extreme CPUs, and legacy chipsets to ensure broad compatibility.
* **Development Time:** Maintaining support for upcoming Windows 11 feature updates and new builds.

---

Copyright (c) 2026 Eduardo José Tagle <ejtagle@hotmail.com>

## History notes

### Provenance moved out of the body

* The boot-menu capture is the image at commit `23318bd`; the `BlockSize=0` no-media bug is commit `2a56b09` (its `[U]` board result is in `docs/USB_NATIVE_HARVEST.md`).
* PCID and TSC_DEADLINE were masked on 2026-12-11 rather than left advertised-but-unhonoured.
* `PcdSse42HvS3Enable` and `PcdSse42HvS3TestArm` were deleted on 2026-12-12; `hw/s3/S3Resume.c` had come to read them only to print them, so a build with either FALSE behaved exactly like one with it TRUE.
* The late-copy fallback was removed in commit `adcf029`; the entry point returns before the body when the early copy fails.
* The Merom measurement was taken on 2026-12-08: the KAT battery reported its full total with `0 failed`, the guest self-test `15 passed, 0 failed`, the guest CPUID overlay was identical to the Penryn run (`ecx=0x84B8639D`), and the `ExitBootServices` exit summary had four more exception exits than Penryn (`r0=11` vs `7`).
* The DUET baseline is `edk2-stable201808` at commit `cb5f4f45ce1fca390b99dae5c42b9c4c8b53deea`, plus the thirteen patches in `hw/duet/patches`.
* The flat WinPE cells were measured with wake selector `d24a76c` and host NMI gate on resume `10b8e22` (`docs/WINPE_VGPU_S3.md` §3.20-§3.21).  The board's `CPUID.1:ECX` word was recorded at commit `87c664b` (`hw/release/bootmenu/Sse42HvBootMenu.c`).
* The VT-enable flow was measured in Bochs in run `48290850820`; the OVMF 2-vCPU CI Linux run was `48081617616` at commit `fd871d9`, and the VT-enable flow CI job was run `48290850820` (job `148278215299`, commit `240d005`).
* The BIOS analyser corpus acceptance was at commit `15c523a`, analysis version 5.
* The ramdisk WinPE S3 / AMD-V cell passed all five stages in run `50361762297` (2026-12-18), after the paging-provider `0bd941f` and NMI-doorbell `8c1df88` fixes (`docs/SVM_IDENTITY_MAP_PDPT.md` §5); the flat AMD-V cell was verified in required `winpe` run `50643103693`.  Three cycles per cell: `winpe` run `50714417951` and `rig` run `50714417895`, both on `fd88f7d` (`docs/WINPE_VGPU_S3.md` §3.22, `docs/S3_VTX_AP_RESUME.md` §8).
* The invalid `XSAVE_LEGACY_FDP` vector was fixed and replayed on another Intel part; the board boot KAT was `173/174` (`V60`) until then.  The boot KAT is `269/0` in Bochs.
* Pre-driver board chain: before the driver ran, Clover r5176 (the prebuilt release) cleared the screen, printed its `7` stage marker and reset in under a second; an instrumented loader printed `Clover revision: 5176` but never reached `LoadDrivers`, and no `\EFI\CLOVER\misc` log was produced.  Plain DUET, before the CSM work, reached `WELCOME TO EFI WORLD!` in text mode and then went black; the black screen was attributed to DUET's own EHCI stack not seeing the USB stick, but that attribution was never proven.  The PCI-VGA thunk fault (DUET patch 0007) is the better, fixed candidate; the next board session can tell the two hypotheses apart without a serial port (the POST screen / `WELCOME TO EFI WORLD!` reappearing means the thunk fault; a frozen banner means the USB path), and with a COM1 capture the distinction is the DUET stream restarting versus stopping.
* An earlier "HP locks AMD-V with `SVMDIS|LOCK`" claim (carried from external research) is not supported by these images; see `docs/TRUSTEDCORE_VTX_ANALYSIS.md` and `docs/AMD_SVM_ROM_ANALYSIS.md`.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-25 | release/entry-time-usb-probe | Release probe builds SeaBIOS 1.16.0 from pinned source with CONFIG_CALL32_SMM=n and passes entry-time USB; the VMM preserves full 32-bit ESP on the nested-PM to VM86 return. The Bochs RSM defect is recorded as a model limitation and no longer blocks the probe. |
| 2026-12-24 | task/svm-entry | AMD-V entry-time launch: the SVM backend launches the BSP at driver entry like VT-x (`PcdSse42HvLaunchAtEntry=TRUE`), so the firmware and the Windows boot loader run as SVM guests with the emulator active from the first instruction - no Windows code in host mode.  The SVM launch VMCB takes the caller's own IDTR (`mSvmHostNmiSavedIdtr`), not the host NMI-gate table (which is the HOST IDT; the first guest timer interrupt had hit its `cli; hlt`).  The MADT CPU-set pin and the AP invariant run at ExitBootServices in the guest (`SvmEntryLaunchPinGuestCpuSet`; the MADT does not exist at driver entry), `SvmLaunchQuiesceTimer` only for the deferred (PCD FALSE) launch, and the guest-CPUID evidence is logged before the launch (so the EBS bookkeeping does not call the runtime SetVariable from the guest).  The AMD-V rig arms (Linux, Linux S3, two-model) are green; VT-x unchanged. |
| 2026-12-23 | feature/entry-time-launch | Entry-time launch is the shipped default (`PcdSse42HvLaunchAtEntry=TRUE`, `PcdSse42HvThunkNestedPm=TRUE`, VT-x backend; the AMD-V backend keeps the ExitBootServices launch): the thunk guest models VM86 real mode and nested 32-bit protected mode, unpaged then paged (a `PG=1` transition commits the guest's own CR3 and CR4.PAE, and `PG=0` re-arms the illusion); the thunk-return RFLAGS is the guest's own flags at the `mov cr0`, the `popfq` window stays interrupt-disabled, and a VM86 POPF writes VIF; the DUET+CSM entry-time boot reaches the boot menu and `bootmgfw.efi`.  The S3 PI resume and SVM rig arms stay green with the flip (guest init drains its console before S3; the S3 assertion takes the per-cycle ring-0 far-jump handover as the FACS-transfer evidence, because the 16-bit marker can interleave with the AP's UART output). |
| 2026-12-23 | docs/board-memtest-note | A UEFI memtest86 stick booted through the menu with the hypervisor active; whether it calls `ExitBootServices` is not recorded. |
| 2026-12-23 | docs/board-native-usb-result | Native USB board re-test: `[U]` mounts the stick, a WinPE 25H2 stick swapped in lists its two bootable entries; the selected entry reaches the Windows logo and hangs. |
| 2026-12-22 | rig/x2apic-linux-s3 | x2APIC Linux arm fixed (guest MADT entry offset 44) and promoted to required; new required x2APIC+S3 Linux arm; docs updated. |
| 2026-12-22 | svm/unflag-always-on | Always-on switches removed: SSE42HV_SHADOW_PAGING, SSE42HV_SIPI_VM86, SSE42HV_SIPI_SENDER_LAUNCH and SSE42HV_VM86_REALMODE_THUNKS are gone (the paths are unconditional); PcdSse42HvS3WakeChain, PcdSse42HvPanicScreen and PcdSse42HvPanicGfx are gone (their features are always compiled in and enabled). |
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-22 | docs/current-state-cleanup | Moved the flag-deletion, first-green and first-Windows-guest notes out of the current-state text into this table; no behaviour change. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11: in-body correction notes rewritten as current-state statements; history table added. |
| 2026-12-21 | `c88ea48` | docs: three suspend/resume cycles in every S3 test - all four cells green on fd88f7d |
| 2026-12-20 | `91440b3` | docs: flat WinPE AMD-V S3 passes on 10b8e22 - wake selector + host NMI gate on resume |
| 2026-12-20 | `43c46a1` | winpe: require the flat S3 cells; assert the flat AMD-V cell in SVM mode |
| 2026-12-18 | `bf7baf8` | docs: the four-cell S3 matrix is green on 8c1df88; record the two AMD-V fixes |
| 2026-12-16 | `06430c3` | docs: record the first gated WinPE S3 / AMD-V run (49913034330): 3 green / 1 red |
| 2026-12-16 | `dc623d3` | svm: map the PDPT entry for the block's 1-GiB window; gate SHUTDOWN on its exit code; promote WinPE S3 / AMD-V to a required CI cell |
| 2026-12-12 | `3a757f0` | build: move the guest/platform/gfx modules into hw/ (source-tree step 4/4) |
| 2026-12-12 | `a4a850b` | build: move CPUID/APIC and ACPI/S3 into hw/cpuid/ and hw/s3/ (source-tree step 3/4) |
| 2026-12-12 | `81c8884` | build: move the instruction emulator into hw/emu/ (source-tree step 2/4) |
| 2026-12-12 | `2b1746e` | build: move the VT-x backend into hw/vmx/ (source-tree step 1/4) |
| 2026-12-12 | `c1899dc` | docs: close the matrix contradictions; add the installer operator rig |
| 2026-12-12 | `7dfb2b1` | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-12 | `7b01247` | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-12 | `4d49bc6` | docs: correct the four claims the KAT and S3 branches superseded |
| 2026-12-12 | `3f70745` | one image, both back-ends: runtime CPUID selection, refused per vendor |
| 2026-12-12 | `9d0e840` | ﻿kat: one vector per emulated form, and the #UD/#GP class XSAVE got wrong |
| 2026-12-11 | `1448e04` | docs: the tier-2 rationale is arithmetic, and #UD is not a contract |
| 2026-12-11 | `9ef195d` | docs: record why the four performance hides are hidden |
| 2026-12-11 | `a23fadc` | docs: the goal as a three-tier contract, the two tracks, and the hides |
| 2026-12-11 | `2c28355` | docs: correct the eight stale claims AGENTS.md points a new agent at |
| 2026-12-10 | `493c08e` | docs: state the launch #UD fix, the OS-AP CPU pin, and the moved fingerprints |
| 2026-12-10 | `0072853` | duet: ship patch 0013 and rebuild the FV/loader blobs |
| 2026-12-10 | `1debd79` | docs(svm): record the post-merge 1164 fingerprint, its bisected cause and the SVM limits |
| 2026-12-09 | `caa1d41` | feat(duet): ship OHCI, one BlockIo per medium, and the measured [U] path |
| 2026-12-09 | `5abb4dc` | feat(duet): unify the patch series, rebuild the FV, and dedup the block devices |
| 2026-12-09 | `894e2da` | fix(duet): restore the legacy-USB handoff PCD; ship the USB diagnostic |
| 2026-12-09 | `99f0f05` | feat(duet): re-land the INT13 BlockIo path read-write, with the NVF gate |
| 2026-12-09 | `ffa4d29` | docs: the fourth firmware family, the HP correction, and the 15-patch wiki |
| 2026-12-09 | `a555ded` | fix(ci): the ACPI PCI window, so the Linux console reaches the capture |
| 2026-12-09 | `243ddec` | docs: record the measured CI result and correct the Linux arm status |
| 2026-12-09 | `071d015` | fix(ci,docs): usbswap idle queue, wiki republish, capabilities refresh |
| 2026-12-08 | `fd871d9` | fix(linux-guest): publish type_of_loader so the kernel accepts the initrd; the real Linux 6.10 guest booted to `/init` on 2 CPUs (run 48081617616) |
| 2026-12-08 | `f5eec94` | revert(duet): read-only BlockIo breaks config, install and NV writes |
| 2026-12-08 | `a8cee0f` | feat(duet): one storage path - INT13 BlockIo, native USB/ATA stacks pruned |
| 2026-12-08 | `b7eead9` | docs(screenshots): current menu and install-flow screens, captured through the fixed hook |
| 2026-12-08 | `7e53955` | fix(linux-guest): publish type_of_loader, and gate the 2-CPU arm on an observed boot |
| 2026-12-08 | `fa06e77` | feat(release): ship the boot image compressed, byte-identically verified |
| 2026-12-08 | `a68d72e` | test(bochs): add a Merom model and boot the driver on it |
| 2026-12-07 | `cc4e53f` | docs(ci): count KAT rows from the code, and gate the GPT/ESP and PCI-VGA jobs |
| 2026-12-07 | `a35e401` | docs(wiki): the guided tour - Home, architecture, instructions, boot chain |
| 2026-12-07 | `25a77f5` | docs(install): the user-facing flow from no OS to booting without a stick |
| 2026-12-07 | `87cb281` | ci(bochs): build USB models into the Linux rig and un-skip the USB arm |
| 2026-12-07 | `ec84569` | test(kat): pin every POPCNT encoding at boot |
| 2026-12-07 | `bec5098` | feat(install): GPT/ESP boot chain - stage 1, and install/verify/repair on the menu |
| 2026-12-07 | `c3d198d` | fix(duet): initialise the BiosVideo thunk IRET EFLAGS word |
| 2026-12-07 | `c7b69ce` | feat(bootmenu): bracketed key runs, centred status, two-line footer |
| 2026-12-07 | `13fe4f7` | docs(pci-vga): the BDS triple fault is DUET's thunk return, not the VGA ROM |
| 2026-12-07 | `2b190ff` | feat(banner): identity banner, graphical splash with the project logo, support page |
| 2026-12-07 | `07b31e2` | docs(ci,readme): record run 47809771183 and the 0x90000000 blocker |
| 2026-12-07 | `7c885ec` | fix(ci,loader,s3): boot the raw vmlinux and publish the AP park state |
| 2026-12-07 | `effeb10` | docs(ci): record the Linux guest arms, their build evidence and their blockers |
| 2026-12-07 | `5d737c3` | docs(readme): name the manual/nightly Windows guest arm in section 8 |
| 2026-12-07 | `ec5ad00` | feat(release): boot manager, generic legacy-BIOS USB image and release pipeline |
| 2026-12-07 | `a876aa3` | docs(ci): record the rebased tip's three green runs, the measured KAT 173 and the failtest proof |
| 2026-12-07 | `3916ccb` | docs(ci): record the green Linux rig run and its numbers |
| 2026-12-06 | `8f7e92d` | docs(ci): record the first real Linux rig run |
| 2026-12-06 | `5df6974` | docs: do not claim a CI run that has not happened |
| 2026-12-06 | `a1c6023` | asm: choose the x86-64 calling convention from the toolchain |
| 2026-12-06 | `2024bb8` | docs(ci): record the real run status: verify+build green, rig blocked on GenFfs |
| 2026-12-06 | `f26d66e` | ci: add verify/build/rig workflows, CI-only OVMF launcher, docs/CI.md |
| 2026-12-06 | `4dc9806` | Fix Ko-fi badge link in README.md |
| 2026-12-06 | `04427ee` | Fix Ko-fi badge link in README.md |
| 2026-12-06 | `540dc63` | Donations 2 |
| 2026-12-06 | `9907fa6` | Donations |
| 2026-12-06 | `b9a355d` | docs: correct the Clover hardware record and what is rebuildable |
| 2026-12-06 | `3c05ea4` | ﻿docs: README final revision (634 lines, sources-cited) |
| 2026-12-06 | `ef992b2` | ﻿docs: add the project README |
