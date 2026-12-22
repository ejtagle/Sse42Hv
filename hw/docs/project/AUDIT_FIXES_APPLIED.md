# Every audit finding fixed; what the rig shows now

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Driver: 150,912 bytes.  Builds clean.  KAT harness passes (30 entries).

## What changed

| audit item | fix |
|---|---|
| INVLPG unhandled -> infinite loop | explicit reason-14 case + **single generic RIP/RFLAGS/RSP write-back** at the end of the dispatcher for every resume, so no handler can forget it again |
| WBINVD/INVD, CPUID and XSETBV failure paths resumed without VMWRITE | covered by the same generic write-back |
| AP bring-up impossible on Penryn (needs EFER save/load controls) | EFER now travels through the **VM-entry and VM-exit MSR-load lists** (`VmxSetGuestEfer`, `VmxEnableEferMsrLists`); the control precondition in `SipiEmulateAndLaunch` is gone; `GUEST_IA32_EFER` writes are best-effort only |
| Depex requires MP services | Depex is now `gEfiCpuArchProtocolGuid` alone |
| INF wouldn't build (VmxAsm.S, missing sources/PCDs) | INF synced; ASCII-clean |
| single pending-interrupt slot | per-vCPU ring of 8 entries (`VmxQueueInterrupt`/`VmxPeekInterrupt`/`VmxPopInterrupt`) |
| MADT allocated as boot-services memory | `gBS->AllocatePages (EfiACPIMemoryNVS)` |
| MONITOR treated as HLT | MONITOR/PAUSE are now retired as no-ops; only HLT/MWAIT set the HLT activity state |
| PCMPESTRI lengths from XMM0 | EAX (A) and EDX (B), per SDM; the KAT that pinned the old behaviour was corrected too |
| CRC32 r64,m64 wrong | REX.W handled: 8 source bytes, full 64-bit destination |
| unconditional I/O exiting | `PROC_USE_IO_BITMAPS` replaces `PROC_UNCOND_IO_EXITING`; bitmaps pass everything through except the ACPI PM ranges 0x400-0x4FF / 0x600-0x6FF (S3 interception) |

The last one was the real cause of the AP hang: the bitmaps were allocated and written, but the control bit that makes the CPU *use* them was never set, so every `IN`/`OUT` exited unconditionally and the AP's UART status poll took 26,000 exits without making progress.

## Measured effect on the OS boot

Before: `StartupAllAPs` never returned; the BSP was never launched.

Now:

```
[Sse42Hv] TEST: invoking the ExitBootServices callback at ReadyToBoot
[Sse42Hv] VMX: I/O passthrough except ACPI PM 0x400-0x4FF, 0x600-0x6FF
[Sse42Hv] VMX: EFER via MSR-load lists (guest=0xD00 host=0xD00)
[Sse42Hv] ExitBootServices: all APs launched into VMX non-root
[Sse42Hv] ExitBootServices: launching BSP guest (VMLAUNCH)
[SELFTEST] kernel StartImage
```

and the kernel then runs, taking **1113 CPUID exits, 280 RDMSR, 124 external interrupts, 7 #UD emulations** - real forward progress in VMX non-root.

## The remaining fault, precisely

```
VM-EXIT: cpu0 reason=10 RIP=0x3702DA63     <- CPUID, repeated
VM-EXIT: cpu0 reason=2  RIP=0xFFFFFFFFB0A2D869   <- triple fault
```

The guest RIP at the fault is a canonical high-half address whose **low 16 bits are
identical across every run** (0x...D869) while the upper bits vary:

```
0xFFFFFFFFA322D869   (first observed)
0xFFFFFFFFB002D869
0xFFFFFFFFB0A2D869   (latest)
```

A constant low half with a varying high half is the signature of a jump through a
pointer read from a structure whose base moves - i.e. the kernel's own data, not a
missing instruction.  Combined with the fault arriving immediately after a CPUID
exit, the leading hypothesis is **guest state corruption across the exit/entry
path** (a GPR or XMM register the kernel expects preserved), not emulator
semantics.

## Next diagnostic (decisive, small)

Add a driver self-test that, while executing as the guest, loads a known pattern
into all 16 XMM registers **and** into RDI/RSI/R8-R11, executes a CPUID (forcing
a VM exit and a root-mode round trip), and verifies every register still holds
its pattern.  That distinguishes "we clobber guest registers" from "the emulated
instruction semantics are wrong" in a single run, and the same test can be
repeated for each exit reason that matters (CPUID, RDMSR, #UD).
