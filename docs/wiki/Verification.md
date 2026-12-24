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
| `verify.yml` | every push + PR | the repository is internally consistent: the Bochs 19-patch and DUET 13-patch series still apply to their pinned upstream commits, `MANIFEST.sha256` parses with no duplicates, every KAT definition has a call site, every hand-written `.S` declares its x86-64 ABI, the loader does not offset a physical ELF entry again, SPDX headers and licence files are present, the pushed range has no whitespace defects | nothing is compiled or executed |
| `verify.yml` `tools` | every push + PR | the GfxPack round trip (six faces, blob-exact and pixel-exact), the freestanding decoder, the logo aspect and the proportional layout | the colour/alpha containers, the antialiased container and the FreeType importers, which are not exercised |
| `build.yml` | pushes to `master` + PRs | the driver compiles **warning-free** as five profiles (`prod`, `lin`, `diag`, `x2`, `s3test`), the identity banner is present in every `.efi`, the ISA guard passes, and the DUET firmware volume rebuilds to the committed blob | the images are never booted; no PCD combination is exercised |
| `svm-profiles.yml` | any push/PR touching `hw/svm/**` (and the files that wire it in) | **one image, both back-ends**: the AMD-V back-end is compiled in unconditionally, `SSE42HV_SVM_SELFTEST` defaults to 0; the shipped image compiles warning-free and contains **exactly 8** SVM instructions (three `vmrun` plus `vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi`) plus `vmxon`/`vmlaunch`; the guest-side SVM emulation proof is local Bochs evidence, not this job | nothing is booted; the emulator evidence is the local Bochs rig, not this job |
| `rig.yml` | pushes to `master` + PRs | Bochs and OVMF build from pinned sources, the driver loads as a DXE driver, the KAT reports **0 failed**, the verbose guest self-test passes **in VMX non-root**, the deferred `VMLAUNCH` fires inside `ExitBootServices`, and a post-launch guest CPUID returns this hypervisor's own `Sse42HvDxe` signature, with no triple fault, VM-entry failure or reset; the GPT/ESP chain boots over ATA and OHCI USB, installs, reboots, uninstalls and refuses a FAT16 ESP, and the release image boots on the target board's PCI-VGA topology | real silicon, WinPE, the release gate's own USB arms, or the DUET/CSM image |
| `winpe.yml` | `workflow_dispatch`, nightly + push | a real Microsoft **WinPE** boots on an OVMF that embeds the driver and **no launcher**: OVMF's BDS starts the Windows Boot Manager from the emulated ATA disk, the Windows loader calls `ExitBootServices` under the hypervisor, and (budget permitting) WinPE user mode reports its processor count; the WinPE S3 cells run three suspend/resume cycles each (the flat cells complete the real SLP_EN/resume cycle) | a full Windows installation, the legacy chain, or hardware |
| `release.yml` | `workflow_run` of the four gates | the distribution gate: `gate -> image -> probe -> publish`, where `publish` needs a **passing probe**, and the probe boots the image over OHCI USB and ATA with the USB arm's ATA channels disabled | anything about a stick made from the image on a real machine |
| `rig.yml` `bootmenu-gpt` | per push, **required** | the GPT/ESP install path: the disk boots the chain with no stick (ATA and USB), the installer writes the committed bytes and reads them back, repair is a no-op, uninstall restores the code area, FAT16 is refused | a real Windows-created ESP, a 4K-native disk, BitLocker, or the board |
| `rig.yml` `bootmenu-pcivga` | per push, **required** | the target board's **PCI-VGA** topology, where the DUET thunk's BDS fault lives | the board's own IGD VGA BIOS, or a reset-loop observation on silicon |
| `rig.yml` `boot-spi` | per push, **required** | the unmodified `VtxReadRom()` reads a synthetic 1 MiB flash through ICH7, AMD SB and nVidia MCP; each dump is byte-identical and a program opcode is refused | real SPI silicon, ROM Armor, GPIO routing or part size |
| `rig.yml` `bootmenu-vtx` | per push, **required** | the `[V]` flow in Bochs: offer, one-bit + checksum write, read-back, cold reset, both report branches and every refusal/restore arm | **no CMOS write and no `rdmsr` on a board** |
| `verify.yml` `bios-vtx-analyser` | every push + PR | the analyser fixture matrix (928 checks), every refusal, the C-vs-Python LH5 differential (123 parts) and the read-ladder mock | the real ROMs (not committed) and silicon |
| `verify.yml` `vtx-enable-flow` | every push + PR | the pure decision/plan/text host test over a synthetic AMI image and a CMOS array | the adapter path on a real firmware |
| `rig.yml` `boot-linux-2cpu` | per push, **gating** (the name does not say EXPERIMENTAL) | the real 6.10.14 kernel boots under VMX, brings 2 CPUs up, runs `/init`, and paints tty0 into the Bochs VBE framebuffer | a board, S3 or a real stick.  **Green** |
| `rig.yml` `boot-linux-x2apic`, `boot-linux-x2apic-s3` | per push, **required** | the Linux guest on the x2APIC profile: kernel `x2apic: enabled by BIOS`, type-9-only MADT, and three ACPI S3 cycles on the same profile | real hardware; x2APIC under Windows (it needs an IOMMU this machine has not) |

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
   `hw/emu/EmulatorKAT.c` (the static floor).  A new KAT raises the floor automatically;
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

## 6. The PCI-VGA arm

The target board's graphics is a **PCI** device (Intel G41 IGD), while every
release-gate boot leaves the VGA on Bochs's ISA adapter.  DUET's
`BiosVideoThunkDxe` binds only to a PCI VGA and calls the VGA BIOS `INT 10h`
through a 16-bit thunk; with `slot1=pcivga`, without the fix the thunk's return
path pops an uninitialised `EFLAGS` with `TF=1` and triple-faults BDS.  The
mechanism is confirmed by instrumenting the word and by a seeding A/B (`0x0102`
faults, `0x0202` does not); DUET patch 0007 fixes it, and the image reaches the
menu and boots a payload
([`hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md)).

`rig.yml` `bootmenu-pcivga` boots the release-candidate image in that topology
and requires the menu/driver/KAT markers while forbidding `GUEST TRIPLE FAULT`.
The arm is a required per-push gate.  It proves the
**topology** is exercised, not that the board's own VGA BIOS returns the same
way - that has never been observed.  See [Limitations](Limitations).

## 7. What CI deliberately does not cover

* **Real hardware.**  No board is attached to any runner.  Every "not verified"
  row in
  [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status)
  stays exactly as it is; CI adds emulated evidence only.
* **A booted OS outside the gated arms.**  `verify` and `build` have no guest
  OS.  `rig` includes the gating `boot-linux-2cpu` arm, which is green, and the
  gating Linux S3 arms; `winpe` is a required gate.  The boot-matrix cells are
  experimental.
* **The Linux arms.**  `boot-linux-2cpu` is **gating** and green;
  the Linux S3 arms are **gating** and green with three cycles each, and the
  x2APIC Linux boot and x2APIC+S3 arms are gating too.  The `bootmenu-linux`
  cell is `continue-on-error` and green; it proves the
  *chain and ordering* through `Run /init` and `GUEST: DONE`, not the required
  gate.
* **S3 on silicon**, and S3 in the boot-menu cells: the boot-menu image is a
  one-vCPU configuration, and the project's rule is that an S3 arm must be the
  2-vCPU configuration, so S3 stays the OVMF arms' business.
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

## 8. The BIOS analyser corpus

The corpus is a **local acceptance run**, not a CI job, because the ROM images
are vendor firmware and are not redistributable.  The analyser itself is
compiled and tested on every push on committed synthetic fixtures; the corpus
measures what it does on the real images.  Version 5 recognises **four firmware
families**: AMI AMIBIOS8, the Award 6.00PG item record, the Award record-offset
route and Phoenix/TrustedCore.

| Measurement | Result | Source |
|---|---|---|
| Intel-legacy coverage | **1228 of 1287 images (95.4%)** answer; 1229 of 1288 cores; 10 vendors | [`docs/VTX_ROM_CORPUS_VALIDATION.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/VTX_ROM_CORPUS_VALIDATION.md) §13 |
| Refusals | **59**: 13 evidenced true negatives, 2 defective ORIG images, 44 named gaps (28 are one conservative AMI width gate) | same §13.3 |
| Checksum status | AMI 740/740 covered; Award 399 covered, 90 checksum-free | same §13.2 |
| Hidden item | 11 MSI images reclassified `Presence=hidden` (verdict unchanged) | same §14.4 |
| AMD K8/K10 | **33 of 34 ROMs answer**; 1 true absence; 17 Gigabyte images refuse `REFUSED_AMD_GATE_SHAPE` (no bit claimed) | [`docs/AMD_SVM_K8K10_BATCH_2026.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/AMD_SVM_K8K10_BATCH_2026.md) §0.1/§9.5 |
| AMD ASUS set | 4 answer, Crosshair 1103 refuses `AMD_NO_SVM_CPUID`; the 3 HP WPH images refuse `REFUSED_TC_GATE_NOT_VM_CR` (they are TrustedCore, not unknown) | [`docs/AMD_SVM_ROM_ANALYSIS.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/AMD_SVM_ROM_ANALYSIS.md) §4/§8 |
| Phoenix/TrustedCore | 3 HP `sp48125` images decode to **34 modules (21 LZINT)** each and answer **`REFUSED_TC_GATE_NOT_VM_CR`**: the item token `0x0120` writes MSR `0xC0011000`, not `VM_CR`; **no bit is derived**.  The token→CMOS map is not decoded, so a `VM_CR`-writing TrustedCore image would stop at `REFUSED_TC_TOKEN_UNRESOLVED` | [`docs/TRUSTEDCORE_VTX_ANALYSIS.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/TRUSTEDCORE_VTX_ANALYSIS.md) §6/§10 |
| No write | every image hashed before and after; all unchanged and re-hashed after the run (0 mismatches) | corpus report §13.1 |

What this does **not** show: that the derived bit matches a live setup menu.  The
evidence is the image's own token/record and checksum loops.  A refusal is a
successful named outcome, not a missing answer; the target is 0 wrong answers,
not 100% coverage.

## 9. The SPI arms

`rig.yml` `boot-spi` runs the raw controller arm and the **unmodified reader**
arm.  Rung 1 (ICH7), rung 2 (AMD SB) and rung 3 (nVidia MCP) each read a
synthetic 1 MiB flash, and the dump must equal the backing file byte for byte
(`sha256 41fc069c235ce57e0a0db6b6d20a81d828adb5e25baecaf65060015541defddf`).
The raw arm also proves the ICH7 controller returns the loaded SeaBIOS ROM
exactly, relocates its RCBA window, and refuses a program opcode and an
out-of-range cycle.  A model is not a board: real ROM Armor, GPIO routing, part
size and timing remain unproven
([`docs/SPI_ROM_BACKENDS.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/SPI_ROM_BACKENDS.md) §5-§6).

## 10. The VT-enable arm

`rig.yml` `bootmenu-vtx` (test-only autotest builds; never in the shipped image)
and `verify.yml` `vtx-enable-flow` cover the flow at two levels:

* the CI job **`enable-virtualization flow - offer, write, cold reset, next-boot
  report`** passed
  all eight arms: offer, write, read-back, cold reset and the `reverted` report;
  a second process seeded with the persisted NVRAM reporting `took effect`;
  checksum mismatch, `ALREADY_ATTEMPTED`, decline, TOCTOU and failed-read-back
  restore, each leaving the CMOS bytes `0x10..0xFF` identical;
* the host test asserts the decision order, the derived target, the plan (data
  byte first, then the covering checksum), the text and the injected write path
  over a synthetic AMI image.

Both are emulation.  The first board write is the missing observation, and the
flow's offer says it is best-effort
([`docs/VTX_ENABLE_FLOW.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/VTX_ENABLE_FLOW.md) §4/§6).

---

*Sources:* [`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md),
[`docs/ISA_BASELINE.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/ISA_BASELINE.md),
[`docs/ASM_ABI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/ASM_ABI.md),
[`hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md),
[`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status),
[`.github/workflows/`](https://github.com/ejtagle/Sse42Hv/tree/master/.github/workflows).

*Sse42Hv wiki: [Home](Home) | [Booting under the hypervisor](Booting-under-the-hypervisor) | [Architecture](Architecture) | [Emulated instructions](Emulated-instructions) | [Boot chain](Boot-chain) | [Installing](Installing) | [Tools](Tools) | [Verification](Verification) | [Limitations](Limitations) | [FAQ](FAQ)*

## Document history

Notes moved from the body:

* the target board's **PCI-VGA** topology, where the DUET thunk used to triple-fault at BDS.
* **Green at `a555ded`**: the earlier red step 11 (run 48311132498) was the emulated ACPI DSDT putting the PCI window at 3 GiB on a 1 GiB guest, not the capture path; Bochs patch `0015` fixed the model and `release` run 48332428067 published `usb-2026.12.09-a555ded`.
* the x2APIC and 2-vCPU S3 Linux boot arms were `continue-on-error`; they were not part of the required gate.
* For a long time no test ran the code path the board actually takes: every release-gate boot left the VGA on Bochs's ISA adapter.
* The mechanism was confirmed by instrumenting the word and by a seeding A/B (`0x0102` faults, `0x0202` does not), fixed in DUET patch 0007, and the same image that used to reset-loop now reaches the menu and boots a payload.
* `docs/CI.md` labelled the PCI-VGA arm EXPERIMENTAL, and the ISA release gate remained the required coverage.
* **A booted OS in the required gate.**  `verify` and `build` have no guest OS.  `rig` did include the gating `boot-linux-2cpu` arm, which is green at `a555ded`; a real OS also appeared in the experimental arms and in the manual/nightly `winpe` arm.
* **The Linux arms.**  `boot-linux-2cpu` is **gating** and green at `a555ded`; the x2APIC and S3 arms and the boot-matrix cells are `continue-on-error` and still red or unproven.  A green `bootmenu-linux` cell would prove the *chain and ordering*, not a kernel boot.
* S3 stayed the (experimental) OVMF arm's business.

### Provenance moved out of the body

* `bootmenu-pcivga` has been **required** on every push since 2026-12-08.
* `boot-linux-2cpu` was measured green at `a555ded`.
* The `enable-virtualization flow - offer, write, cold reset, next-boot report` CI job passed all eight arms at run `48290850820` (job `148278215299`, commit `240d005`).

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | rig/x2apic-linux-s3 | x2APIC Linux arm fixed (guest MADT entry offset 44) and promoted to required; new required x2APIC+S3 Linux arm; docs updated. |
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-14 | 0b7393b | hw/bochs: patch 0018 - the virtio-gpu 2D device (viogpudo binding + D3/S3) |
| 2026-12-12 | 81c8884 | build: move the instruction emulator into hw/emu/ (source-tree step 2/4) |
| 2026-12-12 | 7dfb2b1 | docs: one-image truth review; the shipped profile carries both back-ends and exactly 8 SVM instructions (three `vmrun` plus `vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi`) |
| 2026-12-12 | 97dac2c | docs: the Bochs series is seventeen patches everywhere, and NVMe is proved in the model |
| 2026-12-10 | 493c08e | docs: state the launch #UD fix, the OS-AP CPU pin, and the moved fingerprints |
| 2026-12-10 | 0072853 | duet: ship patch 0013 and rebuild the FV/loader blobs |
| 2026-12-10 | 1debd79 | docs(svm): record the post-merge 1164 fingerprint, its bisected cause and the SVM limits |
| 2026-12-09 | c126c0b | feat(svm): phase 5b - the IOPM at every CPL, the I/O exit proved, and the next blocker |
| 2026-12-09 | ffa4d29 | docs: the fourth firmware family, the HP correction, and the 15-patch wiki |
| 2026-12-09 | 243ddec | docs: record the measured CI result and correct the Linux arm status |
| 2026-12-09 | 071d015 | fix(ci,docs): usbswap idle queue, wiki republish, capabilities refresh |
| 2026-12-07 | cc4e53f | docs(ci): count KAT rows from the code, and gate the GPT/ESP and PCI-VGA jobs |
| 2026-12-07 | a35e401 | docs(wiki): the guided tour - Home, architecture, instructions, boot chain |
