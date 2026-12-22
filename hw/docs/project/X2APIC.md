# x2APIC virtualization (Penryn/Wolfdale)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## Why forwarding instead of a software LAPIC

The part has no x2APIC and no APIC-access virtualization, so MSR range
0x800-0x8FF cannot execute natively.  A full software LAPIC would have to
re-implement interrupt delivery, ISR/IRR/TMR, EOI ordering, IPI delivery and the
LAPIC timer - and any divergence there breaks the guest in ways that are very
hard to debug.

Instead the hypervisor **forwards** each x2APIC MSR to the corresponding xAPIC
MMIO register of the *real* local APIC at 0xFEE00000.  All the hardware
behaviour that matters is therefore real; only the register *interface* the
guest sees is translated.  This is the standard way to present x2APIC on xAPIC
silicon.

## Files

* `Apic.c` / `Apic.h` - MSR -> MMIO translation, `IA32_APIC_BASE` shadow, self-test.
* `Msr.c` - dispatch hook at the top of `HandleMsrRead`/`HandleMsrWrite`; APIC_BASE
  moved from the pass-through list into `mInterceptMsrs` with a software shadow.
* `Cpuid.c` - CPUID.1:ECX[21] (x2APIC) advertised.

## Register mapping

| x2APIC MSR | xAPIC offset | Notes |
|---|---|---|
| 0x800 | - | x2APIC ID, from CPUID.1:EBX[31:24] |
| 0x801 | - | version 5, max LVT 6 |
| 0x808 | 0x080 | TPR |
| 0x80B | 0x0B0 | EOI (write 0) |
| 0x80D / 0x80F | 0x0D0 / 0x0F0 | LDR / SVR |
| 0x810-0x817 / 0x818-0x81F / 0x820-0x827 | 0x100.. / 0x180.. / 0x200.. | ISR / TMR / IRR, 8 regs each |
| 0x828 | 0x280 | ESR |
| 0x830 | 0x310 + 0x300 | ICR, 64-bit: destination written before command |
| 0x832-0x837 | 0x320..0x370 | LVT timer/thermal/perfmon/LINT0/LINT1/error |
| 0x838 / 0x839 / 0x83E | 0x380 / 0x390 / 0x3E0 | timer init / current / divide |
| 0x83F | 0x300 | self-IPI, shorthand 01 |

`IA32_APIC_BASE` (0x1B) is shadowed in software: bit 10 (x2APIC enable) does not
exist on Penryn and would #GP the host, so it is never written to hardware.  The
base address bits are honoured for the forwarding window; the host APIC stays in
xAPIC mode.

## Verified

```
[Sse42Hv] self-test CPUID OK: ecx=0x80B8E39D      (bit 21 set; was 0x8098E39D)
[Sse42Hv] x2APIC self-test OK: tpr=0x20 ldr=0x0 svr=0x10F isr=0x0 id=0
```

The self-test writes TPR=0x20 and reads it back through the MSR path, then reads
LDR/SVR/ISR and compares the x2APIC ID against CPUID.  SVR=0x10F and TPR=0x20
are genuine values from the emulated LAPIC - proof the forwarding reads real
hardware state, not a stub.

## Not yet exercised

* **The VM-exit path.**  The self-test calls `ApicMsrRead/Write` directly.  The
  dispatch hook in `HandleMsrRead/Write` (which is what a guest actually hits) is
  only reachable once `VMXON` runs, and that is currently blocked in
  `VmxHostPrepare` (see S3_AND_APIC_WORK.md).
* **IPI delivery / ICR.**  Implemented (destination-then-command ordering, self
  shorthand) but the rig boots a single logical CPU, so there is no second CPU to
  deliver to and no interrupt handler installed to observe delivery.
* **Timer takeover.**  The LVT timer MSRs are forwarded, but the hypervisor's
  own handling of the LAPIC timer (VmxExit.c mentions it) has not been re-checked
  against a guest that programs the timer through x2APIC.

## MADT rewrite: forcing the guest off the physical LAPIC

Advertising CPUID.1:ECX[21] is not enough.  Windows picks its APIC programming
model from the **MADT**: a *Processor Local APIC* structure (type 0) makes it
drive the MMIO LAPIC at 0xFEE00000, a *Processor Local x2APIC* structure
(type 9) makes it use the MSR interface.  Since the Wolfdale LAPIC is
xAPIC-only, the guest must never be pointed at it.

`MadtX2Apic.c` rewrites the table:

| original | rewritten |
|---|---|
| type 0 Processor Local APIC (8 B) | type 9 Processor Local x2APIC (16 B), UID = original ACPI processor ID, x2APIC ID = original APIC ID, flags preserved |
| type 4 Local APIC NMI (6 B) | type 10 Local x2APIC NMI (12 B) |
| type 5 Local APIC Address Override | dropped (it describes the MMIO window) |
| everything else (IOAPIC, IRQ overrides, ...) | preserved byte-for-byte |

The replacement is larger than the original, so it is rebuilt into ACPI NVS
pages, the XSDT/RSDT slot is repointed at it, and both checksums are recomputed.
`Sse42HvMadtVerify()` re-reads the table through the SDT and reports the counts.

### Wiring and the current validation gap

Called twice: at driver entry and from `Sse42HvReadyToBootCallback`.  In this
rig both currently report `MADT not found`, for a mundane reason: OVMF publishes
its ACPI tables during DXE dispatch, and the loader app is dispatched *before*
`AcpiPlatformDxe`, so the RSDP is not in the configuration table yet.  The app
cannot wait for it either - a driver that stalls inside its entry point blocks
the dispatcher, which is exactly what the `[SELFTEST] ACPI 2.0 table never
appeared` line after a 30 s wait demonstrates.

ReadyToBoot is therefore the correct production hook (the OS parses ACPI after
`ExitBootServices`), but it is unreachable in the current rig because the driver
stops in `VmxHostPrepare` before BDS finishes.

Next options, in order of cost:

1. Register a periodic event in the driver that rewrites the MADT as soon as the
   ACPI 2.0 table shows up (no dispatcher ordering assumption, no firmware
   rebuild, fast iteration).
2. Have the loader app `LoadImage` the driver from a ReadyToBoot callback, which
   also mirrors the production timing.
