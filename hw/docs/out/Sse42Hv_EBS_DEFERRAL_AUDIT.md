# EBS deferral: historical-failure audit

Audit of commit `8690d82` (defer the BSP VMLAUNCH to ExitBootServices) against
the two historical failure modes the user remembers: (1) "launching at
ExitBootServices was tried earlier and failed", (2) "ExitBootServices is never
called by Clover", plus the ACPI/RSDP-availability question.

Auditor's tree: `work\Sse42HvDxe_hw` @ `8690d82`; reference EDK2:
`work\duet\edk2-201808` (the DUET/Clover-class DxeCore).
No source was changed for this audit; the verified driver/image hashes of
`Sse42Hv_DUET_csm_ebs_README.md` remain valid.

> Companion (primary for the memory-map-key question):
> `out\Sse42Hv_EBS_BOOTSERVICES_AUDIT.md` — every boot-services call on the
> EBS launch path, its memory-map effect, and the measured
> `[SELFTEST] ExitBootServices done` / no-retry evidence.  Conclusion: the
> launch path is allocation-free and map-inert.
>
> **Final-state note (2026-12-06, commit `aeeac4b`):** EBS deferral is the
> shipped design (`PcdSse42HvLaunchAtEntry=FALSE`).  The entry-time launch was
> re-tested with the new VM86 HLT no-op fix and still does not complete
> bootmgfw: after the HLT the SeaBIOS INT 13h handler performs its own
> `LIDT/LGDT/mov cr0` protected-mode switch, which the VM86 thunk model treats
> as the thunk exit (Bochs panic).  The HLT fix is kept (KAT-pinned), the
> entry-time path stays behind the PCD as an experiment, and the no-EBS
> half-armed analysis below is unchanged.  See
> `out\Sse42Hv_HLT_FIX_AND_ENTRY_ATTEMPT.md`.

---

## 1. The earlier attempt — what the repository actually records

There were **two** previous EBS/arming experiments, and they failed for two
different reasons. Both are in the history of `work\Sse42HvDxe_hw`
(and `work\Sse42HvDxe`, which shares the history up to v56).

### 1a. v0.24.0: deferral to the EBS *notification* (Clover workaround)

Introduced with `PcdSse42HvDeferVmxonToExitBootServices` (present in the
baseline snapshot `6201254`; documented in `Sse42HvDxe.dec` at `4e7f72f^`).
The DEC text is explicit about the intent:

> "Defer VMXON + the guest launch to the ExitBootServices callback (v0.24.0
> CloverEFI adaptation). TRUE: the DXE entry point does every safe preparation
> (CPU detection, ACPI scan, host-block relocation, APIC-ID map, AP park-VMCS
> build, S3 dispatch hook registration) but defers the actual VmxInitialize /
> VmxLaunchGuest / StartupAllAPs to the ExitBootServices notification."
>
> "By ExitBootServices() the CPU is permanently in 64-bit Long Mode with
> paging, and CloverEFI will never again make a Real-Mode BIOS call.
> Launching VMX there is the only correct place for a UEFI-over-Legacy-BIOS
> environment."
>
> "The downside is that no exit path runs between ExitBootServices and the OS
> loader's first emulated instruction, so any #UD that fires before the
> host-block relocation has been wired into HOST_RIP would land in freed
> boot-services memory.  The relocation is therefore completed in the
> ExitBootServices callback itself (not deferred) ..."

Commit `722dada` ("fix: arm VMX at ReadyToBoot - the deferred EBS callback was
never dispatched", 2026-11-25) records the failure:

> "Root cause of every 'guest sees raw CPUID / no x2APIC / no CPUID traces'
> symptom: the guest was booting BARE METAL, because VMX was never armed.
> Mechanism ... CoreExitBootServices -> CoreNotifySignalList ... -> CoreNotifyEvent,
> which does NOT call the notify function - it only does
> InsertTailList(&gEventQueue[NotifyTpl]) and sets gEventPending.  The notify
> runs later, from CoreDispatchEventNotifies, on TPL unwind (CoreRestoreTpl).
> The Bochs harness boots the kernel from a TPL_CALLBACK timer and, after
> gBS->ExitBootServices returns, jumps straight into the kernel without ever
> unwinding TPL.  So the driver's deferred-VMXON ExitBootServices callback was
> queued and never dispatched - the hypervisor stayed dormant and Linux ran on
> bare metal."

The fix at the time was to arm at **ReadyToBoot** for non-Clover firmware and
keep the EBS deferral for Clover (`1c3439c`, "runtime CloverEFI
autodetection"):

> "CloverEFI -> defer VMXON to ExitBootServices (it thunks to 16-bit Real Mode
> during the boot menu and disk reads ...). anything else -> arm at
> ReadyToBoot (OVMF, real UEFI, unknown; none of them thunk, and this is the
> only point that works in the Bochs harness)."

Commit `4e7f72f` later deleted the whole deferral machinery because
`SSE42HV_VM86_REALMODE_THUNKS` made entry-time arming universal; the commit
message lists exactly what the deferred branch did:

> "the deferred-launch branch of the ExitBootServices callback (VmxInitialize /
> StartupAllAPs / VmxLaunchGuest re-run at EBS)"

**Failure mode (1) is therefore the notification dispatch, not ACPI and not a
timing race.**  EDK2 queues the notification and only runs it on a TPL unwind
(`CoreRestoreTpl`: `if (PendingTpl <= NewTpl) break; CoreDispatchEventNotifies`).
An OS loader calling EBS at `TPL_APPLICATION` (4) gets the queued
`TPL_CALLBACK` (8) notification dispatched by `CoreReleaseEventLock`'s restore
to 4; a caller at `TPL_NOTIFY` (16) does not; and Clover never delivers the
notification at all (measured: `34ce8b9`, "Clover's runtime variable driver
calls gBS->RaiseTPL/RestoreTPL after ExitBootServices ... its UefiRuntimeLib
EfiAtRuntime flag is only set by the ExitBootServices notification, **which
this firmware never delivers**").

### 1b. The allocation/lifetime race inside the EBS callback

The same deferred design ran `VmxInitialize` (first-time VMXON region / VMCS /
bitmap allocation), `VmxHostPrepare`'s relocation (in v0.24.0) and
`StartupAllAPs` from the callback.  EDK2 calls
`CoreTerminateMemoryMap(MapKey)` **before** `CoreNotifySignalList`:

```
work\duet\edk2-201808\MdeModulePkg\Core\Dxe\DxeMain\DxeMain.c:
  gTimer->SetTimerPeriod (gTimer, 0);
  Status = CoreTerminateMemoryMap (MapKey);          <-- map terminated
  ...
  CoreNotifySignalList (&gEfiEventExitBootServicesGuid);  <-- our callback runs here
```

so every gBS allocation in the callback is undefined/failed, and the
boot-services image is about to be reclaimed.  The code still carries the
scars, e.g. `Vmx.c`:

> "the second must NOT re-allocate (which would leak the first arena
> sub-alloc AND, if the arena is exhausted, fall through to the
> AllocateAlignedPages gBS path inside the EBS callback - undefined
> behaviour)."

This is the "race" the user remembers: **allocation/boot-services lifetime**,
not ACPI table availability.

### 1c. ACPI timing: never an EBS problem

The deferred path's own comment (`722dada^:1410`) says:

> "The ACPI scan, host-block relocation, APIC-ID map, S3 dispatch hook and
> park-VMCS build all ran at DXE entry; what was deferred is the actual VMXON +
> AP bring-up + BSP launch."

The ACPI *sleep-state* scan did defer, but to **ReadyToBoot** (tables are
published during BDS), not to EBS: the log line
`ACPI sleep scan deferred to ReadyToBoot - retrying` is about the RTB retry.
So "ACPI tables not available" is a genuine historical observation, but it
belongs to the entry/RTB scan, not to the EBS launch.

---

## 2. How the new placement differs, failure mode by failure mode

| old failure | old code | new code (`8690d82`) | evidence |
|---|---|---|---|
| EBS notification never dispatched | launch inside `gEfiEventExitBootServicesGuid` notify | launch inside a **gBS->ExitBootServices wrapper**, before the firmware implementation; notification kept only as a fallback/bookkeeping | hook fires in all measured chains, notification does **not** (see §4) |
| gBS allocation after the memory map was terminated | `VmxInitialize`/`VmxHostPrepare`/`StartupAllAPs` in the notify | every allocation and relocation at **entry**; the launch uses only the preallocated runtime arena / reserved pages; only `RaiseTPL`/`RestoreTPL`/`Stall`/`ConOut` in the launch | §3 audit |
| ACPI tables taken at EBS | ACPI scan at entry, policy at RTB/entry | ACPI scan at entry + RTB as before; the launch only *reads/patch* the ACPI tables it already recorded, and does so **before** the firmware's `ExitBootServices` runs | §3, §4 |

The **trigger semantics** are the key difference: the wrapper executes
*before* `CoreExitBootServices` calls `CoreTerminateMemoryMap`, so boot
services, the timer and the ACPI tables are all still valid; the old
notification ran after the termination.

The hook is installed at driver entry, i.e. before any OS loader image exists,
so no loader can hold a pre-patch cached copy of the service pointer.  It is
installed in the BootServices table the loader receives through the System
Table (`DxeMain.c:4656-4662`); the loader's later `gBS->ExitBootServices(...)`
therefore lands in the wrapper.  The Clover post-EBS boot-services repair
copies the table *including* this pointer (`Sse42HvArmBootServicesRepair`,
`DxeMain.c:4675`); a post-EBS caller would re-enter the wrapper, find
`mDeferredLaunchAttempted == TRUE`, skip the launch and call the original
DxeCore EBS again — a spec violation by such a caller, but it cannot launch
twice.

---

## 3. ACPI / structure audit of the launch path

Launch entry point: `DxeMain.c:4697 Sse42HvDeferredLaunch()`.  It is called
from `DxeMain.c:2332 Sse42HvExitBootServicesHook()` **before**
`mOriginalExitBootServices()` (the firmware `CoreExitBootServices`), or from
the notification fallback (`DxeMain.c:2392`, only if the hook could not be
installed).

### 3a. Everything the launch consumes, where it came from, lifetime

| object | acquired | storage/lifetime | used at launch as | EBS-safe? |
|---|---|---|---|---|
| driver image code/data (`gVmxContext`, `mS3Plan`, `mDeferredLaunch*`, `mTables[]`, `mApicIdToCpuIndex`) | LoadImage at entry | EfiLoaderCode/BootServicesCode (driver image) | read/write during the launch, **before** the firmware EBS call | yes: the launch runs before the original EBS; the image stays mapped until the OS frees boot services after EBS |
| relocated image copy + per-CPU arena (VMCS, VMXON, bitmaps, host stacks, host GDT/TSS/IDT, identity PDPT) | `VmxHostPrepare` at entry | `EfiRuntimeServicesCode` / `EfiRuntimeServicesData` (`VmxHost.c:27-31`) | `VmxInitialize`, `VmxSetupVmcsGuest`, later the VM-exit path | yes: reserved at entry, never freed by EBS |
| `gVmxContext` copy / scalar publishes | `VmxHostSyncCpuState`/`VmxHostSyncScalar` | relocated runtime copy | `VmxHostCheckCopySync` | yes |
| S3 park slots, wake page, low pages, self-start stubs | `S3ResumePrepare`/`S3WakeChainPrepare`/self-start prep at entry | `EfiReservedMemoryType` (`S3Resume.c:814,854,1565,1628,2686`) | `S3ResumeArm`/`S3BuildParkVmcs`, FACS wake block | yes |
| `mS3Plan` (park page addresses, ApCount, Path flags) | `S3ResumePrepare` at entry | module .data (driver image) | `S3ResumeArm` | yes, pre-EBS |
| FACS address/version, PM1a/PM1b ports, `\_S3` facts | `S3WakeChainPrepare` / `Sse42HvAcpiScanAndPatch` at entry (and RTB retry) | module .data / `gVmxContext` / relocated copy | `S3ResumeArm`, `Sse42HvAcpiApplyS3Policy`, IO-bitmap re-arm | yes, scalars/pointers pre-EBS |
| `mTables[]` (DSDT/SSDT pointers) | `Sse42HvAcpiScanAndPatch` at entry/RTB | module .data, pointing into firmware ACPI tables (`EfiACPIReclaimMemory`/ROM) | `Sse42HvAcpiApplyS3Policy`, `Sse42HvAcpiLateUpdate` | yes: ACPI tables are not freed by EBS; the launch runs before the original EBS |
| RSDP / MADT | `gST->ConfigurationTable` read at the launch (final gate) | ACPI reclaim / firmware memory; gST is runtime | `Sse42HvMadtListProcessors` (`MadtX2Apic.c:1526`) | yes, pre-EBS; gST/config table are not cleared until after the notify returns |
| rewritten MADT (`NewMadt`) | `Sse42HvMadtExposeX2Apic` entry/RTB | `EfiACPIReclaimMemory` (`MadtX2Apic.c:975-989`, explicitly not boot-services) | final gate reads it | yes |
| MP services pointer, APIC IDs, AP contexts | entry (`VmxInitApicIdMap`, `MpServices->GetProcessorInfo`) | module .data / `gVmxContext` (driver image) | final gate, launch bookkeeping | yes, pre-EBS |
| `mOriginalExitBootServices` | entry, saved from `gBS` | function pointer into DxeCore | the hook calls it after the launch | yes: DxeCore is resident |
| EBS/RTB events, protocol handle, map-compat hook | entry | driver image / gBS table | not used by the launch | n/a |

### 3b. Boot services actually called by the launch

`grep` over the launch region (`DxeMain.c:4700-4960`) and its callees:

* `gBS->RaiseTPL` / `gBS->RestoreTPL` — legal before and during
  `CoreExitBootServices`; no allocation. (`DxeMain.c:4791,4798,4853,4875,4889`)
* `gBS->Stall` — only in `Sse42HvHwConsoleHold`, and only when
  `BootServicesIntact` is TRUE (the hook path, before EBS); skipped in the
  notification fallback. (`DxeMain.c:4930-4937`)
* `gST->ConOut->OutputString` — console milestones; gST is runtime and its
  ConOut is cleared only *after* the notifications return.
* **No** `AllocatePool`/`AllocatePages`/`FreePool`/`FreePages`/`LocateProtocol`
  anywhere in `Sse42HvDeferredLaunch`, `VmxInitialize`, `S3ResumeArm`,
  `S3BuildParkVmcs`, `VmxHostCheckCopySync`, `Sse42HvAcpiApplyS3Policy`,
  `Sse42HvAcpiLateUpdate`, `S3ResumeFinish`, `VmxHostNotifyExitBootServices`
  (grep evidence: `Vmx.c` has zero live gBS calls; `S3Resume.c`'s gBS calls are
  all in `S3ResumePrepare`/wake-chain/entry helpers; `AcpiSleep.c` has no gBS
  allocation at all; `AcpiSleep.c`/`MadtX2Apic.c` only read
  `gST->ConfigurationTable`).
* The post-EBS bookkeeping (`Sse42HvExitBootServicesBookkeeping`, called after
  `mOriginalExitBootServices` returns) uses only raw serial, MSRs/CPUID and
  `VmxHostSyncScalar` — no gBS (hardened by `1c85c6d`, "the DRBG seed fallback
  cannot call boot services after ExitBootServices").

**To be precise about the requirement "nothing ACPI may be consumed at the
launch":** the launch *does* read ACPI — the final MADT gate
(`Sse42HvMadtListProcessors` via the RSDP in `gST->ConfigurationTable`) and the
S3 policy (`mTables[]` DSDT/SSDT pointers).  What matters is *when*: both run
in the wrapper **before** `mOriginalExitBootServices()` calls
`CoreTerminateMemoryMap`/zeroes gBS, so the tables are live and the RSDP slot is
the same one the loader has already read.  They are not boot-services
allocations: the MADT rewrite is `EfiACPIReclaimMemory` (`MadtX2Apic.c:975-989`),
the DSDT/SSDTs are firmware/ACPI-reclaim tables, and `gST` is runtime memory.
The launch is therefore "ACPI-valid", not "ACPI-free".  Making it literally
ACPI-free would mean moving the final gate to ReadyToBoot — but on Clover
ReadyToBoot never fires (measured), so that gate would then never run; the
current placement is the only one that works on both chains.

### 3c. Measured proof that the ACPI tables are live at the launch
On Clover, **ReadyToBoot never fires** (the callback line
`ReadyToBoot: callback entered` is absent from `symbols\kd\ebs_clov\com2_ebs_clov.out`),
yet the launch-time ACPI policy runs and the S3 cycle works:

```
[Sse42Hv] ACPI sleep-state scan: 2 DSDT/SSDT table(s), _S3 found=1 ...
[Sse42Hv] S3 ARMED (wake chain): ... 2 CPU(s)
[Sse42Hv] launching BSP guest (VMLAUNCH, deferred)...
[Sse42Hv] ACPI S3 policy: ARMED - \_S3 KEPT ...
[Sse42Hv] VmxHost: ExitBootServices seen - exit path runs from relocated image ...
```

and the guest reaches `S3INIT: WAKE-OK` (2-CPU and 1-CPU rigs).  That is the
ACPI policy being applied from the final armed state *at the EBS hook*, with
the tables still valid — the exact case the old code would have had to arm at
ReadyToBoot for.

**Audit verdict:** nothing in the launch path consumes a boot-services-lifetime
allocation, and the only ACPI reads/writes happen before the firmware's
`ExitBootServices` runs.  The launch is ACPI-safe.

---

## 4. "ExitBootServices is never called"

### 4a. What the notification does on each chain (measured/source)

| chain | calls `gBS->ExitBootServices`? | is the EBS notification dispatched? | our hook fires? |
|---|---|---|---|
| Bochs Linux harness (OVMF) | yes (`SelfTest` `ExitBootServicesNow`, retry loop) | **no** — called from a `TPL_NOTIFY` timer (`PendingTpl 8 <= NewTpl 16`), measured: `ExitBootServices callback FIRED` absent, `gBS->ExitBootServices hooked` present | yes (`ebs_kat`) |
| Bochs Linux harness (Clover) | yes (same harness, Clover's DxeCore `CoreExitBootServices` runs and zeroes gBS — measured in `34ce8b9`) | **no** — Clover never delivers it (34ce8b9); measured: callback line absent | yes (`ebs_clov`) |
| `bootmgfw`/winload (Windows) | yes (Windows always calls EBS before transferring to the kernel) | **yes** at `TPL_APPLICATION` (event-lock restore to 4 dispatches the TPL_CALLBACK notification) — measured earlier in this workspace: `bochstest\com2_w_v32b1.out:568 ExitBootServices callback FIRED` | yes (hook runs before the notification anyway) |
| Linux EFI stub (production) | yes (`efi_exit_boot_services`, retries on map-key change) | expected yes (called at `TPL_APPLICATION`) | yes |
| GRUB | yes (`grub_efi_exit_boot_services`) | not measured; expected yes at `TPL_APPLICATION` | yes |
| Clover **legacy** handoff / any non-UEFI jump | **no by definition** | no | no |

The important historical correction: Clover does call the *function*
(`CoreExitBootServices` runs, zeroes the gBS table, and the boot-services repair
is needed — `34ce8b9`), it just never delivers the *notification*.  The old
deferral depended on the notification; the new one depends on the function.

### 4b. State if EBS is never called (current design)

Entry completed all of the following before returning:

| one-time action | state if EBS never called | harmful? |
|---|---|---|
| CPU gate / all KATs | passed (refusals returned earlier) | no |
| AP bring-up (`StartupAllAPs` + self-start SIPI) | **APs are in VMX non-root, parked** (WAIT_FOR_SIPI / MP park loop) | **yes — split brain** |
| MADT rewrite (x2 profile) / truncation | applied | potentially: advertises the virtualized APs |
| `MpServices`/APIC map | built | no |
| `VmxHostPrepare` (relocated image, arena) | allocated, runtime-typed | no (small reserved memory) |
| `S3ResumePrepare` / FACS cache / PI dispatch registration | allocated/registered, `S3Armed` still FALSE | S3 not armed, but if the ACPI policy is pending `\_S3` may still be offered; a sleep would reach the chipset with no trap |
| runtime-map compat / boot-services repair | armed (Clover only) | no |
| protocol + events + EBS hook | installed | no |
| BSP | **native, no VMXON/VMLAUNCH** | the OS runs without the SSE4.2/POPCNT/AES emulation the gate exists to provide |

So the no-EBS state is **fail-open and half-virtualized**: native BSP, virtualized
APs.  This is *not* the old failure (bare metal on all CPUs), but it is a
defined risk that the old entry-time launch did not have and that the very old
deferred design avoided by bringing the APs up only at EBS.

### 4c. Why a ReadyToBoot/timer launch is not the fallback

* **ReadyToBoot is too early.** EDK2's BDS signals it immediately before
  starting the boot option (`MdeModulePkg/Library/UefiBootManagerLib/BmBoot.c`,
  `EfiSignalEventReadyToBoot()`), i.e. before the launcher and before
  `bootmgfw`/winload do their INT 13h reads.  Launching there is exactly the
  bug `8690d82` fixes; the DUET CSM trace proves the thunk after VMLAUNCH
  hangs in the VM86 HLT park.
* **A timer cannot distinguish "still loading" from "will never call EBS".**
  The DUET/winload path takes >16 minutes of emulated BIOS USB before EBS; a
  timeout that fires earlier would launch mid-I/O (recreating the hang), and
  one that fires later does not protect anything.
* The EBS notification is not a fallback for the same reason it failed
  historically: it is queued and dispatched only on a TPL unwind (measured
  absent on Clover and on the harness; present on Windows).

### 4d. The only true guarantee, and why it is not cheap

The old design's no-EBS state was fully native because the **APs were also
brought up at EBS**.  Restoring that guarantee means moving AP bring-up into
the same pre-EBS hook.  That is not a small change:

1. `StartupAllAPs`/MP services are firmware-owned and may allocate (the EDK2
   `FailedCpuList` path allocates; our call passes NULL, but a firmware MP
   service is not contractually allocation-free).  Today that happens at
   entry, before the loader's `GetMemoryMap`; moved into the
   `ExitBootServices` wrapper it happens *after* the loader's `GetMemoryMap`,
   changing the map key and making the first `ExitBootServices` return
   `EFI_INVALID_PARAMETER`.  Windows and the Linux stub retry, but it is a
   boot-visible regression and the old design only "worked" because it ran
   after `CoreTerminateMemoryMap`, where allocation fails instead.
2. The allocation-free alternative is to start **every** AP with the existing
   INIT-SIPI-SIPI self-start stub at the EBS hook (the firmware APs are idle in
   their own HLT; INIT-SIPI starts them at our vector).  It reuses tested
   self-start code, but changes the AP bring-up mechanism for firmware APs on
   OVMF/Clover and needs its own rig round (2-CPU + S3), plus the S3 park/self-
   start state machine has to accept a second lifecycle.
3. The launch gate, MADT rewrite and `S3ResumePrepare` ordering all assume the
   AP set is final at entry; moving them is a multi-file change with a full
   six-rig + DUET re-verification.

Estimate: 1–2 engineer-days plus a full re-verification cycle; not a "cheap"
fallback, and it would re-open the deferred-AP fragility the project already
paid for.  It is the right follow-up if legacy (non-EBS) boots with the driver
loaded must be supported.

### 4e. Cheap partial guard (proposal, not shipped)

If a guard is wanted without the refactor, the smallest bounded one is:

* mark `mExitBootServicesPending` when the launch starts and
  `mExitBootServicesSeen` when the firmware `ExitBootServices` returns;
* in the AP SIPI handler (`SipiEmulateAndLaunch`), if an **OS-style** SIPI
  arrives while `!mExitBootServicesSeen` and the launch has not run, fail
  closed (loud POST/panic) instead of silently launching the AP into a
  native-BSP machine.  This turns the silent split into a defined stop, but it
  needs a synthetic no-EBS test (there is no such rig today) and does not make
  the BSP non-virtualized.  Not shipped here: every path in the six rigs and
  the DUET probe calls EBS, so the guard would be untested code in the boot
  path.

---

## 5. Verdict

1. **The historical failure is not re-created.**  The old failure was the
   ExitBootServices *notification* being queued and never dispatched (Bochs
   harness) and never delivered at all (Clover), which left the guest bare
   metal.  The new trigger is the `gBS->ExitBootServices` function wrapper, so
   it fires whenever the loader calls EBS, even on Clover, and it runs before
   `CoreTerminateMemoryMap`, so the second old failure (gBS allocation /
   relocation after the map was terminated) cannot happen.  All allocations and
   the relocation are at entry.
2. **ACPI is not taken at EBS.**  The scan and FACS/PM1 state are acquired at
   entry/ReadyToBoot; the launch only *reads/patch* the already-recorded ACPI
   tables, and does so before the firmware's EBS.  Measured on Clover, where
   ReadyToBoot never fires yet the launch-time S3 policy is applied and the S3
   cycle reaches `WAKE-OK`.
3. **If EBS is never called, the machine is fail-open and half-virtualized**
   (native BSP, parked VMX APs, MADT rewritten, S3 plan prepared but unarmed,
   hooks/protocol installed).  This is a real edge, newly introduced relative
   to the entry-time launch and relative to the very old "everything at EBS"
   design.  The supported chains (bootmgfw/winload, the Linux EFI stub, the
   Bochs harness) all call EBS through the table and are covered; a legacy
   handoff that bypasses UEFI is not.  No time-based fallback is safe: a
   ReadyToBoot/timer launch recreates the post-VMLAUNCH-thunk hang that
   `8690d82` fixes.  The only true guarantee is to defer AP bring-up into the
   same pre-EBS hook (1–2 days + full re-verification); recommended as the
   next step if legacy boots must be supported, with the allocation-free
   INIT-SIPI variant preferred.

---

## 6. References

* `722dada` — "arm VMX at ReadyToBoot - the deferred EBS callback was never
  dispatched" (notification-queue mechanism, bare-metal measurement).
* `1c3439c` — Clover autodetection; Clover deferred to EBS, non-Clover armed
  at ReadyToBoot because the harness never unwinds TPL.
* `4e7f72f` — removes the deferral; lists the deferred branch
  (`VmxInitialize`/`StartupAllAPs`/`VmxLaunchGuest` at EBS).
* `34ce8b9` — Clover never delivers the EBS notification; its runtime driver
  still calls gBS after EBS; DxeCore zeroes the table (proves the function is
  called on Clover).
* `1c85c6d` — post-EBS gBS use in the DRBG fallback removed.
* `Sse42HvDxe.dec` at `4e7f72f^` — the original PCD rationale (quoted above).
* EDK2 `CoreExitBootServices` — `CoreTerminateMemoryMap` before
  `CoreNotifySignalList`; `CoreRestoreTpl` dispatch condition
  (`PendingTpl <= NewTpl` → break); TPL constants 4/8/16/31.
* Current code: `DxeMain.c:2332` hook, `:4697` deferred launch, `:4662` hook
  install; `Vmx.c:1528-1536` idempotency/undefined-allocation comment;
  `VmxHost.c:27-31` runtime memory types; `MadtX2Apic.c:975-989` ACPI-reclaim
  MADT; `S3Resume.c` reserved-page allocations.
* Rig evidence: `symbols\kd\ebs_kat\com2_ebs_kat.out`,
  `symbols\kd\ebs_clov\com2_ebs_clov.out`,
  `symbols\kd\ebs_s3c2\com2_ebs_s3c2.out` (hook fired, notification absent,
  launch-at-EBS lines, `S3 ARMED`, `WAKE-OK`), and
  `bochstest\com2_w_v32b1.out:568` (Windows notification fired).
