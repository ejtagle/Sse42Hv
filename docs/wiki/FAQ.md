# FAQ

Short answers, with the file that decides each one.  If an answer here and the
repository disagree, the repository is right.

## Which CPUs does it support?

Two back-ends, selected at runtime from the CPUID vendor string; one image
carries both, so "which CPUs" has two answers.

**Intel (`GenuineIntel`).**  The gate (`hw/platform/CpuGate.h`, `ShouldRunHere()`) accepts
**family 6 with model < 0x25** and **family 0xF (NetBurst) with model <= 6** as
candidates, rejects a CPU that already advertises SSE4.2, and then requires VT-x
and the VMX controls it needs **at runtime**.  Family/model is only a candidate
filter: the deciding evidence is `CPUID.VMX`, `IA32_FEATURE_CONTROL` and the
capability MSRs read on the actual part.  In practice that means 45 nm Core 2
(Penryn/Wolfdale: SSE4.1 native, the target), 65 nm Core 2
(Merom/Conroe/Kentsfield: the whole SSE4.1 set emulated), and NetBurst as an
admitted but never-run family.  Nehalem and later are skipped because they
already have SSE4.2.  The classic false positives - a T5500/T5600, a P7350, a
Wolfdale E5xxx, a Celeron E3xxx - pass the family/model filter but often have
VT-x fused off, and are refused rather than installed.

**AMD (`AuthenticAMD`).**  K8 rev F and K10 with `CPUID.80000001H:ECX[2]`, long
mode and a usable `VM_CR`: the SVM back-end installs.  It is **Bochs-only** - no
K8/K10 board has run it - so this is "the code is there and the gate selects
it", not a hardware-support claim.  In Bochs the required `boot-linux-amd` arm
boots Linux 6.10.14 to `/init` with 2 CPUs, `boot-linux-amd-s3` completes the
full S3 cycle, and the WinPE S3 / AMD-V cell is required.  An AMD part whose
firmware set `SVMDIS` **and** `LOCK` is refused by name; that refusal is
code-enforced and cannot be exercised in Bochs.

Anything else is refused by name.  Per-claim evidence: `README.md` §6 and
[`docs/CAPABILITIES.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CAPABILITIES.md)
("the two tracks").

## Does it support S3?

Yes, unconditionally - there is no S3 build switch to arm.  The FADT is parsed at
driver entry and the PM1a_CNT port is trapped; when the platform can service S3
the driver registers a PI S3 boot-script dispatch entry pointing at `S3VmxReArm`
in the relocated image, re-enables VMX and re-launches the boot-script executor
before the wake vector, and parks the APs in a stub below 1 MiB (FACS
wake-vector takeover on firmware without the PI S3 stack).  The reason resume has
to happen under VMX is in [Architecture](Architecture) §9.  But: every
`WAKE-OK` result is from a Bochs rig, **no S3 cycle on the board is recorded**,
and real-hardware multi-vCPU resume is unvalidated
([`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status)).

## Will it enable VT-x for me?

It tries, in three branches, and never pretends a branch succeeded:

1. **The firmware left virtualization unlocked.**  The driver enables it itself
   in the CPU gate: Intel writes `IA32_FEATURE_CONTROL` with
   `VMXON-outside-SMX` and `LOCK` and **requires the read-back to show both
   bits**; on an AMD part the driver clears `VM_CR.SVMDIS` when it is unlockable
   and verifies the read-back.  No user interaction and no reboot.  A write that does not stick
   is a refusal at the gate, not an anonymous `VMXON` failure.
2. **The firmware locked it off.**  The boot menu's `[V]` flow reads the BIOS
   ROM through the read-only ladder, derives the setup bit from the image (AMI
   setup token, Award item record or record-offset table, or AMD `VM_CR`
   writer), dumps and verifies the 256-byte CMOS, prints the dry-run plan, and
   only after `[Y]` writes **one derived CMOS bit plus the checksum bytes that
   cover it**.  Phoenix/TrustedCore is the fourth family and is **refused by
   name** rather than derived: its item is decoded, but the measured HP images
   write MSR `0xC0011000`, not `VM_CR`, so `REFUSED_TC_GATE_NOT_VM_CR` is the
   result.  It then cold-resets
   and reports the outcome on the next boot: took effect, reverted, or defaults
   reloaded.  This is **best-effort** - firmware that rejects the change reverts
   it, and the offer says so.  `ALREADY_ATTEMPTED` suppresses a loop.
3. **The CPU has no hardware virtualization.**  No firmware change can help; the
   gate refuses and says so.

`[O]` then `[Y]` is a **different** pair: the hypervisor-bypass override, which
boots the selected entry natively when the driver refused.  It is not the
VT-enable flow and it deliberately costs the emulation.  The full decision table
is [`docs/VTX_ENABLE_FLOW.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/VTX_ENABLE_FLOW.md)
§0-§3; the capability states are
[`docs/CAPABILITIES.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CAPABILITIES.md).

**Has it ever written a real CMOS byte?**  No.  The flow is proven in Bochs with
the FEATURE_CONTROL, ICH7 SPI and NVRAM models, including both report branches
and every refusal; the first board run is still the experiment.

## Why not a virtual TPM or a virtual Secure Boot?

Because it would not let Setup proceed.  Windows 11 Setup checks TPM 2.0, Secure
Boot **and** a supported-CPU list; it reads the processor's family/model and brand
string, and the driver patches the **feature bits** while passing the brand string
and the real family/model through unchanged.  A Core 2 therefore fails the CPU
check whatever a virtual TPM or variable store would answer, so emulating them
would buy a larger attack surface and nothing else.  That is a decision, not an
omission, and the same reasoning is why the CPU whitelist - not the TPM - is the
disqualifier: [`docs/INSTALL_FLOW.md` §4](https://github.com/ejtagle/Sse42Hv/blob/master/docs/INSTALL_FLOW.md#4-windows-11-tpm-20-secure-boot-and-the-cpu-check).
The documented bypass is a **user choice** and produces an unsupported
configuration; the project does not make that choice for you.

## Why no EPT? Could you add it?

The CPU has no EPT.  This is first-generation VT-x: no EPT, no VPID, no
Unrestricted Guest, no APICv.  Without EPT there is no second-level translation,
so **guest-physical is machine-physical** and the driver runs root on an identity
map; a guest memory operand is translated by walking the guest's own page tables
in software.  That is also why there is **no memory isolation** between guest and
hypervisor: this is a compatibility shim for a trusted single-tenant guest, not a
security boundary.  Adding EPT is not a software decision on this hardware; it
starts with a different CPU.  See [Architecture](Architecture) §2 and
[Limitations](Limitations) §2.

## Can I install to a blank disk?

Not yet.  A disk with no partitions comes back `not installable` ("no EFI System
Partition"), and nothing on the install screen writes a partition table or a file
system - deliberately, because the worst failure of those writes is data loss on
a disk that had data, and that work needs its own safety review.  The supported
route is to let the **OS installer** create the GPT layout (install in UEFI mode),
then press `A` on the stick and install to the ESP it created.  For an existing
MBR Windows disk the supported conversion is Microsoft's
`MBR2GPT /convert /allowFullOS`.  The full explanation and the refusals:
[Installing](Installing) and
[`docs/INSTALL_FLOW.md` §7](https://github.com/ejtagle/Sse42Hv/blob/master/docs/INSTALL_FLOW.md#7-what-is-not-available-installing-to-a-blank-disk).

## What happens after a Windows update?

Three things can break the chain: a feature update or `bcdboot` rewriting
`\EFI\BOOT\BOOTX64.EFI`, a disk tool rewriting the ESP boot sector or the MBR
code area, and partitioning tools moving or reformatting the ESP.  The first is
the dangerous one, and the menu makes it visible:

* `V` compares the ESP files by **size and digest** against the running stick.
  When the file that differs is `\EFI\BOOT\BOOTX64.EFI` while `\EFILDR20`,
  `\EFIVAR.BIN` and `\Sse42HvDxe.efi` are this build's, the verdict is
  **`HYPERVISOR BYPASSED`**, in white on red, saying that the disk will boot
  without the hypervisor and that `[I]` repairs it;
* the boot menu's own scan reports the same thing for every enumerated volume: a
  red `HYPERVISOR BYPASSED` banner, a `!` in the table row, and the timeout
  **will not auto-boot** that entry - press `Enter` if you really want it;
* `[I]` from the stick rewrites what differs and re-verifies.  The recovery is
  always the same: boot the **stick**, `A`, select the disk, `V` to see what is
  broken, `I` to repair, or `U` to uninstall.  Details:
  [`docs/INSTALL_FLOW.md` §6](https://github.com/ejtagle/Sse42Hv/blob/master/docs/INSTALL_FLOW.md#6-recovery).

## Where do the timeout and default-entry settings live?

In `\SSE42HV\BOOTMENU.CFG` **on the medium the menu was loaded from** - the
stick or the installed ESP, never the target OS volume and never UEFI variables.
`C` on the menu edits them; the file is plain text (`Timeout=10`,
`DefaultEntry=1`), survives reboots, and an invalid or missing line falls back to
its default with a log line instead of stopping the boot.  A stick and an
installed disk each have their own copy.  Format, write strategy and the tested
round trip:
[`docs/INSTALL_FLOW.md` §9](https://github.com/ejtagle/Sse42Hv/blob/master/docs/INSTALL_FLOW.md#9-persistent-settings-sse42hvbootmenucfg)
and [Installing](Installing).

## Is it safe on my disk?

The install touches exactly three things: **bytes 0..445 of LBA 0** (and only
when that area is all zeroes or already this build's stage 1), **the ESP's boot
sector** (only while it is not already this build's), and **the four files** on
the ESP.  Bytes 446..509 (the partition table) and 510..511 (`0x55AA`) are read,
compared and never written; partitions are never resized, converted or formatted.
Every write is read back and compared, and the operation only starts after the
word `INSTALL` is typed and a screen has named every byte range.  It refuses a
disk whose MBR code area holds another boot manager, a FAT16 ESP, a hybrid MBR, a
dynamic disk, BitLocker, a read-only device and a 4K-native disk.  A backup is
kept under `\SSE42HV\backup\`, and `U` restores it (not the partition table, by
design).  Two caveats: on a real ESP the runtime NV flush safely disables
(degraded persistence, not corruption - see [Limitations](Limitations) §4), and
**the install feature has never run on a board or on a real Windows-created ESP**
([`hw/install/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/install/README.md),
"What is measured, and what is not").

## Does it work on a UEFI machine?

The installed ESP is directly UEFI-bootable:
`firmware -> \EFI\BOOT\BOOTX64.EFI -> menu`.  The install writes the four files
the DUET chain already needs, and nothing UEFI-specific, so one ESP serves both a
legacy BIOS and native UEFI.  This is a design consequence, not a measured arm -
the rig is legacy-BIOS only, and no UEFI firmware has been pointed at an installed
disk ([`hw/install/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/install/README.md),
"One ESP, two boot chains").

## Is this a security hypervisor? Can I use it for isolation?

No.  Without EPT, guest memory is host memory, and the driver makes no attempt to
fake a boundary: a guest kernel can read or write the hypervisor, and the VM86
thunk map grants CPL 3 write access to all of 0-4 GiB because the firmware's own
thunks write low memory.  MTRR and performance MSR writes also reach the real
hardware.  It is a compatibility shim for a trusted single-tenant guest; see
[Limitations](Limitations) §2 and §3.

## Why is the release image 257.5 MiB?

FAT32 is defined by the cluster count: fewer than 65,525 clusters is a FAT16
volume, and the driver's NV flush needs 4 KiB clusters for its 8-entry chain, so
`65,525 x 4096 B` of data area is the floor.  A smaller image would be a
non-conformant FAT32 volume with a broken NV-store chain limit.  The arithmetic
and the exact layout are in
[`hw/release/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/release/README.md).

## Does it support AVX?

No.  XSAVE is advertised with an x87+SSE state model only (XCR0 mask `0x3`,
576-byte area), and `XSETBV` of XCR0 bit 2 or 3 raises `#GP`.  Software that
requires AVX will not run
([`hw/emu/Xsave.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/emu/Xsave.c),
[`README.md` §9](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#9-emulated-features-and-disclosure)).

## Do I need a serial port to debug it?

No, and the target board does not have one.  Every fatal path paints an 80x25
screen into the VGA text buffer and, after `ExitBootServices`, blits it into the
linear framebuffer with an embedded 8x16 font, then freezes with the platform
reset disabled - the screen is designed to be photographed and decoded field by
field ([Booting under the hypervisor](Booting-under-the-hypervisor) has the
decoder table).  On a UEFI machine the driver also logs to COM2, and the boot
manager mirrors every screen row to COM1 as `SSE42HV-...:` lines, which is what
CI asserts on.

## Which Windows version is actually verified?

Windows **11 25H2 WinPE** reaching its console under the driver on the OVMF
2-vCPU Bochs rig is the furthest verified Windows point.  A **full Windows 11
installation** has not been demonstrated on any hardware, and the support page
keeps the requested "24H2+" wording while `README.md` §8 names 25H2 WinPE - the
two statements are reported, not silently reconciled
([`README.md` §1](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#1-what-it-is),
§8).

---

*Sources:* [`README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/README.md),
[`docs/INSTALL_FLOW.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/INSTALL_FLOW.md),
[`hw/install/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/install/README.md),
[`hw/release/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/release/README.md),
[`docs/EMULATED_POPCNT.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/EMULATED_POPCNT.md).

*Sse42Hv wiki: [Home](Home) | [Booting under the hypervisor](Booting-under-the-hypervisor) | [Architecture](Architecture) | [Emulated instructions](Emulated-instructions) | [Boot chain](Boot-chain) | [Installing](Installing) | [Tools](Tools) | [Verification](Verification) | [Limitations](Limitations) | [FAQ](FAQ)*

## Document history

Notes moved from the body:

* The bypassed hypervisor is no longer invisible: `V` compares the ESP files by size and digest, and the menu's own scan reports the same thing.

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 3a757f0 | build: move the guest/platform/gfx modules into hw/ (source-tree step 4/4) |
| 2026-12-12 | 81c8884 | build: move the instruction emulator into hw/emu/ (source-tree step 2/4) |
| 2026-12-12 | 7dfb2b1 | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-09 | ffa4d29 | docs: the fourth firmware family, the HP correction, and the 15-patch wiki |
| 2026-12-09 | 071d015 | fix(ci,docs): usbswap idle queue, wiki republish, capabilities refresh |
| 2026-12-08 | 23318bd | feat(bootmenu): name the bypassed hypervisor, and keep settings on the media |
| 2026-12-07 | a35e401 | docs(wiki): the guided tour - Home, architecture, instructions, boot chain |
