# Handoff: CloverEFI + ISO boot testing

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


State of the tree, configuration matrix, and what to expect in the next phase.

## The shipping driver

`out/Sse42HvDxe_RELEASE.efi` — 148,832 bytes, sha256 `6D25C364BF64337D...`,
built with the production PCDs:

| PCD | value | meaning |
|---|---|---|
| `PcdSse42HvS3Enable` | TRUE | S3 armed (hook registered, `\_S3` kept) |
| `PcdSse42HvDeferVmxonToExitBootServices` | **TRUE** | production: VMXON at ExitBootServices |
| `PcdSse42HvTestTriggerS3` | FALSE | rig-only S3 trigger, off |
| `PcdSse42HvTestVmxonAtReadyToBoot` | FALSE | rig-only arming hook, off |

Both test hooks (the last two) are FALSE, so this is the configuration to load
from Clover and to use for the Linux / WinPE ISO runs.

## What is proven in the rig (2 CPUs, OVMF, Bochs)

* VMXON / VMPTRLD / VMCS programming, VMLAUNCH, `#UD` -> emulate -> VMRESUME
* 13/13 guest instruction tests in VMX non-root, including the x2APIC MSR path
* CPUID virtualization (SSE4.1/SSE4.2/POPCNT/x2APIC exposed; VMX/MOVBE hidden)
* AP bring-up: both CPUs in VMX non-root
* MADT rewritten to x2APIC-only and verified (`2 local x2APIC, 0 local APIC`)
* S3 cycle end to end on 1 and 2 CPUs: suspend, wake, firmware resume,
  hypervisor re-arm from the boot script, boot script continues in non-root
* production arming path (defer = TRUE) invoked and launching successfully

## What to expect when Clover loads it

* The driver's entry runs the self-tests, KATs (30), ACPI scan, MADT rewrite
  (deferred to ReadyToBoot), S3 arming, then **returns unarmed** because of the
  deferred-VMXON PCD. The machine then continues under Clover normally.
* At ExitBootServices (when the OS loader is about to take over) the callback
  arms VMX, brings up the APs into non-root and launches the BSP as a guest.
  From that point the OS runs virtualised.
* Serial log (COM1, 115200 8N1) is the only diagnostics channel: watch for
  `ExitBootServices: all APs launched into VMX non-root` and
  `ExitBootServices: launching BSP guest (VMLAUNCH)`.

## Known gaps that will show up in this phase

1. **APs are not parked at S3 entry in the deferred configuration.** The park
   VMCS build issues VMPTRLD/VMCLEAR, which are illegal before VMXON, so it is
   skipped and logged. Acceptable for S3 correctness (the sleep resets every
   CPU) but the park is not exercised with defer = TRUE.
2. **HLT handling (R1) and triple fault / #MC (R2) are implemented but have
   never executed** in the rig, because the firmware never halts or crashes.
   A real OS will exercise them; the serial log will show
   `HLT: guest halted ...`, `*** GUEST TRIPLE FAULT ***` or
   `*** GUEST MACHINE CHECK ***`.
3. **Exit accounting (R4)** prints a heartbeat every 200k exits: a real boot
   will produce many lines of
   `exits=N top: reason=count ...`. That is expected, and is the primary way to
   tell "hung" from "slow".
4. **Performance is untested on hardware.** The MSR bitmap traps everything not
   explicitly passed through, and every emulated instruction does a guest page
   walk. Linux should boot; Windows 11 may be slow - measure it.
5. **x2APIC is advertised but the OS must choose it from the MADT.** With the
   MADT rewritten to type-9 entries there is no Local APIC entry left, so a
   correct OS must use the MSR interface. If a guest still touches the MMIO
   APIC window, that is a bug to investigate (it would bypass the
   virtualization).

## Recommended sequence for the next phase

1. **Clover, no OS**: confirm the driver loads and the log reaches
   `S3 ARMED ... park page 0xF000`. This validates the deployment mechanism.
2. **Tiny Linux ISO**: boot it and watch for
   `ExitBootServices: launching BSP guest`. If Linux boots to a shell, the
   virtualization survives a real OS starting up - the single biggest unknown.
3. **WinPE ISO** (Win11 25H2 kernel): the same, plus the x2APIC path. Watch for
   the exit heartbeat and any `unhandled exit reason` lines.
4. Only then: real Windows 11 install/boot.

## Concrete things to record from those runs

* the last serial line before any hang;
* the `exits=` heartbeat tail (which reason dominates);
* whether `MADT verify: N local x2APIC entries, 0 local APIC entries` appears
  (Clover provides its own ACPI tables, so this exercises a different MADT
  producer than OVMF's);
* whether any `unhandled exit reason` appears (each one is a missing handler).
