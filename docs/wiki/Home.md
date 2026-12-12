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
VMCS, `VMXON`/`VMLAUNCH`, shadow paging with the `CR0.PG` illusion, the deferred
launch and the whole boot/install chain.  The **AMD-V (SVM)** backend for K8/K10
is **Bochs-only and runtime-selected**: one image carries both back-ends and the CPU gate installs SVM on a usable AMD-V part.  The VMCB/`VMRUN` scaffold,
the HSAVE page, the exit trampoline, M2/M3a/M3b, the MSR/I/O permission maps,
the deferred launch and the OS-AP CPU-set pin are merged and run in Bochs; the
launch reaches the payload marker on **1 and 2 CPUs** (`launch exits=809`; 2-CPU
`=1171`; the pre-pin tree reproduced 810/1164 on the same rig, I/O only - the
added pre-`VMRUN` work shifts boot timing, §16.5.1).
`MpInitChangeApLoopCallback() done!` and `M2: PASS on 2 CPU(s)` hold.  **The
launch VMCB now intercepts `#UD`:** it used to carry `InterceptExceptions=0`, so
a `POPCNT` in the OS-facing guest took the firmware's X64 `#UD` dump instead of
the emulator - until that fix, M3 demonstrated the launch, not emulation on the
launched CPU.  The guest now sees **one** CPU by design: the MADT and CPUID
topology are pinned to the one virtualized BSP and the launch refuses if it
cannot prove it (`guest_visible_cpus <= virtualized_cpus`), which is a
**soundness property** - every CPU the OS can run is virtualized - not a
limitation to apologise for.  A production OS honouring `Enabled=0` is
**inferred**, not measured.  No OS has booted on it and no AMD board
has run it; NMI/SMI delivery, the VT-x LAPIC-base assumption and any board
result remain unproven.  Full AP virtualization is designed and costed but
**not implemented**.  The contrast and the
reuse inventory are [Architecture](Architecture) §11 and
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
| The driver boots under OVMF/Bochs, KAT `269/0`, deferred VMLAUNCH fires | green in CI (`rig.yml`); the KAT total is measured, floor 265 | [`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md) |
| Repository invariants: 17-patch Bochs series, 13-patch DUET series, KAT registration, ASM ABI, ISA baseline, gfxpack round trip, bios_extract, analyser fixtures | green in CI (`verify.yml`) | [`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md) |
| Intel VT-x: Linux 6.10 to `/init`, WinPE 25H2 console | verified on local Bochs rigs; the gating CI 2-CPU arm is green at `a555ded` | [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status) |
| AMD-V (SVM) | **Bochs-only, runtime-selected**: one image carries it (`SSE42HV_SVM_LAUNCH 1`; the redundant `SSE42HV_SVM_BACKEND` was deleted 2026-12-12) and the CPU gate installs it on a usable AMD-V part (8 SVM instructions in the shipped image); M2/M3a/M3b, the OS-AP CPU-set pin and the M3 marker on 1 and 2 CPUs (809; 2-CPU 1171 - the pre-pin 810/1164 moved, I/O only, §16.5.1) in Bochs; the launch VMCB intercepts `#UD`, so the emulator is active on the OS-facing CPU (`popcnt=13`, `crc32c=0x92A950E4`, `AP proof PASS`); the guest sees 1 CPU by design; `Enabled=0` honoured by a real OS is inferred; no OS boot, no board | [`docs/SVM_DESIGN.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/SVM_DESIGN.md) |
| VT-enable flow: offer, one-bit write, cold reset, both reports | verified in Bochs (CI run 48290850820); **no board has been written** | [`docs/VTX_ENABLE_FLOW.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/VTX_ENABLE_FLOW.md) |
| BIOS analyser: four firmware families; 1228/1287 Intel images and 33/34 AMD ROMs answer; Phoenix/TrustedCore recognised and refused by name (`REFUSED_TC_GATE_NOT_VM_CR`) | verified locally (corpus not committed); the bit has not been compared with a live menu; the TrustedCore token→CMOS map is not decoded | [`docs/VTX_ROM_CORPUS_VALIDATION.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/VTX_ROM_CORPUS_VALIDATION.md) §15.1, [`docs/TRUSTEDCORE_VTX_ANALYSIS.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/TRUSTEDCORE_VTX_ANALYSIS.md) |
| SPI reader rungs 0-3 | verified in Bochs byte-for-byte; no real flash read | [`docs/SPI_ROM_BACKENDS.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/SPI_ROM_BACKENDS.md) §5 |
| S3 resume (`S3 ARMED`, `WAKE-OK`) | verified on Bochs S3 rigs only | [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status) |
| A GPT disk with a FAT32 ESP boots the chain with no USB stick | verified in Bochs/SeaBIOS, as ATA and as OHCI USB | [`hw/install/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/install/README.md) |
| The driver, S3, the installer or the VT-enable flow on the target board | **not verified** - no board has reached an OS, no CMOS byte has been written | [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status) |
| A full Windows 11 installation | **not verified anywhere**; the furthest point is the 25H2 WinPE console | [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status) |
| 65 nm Core 2 SSE4.1 `#UD` path, and NetBurst execution | the Merom model now runs the trap path end to end in Bochs; NetBurst has never run as a guest | [`hw/bochs/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/bochs/README.md) |
| The experimental Linux x2APIC/S3 and boot-matrix cells | EXPERIMENTAL: red or unproven; none is part of the required gate | [`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md) |
| The release image | `usb-2026.12.09-a555ded` published with nine assets (release run 48332428067) from a green `master` | [`hw/release/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/release/README.md) |

## Pages

| Page | What it covers |
|---|---|
| [Booting under the hypervisor](Booting-under-the-hypervisor) | the boot screenshots, each with its rig, run tag and a "what this proves" caption |
| [Architecture](Architecture) | how the hypervisor works: first-gen VT-x, shadow paging, the two images, the deferred launch, the thunk model, the KAT gates, and the SVM/VMCB contrast |
| [Emulated instructions](Emulated-instructions) | the instruction set as a table by encoding, what the KAT pins, and the KAT parity status per backend |
| [Boot chain](Boot-chain) | BIOS to OS loader, stage by stage, the single INT 13h path and the SPI reader rungs |
| [Installing](Installing) | the install flow summarised, with a link to the authoritative procedure |
| [Tools](Tools) | `gfxpack`/`gfxdecode`, the 17-patch Bochs harness, the DUET series, `bios_extract`, the analyser corpus, the image builder and verifier |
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
