# Response to the v9 audit

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Driver 153,728 bytes, HEAD `f1c18f6`.  Every item below was checked against the
code (and, where it is a layout question, against edk2's own ACPICA structs).

## Confirmed and fixed

**MADT x2APIC field order - you are right, and it is a P0.**  `Acpi40.h` gives

```c
type 9 : { UINT8 Type; UINT8 Length; UINT8 Reserved[2]; UINT32 X2ApicId; UINT32 Flags; UINT32 AcpiProcessorUid; }
type 10: { UINT8 Type; UINT8 Length; UINT16 Flags; UINT32 AcpiProcessorUid; UINT8 LocalX2ApicLint; UINT8 Reserved[3]; }
```

and we emitted `{Uid, Id, Flags}` and `{reserved, Uid, Flags, Lint}`.  Your parse
simulation is exactly what that produces: CPU0 disabled (APIC ID 0 landing in
flags), both UIDs 1, NMI LINT 5.  Both records are now emitted in ACPICA order,
with the type-4 wildcard UID widened to 0xFFFFFFFF for type 10.

**x2APIC ICR read** - took the destination from ICR_HIGH unshifted; xAPIC keeps it
in bits 31:24, so it needs `>>24` before going into 63:32.  Fixed.

**CR4.VMXE in the read shadow** - the mask included VMXE but the shadow was
`Cr4 & ~OSXSAVE`, so the guest still read VMXE=1.  The initial shadow now clears
it.

**Risky features off by default.**  `SSE42HV_SHADOW_PAGING` and
`SSE42HV_SIPI_VM86` are both 0 now, per your "UP first" recommendation.  Your
list of why is accurate and is recorded in the tree next to the defines.

## Accepted as open (not disputed)

* **VM86 cannot enter the guest** - the three VM-entry failures you name are
  real: the IA-32e control is still set with `RFLAGS.VM=1`
  (`VmxPrepareGuestEntryMode` has no callers), the segment ARs are 0xFA/0xF2 and
  unusable 0x10000 instead of 0xF3, and CR4.PAE with an IA-32e-off guest makes the
  CPU read CR3 as a 4-entry PDPT while our PML4[0] has reserved bits set.  Plus
  the ordering problem (VM86 after the interpreter), the missing prefixes, the
  32-bit register encoding used for 16-bit ModRM, and no IN/OUT/HLT.
* **Shadow paging cannot work as wired**: the CR0 handler treats only CD|NW as
  host-owned while the VMCS mask still owns PE|PG, so a guest PG clear reaches the
  real GUEST_CR0 and fails VM entry.
* **`mEntryInfoArmed` is global** - a genuine SMP hazard; per-CPU is the fix.  I
  started it and reverted the file to keep the build green; it is the first item
  on the next pass.
* **LMSW**: my attempt was wrong exactly as you describe (tested a register-field
  bit, dereferenced GUEST_LINEAR_ADDR as a host pointer, and the old line then
  overwrote the result).  Reverted; the correct form is
  `(Qual >> 16) & 0xF` applied to both the shadow and GUEST_CR0.
* **Preemption timer**: unsupported on Penryn/Bochs, and my "sample" handler is
  dead weight; it should be compiled out or gated on the capability MSR.
* **#GP interception always on** for the whole guest, host identity map still
  UC (`BIT3|BIT4`), VMX launched only at EBS, root-mode NMI, FPU save/restore,
  x2APIC LDR/DFR and logical destinations, and the harness booting Linux with
  `nolapic nosmp acpi=off` so none of this is exercised.  All agreed.

## Suggested order from here (yours, adopted)

1. MADT fixed (done) - and a test that parses the emitted table with ACPICA
   structs, because that is the check that was missing.
2. UP on real hardware with the APs hidden and both feature flags off.
3. WB identity map, then measure exit latency with TSC deltas.
4. SMP: virtualise INIT/SIPI at the ICR trap, park the target in VMX state, wake
   it with an IPI/NMI that exits on the target, then fix VM86 per the list above.
5. Hygiene: per-CPU handler state, FPU save/restore removal, NMI in root, and
   make the PCD actually drive the flags.
