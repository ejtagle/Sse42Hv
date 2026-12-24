# Sse42HvDxe

`Sse42HvDxe` is a single X64 UEFI DXE driver that turns a 2008-era machine into
one that can run a guest requiring instructions its silicon does not have.  It
enters virtualization root before the operating system loader starts, keeps the
booting CPU there through the whole firmware boot, and launches the OS as a
guest on hardware with **no EPT, no VPID and no Unrestricted Guest**.  The
instructions the real CPU raises `#UD` for are intercepted and emulated, and the
CPUID leaves and MSRs the guest reads are synthesised, so the guest sees POPCNT,
SSE4.2 and XSAVE/OSXSAVE (and, on 65 nm parts, the whole SSE4.1 set) with the
real host still a 2008 CPU.  The reason is concrete: Windows 11 25H2 treats
POPCNT and SSE4.2 as hard requirements and its loader needs XSAVE/OSXSAVE, and a
Wolfdale has none of them
([`README.md` §2](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#2-why-it-exists),
[`README.md` §3](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#3-what-it-does)).

There are **two backends**.  The **Intel VT-x** backend is the shipping one:
VMCS, `VMXON`/`VMLAUNCH`, shadow paging with the `CR0.PG` illusion, the
driver-entry launch and the whole boot/install chain.  The **AMD-V (SVM)** backend for K8/K10
is **Bochs-only and runtime-selected**: one image carries both back-ends and the CPU gate installs SVM on a usable AMD-V part.  The VMCB/`VMRUN` scaffold,
the HSAVE page, the exit trampoline, M2/M3a/M3b, the MSR/I/O permission maps,
the driver-entry launch and the OS-AP CPU-set pin are merged and run in Bochs; the
launch reaches the payload marker on **1 and 2 CPUs** (`launch exits=809`; 2-CPU
`=1171`).
`MpInitChangeApLoopCallback() done!` and `M2: PASS on 2 CPU(s)` hold.  **The
launch VMCB intercepts `#UD`,** so the emulator is active on the OS-facing CPU.
`guest_visible_cpus <= virtualized_cpus` is the invariant: the launch
advertises exactly the CPUs it pre-staged (the BSP and every parked AP) and
refuses if it cannot prove it - every CPU the OS can run is virtualized.  The
OS's own INIT-SIPI-SIPI starts each parked AP as a `VMRUN` guest; the required
`boot-linux-amd` arm measures 2 CPUs online, `boot-linux-amd-s3` completes the
full S3 cycle, and the WinPE S3 / AMD-V cell is required - all in Bochs.  No
AMD board has run it; a fourth suspend/resume cycle, NMI/SMI delivery, the
VT-x LAPIC-base assumption and any board result remain unproven.  The contrast
and the reuse inventory are [Architecture](Architecture) §11 and
[`docs/SVM_DESIGN.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/SVM_DESIGN.md).

Getting there drives the architecture.  Because the CPU cannot run a guest with
`CR0.PG=0`, the driver keeps real paging on and fakes the guest's view with
shadow paging; because firmware boot is full of real-mode BIOS thunks it cannot
model after a launch, it defers the `VMLAUNCH` until the OS loader calls
`ExitBootServices`; because UEFI frees the memory the driver was loaded into, it
runs the exit path from a relocated copy in `EfiReservedMemoryType`; and because
a wrong instruction emulator would corrupt the guest silently, it refuses to
launch unless a boot-time known-answer-test battery passes.  All of that is
[Architecture](Architecture).  The chain that gets the driver loaded on a
legacy-BIOS board is [Boot chain](Boot-chain), the instruction contract is
[Emulated instructions](Emulated-instructions), and the disk-side install path
is [Installing](Installing).

What the project has actually demonstrated is narrower than what it implements.
**Every green result in this repository was measured under Bochs 3.1; nothing
has booted on real hardware, and the target board has never reached an OS.**
The single current answer to "what does this do today" - the three-tier
contract, the four CPUID-bit states (publish / hide-for-performance /
hide-for-conflict / absent) and the per-component evidence - is
[`docs/CAPABILITIES.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CAPABILITIES.md).
`README.md` §8 is the authoritative statement of what is and is not verified;
this wiki restates it and adds no claim beyond it.  If a page here and the
repository ever disagree, the repository is right.

> **Nothing here has run on hardware: no CMOS write, no `rdmsr` confirmation and
> no real flash read has been performed.**

## Status

The rows below are summaries.  Each one names the file that is allowed to
decide it; none of them is a hardware result.

| What | Status | Authority |
|---|---|---|
| The driver compiles as five profiles, warning-free, on Windows | green in CI (`build.yml`) | [`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md) |
| The driver boots under OVMF/Bochs, KAT `269/0`, VMLAUNCH fires at driver entry | green in CI (`rig.yml`); the KAT total is measured, floor 265 | [`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md) |
| Repository invariants: 19-patch Bochs series, 13-patch DUET series, KAT registration, ASM ABI, ISA baseline, gfxpack round trip, bios_extract, analyser fixtures | green in CI (`verify.yml`) | [`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md) |
| Intel VT-x: Linux 6.10 to `/init`, WinPE 25H2 console | verified on local Bochs rigs; the gating CI 2-CPU arm is green | [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status) |
| AMD-V (SVM) | **Bochs-only, runtime-selected**: one image carries it (the AMD-V back-end is compiled in unconditionally) and the CPU gate installs it on a usable AMD-V part (8 SVM instructions in the shipped image); M2/M3a/M3b, the OS-AP CPU-set pin and the M3 marker on 1 and 2 CPUs (809; 2-CPU 1171) in Bochs; the launch VMCB intercepts `#UD`, so the emulator is active on the OS-facing CPU (`popcnt=13`, `crc32c=0x92A950E4`, `AP proof PASS`); the required `boot-linux-amd` / `boot-linux-amd-s3` arms boot Linux 6.10.14 to `/init` with 2 CPUs and complete an S3 cycle; the WinPE S3 / AMD-V cell is required; no board | [`docs/SVM_DESIGN.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/SVM_DESIGN.md) |
| VT-enable flow: offer, one-bit write, cold reset, both reports | verified in Bochs; **no board has been written** | [`docs/VTX_ENABLE_FLOW.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/VTX_ENABLE_FLOW.md) |
| BIOS analyser: four firmware families; 1228/1287 Intel images and 33/34 AMD ROMs answer; Phoenix/TrustedCore recognised and refused by name (`REFUSED_TC_GATE_NOT_VM_CR`) | verified locally (corpus not committed); the bit has not been compared with a live menu; the TrustedCore token→CMOS map is not decoded | [`docs/VTX_ROM_CORPUS_VALIDATION.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/VTX_ROM_CORPUS_VALIDATION.md) §15.1, [`docs/TRUSTEDCORE_VTX_ANALYSIS.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/TRUSTEDCORE_VTX_ANALYSIS.md) |
| SPI reader rungs 0-3 | verified in Bochs byte-for-byte; no real flash read | [`docs/SPI_ROM_BACKENDS.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/SPI_ROM_BACKENDS.md) §5 |
| S3 resume (`S3 ARMED`, `WAKE-OK`) | verified on Bochs S3 rigs only | [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status) |
| A GPT disk with a FAT32 ESP boots the chain with no USB stick | verified in Bochs/SeaBIOS, as ATA and as OHCI USB | [`hw/install/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/install/README.md) |
| The driver, S3, the installer or the VT-enable flow on the target board | **not verified** - no board has reached an OS, no CMOS byte has been written | [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status) |
| A full Windows 11 installation | **not verified anywhere**; the furthest point is the 25H2 WinPE console | [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status) |
| 65 nm Core 2 SSE4.1 `#UD` path, and NetBurst execution | the Merom model runs the trap path end to end in Bochs; NetBurst has never run as a guest | [`hw/bochs/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/bochs/README.md) |
| The Linux x2APIC boot and x2APIC+S3 arms | **gating and green**; the boot-matrix cells remain EXPERIMENTAL | [`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md) |
| The release image | `usb-2026.12.09-a555ded` published with nine assets from a green `master` | [`hw/release/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/release/README.md) |

## Pages

| Page | What it covers |
|---|---|
| [Booting under the hypervisor](Booting-under-the-hypervisor) | the boot screenshots, each with its rig, run tag and a "what this proves" caption |
| [Architecture](Architecture) | how the hypervisor works: first-gen VT-x, shadow paging, the two images, the driver-entry launch, the thunk model, the KAT gates, and the SVM/VMCB contrast |
| [Emulated instructions](Emulated-instructions) | the instruction set as a table by encoding, what the KAT pins, and the KAT parity status per backend |
| [Boot chain](Boot-chain) | BIOS to OS loader, stage by stage, the INT 13h path, native USB on request and the SPI reader rungs |
| [Installing](Installing) | the install flow summarised, with a link to the authoritative procedure |
| [Tools](Tools) | `gfxpack`/`gfxdecode`, the 19-patch Bochs harness, the DUET series, `bios_extract`, the analyser corpus, the image builder and verifier |
| [Verification](Verification) | what CI proves, which job covers which risk, the corpus and SPI results, and the known gaps |
| [Limitations](Limitations) | the honest list: what has not run, what is emulated, and what the design cannot do |
| [FAQ](FAQ) | CPUs, S3, VT-enable, virtual TPM/Secure Boot, EPT, blank disks, Windows updates, disk safety |

## How to read a claim here

Every page in this wiki is generated from a Markdown file under
[`docs/wiki/`](https://github.com/ejtagle/Sse42Hv/tree/master/docs/wiki), so it
is reviewed and diffed with the code.  A number that can move (a KAT total, a
binary size, a measured rate) is either linked to the file that owns it or
stated with the commit it was measured at; a statement the repository marks
"unproven" is marked unproven here too.  The publish and link check is
`tools/wiki_check.py`.

---

*Sse42Hv wiki: [Home](Home) | [Booting under the hypervisor](Booting-under-the-hypervisor) | [Architecture](Architecture) | [Emulated instructions](Emulated-instructions) | [Boot chain](Boot-chain) | [Installing](Installing) | [Tools](Tools) | [Verification](Verification) | [Limitations](Limitations) | [FAQ](FAQ)*

## History notes

### Provenance moved out of the body

* VT-enable flow: the Bochs verification was CI run `48290850820`.
* The release image `usb-2026.12.09-a555ded` was published with nine assets by release run `48332428067` from a green `master`.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/wiki-native-usb | Boot chain link description now says "the INT 13h path, native USB on request". |
| 2026-12-22 | rig/x2apic-linux-s3 | x2APIC Linux arm fixed (guest MADT entry offset 44) and promoted to required; new required x2APIC+S3 Linux arm; docs updated. |
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-14 | 0b7393b | hw/bochs: patch 0018 - the virtio-gpu 2D device (viogpudo binding + D3/S3) |
| 2026-12-12 | 97dac2c | docs: the Bochs series is seventeen patches everywhere, and NVMe is proved in the model |
| 2026-12-12 | 7dfb2b1 | docs: one-image truth review, and delete the flags that gated nothing (the redundant `SSE42HV_SVM_BACKEND` was deleted; it gated nothing) |
| 2026-12-12 | 7b01247 | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-12 | 3f70745 | one image, both back-ends: runtime CPUID selection, refused per vendor |
| 2026-12-12 | 9d0e840 | kat: one vector per emulated form, and the #UD/#GP class XSAVE got wrong |
| 2026-12-10 | 493c08e | docs: state the launch #UD fix, the OS-AP CPU pin, and the moved fingerprints (the launch VMCB intercepts `#UD`; a `POPCNT` in the OS-facing guest takes the emulator) |
| 2026-12-10 | 0072853 | duet: ship patch 0013 and rebuild the FV/loader blobs |
| 2026-12-10 | 1debd79 | docs(svm): record the post-merge 1164 fingerprint, its bisected cause and the SVM limits (the pre-pin tree reproduced 810/1164 on the same rig, I/O only - added pre-`VMRUN` work shifts boot timing) |
| 2026-12-09 | c126c0b | feat(svm): phase 5b - the IOPM at every CPL, the I/O exit proved, and the next blocker |
| 2026-12-09 | ffa4d29 | docs: the fourth firmware family, the HP correction, and the 15-patch wiki |
| 2026-12-09 | 243ddec | docs: record the measured CI result and correct the Linux arm status |
| 2026-12-09 | 071d015 | fix(ci,docs): usbswap idle queue, wiki republish, capabilities refresh |
| 2026-12-07 | a35e401 | docs(wiki): the guided tour - Home, architecture, instructions, boot chain |
