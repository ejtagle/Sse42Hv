# V43: the Windows AP-bring-up bugcheck — CPUID leaf 1/4 topology overlay

Date: 2026-12-03.  Branch `v43-windows-ap-fix` off `v41-reproduced-fixes`
(`4a22734`), worktree `work\Sse42HvDxe-v41`.  Private build
`tools\build_v41.ps1`, containers `bochstest\par\lb_v43fix_*.bin`.

## 1. The regression

The v41 tree (9 reproduced-defect fixes + PAT/unknown-MSR work, KAT 140/0,
five Linux/Clover rigs green) does **not** boot Windows: on the 2-vCPU WinPE
rig it reaches `ntoskrnl` and then bugchecks
`IRQL_NOT_LESS_OR_EQUAL` / `ntoskrnl.exe` at the **AP bring-up**
(~46.5 s emulated, ~318 s wall), in two independent arms (KD late-attach and
no-KD).  The v40 baseline (`a2f24f4`) reaches the shell.

The earlier "V40 froze at the firmware splash" report was a **premature kill**:
the A/B run was stopped at 68.7 s of wall time while the guest was still in
UEFI.  Windows takes ~743 s of wall time to reach the WinPE prompt on this
rig; the v43 baseline re-run (`v43base`) reaches it with
`NUMBER_OF_PROCESSORS=2` and `crash_verdict=CLEAN`.  The rig was never broken.

## 2. Bisect

Each arm is a full v41 tree (`4a22734`) with one fix group reverted to
`a2f24f4`, built as `prod`, run on the pristine media
(`55FD134B...84AD`, unchanged before/after), 2 vCPUs, frames on.  "Crash" is
the v41 signature: `[APIC0] Deliver NMI` in the Bochs log and/or the blue
screen in the final frame.

| arm | reverted group | result |
|---|---|---|
| `v43base` | — (v40 `a2f24f4`) | **shell**, `NUMBER_OF_PROCESSORS=2`, CLEAN |
| `v41w5`,`v41w6` | — (v41) | BSOD `0xA` at AP bring-up |
| `v43boff` | B (A/D CAS) | BSOD |
| `v43vw` | A+B+H+Sipi (page walker / SIPI) | BSOD |
| `v43vx` | C/D/E (XSAVE rewrite) | BSOD |
| `v43vd` | G+I (decode / prefix scan) | BSOD |
| `v43vm` | unknown-MSR `#GP` (Msr.c) | BSOD |
| `v43vh2` | none (only `PcdSse42HvVm86GpHalt=FALSE`) | BSOD |
| `v43vc` | **all of 9fc4931** (v40 code, v41 build flags) | CLEAN (passed 56 s emulated) |
| `v43vf` | **F (CPUID topology)** | **CLEAN (passed the crash point)** |
| `v43f2` | F, leaf-0B shift only | BSOD |
| `v43f1` | F, leaf-1 EBX overlay only | CLEAN at 50.4 s |
| `v43f3` | F, leaf-4 synthesis only | CLEAN at 54.2 s |
| `v43fc` | cache-sharing field only (keep host value) | BSOD |

Two controls pin the attribution: the **v40 code with the v41 build** is
clean (so the build/PCD is not the cause), and the **v41 code with the only
PCD difference removed** still crashes (so the PCD is not the cause).  The
regression is in the v41 code, in **item F**, and it needs the **leaf-1 and
leaf-4 overlays together**: reverting either one alone survives; the pure
v41 pair does not.

## 3. Cause

`CpuidHandle()` (V41/F) overlaid two topology fields per vCPU:

* CPUID.1:EBX[23:16] = `CpuidPresentCpuCount()` and
  EBX[31:24] = `ApicCpuApicId()` (was the host's passthrough), and
* a synthesized CPUID.4 (EAX[31:26] = Cpus-1, EAX[25:14] = 0, EDX = APIC ID)
  over the host's cache descriptors.

Each value is individually defensible, and the **boot KAT pinned the pair**
(`CPUID_LEAF_0B`).  But Windows 11 25H2 builds its per-processor topology and
cache-sharing masks from leaf 1 + leaf 4 during AP bring-up; the overlaid pair
describes a package the host's cache descriptors do not (2 cores in the
package with a 1-logical-processor cache-sharing count and the host's shared
L2 still described in the next subleaves), and the AP faults at high IRQL
right after its first POPCNT/XGETBV sequence — `IRQL_NOT_LESS_OR_EQUAL`,
`ntoskrnl.exe`.  The Linux/Clover rigs never read this combination the same
way, which is why they stayed green.

The fix keeps the **architecturally correct leaf-0B core shift**
(`ceil(log2(Cpus))`, the V41/F statement Windows actually consumes first) and
**withdraws the two risky overlays**: CPUID.1 EBX and CPUID.4 are passed
through from the host again, exactly as v40 shipped them and as Windows
booted them.

## 4. Fix

`Cpuid.c`:

* the `Ebx = (Ebx & ~0xFF00FF00u) | ...` overlay in the leaf-1 case is
  removed (a comment records why);
* the synthesized `case 0x4` is removed (host passthrough);
* the leaf-0B `Eax = CoreShift` and the no-PMU `case 0xA` are **kept**.

`EmulatorKAT.c`: the `CPUID_LEAF_0B` KAT no longer pins the withdrawn
leaf-1/leaf-4 overlays (the per-CPU APIC-ID checks against MSR 0x802 stay);
the leaf-0B shift table and sub-leaf checks stay.  KAT count is unchanged.

## 5. Evidence

(to be filled: shell frames, NUMBER_OF_PROCESSORS=2, KeActiveProcessors mask,
KAT 140/0, five rigs, sha256)
