# VM86 instead of a SIPI interpreter - and why it also fixes AP launch

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## Status of shadow paging (asked)

Not in the shipping driver.  `master` has no `ShadowPaging` at all: the CR0 handler
lets the guest write PG and just records it in the read shadow
(`HostOwned0 = CR0_CD | CR0_NW`).  The identity-map + masked-PG/PAE prototype is
on branch `wip-shadow-paging` (2 files, builds, does not boot) and is parked.

## The AP launch is currently illegal, which is the real problem

```
Sipi.c:5355   GuestCr0 = (S.Cr0 & ~((UINT64)(CR0_CD | CR0_NW))) & Cr0Fixed1;
```

`IA32_VMX_CR0_FIXED0` contains **PG**, so this produces a guest with PG=0, which
no VM entry accepts on a CPU without Unrestricted Guest.  The AP path cannot work
as written - and this is the same wall the Linux 32-bit protocol hits.

## VM86 is a better answer than both workarounds

A SIPI hands the AP an 8086 environment: CS:IP = vector<<12 : 0, 64 KiB segments,
DPL 3.  That is precisely **virtual-8086 mode**, and VT-x can enter a guest in
VM86 mode natively (`RFLAGS.VM=1`, CPL=3, PE=1, LMA=0).

Requirements line up with what we must do anyway:

| requirement | status |
|---|---|
| CR0.PE = 1 | yes - and it is in CR0_FIXED0 |
| **CR0.PG = 1** | yes - required by fixed-0, so it is *legal* here (unlike PG=0) |
| paging may be enabled in VM86 | yes - VM86 runs on the same page tables |
| LMA = 0 | yes - our SIPI path already sets EFER=0, and
  `VmxPrepareGuestEntryMode` derives the IA-32e entry bit from the shadow |

So an AP can be launched **legally** with PG=1 pointing at the host identity
tables (`gVmxHostBlock.Pml4Phys`), CS.base = vector<<4, limit 0xFFFF, DPL 3, and
`RFLAGS.VM=1`.  The 20-bit VM86 addresses map 1:1 through the identity map, so
the stub sees exactly the memory it expects.

### What we still have to intercept

Only the privileged transitions, as exceptions - not as interpreted instructions:

* `mov cr0` (the stub leaving VM86 / entering protected mode) -> CR-access exit
  or #GP;
* `lgdt`, `lidt`, `cli`/`sti`, `in`/`out` (I/O bitmap);
* `int n` BIOS calls.

And **VME** (virtual-8086 mode extensions, CR4.VME - Penryn has it) can take most
of that off our hands: with VME the CPU redirects VM86 `int n` through the V86
IVT itself and virtualises `cli`/`sti` via VIF, so the stub's real-mode interrupt
path works without us emulating it.

### What this buys

* the 5,000-line SIPI interpreter stops being on the critical path (its latent
  bugs - `popa` slot order, `ret imm16`, PUSHF 0x66, fail-open classes - become
  irrelevant for the AP bring-up);
* the AP launch becomes legal (PG=1 + identity map) instead of impossible;
* the same mechanism covers any real-mode thunk, which is also what a
  firmware-style boot path needs.

### What it costs

A second guest-state shape in the launcher: build VMCS segment state for VM86
(CS/SS/DS/ES with base = vector<<4, limit 0xFFFF, DPL 3, AR with the 16-bit
code/data types), set `RFLAGS.VM`, and keep PG=1.  Plus a small handler for the
transitions above.  That is a fraction of the interpreter it replaces.

## Recommendation

Prototype VM86 AP launch behind a PCD next to the existing path, compare, and if
it works delete the interpreter path rather than maintain both.
