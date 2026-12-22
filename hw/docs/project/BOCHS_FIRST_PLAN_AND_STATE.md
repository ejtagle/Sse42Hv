# Bochs-first working plan (agreed) and where we are

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Policy: implement everything, debug everything **in Bochs**, and only go to real
hardware once it fully works here.  That reorders the audit's advice - "UP on real
hardware first" becomes "UP on the Bochs rig first".

Driver 153,760 bytes, HEAD `81b8203`.  Health gate after this batch: kernel still
reaches 0.117 s under the hypervisor, no exception dumps (the KAT lines are absent
only because the driver is built at production log level, ERROR and above).

## Done in this pass

| item | state |
|---|---|
| MADT type-9/type-10 field order | fixed against ACPICA; this was the P0 that broke even one CPU |
| x2APIC ICR read destination | fixed (`>>24` before shifting into 63:32) |
| CR4 read shadow exposing VMXE | fixed |
| **LMSW** | fixed properly: source value from exit-qualification bits 31:16 |
| `mEntryInfoArmed` | per CPU now |
| VMX-preemption timer | no longer requested (unsupported here), GCES timer not armed |
| `#GP` interception | compiled in only when the VM86 path is enabled (now off) |
| shadow paging / SIPI VM86 | **off by default** until their known defects are fixed |

## Next, in Bochs-verifiable order

1. **Shadow paging correctness** - make the CR0 handler keep the real `GUEST_CR0.PG=1`
   while the guest believes it cleared it, so the feature can be switched on and
   exercised by a guest that really does clear PG (the Linux 32-bit path, or an AP).
   Until then the flag stays off.
2. **VM86 correctness** per the audit: segment ARs `0xF3`, clear the IA-32e entry
   control on that path (give `VmxPrepareGuestEntryMode` the callers it lacks),
   do not pair `CR4.PAE` with a PML4 when the guest is not in IA-32e, move the VM86
   branch *before* the interpreter, add prefix handling and 16-bit ModRM decoding,
   and handle IN/OUT/HLT.
3. **Per-CPU handler state**: `mPrevExitReason`, `mX2ApicMode`.
4. **x2APIC remainders**: synthesise LDR from the APIC ID, translate logical
   destinations for IPIs.
5. **Host identity map**: drop `BIT3|BIT4` so RAM is WB and let the MTRRs decide UC
   for MMIO; measure exit latency with TSC deltas before/after.
6. **Harness matrix**: stop booting Linux with `nolapic nosmp acpi=off`.  Add runs
   that exercise x2APIC, MADT parsing, and SMP, so classes of bug like the MADT
   field order cannot survive again.
7. **The 0.117 s stall**: still machine-model/kernel (reproduces with the hypervisor
   absent), so it needs the debug vmlinux plus a debugger session - see
   `KERNEL_SYMBOLS_AND_DEBUGGER_LIMITS.md` for the payload-loading obstacle.

## Note on the stall

Nothing in the list above is expected to move it: the control run proves it is not
ours.  It is tracked separately so that "works in Bochs" has a clear meaning -
the kernel gets past that point, then we start on Windows.
