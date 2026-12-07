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
> driver works on the board, that S3 works, or that any OS boots.**

## Current status (2026-12-07)

These are real runs on the hosted runners, not a design description.  The tip
is **`677af95`** (PR #1, `ci/workflows`).

| gate | runner | status | evidence |
|---|---|---|---|
| `verify` | `ubuntu-latest` | **green** | run 47737785428: the five Bochs patches apply to the pinned baseline, the ASM ABI audit passes, manifest/KAT registration/SPDX/whitespace pass (~20 s) |
| `build` | `windows-2022` | **green** | run 47737785410: all five profiles compile warning-free after the ABI changes |
| `rig` | `ubuntu-latest` | **red - and now past the infrastructure failures, in the driver's guest self-test** | run 47737785462: Bochs builds and the POSIX channel smoke test passes; OVMF (CLANGPDB) builds and boots; the driver runs KAT **171/0**, reaches the deferred VMLAUNCH, and the guest workload runs.  The assertion then fails because the guest self-test reports `guest CPUID FAIL` / `guest XSAVE/topology contract FAIL`, and a `#UD` (vector 6) is taken at RIP `0x3ECA35A6` in `Sse42HvDxe` after the guest tests.  Details below. |

### Why `rig` moved off Windows

The previous `rig` job never reached a boot on `windows-2022`.  That image
ships **VS2022 14.44**, while this project pins **VS2019 14.29**.  EDK II
BaseTools built by VS2022 include a 32-bit `GenFfs.exe` that crashes with
`0xC0000005` while generating a module FFS (`S3Resume2Pei`,
`ReportStatusCodeRouterPei` were observed); the same build with the pinned
VS2019 is the one the project has always used.  Building the host tools
64-bit instead is not a drop-in fix because `VfrCompile`'s Pccts/antlr is not
64-bit clean.

That is infrastructure, not the driver.  The fix is to move the emulated boot
to `ubuntu-latest`, where:

* Bochs builds from the pinned baseline with `configure && make` and the five
  harness patches (the only Win32-bound patch, the remote debugger channel,
  was made portable - see `hw/bochs/README.md` section 3).  The POSIX socket
  protocol is exercised on every run by
  `.github/scripts/dbg-channel-smoke.py`;
* EDK II BaseTools are built natively, so `GenFfs` is a 64-bit host tool and
  the whole VS2022/32-bit failure class disappears;
* the boot is the same headless `bochs -q`.

The firmware toolchain is **CLANGPDB**, not the GCC family.  The GCC
(`GCCNOLTO`) OVMF build was tried first and it *compiles and links* - that
path proved the driver's System V ABI fixes - but its PEI/SEC exception path
reset-loops in Bochs (exception 14 at the exception-handler stack, with
`DT_TEXTREL`/read-only-section relocations in the link log).  CLANGPDB is the
toolchain every historical rig used and lld-link emits the PE directly.  The
GCC compile proof is still kept in this history (the GCC OVMF job produced
`Sse42HvDxe.efi` before the boot attempt).

`build.yml` stays on Windows because that is what produces the shipping
binaries; `verify.yml` stays on Linux.

### What the observed `rig` failure is, exactly

Run 47737785462, boot job.  COM2 shows the complete KAT suite - `[KAT] ===
Summary: 171 passed, 0 failed ===` - the driver banner, `initialising VMX`,
`launching BSP guest (VMLAUNCH, deferred)`, and the launcher's timer handoff
(`ReadyToBoot - arming the deferred handoff` then `ReadyToBoot - calling
ExitBootServices`).  VMLAUNCH succeeds and the guest self-tests run (CRC32B,
POPCNT, x2APIC MSR, PCMPEQQ, PMULLD, PEXTRD/PINSRD, MOVBE all OK, and the
hypervisor CPUID leaf is visible), but the locked guest CPUID.1 contract and
the XSAVE/topology contract fail, and the firmware's exception handler then
reports `#UD` at RIP `0x3ECA35A6` (image base `0x3EC99000`, `Sse42HvDxe`).

So the remaining blocker is **driver/rig configuration or 64-bit guest-mode
behaviour**, not the emulator build, the channel, OVMF compilation or the
handoff: the launcher/ExitBootServices interaction works.  The assertion is
correct to fail: the workflow requires the guest CPUID vendor leaf and
`guest workload done`, which did not appear.

**No CI boot result is claimed.**  CI still proves things about *emulated*
hardware only - a green `rig` check would not be a board result, an S3 result
or an OS boot result.

## The three workflows

| workflow | runner | trigger | target | what a green check proves | what it does **not** prove |
|---|---|---|---|---|---|
| `verify.yml` | `ubuntu-latest` | every push + PR | < 2 min | Bochs 5-patch and DUET 6-patch series still apply to their pinned upstream commits; `MANIFEST.sha256` parses with no duplicate paths; every KAT definition has a call site; every hand-written `.S` declares the x86-64 ABI it is written for; SPDX/licence files are present; the pushed range has no whitespace defects | nothing is compiled or executed |
| `build.yml` | `windows-2022` | pushes to `master` + PRs | < 20 min | the driver compiles warning-free as **prod, lin, diag, x2, s3test**; the five `.efi` files and their SHA256s are archived | the images are never booted; no PCD combination is exercised |
| `rig.yml` | `ubuntu-latest` | pushes to `master` + PRs | < 20 min (warm cache) | Bochs is built from the pinned baseline + the five patches with `configure && make`; the remote debugger channel is smoke-tested over the POSIX Unix socket; OVMF (built here, CLANGPDB) loads the driver as a DXE driver; the KAT battery reports its total with **0 failed**; the driver reaches its deferred launch; the `ExitBootServices` handoff VMLAUNCHes the BSP; a post-VMLAUNCH guest CPUID returns this hypervisor's own `Sse42HvDxe` signature; no triple fault / VM-entry failure / reset marker appears | **real silicon**, S3 resume, a real OS, WinPE, the USB boot path, or the DUET/CSM image |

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

Three jobs, each cached by the exact upstream input:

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
       the measured total is **171** (README §8) and the static floor is
       **167**: four table-driven tests emit one PASS per row, so the runtime
       total is legitimately higher than the call-site count.  A new KAT
       raises the floor automatically; removing a test or skipping a row
       lowers the measured total below the floor and fails.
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

## The KAT total: why it is measured, not asserted as 171

`README.md` §8 records `[KAT] === Summary: 171 passed, 0 failed ===` from the
`fin`/`v57` runs.  `EmulatorKAT.c` contains 171 `Kat*()` definitions, 166 of
which are called from `EmulatorKAT()` (five are helpers), and 167 `KAT_PASS`
call sites; four table-driven tests add an extra PASS per row, which is how
the run-time total reaches 171.  The total is therefore **not a compile-time
constant**.  The rig asserts the format, `0 failed`, and `N >= 167`, and
prints the measured `N`; it never hard-codes 171.  `verify.yml` separately
proves that every test definition is still registered.

## What CI deliberately does not cover

* **Real hardware.** No board is attached to any runner.  The "Not verified"
  rows in `README.md` §8 (driver on the target board, S3 on silicon, a full
  Windows 11 installation, 65 nm Core 2 execution, NetBurst, the USB boot
  path) remain exactly as they are.  CI adds emulated evidence only.
* **S3.** The rig performs one boot and never suspends.  A 2-vCPU S3 arm would
  need a guest that writes `PM1a_CNT` and a firmware resume path; without an
  OS payload that is not cheap, so it is not claimed.
* **A real OS / WinPE.** The rig has no guest OS.  `BOOT.WIM` is proprietary
  and is not in the repository or in CI.
* **The DUET/CSM firmware build.** The six DUET patches are verified against
  `edk2-stable201808` on every push, but building the DUET firmware volume
  (the Python 2.7/GenFds path) and the shipped DUET image (WinPE) are out of
  scope.  This is the main reason the Python 2.7/Perl/VS2019 pins are not
  installed in `build.yml`.
* **A 2-vCPU launch.** The rig uses one vCPU for determinism.  The project's
  two-vCPU/SMP paths are covered by the private rigs, not by CI.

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
