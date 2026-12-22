# The SVM identity-map PDPT fix: a 3-GiB block in the wrong 1-GiB window

> **Fixed-defect record.**  This page records the diagnosis and fix of the
> identity-map PDPT defect; for the current state see
> [`CAPABILITIES.md`](CAPABILITIES.md) and [`CI.md`](CI.md).

**Result in one line:** the WinPE AMD-V cell failed at driver entry because
`SvmM3aBuildPageTables()` mapped only `PDPT[0]`, while the per-CPU block sat at
`0xBFB48000` - 1-GiB window **2** of the 32-bit PAE guest's own page tables.
With 1 GiB of RAM the same block fits below `0x40000000` (window 0) and the
builder works.  The builder maps the PDPTE for every 1-GiB window the block
touches, and `SvmRunIdentityMapTest()` walks the tables before `VMRUN` and
refuses by name instead of letting the guest triple-fault.

**Emulator-only.**  Every measurement here is Bochs 3.1 (`turion64_tyler`, the
K8 rev G model) under OVMF.  No AMD silicon has ever run this driver; the board
in this project is the Intel P5G41T-M LX.  A pass below is a Bochs pass.

## 1. Symptom: the WinPE AMD-V cell dies before BDS

The WinPE AMD-V boot cell (`winpe.yml`; `turion64_tyler`, 2 vCPUs, `megs: 3072`,
the OVMF WinPE firmware with the driver embedded, the 513.8 MB WinPE disk)
never reaches BDS, the console or the guest marker.  Two CI runs reported the
same failure; their artifacts (`com2_amd2.out`, `bochs_amd2.log`,
`assertion_amd2.txt`, `bochsrc_amd2.txt`) are indexed in History notes.

The driver's COM2 log ends by naming the death:

```
[Sse42Hv] SVM: SvmEnable - live EFER=0x500 saved for the restore, HSAVE_PA=0xBFB49000
[Sse42Hv] REFUSAL: stage=SVM guest shutdown step=0/0 failed=0 status=Device Error v0=0x7F v1=0xBFB4F01C v2=0xBFB52000 v3=0x80000011: guest triple-faulted (#VMEXIT 0x7F): rip=0xBFB4F01C cr3=0xBFB52000 cr0=0x80000011; guest dead, vCPU halts by name
[Sse42Hv] refusal record published (stage 14) - the boot menu can now name the reason
[Sse42Hv] SVM: CPU0 guest SHUTDOWN (#VMEXIT 0x7F) at rip=0xBFB4F01C cpl=0 cr3=0xBFB52000 cr0=0x80000011 exits=1 - the guest triple-faulted; halting this vCPU by name (recorded in the refusal record)
```

The dead guest state from the run record (Bochs debugger; the same values are in
`v0..v3` of the refusal):

| field | value |
|---|---|
| CPU | CPU0, SVM guest; CS/SS 32-bit |
| EFER | `0x1000` (SVME only) |
| EIP = CR2 | `0xBFB4F01C` = block `Code` page + `0x1C` |
| CR3 | `0xBFB52000` = block `0xBFB48000` + `0xA000` (the PAE PDPT page) |
| CR0 / CR4 / EAX | `0x80000011` / `0x20` / `0x80000011` |
| stack | `0xBFB51FF0` |
| IDT | `limit = 0` |
| exits | `1` (`#VMEXIT SHUTDOWN 0x7F`) |
| per-CPU block | `0xBFB48000`; HSAVE `0xBFB49000`; the 24-page block ends at `0xBFB60000` |

EIP is the instruction after `mov cr0,eax` in `SvmIdmapBuildGuest` - the CPUID
that is the first **fetch** after the guest turns paging on.  `CR3` is the
block's PDPT page, `CR0.PG` is set and `EAX` is the value just written to CR0.
`exits=1` says the very first exit of the run was the SHUTDOWN: no CPUID and no
HLT exit ever happened, and the guest marker was never written.

The failing gate is the **production** call site
`hw/platform/DxeMain.c:1565`: `SvmRunIdentityMapTest()` runs whenever the
deferred launch is armed.  It is **not** inside the `SSE42HV_SVM_SELFTEST`
guard, so it runs in the shipped profile, and the WinPE AMD-V cell is the first
boot arm to run it with 3 GiB of RAM (the VT-x WinPE cells never call it).
Because the dispatcher's SHUTDOWN
handler halts the vCPU by name instead of returning, the `SVM identity map:`
summary line never printed; `assertion_amd2.txt` also warns that the line is
missing, which is a consequence, not a separate defect.

## 2. Root cause: the 32-bit PAE PDPTE is selected by linear-address bits 31:30

In legacy 32-bit PAE, a 32-bit linear address is split four ways:

```
  PDPTE index = bits 31:30   -> one of 4 entries in the 32-byte PDPT page in CR3
  PDE   index = bits 29:21   -> one of 512 entries in the page directory
  PTE   index = bits 20:12   -> one of 512 entries in the page table
  offset      = bits 11:0
```

Each PDPTE therefore covers a **1-GiB window**; entry 0 covers
`0x00000000..0x3FFFFFFF`, entry 1 `0x40000000..0x7FFFFFFF`, entry 2
`0x80000000..0xBFFFFFFF`, entry 3 `0xC0000000..0xFFFFFFFF`.

`SvmM3aBuildPageTables()` (`hw/svm/Svm.c`) builds the guest's own tables for the
per-CPU block: 24 pages (`SVM_VCPU_BLOCK_PAGES`) allocated below 4 GiB as
`EfiReservedMemoryType`, holding the guest code/data/stack and the page tables
themselves.  Before this fix it wrote

```
  Pdpt[0] = PdPa | BIT0;          // only entry 0
```

and then mapped every 2-MiB region the block occupies - one PDE per region and
512 identity PTEs per region, with the single Decoy page remapped to the Data
page (`SvmM3aBuildPageTables()`).  The PDE and PTE arithmetic was right; the
PDPTE was not.  The block is placed by the firmware and can sit in any 1-GiB
window:

* **1024 MB rig RAM** (the `run-rig.sh` default): the block is below
  `0x40000000`, e.g. the `guest CR3 0x3F956000` in the M3a/M3b/identity-map
  logs.  `(address >> 30) & 3 == 0`, so entry 0 is the right entry and every
  arm passed.
* **3072 MB WinPE RAM**: the block is at `0xBFB48000`.
  `(0xBFB48000 >> 30) & 3 == 2`; entry 2 was zero.

So the first fetch at `0xBFB4F01C` after `CR0.PG` was set found a non-present
PDPTE (a `#PF`).  The identity-map guest deliberately runs with `IDTR.limit=0`
(no IDT), so the `#PF` became a `#DF`, then a triple fault, then
`#VMEXIT SHUTDOWN (0x7F)`.  The host's own identity map was never the problem -
it is at `0xBFB60000` and the log shows `host CR3 0xBFC01000 -> 0xBFB60000`; this
is the **guest's** page table.

The counterfactual is the block placement: the 1-GiB CI rigs put the block
below `0x40000000` and pass; the 3-GiB WinPE AMD-V run puts it at `0xBFB48000`
and dies with `v0=0x7F` - a real `#VMEXIT SHUTDOWN` after the guest ran
(`rip=0xBFB4F01C`, `cr3=0xBFB52000`, `cr0=0x80000011`).  A local 3-GiB
validation with the full-series Bochs (`bochs16.exe`) **passes** on the fixed
tree - block at `0xBFB48000`, `SVM identity map: PASS`, Linux `GUEST: DONE`
with `SMP-OK` (§5); `bochs.exe` attempts lacking harness patch 0011 are
invalid (§5).

## 3. Fix (`hw/svm/Svm.c`)

The change is confined to `hw/svm/Svm.c` (103 insertions, 8 deletions).

1. **Map the PDPTE per 1-GiB window.**  Inside the per-region loop,
   `SvmM3aBuildPageTables()` now writes

   ```
   Pdpt[(RegionBase[Region] >> 30) & 0x3] = PdPa | BIT0;
   ```

   instead of `Pdpt[0]` once before the loop.  `RegionBase[Region]` is the
   2-MiB-aligned base of each region the block touches, so a block that
   crosses a 1-GiB boundary gets both PDPTEs; a block inside one window gets
   only that window's.  Every PDPTE maps the same page directory (`PdPa`),
   whose PDEs are indexed by bits 29:21 - the offset inside the 1-GiB window -
   so the identity entries and the Decoy override are unchanged.  The
   builder's comment records the counterfactual explicitly.

2. **Fail closed before `VMRUN`.**  New `STATIC BOOLEAN
   SvmM3aGuestBlockMapped(SVM_VCPU *Vcpu)` walks the tables from the PDPT page
   the guest loads into CR3 (`BlockPhysical + SVM_VCPU_PDPT_PAGE * 4 KiB`),
   exactly as the CPU does: present PDPTE, present PDE, present PTE, for all
   24 block pages; the Decoy page must resolve to `Published.DataPhysical` and
   every other page to its own address.  It returns `FALSE` on the first
   missing or wrong entry.

   `SvmRunIdentityMapTest()` calls it immediately after
   `SvmM3aBuildPageTables()` and **before** `SvmIdmapBuildGuest()` / `VMRUN`.
   On failure it logs

   ```
   [Sse42Hv] SVM identity map: the guest's PAE tables do not cover the block
   at 0x%Lx (1-GiB window %u) - refusing instead of running a guest that
   would triple-fault
   ```

   at `DEBUG_ERROR`, sets `Result->Status = EFI_DEVICE_ERROR`, and returns.  The
   `DxeMain.c` gate then refuses the install with the named stage
   `SVM identity map test` instead of the guest dying in a SHUTDOWN halt.

The other callers of `SvmM3aBuildPageTables()` - the M3a memory-operand test
and the M3b paging test (`hw/svm/Svm.c`, the `SvmRunMemoryOperandTest` /
`SvmRunPagingGuestTest` paths) - get the per-window mapping from the same
builder.  They do not call the new guard; they only run in the
`-SvmSelftest` build, and the production gate is the identity-map test.  A
negative test that deliberately breaks a table and requires the guard's
refusal is not present (follow-up, §6).

## 4. Why the 1-GiB arms missed it

* `run-rig.sh` defaults to `MEGS=1024`, and the Linux AMD arms
  (`boot-linux-amd`, `boot-linux-amd-s3`) do not pass `--megs`.  The per-CPU
  block therefore always landed below `0x40000000` and `PDPT[0]` was the only
  entry needed.
* The M3a/M3b/identity-map self-tests (`docs/logs/svm-k8-m3a-com2.txt`,
  `svm-k8-m3b-com2.txt`, `SVM_DESIGN.md` §15.8) were taken on the same 1-GiB
  rigs: their guest CR3s are `0x3F956000`, i.e. window 0.
* The WinPE cells are the only required boots that use `megs: 3072`, and of the
  two only the **AMD-V** cell runs the SVM identity-map gate.  The VT-x WinPE
  cell boots the same 3-GiB machine but never calls `SvmRunIdentityMapTest()`;
  the boot-menu cell is VT-x too.  So the first 3-GiB SVM run was the first
  time the builder was asked to map a block above 1 GiB.
* `boot-amd` (3 vCPUs, `turion64_tyler`) also runs at the 1-GiB default.

## 5. Verification status

**The fix is CI-verified for the identity-map defect.**  The required WinPE S3 /
AMD-V cell shows `SVM identity map: PASS`, the deferred launch, the
ExitBootServices handoff and the guest's first `#VMEXIT code=0x72`.  The
Windows-on-SVM defects that followed are fixed, and the four-cell matrix is
**4 green / 0 red**: both WinPE cells pass all five stages (console, marker
`WINPE-CONSOLE-REACHED`, `NPROC=2`, `[AP-PARKED]` + `[AP-START]`, and the
guest's own five-marker S3 journal), and both Linux S3 cells pass.  The
verification rounds - including the intermediate red results - and their
run/commit provenance are in History notes and `docs/CI.md`.

**Local 3-GiB validation (Bochs, `turion64_tyler`, 2 vCPU, `megs=3072`,
`guest-normal.bin`, fixed firmware, `bochs16.exe`) passes.**  The block lands at
`0xBFB48000` - the same 1-GiB window 2 placement as the WinPE failure.  COM2:
`SVM identity map: PASS - host CR3 0xBFC01000 -> 0xBFB60000 (identity PML4),
guest installed CR3 0xBFB52000, cpuid=1 hlt=1 other=0, guest marker=0xC3D1D0A5`,
then `SVM: deferred launch ARMED`, `SVM: ExitBootServices handoff`, `SVM: guest
CPU pin - MADT enabled=2 of 2`, `SVM: launch guest's first #VMEXIT code=0x72`.
COM1: Linux 6.10.14 reaches `GUEST: DONE` with `processors=2` / `SMP-OK`.  A
second run of the same tree with the dispatcher fix applied
(`tmp\amd-real-os-parity\runs\amd-3gb-dispatcher-fix\`) reproduces the same PASS
+ `GUEST: DONE`.  This is a Bochs pass on the fixed tree, not CI and not
silicon.

**The dispatcher fix.**  `SvmExitDispatch()` handles the SHUTDOWN (0x7F) case
only when `ExitCode == SVM_EXIT_SHUTDOWN`; every other unhandled exit reaches
the named invalid-exit diagnostic and stops the run through the normal refusal
path.  A `VMRUN` failure (`EXITCODE 0xFFFFFFFFFFFFFFFF`) is therefore no longer
reported as "guest triple-faulted (#VMEXIT 0x7F)" and does not halt the vCPU
through the SHUTDOWN block.

**Current state of the related fixes.**  The driver relocates its image at the
entry point and runs from that one copy, so `mPagingStateProvider[]` and
`SvmPagingStateProviderOn(Vcpu)` refer to the same array the emulator reads;
`SvmEmulateAtRip()` is not wrapped in a second provider publish.
`SvmPagingStateProviderOff()` runs only in the HOST-mode branch (the guest
never ran: prepare failed / VMRUN refused), so the provider stays published for
the guest's whole life; S3 resume and the AP start path register/withdraw their
own provider around their run loops (`AsmSvmRunLoop`, which returns to the
host).  `SVM_INTERCEPT_NMI` stays armed for the guest's whole life (the KVM
shape); `SvmApVvDoorbellSettle()` only reports the resolved mask
(`[AP-VV-DB] keep`), and `SvmApHandleNmi()` classifies every NMI by the AP's
`DoorbellSeq != DoorbellAck` flag: in-flight/later rings are consumed in the
host and only a real NMI is forwarded once through `EVENTINJ`; the
capture-miss path clears only the PAUSE/RDTSC part.  For the WinPE VT-x
stage-4 boundary: images above `SizeOfImage` `0x126000` fail stage 4 at a
fixed guest point (CPU0 XGETBV, then the guest's broadcast NMI; copy at
`0xBEACE000`, original image at `0xBEBF5000..`), while `<= 0x126000` (copy at
`>= 0xBEAD0000`) passes; the dead late-copy fallback is removed from
`VmxHostPrepare()`/`SvmHostPrepare()`, bringing the WinPE-arm image back to
`SizeOfImage` `0x126000`.

**Open points from the crash rounds.**  The host-side `#GP` at `0x9D008` (the
S3-SVM wake page run as 64-bit code, after `SvmHostRestoreNmiGate()`) is a
consequence in the SHUTDOWN handler, not the cause of the guest exit.  The
1-GiB Linux AMD arms exercise window 0 only and cannot detect a regression of
the window-2 mapping; the M3a/M3b/identity-map selftests also run at 1 GiB and
the guard's false path is untested.  The local Bochs binary used for early
3-GiB attempts lacked harness patch 0011: run local AMD rigs only with a
full-series build and check `bochs.log` for `VMRUN: VMRUN intercept bit is not
set!` first.

## 6. What remains emulator-only, and follow-ups

* **Every result here is emulator-only.**  `turion64_tyler` is a Bochs model;
  no K8/K10 board has run the driver and no AMD silicon has run this fix.  The
  32-bit PAE PDPTE index (bits 31:30) is architecture, not a model behaviour,
  so the fix is not a workaround for a Bochs gap - but the captured dead state
  and any pass remain Bochs measurements.
* **The Windows side is still not an S3 proof.**  The WinPE S3 cells gate the
  guest's own ladder journal (the ladder ran and `SetSuspendState` returned
  rc=0); the guest still reports S3 unavailable and no `SLP_EN` is written.
  See `WINPE_VGPU_S3.md` and `CI.md` "The four-cell S3 matrix".
* **`viogpudo` does not bind in the measured run** - the guest enumerated
  `SUBSYS_1AF41100` while the INF requires `SUBSYS_11001AF4`; patch 0018's
  `0x2C`/`0x2E` bytes appear vendor/device swapped.  Recorded in
  `WINPE_VGPU_S3.md` as a finding; not fixed here (`hw/` untouched).
* **No >1-GiB Linux AMD arm.**  A 3-GiB variant of `boot-linux-amd` (or a
  `--megs 3072` arm) would pin the window-2 path in the required gate instead
  of leaving it to the WinPE AMD-V cell.
* **Run local AMD rigs only with a full-series build** (the `bochs16.exe` in
  `tmp\amd-real-os-parity\rig\bochs\`, or a rebuilt 18-patch `bochs.exe`), and
  check `bochs.log` for `VMRUN: VMRUN intercept bit is not set!` - its presence
  means harness patch 0011 is missing and every VMRUN is rejected before the
  guest enters.  This is the local-build trap `CI.md` already names ("A
  local-build trap that cost a round"), in a new form.
* **`SvmExitDispatch()` no longer misreports VMRUN failures as guest triple
  faults.**  The unconditional SHUTDOWN handler made the
  `OtherExits` / "unexpected #VMEXIT" path dead code, so a `VMRUN` failure
  (`EXITCODE 0xFFFFFFFFFFFFFFFF`) was printed as "guest triple-faulted (#VMEXIT
  0x7F)" and halted the vCPU.  The SHUTDOWN block is now gated on
  `ExitCode == SVM_EXIT_SHUTDOWN`; any other unhandled exit reaches the named
  invalid-exit diagnostic and stops the run through the normal refusal path.
* **The guard's refusal path has no test.**  A deliberate corrupt-table case
  would prove the new `SVM identity map: the guest's PAE tables do not cover
  the block ...` message and the refusal; only the mapping fix is exercised by
  the passing runs.
* **The M3a/M3b selftests do not call the guard** (`-SvmSelftest` only); if
  they are ever promoted, they should call it too.

## 7. Evidence index

* WinPE runs: artifacts in `tmp\winpe-artifacts\wp-13339be`, `wp-rerun`,
  `wp-adcf029`, `wp-a3438fb`, `wp-0bd941f`.  The run IDs, the commit each ran
  at, and the per-run outcome are in History notes.
* Failing WinPE AMD-V run: the artifacts of both runs are under
  `tmp\winpe-artifacts\` (the run directory is named in History notes);
  `com2_amd2.out`, `bochs_amd2.log`, `assertion_amd2.txt`, `bochsrc_amd2.txt`
  are the captured files.
* Local 3-GiB validation (**PASS - local-only**, `bochs16.exe`, fixed
  firmware): `tmp\amd-real-os-parity\runs\amd-3gb-fix-b16\` - block at
  `0xBFB48000` (window 2), `SVM identity map: PASS`, Linux `GUEST: DONE` with
  `SMP-OK`; the dispatcher-fix repetition is
  `tmp\amd-real-os-parity\runs\amd-3gb-dispatcher-fix\`.
* Earlier local 3-GiB attempts (**invalid** - see §5):
  `tmp\amd-real-os-parity\runs\amd-3gb-prefix-b16\` (never reached the driver),
  `...\amd-3gb-prefix\`, `...\amd-3gb-fix\`, `...\amd-3gb-fix-trace\`, and
  `...\amd-2cpu\` (`bochs.exe` without patch 0011; VMRUN rejected before entry).
  The full-series build is `tmp\amd-real-os-parity\rig\bochs\bochs16.exe`.
* The fix: `hw/svm/Svm.c` (`SvmM3aBuildPageTables`, `SvmM3aGuestBlockMapped`,
  `SvmRunIdentityMapTest`); the production gate: `hw/platform/DxeMain.c:1565`.
* Design context: `SVM_DESIGN.md` §12.3 (M3a guest page tables) and §15.8
  (identity-map test); `SVM_AP_START.md` (the AP/2-CPU work, not this defect).
* S3 ladder and WinPE evidence: `WINPE_VGPU_S3.md`; the four-cell matrix:
  `CI.md` "The four-cell S3 matrix".

## History notes

### Verification rounds of the identity-map fix (moved out of the body)

### Verification status as recorded then

**The fix is CI-verified for the identity-map defect (run 49913034330).**  The
local 3-GiB re-run with the full-series Bochs (`bochs16.exe`) **passed** on
2026-12-16 (below); the required CI run **49913034330** (commit `dc623d3`)
shows the identity map PASS and the guest reaching `ExitBootServices`, but the
Windows kernel then triple-faults before the console - a different defect,
whose sequence of fixes (`d6143f8` .. `8c1df88`) is recorded in "Resolution and
current state (2026-12-18)" above and in `docs/CI.md`.  The current cell result
is at the end of that section; the rows below are the history of the
identity-map defect and of the first crash diagnoses.

| verification | state |
|---|---|
| **WinPE S3 / AMD-V CI cell** (first gated run, **49913034330**) | **RED at stages 4-5; identity-map defect CI-verified.**  Stage 1-3 PASS: `SVM identity map: PASS`, `SVM: deferred launch ARMED`, `SVM: ExitBootServices handoff`, `SVM: launch guest's first #VMEXIT code=0x72`, `SVM: guest CPU pin - MADT enabled=2 of 2`; the kernel starts and 284 `RDMSR EFER` exits are logged, then the guest executes `int3` at `nt!RtlpBreakWithStatusInstruction` (RIP `0xFFFFF8057BE88AD0`, `cr3=0x1AD000`, `cr0=0x80050033`), the IDT gate is reported invalid and it triple-faults (`#VMEXIT SHUTDOWN 0x7F`); the host SHUTDOWN handler then #GPs at `0x9D008` (S3-SVM wake page, error code 0x38, run as 64-bit code).  Stage 4 (console), stage 5 (journal) FAIL and the cell is required, so the four-cell matrix is 3 green / 1 red.  A local pass of the *identity-map* fix does not cover this new Windows-on-SVM defect |
| **local 3-GiB validation, 2026-12-16** (`turion64_tyler`, 2 vCPU, `megs=3072`, `guest-normal.bin`, fixed firmware, `bochs16.exe`; `tmp\amd-real-os-parity\runs\amd-3gb-fix-b16\`) | **PASS - local-only.**  The block landed at `0xBFB48000` - the same 1-GiB window 2 placement as the WinPE failure.  COM2: `SVM identity map: PASS - host CR3 0xBFC01000 -> 0xBFB60000 (identity PML4), guest installed CR3 0xBFB52000, cpuid=1 hlt=1 other=0, guest marker=0xC3D1D0A5`, then `SVM: deferred launch ARMED`, `SVM: ExitBootServices handoff`, `SVM: guest CPU pin - MADT enabled=2 of 2`, `SVM: launch guest's first #VMEXIT code=0x72`.  COM1: Linux 6.10.14 reached `GUEST: DONE` with `processors=2` / `SMP-OK`.  A second run of the same tree with the dispatcher fix applied (`out\local-fix2-linux\`, `...\runs\amd-3gb-dispatcher-fix\`) reproduced the same PASS + `GUEST: DONE`.  This is a Bochs pass on the fixed tree, not CI and not silicon |
| **local pre-fix attempt, 2026-12-16** (`amd-3gb-prefix-b16`, pre-fix firmware + `bochs16.exe`) | **inconclusive.**  COM2 is empty and the run ends at BDS with `No bootable option or device was found`, so it yields no identity-map evidence either way.  The pre-fix counterfactual remains the WinPE CI runs' real SHUTDOWN (`v0=0x7F`, `rip=0xBFB4F01C`, `cr3=0xBFB52000`, `cr0=0x80000011`) and the 1-GiB arms' pass |
| **1-GiB Linux AMD arms** (`boot-linux-amd`, `boot-linux-amd-s3`) | required, and they exercise window 0 only; they cannot detect a regression of the window-2 mapping |
| **selftest builds** | the M3a/M3b/identity-map tests also run at 1 GiB; the new guard's false path is untested |

**Diagnostic of the new Windows-on-SVM crash, runs 49948303489 and 49957418990
(commits `90161f0`, `6a67e67`).**  The SHUTDOWN handler now dumps the guest's
descriptor-table state and, walking the guest's own page tables, the vector-3
gate.  Measured (49957418990): `Idtr=0xFFFFF80737F95000/0xFFF`,
`Gdtr=0xFFFFF80737F97FB0/0x57`, `Cs=0x10 Ss=0x0 Ds=0x2B Tr=0x0 Cpl=0`; the walk
resolves vector 3 to physical `0x3879000`
(`PML4=0x1EE063 PDPT=0x1ED063 PD=0x7FF063 PT=0x8000000003879063`, 4 KiB leaf)
and reads **`IDT[3]=0x0 0x0` and `IDT[0]=0x0 0x0`** - the IDT page is **zero**.
So the guest executes `int3` while the IDTR names a *loaded but never populated*
IDT page (with `SS=0`, `TR=0`: the early-kernel state); the `#BP` cannot be
delivered (Bochs' "gate descriptor is not valid sys seg"), the `#GP`/`#DF` also
fail, and the guest triple-faults.  The identity-map defect is not involved.
Still open: why the kernel takes this `int3` before installing its own IDT,
and why the guest's descriptor state at that point is the loader's (the VT-x
Penryn cell does not crash there).  The host-side `#GP` at `0x9D008` (the
S3-SVM wake page run as 64-bit code, after `SvmHostRestoreNmiGate()`) is a
separate consequence in the SHUTDOWN handler, not the cause of the guest exit.

**Root cause of the WinPE crash - run 49972331347, commit `70f152e`.**  The
SHUTDOWN dump read `nt!KiBugCheckData` (anchor = guest RIP - `0x488AD0`,
`+0xF21300`; the 64-qword stack then hit five 26100.1 PDB RVAs cleanly:
`KiBugCheckDebugBreak+0x12`, `KiBugCheckProgress+0x0`, `KeBugCheck2+0xFF5`,
`KiInitialThread`, `KeBugCheckCallbackListHead`) and returned
`0x5D 0xFFFFFFFF 0x1 0x100000 0x2`.  **0x5D is UNSUPPORTED_PROCESSOR** - the
x64 parameters are CPUID.1:EDX, CPUID.80000001H:EDX, CPUID.80000001H:ECX and
the prefetchw fault count.  **`SvmHandleCpuidExit` issued the raw host CPUID
(`AsmCpuidEx`) and never called the shared overlay** (`CpuidHandle`, which
`VmxExit.c HandleCpuid` calls on the VT-x path): the AMD-V guest saw the raw
K8 CPUID - no SSE4.1/4.2/POPCNT/XSAVE advertisement, no leaf-0 max raise, no
leaf-0xD/0xB synthesis, no leaf-7 mask - and Windows 11 24H2 requires
SSE4.2/POPCNT.  That is why the Penryn/VT-x cell (overlay) booted while the
AMD-V cell bugchecked before its IDT was populated.

**Attempted fix and revert (`d6143f8`, reverted in `dea2c21`).**  Routing
`SvmHandleCpuidExit` through `CpuidHandle`, plus a CR4/OSXSAVE view shadow
(`SVM_CR4_VIEW_ONLY_MASK`, CR4 read/write intercepts on the launch VMCB and
the view fed to the overlay), passed `build` and `svm-profiles` but regressed
the required Linux AMD-V arms in rig run 49980074651: `boot-linux-amd` then
triple-faulted early (`rip=0xFFFFFFFF90027AC9 cr3=0x10DBC000 cr0=0x80010033`,
guest `Idtr=0x10A05000/0x1FF` - the early-boot IDT) before printing the kernel
banner.  The revert restores the green Linux arms; the WinPE AMD-V cell stays
red for the now-diagnosed defect.  Next round: re-apply the CPUID routing and
the CR4 shadow, and find the Linux early-boot regression (the guest is still
on the boot stub's IDT when it faults; check the overlay's leaf-0/0xD answers
and the CR4 intercept handler on that path, or split the two changes and
bisect).

**Bisect (rounds 5-6).**  The CR4 read/write intercept + OSXSAVE view shadow
was re-applied *alone* (no CPUID overlay routing) in `e4a35d9`; rig run
49989902091 still failed the required Linux AMD-V arm, so **the CR4 intercept
path is the culprit, not the CPUID overlay routing** (reverted in `45f0fde`).
The failed run's COM1 shows what the CR4 intercept does to the firmware
(launch) guest right after `[AP-PARKED]`: an OVMF `X64 Exception Type 06 (#UD)`
at `RIP=0x103F1`, `CS=0x38`, `CR3=0x3F760000`, `CR4=0x668`, firmware
`GDTR=0x3F5EB000/0x47` and `IDTR=0x3BB7AE58/0xFFF`, `RSP=0x3F75F958`,
`R13=0xFFFFFFFF90027AC9` (the same RIP the guest later reports as the
triple-fault), `RBX=0x7F`, `RDI=0x8000000000000007`; then the guest dies at
`0xFFFFFFFF90027AC9` with the early-boot `Idtr=0x10A05000/0x1FF`.  The firmware
guest jumping to low `0x103F1` with `SvmExitDispatch`-shaped registers suggests
the CR4 intercept corrupts the launch guest's control flow/RIP (the `mov cr4`
handler or its decode) before the OS even starts.  Next round: fix or bypass
the CR4 intercept for the OS/launch guest (only the OS needs the OSXSAVE
shadow; the firmware guest does not), then re-apply the CPUID overlay routing
and test `rig` first, `winpe` second.

**CR4 shadow fixed and verified; the remaining block is the OSXSAVE CR4 read/
write path (rounds 8-13).**  The CR-exit trace showed the early-boot breakage
was a CR4 *read* answering `GuestCr4View = 0` while `Save.Cr4 = 0x668` (Linux
`startup_64`); `66d135d` seeds zero CR views from the live VMCB registers and
`rig` run 50003113580 is **SUCCESS** with the CR4 read/write intercept and the
OSXSAVE view shadow active.  Re-applying the CPUID overlay on top (`a839db8`)
gets the Linux guest much further - CR4 read/write at `native_write_cr4+0x6`
(`0xFFFFFFFF9003A806`) are intercepted and accepted (`0x70 <-> 0xF0`), views
match - and then it stops at the **first CR4 write carrying OSXSAVE**:
`mov cr4, rdi` with `RDI = 0x406f0` (`RDX = 0x40000`) at `native_write_cr4+0x6`
faults with `#GP` ("maybe for address 0x406f0") and panics, while the trace
ends at exit #21 (a CR4 read at `0xFFFFFFFF904F1ACE`, `cr4=0x6F0 view=0x6F0`):
no CR4-write exit for `0x406f0` was logged.  `SvmCr4Action` would accept
`0x406f0` (OSXSAVE is `SVM_CR4_VIEW_ONLY_MASK`), so the next step is to log the
`Requested` value and the `SvmCr4Action` result in `SvmHandleCr4Write` and
raise the trace cap to 64, to see whether the write exits at all.  `a839db8` is
reverted in `9369d8e`; the tree is the rig-green `66d135d` content.  Both the
Linux AMD-V arms and WinPE AMD-V are red until the OSXSAVE write is handled.

**The OSXSAVE write never reaches the handler - Bochs validates CR4 before the
SVM intercept (rounds 15-16).**  Re-applying the CPUID half with a
`SvmHandleCr4Write` verdict trace (`0a1b0b4`, reverted in `fc14421`) shows the
handler accepts every CR4 write the guest makes (`requested=0x70 / 0xF0 / 0x6F0
action=0`) and never sees `requested=0x406f0`: Bochs's `SetCR4` checks the new
value against the CPU's supported mask and raises `#GP` *before* the SVM CR4
write intercept (`edkenv/Bochs/bochs/cpu/crregs.cc:1453`, the intercept check
sits after the validation and TLB-flush paths), so a guest `mov cr4, 0x406f0`
(OSXSAVE, which a K8 cannot load) faults without a `#VMEXIT`.  Two ways out:
(a) a Bochs harness patch that checks `SVM_CR_WRITE_INTERCEPTED(4)` before the
reserved-bit validation (the VMM then decides and can inject the `#GP` itself);
or (b) do not advertise XSAVE/OSXSAVE on the SVM CPUID path - mask bits 26/27
of CPUID.1:ECX after `CpuidHandle` - so the guest never writes
CR4.OSXSAVE (SSE4.2/POPCNT stay advertised and emulated; Windows 11 24H2's
requirement is SSE4.2/POPCNT, XSAVE is optional).  (b) is the smaller change
and the one to try first: re-apply `a839db8`'s overlay routing plus a leaf-1
ECX mask, then `rig` and `winpe`.

**Fix applied, `rig` green; WinPE cells blocked by the CI runner (rounds
17-25).**  Commit `c3c7bce` routes the SVM CPUID through the shared overlay and
masks XSAVE/OSXSAVE (CPUID.1:ECX bits 26/27) off on the SVM path; SSE4.1/4.2/
POPCNT stay advertised and emulated.  `rig` run 50018399169 is **SUCCESS**:
Linux S3 VT-x and AMD-V green with the overlay active, Penryn control green.
The WinPE workflow run 50018399250 (commit `c3c7bce`) has still not produced a
cell result for AMD-V: the first attempt failed in the WinPE OVMF build
(`packages.microsoft.com` 403), the reruns failed either in the pre-clean
(`virtio-win-0.1.266.iso` locked on the runner) or in the VT-x cell at stage 4
- the guest boots (EBS, 2 CPUs, `MpInitChangeApLoopCallback() done!`, CPU1
CR3/NMI activity) but the WinPE shell/console never renders (0 text rows, no
marker, no 0xB004 I/O; Bochs ends ~209 s; the passing 49913034330 run rendered
the console at ~141 s with 95 text rows).  `c3c7bce` is SVM-only, and the
WinPE S3 / AMD-V cell with the overlay has not been measured yet.

**The VT-x stage-4 boundary is `edc9179`, not the runner/media.**
`49989902134` (`e4a35d9`, 06:12 UTC) still had the
VT-x cell green (95 text rows, marker) and the AMD-V cell ran (the early-boot
`view=0` failure); `49995899232` (`edc9179`, 06:53 UTC) is the first run whose
VT-x cell fails at stage 4, and every later one fails the same way - including
`c3c7bce`, its revert (`5af8ba8`) and the workflow after `pnputil.dll` was
dropped from the injected list.  The runner image version and the ADK
(10.1.26100.9457) are the same in both runs, so a runner/media change is not
the cause.  `edc9179`'s only delta over
`e4a35d9` is the CR-exit trace in `SvmHandleCrExit` plus `mSvmCrTraceCount`
(the S3 arm prints a different dispatch-hook address, `0xBEAE2714` vs
`0xBEAE46E4`); the failing guests stop mid-ladder after 6 (vs 11) `0xB004`
I/Os, with a guest broadcast NMI (Bochs' only NMI source: LAPIC
`APIC_DM_NMI`, the Windows stop path) and a black screen.

The local 3-GiB validation above is **not** CI, and the WinPE counterfactual is
emulator evidence like everything else here.  A local result needs the
full-series Bochs (`bochs16.exe` in `tmp\amd-real-os-parity\rig\bochs\`, or a
rebuilt 18-patch `bochs.exe`) and must show `SVM identity map: PASS` and the
Linux guest reaching `GUEST: DONE`; the `amd-3gb-fix-b16` run does both.  Check
`bochs.log` for `VMRUN: VMRUN intercept bit is not set!` first - its presence
means harness patch 0011 is missing and every `VMRUN` is rejected before the
guest enters.

**Dispatcher fix (applied in this change).**  `SvmExitDispatch()` handled the
SHUTDOWN (0x7F) case **unconditionally** after the CPUID block (introduced by
commit `8739a0d`), which made the `Stats->OtherExits++` / "unexpected #VMEXIT"
path dead code: any unhandled exit - including a `VMRUN` failure
(`EXITCODE 0xFFFFFFFFFFFFFFFF`, as the invalid local runs above showed) - was
reported as "guest triple-faulted (#VMEXIT 0x7F)" and halted the vCPU.  The
SHUTDOWN block is now gated on `ExitCode == SVM_EXIT_SHUTDOWN`; every other
unhandled exit reaches the named invalid-exit diagnostic and stops the run
through the normal refusal path.  This does not change the WinPE diagnosis
(`v0=0x7F` - a real SHUTDOWN after the guest ran).

**Resolution and current state (2026-12-18).**  Four steps, in order:

1. *The two-image provider defect is removed by construction.*  Commit
   `13339be` ("entry: relocate the image at the entry point and run from the
   copy") makes the one `EfiReservedMemoryType` copy at the first instruction
   of `Sse42HvDxeEntry`, before any other initialization, and jumps into the
   copied entry point; every later global, callback, provider array and exit
   handler lives in that one image.  `mPagingStateProvider[]` and the
   `SvmPagingStateProviderOn(Vcpu)` publish therefore refer to the same array
   the emulator reads.  `SvmEmulateAtRip()` is not wrapped in
   a second provider publish (the `0d751c8` experiment, reverted in `efa3661`).

2. *The provider experiment was reverted for a second reason: the WinPE VT-x
   layout boundary.*  Adding the provider code (or any other code) that pushes
   the WinPE-arm DEBUG OVMF image from `SizeOfImage` `0x126000` to `0x127000`
   makes the required **VT-x** cell fail stage 4 at a fixed guest point (CPU0
   XGETBV, then the guest's broadcast NMI; copy at `0xBEACE000`, original image
   at `0xBEBF5000..`), while `<= 0x126000` (copy at `>= 0xBEAD0000`) passes.
   This is measured across 20 failing and 20 passing WinPE artifacts plus both
   attempts of run 50310364969, and was first bisected on 2026-12-17
   (`edc9179` -> `979a95f`); the mechanism is unknown - the boundary is recorded
   in `docs/CI.md` "The WinPE S3 cells".  Commit `adcf029` removed the dead
   late-copy fallback from `VmxHostPrepare()`/`SvmHostPrepare()`, bringing the
   WinPE-arm image back to `SizeOfImage` `0x126000`; WinPE run **50324982783**
   (`adcf029`) then passes the VT-x cell's five stages.

3. *The AMD-V POPCNT `#UD`: the provider was cleared by the guest's first
   instruction.*  Run **50335905882** (`a3438fb`) added the walker/VMCB
   diagnostics; its AMD-V cell still failed at the `POPCNT`, and the two lines
   name the cause:
   - `SVM: first #UD state: cr0=0x80050033 cr3=0x1AD000 cr4=0x6F8 cpl=0
     efer=0x5D01` - the VMCB state at the `#UD` is the guest's own paging
     state;
   - `emu: guest-memory read failed No mapping at 0xFFFFF8037BE15290 len=8;
     state cr0=0x80010033 cr3=0xBFB60000 cr4=0x668 efer=0x1D00 cpl=0
     provider=0 pf=0x0` - the walk used the *live host* CR3 (the identity map,
     `0xBFB60000`) because the provider was NULL.
   The deferred launch is a capture: on success the instruction after the call
   to `AsmSvmLaunchGuest()` is the guest's first instruction, so the
   continuation of `SvmDeferredLaunch()` runs in GUEST mode.
   `SvmPagingStateProviderOff()` sat between the call and the host/guest mode
   check, so the guest itself cleared the slot before executing its first
   emulated instruction.  That is why the Linux arms passed (their boot path
   hits no emulated instruction) and the Windows guest failed at its first
   `#UD`.
   Fix (commit `0bd941f`): move `SvmPagingStateProviderOff()` into the
   HOST-mode branch (guest never ran: prepare failed / VMRUN refused); the
   provider stays published for the guest's whole life; S3 resume and the AP
   start path register/withdraw their own provider around their run loops
   (`AsmSvmRunLoop`, which returns to the host), unchanged.  In run
   **50348414996** (`0bd941f`) the first `#UD` is emulated and the AMD-V guest
   boots the Windows kernel to a bugcheck screen; that run's VT-x cell also
   passes all five stages (`SizeOfImage` `0x126000`, `.text` `0x56a43`).

4. *The remaining AMD-V defect: the NMI doorbell intercept was dropped too
   early.*  In run **50348414996** the AMD-V guest reached a bugcheck screen:
   `Stop code: NMI_HARDWARE_FAILURE` (0x80), with the AP started (`[AP-START]`,
   16 recorded exits).  The Bochs log shows 27 `[APIC0] Deliver NMI` in a row
   while the AP's ring loop waited for its `VV`; the capture resolved on the
   first ring (the BSP's scan was still running and the AP kept ringing), the
   old `SvmApVvDoorbellDisarm()` cleared `SVM_INTERCEPT_NMI` because every AP
   now carried a `VV`, and the pending NMI was delivered to the guest as a
   hardware NMI.
   Fix (commit `8c1df88`): keep the NMI intercept armed for the guest's whole
   life (the KVM shape); `SvmApVvDoorbellSettle()` only reports the resolved
   mask (`[AP-VV-DB] keep`), and `SvmApHandleNmi()` classifies every NMI by the
   AP's `DoorbellSeq != DoorbellAck` flag: in-flight/later rings are consumed
   in the host and only a real NMI is forwarded once through `EVENTINJ`.  The
   capture-miss path clears it too.  Result: run **50361762297**
   (`8c1df88`, 2026-12-18) is **green on both WinPE cells** - the AMD-V cell
   passes all five stages (console, marker
   `WINPE-CONSOLE-REACHED-50361762297-AMD2-11247-26510`, `NPROC=2`,
   `[AP-PARKED]` + `[AP-START]`, and the guest's own five-marker S3 journal),
   and the VT-x cell passes all five stages in the same run.  Both Linux S3
   cells are green in the same commit's rig run **50361762326**, so the
   four-cell matrix is **4 green / 0 red**.


* The identity-map PDPT defect was diagnosed and fixed on **2026-12-16**; this
  page originally carried the date `2026-12-16` in its title and an
  "Historical record" banner.
* The failing WinPE AMD-V runs were CI runs **49817971549** and
  **49842423562**, both before BDS/console/guest marker.  The artifacts of
  49842423562 are in `tmp\winpe-artifacts\49842423562\extracted\run\`
  (`com2_amd2.out`, `bochs_amd2.log`, `assertion_amd2.txt`, `bochsrc_amd2.txt`);
  that run was at commit `3fcf210`.
* The **local 3-GiB validation of 2026-12-16** with the full-series Bochs
  (`bochs16.exe`) passed on the fixed tree.  The earlier `bochs.exe` attempts
  that day lacked harness patch 0011 and are invalid (§5).
* The local pre-fix attempt (`amd-3gb-prefix-b16`, 2026-12-16, pre-fix firmware
  + `bochs16.exe`) was inconclusive: COM2 was empty and the run ended at BDS
  with `No bootable option or device was found`.
* The four-cell matrix heading cited from `CI.md` was "The four-cell S3 matrix
  (2026-12-16)" when this page was written.


## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-18 | bf7baf8 | docs: the four-cell S3 matrix is green on 8c1df88; record the two AMD-V fixes |
| 2026-12-17 | 8d2a3e5 | docs: correct the WinPE VT-x regression boundary - it starts at edc9179 |
| 2026-12-17 | 3ee8de2 | docs: record the CPUID overlay + no-OSXSAVE fix (c3c7bce), rig green, and the WinPE runner blocks |
| 2026-12-17 | e65734d | docs: OSXSAVE CR4 write never reaches the SVM handler - Bochs validates CR4 before the intercept |
| 2026-12-17 | d2c013a | docs: record the CR4 shadow verification and the OSXSAVE CR4-write block |
| 2026-12-17 | 8659427 | docs: record the CR4-intercept bisect result and the firmware #UD it causes |
| 2026-12-17 | d2577fe | docs: record the WinPE AMD-V root cause (bugcheck 0x5D, raw host CPUID) and the reverted fix |
| 2026-12-17 | b42ba78 | docs: record the Windows-on-SVM crash diagnostic (run 49957418990) |
| 2026-12-16 | 06430c3 | docs: record the first gated WinPE S3 / AMD-V run (49913034330): 3 green / 1 red |
| 2026-12-16 | dc623d3 | svm: map the PDPT entry for the block's 1-GiB window; gate SHUTDOWN on its exit code; promote WinPE S3 / AMD-V to a required CI cell |
