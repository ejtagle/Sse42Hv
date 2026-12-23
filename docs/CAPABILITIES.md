# Capabilities: what Sse42Hv does today

This is the single current answer to **"what does this do today?"**.  It is the
authoritative summary; the detailed pages own the evidence and are linked, never
paraphrased.  Every number below names the file that measured it, or the evidence page that records it.

**Current state.**  All four S3 cells are green with **three
suspend/resume cycles each**: the synthetic VT-x legacy-FACS and PI boot-script
arms and the Linux VT-x / AMD-V PI arms (`S3-CYCLES-OK cycles=3`), and all four
WinPE cells.  S3 works in WinPE on both back-ends in its flat 2-CPU
cells; the ramdisk cells remain required ladder/device cells.  The AMD-V rows
record the required real-OS arms: `boot-linux-amd` boots Linux 6.10.14 under SVM
to `/init` with 2 CPUs (the OS starts its own AP), and `boot-linux-amd-s3`
completes the full S3 cycle.  The image copy is made once at the first
instruction of the driver entry and the driver runs from it
(`VmxHostRelocateSelfEarly` / `SvmHostAdoptImageCopy`).  **No row is upgraded
to board evidence: there is still no AMD machine.**  The release gate requires
**four** green per-push gates for the same commit (`verify`, `build`, `rig`,
`winpe`); the boot-menu Linux arm stays `continue-on-error` (it is green); the
Linux x2APIC boot and x2APIC+S3 arms are gating.  The hides are
classified by the four-state taxonomy
(publish / hide-for-performance / hide-for-conflict / absent), and board results
that exist are labelled as such instead of being folded into the emulation
evidence.

## The contract the project is built on

The goal is the author's own, and it is a constraint on every change, not a
slogan:

> *"allow booting adding the missing features, trying not to remove or hide
> anything that the hardware already offered, unless it is impossible to offer,
> or it collides with making newer OSes boot and work reliably"*

> *"It adds missing features, does not remove them (unless it is absolutely
> impossible to support them, but, until now, that was never the case)"*

Read as a contract, it has **three tiers**, each with its own check:

| Tier | What it covers | How a change is checked |
|---|---|---|
| **1. Add** | What the OS requires and the hardware lacks: SSE4.2, POPCNT and XSAVE/OSXSAVE everywhere, SSE4.1 on 65 nm parts. | The boot KAT replays oracle-pinned vectors for every emulated instruction (the SSE4.1 and PCMPxSTRx tables are generated from a separate model and audited against hardware), the guest self-test runs in VMX non-root, and then an OS accepts the CPUID bits and boots.  A bit is advertised only when the mechanism behind it exists - see the "withdrawn" list in `hw/cpuid/Cpuid.c`. |
| **2. Preserve** | Everything the machine already had: S3, every CPU, USB, the BIOS's INT13 path, the ACPI tables (MADT/DSDT/SSDT/FACS), SMBIOS, the ACPI MCFG/IOMMU surface (none on this platform), device enumeration. | The feature still works **with the hypervisor active**: the same marker, log line or screen as the bare machine produced, with the backend named.  The observable for each one is named in §2 and in the two-track table below. |
| **3. Hide** | The machine's own features that collide with booting or reliability, plus the emulated extras deliberately not published for performance (the four-state taxonomy below separates the two); each with its reason written down next to it. | The test is "does the OS **and** the machine still work", not "is the bit clear".  Hiding a feature the OS would otherwise use and then fault on is a **bug**, not a policy: that is why PCID and TSC_DEADLINE are withheld (masked) rather than left advertised-but-unhonoured. |

### The four states of a CPUID bit

The three tiers above are what the project owes the machine.  The state of a
**single CPUID bit** is a separate question with four possible answers, and the
answer is not bookkeeping: it fixes the reversal condition.  In particular, a
hide is not automatically a collision - a performance hide must not be filed as
a conflict, because it never needs a fix, only a different execution path.

| State | Why the bit is where it is | Which bits | What would change it |
|---|---|---|---|
| **1. Publish** | The OS **requires** it and cannot substitute for it. | SSE4.1/4.2, POPCNT, XSAVE/OSXSAVE. | Nothing - there is no choice; the mechanism behind each is checked instead (KAT, guest self-test, OS boot). |
| **2. Hide for performance, and still emulate** | The OS does **not** require it and applications carry **their own** implementations, which are far faster than a path that takes a VM exit per instruction, so advertising it would steer them onto the driver's emulated path.  The emulation stays in the tree as a **safety net** for software that executes the instruction without checking CPUID first, which would otherwise `#UD`. | AES-NI, PCLMULQDQ, MOVBE, RDRAND. | A **performance** decision, not a correctness one, so it is **reversible** - but only by a path that removes the per-instruction exit: the instruction executes natively on the host, an architectural or hardware assist, or a VMM mechanism that lets it through.  A faster emulator cannot qualify on its own, because the exit remains on the path. |
| **3. Hide for conflict** | Exposing it would break the OS or the machine - a **named** collision, architectural or measured - or break the promise the bit itself makes (RDSEED's entropy contract). | VMX (no nesting), PDCM (MSR `0x345` absent), x2APIC (no IOMMU; measured `0x5C`), PCID and TSC_DEADLINE (promised, then contradicted or `#GP`), plus RDSEED (an entropy promise the DRBG cannot keep). | Remove the named collision: nesting; MSR `0x345` and a PMU; a virtual IOMMU; CR4.PCID and VPID; MSR `0x6E0`; a real entropy source. |
| **4. Absent** | The silicon does not have it and no mechanism exists behind it. | V_NMI, AVIC, AVX/AVX-512 beyond XCR0 `0x3`. | A CPU/board that has it **and** a backend or emulator that can hold its state. |

Tiers 2 and 3 are not interchangeable.  A tier-3 hide is a **correctness** claim:
publishing the bit without removing its collision is a bug, and that is why PCID
and TSC_DEADLINE are withheld rather than left advertised.  A tier-2 hide is a
**performance** decision: publishing it is not wrong, only slower, and the
reversal needs a different execution path rather than a fix.  Neither is "we
could not do it" - that is tier 4, and the section below requires evidence for
it.

Tier 2 is not an assumption and does not need a silicon measurement to stand.
It is arithmetic.  Every instruction of a hidden feature that a program executes
is trapped: the guest `#UD`s, the driver takes a VM exit, emulates the
instruction and resumes, so the instruction costs **at least one VM exit**.  A
VM exit/entry round trip costs thousands of cycles on any implementation of the
architecture - it saves and restores guest and root state and crosses the
virtualization boundary - while the native instruction it replaces is a handful
of cycles.  The comparison is therefore decided by the exit, not by how good the
emulator is: an emulator can shrink its own share but cannot remove the exit, so
no amount of optimisation makes the emulated path competitive with the native
instruction.  The tree's recorded exit-cost figure for this path points the same
way:
**204.1 µs of host wall time per emulated `PCMPISTRI` exit** on the Bochs/OVMF
rig, with 28,174 guest emulated ticks per exit
([`docs/V35_EXIT_PROFILE.md`](V35_EXIT_PROFILE.md) §3).  That is a Bochs
measurement, not silicon, and is cited as corroboration only: the conclusion
**does not require a silicon performance measurement to hold**.  A silicon
measurement would **quantify** the gap, not decide it.

The hides actually in force, their collisions and what would expose each one are
tabulated in "The hides, and why" below.

### No impossibility has been accepted

Every apparent impossibility so far was resolved without giving up a feature the
project needs - by finding the mechanism, or by moving the claim to where it is
true:

| apparent impossibility | what resolved it |
|---|---|
| SVM has no SIPI/`STARTUP` intercept | `INIT` **is** interceptable (`00Ch` bit 3, exit `0x63`), and the parked AP is started from the sender's resolved `VV` (scan -> cache -> capture -> pin).  The follow-up SIPI being dropped is the designed behaviour, `[AP-INIT-63-SIPIDROP]` (`docs/SVM_DESIGN.md` §16.1, `docs/SVM_AP_CASCADE.md`). |
| no IOMMU, therefore no x2APIC | x2APIC is a **platform** claim, made only where the MADT and the APIC MSRs really are x2APIC (the opt-in `x2` profile); the shipped profile keeps the firmware's type-0 MADT and the real `0xFEE00000` page, and its guest word has bit 21 clear.  On G41 with Windows the claim is a measured collision (`0x5C` `HAL_INITIALIZATION_FAILED`, component `"Iommu"`): a justified tier-3 hide, because the platform cannot provide remapping - a hardware fact, not a missing mechanism in the driver (`Sse42HvDxe.dec`, `hw/docs/project/WIN_IOMMU_5C_FIX.md`). |
| the AP's start vector cannot be read on demand | the sender's ICR write is captured on **one** exit (`docs/SVM_ICR_CAPTURE.md`; "one exit buys the capture", `docs/SVM_ICR_CLOCK.md`), and the cascade falls back if it is missed. |
| S3 on SVM | the FACS waking-vector hook and a **package-reset** model: the reset is not "resumed", the stub rebuilds `VM_CR`/`EFER.SVME`/`VM_HSAVE_PA`, re-parks every AP, invalidates the `VV` cache and `VMRUN`s at the guest's own stashed vector (`docs/S3_SVM_AP_RESUME.md` §2-§3). |

So **a claim of impossibility needs evidence, not a failed attempt**; and by the
same rule "the bit is clear" is never evidence that a hide is correct - the
collision has to be named.

## The two tracks

The two backends are not the same track and must not be read as one.  This is
the per-track status; every cell names its evidence class.

**Selection is by CPUID vendor string at runtime, not by a build flag.**  Both
back-ends are compiled into every shipped profile (`hw/svm/SvmBuildFlags.h`; a
build that drops the AMD-V one is a compile error).  At driver entry the gate
installs exactly one: `GenuineIntel` -> VT-x, `AuthenticAMD` -> SVM, anything
else -> a named refusal.  Each back-end also refuses by name if it is entered
without being the selected one, which is what the two-model arm measures.  The
refusal cases are: **no VT-x** (`CPUID.1H:ECX[5]=0`, `IA32_FEATURE_CONTROL`
locked with the VMXON-outside-SMX bit clear, or a required VMX control absent);
**no SVM** (`CPUID.80000001H:ECX[2]=0`, or no long mode); and **SVM present but
disabled by firmware** (`VM_CR.SVMDIS=1` - cleared by the driver and read back
when `LOCK=0`, refused when `LOCK=1`).  That last case is **code-enforced and
cannot be exercised in Bochs**, whose SVM model does not present a locked
`VM_CR`; it is proved by reading the code, not by a run.

| | **Intel VT-x** - the board actually used: ASUS P5G41T-M LX, E7500 (Penryn), G41 + ICH7, AMI legacy BIOS | **AMD-V (SVM)** - the other target: K8 rev F / K10 |
|---|---|---|
| **hypervisor launches** | **partially proved.**  The driver enters VMX root and `VMLAUNCH`es the guest at the loader's `ExitBootServices`; the board is where that path ran - `docs/V60_KAT_XSAVE_LEGACY_FDP.md` records the board's own driver run and KAT gate.  The launch itself has no committed capture: it is **board-observed** (†), and under the project's rule that is not "proved on hardware" (`AGENTS.md` §1).  The image also carries the AMD-V backend, which the gate does not select on this CPU (`docs/logs/two-model-penryn.txt`). | **Bochs only**.  `VMRUN` on the K8/K10 models.  The shipped image contains both back-ends and the gate selects SVM on an AuthenticAMD CPU; the install, the AP park and the `VV` cascade run in Bochs (`docs/logs/two-model-tyler.txt`).  No AMD board has run it (`docs/SVM_DESIGN.md` §15.12-§16.5). |
| **CPUID overlay** | **partially proved.**  The board's own `CPUID.1:ECX` **host** word (`0x0408E3BD`) is a recorded board result; its set bits include `VMX`, `PDCM`, `CX16`, `SSE4.1` and `XSAVE`, while SSE4.2 and POPCNT are clear.  The driver publishes the *guest* word it will hand over through `CpuidLogGuestLeaf1()` (`hw/cpuid/Cpuid.c`).  That the **guest** word - the overlay's output, which is what this row is about - was observed on the board is board-observed (†), not captured. | **Bochs only**.  The guest word is measured through a real VM exit (`docs/CI.md`), never on silicon. |
| **an OS booted** | **reached the Windows logo, then hung - undiagnosed** (†), also with the WinPE 25H2 stick mounted through native USB; no completed OS boot and no capture; see "Not verified" in `README.md` §8. | **Bochs only.**  Linux 6.10.14 boots to `/init` and user mode under SVM (`boot-linux-amd`, required; 2 CPUs, the OS starts its own AP, `GUEST: DONE`).  The required WinPE S3 / AMD-V cell **passes all five stages**: 2-CPU WinPE, console, marker, `NPROC=2`, and the guest's own S3 ladder journal.  No AMD board. |
| **APs under the hypervisor** | **VT-x park path**.  The APs are brought up and parked in VMX non-root at driver entry, and the OS's own INIT-SIPI bring-up runs through the SIPI emulation (`README.md` §4.4, `docs/V40_CPU1_ONLINE.md`).  The one-CPU pin (`guest_visible_cpus <= virtualized_cpus`) is the **SVM** property, not VT-x. | **park + `VV` cascade + OS-started APs**.  Scan -> cache -> capture -> pin, all four tiers proved in Bochs/OVMF, including a decoy the scan must reject (`docs/SVM_AP_CASCADE.md` §4, `docs/logs/svm-ap-cascade-*.txt`).  The required `boot-linux-amd` arm measures the OS's own SIPI starting the parked AP and both CPUs online (`GUEST: online=[0-1]`; `docs/SVM_AP_START.md`). |
| **S3** | **policy implemented**: FACS waking-vector hook (stub in FACS+0x0C, X_FWV zeroed, both raw values stashed), unconditional arm (`docs/S3_SVM_AP_RESUME.md` §2-§3.5).  The VT-x cycle completes in Bochs on **both** resume mechanisms - the legacy FACS wake chain (the branch this board takes) and the PI boot-script dispatch - and `boot-ovmf-s3` is a **required** `rig` job (`docs/S3_VTX_AP_RESUME.md`; `docs/CI.md`, "The VT-x S3 cycle is a required gate").  A real Linux 6.10.14 guest also completes the **whole** PI path: OVMF's **16-bit** `AsmTransferControl` transfer runs in a ring-0 real-mode view instead of a CPL-3 VM86 guest, the firmware's own relocated AP loop runs under VMX, its halt is parked for the OS, and the OS's `INIT-SIPI-SIPI` brings CPU1 back (`S3-OK cpu1_online=1`); `boot-linux-s3` is a **required** `rig` job (`docs/S3_PI_16BIT_TRANSFER.md` sections 7.5 and 7.8).  The flat WinPE `winpe off` S3 cell completes the full cycle in WinPE (`docs/WINPE_VGPU_S3.md` section 3.20).  No real-hardware S3 on any backend. | **full cycle proved in Bochs**: suspend, platform reset, `VM_CR`/`EFER.SVME`/`HSAVE` rebuild, AP re-park, `VMRUN` at the guest's stashed vector (`docs/S3_SVM_AP_RESUME.md` §4, `docs/logs/s3-svm-ap-resume-*.txt`).  The required `boot-linux-amd-s3` arm runs it with a real 2-CPU Linux guest (`S3INIT: WAKE-OK`, `GUEST: S3-OK cpu1_online=1 online=[0-1]`; `docs/SVM_AP_START.md` §5).  The ramdisk WinPE S3 / AMD-V cell runs the guest's device-gated ladder; the **flat** `winpe off` AMD-V cell completes the full S3 cycle in WinPE (`docs/WINPE_VGPU_S3.md` section 3.21), as does the flat VT-x cell (section 3.20).  No board. |
| **native USB** | **mounts a stick on the board**: after `[U]` the volume is listed; a WinPE 25H2 stick swapped in is enumerated and its two bootable entries appear - the board re-test of the no-media `BlockSize=0` fix (†, no capture).  Bochs: a 100 MiB FAT32 stick mounts through the claim and a no-media LUN publishes `512B` with `DiskIo` bound.  UAS is unsupported (`docs/USB_NATIVE_HARVEST.md`, `docs/USB_NATIVE_RELEASE_NOTES.md`). | **the same code**.  The boot manager, DUET and the USB drivers are backend-agnostic; no AMD board has run them. |

**† Board-observed, not yet captured.**  Seen on the P5G41T-M LX in a board
session, with no committed photograph or log yet.  It is the weakest evidence
class here and is marked rather than upgraded: the recorded board results are
the ones in the next table, and a cell becomes board-verified when a capture
lands.  It is not a release claim.

### Board results recorded in this tree

| result | where |
|---|---|
| the published legacy-BIOS image ran on the board; the CPU gate passed and the KAT refused 1 of 174 checks (`XSAVE_LEGACY_FDP`) because the vector was architecturally invalid | `docs/V60_KAT_XSAVE_LEGACY_FDP.md` |
| the board's `CPUID.1:ECX` is `0x0408E3BD` (host word; decodes to `VMX ... PDCM ... SSE4.1 XSAVE`, with SSE4.2 and POPCNT clear) | `hw/release/bootmenu/Sse42HvBootMenu.c` |
| native USB `[U]` mounts the stick on the board: the volume is listed after the claim, and a WinPE 25H2 stick swapped in is enumerated and lists its two bootable entries - the board re-test of the `BlockSize=0` fix; a UEFI memtest86 stick booted through the menu with the hypervisor active | `docs/USB_NATIVE_HARVEST.md` |
| the board's INT13 driver published a drive - the reported board screen is analysed here, and the quote itself is the evidence (the drive number is inferred) | `docs/INT13_BOARD_PROBE.md` §1-§2 |
| all five ICH7 USB functions answer and are published as `PciIo` handles (`1d fn0-7=PPPP---P`, BARs assigned) | `docs/PCI_USB_ENUMERATION.md`, "Board result" |

Still absent from the tree: a board CMOS write, a real `rdmsr` confirmation, a
real flash read, an S3 cycle, and a completed OS boot.

## The evidence states

| State | What it means |
|---|---|
| **Shipping** | The code is in the released `Sse42Hv_BootUSB.img` / driver profiles and is exercised on the release path. |
| **Board-verified** | Observed on the physical target board and recorded in a committed doc or log (the table above).  A **board-observed** (†) result - seen in a session, not yet captured - is weaker and is always marked. |
| **Emulation-proven** | It executed in Bochs 3.1 and produced the measured bytes or markers.  A model is not silicon. |
| **Unproven on hardware** | It has not run on a real board, or it ran but the observation was not made. |

A row can be Shipping and Emulation-proven at the same time.  Board evidence is
a separate axis, listed per track above; a row with no board entry at all is
unproven on hardware, and "emulation-proven" never upgrades to "board-verified"
by itself.

## The hides, and why

Every deliberate CPUID state in `hw/cpuid/Cpuid.c` (plus the entries that are not hides
but are often mistaken for them).  Each row carries its tier from the four-state
taxonomy above: a tier-3 hide is allowed only with a **named collision**, a
tier-2 hide only as a **performance decision** with the emulation kept, and a
tier-4 bit is **absent** rather than hidden.  A tier-2 instruction can execute
through the emulator even though its bit is clear; why that is not a deviation
is stated in "`#UD` is not a forward-compatibility contract" below.  The last
column says what is still open.

| # | Tier | Hidden | Where | Why (collision / impossibility / performance) | What would need to be true to expose it | Review |
|---|---|---|---|---|---|---|
| 1 | **3** | **VMX**, `CPUID.01H:ECX[5]` | `hw/cpuid/Cpuid.c`, `CpuidGuestEcx()` | No nesting.  A guest that sees VMX executes `VMXON`, which exits with reason 20 and has no handler; Windows 11 gates Hyper-V/VBS on the bit and would try.  The silicon **does** offer it: the board's own word `0x0408E3BD` sets bit 5. | A nested-VMX implementation (VMXON intercept + a software VMCS) proved with a guest that actually uses it.  First-generation VT-x has no EPT/VPID/UG, so this is a project, not a flag. | justified (tier 3, collision recorded) |
| 2 | **3** | **PDCM**, `CPUID.01H:ECX[15]`, and leaf `0AH` zeroed | `hw/cpuid/Cpuid.c` | Promises `IA32_PERF_CAPABILITIES` (MSR `0x345`), which this virtual CPU does not implement; leaf `0AH` is zeroed for the same reason (no PMU).  The board **does** offer it (bit 15 set in `0x0408E3BD`). | MSR `0x345` plus a PMU model (leaf `0AH` and the counters it advertises), KAT-covered. | justified (tier 3, collision recorded) |
| 3 | **3** | **PCID**, `CPUID.01H:ECX[17]` | `hw/cpuid/Cpuid.c` | CR4.PCIDE is cleared unconditionally by the VM-entry repair, so a guest that trusted the bit would read back a CR4 that contradicts CPUID - the "OS told it exists, then it did not" class of bug.  Not offered by the board (PCID starts at Nehalem, and the gate rejects every part that has SSE4.2 in hardware). | CR4.PCIDE virtualization *and* the TLB tagging it promises; there is no VPID, so every CR3 write already exits. | justified (tier 3); defence in depth (no accepted host reports it) |
| 4 | **3** | **TSC_DEADLINE**, `CPUID.01H:ECX[24]` | `hw/cpuid/Cpuid.c` | Promises MSR `0x6E0`, which is not emulated; `0x6E0` sits inside the `0x600..0x6FF` pass-through window, so the write reaches real silicon, #GPs, and the guest is handed a #GP on a register CPUID said existed.  Not offered by the board (Haswell+). | MSR `0x6E0` emulated per vCPU, with the timer path proved. | justified (tier 3); defence in depth |
| 5 | **3** (published only in the opt-in `x2` profile) | **x2APIC**, `CPUID.01H:ECX[21]` | `hw/cpuid/Cpuid.c`, `hw/cpuid/Apic.c`, `Sse42HvDxe.dec` | It is a **platform** claim, not a capability.  The shipped profile keeps the firmware's type-0 MADT and drives the real `0xFEE00000` LAPIC page, so bit 21 is clear.  On G41 (no VT-d, no IOMMU) a Windows HAL that sees native x2APIC makes interrupt remapping mandatory and bugchecks `0x5C` `HAL_INITIALIZATION_FAILED`, component `"Iommu"` (measured in 25H2 with the production PDB).  The CPU does not report x2APIC on this board; the opt-in `x2` profile claims it for the Linux rigs, with the KVM-compat vendor string. | A virtual IOMMU / interrupt-remapping unit for a Windows guest, or a target OS that does not require remapping for x2APIC (the Linux `x2` profile is that case and stays opt-in). | justified (tier 3); exposing it to Windows on this board is blocked by the HAL's rule, not by a missing emulation |
| 6 | **4** | **AVX**, `01H:ECX[28]`/`07H:EBX[5]`, and **AVX-512**, `01H:ECX[16]` plus the leaf-7 EBX family and AMX bits | `hw/cpuid/Cpuid.c`, `hw/emu/Xsave.c` | XCR0 is `0x3` (x87+SSE), the XSAVE area is 576 B and `XSETBV` of bit 2/3 raises #GP.  Promising AVX would promise YMM/ZMM state the emulator cannot hold.  Not offered by the board. | YMM/ZMM state in `gGuestCurrent`, an XSAVE area for it, XCR0 mask and `CPUID.0DH` components, and an exit budget a hot path can afford. | justified (tier 4, absent) |
| 7 | **2** | **AES-NI** `01H:ECX[25]`, **PCLMULQDQ** `01H:ECX[1]` | `hw/cpuid/Cpuid.c` (`hw/emu/EmulatorCrypto.c` keeps the emulation) | **Performance, not a collision.**  The OS does not require either and applications bring their own implementations (their AES and GHASH/CRC libraries), so publishing the bits would make them dispatch to this driver's emulation - one VM exit per instruction - while their own software runs natively, with no exit.  The emulation stays anyway as a **safety net** for software that executes `AESENC`/`AESDEC`/`PCLMULQDQ` **without checking CPUID first**, which would otherwise `#UD`.  The bits are cleared in `CpuidGuestEcx()`; the instructions stay decoded and KAT-covered (`AESENC`, `AESENCLAST`, `AESDEC`, `AESDECLAST`, `AESIMC`, `AESKEYGENASSIST` including a full AES-128 round-key expansion, and five `PCLMULQDQ` vectors).  The board's word `0x0408E3BD` has bits 25 and 1 clear; that is consistent with the hide, but the reason is the cost of the **emulated** path, not the absence of the bits on this particular silicon. | A path with **no per-instruction exit**, not a fix: native execution on a host that has the feature, an architectural or hardware assist, or a VMM mechanism that lets the instruction through.  Faster emulation alone cannot qualify, because the exit stays on the path; a silicon measurement would quantify the gap, not remove it.  Nothing about correctness blocks it: every listed instruction is implemented and has a KAT. | decided - tier 2 (performance); rationale recorded |
| 8 | **2** (RDRAND) / **3** (RDSEED) | **RDRAND** `01H:ECX[30]`, **RDSEED** `07H:EBX[18]` | `hw/cpuid/Cpuid.c` | Two different reasons in one pair.  **RDRAND is tier 2**: the OS does not require it and applications seed their own DRBGs, so publishing it would route them onto the emulated DRBG (a VM exit per call) where their own source is faster and needs no exit; it is emulated from an HMAC-SHA-256 DRBG seeded from `EFI_RNG_PROTOCOL`, kept as the safety net, and KAT-covered behaviourally (`RDRAND_EAX_behavioral`: CF=1 and two reads differ - a random output cannot be oracle-pinned).  **RDSEED is tier 3**: it is architecturally an entropy source and this DRBG is not one, so the promise cannot be honoured; that is a correctness collision, and it is the one tier-3 hide here that would fail silently rather than fault.  Neither bit is set in the board's `0x0408E3BD`. | RDRAND: a path with **no per-instruction exit** - native execution on a host that has the feature, an architectural or hardware assist, or a VMM pass-through - not a faster emulator.  RDSEED: a trusted architectural entropy source behind it. | decided - RDRAND tier 2 (performance); RDSEED tier 3 (semantic collision: cannot be honoured) |
| 9 | **2** | **MOVBE**, `01H:ECX[22]` | `hw/cpuid/Cpuid.c` (emulated in `hw/emu/EmulatorCrypto.c`) | **Performance, not a collision.**  Applications that byte-swap already use their own `bswap`/builtin paths; publishing the bit would move them onto the emulator, which is slower by at least one VM exit per instruction (see the arithmetic above).  The emulation is kept as a **safety net** for code that executes MOVBE without checking CPUID, and is KAT-covered for all six forms - `MOVBE_load32`/`_store32` plus `KatMovbeWidths` (`MOVBE_LOAD16`/`_STORE16`/`_LOAD64`/`_STORE64`), every one of them in `hw/emu/EmulatorKATForms.h` (`tools/kat_form_coverage.py`).  The board's word has bit 22 clear, which is consistent but not the reason. | A path with **no per-instruction exit** (native execution, an architectural/hardware assist, or a VMM pass-through).  The form set is complete and pinned: `hw/emu/EmulatorKATForms.h` has 124 rows and every audited form has a passing vector. | decided - tier 2 (performance); rationale recorded |
| 10 | **3** | **APERF/MPERF**, `CPUID.06H:ECX[0..1]` | `hw/cpuid/Cpuid.c` | The MSRs are not implemented (reads are synthesised as 0) and do not exist on the Wolfdale platform this virtual CPU claims; on the x2APIC-only Clover rig this was a measured livelock - 4 exits per tick, half of them the two APERF/MPERF RDMSRs (`hw/cpuid/Cpuid.c` leaf `06H` comment; the "PM: RTC time" storm is also described in `hw/platform/DxeMain.c`).  **No design doc records this measurement** - a gap in this table's sourcing, not in the hide.  This is a measured **reliability** collision, not a discretionary performance hide: leaving the bit set does not merely cost speed, it keeps the machine from making progress. | Real APERF/MPERF counts and an exit budget. | justified (tier 3, measured collision - a livelock, not a preference) |
| 11 | **3** | **PMU**, leaf `0AH` | `hw/cpuid/Cpuid.c` | No architectural PMU is implemented. | A PMU model. | justified (tier 3) |
| 12 | **4** | **XSAVE state components 2..63**, `XSAVEC`/`XGETBV(1)`/`XSAVES`, leaf `0DH` | `hw/cpuid/Cpuid.c`, `hw/emu/Xsave.c` | XCR0 `0x3`; those instructions are not emulated and must keep `#UD`-ing rather than be promised. | Emulation of those instructions and components. | justified (tier 4, absent beyond XCR0 `0x3`) |
| 13 | **n/a** (not a feature) | **Leaf `0CH`** (reserved) and out-of-range leaves | `hw/cpuid/Cpuid.c` | Intel leaves above the host's max echo the highest leaf's data; the handler answers zero so the OS sees "absent", not garbage.  Not a hardware feature. | n/a | justified |
| 14 | **1** (published; test-only toggle) | **SSE4.1**, `01H:ECX[19]` | `hw/cpuid/Cpuid.c` via `PcdSse42HvHideSse41` | **Not a policy hide**: a diagnostic A/B (SSE4.2 without SSE4.1).  Default `FALSE`, and every build script forces `FALSE`. | Already exposed in every shipped build. | n/a (test-only) |
| 15 | **4** | **V_NMI / AVIC** | `hw/svm/Svm.h`, `docs/SVM_ICR_NMI.md` | **Not a hide**: K8/K10 have neither AVIC nor `V_NMI`, so there is nothing to hide or expose. | A CPU/board that implements them and a backend that virtualizes them. | absent on the target (tier 4) |
| 16 | **n/a** (not a hardware feature) | hypervisor leaf `0x40000001` feature word = 0 | `hw/cpuid/Cpuid.c` | **Not a hide of hardware**: the driver has no paravirtual interface, and claiming one would send the guest down a path that does not exist. | Implementing a PV interface. | n/a (honesty) |

### `#UD` is not a forward-compatibility contract

The tier-2 hides have a consequence worth stating plainly: AES-NI,
PCLMULQDQ, MOVBE and RDRAND execute through the emulator even though their
CPUID bits are clear, so a byte sequence that raised `#UD` on a real Penryn can
execute.  That is not a
correctness deviation, and the reason is architectural: **`#UD` on an
unimplemented opcode is not a contract**.  CPUs evolve by adding instructions
that were undefined, so no OS or application may rely on a particular
encoding remaining invalid - software that wants a feature must test the CPUID
bit first, and well-behaved software therefore never executes the hidden
instruction at all.  Emulating it is inside the set of behaviours a newer CPU of
the same family could produce, which is architecturally acceptable.

What *would* be a deviation is different: **changing the behaviour of a
documented instruction, or returning a wrong result from one**.  That is a
correctness bug, not a disclosure choice, and it is what the KAT battery exists
to catch.  Providing a defined behaviour for an encoding the target silicon did
not implement - behind a CPUID bit that says the feature is absent - is not that
bug.

### Does any tier-2 feature lack KAT coverage?

No tier-2 **feature** does.  Each has a boot KAT registered in the battery that
prints `269 passed, 0 failed` (static floor 265 `KAT_PASS` sites), and
registration is enforced by
`tools/kat_registration.py` (a defined-but-uncalled test would report green
forever): `KatAesenc`, `KatAesenclast`, `KatAesdec`, `KatAesdeclast`,
`KatAesimc`, `KatAeskeygenassist` and `KatAeskeygenassistExpand` (AES-NI); five
`KatPclmulqdq_*` vectors (PCLMULQDQ); `KatMovbe_load32`/`KatMovbe_store32` plus
`KatMovbeWidths` (the `MOVBE_LOAD16`/`_STORE16`/`_LOAD64`/`_STORE64` forms);
`KatRdrand` (RDRAND).  The former "gap to review" was a missing
**rationale**, not missing coverage - and the rationale was already recorded
outside the hide table, in [`docs/wiki/Limitations.md`](wiki/Limitations.md) §3:
"emulated but **not advertised** - a safety net for software that skips CPUID".

No **form-level** hole remains either.  The v61 audit found **41** missing
form-level vectors (MOVBE's 16/64-bit forms, RDRAND's and RDSEED's 16/64-bit
destinations, CRC32's REX.W/memory forms, the AES and `PCLMULQDQ` `m128` forms,
the SSE4.1 memory forms, `XSAVEOPT`, and the Mod=3 fault encodings); all 41 are
closed and pinned by `hw/emu/EmulatorKATForms.h` (124 manifest rows, 75 audited forms),
and made structural by two checks: `KatFormCoverage()` fails the boot battery
if any manifest label did not pass, and `tools/kat_form_coverage.py` fails the
`verify` gate if a handler's opcode or operand form has no registered vector
(see [`docs/V61_KAT_FORM_COVERAGE.md`](V61_KAT_FORM_COVERAGE.md) §2-§3).

## 1. By platform

| Platform | Shipping | Emulation-proven | Unproven on hardware |
|---|---|---|---|
| **Intel VT-x** (Core 2, 45/65 nm; NetBurst admitted by the gate) | **Yes.** `prod`/`lin`/`diag`/`x2`/`s3test` profiles build the VMX backend; the release image boots it through DUET on a legacy BIOS and through OVMF on UEFI. | **Yes.** Driver entry, KAT `269/0`, deferred `VMLAUNCH` inside `ExitBootServices`, guest CPUID vendor leaf, Linux 6.10 to `/init`, WinPE 25H2 console (OVMF), GPT/ESP install/repair/uninstall, Merom model with every emulated instruction trapped, and the **complete 2-vCPU S3 cycle on both resume mechanisms** (legacy FACS wake chain and PI boot-script dispatch: the SLP_EN exit is not resumed, VMX is rebuilt, every AP re-parks, the guest is entered at its own waking vector under VMX), **three suspend/resume cycles per arm** (the synthetic legacy + PI arms and the Linux PI arm).  Evidence: [`README.md` §8](../README.md#8-project-status), [`docs/CI.md`](CI.md), [`docs/S3_VTX_AP_RESUME.md`](S3_VTX_AP_RESUME.md). | **Partly.** The board **has** run the driver and the VT-x path (`docs/V60_KAT_XSAVE_LEGACY_FDP.md`; "the board-proven VT-x path" in `docs/logs/README.md`), and the board reached Windows' boot logo and then hung - undiagnosed, board-observed (†), no capture.  No completed OS boot.  The older high-water mark, DUET's `WELCOME TO EFI WORLD!`, and the PCI-VGA thunk candidate for the black screen are in [`README.md` §8](../README.md#8-project-status).  S3 on the board, ACPI-NVS restoration and a real OS's wake trampoline are unproven. |
| **AMD-V / SVM** (K8 rev F, K10) | **Bochs-only, and runtime-selected.**  One image carries both back-ends (the AMD-V back-end is compiled in unconditionally; no supported build omits it); the CPU gate selects SVM on an AuthenticAMD CPU with usable AMD-V and installs it (Bochs-proven: install, AP park, `VV` cascade, deferred `VMRUN`).  **No AMD board has run it**, so this is not a hardware-support claim, and the Intel path is unaffected (the gate never selects SVM on GenuineIntel). | **Yes, in Bochs.** Phases 1-5b and the OS-AP round ran on the K8/K10 models: minimal `VMRUN`, M2 POPCNT+CRC32 on 1 and 2 CPUs, M3a guest page-table resolution, `EVENTINJ`, the 100/100 length decoder, M3b CR intercepts and the `CR0.PG` illusion, the MSR/I/O permission maps, the deferred launch and the **M3 payload marker on 1 and 2 CPUs** (`launch exits=809 (9/796/4)` and `=1171 (20/1142/9)`), `MpInitChangeApLoopCallback() done!` on 2 CPUs.  The launch VMCB intercepts `#UD` (`BIT6`), so the M2 emulation path applies to the launch guest: the guest-side proof reads `enabled=1 of 2` MADT entries, sees `CPUID.1H:ECX[20]=0` and still gets `popcnt(0x12345678)=13` / `crc32c(0x9ABCDEF0,0x11223344)=0x92A950E4` from the emulator, then prints `AP proof PASS`.   The VT-x 2-CPU arm completes too (`why=ebs total=155`, `MpInitChangeApLoopCallback() done!`, marker).  The BSP-GIF gap is closed with the invariant **GIF=1 whenever firmware runs**.  Evidence: [`docs/SVM_DESIGN.md`](SVM_DESIGN.md) §15.12-§16.5, [`docs/logs/svm-k8-osap-*.txt`](logs/). | **Yes.** No K8/K10 board has run it.  In Bochs the required `boot-linux-amd` / `boot-linux-amd-s3` arms boot a real 2-CPU Linux guest and complete an S3 cycle (`docs/SVM_AP_START.md`); the required WinPE S3 / AMD-V cell passes all five stages (2-CPU WinPE, console, marker, `NPROC=2`, the guest's own S3 ladder journal); the WinPE S3 / VT-x cell does too.  Still unproven: **any board result**; a Windows S3 sleep/restore on silicon (the flat WinPE AMD-V cell completes it in Bochs, `docs/WINPE_VGPU_S3.md` §3.21-§3.22); a fourth suspend/resume cycle (three cycles are proved in Bochs for all four cells); NMI/SMI delivery beyond the measured timer path; the VT-x LAPIC-base assumption (`0xFEE00000`, not relocated).  The launch advertises only the CPUs it pre-staged (`guest_visible_cpus <= virtualized_cpus`, refused if unprovable) and starts each parked AP as a `VMRUN` guest at the OS's own SIPI vector. |

## 2. By component

| Component | Shipping | Emulation-proven (evidence) | Unproven on hardware |
|---|---|---|---|
| **Instruction emulator** (SSE4.1, SSE4.2, POPCNT, XSAVE/OSXSAVE) | **Yes.** The reason the product exists; compiled into every driver profile. | **Yes.** Boot KAT `269 passed, 0 failed` (static floor 265); every emulated operand form in `hw/emu/EmulatorKATForms.h` has a passing vector on Penryn and on the Merom model; 1,048 SSE4.1 oracle rows, 1,049 PCMPxSTRx rows and the 17-row POPCNT table replayed before `VMXON`; guest self-test `15 passed, 0 failed` in VMX non-root; POPCNT/CRC32 through the SVM path in Bochs.  Evidence: [`docs/CI.md`](CI.md), [Emulated instructions](wiki/Emulated-instructions.md). | **Partly.** The KAT itself has run on the board and caught an invalid vector (`XSAVE_LEGACY_FDP`, `docs/V60_KAT_XSAVE_LEGACY_FDP.md`).  Whether the guest path serviced instructions on silicon is board-observed only through the board's boot-logo result (†); it is not independently captured.  The answers are oracle-pinned, not board-pinned. |
| **Installer** (`A` on the boot menu) | **Yes.** `hw/install` is compiled into the boot manager and writes the GPT/ESP chain. | **Yes for the engine and the FAT16 refusal; the operator screen is a local Bochs rig.**  The required `bootmenu-gpt` arms call `InstallScan()/InstallApply()/InstallVerifyOnly()/InstallUninstall()` from test-only `-DSSE42HV_BOOTMENU_INSTALL_AUTOTEST` builds: install to a zero-stage-1 GPT disk, structural read-back, boot from the installed disk with no stick, repair is a no-op, uninstall restores the code area, FAT16 refused.  The `[A]` key loop itself - `[I]` plus typed `INSTALL`, `[V]`, `[U]` plus typed `UNINSTALL`, and a wrong-word refusal - is driven by `tools/install_operator_rig.py` on the **shipped** menu with Bochs key injection, asserting the resulting disk bytes (`docs/logs/install-operator-rig.txt`; `docs/FEATURE_COVERAGE.md` B10).  **Not measured:** a 4K-native disk, because the emulated ATA disk is 512-byte (this needs a 4K `BlockIo` fixture or a Bochs disk model), and the BitLocker/hybrid/foreign-MBR refusals, which are read-only scan paths that a `mkgptdisk.py` flag plus one `bootmenu-gpt` assertion could close cheaply (`hw/install/README.md`, "What is measured, and what is not").  Evidence: [`hw/install/README.md`](../hw/install/README.md), [`docs/CI.md`](CI.md). | **Yes.** No real Windows-created ESP has been installed to; no board has run it. |
| **Boot menu** (`Sse42HvBootMenu.efi`) | **Yes.** `\EFI\BOOT\BOOTX64.EFI` in the release image. | **Yes.** Driver-first fail-closed, `DRIVER FAILED` path, volume/entry table, deep rescan (`ConnectAllDrivers()` + `RemountVolumes()`), `[O]`/`[Y]` hypervisor-bypass override, `[V]` VT-enable screen, configuration round trip.  Evidence: [`hw/release/bootmenu/Sse42HvBootMenu.c`](../hw/release/bootmenu/Sse42HvBootMenu.c), [`docs/CI.md`](CI.md). | **Partly.** The menu has run on the board: the reported screen is analysed in [`docs/INT13_BOARD_PROBE.md`](INT13_BOARD_PROBE.md), and the PCI/USB frame was photographed ([`docs/PCI_USB_ENUMERATION.md`](PCI_USB_ENUMERATION.md)).  The board's own IGD VGA BIOS return is unobserved. |
| **VT-enable flow** (`[V]`, then `[Y]`) | **Yes.** In the boot manager; the only writer is behind `[Y]`. | **Yes.** CI job `enable-virtualization flow - offer, write, cold reset, next-boot report` passed all 8 arms: offer, one-bit + checksum write, read-back, cold reset, `reverted` report, second-process `took effect` report, checksum-mismatch refusal, `ALREADY_ATTEMPTED`, decline, TOCTOU refusal and failed-read-back restore, all with zero writes on the refusal arms.  Local byte evidence is [`docs/logs/vtx-enable-bochs-local.txt`](logs/vtx-enable-bochs-local.txt). | **Yes.** No board has been written.  The offer is best-effort by design and the firmware may revert it; no CMOS byte and no `rdmsr(0x3A)` has been observed on hardware. |
| **BIOS ROM analyser** (`hw/bios/vtx_rom_analyse.c`) | **Yes.** Compiled into the boot manager for the `[V]` flow; read-only. | **Yes.** **Four firmware families** (analysis version 5): **AMI AMIBIOS8** (setup token → MSR-`0x3A` writer), **Award 6.00PG item record** (the 25-byte record in the F-segment), **Award record-offset route** (`_ITEM.BIN`/`_EN_CODE.BIN` and the embedded page table, from the image alone) and **Phoenix/TrustedCore** (the WinPhlash `.WPH` image, BCP module chain, LZINT and the `TEMPLAT`/`STRINGS` setup item).  Intel corpus: 1287 in-scope legacy images / 1288 cores, 10 vendors: **1228 images (1229 cores, 95.4%) answer** with a derived CMOS bank/index/bit/mask and checksum status; **59 refuse** for six named reasons (13 evidenced true negatives, 2 defective ORIG images, 44 named gaps); AMI 740/740 checksum-covered, Award 399 covered and 90 checksum-free; 11 hidden-item images classified as `hidden`, not absent.  The K8/K10 batch answers **33 of 34** AMD ROMs.  **TrustedCore is implemented and refuses with evidence; it does not derive a bit.**  On the three HP `sp48125` images (34 decoded modules each, 21 LZINT) the real `Virtualization Technology` item (Phoenix `TEMPLAT` 20-byte chain, token `0x0120`, title via `STRPACK-BIOS`) is followed to its consumer, which writes MSR **`0xC0011000`** bit 12 (the K7-era microcode-control MSR), not `VM_CR` (`0xC0010114`): neither `mov ecx,0xC0010114` nor the immediate `14 01 01 C0` occurs in the 34 modules or in the raw 1 MiB.  The result is **`REFUSED_TC_GATE_NOT_VM_CR`**, detail `token 0x0120 -> MSR 0xC0011000, not VM_CR 0xC0010114`, so the "HP locks AMD-V with `SVMDIS\|LOCK`" statement is **not supported by these images** and no bit is guessed.  Evidence: [`docs/VTX_ROM_CORPUS_VALIDATION.md`](VTX_ROM_CORPUS_VALIDATION.md) §13-§15, [`docs/TRUSTEDCORE_VTX_ANALYSIS.md`](TRUSTEDCORE_VTX_ANALYSIS.md), [`docs/AMD_SVM_K8K10_BATCH_2026.md`](AMD_SVM_K8K10_BATCH_2026.md) §0.1. | **Yes.** The derived bit has never been compared with a live setup menu; no ROM here is vendor firmware on the board under test.  The refusal reasons are proved from the images, not from a board. |
| **SPI flash reader** (`VtxReadRom()`, rungs 0-3) | **Yes.** Compiled into the boot manager with `VTX_ROM_READ_ENABLE`; read-only. | **Yes.** Rung 0 alias parser; rung 1 ICH7, rung 2 AMD SB, rung 3 nVidia MCP each executed in Bochs with the **unmodified** reader; each 1 MiB dump is byte-identical to its synthetic flash (`sha256 41fc069c...fdddf`), and a deliberate program opcode is refused.  Evidence: [`docs/SPI_ROM_BACKENDS.md`](SPI_ROM_BACKENDS.md) §5, [`hw/bochs/README.md`](../hw/bochs/README.md) §0009-0010. | **Yes.** No real ICH7/SB/MCP silicon has been read; the register facts are from flashrom/coreboot and are marked `[unverified]` on any particular board. |
| **Release image** (`Sse42Hv_BootUSB.img`) | **Yes.** Published by `release.yml` from a green `master`, as `.img` and compressed. | **Yes.** Built from the commit, structurally verified by `verify_bootusb.py`, and booted in Bochs/SeaBIOS as OHCI USB mass storage and as ATA before publication. | **Yes.** No physical stick has been written or booted by this project's CI; a user's DD write is not a project measurement. |

## 3. The numbers, and where each one was measured

* **Intel corpus:** 1287 images / 1288 cores from 10 vendors; 1228 images
  (1229 cores, 95.4%) answer; 59 refuse (13 true negatives, 2 defective ORIG
  images, 44 named gaps, 28 of them one conservative AMI width gate).  Source:
  [`docs/VTX_ROM_CORPUS_VALIDATION.md`](VTX_ROM_CORPUS_VALIDATION.md) §13.
* **Hidden item:** the 11 MSI `NO_ITEM_STRING` images are reclassified
  `Presence=hidden` in round 9; the verdict is unchanged.  Source: same file
  §14.4.
* **Award/Dell/Gigabyte:** Dell `0x44` bit 4, Gigabyte `0x1B` bit 2, derived
  from the ROM alone (the F-segment dump is preferred when supplied).  Source:
  [`docs/VTX_ROM_ANALYSER.md`](VTX_ROM_ANALYSER.md) §5.
* **AMD K8/K10 batch:** 33 packages / 34 ROMs; **33 answer**, 1 is a true
  absence (ALiveNF6G-DVI 1.40 has neither title nor CPUID test); the 17
  Gigabyte images moved from a coverage refusal to `REFUSED_AMD_GATE_SHAPE` (no
  bit claimed).  Source:
  [`docs/AMD_SVM_K8K10_BATCH_2026.md`](AMD_SVM_K8K10_BATCH_2026.md) §0.1/§9.5.
* **The four ASUS AMD images:** M2A-VM 5001/2302, M3A32-MVP Deluxe and
  Crosshair 1207 answer; Crosshair 1103 refuses `AMD_NO_SVM_CPUID`; the three
  HP WPH images refuse `REFUSED_TC_GATE_NOT_VM_CR`, not `UNKNOWN_CORE` (see the
  next bullet).  Source:
  [`docs/AMD_SVM_ROM_ANALYSIS.md`](AMD_SVM_ROM_ANALYSIS.md) §4/§8.
* **Phoenix/TrustedCore, the fourth family:** implemented as
  `VTX_CORE_PHOENIX_TRUSTEDCORE` (analysis version 5) and **refused with
  evidence, not answered**.  The `.WPH` is a 1 MiB PhoenixBIOS 4.0 Release 6.1
  image plus the WinPhlash flasher; its BCP chain decodes to **34 modules (21
  LZINT)** on each measured build.  Its real `Virtualization Technology` item
  (Phoenix `TEMPLAT` 20-byte chain, token `0x0120`, title through
  `STRPACK-BIOS`) is consumed by code that writes **MSR `0xC0011000` bit 12**,
  and **no `VM_CR` (`0xC0010114`) write exists** in the decoded modules or the
  raw 1 MiB.  The answer is therefore `REFUSED_TC_GATE_NOT_VM_CR`, detail
  `token 0x0120 -> MSR 0xC0011000, not VM_CR 0xC0010114`: the claim that
  HP locks AMD-V with `SVMDIS|LOCK` is **not supported by these images**.
  **Residual:** the TrustedCore token→CMOS map is not decoded, so a TrustedCore
  image that *did* write `VM_CR` would stop at
  `REFUSED_TC_TOKEN_UNRESOLVED`, not answer; that is the named open gap.
  Source: [`docs/TRUSTEDCORE_VTX_ANALYSIS.md`](TRUSTEDCORE_VTX_ANALYSIS.md)
  §6/§7.1/§10.
* **VT-enable flow:** the synthetic AMI fixture derives extended `0x2A` bit 7
  mask `0x80`; the plan writes `0xAA 0x00->0x80` and the covered checksum
  `0x3F 0x53->0xD3`, reads back, cold-resets, and reports `reverted` in the same
  process or `took effect` in a second process seeded with the persisted NVRAM.
  Refusal arms leave bytes `0x10..0xFF` identical.  Source:
  [`docs/VTX_ENABLE_FLOW.md`](VTX_ENABLE_FLOW.md) §4,
  [`docs/logs/vtx-enable-bochs-local.txt`](logs/vtx-enable-bochs-local.txt).
* **SPI:** all three controllers return the 1 MiB synthetic flash byte for
  byte; the dumps and the flash share
  `sha256 41fc069c235ce57e0a0db6b6d20a81d828adb5e25baecaf65060015541defddf`.
  Source: [`docs/SPI_ROM_BACKENDS.md`](SPI_ROM_BACKENDS.md) §5.
* **The `usbswap` race:** when the debugger stops the guest during a USB read,
  the deep-rescan arm can see
  `usbswap: ohci port 1: a bulk transfer is in flight`.  Bochs patch 0014
  (`hw/bochs/patches/0014`) makes the command queue the request instead of
  failing, and the arm retries after the guest finishes its scan; the bounded
  retry and each result are recorded in `RESULT_swap-forward.json` /
  `RESULT_swap-reverse.json` from the `rig` `bootmenu-gpt` job.  The
  deep-rescan step is green (step 8).
* **SVM (phase 5b + OS-AP):** the deferred launch reaches the payload marker on
  **1 CPU** (`launch exits=809 = 9 cpuid + 796 io + 4 msr`) and on **2 CPUs**
  (`launch exits=1171 = 20/1142/9`).  The CPUID and MSR counts are unchanged;
  the I/O delta from the 810/1164 counts is boot timing from the
  pre-`VMRUN` work (the MADT walk and its log lines) and the deliberately
  changed guest-visible platform, not a changed guest path.  Per §15.12.5 and
  §16.5.1, a future change that wants 810/1164 back must **bisect the pre-`VMRUN`
  timing, not revert the pin**.  Marker, `MpInitChangeApLoopCallback() done!`
  and `M2: PASS on 2 CPU(s)` hold at 809/1171.
* **`guest_visible_cpus <= virtualized_cpus` is the invariant; the 2-CPU OS-AP
  path raises the right-hand side.**  The launch advertises exactly the
  CPUs it pre-staged (the BSP and every parked AP; the MADT rewrite enables
  them and disables anything else, repairing the checksum), and the OS's own
  INIT-SIPI-SIPI starts each parked AP as a `VMRUN` guest at the OS's vector;
  a machine where the AP path cannot be armed falls back to the one-CPU pin.
  The required `boot-linux-amd` arm measures the OS-started AP and 2 CPUs
  online (`docs/SVM_AP_START.md`); the required `boot-linux-amd-s3` arm
  re-parks the AP and brings it back after resume.  With `BIT6` on the launch
  VMCB the M2 path applies to the launched guest, which is what makes the
  emulation the product exists for actually active on the OS-facing CPU.
* **What is still inferred/untested:** a production OS that ignores the MADT
  and starts CPUs outside the pre-staged set (the launch refuses that machine
  by its invariant), a Windows S3 sleep/restore on **silicon** (the flat WinPE
  `winpe off` cells complete it in Bochs on both back-ends; the
  ramdisk WinPE cells only reach the ladder), a fourth suspend/resume cycle
  (three cycles are proved in Bochs for all four cells), and any board
  result.  The guest-side proof
  is the real Linux guest
  (`boot-linux-amd`), not only the synthetic launcher.
* The VT-x control arm completes on 2 CPUs too (`why=ebs total=155 (128/27)`,
  marker).  The 864 -> 810 count difference is a **harness** property (the same image with
  and without the BSP GIF re-arm), and 48 of the 54 removed exits are 44 + 4
  single-byte LSR polls, not eight six-read iterations.  Source:
  [`docs/SVM_DESIGN.md`](SVM_DESIGN.md) §15.12-§16.5.
* **The gates:** the release gate requires **four** green per-push gates for the
  same commit - `verify`, `build`, `rig` and `winpe` (`docs/CI.md`, "The
  four-gate release").  Still `continue-on-error`: the boot-menu Linux arm.
  The Linux x2APIC and x2APIC+S3 arms are gating.  Source: `.github/workflows/`,
  `docs/CI.md`.

## 4. What "emulation-proven" does not mean

It does not mean the board behaves the same way.  The differences that remain
are named per component: real ICH7/SB/MCP register corners and ROM Armor on the
SPI path; the board's own NVRAM accepting or reverting the bit; the board's IGD
VGA BIOS return; the K8/K10 Kit CPU actually having SVM enabled; and the
firmware's USB stack seeing the same disk the BIOS handed to DUET.  Each is the
experiment of the first board session, not a hidden assumption.

The same applies in the other direction: **board-observed (†) is not
board-verified.**  An observation with no committed capture is a lead, and it is
marked so that "it once worked on my desk" cannot become a support claim in the
next round of edits.

## 5. Read next

* [Project status](../README.md#8-project-status) - the authoritative
  "verified / not verified" tables, and the two-track status.
* [The design contract](../README.md#the-design-contract-add-preserve-hide) -
  the same three tiers and the same four-state CPUID taxonomy, in the front
  page's words.
* [The VT-x ROM analyser](VTX_ROM_ANALYSER.md) -the derivation and every
  refusal.
* [Phoenix/TrustedCore: the fourth core](TRUSTEDCORE_VTX_ANALYSIS.md) - what the
  HP images decode to, why the answer is a refusal, and the open token→CMOS gap.
* [The corpus validation](VTX_ROM_CORPUS_VALIDATION.md) - the 1287-image run
  and its limits.
* [The enable-virtualization flow](VTX_ENABLE_FLOW.md) - the decision, the
  write, the reset and the report.
* [The SPI read backends](SPI_ROM_BACKENDS.md) - rungs 0-3 and what the Bochs
  models do not prove.
* [AMD-V (SVM): the second backend](SVM_DESIGN.md) - what ships, what is
  reused, and what is proved only in Bochs.
* [Limitations](wiki/Limitations.md) - the honest list.

## History (dated records)

These are the dated refresh notes that produced the current state
above; they are kept because they name the runs and fixes that the
body now states as fact.

### 2026-12-10 / 2026-12-11

It was refreshed on 2026-12-10 after the SVM OS-AP merge: the launch VMCB
intercepts `#UD`, so the emulator is active on the OS-facing CPU; the
guest-visible CPU set is pinned to the CPUs this backend virtualizes (one BSP
in that round; the 2-CPU OS-AP path followed on 2026-12-13); and the phase-5b
harness fingerprints moved from 810/1164 to 809/1171 (I/O only, boot timing -
§16.5.1 of the design).  The phase-5b material (the general GIF re-arm, the
864 -> 810 fix and the VT-x APIC-identity fix) is unchanged; the
Phoenix/TrustedCore material remains at analysis version 5 (`15c523a`) and the
date of the last release it names.  Refreshed again on 2026-12-11: the design
contract, the two-track status and the hide table were added, the hides were
classified by the four-state taxonomy (publish / hide-for-performance /
hide-for-conflict / absent), and the board results that exist are labelled as
such instead of being folded into the emulation evidence.

### 2026-12-16

**Refreshed 2026-12-16.**  The AMD-V rows now record the required real-OS arms:
`boot-linux-amd` boots Linux 6.10.14 under SVM to `/init` with 2 CPUs (the OS
starts its own AP), and `boot-linux-amd-s3` completes the full S3 cycle; the
two WinPE S3 cells (VT-x and AMD-V) are required and gate the guest's own
S3-ladder journal, but WinPE still refuses to sleep.  The WinPE AMD-V cell's
first defect - the identity-map PDPT window (`docs/SVM_IDENTITY_MAP_PDPT.md`) -
is fixed in the worktree with its CI run pending.  **No row is upgraded to
board evidence: there is still no AMD machine.**  Sentences from the 2026-12-10
text that said "no OS has booted under SVM", "the guest-side proof is a
synthetic launcher", "the guest now sees one CPU" or "the AMD profile arm is
not part of the release gate" are superseded by these rows and by
[`docs/CI.md`](CI.md).

### 2026-12-18

**Refreshed 2026-12-18: the four-cell S3 matrix is green.**  The image copy is
now made once at the first instruction of the driver entry and the driver runs
from it (commits `13339be`, `adcf029`; `docs/wiki/Architecture.md` §4); the
late-copy fallback is gone.  WinPE run **50361762297** (`8c1df88`, 2026-12-18)
passes **both** WinPE cells' five stages: VT-x (KAT 269/265, `NPROC=2`, console
screen 49.9% desktop / 42.1% console client / 1.38% text / 95 text rows, marker
`...-VTX2-7988-14737`) and AMD-V (`NPROC=2`, the same screen geometry, marker
`...-AMD2-11247-26510`, `[AP-PARKED]` + `[AP-START]`, the guest's S3 ladder
journal - five markers then; nine for three cycles since 2026-12-21).  The
AMD-V cell was red at its first post-launch `POPCNT` `#UD`
until the paging-provider fix (`0bd941f`: the guest's first instruction was the
continuation of `SvmDeferredLaunch`, which called `SvmPagingStateProviderOff()`
in guest mode) and then at `NMI_HARDWARE_FAILURE` until the NMI-doorbell
intercept fix (`8c1df88`: the intercept now stays armed for the guest's life);
the Linux S3 cells are green in the same commit's rig run **50361762326**.
The WinPE VT-x cell also has a measured layout boundary: a WinPE-arm driver
image with `SizeOfImage` `0x127000` fails stage 4, while `<= 0x126000` passes
(`docs/CI.md`); the current image is `0x126000` (`.text` `0x569a8`).
**No row is upgraded to board evidence: there is still no AMD machine.**

### 2026-12-20

**Refreshed 2026-12-20: S3 now works in WinPE, on both back-ends.**  The flat
(non-ramdisk, `winpe off` + offline `Control\MiniNT`) 2-CPU WinPE cells complete
the full `SetSuspendState` -> `SLP_EN` -> platform reset -> hypervisor re-arm ->
guest resume cycle and their asserts are **required** in `winpe.yml`:
`assertion_flat.txt` (VT-x, `23d23d4`) and `assertion_flatamd.txt` (AMD-V,
`10b8e22`, winpe run 50643103693) both report `WINPE ASSERTION: PASS`.  The AMD-V leg needed two
post-wake fixes: the wake VMCB's zero `CS.selector` (`d24a76c`; the OS
trampoline derives DS from CS before its `LGDT`, so a zero selector read the
IVT and left GDTR 0x0/0x0) and the host NMI gate on resume (`10b8e22`; the
first required run, `43c46a1`, resumed the guest and then host-triple-faulted
in the AP's NMI doorbell because `mSvmHostNmiReady` survived S3 while the live
IDTR was the wake stub's 0/0xFFFF; `docs/WINPE_VGPU_S3.md` §3.21); the FACS publish now writes the
stub only in FACS+0x0C and zeroes `X_FWV` (`36bd96b`), so OVMF takes the 16-bit
transfer.  The ramdisk WinPE cells remain required ladder/device cells.  **No
row is upgraded to board evidence: there is still no AMD machine.**

### 2026-12-21

### Provenance moved out of the body

* Three suspend/resume cycles per arm: the `rig` run **50714417895** (`fd88f7d`) covers the synthetic VT-x legacy-FACS and PI boot-script arms and the Linux VT-x / AMD-V PI arms (`S3-CYCLES-OK cycles=3`); the `winpe` run **50714417951** (`fd88f7d`) covers all four WinPE cells.
* PCID and TSC_DEADLINE were withdrawn (masked) on 2026-12-11 rather than left advertised-but-unhonoured; the PCID, TSC_DEADLINE, AES-NI/PCLMULQDQ and MOVBE hide rows were recorded in `hw/cpuid/Cpuid.c` on 2026-12-11, and the tier-2 rationale on that date.
* The guest CPUID word is logged through `CpuidLogGuestLeaf1()` in `hw/cpuid/Cpuid.c` (commits `d0509aa`, `4667135`).
* The board's `CPUID.1:ECX` word was recorded at commit `87c664b` (`hw/release/bootmenu/Sse42HvBootMenu.c`).
* The no-media `BlockSize=0` bug that the native-USB `[U]` path exposed was fixed in commit `2a56b09`; the board re-test after the fix mounted the WinPE 25H2 stick and listed its two bootable entries.
* The VT-enable flow CI job passed all 8 arms at run **48290850820** (job `148278215299`, commit `240d005`).
* The `usbswap` race used to fail the deep-rescan arm with `usbswap: ohci port 1: a bulk transfer is in flight` when the debugger stopped the guest during a USB read (reproduced on the rerun of `240d005`, `rig` run `48290850820`); Bochs patch 0014 queues the request instead of failing.  The deep-rescan step was green at commit `071d015` (`rig` run `48311132498`, step 8).
* The flat `winpe off` cells complete the S3 cycle in Bochs on both back-ends as of `10b8e22`.
* The invalid `XSAVE_LEGACY_FDP` vector was fixed and replayed on another Intel part.
* An earlier "HP locks AMD-V with `SVMDIS|LOCK`" claim (from external research) is not supported by these images.

---

*Sources:* [`README.md` §8](../README.md#8-project-status),
[`docs/CI.md`](CI.md), [`docs/VTX_ROM_CORPUS_VALIDATION.md`](VTX_ROM_CORPUS_VALIDATION.md),
[`docs/VTX_ROM_ANALYSER.md`](VTX_ROM_ANALYSER.md),
[`docs/TRUSTEDCORE_VTX_ANALYSIS.md`](TRUSTEDCORE_VTX_ANALYSIS.md),
[`docs/VTX_ENABLE_FLOW.md`](VTX_ENABLE_FLOW.md),
[`docs/AMD_SVM_ROM_ANALYSIS.md`](AMD_SVM_ROM_ANALYSIS.md),
[`docs/AMD_SVM_K8K10_BATCH_2026.md`](AMD_SVM_K8K10_BATCH_2026.md),
[`docs/SPI_ROM_BACKENDS.md`](SPI_ROM_BACKENDS.md),
[`docs/SVM_DESIGN.md`](SVM_DESIGN.md).


## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-23 | docs/board-memtest-note | A UEFI memtest86 stick booted through the menu with the hypervisor active; whether it calls `ExitBootServices` is not recorded. |
| 2026-12-23 | docs/board-native-usb-result | Native USB board re-test: `[U]` mounts the stick, a WinPE 25H2 stick swapped in lists its two bootable entries; the selected entry reaches the Windows logo and hangs. |
| 2026-12-22 | rig/x2apic-linux-s3 | x2APIC Linux arm fixed (guest MADT entry offset 44) and promoted to required; new required x2APIC+S3 Linux arm; docs updated. |
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11: consolidated the four stacked "Refreshed" blocks into one current-state opening; moved the dated refresh notes to the History section above. |
| 2026-12-21 | `c88ea48` | docs: three suspend/resume cycles in every S3 test - all four cells green on fd88f7d |
| 2026-12-20 | `91440b3` | docs: flat WinPE AMD-V S3 passes on 10b8e22 - wake selector + host NMI gate on resume |
| 2026-12-20 | `43c46a1` | winpe: require the flat S3 cells; assert the flat AMD-V cell in SVM mode |
| 2026-12-18 | `bf7baf8` | docs: the four-cell S3 matrix is green on 8c1df88; record the two AMD-V fixes |
| 2026-12-16 | `06430c3` | docs: record the first gated WinPE S3 / AMD-V run (49913034330): 3 green / 1 red |
| 2026-12-16 | `dc623d3` | svm: map the PDPT entry for the block's 1-GiB window; gate SHUTDOWN on its exit code; promote WinPE S3 / AMD-V to a required CI cell |
| 2026-12-12 | `3a757f0` | build: move the guest/platform/gfx modules into hw/ (source-tree step 4/4) |
| 2026-12-12 | `a4a850b` | build: move CPUID/APIC and ACPI/S3 into hw/cpuid/ and hw/s3/ (source-tree step 3/4) |
| 2026-12-12 | `81c8884` | build: move the instruction emulator into hw/emu/ (source-tree step 2/4) |
| 2026-12-12 | `c162994` | S3: park the firmware's relocated AP at its halt so the PI resume's AP survives |
| 2026-12-12 | `d301372` | docs(s3): record why the PI AP-SIPI window cannot work, and two audit limitations |
| 2026-12-12 | `ec1b9bc` | S3: run OVMF's 16-bit FACS transfer in a ring-0 real-mode view |
| 2026-12-12 | `c1899dc` | docs: close the matrix contradictions; add the installer operator rig |
| 2026-12-12 | `7dfb2b1` | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-12 | `7b01247` | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-12 | `4d49bc6` | docs: correct the four claims the KAT and S3 branches superseded |
| 2026-12-12 | `3f70745` | one image, both back-ends: runtime CPUID selection, refused per vendor |
| 2026-12-12 | `9d0e840` | ﻿kat: one vector per emulated form, and the #UD/#GP class XSAVE got wrong |
| 2026-12-11 | `8f9a9d9` | s3(vtx): prove both VT-x resume branches in Bochs and gate S3 on it |
| 2026-12-11 | `1448e04` | docs: the tier-2 rationale is arithmetic, and #UD is not a contract |
| 2026-12-11 | `9ef195d` | docs: record why the four performance hides are hidden |
| 2026-12-11 | `a23fadc` | docs: the goal as a three-tier contract, the two tracks, and the hides |
| 2026-12-10 | `493c08e` | docs: state the launch #UD fix, the OS-AP CPU pin, and the moved fingerprints |
| 2026-12-10 | `1debd79` | docs(svm): record the post-merge 1164 fingerprint, its bisected cause and the SVM limits |
| 2026-12-09 | `ffa4d29` | docs: the fourth firmware family, the HP correction, and the 15-patch wiki |
| 2026-12-09 | `243ddec` | docs: record the measured CI result and correct the Linux arm status |
| 2026-12-09 | `071d015` | fix(ci,docs): usbswap idle queue, wiki republish, capabilities refresh |
