# Verification against the full audit report

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Every item in the report, checked against the current tree.  "Fixed" means the
code is changed and builds; "measured" adds rig evidence.

## 1. Critical

| � | item | status |
|---|---|---|
| 1.1 | INVLPG unhandled, infinite exit loop | **fixed** - `case VmxExitReasonInvlpg` added, and a **generic RIP/RFLAGS/RSP write-back for every resume** at the end of the dispatcher, so the WBINVD/INVD case and the CPUID/XSETBV failure paths (which the report also names) can no longer lose the VMWRITE either. Measured: the kernel now executes 1113 CPUID exits and 7 #UD emulations without looping. |
| 1.2 | AP bring-up needs EFER controls Penryn lacks | **fixed** - EFER is loaded at VM entry and the host's restored at VM exit through the **MSR-load lists** (`VmxSetGuestEfer`, `VmxEnableEferMsrLists`); `GUEST_IA32_EFER` writes are best-effort; the `SipiEmulateAndLaunch` precondition is gone. Measured: `VMX: EFER via MSR-load lists (guest=0xD00 host=0xD00)` and all APs launch. |
| 1.3 | Depex requires MP services | **fixed** - Depex is `gEfiCpuArchProtocolGuid` alone. The `## CONSUMES` protocol entry stays (the code still tries LocateProtocol and degrades). |
| 1.4 | INF does not build | **fixed** - `VmxAsm_ms.S`/`VmxAsm_sysv.S` (self-guarding pair, no concatenation needed), `Apic.c`, `MadtX2Apic.c` and both test PCDs are listed; the INF is ASCII-clean. Measured: builds 151,072 bytes with no errors. |

## 2. High

| � | item | status |
|---|---|---|
| 2.1 | single pending-interrupt slot | **fixed** - per-vCPU ring of 8 (`VmxQueueInterrupt`/`VmxPeekInterrupt`/`VmxPopInterrupt`); window exiting is cleared only when the ring is empty. |
| 2.2 | MADT in boot-services memory | **fixed** - now `gBS->AllocatePages (EfiACPIReclaimMemory)`, which is what EDK2's AcpiTableDxe uses (the report suggested reclaim *or* NVS; reclaim is the conventional type for ACPI tables). |
| 2.3 | MONITOR handled as HLT | **fixed** - only HLT/MWAIT set the HLT activity state; MONITOR and PAUSE are retired as no-ops. |
| 2.4 | PCMPESTRI lengths from XMM0 | **fixed** - EAX (A) / EDX (B), clamped to 16. **Also fixed the CF/ZF semantics the report asked to re-check**: CF = (IntRes2 == 0), ZF = (length of B < 16); ZF was previously set from IntRes1 != 0, i.e. inverted. The KAT that pinned the old behaviour was corrected. |
| 2.5 | CRC32 r64,m64 missing | **fixed** - REX.W branch: 8 source bytes, full 64-bit destination. |
| 2.6 | unconditional I/O exiting | **fixed, and this was the AP hang** - `PROC_USE_IO_BITMAPS` replaces `PROC_UNCOND_IO_EXITING` (the bitmaps were written but never used); bitmaps pass everything through except the ACPI PM ranges 0x400-0x4FF / 0x600-0x6FF. Measured: the AP no longer spins on the UART poll and `all APs launched` is reached. |
| 2.7 | snapshot-relocated state model | **not done** - architectural: the report's recommendation (one shared EfiRuntimeServicesData block instead of per-copy globals) is a redesign, not a defect. Deferred. |
| 2.8 | heavy work in the EBS callback / self-test every boot | **partly fixed** - `GuestModeSelfTest()` is now gated behind `PcdSse42HvVerbose` at both call sites. `StartupAllAPs` inside EBS remains (needed for AP bring-up); the report's concern is noted. |

## 3. Medium

| item | status |
|---|---|
| SSE4.1 coverage (PMAXSD/PMINSD, BLEND*, PACKUSDW, PMOVSX/ZX, PMULDQ, PABS*, PHMINPOSUW, MPSADBW, DPPS/DPPD, ROUND*, EXTRACTPS, INSERTPS, PEXTR*/PINSR*) | **NOT fixed** - the one substantial functional gap left. See below. |
| control-bit adjustment formula | verified correct by the audit; unchanged. |
| x2APIC breadth; base MSR/mode global rather than per-CPU | **partly fixed** - ICR read order is now LOW then HIGH; the per-CPU base/mode remains global (the audit calls it benign). |
| root #GP handler skips 2 bytes unconditionally | not changed (audit: acceptable defence-in-depth). |
| triple fault / #MC -> halt forever | **fixed** - both now pulse the 8042 reset line (`Sse42HvRequestPlatformReset`) before halting, so a fatal guest fault produces a reproducible reboot instead of a dead machine. |
| CPUID leaf 0xB/0x1F pass-through | not changed (audit: Windows tolerates it). |
| PCD documentation drift | **fixed** - the DSC comment now says TRUE is the production value and that a shell-only session must also set `PcdSse42HvTestVmxonAtReadyToBoot`. |

## What is still open

1. **SSE4.1 instruction coverage** (the only large *fixable* item).  About 30
   instructions in the report's list are unimplemented, and each one executed by
   Win11 is re-injected as #UD into ring 0 - architecturally correct, but a
   bugcheck in practice.  The report's own recommendation (enumerate with the
   verbose log until no re-injected #UD appears) is the plan; implementing the
   listed instructions plus KATs is mechanical but sizeable, and should be its
   own work item with the KAT harness extended first.
2. **�2.7 shared runtime state block** - recommended redesign, no measured bug.
3. Per-CPU x2APIC base/mode - benign per the audit.
