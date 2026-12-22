# V26 pending-audit fixes: xAPIC for Linux, and the V24 real findings

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-11-30 (round 8).  Repo `work/Sse42HvDxe-pending`, branch
`pending-audit`, based on **`fba0f59`** (branch `v25-ebs-ap-park`, the xAPIC
platform default).  Linked worktree; the shared tree and its branches were not
touched.  Private build package `Sse42HvPending`
(`bochstest\pending_build.ps1`); the shared `edkenv\edk2\Sse42Hv` package was
resynced only for the canonical `tools\build_efi.ps1` artifact at the end.

## 1. TASK 1 - xAPIC is the default for Linux too

### 1.1 The committed default is xAPIC everywhere

* `Sse42HvDxe.dsc` / `.dec`: `PcdSse42HvForceX2ApicPlatform|FALSE`,
  `PcdSse42HvLinuxDropIoApic|FALSE`.
* `ApicLockX2ApicPlatform()` early-returns unless the Force PCD is TRUE, and it
  is the **only** writer of `mX2ApicPlatformLocked`; `IA32_APIC_BASE[10]`,
  `ARCH_CAP_XAPIC_DISABLE`, the MADT type-9/type-10 conversion and the
  IO-APIC drop all read that lock.  No path claims x2APIC with the PCD FALSE.
  The one remaining x2APIC-shaped claim is CPUID.01H:ECX[21] (x2APIC
  *capability*, as on real Wolfdale); APIC_BASE[10] stays 0 and the guest
  drives the real 0xFEE00000 page.
* Rig evidence: the xAPIC-profile logs contain
  `ACPI: xAPIC platform profile (PcdSse42HvForceX2ApicPlatform=FALSE)`,
  `MADT rewritten (xAPIC profile)` and no `x2APIC platform locked` line.

### 1.2 Is `PcdSse42HvLinuxDropIoApic` still needed?

**For the default profile: no.**  Every use of the PCD is gated on
`ApicX2ApicPlatformLocked()`, which is FALSE in the xAPIC profile, so the PCD
is inert there: the firmware's real IO-APIC entry is kept and Linux is happy
with xAPIC + IO-APIC.  The Linux rigs therefore build with the **committed
defaults** (both PCDs FALSE); the private build script prints
`private DSC: ForceX2Apic=FALSE LinuxDropIoApic=FALSE`.

**For the x2APIC profile: yes.**  Linux 6.10 still `BUG_ON`s in
`setup_IO_APIC()` on BIOS-enabled x2APIC + IO-APIC without interrupt
remapping (established in earlier rounds; the profile build used here has both
PCDs TRUE and boots).  The PCD is kept for that profile, not for the default.

### 1.3 Empirical result (this is the load-bearing part)

| rig | profile | result |
|---|---|---|
| **Clover 2 CPU** (`lb_pending.bin`, `clover_x_master.img`) | **committed defaults** | `/init`; `smp: Brought up 1 node, 2 CPUs`; KAT 80/0; `S3 ARMED`; 0 resets / VM-entry failures / `check_CR0` / gate flood |
| **Clover 1 CPU S3** (`lb_pending_s3.bin`, `bc_p_clover1.txt`, `clover_n_s3_master.img`) | **committed defaults** | `S3INIT: WAKE-OK (suspend returned 0x0000000000000003)` + `ALIVE after resume`; KAT 80/0; `S3 ARMED`; 1 suspend + 1 resume vector; 0 resets / faults |
| **OVMF 2 CPU** (`lb_pending.bin`, `OVMF_z.fd`) | **committed defaults** | `/init`, KAT 80/0, `S3 ARMED`, 0 resets/VM-entry failures - but **CPU1 does not come up** (`CPU1 failed to report alive state`, `smp: Brought up 1 node, 1 CPU`).  See 1.4. |
| **OVMF 1 CPU** (`bc_p_ovmf1.txt`, same driver) | **committed defaults** | `/init` (13.7 s guest), KAT 80/0, `S3 ARMED`, MADT rewritten (xAPIC profile) - the rest of the profile is healthy |
| **OVMF 2 CPU** (`lb_pendingX2.bin`) | x2APIC profile (both PCDs TRUE) | `/init`; `smp: Brought up 1 node, 2 CPUs`; `x2apic: enabled by BIOS` + `physical x2apic`; `Cannot disable locked x2apic` (the ARCH_CAP contract); KAT 80/0; `S3 ARMED`; 0 resets / VM-entry failures |

So: **xAPIC is fine for Linux on the production (Clover) firmware chain**,
2 CPUs and S3 included, with no PCD variant.  The OVMF *rig* still needs the
x2APIC profile to bring up its second CPU, for a Bochs-specific reason
(1.4), not because of the IO-APIC or the driver's platform model.

### 1.4 Why OVMF + xAPIC loses CPU1 under Bochs (measured, not a driver defect)

Linux 6.10 starts an AP with INIT followed immediately by SIPI (measured
203 Bochs log time units between the two ICR writes, i.e. ~203 ns, in
`bochs_p_Ovmf_pend1.log`).  The firmware-started AP (OVMF exposes both CPUs
through MP services; it is not one of this driver's self-started APs) is
HLT-parked in the guest, so:

1. the INIT wakes it and produces the reason-3 exit; `HandleInit` re-parks it
   in `WAIT_FOR_SIPI` (what real hardware does);
2. the SIPI arrives while the AP is still in VMX **root** running that exit
   handler, so Bochs' `deliver_SIPI` finds `activity_state != WAIT_FOR_SIPI`
   and drops it ("CPU 1 started up by APIC, but was not halted at that time");
3. Linux waits 10 s, reports `CPU1 failed to report alive state`, and never
   retries.

The `SIPI` VM exit never happens (reason-4 count 0 in the exit histogram), so
the driver never gets to launch the trampoline.  On real VT-x a SIPI produces
a VM exit regardless of the activity state, and the driver's `HandleSipi`
would take it (`WaitForSipi` is already TRUE) - so this is a limitation of the
Bochs SIPI model meeting Linux's zero-delay INIT-SIPI, not of the xAPIC
platform.  It is also why the Clover rig is unaffected: its AP is
**pre-parked in WAIT_FOR_SIPI** by the self-start design before the OS runs,
so the OS's INIT is blocked (architecturally a no-op) and its SIPI is the
event that starts the CPU.  Windows is unaffected too because its INIT-SIPI
gap is long enough for the exit handler (the Windows xAPIC run shows
`INIT exit: CPU1 state=0` followed by `CPU1: SIPI real-mode emulation at phys
0x00087000`).

Follow-up if OVMF-xAPIC-Linux 2 CPUs is wanted: re-park firmware-started APs
in `WAIT_FOR_SIPI` at the **last dependable handoff hook**.  In this rig
ReadyToBoot fires but the ExitBootServices notification is queued and never
dispatched (the SELFTEST loader calls ExitBootServices from a timer callback
without a TPL unwind), and the firmware's own EBS AP-park callback needs the
APs after ReadyToBoot - so the clean solution is an AP re-park triggered after
the firmware's exit-boot-services work, not at ReadyToBoot.  That is a
separate feature; the driver default (xAPIC) is correct and
production-proven on Clover.

## 2. V24-1 - NOT A BUG, not implemented

XCR0 = 0x1 at guest entry is the architectural RESET value: SDM Vol. 1 §13.3
states "XCR0[0] is always 1. The other bits in XCR0 are all 0 coming out of
RESET", and `XSETBV(0x1)` is legal (SDM Vol. 2B lists `#GP` only for an
invalid XCR, reserved bits, clearing XCR0[0], or XCR0[2:1]=10b).  `XGETBV|3`
would make the register lie; a KAT pins the contract.  No primary evidence was
found that a booting guest requires 0x3 at entry.  **Verdict: not a bug,
nothing implemented.**

## 3. V24-2 - INIT to a running AP is now a reset (fixed, `1fe880e`)

`HandleInit`'s `ApState == 3` branch used to return without touching the
guest.  Now it tears the AP down to the post-INIT state: `ApState = 1`,
`WaitForSipi = TRUE`, `SipiVector = 0`, and a park in `WAIT_FOR_SIPI`
(`VmxParkApInHlt` when `IA32_VMX_MISC[8]` is clear).  The guest's follow-up
SIPI then claims `1 -> 2` and `HandleSipi` launches the trampoline, which is
the architectural INIT-SIPI-SIPI cycle.  This matters now because with xAPIC
the guest's INIT is an MMIO ICR write the driver never sees on the sender
side, so this exit is the only place the reset can be modelled.

One measured exception is handled by the new `ApFreshLaunch` flag (Internal.h):
an INIT received while an AP is in the `WAIT_FOR_SIPI` park is architecturally
blocked there (it does not reset the processor or leave the state; the SIPI
does).  Bochs latches the masked event anyway and delivers it as the **first
VM exit after the SIPI that started the AP**, which would otherwise look
exactly like a live INIT to a running AP.  `SipiEmulateAndLaunch` arms the
flag, the dispatcher clears it on any other exit, and `HandleInit` keeps the
AP running for that one exit.  Both failure modes are now distinguishable.

**Measured:** Clover 2 CPU, xAPIC: the kernel's INIT is blocked in the park and
delivered after the launch -
`[Sse42Hv] AP 1: INIT blocked in the wait-for-SIPI park (delivered after the
SIPI launch) - AP keeps running (1)` - and the AP stays up (2 CPUs, `/init`).
The live-INIT re-park branch itself did not fire in these boots (no guest
re-INITs a running AP here); its code path is the same park sequence the
generic INIT path already uses.

Commit note: `613dc11` (V23-6) was right about the INIT **deassert** and about
not letting a re-INIT authorise a second launch on top of a running AP; it
over-corrected on **assert** by making the reset itself a no-op.

## 4. V24-3 - POP SS shadow + VM86 HLT park, fixed as a pair (`69291bf`)

* `POP SS` (emulated; it #GPs in VM86) now sets guest-interruptibility bit 1
  (`blocking by MOV SS`, SDM Vol. 3C 26.3.1.5) after the pop, so the
  instruction after it cannot be interrupted.
* The VM86 HLT park clears bits 0:1 before writing the `HLT` activity state
  (a non-active activity state + STI/MOV-SS blocking is a reason-33 entry
  failure; `HandleHlt` already did this) and restores them if the activity
  write fails.

Pairing is the point: adding the shadow without the park clear would turn
`pop ss; hlt` into a guaranteed entry failure.  Today no emulated VM86
instruction sets the bits, so this is latent-only on the rigs (no
`VM-entry failure` in any run); it is the shape a future emulated instruction
needs.

## 5. V24-4 - 16-bit stack accesses wrap at 0xFFFF (`b5f15f8`)

New `Vm86ReadStackOperand()` splits a 1-4 byte 16-bit stack operand at
`0xFFFF -> 0` (SDM Vol. 1 6.2.2) instead of bailing to the skip path, and is
used by POPF/POPFD and POP ES/SS/DS/FS/GS.  `Vm86PopIretFrame()` now wraps the
IRET frame read the same way (the push side keeps its KAT-pinned refusal; it
is a different, write path).  Not exercised by these boots (no wrapping
POPF/POP SS in the guest); the change is read-side arithmetic only.

## 6. V24-5 - the entry-failure retry re-queues the armed event (`b8c36e2`)

The reason-33/34 retry cleared `VMCS_CTRL_ENTRY_INTERRUPT_INFO` without
re-queueing the decoded event.  It now decodes vector/type: external
interrupts (type 0) and NMIs (type 2) go back on the per-CPU pending ring via
`VmxQueueInterrupt()` and the retry arms interrupt-window + HLT/MWAIT exiting
so they are delivered as soon as the guest can take them; exception
injections (type 3/6) re-execute from the guest RIP and are not re-queued.
One lost tick/NMI per CPU per boot is gone.  (Failure path only - a green boot
takes none of it; 0 `VM-entry failure:` lines in every run.)

## 7. V24-6 - AP CR4 read shadow no longer carries VMXE (`8f74d03`)

`SipiSetupVm86Guest()` and the protected-mode launch wrote
`GuestCr4 | (S->Cr4 & CR4_OSXSAVE)` into `VMCS_CR4_READ_SHADOW`; `GuestCr4` is
masked with `CR4_FIXED0`, which contains VMXE, so the AP read back
`CR4.VMXE=1` while the BSP's own shadow strips it.  Both sites now write
`(GuestCr4 & ~CR4_VMXE) | (S->Cr4 & CR4_OSXSAVE)`.  The real `GUEST_CR4`
keeps VMXE (required for VM entry).  Verified by both rigs booting and the AP
trampoline running; the shadow value itself is not printed by the rigs.

## 8. V24-7 - NOT IMPLEMENTED: bits 62:59 are ignored, not reserved

V24-7 proposed reserving PTE bits 62:59 when `CR4.PKE=0`.  The SDM paging
structure entry format (Vol. 3A 4.5) says bits 62:59 "determine the protection
key ... if CR4.PKE = 1" and are **ignored otherwise**; they are not a
reserved-bit condition and hardware raises no `#PF(RSVD)` for them while PKE
is clear (AMD APM: "Ignored if memory protection keys are disabled").
Implementing the requested check would inject spurious `#PF(RSVD)` faults.
PKE can never be 1 here (CPUID never advertises PKU/OSPKE and `CR4_FIXED1`
rejects the bit), so there is no protection-key/PKRU check to perform either,
and 58:52 must stay available (Linux soft-dirty).  The walker's comment now
records this (`de4d361`); no behaviour change.  **Verdict: not-a-bug.**

## 9. New in v25 - CPUID.7:EDX[29] gated on the profile (`fa5ae64`)

`CPUID_LEAF7_EDX_ARCH_CAPABILITIES` was advertised unconditionally while
`IA32_ARCH_CAPABILITIES` reads 0 in the default profile (`Msr.c` already gates
the MSR on `ApicX2ApicPlatformLocked()`).  Both leaf-7 paths (host-with-leaf-7
and the synthesized one) now gate the CPUID bit on the same predicate, so the
enumeration and the MSR agree in both profiles.  The x2APIC profile still
advertises it and still reports `ARCH_CAP_XAPIC_DISABLE` (Linux:
`Cannot disable locked x2apic` in the x2APIC rig).

## 10. MADT summary counts every kept entry (`9f63da8`)

`KeptCount` only counted the type-0/type-4 records; the kept IO-APIC, LAPIC
address override and other legacy records were copied but not counted.  New
`KeptOtherCount` reports them in both summaries.  Measured in the logs:
Clover xAPIC `2 processor/NMI entries kept ... 2 other entries kept`;
OVMF xAPIC `3 processor/NMI ... 3 other`; OVMF x2APIC `3 entries converted ...
2 entries kept unchanged`.  Debug-line accuracy only; the emitted table is
unchanged.

## 11. Commits

| item | commit | subject |
|---|---|---|
| CPUID ARCH_CAP gate | `fa5ae64` | fix(cpuid): gate CPUID.7:EDX[29] on the x2APIC platform profile |
| MADT summary | `9f63da8` | fix(acpi): count every kept MADT entry in the rewrite summary |
| V24-4 | `b5f15f8` | fix(vm86): wrap 16-bit stack operands at offset 0xFFFF |
| V24-3 | `69291bf` | fix(vm86): keep the MOV-SS shadow across POP SS, clear it before the HLT park |
| V24-2 | `1fe880e` | fix(vmx): reset and re-park an AP on a live INIT |
| V24-5 | `b8c36e2` | fix(vmx): re-queue the armed vector on the VM-entry-failure retry |
| V24-6 | `8f74d03` | fix(sipi): hide CR4.VMXE in the AP launch read shadows |
| V24-7 (docs) | `de4d361` | docs(guestmem): record why PTE bits 62:59 need no enforcement |
| TASK 1 (docs) | `b4929c5` | docs(pcd): xAPIC is the default for every guest, Linux included |

Every commit builds.  The rig-tested binary is from the tree at `8f74d03`
(all code commits); the two comment-only commits after it rebuild to the
**identical** EFI (`41E3B593...`, byte-for-byte), which is how the rig result
is known to apply to the final tip.

## 12. Rigs (all private; wall / exit / budget)

| rig | tag | PCDs | wall | exit | result |
|---|---|---|---|---|---|
| OVMF 2 CPU Linux | `pend1` | committed defaults | 101.7 s | -1 (marker) | `/init`, KAT 80/0, `S3 ARMED`, 0 resets/vmefail; **1 CPU** (see 1.4) |
| Clover 2 CPU Linux | `pend1` | committed defaults | 117.0 s | -1 (marker) | `/init`, `Brought up 1 node, 2 CPUs`, KAT 80/0, `S3 ARMED`, 0 resets/vmefail/`check_CR0`/gate |
| Clover 1 CPU S3 | `pend1s3` | committed defaults | 184.5 s | -1 (marker) | `S3INIT: WAKE-OK (3)` + ALIVE, KAT 80/0, `S3 ARMED`, 1 suspend + 1 resume vector, 0 resets |
| OVMF 2 CPU Linux | `pendX2` | x2APIC profile (both TRUE) | 85.5 s | -1 (marker) | `/init`, 2 CPUs, `x2apic: enabled by BIOS`, `Cannot disable locked x2apic`, KAT 80/0, `S3 ARMED`, 0 resets/vmefail |
| OVMF 1 CPU Linux | `pend1c1` | committed defaults | 200.2 s (wrapper) | -1 | `/init` at 13.7 s guest time, KAT 80/0, `S3 ARMED`; the wrapper timed out because the custom config hard-codes `com1_p_Ovmf.out`, so its meta says `EXHAUSTED-TIMEOUT` - the preserved capture is the evidence |

KAT total: **80** on every rig, 0 failures (no new emulated-instruction
semantics in this round; the V24 fixes are exit-handler paths the KAT harness
does not reach).

## 13. Artifacts

| file | size | sha256 |
|---|---|---|
| `out/Sse42HvDxe_RELEASE.efi` (canonical `tools/build_efi.ps1 -Target RELEASE`, tree `b4929c5`, shared package resynced) | 293,344 B | `E75B96BCA169FFC3EA9BAAD667617F4EA99F09AE6CE3827B22680067F4C963E4` |
| `bochstest/Sse42HvDxe_pendingFinal.efi` (production/private package, committed defaults) | 293,344 B | `41E3B59363FD6B69AFA1FE2BB55672344A4CC2C27BF6F95DF140B3C11903A041` |
| `bochstest/Sse42HvDxe_pendingX2.efi` (x2APIC profile, DropIoApic=TRUE) | 293,344 B | `F81268690EE6C75934A53DC7173A9D9C2CA920B945BE8A0FD713310348A3E6E0` |
| `bochstest/lb_pending.bin` (2-CPU Linux container, `lb_v25.bin` + final EFI) | 34,991,600 B | `EC5AD7AC698283AE2F7989E38814E4915FDF9DBBE078C5A3F6815BEF701B719B` |
| `bochstest/lb_pending_s3.bin` (S3 container, `lb_v25s3.bin` + final EFI) | 34,993,613 B | `F32B7CD4F459E9F2366177ABBFF10B94FD44C1082F6B875F09999219F2B090CA` |
| `bochstest/lb_pendingX2.bin` (x2APIC profile container) | 34,991,600 B | `3D3EFE7DFC60B131E69914A31CF8CC137502C2EB8B18977E36F8CBCEE97B1D3C` |

Capture copies (tagged, out of volatile `bochstest`):
`symbols/kd/pend1ovmf/`, `symbols/kd/pend1clover/`, `symbols/kd/pend1s3c1/`,
`symbols/kd/pendx2ovmf/`, `symbols/kd/pend1ovmf1cpu/`.

| capture | size | sha256 |
|---|---|---|
| `symbols/kd/pend1clover/com1_p_Clover_pend1.out` | 88,283 B | `5EA7630EA595E1102083DF3AE9E19370DC935294C0D58812EF4CD86717A7CB9C` |
| `symbols/kd/pend1clover/com2_p_Clover_pend1.out` | 446,865 B | `E5781CFEF0A66E2D187C081264D871A547D694A6FB0FB2760C65BB4004FF92D3` |
| `symbols/kd/pend1s3c1/com1_p_Clover_pend1s3.out` | 96,977 B | `9E31BB3351A173A43B07654740AD4FAAC2E203433A923DA840FE9A367E091EA7` |
| `symbols/kd/pend1ovmf/com1_p_Ovmf_pend1.out` | 189,540 B | `2FF09A83C541F1F632F21096C7A73DC363928CD50BB599C09E213B6E660A6B46` |
| `symbols/kd/pendx2ovmf/com1_p_Ovmf_pendX2.out` | 189,629 B | `FCE4526E6AECB22175EB6C9433E797EFC44685B691DB85714C48A6B4A8B27542` |
| `symbols/kd/pend1ovmf1cpu/com1_p_Ovmf_pend1c1.out` | 181,309 B | `DDBDF5995573ECDE0467E74068CD21379DA356AB6AD91BF45EE951221B14B176` |

The two log lines that carry the round's evidence are
`[Sse42Hv] AP 1: INIT blocked in the wait-for-SIPI park (delivered after the
SIPI launch) - AP keeps running (1)` (Clover 2 CPU) and
`CPU1 failed to report alive state` / `smp: Brought up 1 node, 1 CPU` (OVMF
xAPIC 2 CPU) versus `smp: Brought up 1 node, 2 CPUs` (OVMF x2APIC).
