# EBS launch: boot-services / memory-map-key audit

Primary finding for the user's "it was invalid to call something we needed (an
EFI service) at ExitBootServices" concern.

Claim under test: **the deferred launch must not change the memory map inside
`ExitBootServices`, or the caller's `MapKey` goes stale and the firmware
returns `EFI_INVALID_PARAMETER`.**

Result: **the wrapper -> VMLAUNCH path is allocation-free and memory-map-inert.**
The six rigs call `GetMemoryMap` and then our hooked `ExitBootServices` and log
`[SELFTEST] ExitBootServices done` on the first attempt, with no
`[SELFTEST] ExitBootServices retry`, on every arm.  Details below.

Tree: `work\Sse42HvDxe_hw` @ `8690d82`; reference firmware DxeCore:
`work\duet\edk2-201808`.  No source changed for this audit.

> **Final-state note (2026-12-06, commit `aeeac4b`):** the shipped driver is
> now `F0C59473…FC88` and adds the VM86 HLT no-op fix
> (`out\Sse42Hv_HLT_FIX_AND_ENTRY_ATTEMPT.md`).  That fix is **not on the EBS
> path** (it lives in the VM86 `#GP` HLT handler; the EBS launch path never
> enters VM86), so every conclusion below still applies.  Re-measured on the
> final binary across the six `fin_*` rigs: `[SELFTEST] ExitBootServices done`
> on the first call and **no** retry on any arm, i.e. the memory-map key was
> still valid after the launch.  Final image: `C144E6AB…6F02`.

---

## 1. Every boot-services call from the wrapper's first instruction to `VMLAUNCH`

Entry: `DxeMain.c:2332 Sse42HvExitBootServicesHook` (installed at
`DxeMain.c:4662`).  Order of execution:

| # | call | where | can it change the memory map / key? | can it affect TPL? |
|---|---|---|---|---|
| 1 | `Sse42HvHwConsole` -> `gST->ConOut->OutputString` | `DxeMain.c:146-178`; launch milestones at `:4720-4738` | **No** (console output; the console was already used many times before EBS, so no lazy allocation remains) | no |
| 2 | `gBS->RaiseTPL(TPL_HIGH_LEVEL)` | `DxeMain.c:4779` | **No** (key is the core's memory-map generation counter; TPL is not part of it) | raises TPL to 31; restored at #8 |
| 3 | `VmxInitialize()` -> `VmxInitializeForCpu(0)` | `Vmx.c:1831/1513` | **No** (see §2: arena sub-allocations only, no gBS allocator) | no |
| 4 | `S3ResumeArm()` -> `S3BuildParkVmcs()` | `S3Resume.c:3226/2749` | **No** (`VmxHostAllocPages` = arena bump at `S3Resume.c:2870`, VMX instructions; no gBS) | no |
| 5 | `Sse42HvHwConsole` (S3 milestones) | `DxeMain.c:4900-4915` | No | no |
| 6 | `VmxHostCheckCopySync` / `VmxBenchCalibrate` | `VmxHost.c:1824`, `VmxBench.c` | **No** (CompareMem / VMX / TSC; no gBS) | no |
| 7 | `AsmVmxLaunchTrampoline(0)` -> `VmxLaunchGuestForCpu` -> `VmxSetupVmcsGuest` -> `VMLAUNCH` | `Vmx.c:1911`, `:2609` | **No** (VMCS writes / MSR lists / page-walk; no gBS) | no (asm restores the caller's context before VMLAUNCH) |
| 8 | `gBS->RestoreTPL(OldTpl)` | `DxeMain.c:4877` (guest mode, after VMLAUNCH) | **No** | restores the caller's TPL |
| 9 | `gBS->Stall` via `Sse42HvHwConsoleHold` | `DxeMain.c:186-204`; called at `:4930` only when `BootServicesIntact` (hook path) | **No** (metronome; no allocation, no map change) | no |
| 10 | `Sse42HvAcpiLateUpdate` / `Sse42HvAcpiApplyS3Policy` | `AcpiSleep.c:1390/1073`; called at `DxeMain.c:4898-4905` | **No** (ACPI table reads/writes and I/O-bitmap memory writes; `AcpiSleep.c` has **no** gBS allocation at all) | no |
| 11 | original `ExitBootServices` | `DxeMain.c:2359` | This is the firmware's own `CoreExitBootServices`; it calls `CoreTerminateMemoryMap(MapKey)` (must succeed) and then `CoreNotifySignalList`, `MemoryProtectionExitBootServicesCallback`, `gCpu->DisableInterrupt`, `ZeroMem(gBS)`, `gBS = NULL` | no |
| 12 | EBS notification (only if dispatched; normal path: after #11) | `DxeMain.c:2377` | **No** — bookkeeping only: `VmxExitSummary` (raw serial), `ApicLockX2ApicPlatform` (MSR/CPUID), `VmxHostNotifyExitBootServices` (memory sync + debug). No gBS at all. | no |

Explicitly **absent** from the launch path: `AllocatePool`, `AllocatePages`,
`AllocateZeroPool`, `FreePool`, `FreePages`, `GetMemoryMap`, `LocateProtocol`,
`HandleProtocol`, `InstallProtocolInterface`, `InstallMultipleProtocolInterfaces`,
`UninstallMultipleProtocolInterfaces`, `CreateEvent`, `CreateEventEx`,
`CloseEvent`, `SignalEvent`, `SetTimer`, `CalculateCrc32`,
`InstallConfigurationTable`, `ReinstallProtocolInterface`.  All of those are
done at **driver entry** (`DxeMain.c:3580-4675`) and are therefore included in
the loader's later `GetMemoryMap` snapshot.

The wrapper returns the firmware's status **unchanged**
(`DxeMain.c:2359-2363`: `Status = mOriginalExitBootServices (ImageHandle, MapKey); ... return Status;`),
so the caller's `[SELFTEST] ExitBootServices done` is the wrapper's status.

One deliberate resilience property: the launch is **one-shot**
(`mDeferredLaunchAttempted`).  If any call in the wrapper ever did change the
map on a future firmware (see the `ConOut` caveat below), the first
`ExitBootServices` would return `EFI_INVALID_PARAMETER`; the loader would
re-fetch the key and retry, the retry skips the launch entirely (no
console/serial/VMX work, only the saved firmware EBS) and the map is unchanged
on that pass, so the retry succeeds.  That is one retry, not a storm — the
historical "winload retries -> callback re-fires -> re-allocate -> retry storm"
(`Vmx.c:566-584`) cannot happen because the retry path allocates nothing and
does not re-launch.  The six rigs measure that no such retry occurs at all.

Caveat, measured rather than contractual: `ConOut->OutputString` is a boot
service and a firmware console *could* allocate lazily on a path it has not
used yet.  The consoles here (DUET terminal, OVMF, Clover) had already been
used extensively before EBS (driver entry prints, BDS), and the rigs show no
key change.  If a future console did allocate, the one-shot retry above
contains it.

Failure paths are also allocation-free: `Sse42HvRefuseOrFailStop` /
`Sse42HvApTeardownAll` (IPIs + VMXOFF), `VmxTeardown` (VMXOFF),
`Sse42HvPanicFatalBoot` (VGA/POST/loop).  The only `gBS->AllocatePages` /
`FreePages` left in the panic code is `Sse42HvPanicRecordInit`
(`Sse42HvPanic.c:437-490`), which is called **only at driver entry**
(`DxeMain.c:3493`), never from the launch or the panic path.

## 2. The allocator that would have changed the key — and why it can't

`VmxInitializeForCpu` allocates the VMXON region / VMCS / bitmaps / MSR lists /
host stack through `VmxHostAllocAlignedRuntimePages`
(`VmxHost.c:943-977`): a bump allocator over the `EfiRuntimeServicesData` arena
that `VmxHostPrepare` reserved **at driver entry**.  It never calls gBS.

The tree documents the exact historical defect and its removal, in
`Vmx.c:566-584`:

> "Allocate from the runtime-typed host arena (EfiRuntimeServicesData) so the
> VMXON region survives ExitBootServices. ... historically we fell back to
> AllocateAlignedPages here so the self-test path worked before VmxHostPrepare
> had run.  That fallback was REMOVED in the FIX-4 idempotency pass: the EBS
> callback path (PcdSse42HvDeferVmxonToExitBootServices=TRUE, the CloverEFI
> production profile) calls VmxInitialize from inside the ExitBootServices
> notification, where calling the gBS allocator after the OS loader has
> captured the memory-map key is undefined behaviour (it changes the key -
> winload retries - the callback re-fires - re-allocation - leak + retry
> storm).  In production VmxHostPrepare always runs at DXE entry before the EBS
> callback, so the arena is always initialised by the time we get here.  If the
> arena is genuinely exhausted we ASSERT and return OOM rather than silently
> reaching into gBS."

That is the historical spec hazard, named: **`AllocateAlignedPages` (gBS) from
the EBS path**.  The fallback is gone; our wrapper calls the same
`VmxInitialize` *before* `CoreTerminateMemoryMap`, but even there the call is
allocation-free, so the key is untouched either way.

## 3. TPL and the memory-map key

`RaiseTPL`/`RestoreTPL` change `gEfiCurrentTpl`; the memory-map key is
`mMemoryMapKey`, bumped by GCD map changes and page/pool allocations.  TPL is
not part of the key.  The wrapper restores the caller's TPL on every exit
(success and failure) before returning to the loader, and `gBS->Stall`/ConOut
do not allocate.  So the pair

```
GetMemoryMap(... &MapKey ...)
ExitBootServices(ImageHandle, MapKey)
```

still succeeds — which the rigs measure (§5).

## 4. Spec-legal shape

* The wrapper runs **inside** the caller's `ExitBootServices` call, before the
  firmware implementation does `CoreTerminateMemoryMap`.  The UEFI rule is that
  the caller's key must match the current map at that point; since the wrapper
  performs no map-changing operation, it does.
* The EBS **notification** is defined to run with the memory map already
  finalised, and firmware is not expected to change it there.  Our notification
  does bookkeeping only (no allocations).  In normal operation it does not even
  launch (the wrapper already did); only if the hook could not be installed
  does it launch, and that launch is the same allocation-free path
  (`RaiseTPL`/`RestoreTPL`/ConOut only; `Stall` skipped when
  `BootServicesIntact == FALSE`).
* The Clover `GetMemoryMap` compatibility hook (`Sse42HvCompatGetMemoryMap`,
  `DxeMain.c:2101-2142`) calls the original and ORs `EFI_MEMORY_RUNTIME` into
  the returned descriptors; it does not add/remove descriptors and passes the
  original `MapKey` through unchanged.  So even the `GetMemoryMap` the loader
  uses for its key is key-neutral.
* No protocol/event/CRC/table operations happen at EBS; they are all at entry,
  before the loader's `GetMemoryMap`.

## 5. Test: `ExitBootServices` returns success (no `EFI_INVALID_PARAMETER`)

The harness (`harness\SelfTest.c:613-637`) does exactly the spec pair:

```
GetMemoryMap(... &MapKey ...)          // re-fetched after its own pool alloc
Status = gBS->ExitBootServices(gImageHandle, MapKey);
if (!EFI_ERROR(Status)) { Serial("[SELFTEST] ExitBootServices done"); return; }
Serial("[SELFTEST] ExitBootServices retry");
```

Measured on the six final-rig runs (`symbols\kd\ebs_*\com1_*.out`):

| rig | `[SELFTEST] ExitBootServices done` | `[SELFTEST] ExitBootServices retry` |
|---|---|---|
| `ebs_kat` (OVMF 2-CPU diag) | **yes** | no |
| `ebs_lin` (OVMF 2-CPU lin) | **yes** | no |
| `ebs_x2` (OVMF 2-CPU x2APIC) | **yes** | no |
| `ebs_clov` (Clover 2-CPU) | **yes** | no |
| `ebs_s3c2` (Clover 2-CPU S3) | **yes** | no |
| `ebs_s3c1` (Clover 1-CPU S3) | **yes** | no |

So the caller's key was still valid after the wrapper's launch on every arm;
had the launch changed the map, the first call would have returned
`EFI_INVALID_PARAMETER` and the harness would have printed `retry`.
Additional corroboration: the older Windows run `bochstest\com2_w_v32b1.out:568`
shows the EBS notification firing, which can only happen after
`CoreTerminateMemoryMap(MapKey)` succeeded.

The DUET+CSM probe does not reach EBS inside its budget (BIOS-USB winload
load), so its EBS status is not measured; the wrapper and launch path are the
same code exercised by the six rigs (2-CPU and S3 included; the DUET path is
1 CPU and has no AP bring-up difference at the launch).

## 6. The timer/ReadyToBoot alternative

The user's memory is consistent with the history: the EFI service that was
invalid at EBS was the **gBS allocator (and the MP `StartupAllAPs` service)**
called from the EBS *notification* after `CoreTerminateMemoryMap`; the timer /
ReadyToBoot arming was the workaround for that.  Our design removes the need:

* all allocations, protocol/event operations, MP/AP bring-up and the relocation
  run at **driver entry** (before the loader's `GetMemoryMap`);
* the EBS path only toggles state and executes VMX (plus TPL/console/stall),
  none of which touch the map;
* therefore the timer workaround is unnecessary, and it would be unsafe now:
  a timer cannot know when the OS is about to take over, and a ReadyToBoot
  launch is before bootmgfw/winload's INT 13h I/O — exactly the hang this fix
  removes.  EBS-with-no-allocations is the clean, spec-legal shape and is what
  is implemented.

## 7. "No deferred launch exists" (V49 3.17b) — does this change the risk?

`docs\V49_AUDIT_FIXES.md:45` (3.17b) says "no deferred launch exists; the
callback only does EBS bookkeeping".  That is correct **for that commit**: the
deferral existed in v0.24–v0.25.x and was deleted by `4e7f72f` after VM86
thunks made entry arming universal.  Our change re-adds a deferred launch, so
it is new behaviour relative to v49-v57, and that part of the risk assessment
stands: the machine now depends on the OS loader calling EBS (the no-EBS edge
analysed in `Sse42Hv_EBS_DEFERRAL_AUDIT.md`).

It does **not** re-add the old spec hazard: the old deferral's defect was
notification-dispatch + gBS allocation inside the callback; the new trigger is
the function wrapper, every allocation is at entry, and the launch path is
measured to leave the key valid.  The new behaviour is therefore less risky
than the v0.24 design and more risky than entry arming only in the no-EBS
case — not in the memory-map case.

## 8. "EBS never called" (unchanged from the previous audit)

If EBS is never called: BSP native (no VMLAUNCH), **APs already virtualized and
parked**, MADT rewritten, `S3ResumePrepare`/FACS/PI dispatch registered but
`S3Armed=FALSE`, hooks/protocol installed.  That is **fail-open and
half-virtualized**, not the old all-bare-metal failure.  The supported chains
(bootmgfw/winload, Linux EFI stub, harness) call EBS; Clover calls the function
even though it never delivers the notification (measured).  No safe
ReadyToBoot/timer launch fallback exists; the only true guarantee is deferring
AP bring-up into the same pre-EBS hook (1–2 days + full re-verification),
already proposed in `Sse42Hv_EBS_DEFERRAL_AUDIT.md` §4d.

## 9. Verdict

**No memory-map change inside `ExitBootServices`.**  The launch path is
allocation-free, does not install/close events or protocols, does not call
`GetMemoryMap`/`LocateProtocol`/`HandleProtocol`/`CalculateCrc32`, and only
raises/restores TPL and writes console/serial/VMX state.  The historical
`AllocateAlignedPages`-at-EBS fallback is explicitly removed
(`Vmx.c:566-584`), and the six rigs measure `ExitBootServices` returning
success on the first attempt.

Residual risks are the ones already reported: (a) no-EBS half-virtualized
state (new, not the old hazard; AP deferral is the true fix), and (b) the DUET
path's own EBS status is not measured because the probe does not reach EBS.
The spec-level hazard the user remembers is **not** re-created.
