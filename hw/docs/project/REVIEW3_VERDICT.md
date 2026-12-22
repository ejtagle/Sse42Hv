# Third review: verified, four fixed, one verdict corrected

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Driver 157,184 bytes, HEAD `1b4764c`.

## Fixed (verified in code first)

| item | finding | fix |
|---|---|---|
| **A1** | `Sipi.c` launched the AP with `GuestCr0 = S.Cr0 \| Cr0Fixed0`, and `IA32_VMX_CR0_FIXED0` has PG set - so the AP started with PG=1 while `S.Cr3` was still 0. First fetch page-walked a directory at physical 0, faulted, triple fault, platform reset at Windows' first AP start | `GuestCr0 = (S.Cr0 & ~(CR0_CD \| CR0_NW)) & Cr0Fixed1` |
| **A2** | same line: CD/NW came from the reset value and, being host-owned in the CR0 handler, could never be cleared - the AP would run with caches off forever | cleared in the launch state (same line) |
| **C12** | `ApicSetBaseMsr` pinned the BSP bit from the *raw* shadow, so a WRMSR before any read pinned BSP=0 even on the BSP | pins from `ApicGetBaseMsr()`, which seeds from the live MSR |
| **B1** | `MadtX2Apic` wrote LINT# to byte 11 of the type-10 entry; the field is byte 10 (11 is padding), so every x2APIC-NMI entry read LINT=0. The type-4 wildcard UID 0xFF was also copied literally instead of 0xFFFFFFFF | offsets corrected, wildcard widened |
| **B2** (MSR) | `MSR_IA32_CORE_CAPABILITIES` was `0xCE`, colliding with `IA32_PLATFORM_INFO`; the architectural value is `0xCF` | define corrected |

## Verdict corrected

The review's Part-1 table calls the `VmxAdjustControl` change
(`Ctl \|= ~Allowed0; Ctl &= Allowed1;`) **correct**.  It is not, and the evidence
is direct:

* with that formula VMLAUNCH fails every time - `BSP launch failed: Device Error`,
  VMCS instruction error 7, and the dump shows `entry=0x2E04`, i.e. **IA-32e mode
  guest cleared** plus stray SMM/PAT bits;
* Bochs validates the opposite way (`~ctrls & LO` must be 0 in `cpu/vmx.cc`), and
  KVM implements the same convention (`(ctl & allowed1) | allowed0`).

So the code is back to `(Ctl & (Allowed1 | Allowed0)) | Allowed0`, and the launch
works again (verified: the guest takes CPUID exits).  This is the one point where
following the review broke the build; every other item has been checked against
the code as asked.

## Still open, in the review's own priority order

1. **A3** - TR reconstruction hard-fails on the Windows stub GDT.  The suggested
   fix (leave the pre-INIT VMCS TR fields alone, since they point at our
   synthesized TSS in runtime memory) is the right shape but touches launch
   setup, so it needs its own iteration.
2. **A4** - launched APs wait out the EBS->kernel window in *boot-services*
   memory.  The suggested INIT-park from the EBS callback reuses machinery we
   already have (INIT exit -> `HandleInit` park), and is the next SMP item.
3. **A5** - whether `IA32_VMX_MISC` bit 8 is set on a real Wolfdale is a
   go/no-go fact for SIPI virtualization and cannot be settled here.  Bochs
   reports bit 8 = 1; the real part must be checked.
4. **B3/B4** - DRBG lazy init calls boot services from VMX root post-EBS, and its
   lock is check-then-set.  Both are real; the fix is init-at-entry plus a real
   spinlock.
5. **B5-B7** and the **C-list** - unchanged, documented, lower urgency.

## Note on the zip

The review mentions that `harness/` disappeared from the v7 zip.  In the repo it
is present and tracked (`SelfTest.c`, `BootProtocolAsm.S`, `SelfTest.inf`,
commits `254330b` and `284a9a9`), so that is an artefact of the zip export, not of
the tree.

## Active open issue (independent of this review)

The 32-bit boot protocol handoff now reaches the CR0 trap, our handler clears
LME/LMA and the entry control, but the next VM entry still fails with
`basic=33 (InvalidGuestState)`.  The stale `instr_error=0xC` is from the earlier
failed EFER VMWRITE, so it is not informative.  Next hypothesis: the guest's
**CR4.PAE=1 with CR0.PG=0** - EDK2's transition clears PAE after PG, but our VMCS
guest CR4 still has it set; clearing PAE in `GUEST_CR4` alongside PG (as the
transition itself does) is the next thing to try.
