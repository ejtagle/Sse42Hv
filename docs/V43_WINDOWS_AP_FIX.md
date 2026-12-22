# V43: the Windows AP-bring-up bugcheck — CPUID leaf 1/4 topology overlay

> **Historical record.** This document records the state of the project as of revision V43 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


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

### 5.1 Windows, two arms (`v43w1b`, `v43w2b`)

Pristine media `55FD134B...84AD` (unchanged before/after both arms), 2 vCPUs,
prod build `1BC83AD6...`, container `lb_v43fix_win.bin` (unchanged).  Both
arms: `crash_verdict = CLEAN`, no blue field (49.8% is the WinPE desktop
background), 110/106 distinct frames, and the final frame is the WinPE
`startnet.cmd` console with the prompt `X:\Windows\System32>` (after
`wpeinit`).  Both logs show the OS AP bring-up:

```
[Sse42Hv] CPU1: SIPI vec=0x01 -> launch (activity=3 waitSipi=1 apState=1 sipiPark=0)
```

and CPU1 keeps executing guest code through 80 s emulated (its last logged
`XGETBV` #UD is at 80.27 s / 80.92 s; the guest itself runs to 222.8 s
emulated) — the same per-CPU activity evidence the V40 document used.
Frames: `symbols\kd\v43w1b\last_frame.png`, `symbols\kd\v43w2b\last_frame.png`.

The `NUMBER_OF_PROCESSORS=2` text and the `KeActiveProcessors` mask were not
re-captured on this tree: the keyboard-injection path that types `set N` into
the WinPE console did not reach the two arms (the same key file worked on the
`v43base` baseline arm), and the KD-enabled private media used for the mask
probe is blocked by a **separate V41 unknown-MSR defect** (section 6).

### 5.2 KAT

`v43k1` (OVMF 2-CPU, diag): **KAT 140 passed, 0 failed**, 2 CPUs, `/init`.
The count is unchanged; only the withdrawn CPUID leaf-1/leaf-4 cross-checks
were removed from `CPUID_LEAF_0B` (the leaf-0B shift table and the APIC-ID
checks against MSR 0x802 stay).

### 5.3 Rigs (pool `v43p17`, final binaries)

| tag | rig | result |
|---|---|---|
| `v43r_ovmf` | OVMF 2-CPU, lin | **GREEN** `smp: Brought up 1 node, 2 CPUs`, `/init` |
| `v43r_kat` | OVMF 2-CPU, diag | **GREEN** KAT **140/0**, 2 CPUs, `/init` |
| `v43r_x2` | OVMF 2-CPU, x2APIC | **GREEN** 2 CPUs, `/init` |
| `v43r_clov` | Clover 2-CPU, s3test | **GREEN** KAT **140/0**, 2 CPUs, `/init` |
| `v43r_s3c1` | Clover 1-CPU S3 | **GREEN** `S3INIT: WAKE-OK (0x3)`, KAT **140/0**, `/init` |

All five: exit 0, no VM-entry failure, no triple fault.

### 5.4 v42 branch, Windows

The independent `v42-boot-path-fixes` tree (`9f6209e`, prod `543195F5...`,
container `lb_v42f_win.bin`) was run on the same rig: it reaches the WinPE
shell (`symbols\kd\v43v42\last_frame.png`) and never takes the v41 AP crash
(`Deliver NMI` count 0, `crash_verdict` CLEAN).  v42 is clean on Windows.

### 5.5 Artifacts (final tree, single sequential build)

| profile | bytes | sha256 |
|---|---|---|
| prod | 499,104 | `1BC83AD6EA4197F14952F8C4D5D92EB87C0FBF0FB092C504C8F74466485CA15F` |
| diag | 499,104 | `B27E3835F025796B12C8CE319D0F51A23D0A04E52F79E4506A5932ABCE684EAC` |
| lin | 499,104 | `E4A92FD2820B2FFAFF4B1F9D79E72F8ADDA113F90D232BA392C0F768A447B9CD` |
| x2 | 499,104 | `AAB621A819CD9E498DA2EC138CE97AEA236B4C9E100A94C3DD7499BB309A55A7` |
| s3test | 499,104 | `A1F626602536B37F6283A50409B74FD26B5ADC1F2DA03E437F9F4D5D8B2F1FA1` |

Containers `bochstest\par\lb_v43fix_{win,kat,lin,x2,s3}.bin`; the rig
containers were repacked with `tools/repack_container.py` from the verified
v41 kernel payload (34,698,240 bytes, unchanged).

## 6. Residual risk

1. **KD-enabled media blocked by the V41 unknown-MSR policy.**  With
   `KernelDebuggerEnabled=TRUE` (the private `winpe_m2_kd.img` byte copy used
   for the kernel-online probe), the kernel reads MSRs `0x19A..0x19D` on the
   debugger path; the V41 unknown-MSR default delivers #GP(0) and prints
   eight `MSR-UNKNOWN-GP` lines, after which the late KD break-in is never
   latched.  This is a *diagnostic-configuration* defect, not a shipping one
   (the pristine media has the kernel debugger disabled and boots cleanly).
   A one-line `mMsrDeviations[]` entry per MSR (read zero, as pre-V41 did)
   would unblock the `KeActiveProcessors` re-measurement; it was not shipped
   in this commit because it needs its own Windows arm and the mask probe.
2. The withdrawn leaf-1/leaf-4 overlays were the V41/F "one topology model"
   statement.  Leaf 0B's core shift (the field Windows consumes first) is
   kept and KAT-pinned; the leaf-1 package size and leaf-4 cache descriptors
   are the host's.  A future CPUID topology change must be validated on a
   Windows AP arm, not only with Linux/Clover.
3. Real-hardware S3 remains unproven (unchanged).
