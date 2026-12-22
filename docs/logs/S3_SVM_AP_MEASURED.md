# The S3-with-APs round: the measured sequence (work notes)

Rig: OVMF/CLANGPDB, `s3launcher` variant, driver `SSE42HV_SVM_LAUNCH=1`
(`SSE42HV_SVM_BACKEND` 0), Bochs 3.1.devel (harness series 0001-0015, no 0016),
`turion64_tyler`, 2 CPUs, 1 GiB, no disk, COM1 = launcher + firmware,
COM2 = driver debug.

Milestones as they appear in the run (the log files are the evidence):

1. Launcher, as the guest, publishes its own real-mode vector into BOTH FACS
   fields and writes `SLP_TYP=S3|SLP_EN`:
   `CI-LAUNCHER: S3 test - FACS+0x0C=0x9C000 FACS+0x18=0x9C000`
   `CI-LAUNCHER: S3 test - writing SLP_TYP=S3|SLP_EN; ...`
2. The driver's PM1_CNT I/O intercept classifies it and the arm state is armed:
   `S3-SVM: PM1 write port=0xB004 size=2 value=0x2401 -> SLP_TYP=1 class=1 armed=1`
3. The hook stashes the guest's vectors and overwrites both FACS fields:
   `S3 wake: FACS=0x3FBFB000 len=0x40 ver=2 guest FWV=0x9C000 X_FWV=0x9C000 page=0x9D000 backend=2`
   `S3 wake: published stub 0x9D000 - guest FWV 0x9C000 stashed (block+0x68), X_FWV 0x9C000 stashed (block+0x70); FACS+0x0C=0x9D000 ...`
4. The real OUT powers the machine down; the platform restarts at the stub and
   the post-reset C stage runs:
   `S3-SVM: post-reset entry - wake page 0x9D000, guest vector 0x9C000 (stashed raw 0x9C000/0x9C000), 2 CPU(s), HSAVE=0x3F945000 VMCB=0x3F944000`
5. VM_CR gate and SVM rebuild:
   `S3-SVM: VM_CR=0x0 SVMDIS=0 LOCK=0`
   `S3-SVM: SVM re-enabled from the reset state - EFER=0x1500 (SVME=1), VM_HSAVE_PA=0x3F945000, host identity CR3=0x3FB60000`
6. VV cache invalidation:
   `S3-SVM: VV capture cache invalidated (Vv/scan result cleared: the trampoline may have moved across the sleep)`
7. AP re-park (the AP stub's own 'H'/'P' markers on COM2):
   `[AP-S3-REPARK]HP[AP-S3-OK]`
   `S3-SVM: AP re-park: 1/1 AP(s) back under SVM after the reset (0 failure(s))`
   `[AP-S3-PARKED]`
8. Invariant:
   `S3-SVM: invariant holds - guest_visible_cpus=1 (the virtualized BSP), every other CPU re-parked`
9. Entered at the guest's stashed vector, under SVM:
   `S3-SVM: VMRUN -> guest at CS:IP 9C00:0000 (linear 0x9C000), real mode, the guest's own stashed waking vector`
10. The guest's blob runs (CPUID vendor leaf + magic) and its HLT is an idle:
    `RV<EBX><ECX><EDX>M<S3GN>` on COM1
    `SVM: CPU0 HLT idle 1 at RIP=0x52 - intercept dropped, guest halts natively until an interrupt`

Defects found on the way (all in the AMD-V/S3 path, all fixed here):

* The SVM I/O exit decoded only the first byte at RIP; a compiler's `out dx, ax`
  is `66 EF`, so the SLP_EN write was refused as "does not decode" and the run
  stopped.  Legacy prefixes are now skipped before the opcode.
* An 8-bit `in al, dx` wrote the read value over the whole RAX, clobbering AH.
  The resumed guest's serial putc keeps its character in AH while polling the
  LSR, so its output became NULs.  The read now merges into the addressed part
  of RAX only (architectural behaviour; a real OS serial driver needs it).
* The S3 arm state's `Armed` field was derived from `gVmxContext`, which the
  AMD-V path never sets; the finalize computed TRUE locally but published the
  struct with `Armed = 0`, so the SLP_EN trap dropped the write.  The decision
  is now written back before it is published.
* The re-park re-entered the AP's VMCB in its *second-entry* state (VMMCALL
  intercept cleared, RIP past the vmmcall), so the VMRUN went straight to the
  unintercepted `hlt` and never handshook: `[AP-S3-TIMEOUT]`, every status
  field zero.  The re-park now restores VMMCALL + RIP=0 before the SIPI.
* `SvmDisable()` wrote the saved EFER with LMA set, a #GP (LMA is read-only);
  reached when a launch guest stops and the host unwinds.  LMA is masked now.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11: history table added. |
| 2026-12-11 | `2326133` | s3: survive the package reset - FACS hook, AMD-V resume, AP re-park |
