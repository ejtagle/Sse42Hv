# Verification

This page is the contract for reading a green check.  It is a summary of
[`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md), which
is authoritative and carries the run IDs, the measured numbers and the incident
history.  The short version:

> **A green CI check means the repository is self-consistent, the driver
> compiles, and the driver boots in the emulator.  It does not mean the driver
> works on the board, that S3 works, or that any OS boots.**

No runner has a board attached.  Every boot any job performs is Bochs 3.1 with
`cpu: model=core2_penryn_t9600` - a Penryn-class CPU with SSE4.1 and without
SSE4.2/POPCNT/XSAVE, which is the point of the driver.

## 1. Which job covers which risk

| Workflow | Trigger | The risk it covers | What it does **not** prove |
|---|---|---|---|
| `verify.yml` | every push + PR | the repository is internally consistent: the Bochs 5-patch and DUET 7-patch series still apply to their pinned upstream commits, `MANIFEST.sha256` parses with no duplicates, every KAT definition has a call site, every hand-written `.S` declares its x86-64 ABI, the loader does not offset a physical ELF entry again, SPDX headers and licence files are present, the pushed range has no whitespace defects | nothing is compiled or executed |
| `verify.yml` `tools` | every push + PR | the GfxPack round trip (six faces, blob-exact and pixel-exact), the freestanding decoder, the logo aspect and the proportional layout | the colour/alpha containers, the antialiased container and the FreeType importers, which are not exercised |
| `build.yml` | pushes to `master` + PRs | the driver compiles **warning-free** as five profiles (`prod`, `lin`, `diag`, `x2`, `s3test`), the identity banner is present in every `.efi`, the ISA guard passes, and the DUET firmware volume rebuilds to the committed blob | the images are never booted; no PCD combination is exercised |
| `rig.yml` | pushes to `master` + PRs | Bochs and OVMF build from pinned sources, the driver loads as a DXE driver, the KAT reports **0 failed**, the verbose guest self-test passes **in VMX non-root**, the deferred `VMLAUNCH` fires inside `ExitBootServices`, and a post-launch guest CPUID returns this hypervisor's own `Sse42HvDxe` signature, with no triple fault, VM-entry failure or reset; the GPT/ESP chain boots over ATA and OHCI USB, installs, reboots, uninstalls and refuses a FAT16 ESP, and the release image boots on the target board's PCI-VGA topology | real silicon, S3, a real OS, the DUET/CSM image, or a 2-vCPU launch |
| `winpe.yml` | `workflow_dispatch` + nightly | a real Microsoft **WinPE** boots on an OVMF that embeds the driver and **no launcher**: OVMF's BDS starts the Windows Boot Manager from the emulated ATA disk, the Windows loader calls `ExitBootServices` under the hypervisor, and (budget permitting) WinPE user mode reports its processor count | a full Windows installation, S3, the legacy chain, or hardware |
| `release.yml` | `workflow_run` of the three gates | the distribution gate: `gate -> image -> probe -> publish`, where `publish` needs a **passing probe**, and the probe boots the image over OHCI USB and ATA with the USB arm's ATA channels disabled | anything about a stick made from the image on a real machine |
| `rig.yml` `bootmenu-gpt` | per push, **required** | the GPT/ESP install path: the disk boots the chain with no stick (ATA and USB), the installer writes the committed bytes and reads them back, repair is a no-op, uninstall restores the code area, FAT16 is refused | a real Windows-created ESP, a 4K-native disk, BitLocker, or the board |
| `rig.yml` `bootmenu-pcivga` | per push, **required** since 2026-12-08 | the target board's **PCI-VGA** topology, where the DUET thunk used to triple-fault at BDS | the board's own IGD VGA BIOS, or a reset-loop observation on silicon |
| `rig.yml` Linux arms | per push, **EXPERIMENTAL** | the 2-CPU, x2APIC and 2-vCPU S3 Linux boot arms | they are **not green** and are not part of the required gate |

Job and step names deliberately say "emulated" and "compiled, not booted", so a
green check cannot be mistaken for a board result.

## 2. The fail-closed KAT contract

The emulator's correctness gate is the property most of this project's design
rests on, so it is checked at three levels:

1. **Every KAT is registered.**  `tools/kat_registration.py` asserts that every
   `STATIC VOID Kat*()` definition with a `KAT_PASS`/`KAT_FAIL` result is called
   from `EmulatorKAT()`.  This encodes a past incident: an unregistered KAT
   silently reports green.
2. **Every encoding is walked before VMXON.**  The per-encoding tables in
   [Emulated instructions](Emulated-instructions) are replayed on every boot; a
   mismatch returns an error from the driver entry point and **the guest is not
   launched**.  There is no warn-and-continue path for the emulator.
3. **The total is measured, not hard-coded.**  The rig asserts the
   `[KAT] === Summary: <N> passed, 0 failed ===` shape, requires `0 failed`, and
   requires `N` to be at least the number of `KAT_PASS` call sites in
   `EmulatorKAT.c` (the static floor).  A new KAT raises the floor automatically;
   removing a test or skipping a row lowers the measured total below the floor and
   fails.  The current total and floor are in
   [`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md), "The
   KAT total" - this page deliberately does not repeat them, because they move.

The later gate - immediately before `VMLAUNCH` - is not the KAT: it is the MADT
truncation, the copy-sync comparison and the S3-trust checks, which set a refusal
flag and fail-stop.  A refusal after any AP is already virtualized tears the APs
down and POST-halts rather than returning a split machine.  The test-only
`PcdSse42HvTestForceRefuse` proves that path.

## 3. The ISA guard

The driver's own root-mode code must run on every part the gate admits, which
means **plain x86-64**: no SSSE3, no SSE4.1, no SSE4.2, no POPCNT, no XSAVE, no
AVX/BMI.  A `#UD` in root mode is not recoverable - the driver's `#UD`
interception exists only for the guest
([`docs/ISA_BASELINE.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/ISA_BASELINE.md)).

Two things enforce it: the DSC pins `-march=x86-64 -mtune=generic` explicitly
(EDK II's X64 toolchain passes no `-march` at all), and
[`tools/isa_guard.py`](https://github.com/ejtagle/Sse42Hv/blob/master/tools/isa_guard.py)
disassembles every shipped PE image, classifies every mnemonic and every VEX/EVEX
byte against the policy, and fails on the first disallowed instruction, naming
its address, mnemonic, bytes and enclosing function.  The reviewed guest-mode
probes (the `crc32`/`popcnt`/`movbe`/`xgetbv`/`rdrand`/`pcmpistri` instructions
that run **only in VMX non-root**) are allowed by **exact encoding** under
`--guest-probes`, with a maximum occurrence count - a function-name allowlist
would also excuse anything the compiler emitted in the whole launch path.

It runs in `build.yml` (five profiles), `release.yml` (`prod` driver and boot
menu) and `rig.yml` `bootmenu-image`.  What it does **not** cover is listed in
`docs/ISA_BASELINE.md` §7: `Efildr20`'s 16-bit and 32-bit prefix, `Efildr20Pure`,
the 16-bit boot sectors, third-party Clover blobs (not shipped), and the Linux
kernel outside the two boot-critical functions.

## 4. The profile guard

A test whose result depends on a build flag is a defect, not a footnote, so
`rig.yml` builds two firmwares from the same commit - the shipping PCDs and a
diagnostic set (`SSE42HV_DEBUG_CHECKS=1`, `PcdDebugPropertyMask=0x7`,
ExitStats/HotPathTrace/ExitDiag) - boots both with the same Bochs binary and
launcher workload, and runs `tools/kat_profile_guard.py` over the two captures.
The guard fails on a missing label, a PASS in one profile and a FAIL in the
other, different totals, or any failure on either side.  One exception is
defined, reported and kept short: `RIP_PROGRESS`, the VM-exit RIP-progress
detector, is compiled only with `SSE42HV_DEBUG_CHECKS`; the guard names it as
diagnostic-only in its JSON evidence and still fails on every other
diagnostic-only label.  The incident behind the guard (`XSAVE_LEGACY_FDP` passing
in one profile and failing in the other because a firmware timer interrupt
truncated the live FPU state) is recorded in `docs/CI.md`.

## 5. The GfxPack round trip

`verify.yml` `tools` re-packs each of the six supplied faces and requires the
blob to be **byte-identical** to the committed one, decodes it with the same
decoder the boot menu links and requires every glyph to be **pixel-identical** to
the source, compiles the decoder freestanding with `-Wall -Wextra -Werror`, and
runs two numeric asset guards (the logo must be circular, and body text must be
laid out proportionally).  A green `tools` job means the encoder, the committed
blobs and the firmware's decoder still agree.  The format itself is
[`docs/FORMAT_gfxpack.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/FORMAT_gfxpack.md);
what is not exercised is listed in [Tools](Tools) §1.

## 6. The PCI-VGA arm, and what it changed

The target board's graphics is a **PCI** device (Intel G41 IGD), while every
release-gate boot leaves the VGA on Bochs's ISA adapter - so for a long time no
test ran the code path the board actually takes.  DUET's
`BiosVideoThunkDxe` binds only to a PCI VGA and calls the VGA BIOS `INT 10h`
through a 16-bit thunk; with `slot1=pcivga` the thunk's return path popped an
uninitialised `EFLAGS` with `TF=1` and triple-faulted BDS.  The mechanism was
confirmed by instrumenting the word and by a seeding A/B (`0x0102` faults,
`0x0202` does not), fixed in DUET patch 0007, and the same image that used to
reset-loop now reaches the menu and boots a payload
([`hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md)).

`rig.yml` `bootmenu-pcivga` boots the release-candidate image in that topology
and requires the menu/driver/KAT markers while forbidding `GUEST TRIPLE FAULT`.
`docs/CI.md` labels it EXPERIMENTAL, and the ISA release gate remains the
required coverage.  The arm proves the
**topology** is exercised, not that the board's own VGA BIOS returns the same
way - that has never been observed.  See [Limitations](Limitations).

## 7. What CI deliberately does not cover

* **Real hardware.**  No board is attached to any runner.  Every "not verified"
  row in
  [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status)
  stays exactly as it is; CI adds emulated evidence only.
* **A booted OS in the required gate.**  `verify`, `build` and `rig` have no
  guest OS: the rig's "guest" is a CI-only launcher.  A real OS appears only in
  the experimental Linux arms and in the manual/nightly `winpe` arm.
* **The experimental arms.**  The Linux 2-CPU, x2APIC and S3 boot arms, and the
  boot-matrix cells, are `continue-on-error` and currently red or unproven; the
  required gate is green on the launcher arm while they are red.  A green
  `bootmenu-linux` cell would prove the *chain and ordering*, not a kernel boot.
* **S3 on silicon**, and S3 in the boot-menu cells: the boot-menu image is a
  one-vCPU configuration, and the project's rule is that an S3 arm must be the
  2-vCPU configuration, so S3 stays the (experimental) OVMF arm's business.
* **Clover as a CI boot environment.**  The Clover legacy-BIOS chain exists as
  local rig work only; no CI job boots Clover.
* **USB transport on silicon.**  The release gate's USB arms and the required
  `rig` gate's `bootmenu-gpt` USB arm run it in Bochs; no runner has a real USB
  stick on the board.  One known
  Bochs limitation is recorded rather than hidden: the USB boot
  path with **entry-time** launch dies inside Bochs's SMM/RSM VMX-restore path,
  not in driver code; the same driver and image pass with an ATA boot disk.
* **The DUET image itself.**  The firmware volume is rebuilt and compared, but
  the shipped DUET *image* needs WinPE (`BOOT.WIM`), which is proprietary and not
  redistributable, so that assembly step is not in CI.
* **A full Windows 11 installation.**  Not covered anywhere, by CI or by any
  hand-run rig (§8).

If a CI result ever appears to contradict
[`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status),
the README is right and the CI claim is wrong.

---

*Sources:* [`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md),
[`docs/ISA_BASELINE.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/ISA_BASELINE.md),
[`docs/ASM_ABI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/ASM_ABI.md),
[`hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md),
[`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status),
[`.github/workflows/`](https://github.com/ejtagle/Sse42Hv/tree/master/.github/workflows).

*Sse42Hv wiki: [Home](Home) | [Booting under the hypervisor](Booting-under-the-hypervisor) | [Architecture](Architecture) | [Emulated instructions](Emulated-instructions) | [Boot chain](Boot-chain) | [Installing](Installing) | [Tools](Tools) | [Verification](Verification) | [Limitations](Limitations) | [FAQ](FAQ)*
