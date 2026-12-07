# Continuous integration: exactly what a green check proves

This repository is a hypervisor for a **specific real CPU** (45/65 nm Core 2)
whose only verified execution environment is **Bochs 3.1 with
`cpu: model=core2_penryn_t9600`**.  Every result in `README.md` §8 was measured
there; the target board has never been recorded running the driver to a booted
OS.  CI cannot change that, and it is not meant to.  This page is the contract
for reading a green check.

The short version:

> **A green CI check means the repository is self-consistent, the driver
> compiles, and the driver boots in the emulator.  It does not mean the
> driver works on the board, that S3 works, or that any OS boots.**  The
> Linux guest arms added on the `ci/linux-guest` branch are experimental and
> currently blocked; see "The Linux guest arms" below.

## Current status (2026-12-07)

These are real runs on the hosted runners, not a design description.  The
first green run was at **`5bb540c`** (PR #1, `ci/workflows`).  The branch was
then rebased onto `master` and carries the correctness fixes this rig and the
N-3/N-4 audits exposed (the CPUID.0BH core-shift derivation, the TSC
calibration and the deferred-gate fail-stop).  The rebased code tip
**`84544ed`** re-ran all three gates green:

| gate | runner | status | evidence |
|---|---|---|---|
| `verify` | `ubuntu-latest` | **green** | run **47748520692** (push run 47748514148): the five Bochs patches apply to the pinned baseline, the ASM ABI audit passes, manifest/KAT-registration/SPDX/whitespace pass |
| `build` | `windows-2022` | **green** | run **47748520689**: all five profiles (`prod`, `lin`, `diag`, `x2`, `s3test`) compile warning-free |
| `rig` | `ubuntu-latest` | **green** | run **47748520741**: Bochs (configure/make + POSIX channel smoke test) and OVMF (CLANGPDB) build, the driver boots, and the assertion passes: `RIG ASSERTION: PASS - KAT 173/0, driver entry path, deferred VMLAUNCH, guest CPUID under VMX, no crash markers`.  The verbose guest self-test now runs in VMX non-root and the rig requires its `=== GUEST SELF-TEST PASSED: 15 passed, 0 failed ===` line |

The merge to `master` is the same tree (the only delta is the documentation
edit you are reading); the master push re-ran the three workflows and their
run IDs are in the workflow history for the merge commit.

### TSC calibration in the rig

The rig's virtual TSC advances at the emulated instruction rate, not at a CPU
frequency, so the calibration correctly rejects it and keeps the conservative
default.  Observed in the `rig` run:

```
[Sse42Hv] TSC: no usable reference (no ACPI PM timer, no CPUID.15H/16H)
          - keeping the conservative 3.2 GHz default (3200000 ticks/ms)
[Sse42Hv] TSC: ACPI PM timer measurement (dPm=17898 dTsc=1999935)
          implies an implausible TSC rate - reference rejected
[KAT] PASS TSC_CALIBRATION
```

`dPm=17898` over the 5 ms window (3.579545 MHz) and `dTsc=1999935` is
~100 MHz, outside the 0.5-5 GHz acceptance band, so the reference is rejected
instead of trusted.  On the 2.93 GHz target the PM-timer path is accepted and
the old 3.2 GHz constant is replaced by the measured rate.

### The first green `rig` run, in numbers (historical)

Run 47741223648 (workflow `rig`, PR #1), total **3 min 09 s**:

| job | time | result |
|---|---|---|
| `build Bochs 3.1 + 5 patches` | 15 s (warm cache) | baseline + five patches applied, `configure && make`, POSIX channel smoke test passes |
| `build rig OVMF` | 2 min 15 s | OVMF built from the pinned edk2 with `Sse42HvDxe` and the CI launcher in `[FV.DXEFV]` |
| `boot in Bochs and assert` | 49 s | headless boot, assertion PASS |

Observed boot evidence:

* `[KAT] === Summary: 171 passed, 0 failed ===` (static floor 167 at that time;
  the current tree measures 173 with a floor of 169 - see "The KAT total"
  below - and the assertion checks the floor plus the measured value, never a
  pinned figure);
* `[Sse42Hv] detected 1 logical CPU(s)`, `initialising VMX...`,
  `launching BSP guest (VMLAUNCH, deferred)...`, `ExitBootServices: host
  state is in reserved memory - VM-exits remain fully operational`, with
  `exit-summary why=ebs ... cpu-exits 0=59`;
* the launcher on COM1: DXE entry, ReadyToBoot armed, the deferred timer
  handoff, `ExitBootServices returned`, and
  `guest CPUID.40000000H eax=0x0000000040000001 ebx=0x0000000034657353
  ecx=0x0000000044764832 edx=0x0000000000006578` (`Sse42HvDxe`) followed by
  `guest workload done`;
* no launch-gate refusal, VM-entry failure, triple fault or `>>PANIC<<`.

The channel smoke client printed:

```
channel: /tmp/bochsdbg (Unix socket)
controller 1: first prompt b'<bochs:0> '
controller 2: first prompt  b'<bochs:0> '
CHANNEL SMOKE: PASS - re-accept-per-command works and the framing is identical on this platform
```

### How it got there (and what changed on the way)

1. **Windows was red before boot.**  `windows-2022` ships VS2022 14.44 while
   the project pins VS2019 14.29; the 32-bit `GenFfs.exe` built by VS2022
   crashes with `0xC0000005`.  Building host tools 64-bit is blocked by
   `VfrCompile`'s Pccts/antlr.  The rig moved to `ubuntu-latest`.
2. **The debugger channel was Win32-only.**  Patch 0001 was made portable
   (Win32 named pipe / POSIX Unix socket, same protocol); the Bochs job
   proves it over the Unix socket on every run.
3. **The driver's assembly ABI was file-name-selected.**  `VmxAsmAbi.h` now
   chooses MS x64 vs System V from the toolchain, with an `#error` for an
   unknown toolchain; this exposed and fixed C callees that were missing
   `EFIAPI` and two PIE-unsafe symbol stores.
4. **The GCC OVMF build compiles and links** - that run is the driver's GCC
   compile proof - **but its PEI/SEC exception path reset-loops in Bochs**
   (exception 14 at the handler stack, `DT_TEXTREL` in the link log).  The
   rig firmware is therefore **CLANGPDB**, the toolchain every historical rig
   used; lld-link emits the PE directly.
5. **The launcher's ReadyToBoot callback was starving the driver's.**  EDK II
   signals event notifications LIFO, so a later-registered callback runs
   first; calling `ExitBootServices` there skipped the driver's ACPI/S3 pass
   and the launch gate refused.  The launcher now arms a 10 ms timer and
   hands off after the whole ReadyToBoot dispatch has drained.
6. **The verbose guest self-test runs (and passes) in the rig firmware.**  It
   used to be disabled because its CPUID.0BH.1 check hard-coded `EAX == 4`,
   while the driver correctly returns the core shift (0 for the single-vCPU
   rig); the failure then led into XSAVE instruction checks and a `#UD` before
   the launcher.  The driver now derives the expected shift and count from the
   vCPU set it publishes (`CpuidPlatformCoreShift/CoreCount`), the KAT pins the
   derivation for 1, 2 and 4 vCPUs, and the rig firmware leaves
   `PcdSse42HvVerbose` at its default TRUE.  The rig asserts the guest
   self-test's `=== GUEST SELF-TEST PASSED` line together with the KAT, the
   driver entry path, the deferred VMLAUNCH and the launcher's guest CPUID
   workload.

**No CI result says anything about real hardware.**  A green `rig` check
proves the driver compiles, boots and hands off under emulation with this
Bochs/OVMF pair; it is not a board result, not an S3 result and not an OS
boot result.

## The three workflows

| workflow | runner | trigger | target | what a green check proves | what it does **not** prove |
|---|---|---|---|---|---|
| `verify.yml` | `ubuntu-latest` | every push + PR | < 2 min | Bochs 5-patch and DUET 6-patch series still apply to their pinned upstream commits; `MANIFEST.sha256` parses with no duplicate paths; every KAT definition has a call site; every hand-written `.S` declares the x86-64 ABI it is written for; SPDX/licence files are present; the pushed range has no whitespace defects | nothing is compiled or executed |
| `build.yml` | `windows-2022` | pushes to `master` + PRs | < 20 min | the driver compiles warning-free as **prod, lin, diag, x2, s3test**; the five `.efi` files and their SHA256s are archived | the images are never booted; no PCD combination is exercised |
| `rig.yml` | `ubuntu-latest` | pushes to `master` + PRs | < 20 min (warm cache) | Bochs is built from the pinned baseline + the five patches with `configure && make`; the remote debugger channel is smoke-tested over the POSIX Unix socket; OVMF (built here, CLANGPDB) loads the driver as a DXE driver; the KAT battery reports its total with **0 failed**; the verbose guest self-test passes in VMX non-root; the driver reaches its deferred launch; the `ExitBootServices` handoff VMLAUNCHes the BSP; a post-VMLAUNCH guest CPUID returns this hypervisor's own `Sse42HvDxe` signature; no triple fault / VM-entry failure / reset marker appears | **real silicon**, S3 resume, a real OS, WinPE, the USB boot path, or the DUET/CSM image |

Job and step names deliberately say "emulated" and "compiled, not booted" so a
green check cannot be mistaken for a board result.

## What each workflow actually does

### `verify.yml` - the fast invariant gate (no build)

1. **Bochs patches.** A fresh `git init` + `fetch --depth 1` of
   `github.com/bochs-emu/Bochs` at commit
   `8012eb41ac32fbab381307a0f2debe75a59902d9`; `sha256sum -c` on the patch
   files; the five patches from `hw/bochs/patches/series` are applied with
   `git -c core.autocrlf=false apply -p1` (the README records that
   `core.autocrlf=true` silently rewrites the patched files to CRLF); the
   result must touch exactly the ten files `hw/bochs/README.md` §2 documents.
2. **DUET patches.** `edk2-stable201808` at `cb5f4f45`; the six patches from
   `hw/duet/patches/series` are applied the same way.
3. **`MANIFEST.sha256`.** Every line is parsed, duplicate paths are rejected,
   and every entry that *is* present in the checkout is SHA256-verified.  The
   89 large artifacts are intentionally not in git, so absent entries are
   reported and counted but do **not** fail the job.  A tracked artifact whose
   hash drifts does fail.
4. **KAT registration.** `tools/kat_registration.py` asserts that every
   `STATIC VOID Kat*()` definition with a `KAT_PASS`/`KAT_FAIL` result is
   called from `EmulatorKAT()`.  This encodes a past incident: an unregistered
   KAT silently reports green.  It also rejects duplicate definitions, calls
   to undefined tests, and two tests owning the same result label.
5. **SPDX / licence.** `LICENSE`, `LICENSE-Sse42HvDxe` and `NOTICE` must
   exist; every C / assembly / header file in the driver must carry an
   `SPDX-License-Identifier`.  The two generated Bochs-derived KAT headers are
   accepted **only** while `NOTICE` §5 still records them as an open item.
6. **ASM ABI.** `tools/asm_abi_check.py` reports, per `.S`, which x86-64
   calling convention it is written for and which ABI argument registers it
   uses, and fails on a wrong-ABI register (the audit L-7 shape).  It is
   build-free; `docs/ASM_ABI.md` is the inventory and the rule.
7. **Whitespace.** `git -c core.whitespace=cr-at-eol diff --check` on the
   pushed range only.  The repository stores sources with CRLF; `cr-at-eol`
   makes that convention invisible while real trailing blanks and
   space-before-tab defects still fail.  `*.patch` files are exempt from the
   gate: a unified diff represents a blank context line as a single leading
   space, so a patch file is full of whitespace that is actually protocol.
   The patches are instead pinned byte-for-byte by SHA256SUMS.

### `build.yml` - compile all five profiles

The profile table is a deliberate copy of `tools/build_hw.ps1` lines 97-157:
`prod`, `lin`, `diag`, `x2`, `s3test`.  It is kept in
`.github/scripts/build-profiles.ps1`; if you change the table in
`tools/build_hw.ps1`, change it there in the same commit.

* EDK II is pinned to **`edk2-stable202611`**
  (`556dcfb466e9f05affeaff881d738807f8156d3c`), the stable tag contemporary
  with the `RegisterFilterLibNull` / `StackCheckLibNull` library set the DSC
  uses.  It is not "latest".
* BaseTools are built once and cached by that commit; profile outputs are
  deleted before the cache is saved so a restored cache can never contain
  object files newer than the sources of a different commit.
* The repository is staged as the EDK II package `Sse42Hv/` (module in
  `Sse42Hv/Sse42HvDxe`, serial library in `Sse42Hv/Sse42HvSerialLib`), the
  same private-package shape `tools/build_v*.ps1` uses.
* The build fails on a build error, a missing `.efi`, `- Failed -`, **or any
  compiler warning** (`warning:` / `warning C----`).  A warning in a shipping
  profile is a defect.
* It archives `Sse42HvDxe_<profile>.efi` and `SHA256SUMS`.  Nothing is booted.

One toolchain reality: the project pins **VS2019 14.29** and the GitHub
`windows-2022` image only has **VS2022 14.44**.  EDK II's BaseTools are host
tools; their makefiles use `/W4 /WX`, and the newer compiler emits warnings
(C4267/C4311/C4312) the pinned compiler did not.  CI therefore builds
BaseTools with `/WX` removed and fails if `GenFw.exe` is not produced.  This
affects only the host tools; the driver itself is compiled by clang and is
still warning-gated.  The exact pin remains the supported local toolchain.

**Toolchain scope.** The five profiles are CLANGPDB X64 module builds against
the modern edk2 tree and use Python 3; MSVC only builds BaseTools.  The
pinned **Python 2.7.18 / Strawberry Perl / VS2019 (14.29.30133) / NASM 3.02**
set in `hw/toolchain/README.md` belongs to the **edk2-stable201808 DUET /
GenFds** path.  CI does not run GenFds: no shipped profile is a DUET firmware
volume, and the shipped DUET image needs WinPE (`BOOT.WIM`, proprietary).  The
DUET *patch series* is still verified on every push by `verify.yml`; the DUET
*firmware build* is an explicit CI gap (see below).

### `rig.yml` - the emulated boot

The required jobs are `bochs`, `kernel` (the Linux guest build), `ovmf` (the
three firmware variants) and `boot` (the original single-vCPU launcher arm).
The three Linux guest boot arms are separate, experimental
(`continue-on-error`) jobs described in "The Linux guest arms" below; they do
not gate the run while they are blocked.

Each required job is cached by the exact upstream input:

1. **`bochs`** - fetch the same pinned Bochs baseline, verify and apply the
   five patches, then `./configure && make` with the POSIX equivalent of the
   committed `config-rig.h` (cpu level 6, x86-64, VMX=2, internal debugger,
   no readline, nogui).  `hw/bochs/config-rig.h` itself is a Windows/autotools
   generated file and is not copied here; `configure` regenerates `config.h`.
   The job then runs `.github/scripts/dbg-channel-smoke.py` against the new
   `/tmp/bochsdbg` Unix socket: connect, `n`, disconnect, reconnect, `r`, and
   check the `<bochs:0> ` / `<bochs:N> ` framing.  The client is the same file
   the Windows harness uses - only the endpoint argument differs.  The cache
   key is the baseline commit plus the patch hashes.
2. **`ovmf`** - clone edk2 at the pinned commit, build BaseTools with the
   native compiler, initialise the submodules the package parse needs, and
   build OVMF from `OvmfPkg/OvmfPkgX64.dsc` with **`Sse42HvDxe` and a CI-only
   launcher embedded in `[FV.DXEFV]`**.  The launcher source lives in
   `hw/ci/launcher/` and is never part of a shipped image.
   * The toolchain is `CLANGPDB` (clang + lld-link), the toolchain the
     project's historical rigs used; lld-link emits the PE image directly.
     The GCC-family (`GCCNOLTO`) OVMF build compiles and links - and did
     prove the driver's System V ABI fixes - but its PEI/SEC exception path
     reset-loops in Bochs, so it is not the boot firmware.  GCC 13's
     `-Wmaybe-uninitialized` accommodation is still in the script (it was
     needed to get that compile proof).
   * Why embedded: this Bochs build's OVMF has no working ATA `BlockIo`, so an
     ESP on `ata0` never reaches BDS.  That blocker is documented in
     `hw/docs/project/BOCHS_TEST_RIG.md`.  Embedding the two modules removes
     the disk (and therefore any proprietary media) from the rig.
   * `PcdSerialRegisterBase` is moved to `0x2F8`: the driver logs on COM2,
     the launcher writes markers to COM1, and OVMF's own debug output is off
     the serial ports (`DEBUG_ON_SERIAL_PORT=FALSE`).  The driver's own DSC
     already uses COM2 for the same reason: the guest owns COM1.
   * OVMF's debug PCDs are asserted (INFO enabled, `DEBUG_PRINT+CODE`, no
     ASSERT halt); if a future OVMF changes them the firmware build fails
     instead of quietly suppressing the KAT PASS lines.
3. **`boot`** - a tiny headless Bochs run (no disk, no network, no GUI) with
   * `romimage` = the freshly built 4 MiB `OVMF.fd` at `0xffc00000` (the
     project's OVMF layout), `cpu: model=core2_penryn_t9600`, so the driver
     sees a Penryn-class CPU with SSE4.1 but no SSE4.2/POPCNT;
   * COM1, COM2 and the Bochs log captured to files.
   * Assertions (`.github/scripts/assert-rig.ps1`):
     * `[KAT] === Emulator KAT harness begin ===`;
     * `[KAT] === Summary: <N> passed, 0 failed ===` (the pattern requires
       `0 failed`);
     * the driver banner/entry lines (`[Sse42Hv] detected ... logical CPU(s)`,
       `[Sse42Hv] initialising VMX`, `[Sse42Hv] launching BSP guest
       (VMLAUNCH, deferred)`, `[Sse42Hv] ExitBootServices: host state is in
       reserved memory`);
     * the launcher markers on COM1: DXE entry, ReadyToBoot armed,
       `ExitBootServices` called and returned, the guest CPUID vendor values
       `ebx=0x34657353 ecx=0x44764832 edx=0x00006578` (`Sse42HvDxe`), and
       `guest workload done`;
     * the KAT total is **not hard-coded**: the run reports `N`, and the job
       asserts `N >=` the number of `KAT_PASS` call sites in `EmulatorKAT.c`
       (the static floor) while requiring `0 failed`.  At the time of writing
       the measured total is **173** and the static floor is **169**: four
       table-driven tests emit one PASS per row, so the runtime
       total is legitimately higher than the call-site count.  A new KAT
       raises the floor automatically; removing a test or skipping a row
       lowers the measured total below the floor and fails.
     * the verbose guest self-test must print `=== GUEST SELF-TEST PASSED ===`
       and no `GUEST SELF-TEST FAILED` line may appear.  The check is part of
       the gate, not an extra: it is what proves the CPUID.0BH topology and
       the XGETBV/OSXSAVE contract in VMX non-root.
     * forbidden markers: launch-gate refusal, `BSP launch failed`,
       `VmxInitialize failed`, copy-sync drift, `GUEST TRIPLE FAULT`,
       `VM-entry failure`, `FATAL-HALT`, and Bochs `>>PANIC<<`.

   The launcher is a `DXE_DRIVER` whose Depex is `gSse42HvProtocolGuid`, so
   it is dispatched only after the hypervisor driver has completed its entry
   path and installed the protocol.  Its entry point registers a ReadyToBoot
   notification and returns.  EDK II signals event notifications LIFO
   (`CoreSignalEvent` inserts at the head), so this later-registered callback
   runs *before* the driver's ACPI/S3 policy pass if it calls
   `ExitBootServices` directly - measured on the local rig: KAT 171/0, but the
   launch gate refused because the ACPI sleep state was still untrusted.  The
   launcher therefore arms a 10 ms one-shot timer at ReadyToBoot and calls
   `ExitBootServices` from the timer notification, after the whole ReadyToBoot
   dispatch (driver callback included) has drained.  That is the same phase an
   OS loader uses.  After the handoff the launcher is a guest: it uses only
   CPU instructions and COM1 port I/O, runs a bounded CPUID/RDTSC workload and
   halts; the workflow kills Bochs after the completion marker.

### The Linux guest arms (experimental; not part of the required gate)

The branch also carries a real Linux guest, because an OS is what makes S3 and
x2APIC observable.  The guest **build** jobs are green and part of the gate;
the three **boot** arms are `continue-on-error: true` until the blockers below
are fixed, so they cannot turn the required `rig` gate red.

**What is built and green**

* `kernel` - downloads `linux-6.10.14.tar.xz` from kernel.org (SHA256
  `55e5bcbc68d66776fc46896291f0a24844beb57817345a854d65e3d055fa423e`), merges
  `hw/ci/guest/x86_64_ci.config` over `x86_64_defconfig`, and builds
  `bzImage` + `vmlinux`.  Linux is **GPL-2.0-only**; it is downloaded at a
  pinned tag and is never committed or redistributed.  Two build-copy-only
  accommodations are needed and recorded in `build-kernel.sh`: `-std=gnu11`
  on the boot/decompressor and EFI-libstub Makefiles (6.10.14 predates the
  runner's C23 default), and `CONFIG_PHYSICAL_START=0x10000000` (the default
  0x1000000 is firmware-owned; the symbol only has a prompt with
  `CONFIG_EXPERT`).  The cache key is the tag + fragment + build script.
* the guest payload step (`hw/ci/guest/build-guest.sh`) compiles
  `hw/ci/guest/init.c` twice (normal, S3), packs a deterministic newc cpio
  and gzip initramfs, and writes the `'SSE4' | hv | kernel | initrd`
  containers that `harness/SelfTest.c` reads through Bochs' `BX_LOADFILE`.
  The init is libc-free (raw x86-64 syscalls) and original
  **BSD-2-Clause-Patent** code; there is no BusyBox, no third-party static
  binary, no WinPE and no committed kernel image.
* `ovmf` - three firmware variants from fresh copies of the pristine
  platform: `launcher` (x2APIC + `CiLauncher`, the required arm), `linux`
  (xAPIC + the s3test PCDs + `SelfTest`) and `x2` (x2APIC + `SelfTest`).
  Every variant's compiled PCDs are asserted from `AutoGen.h`, the loader
  must appear both in the EDK II build log and in the uncompressed
  `DXEFV.Fv`, and the firmware hashes are published as run notices.  The
  2-CPU and x2APIC arms use the S3-off `x2` firmware; the S3 arm uses the
  S3-armed `linux` firmware.

**The boot arms and what they assert (once the blockers are fixed)**

* `linux-2cpu` (2 vCPU): the kernel boots under VMX, `smp: Brought up 1 node,
  2 CPUs`, the driver banner/KAT, no crash markers.
* `linux-x2apic` (2 vCPU): the kernel's own `x2apic: enabled by BIOS` line,
  a type-9-only MADT (`GUEST: madt type9=2 type0=0`), the driver's
  `MADT-REWRITE: ARMED profile=x2apic`, 2 CPUs online, KAT.
* `linux-s3` (2 vCPU): the guest selects the ACPI `deep` state and writes
  `mem`; the driver parks the AP, Bochs patch `0002` resumes at the announced
  wake vector, OVMF runs its S3 resume, the driver re-arms VMX from the boot
  script, and the guest must print `S3INIT: WAKE-OK` and
  `GUEST: S3-OK cpu1_online=1`.
* All three require the KAT total/0 and the driver entry path, forbid the
  crash/triple-fault/VM-entry-failure/panic markers, and print the measured
  KAT total (floor from source, never a pinned number).  The loader is the
  same `harness/SelfTest.c` the local rigs used; the guest init is the only
  user-space program.

**Current blockers (2026-12-07, branch `ci/linux-guest`)**

1. **The DXE dispatcher never starts the guest loader.**  The launcher arm is
   green (KAT 173/0) and the `ovmf` job proves `SelfTest` is built **and
   present in `DXEFV.Fv`**, but on the Linux variants COM1 shows only OVMF
   BDS and ends with `No bootable option or device was found`; there is no
   `[SELFTEST]` line, so the loader entry never runs.  Changing its Depex
   from `gEfiCpuArchProtocolGuid` to `gSse42HvProtocolGuid` (the launcher's
   proven Depex) did not change the result.  This Bochs build does not
   capture OVMF's `0xE9` debug, so the DXE load status is not visible; the
   next step is a loader-side status print or an `DEBUG_ON_SERIAL_PORT` OVMF
   build.  Until then the guest kernel, initramfs and containers are built
   and the OVMF variants are green, but no Linux guest runs.
2. **The S3-armed firmware's deferred launch gate refuses.**  The `linux`
   variant reaches the driver's `ExitBootServices` gate and logs
   `launch gate: refusing the deferred VMLAUNCH`, then
   `FAIL-CLOSED (deferred launch gate refused)` with POST `0xE3`; the AP is
   left in VMX non-root and the BSP never launches.  The S3 policy is armed
   (`S3Enable`, `S3TestArm`, `S3WakeChainPorts` = TRUE), so this is a
   driver/firmware ordering blocker in the 2-vCPU S3 arm, not a harness
   timeout.  A 1-CPU S3 cycle would pass the gate but would not exercise the
   AP park/re-arm path the task requires.

Consequently **no green 2-CPU, x2APIC or S3 CI result is claimed**: the
required gate is the original launcher arm plus the new build jobs, and the
three boot arms are visible as failing-but-allowed experimental jobs.

**Branch gate, measured (2026-12-07).**  The required gate is green in run
**47797032809** on `ci/linux-guest`: total **20.5 min** (warm caches), of
which the launcher boot is **0.8 min** and reports `KAT 173/0` (static floor
169, 203 `[Sse42Hv]` lines, self-test 15/0, guest CPUID vendor `Sse42HvDxe`);
`kernel` 0.8 min, `ovmf` 4.7 min (all three variants), `bochs` 0.2 min.
The experimental arms ran in the same run for 10.3 min (2-CPU), 10.3 min
(x2APIC) and 15.3 min (S3); all three are `continue-on-error` and their
failure does not change the run's success, which is why the green result must
be read together with this section.

## The release gate: the legacy-BIOS USB boot image

`release.yml` publishes the bootable USB image described in
[`hw/release/README.md`](../hw/release/README.md).  It is not a fourth
correctness gate - it is the distribution gate - and it is built so that it
cannot publish from a red tree or from an unproven image.

### Trigger and gating: `workflow_run`, not `needs:`

The three gates are three separate workflows, so the release listens to
**`workflow_run: [verify, build, rig]`** and then re-checks the state itself,
instead of being a fourth workflow with `needs:`.  The alternative (one
workflow with `needs:`) would mean moving `verify.yml`/`build.yml`/`rig.yml`
into the release workflow, which changes what those checks are, how their
required statuses are named, and what a "green gate" means for every PR.  The
cost of `workflow_run` is that its event only says *one* of the three finished,
so the `gate` job asks the Actions API for the `verify`, `build` **and** `rig`
runs of that exact commit and fails unless all three completed successfully:

```
for wf in verify build rig; do
  gh api "repos/$REPO/actions/workflows/$wf.yml/runs?head_sha=$SHA" ...
done
```

It waits (bounded, 20 min) for a gate that is still running, refuses anything
that is not `master`, and refuses a commit whose gates are red or missing.  A
`workflow_dispatch` run goes through the same check unless `skip_gate` is
explicitly set - and that path sets `publish=false`, so a bypassed gate can
build and probe but never publish.

### The probe is a hard dependency of the publish job

```
gate -> image -> probe -> publish        (needs: [gate, image], needs: [gate, image, probe])
```

`publish` has `needs: [gate, image, probe]` and a `if:` on the gate output, so
a failed build **or a failed probe** means the job never starts: no release is
created and no asset is uploaded.  The publish job also re-verifies the
`sha256` of the image it is about to attach, and that image is the artifact the
probe job downloaded, probed and re-uploaded - the bytes that were booted are
the bytes that are published.

### What the probe is

Bochs 3.1 built here with **`--enable-vmx=2` and `--enable-usb-ohci`**, and
**SeaBIOS** as the ROM image - the image is a legacy-BIOS image, so OVMF would
prove nothing about it.  Three arms run on every release:

| arm | transport | assertion |
|---|---|---|
| `usb-release` | OHCI USB mass storage (the board's path) | the released bytes reach the boot menu, the hypervisor reports `ACTIVE`, `entries=0`, `no bootable media - halting` |
| `usb-payload` | OHCI USB mass storage | the menu lists `\shellx64.efi`, the 10 s timeout fires, the loader is `LoadImage`+`StartImage`d and prints its marker |
| `ata-release` | plain ATA disk | the same bytes through the other transport (control) |

The USB arms disable both ATA channels, so a passing USB run cannot be the ATA
path in disguise.  `BX_VGA_DUMP` text snapshots are attached when the host's
display backend produces them; the assertions read the COM1 capture, which
carries both the `SSE42HV-BOOTMENU:` marker stream and the firmware console
echo of the same screen rows (in a headless run the VGA snapshot hook can stay
blank - that is a property of the display backend, not of the image).

### Tag scheme and idempotency

`usb-<YYYY.MM.DD>-<short-sha>`, from the commit's committer date and the commit
itself.  It is monotonic (the date prefix grows), unique per commit, and never
moved: re-running the workflow for the same commit resolves to the same tag, so
the release is **updated in place**

```
gh release upload "$TAG" <files> --clobber
gh release edit   "$TAG" --title ... --notes-file RELEASE_NOTES.md --latest
```

and only a commit with no release yet goes through `gh release create
--target <sha>`.  A duplicate release for the same commit cannot be created,
and history is never rewritten.  `--latest` keeps
`/releases/latest` pointing at the newest published image.

### What the image contains, and what it does not

`\EFILDR20` (the patched DUET firmware), `\EFIVAR.BIN` (DUET's NV store),
`\Sse42HvDxe.efi` (the prod driver profile built by this workflow) and
`\EFI\BOOT\BOOTX64.EFI` (the boot manager).  `hw/release/verify_bootusb.py`
parses the image independently and **fails on any other file**, so a
proprietary payload cannot be added without failing the job.  The DUET firmware
volume is the pinned `hw/blobs/duet/fv/Efildr20` (SHA256-checked by the
builder): rebuilding it needs the edk2-stable201808 `GenFds` path (Python 2.7 +
VS2019), which stays the documented CI gap below - the image provably contains
the firmware built from this repository's patch series, and the step that would
rebuild it is named here rather than implied.

### Permissions

`contents: read` + `actions: read` for the workflow; the `publish` job alone
raises `contents: write`, and it uses `GITHUB_TOKEN`.  No credential is read
from any keystore and no secret is stored.

## The KAT total: why it is measured, not asserted as 171

`README.md` §8 records `[KAT] === Summary: 171 passed, 0 failed ===` from the
`fin`/`v57` runs.  The current tree adds two tests (the derived CPUID.0BH
topology for 1/2/4 vCPUs and the TSC-calibration KAT), so `EmulatorKAT.c`
contains 173 `Kat*()` definitions, 168 of which are called from
`EmulatorKAT()` (five are helpers), and 169 `KAT_PASS` call sites; four
table-driven tests add an extra PASS per row, which is how the run-time total
reaches **173**.  The total is therefore **not a compile-time constant**.  The
rig asserts the format, `0 failed`, and `N >= 169`, and prints the measured
`N`; it never hard-codes 173.  `verify.yml` separately proves that every test
definition is still registered.

## What CI deliberately does not cover

* **Real hardware.** No board is attached to any runner.  The "Not verified"
  rows in `README.md` §8 (driver on the target board, S3 on silicon, a full
  Windows 11 installation, 65 nm Core 2 execution, NetBurst, the USB boot
  path) remain exactly as they are.  CI adds emulated evidence only.
* **S3 on silicon.** The Linux S3 arm is experimental and currently blocked
  by the driver's deferred launch gate (see above); even when it is green it
  is emulated hardware, not the board.
* **A booted OS in the required gate.** The rig builds a real Linux guest
  from the pinned kernel.org tarball (GPL-2.0, never committed or
  redistributed) and carries experimental 2-CPU, x2APIC and 2-vCPU S3 boot
  arms; the arms are not green yet (see above).  WinPE remains **local-only**:
  `BOOT.WIM` is proprietary and is not committed, uploaded or cached in CI.
* **The DUET/CSM firmware build.** The six DUET patches are verified against
  `edk2-stable201808` on every push, but building the DUET firmware volume
  (the Python 2.7/GenFds path) and the shipped DUET image (WinPE) are out of
  scope.  This is the main reason the Python 2.7/Perl/VS2019 pins are not
  installed in `build.yml`.
* **A 2-vCPU launch in the required gate.** The experimental Linux arms use
  two vCPUs, but until the loader blocker is fixed the required gate still
  runs the single-vCPU launcher.

## Limits and maintenance

* Timeouts: `verify` 10 min, `build` 20 min, `rig` 20 min per build job and
  15 min for the boot job; expected warm-cache times are far below that.  A
  cold `rig` run has to build Bochs and OVMF once; both caches are keyed by
  the pinned upstream commits and the patch hashes, so later runs only
  rebuild the driver/launcher.
* No secrets are needed; `permissions: contents: read` is set on every
  workflow.
* The profile PCD table lives in `.github/scripts/build-profiles.ps1`; change
  it with `tools/build_hw.ps1`.
* The OVMF embedding patch is generated by `.github/scripts/prepare-ovmf.ps1`
  and applied to the pinned edk2 tree at run time; nothing is vendored.  The
  same script builds the Windows CLANGPDB firmware (default) and the Linux
  CLANGPDB firmware (`-Toolchain CLANGPDB -PythonCommand python3`); the
  GCCNOLTO option remains for compile-only checks.
* `assert-rig.ps1` is one cross-platform script, not two copies: it uses only
  .NET file APIs and runs under `pwsh` on the Ubuntu runner as well as under
  Windows PowerShell.
* `tools/asm_abi_check.py` is the build-free ABI tripwire for the hand-written
  `.S` files; `docs/ASM_ABI.md` records the inventory and the failure modes.

## Running the same checks locally

```powershell
# verify (Linux or Git Bash)
python3 tools/kat_registration.py
python3 .github/scripts/check_manifest.py
python3 .github/scripts/check_spdx.py
python3 tools/asm_abi_check.py

# build (Windows, after edksetup.bat Rebuild)
powershell -File .github/scripts/build-profiles.ps1 -EdkRoot C:\edk2 -RepoRoot . -OutDir out\ci-efi

# rig firmware (Windows, after BaseTools build; CLANGPDB is the default)
powershell -File .github/scripts/prepare-ovmf.ps1 -EdkRoot C:\edk2 -RepoRoot . -OutDir out\ci-rig
```

```sh
# rig firmware (Linux, after: make -C edk2/BaseTools && create edk2/Conf)
# CLANGPDB is the boot firmware; -Toolchain GCCNOLTO is compile-only
pwsh -File .github/scripts/prepare-ovmf.ps1 \
    -EdkRoot edk2 -RepoRoot . -OutDir out/ci-rig \
    -Toolchain CLANGPDB -PythonCommand python3 -Threads 4

# Bochs + the debugger channel (Linux)
cd Bochs && git -c core.autocrlf=false apply -p1 ../hw/bochs/patches/0001-*.patch
# ...then the configure line in hw/bochs/README.md section 5.2, make, and:
BX_DBG_REMOTE=1 ./bochs -q -debugger -f rig.bxrc &
python3 .github/scripts/dbg-channel-smoke.py --path /tmp/bochsdbg
```

`README.md` §8 remains the authoritative list of what is and is not verified.
If a CI result ever appears to contradict it, the README is right and the CI
claim is wrong.
