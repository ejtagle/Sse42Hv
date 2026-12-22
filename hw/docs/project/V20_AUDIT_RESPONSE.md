# Third audit (v20) response — verification report

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Branch `v20` in `work/Sse42HvDxe-v20` (linked worktree), based on `38f61bb`
(the HLT/MWAIT wake fix from `bsp-timer-s3`, merged first).  Commits:

```
2be37be test(kat): make the VM86 interrupt-frame KAT self-proving
21b827b fix(misc): MADT RSDP validation, SIPI stack write check, and small audit items
2c9fc0f fix(emu): PCMPESTRI/PCMPESTRM use EAX/EDX and ECX in 16-bit mode
15dce37 fix(vm86): push the interrupted CS:IP in the architectural interrupt frame
38f61bb (master) fix(vmxexit): never lose a queued external interrupt behind HLT/MWAIT
```

Builds use a private package dir (`edkenv\edk2\Sse42HvV20`, output
`Build\Sse42HvV20`), never the shared `Sse42Hv`/`Sse42HvW`/`Sse42HvA`:

```
powershell -File bochstest\v20_build.ps1 -Tag <tag>                     # Linux rig: LinuxDropIoApic=TRUE
powershell -File bochstest\v20_build.ps1 -Tag <tag> -LinuxDropIoApic off # production
```

## STEP 1 — the interrupt-frame claim: verdict

**The audit read the code correctly; its reachability/impact claim is wrong.
The frame was still fixed, and the missing test now exists.**

What the code did (HEAD 515aa97, `VmxExit.c`):

* `EmulateVm86SoftwareInterrupt()`'s INT n branch wrote, in memory order,
  `[S-2]=IVT IP`, `[S-4]=IVT CS`, `[S-6]=FLAGS`, i.e. the final frame was
  `[SP]=FLAGS, [SP+2]=handler CS, [SP+4]=handler IP` instead of
  `[SP]=return IP, [SP+2]=return CS, [SP+4]=FLAGS`.
* `EmulateVm86HardwareInterrupt()` did the same with the IVT target as the
  return address.

That is a real defect: an IRET pops IP from `[SP]` and FLAGS from `[SP+4]`
(SDM; Bochs `iret.cc` `iret16_stack_return_from_v86()` pops IP, CS, FLAGS in
that order; Bochs's VME redirect `cpu/vm8086.cc: v86_redirect_interrupt()`
pushes `flags`, then `old_CS`, then `old_IP`).

Why it does not break the working boot:

* **INT n in a BIOS thunk is virtualised by CR4.VME, not by this code.**
  Bochs calls `v86_redirect_interrupt()` only for `BX_SOFTWARE_INTERRUPT`
  (`cpu/exception.cc:772`), and the driver's INT branch is gated on
  `!Vm86Vme`.  The Clover production log shows `VM86Vme=1` at every thunk
  entry (569 lines in the final run), and the thunk's real work is visible as
  `VM86: string I/O ... OUTSD (rep) port=0x1F0` — the BIOS disk I/O succeeds.
  The fallback's INT branch has never executed on either rig.
* **`EmulateVm86HardwareInterrupt()` had never executed either.**  All
  recorded `com2` logs (80+ files) contain **zero** `VM86: delivering vector`
  lines: a thunk runs with VIF=0, so no external interrupt is delivered to it
  by emulation.  The OVMF rig never enters VM86 at all (0 `VM86Vme` lines).

So "every interrupt and INT n in a BIOS thunk can never return" is false for
the working system: those paths were dead on both rigs.  The code was wrong,
though, and is reachable on a platform whose `CR4_FIXED1` drops VME (or if a
timer interrupt arrives while a thunk is interruptible), so it is fixed:

* `Vm86PushInterruptFrame()` / `Vm86PopIretFrame()` (VmxExit.c, exported in
  VmxExit.h) are the single implementation of the real-mode frame.  The push
  writes `[SP]=IP`, `[SP+2]=CS`, `[SP+4]=FLAGS`; the values are the
  **interrupted** CS:IP (`VMCS_GUEST_RIP` / `VMCS_GUEST_CS_SELECTOR`), and the
  IVT target is only loaded into CS:IP.  `INT3`/`INTO` advance 1, `INT n` 2
  (INTO is a no-op when OF=0).  The hardware path pushes VIF as the stacked IF.
* `EmulateVm86SoftwareInterrupt()`'s IRET branch uses the pop helper.

Round-trip evidence: `[KAT] PASS VM86_INT_IRET_ROUNDTRIP` runs on both rigs
(final logs).  The KAT pushes with the production helper, verifies the raw
`[SP]/[SP+2]/[SP+4]` image, pops with the production IRET helper and requires
the originating `CS:IP` and FLAGS back; it also writes the OLD reversed frame
by hand and requires the pop to see exactly the old mis-decode
(`IP=FLAGS`, `FLAGS=handler IP`), so a reversed push+pop pair cannot pass, and
it rejects a stack-wrap frame.

## NV1 — PCMPESTRI/PCMPESTRM 16-bit mode (confirmed)

Fixed in `2c9fc0f`: the explicit lengths are read from the full EAX/EDX and the
index is written as a full zero-extended ECX in every mode.  The signed-length
rule is unchanged.

Differential (`bochstest\v20_pcmpxstr_diff.out`, harness
`scripts/pcmpxstr_diff.cc`, built with `clang++ -O2 -std=c++17`):

```
vectors: 16384 (long mode, unchanged)     divergent: 0
mode16 vectors: 8192 (explicit forms, high-half lengths)
mode16 divergent with the old AX/DX read: 2742
mode16 divergent after the NV1 fix (EAX/EDX): 0
```

The in-guest KAT header was regenerated with `--emit-kat ... --neg`
(1040 rows: the 1030 long-mode rows plus 2 negative-length and 8 Mode16 rows).
`PCMPXSTR_MODE16` runs the new rows with `EmulatorSetDecodeMode16(TRUE)` and
checks all 64 bits of RCX; the audit's example (EAX=0x00010005) is one of them
(fixed: length 16, match at index 1, CF+ZF set, SF clear; old: length 5, no
match, index 16, SF set).

## Per-item status

| item | status | commit |
|---|---|---|
| Step 1 interrupt frame + round-trip test | fixed (audit's impact claim corrected) | 15dce37 + 2be37be |
| NV1 PCMPESTRI/PCMPESTRM 16-bit | fixed + differential + KAT | 2c9fc0f |
| AP cache bug (`CR0.CD|NW` at both CR0 sites; 4584 already correct) | fixed | 15dce37 |
| NV2 park interruptibility | fixed | 15dce37 |
| NV3a XSAVE-family guard | fixed + 4 KATs | 2c9fc0f |
| NV3c VmxResumeFailure sentinel loop | fixed | 15dce37 |
| NV3d forced-x2APIC message | fixed | 21b827b |
| NV3e MadtFindRsdp signature check | fixed (reuses `RsdpSignatureOk`) | 21b827b |
| NV3f RDRAND/RDSEED comment | fixed | 2c9fc0f |
| NV3g EmulatorEmulateStream over-read | fixed (length parameter, zero-pad) | 2c9fc0f |
| Sipi `SipiStackAddr` write direction | fixed (22 call sites) | 21b827b |
| S3 `S3WakeChainEntry` EFIAPI | fixed | 21b827b |
| HandleCrAccess CR4.OSXSAVE read shadow | fixed (real CR4 keeps it) | 15dce37 |
| unhandled VM86 #GP fails loudly | fixed (halt, no RIP skip) | 15dce37 |
| NV3b park detection via ACTIVITY_STATE | report only, not changed | — |
| NV3h Clover compat map non-conformance | report only, not changed | — |

`VmxExit.c:4584` (`VmxEnterVm86RealMode`) already stripped CD/NW and was left
as is.

## Rig results (final tree, 2be37be)

Artifacts: Linux rig build `Sse42HvDxe_v20c.efi` 276,800 B sha256
`6F6E8DBE8BB2807A8E68FC021C481DBB8DCA8FDAE24575E1C7CD89E595D45050`;
containers `lb_v20c.bin` `721D97F9...` (production initrd-less) and
`lb_v20c_s3.bin` `7D9C4B20...` (S3 test initrd, repacked from `lb_s3fix3.bin`'s
kernel+initrd tail).  Production build (LinuxDropIoApic=FALSE)
`Sse42HvDxe_v20final_prod.efi` 276,800 B sha256 `B8E0FCB1...`.
Baseline at 38f61bb was 265,664 B (`B68D4C17...` production,
`2EDB3E82...` Linux build); the delta is the KAT vectors/helpers and the new
code.

| rig | wall / exit | result |
|---|---|---|
| OVMF 2 CPU | 98.6 s / -1 | `/init`, 2 CPUs, `x2apic: enabled by BIOS` + `physical x2apic`, S3 ARMED, 2 type-9, **KAT 73/73**, resets 0, VM-entry failures 0, triple faults 0, panic 0 |
| Clover 2 CPU | 119.6 s / -1 | `/init`, 2 CPUs, **KAT 73/73**, S3 ARMED, check_CR0 0, gate 0, resets 0, VM-entry failures 0, panic 0 |
| Clover 1 CPU S3 | 149.9 s / -1 | **`S3INIT: WAKE-OK`**, KAT 73/73, `MADT built: 1 type-9`, check_CR0 0, gate 0, resets 0, triple faults 0 |

KAT total is 73 (was 67): +1 `VM86_INT_IRET_ROUNDTRIP`, +1 `PCMPXSTR_MODE16`,
+4 XSAVE/XGETBV guards.  Both rigs were run on the tree containing all three
fix commits (tag `v20b`) and again after the test-only negative-control commit
(tag `v20c`); per-intermediate-commit pairs were not re-run separately.

## Reproduce

```
clang++ -O2 -std=c++17 -o %TEMP%\pcmpxstr_diff.exe scripts\pcmpxstr_diff.cc
%TEMP%\pcmpxstr_diff.exe                                   # differential report
%TEMP%\pcmpxstr_diff.exe --emit-kat EmulatorKATPcmpxstr.h --neg   # regenerate KAT
powershell -File bochstest\v20_build.ps1 -Tag t           # Linux rig build, LinuxDropIoApic=TRUE
powershell -File bochstest\winfix_run.ps1 -Mode Ovmf   -Tag t -Lb lb_t.bin -Seconds 240
powershell -File bochstest\winfix_run.ps1 -Mode Clover -Tag t -Lb lb_t.bin -Seconds 260
# 1-CPU S3: repack an S3 container's tail (lb_s3fix3.bin) with the new driver, then
powershell -File bochstest\run_p.ps1 -Mode Clover -Tag t_s3 -Config bc_p_clover1.txt `
  -Master clover_n_s3_master.img -Lb lb_t_s3.bin -Efi Sse42HvDxe_t.efi `
  -StopMarker "S3INIT: WAKE-OK,Kernel panic,S3INIT: FAIL" -Seconds 280
```
