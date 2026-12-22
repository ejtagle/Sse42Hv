# Doing both: VM86 and shadow paging

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## They are the same invariant seen from two sides

Both features exist to satisfy one rule: **a legal guest always has CR0.PG=1**
(CR0_FIXED0 forces it, and there is no Unrestricted Guest on Penryn).

* **Shadow paging** keeps PG=1 in the real state and *hides* it from a guest that
  wants paging off (identity CR3, masked PG/PAE in the read shadow).
* **VM86** needs PE=1, LMA=0 and works happily with PG=1, so it runs 8086 code
  *with* paging - no hiding required, because the 20-bit addresses map 1:1 through
  the identity tables.

So they share the identity map (`gVmxHostBlock.Pml4Phys`) and the same invariant.
Implementing both is coherent, not duplicated.

## The honest sequencing argument

Your worry is debugging twice.  The important fact is that **neither feature is
involved in the current stall**:

* the kernel stops at 0.117 s with the hypervisor armed *and* with the hypervisor
  completely absent (control run) - so that bug is machine-model/kernel, and
  debugging it now is not wasted work that these features would invalidate;
* VM86 fixes something that is *impossible today* (AP launch with PG=0);
* shadow paging fixes something that is *not currently reached* (a guest that
  insists on PG=0) - the Linux 64-bit entry does not need it, proven by
  LifeboatLinux booting to 0.117 s through that path.

Therefore: **VM86 first**, because it enables a path that cannot work at all, and
**shadow paging second**, behind a PCD, because it only matters for guests that
demand paging off - which is exactly the "arbitrary OS" case you care about, but
it is not blocking anything we can run right now.

## Concrete work items

### A. VM86 AP launch (first)

1. New builder `SipiSetupVm86Guest(Ctx, Vector)`:
   - CR0 = current | PG (fixed-0 satisfied), CR4 = current | PAE;
   - CR3 = `gVmxHostBlock.Pml4Phys` (identity);
   - EFER LMA=0 (already the case for the AP path);
   - CS: selector `vector<<8`, base `vector<<12`, limit 0xFFFF, AR = 16-bit code
     DPL 3, RFLAGS.VM = 1;
   - SS/DS/ES: base `vector<<12`, limit 0xFFFF, AR = 16-bit data DPL 3;
   - RIP = 0 (the SIPI starts at offset 0 of the segment).
2. Keep the existing SIPI interpreter behind its PCD; select with a new
   `PcdSse42HvSipiUseVm86`.
3. Exception bitmap: add #GP (bit 13) for the VM86 transitions; I/O bitmap already
   traps the ports the stub uses.
4. Turn on CR4.VME for the AP when the CPU allows it, so `int n` and `cli/sti`
   are handled by hardware through the V86 IVT/VIF instead of by us.
5. Validate with the 2-CPU rig: the AP should reach the stub's first
   protected-mode instruction, at which point `mov cr0` traps and the existing
   CR0 handler takes over.

### B. Shadow paging (second, behind a PCD)

**Superseded 2026-12-06:** the PCD was never added.  The feature is compiled in
unconditionally (`SSE42HV_SHADOW_PAGING 1`, `Internal.h`) and the dead
`PcdSse42HvShadowPaging` was removed (`docs/V48_AUDIT_FIXES.md` L-13).  The
text below is the original proposal, kept for the record; see
`SHADOW_PAGING_DESIGN_AND_STATE.md` for the current state and
`WINPE_BLOCKER2_FIX.md` for the measured 25H2 path.

Reuse the parked branch `wip-shadow-paging` but with the two bugs found there
fixed: take the "guest cleared PG" decision from **NewCr0** (not the merged
value, which always has PG set), and keep CR4.PAE/EFER-LME forced while shadowing.
Gate the whole thing on `PcdSse42HvShadowPaging` (default off) so the default
build keeps today's behaviour.  (Not implemented - the final design removed the
PCD and compiles the feature in; see the note at the top of this section.)

## What this gives us for arbitrary OSes

* any guest that turns paging off (legacy boot protocols, 16/32-bit loaders,
  real-mode thunks) works, because the VMM keeps the real state legal;
* any AP bring-up that expects an 8086 environment works natively, with hardware
  doing the 16-bit semantics - which removes the interpreter's latent bugs from
  the trust path entirely;
* both are invisible to the guest: it sees PG=0 / VM86 exactly as hardware would.

## Debugging plan (to avoid doing it twice)

Build one image with **both PCDs on**, and debug that: the RIP sampler
(preemption timer, `docs/DEBUGGER_BUILD_AND_RIP_SAMPLING.md`) plus the Bochs
debugger build are already in place.  Only if the combined image misbehaves in a
way that cannot be attributed do we bisect by PCD - that is a configuration flip,
not a code change.
