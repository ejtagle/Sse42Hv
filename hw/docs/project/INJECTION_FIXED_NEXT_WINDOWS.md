# Injection bug fixed; the next step is the Windows path, not Linux

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## Measured now (driver `447ad89`, 219,744 bytes)

```
[Sse42Hv] self-test POPCNT OK
[Sse42Hv] self-test CPUID OK: ecx=0x80B8E39D
[KAT] PASS ... (30/30)
no "X64 Exception Type" anywhere
```

The stray `0F(Reserved)` dump is **gone**.  Two changes did it between the last
failing run and this one: the entry-information invariant (`b7199cb`) and masking
the interrupt-information field on delivery (`447ad89`).  The log now ends in a
guest-state dump from `DumpGuestStateOnEntryFailure`, i.e. the known
`InvalidGuestState` at the Linux kernel entry - the paging wall, not a corruption.

So the APIC/injection path is sound enough to run the self-tests and the emulator
KATs to completion under VMX, which is what the Windows target needs.

## Why the paging wall does not block Windows

* winload and the Windows kernel run with paging **on**, in long mode;
* our hypervisor arms at ExitBootServices, after which nothing in the Windows
  boot path clears `CR0.PG`;
* the 32-bit boot protocol and the Linux decompressor's "paging off to relocate"
  phase are the only places that need `PG=0`, and both are Linux-specific.

Therefore the next work should be **Windows first**:

1. Boot `C:\WinPE_amd64\WinPE_25H2.iso` under the hypervisor (UEFI path,
   `bootx64.efi`), which exercises the real target: bootmgr -> winload -> kernel,
   all with paging on.
2. Use it as the harness for the remaining Windows-relevant items: x2APIC handoff,
   MADT, the APIC passthrough, MSR passthrough completeness, and the SMP chain
   (INIT/SIPI virtualisation).
3. Shadow paging stays on the branch as Linux-only work; it is not on the critical
   path for the target.

## The one-line lesson from this bug

Both delivery sites wrote the raw interrupt-information value while every other
site masked it.  The reserved bits the SDM guarantees to be zero happened not to
be the cause here, but the inconsistency meant the injected vector could not be
trusted - and a single bad vector kills the machine with no diagnostic at all,
which is exactly the failure mode we cannot afford when the guest ships without
sources.
