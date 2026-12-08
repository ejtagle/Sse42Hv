# Sse42HvDxe

`Sse42HvDxe` is a single X64 UEFI DXE driver that turns a 2008-era Intel Core 2
into a machine that can run a guest which requires instructions the silicon does
not have.  It enters VMX root before the operating system loader starts, keeps
the booting CPU there through the whole firmware boot, and launches the OS as a
VMX guest on hardware with **no EPT, no VPID and no Unrestricted Guest**.  The
instructions the real CPU raises `#UD` for are intercepted and emulated, and the
CPUID leaves and MSRs the guest reads are synthesised, so the guest sees POPCNT,
SSE4.2 and XSAVE/OSXSAVE (and, on 65 nm parts, the whole SSE4.1 set) with the
real host still a 2008 Core 2.  The reason is concrete: Windows 11 25H2 treats
POPCNT and SSE4.2 as hard requirements and its loader needs XSAVE/OSXSAVE, and a
Wolfdale has none of them
([`README.md` §2](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#2-why-it-exists),
[`README.md` §3](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#3-what-it-does)).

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
**Every green result in this repository was measured under Bochs 3.1 with
`cpu: model=core2_penryn_t9600`; nothing has booted on real hardware, and the
target board has never reached an OS.**  `README.md` §8 is the authoritative
statement of what is and is not verified; this wiki restates it and adds no
claim beyond it.  If a page here and the repository ever disagree, the
repository is right.

## Status

The rows below are summaries.  Each one names the file that is allowed to
decide it; none of them is a hardware result.

| What | Status | Authority |
|---|---|---|
| The driver compiles as five profiles, warning-free, on Windows | green in CI (`build.yml`) | [`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md) |
| The driver boots under OVMF/Bochs, KAT with 0 failures, deferred VMLAUNCH fires | green in CI (`rig.yml`) | [`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md) |
| Repository invariants: patch series apply, KATs registered, ASM ABI, ISA baseline, gfxpack round trip | green in CI (`verify.yml`) | [`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md) |
| Linux 6.10 guests reach `/init` under the driver | verified on local Bochs rigs (OVMF and Clover 2-vCPU) | [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status) |
| Windows 11 25H2 WinPE reaches its console under the driver | verified on the OVMF 2-vCPU Bochs rig | [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status) |
| S3 resume (`S3 ARMED`, `WAKE-OK`) | verified on Bochs S3 rigs only | [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status) |
| A GPT disk with a FAT32 ESP boots the chain with no USB stick | verified in Bochs/SeaBIOS, as ATA and as OHCI USB | [`hw/install/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/install/README.md) |
| The driver, S3, or the install flow on the target board | **not verified** - no board has reached an OS | [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status) |
| A full Windows 11 installation | **not verified anywhere**; the furthest point is the 25H2 WinPE console | [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status) |
| 65 nm Core 2 SSE4.1 `#UD` path end to end, and NetBurst execution | implemented and KAT-covered, never run as a guest | [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status) |
| The experimental Linux 2-CPU/x2APIC/S3 boot arms, and the boot-matrix Linux and Windows cells | EXPERIMENTAL: red or unproven; none is part of the required gate | [`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md) |

## Pages

| Page | What it covers |
|---|---|
| [Booting under the hypervisor](Booting-under-the-hypervisor) | the boot screenshots, each with its rig, run tag and a "what this proves" caption |
| [Architecture](Architecture) | how the hypervisor works: first-gen VT-x, shadow paging, the two images, the deferred launch, the thunk model, the KAT gates |
| [Emulated instructions](Emulated-instructions) | the instruction set as a table by encoding, what the KAT pins and what it does not |
| [Boot chain](Boot-chain) | BIOS to OS loader, stage by stage, including the native-UEFI path and each stage's failure codes |
| [Installing](Installing) | the install flow summarised, with a link to the authoritative procedure |
| [Tools](Tools) | `gfxpack`/`gfxdecode`, the Bochs harness patches, the DUET patch series, the image builder and verifier |
| [Verification](Verification) | what CI proves, which job covers which risk, and the known gaps |
| [Limitations](Limitations) | the honest list: what has not run, what is emulated, and what the design cannot do |
| [FAQ](FAQ) | CPUs, S3, virtual TPM/Secure Boot, EPT, blank disks, Windows updates, disk safety |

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
