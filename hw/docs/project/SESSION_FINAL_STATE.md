# Final state

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Driver 153,952 bytes on `master` (`368dc43`).  Health gate: CPUID self-test OK,
guest launches, kernel entry reached, then the documented paging wall.

## Repo

```
368dc43 clean: repair double-encoded UTF-8 (mojibake) across all sources
db1555b fix: apply CR0/CR4 fixed-bit constraints before VMXON
93c9715 fix: INVD flushes the caches; LMSW honours a memory operand
996695f fix: correct three VMCS field encodings, mask exit-interrupt info, hide CR4.VMXE
52bd53d fix: x2APIC ICR destination needs the xAPIC 31:24 layout; map PPR (0x80A)
a446cde fix: TR reconstruction is advisory, not a launch precondition
1b4764c fix: SIPI launch CR0 (no forced PG, CD/NW cleared), APIC BSP pin seeding, MADT, CORE_CAPABILITIES
eee7f74 revert: VmxAdjustControl formula - the review's P0-2 was a false positive
002a5f1 fix: cooperate with a guest leaving long mode; use MdePkg's AsmDisablePaging64
```

Branch `wip-shadow-paging` holds the shadow-paging prototype and its own cleanup;
it builds (153,728 bytes) but resets before the kernel, so it is parked for its
bisect rather than merged.

## The finding that defines the project on this hardware

A VT-x guest without Unrestricted Guest **cannot have paging off**:
`IA32_VMX_CR0_FIXED0` contains PG, Bochs enforces it, and the SDM says so.
Penryn has no Unrestricted Guest, therefore:

* the 32-bit boot protocol (paging off by definition) cannot run;
* the 64-bit entry reaches the kernel but dies when the decompressor disables
  paging to relocate - measured at `kernel + 0x281`, `InvalidGuestState`.

The only way forward is **shadow paging**: keep the real state legal (PG=1, PAE=1,
LME=1) and let the guest believe paging is off, with CR3 pointed at the identity
tables (`gVmxHostBlock.Pml4Phys`).  The prototype exists; it needs the bisect
described in `SHADOW_PAGING_DESIGN_AND_STATE.md`.

## Bug backlog status

Fixed this session: control-MSR double offset, adjust-control convention (verified
against Bochs' own validator after the review's claim proved wrong), x2APIC
ID/version MSRs, x2APIC ICR destination, PPR, BSP pin seeding, SIPI EFER, S3 SIPI
vector, CR0.PG ownership, TR-advisory launch, three VMCS encodings, exit-info
masking, CR4.VMXE hidden, INVD flush, LMSW memory operand, CR0/CR4 fixed bits
before VMXON, and the mojibake that was inflating the image by 47 KB.

Open (documented in `BUG_BACKLOG_STATUS.md`): INIT/SIPI virtualisation at the ICR
trap, AP bridging page tables, x2APIC logical mode, host identity map attributes,
IDT_VECTORING re-injection, cross-CPU globals, and the Sipi.c interpreter latent
list.

## One correction worth keeping

The driver "growing 44 KB for small changes" was not code growth: it was mojibake
inside DEBUG string literals.  Cleaning it took the image from 201,408 to 153,952
bytes with no behaviour change.  Worth checking after any future edit that inserts
non-ASCII text through a tool that re-encodes.
