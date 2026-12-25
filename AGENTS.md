# AGENTS.md

Working notes for an AI agent in this repository. Read this file, then
`docs/CAPABILITIES.md`, before your first commit. Five minutes here is cheaper
than a lost round.

## Pre-flight

1. `git fetch` first. A checkout here is routinely behind `origin/master`; the
   task's starting commit is what `origin/master` is *after* the fetch.
2. `git worktree list` and `git branch -a`. A path may already belong to another
   task; never reuse, clean or remove a worktree you did not create.
3. Decide which backend the machine that produced your symptom runs (§2). Most
   wasted rounds are attribution errors, not code errors.
4. `README.md` §8 ("Project status") and `docs/CAPABILITIES.md` are the current
   state. Older `docs/V*.md`, `docs/SVM_*.md` and `hw/docs/project/*.md` are
   history or design rationale, not status.

## 1. What this is

- A boot manager (`hw/release/bootmenu/`) and one X64 UEFI DXE driver
  (`Sse42HvDxe.inf`, entry `Sse42HvDxeEntry`) that virtualizes the CPU and
  emulates SSE4.1/SSE4.2/POPCNT/XSAVE so Windows 11 can boot on a 2008-era Core 2
  that cannot execute those instructions natively.
- Two back-ends behind one interface: **Intel VT-x** (VMCS, `VMXON`/`VMLAUNCH`,
  EPT-less shadow paging) and **AMD-V/SVM** (K8/K10: VMCB, `VMRUN`).  **Both are
  compiled into every shipped profile** and the CPU gate selects one at runtime
  from the CPUID vendor string (§2).  "Ships" is a statement about the image, not
  about hardware support: the AMD-V back-end ships as code, is proved in Bochs
  and has never run on a K8/K10 board.  The emulator, KAT battery, CPUID/MSR
  overlays, APIC/MADT/S3 policy and toolchain are shared; only the container
  changes (`docs/SVM_DESIGN.md` §3).
- The BSP is launched at driver entry on both back-ends: VT-x with `VMLAUNCH`,
  AMD-V with `VMRUN` (`PcdSse42HvLaunchAtEntry=TRUE`, the shipped default), so
  the firmware and the Windows boot loader run as guests with the emulator
  active from the first instruction.  `PcdSse42HvLaunchAtEntry=FALSE` keeps the
  older design: native through the firmware boot, launched at the loader's
  `ExitBootServices` through a wrapper on `gBS->ExitBootServices`
  (`hw/platform/DxeMain.c`).  The APs are virtualized at driver entry either
  way.
- **Three different things, and they are named separately:** what *ships* (in the
  image), what is *proved in Bochs* (the model is named), and what has *actually
  run on the board*.  The board has run the driver entry, the KAT gate and the
  VT-x launch attempt - that is "proved on hardware, partial"
  (`docs/CAPABILITIES.md`, "the two tracks"); the launch itself is board-observed
  with no committed capture, and no OS boot has completed.  **Not proved on any
  hardware:** a completed OS boot, a CMOS write, an `rdmsr` confirmation, a real
  flash read, an S3 cycle.  Do not write a sentence that upgrades emulation
  evidence to hardware evidence - or the other way round.

## 2. The machine it is tested on, and the trap that costs the most rounds

- Tested board: **ASUS P5G41T-M LX, E7500 (Penryn core), G41 + ICH7, AMI legacy
  BIOS, no UEFI, no serial port. This is the Intel VT-x board.**
- **One image, both back-ends.**  The AMD-V back-end is compiled into every
  profile unconditionally — there is no build switch for it (the old
  `SSE42HV_SVM_LAUNCH` flag is removed); `SSE42HV_SVM_SELFTEST` defaults to 0
  and no supported build drops the AMD-V back-end.
  The CPU gate (`hw/platform/Sse42HvBackend.h`, `ShouldRunHere()` in
  `hw/platform/DxeMain.c`) picks the backend at runtime from the CPUID vendor string:
  GenuineIntel -> VT-x, AuthenticAMD -> SVM, anything else -> a named refusal.
  The shipped profile contains **8** SVM instructions (three `vmrun`, `vmmcall`,
  `vmload`, `vmsave`, `stgi`, `clgi`) plus the VT-x instructions. That number
  is measured, not asserted from memory (`docs/CI.md`, "the one-image gate").
- On the board the gate selects VT-x, so `SvmEnable()` is never reached and the
  SVM entry counter stays 0; on an AMD part `VmxInitializeForCpu()` is never
  reached and the VMX counter stays 0. Each back-end also refuses by name if it
  is entered when it is not the selected one. Both facts are measured in Bochs
  on `core2_penryn_t9600` and `turion64_tyler` (`docs/logs/two-model-*.txt`).
- Therefore **a real defect in SVM code still cannot explain a symptom on that
  board**: the runtime gate never selects the SVM path.  The history of the
  earlier misattribution and the `HLT` round is in `docs/SVM_HLT_RESUME.md`
  "Scope" and `docs/SVM_DESIGN.md` section 18.
- **Rule.** Before attributing a symptom to code, establish which backend ran on
  the machine that showed it: board vs rig, the gate's own
  `[Sse42Hv] backend: ... SELECTED=` line, and the refusal record. If the
  symptom came from the P5G41T-M LX, it is VT-x, shared code, or the firmware
  chain — never the SVM dispatcher.

## 3. Hardware facts that make "obvious" designs impossible here

- **G41 has no IOMMU/VT-d.** Native x2APIC requires interrupt remapping, so
  Windows needs one that is not there: measured `0x5C
  HAL_INITIALIZATION_FAILED`, component `"Iommu"` (`Sse42HvDxe.dec`). The PCD
  `PcdSse42HvForceX2ApicPlatform` defaults to FALSE; only the opt-in `x2` build
  profile (`.github/scripts/build-profiles.ps1`) and the x2APIC rig arms set it
  TRUE, and `prepare-winpe-firmware.ps1` pins it FALSE for WinPE. Do not turn it
  on for a Windows target.
- **First-generation VT-x: no EPT, no VPID, no Unrestricted Guest.** Guest
  physical == host physical; guest memory is translated by walking the guest's
  own page tables in software (`hw/guest/GuestMemory.c`, `hw/guest/FetchCache.c`).
- **K8: no NPT (K10 only), no AVIC, no x2APIC, no `V_NMI`.** (`hw/svm/Svm.h`,
  `docs/SVM_ICR_NMI.md`.)
- **SVM has no SIPI/STARTUP intercept, no SIPI exit code, and no
  `WAIT_FOR_SIPI` activity state.** `INIT` *is* interceptable (`00Ch` bit 3,
  exit `0x63`). A core halted inside a VMCB is not in architectural INIT state,
  so the follow-up SIPI is dropped; `[AP-INIT-63-SIPIDROP]` is the correct
  behaviour, not a workaround. Do not "fix" it
  (`docs/SVM_DESIGN.md` §16.1.2, §16.1.5, §16.1.6;
  `docs/SVM_AP_PHASE_A.md` §4).
- **`DR7` data breakpoints compare the guest LINEAR address, not physical.** A
  kernel virtual address never matches `0xFEE00300`. Measured with an alias
  control (`docs/SVM_DR7_ICR.md` §1.1, §2.3).
- **INT13 and native USB are mutually exclusive by design.** `[U]` is a one-way
  door: after it the BIOS USB emulation and the INT13 path to the stick stop
  (`hw/release/bootmenu/Sse42HvBootMenu.c`; `hw/duet/README.md`).

## 4. Methodology rules — the section that matters

- **A test built from the same understanding as the code validates only that
  understanding.** Write tests against artefacts you did not create: a
  disassembly, a real binary, a control experiment.
  - A `DR7`/trampoline scanner was validated against a synthetic page no real
    Windows build has; it scores 0 on every surveyed real `ntoskrnl`
    (`docs/SVM_AP_TRAMPOLINE.md` §3.3, §4.4).
  - A `[D]` bit decoder used a bit **number** as a **mask**, so it printed the
    whole vocabulary for any nonzero word (`docs/CI.md`, "The [D] visibility
    check").
  - The x2APIC self-test calls `ApicMsrRead/Write` directly and reports the
    CPUID word the overlay itself installed; its own document records that the
    VM-exit path — the one a guest actually takes — is not exercised
    (`hw/docs/project/X2APIC.md`, "Verified" / "Not yet exercised").
- **Every fix ships with its counterfactual** — the failing run, not just the
  passing one (`docs/SVM_HLT_RESUME.md` §4.3 is the model).
- **Bochs agreeing is not silicon agreeing.** The model is not a complete
  enumeration of the architecture; several conclusions have already been
  overturned by a real artefact (`docs/SVM_DR7_ICR.md` §1.3;
  `docs/SVM_DESIGN.md` §16.1.6).
- **When the board disagrees with the analysis, assume the analysis is wrong.**
  Two software stacks have reached the board and neither reached an OS; that is
  the only real data there is (`README.md` §8).
- **A feature required to boot is a precondition, not an option.** Once it is
  proved in the emulator, compile it in unconditionally: no PCD, no keypress, no
  build flag a release can forget. `hw/duet/README.md` §0009 is the cautionary
  case — a `FeaturePcd` whose default silently disabled the USB handoff, and
  every module linked `BaseDebugLibNull`, so it failed silently.
- **"Exactly one match, else refuse."** Any scan or identification must refuse
  on ambiguity and fall back; never guess. A wrong jump executes arbitrary
  memory as code (`docs/SVM_AP_TRAMPOLINE.md` §3.4; the BIOS analyser and the
  SPI reader refuse by name for the same reason).
- **Do not present an option as proven when its proof depends on a known
  emulator gap.** Say which part is unprovable in the model, as the "Proved vs
  inferred" tables do.

## 5. Document-generation discipline (AMD APM)

The APM is one book describing fifteen years of silicon; the K8 target predates
most of it. **Check the family/BKDG table and the revision history, not just the
current APM chapter.** Features that do **not** exist on the K8/K10 target even
though they appear in current AMD documents:

| claim seen in current documents | reality on this target |
|---|---|
| `INTERCEPT_STARTUP` / `VMEXIT_STARTUP` (`0x076`) | does not exist in any revision; `0x076` is `VMEXIT_INVD` (`docs/SVM_DESIGN.md` §16.1.6) |
| `AVIC_INCOMPLETE_IPI` (`0x401`) | needs AVIC; K8/K10 have none (`docs/SVM_DESIGN.md` §16.1.6) |
| `V_NMI` / `V_NMI_MASK` | not on K8/K10 (`docs/SVM_ICR_NMI.md`) |
| NPT | K10 only (`hw/svm/Svm.h`) |
| interrupt remapping | needs VT-d/IOMMU; absent on G41 (`Sse42HvDxe.dec`) |
| `DR[0-3]_ADDR_MASK` | Family 16h (2013). Its MSR `C001_1020h` is **`LS_CFG`** on K8, so writing it pokes pipeline configuration. *Not restated anywhere in this tree — treat as APM/BKDG knowledge and re-verify before relying on it.* |

## 6. Where things are

**The repository root holds no source files any more.**  Every
driver source lives in a module tree under `hw/` (`vmx/`, `emu/`, `cpuid/`,
`s3/`, `guest/`, `platform/`, `gfx/`, plus the AMD-V `svm/`), and the root keeps
only `Sse42HvDxe.inf`/`.dsc`/`.dec`, the licences, the manifest and the
documentation.  EDK II modules are flat, so **the build stages all of these trees
next to each other** and the INF lists bare file names - do not add a
subdirectory to an INF, and do not expect a `#include "Foo.h"` to resolve in the
repository itself, only in the staged package.  Documents written before the
reorganisation (`docs/V*.md`, `hw/docs/**`) still quote the old flat paths; they
are history, and a moved file's name alone identifies it.

| path | what |
|---|---|
| `hw/svm/` | AMD backend: `Svm.c` (dispatcher), `SvmHost.c` (launch/publish), `SvmAp.c` (AP park), `SvmDecode.c`, `SvmExitAsm.S`, `Svm.h` (VMCB layout + `STATIC_ASSERT`s) |
| `hw/vmx/` | Intel VT-x backend: `Vmx.c` (VMCS/launch), `VmxHost.c`, `VmxExit.c` (the exit dispatcher), `VmxExitAsm.S`, `VmxAsm_ms.S`/`VmxAsm_sysv.S`, `VmxAsmAbi.h`, `VmxBench.c` |
| `hw/cpuid/` | shared CPUID/MSR/APIC policy: `Cpuid.c` (the overlay), `Apic.c` (xAPIC, INIT/SIPI, ICR), `MadtX2Apic.c` (MADT rewrite/pin) and `Sse42HvCpuidEvidence.h` (the published guest word) |
| `hw/s3/` | ACPI and suspend/resume: `AcpiSleep.c` (the `\_S3`/`\_S5` classifier), `S3Resume.c` (the FACS/PI resume), `S3Wake.h` |
| `hw/guest/` | guest execution: `GuestMemory.c`/`FetchCache.c` (the software page-table walk and its cache), `Sipi.c` (INIT/SIPI emulation) and `Msr.c` (MSR intercept policy) |
| `hw/platform/` | the driver: `DxeMain.c` (entry, CPU gate, deferred launch), `Internal.h` (shared internal header), `Sse42HvRefusal.c` (refusal record), `CpuGate.h`, `Sse42HvBackend.h`, `Sse42HvVersion.h`, `Sse42HvPanic.c` |
| `hw/gfx/` | shared graphics, also built into the boot manager: `Sse42HvGfxDraw.c` (blitter/font), `Sse42HvGfxVideo.c` (GOP/VBE discovery), `Sse42HvGfxPanic.c`, `Sse42HvGfxProtocol.h` |
| `hw/emu/` | the instruction emulator (`Emulator.c`), the crypto/KAT battery (`EmulatorCrypto.c`, `EmulatorKAT.c`) and the generated oracle tables (`EmulatorKATSse41.h`, `EmulatorKATPcmpxstr.h`, `EmulatorKATPopcnt.h`, `EmulatorKATForms.h`), the SSE4.1/PCMPxSTRx models and `Xsave.c` |
| `hw/duet/patches/` (13) + `hw/duet/README.md` | DUET FV/loader patches, the single-`BlockIo` rule, reproducibility |
| `hw/bochs/patches/` (17) + `hw/bochs/README.md` | the pinned Bochs harness series and its model gaps |
| `hw/release/bootmenu/` | boot manager, `[D]` diagnostics, `[V]`/`[U]` flows, installer entry points |
| `hw/blobs/` + `hw/blobs/SHA256SUMS` | pinned FV/loader/boot-sector/hypervisor blobs — **the reproducibility contract** |
| `hw/bios/` | ROM analyser and the read-only flash ladder |
| `hw/install/` | GPT/ESP installer |
| `docs/` | design and investigations; `docs/CI.md` is the gate reference, `docs/logs/` the committed runs |
| `tools/` | host checks and build/rig scripts (workspace-level `tools/` holds the out-of-repo toolchain) |

## 7. Build, test, release

- **Gates:** `verify` (invariants, no build), `build` (five profiles + the DUET
  FV rebuild), `rig` (Bochs/OVMF/SeaBIOS emulated boots, including the
  `boot-amd` two-model arm), `svm-profiles` (the one-image gate: exactly 8 SVM
  instructions, both back-ends, the selftest gating; runs only when
  `hw/svm/**` or its wiring changes). `release` consumes the first three and
  publishes only when all three are green for the same commit
  (`.github/workflows/`).
- **Local invariants**, all runnable without a build:
  `python3 tools/bios/test_vtx_analyser.py` (analyser matrix),
  `.github/scripts/check_manifest.py`, `tools/kat_registration.py`,
  `tools/kat_row_counts.py`, `tools/kat_form_coverage.py`,
  `tools/asm_abi_check.py`,
  `tools/loader_entry_check.py`, `tools/wiki_check.py`,
  `.github/scripts/check_spdx.py`,
  `python3 tools/fv_block_producers.py hw/blobs/duet/fv/DUETEFIMAINFV.Fv`, and
  `git -c core.whitespace=cr-at-eol diff --check <base>..HEAD` (CRLF is the repo
  convention; `*.patch` files are exempt).
- **Profiles — one image, both back-ends.** The AMD-V back-end is compiled in
  unconditionally (no build switch); `SSE42HV_SVM_SELFTEST` defaults to 0, and
  `SvmBuildFlags.h` holds only the diagnostic switches. The
  shipped prod image therefore contains **8** SVM instructions — three `vmrun`
  plus `vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi` — and 2 `vmxon` + 3
  `vmlaunch`. `.github/workflows/svm-profiles.yml` asserts exactly 8, the
  mnemonic breakdown, the presence of the VT-x instructions, and that the
  M1..M3c cascade is compiled in but not run (its markers appear only in the
  `-SvmSelftest` build). Re-measure with `llvm-objdump -d`; do not copy the
  numbers from a document. Byte sizes are not fingerprints (the build id is
  embedded).
- **The FV is the reproducibility contract; the loader is not.**
  `DUETEFIMAINFV.Fv` is byte-reproducible at a different path; `Efildr20` is
  path-dependent because its PE debug records embed absolute source paths
  (`hw/duet/README.md`, "Reproducibility"). Never compare a loader hash across
  build roots.
- **Verify a built artifact against the release run's own bytes**, not a local
  rebuild: the image is assembled by the release workflow from that commit's
  driver/menu, and the local menu script is a different script
  (`tools/build_bootmenu_local.ps1` vs `.github/scripts/build-bootmenu.ps1`).
- **Release verification chain** (all in `.github/workflows/release.yml` unless
  noted): image hash == asset == `.sha256`; `.zip` and `.xz` decompress to bytes
  that hash to the image's sha256; the image's `EFILDR20` equals
  `hw/blobs/SHA256SUMS`'s `Efildr20` (`.github/workflows/rig.yml`); the FV
  embedded in that loader LZMA-decompresses to
  `hw/blobs/duet/fv/DUETEFIMAINFV.Fv` — the last one is a recorded measurement
  (`docs/INT13_BOARD_PROBE.md` §1), not an automated gate, so re-check it
  yourself if you touch the loader.

## 8. Environment traps (measured on this host)

- **`E:` is a mechanical HDD.** Use **`G:`** (NVMe) for scratch and build trees.
- **Keep Bochs disk images under `tmp\…` on `C:`** inside the workspace. A
  child process that cannot open a path outside it fails as
  `>>PANIC<< could not open hard drive image file` — observed in this workspace,
  not a repo fact. Watch free space: stop at ~2 GiB.
- **`C:` had ~59 GiB free when measured**; treat ~2 GiB of new files as the cap
  and check before you build an image.
- **Only Windows PowerShell 5.1** is present (`powershell`); `pwsh` is absent.
  Do not write scripts that assume 7.x.
- **Pinned `nasm.exe` 3.02 lives outside the repo** (workspace-level
  `tools/nasm-3.02`). Running it from its own directory can fail to create
  output; copy it to scratch and run the copy.
- **GenFds must run as `python -m GenFds.GenFds`** with the Python 2.7
  interpreter, never as a frozen `GenFds.exe` (`hw/duet/build_fv_ci.ps1`).
- **Delete `*.lock`** before a Bochs run; a stale lock silently refuses the run.
- **Git push:** auth is fixed for this host; use the workspace-level
  `tools/git-push.ps1` (bounded, masks the token) or set
  `GIT_TERMINAL_PROMPT=0` + `GCM_INTERACTIVE=never`. See the workspace-level
  `tools/README-git.md`. **Never force-push.**

## 9. Known emulator gaps (do not mark anything "proved" across these)

- Bochs' USB BOT model stalls, so the full `[U]` deep rescan cannot run there
  (`hw/duet/README.md`; `docs/CAPABILITIES.md`, "the `usbswap` race").
- Bochs RSM/VMX restore is non-conformant for a guest without Unrestricted
  Guest: it skips fixed CR0.NE and PE/PG required by Intel SDM Vol. 3C
  26.7/26.8/34.14.2.  Stock SeaBIOS 1.16's USB-legacy INT 13h takes its SMM
  call32 path and hits this defect.  The release probe rebuilds SeaBIOS
  1.16.0 from pinned source with `CONFIG_CALL32_SMM=n`, uses the direct
  transition path, and preserves the full 32-bit ESP on the VMM's nested-PM
  to VM86 return.  That exercises entry-time launch over USB.  The
  `bootmenu-gpt` OHCI arms (`phase0-usb`, `swap-forward`, `swap-reverse`)
  still boot the test-only `-DeferredLaunch` prod driver
  (`PcdSse42HvLaunchAtEntry=FALSE`); ATA and OVMF arms keep the shipped
  entry-time default.
- Bochs stores reserved ICR bits where silicon reads them as zero
  (`docs/SVM_ICR_READBACK.md`); mask before comparing.
- Bochs 3.1 has no NVMe model upstream; **patch 0017** adds a small one and
  proves the DUET `NvmExpressDxe` bind/read/write in Bochs (see
  `hw/bochs/nvme/README.md`).  That is a model-backed boot-driver test, not a
  real controller: MSI/MSI-X, resets, multiple namespaces and the board are
  untested.  The arm runs on Bochs' rombios because SeaBIOS 1.16 exposes the
  namespace through its own NVMe INT13h handler, which conflicts with the DUET
  driver (reported, not worked around in the firmware).
- SeaBIOS always offers EDD, so the CHS `INT 13h` path is compiled but never
  exercised (`hw/duet/README.md`).

Each design doc names its own model limits; this list is the common ones.

## 10. Housekeeping

- **Never force-push.** Fetch immediately before pushing; rebase, do not
  overwrite.
- **One worktree per task**, created in the workspace's `tmp/<task>/repo` (a
  sibling of this checkout, not inside it) and removed with
  `git worktree remove` when done. Preserve dirty work as a patch or a pushed
  branch — never delete someone's uncommitted changes to clean a tree.
- **Add files; do not restructure someone else's area.** `hw/svm/`,
  `hw/release/bootmenu/` and the S3 path are frequently owned by another task.
- **No credentials in the repo.** No Microsoft binaries committed (analyse
  locally, delete after). No ROMs beyond the existing Bochs SeaBIOS/VGABIOS.
- **Do not leave stale copies** of images, blobs, logs or partial trees — the
  next agent will treat them as current. If you quote a hash, quote the one in
  `git show`/`hw/blobs/SHA256SUMS`, not one from a doc comment (several comments
  still name superseded values).
- **When you finish a change**, state which gate proves it and which part
  remains emulator-only. "It boots" is not a result; the marker is.
- **Merge verified work into `master` — do not let it linger on a task
  branch.** Once a fix or improvement is proved by its gate (the marker, on
  the same commit), open the PR and merge it; then delete the branch (local
  and remote). A green branch left unmerged is not finished work.

## 11. Documentation policy — current state up front

The reader must be able to read the top of a document and know the current
state.  A document that states a fact and then corrects it further down forces
the reader to reconstruct the state themselves; that is unacceptable.  Rules:

- **The body states only the current state.**  When a fact changes, edit the
  statement in place to the new fact.  Do not leave the old fact standing with
  a "was / no longer / superseded / corrected" note attached to it in the body.
- **No project dates, commit hashes, run IDs or "first/since" milestone prose in
  the body.**  A project date (a `YYYY-MM-DD` stamp), a commit sha, a CI
  run/job id, and "since <date>" / "the first green" / "was fixed in" are
  history, not current state: they belong only in the document's history
  section (or a milestone record).  State the current fact without them; cite
  the evidence page, not the run that measured it.  A pinned artifact's SHA-256
  digest and hardware facts that carry a year (45 nm Core 2, 2008-era) are not
  project history and stay in the body.
- **History moves to the end.**  Dated narrative ("what was true, then what
  changed") belongs in a **Document history** table at the end of the document:
  `| Date | Revision | What changed |`, generated from `git log --follow`.  A
  correction that carries real information (a counterfactual, a measured cause)
  is kept as one line in that history, not deleted — move, never destroy.
- **No stacked status sections.**  A document has exactly one current-state
  section.  "Current status (date A)" followed by "Current status (date B)" is
  the defect this policy exists to remove.
- **Historical records are exempt, not rewritten.**  `docs/V*.md`,
  `hw/docs/project/*.md`, `SESSION_HANDOFF.md` and the audit/fix records are
  records of a past state on purpose.  They get a one-line banner at the top
  ("historical record — for the current state see …") and are never restated as
  current.  Do not "fix" them into current-state documents.
- **Truth hierarchy on conflict:** `README.md` §8, `docs/CAPABILITIES.md` and
  `docs/CI.md` win over design docs; design docs describe the design as built.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-25 | release/entry-time-usb-probe | Bochs RSM is non-conformant for non-UG VMX guests; the release probe avoids its stock SeaBIOS SMM call32 path with a source-built CONFIG_CALL32_SMM=n ROM and preserves full 32-bit ESP on the nested-PM to VM86 return. |
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/strict-current-state | Stricter body rule: no project dates, commit hashes, run IDs or "first/since" milestone prose in the body — they belong only in the history section (or a milestone record). Policy examples made generic; the "(2026-12-12)" stamp removed from the body. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-21 | docs/current-state-policy | Added the documentation policy (§11); history table added. |
| 2026-12-21 | `8fc59c5` | AGENTS.md: documentation policy - current state up front, history at the end |
| 2026-12-21 | `8e166e8` | AGENTS.md: merge verified work into master - do not let it linger on a task branch |
| 2026-12-12 | `3a757f0` | build: move the guest/platform/gfx modules into hw/ (source-tree step 4/4) |
| 2026-12-12 | `a4a850b` | build: move CPUID/APIC and ACPI/S3 into hw/cpuid/ and hw/s3/ (source-tree step 3/4) |
| 2026-12-12 | `81c8884` | build: move the instruction emulator into hw/emu/ (source-tree step 2/4) |
| 2026-12-12 | `2b1746e` | build: move the VT-x backend into hw/vmx/ (source-tree step 1/4) |
| 2026-12-12 | `c9b6aca` | hw/bochs: add a simple NVMe controller (patch 0017) and prove the DUET driver |
| 2026-12-12 | `7dfb2b1` | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-12 | `3f70745` | one image, both back-ends: runtime CPUID selection, refused per vendor |
| 2026-12-12 | `9d0e840` | ﻿kat: one vector per emulated form, and the #UD/#GP class XSAVE got wrong |
| 2026-12-11 | `06073e8` | docs: add AGENTS.md so a new agent starts with the trap list |
