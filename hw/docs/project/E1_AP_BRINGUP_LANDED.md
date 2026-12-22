# E1 landed: the SIPI AP runs the Linux trampoline and Linux brings up 2 CPUs

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Status date: 2026-11-27 (late evening).  Repo `work\Sse42HvDxe`, branch
`e1-final`, HEAD `be202c7` (six commits on top of `ea1ca99`).  Driver
`out\Sse42HvDxe_RELEASE.efi` 180,192 B sha256
`4150BBC614D6BBA1749C72730D1B99E78D6F1584E6CCCDABFE9ECB43549A5A67`; container
`bochstest\lb_u.bin` sha256
`9742187F724CE6ACC454601175C33DB8FE047283ABDAA90D3F08C96A4FC9E9D2`.
`SSE42HV_SIPI_SENDER_LAUNCH` is now **1**.

## Verdict

* **`smp: Brought up 1 node, 2 CPUs`** on the OVMF rig, twice, with the same
  binary; Linux still reaches `/init` (12.2 s and 12.6 s guest time - faster
  than the 1-CPU boot), 40/40 KAT, x2APIC self-test OK, S3 ARMED, MADT 2 type-9,
  panic 0, resets 0, VM-entry failures 0, triple faults 0, root NMI 0.
* **Clover stays green** with the same binary: `/init`, 40/40 KAT, exactly one
  `[SELFTEST] entry`, `check_CR0` 0, resets 0, gate 0, VM-entry failures 0.
  Clover never reaches ReadyToBoot, so the x2APIC handoff and MADT rewrite do
  not happen there; it keeps its single-CPU xAPIC path.
* The AP reaches the kernel and reports alive: `CPU1 failed to report alive
  state` is **0**.

## Why the AP previously stopped (the two root causes)

### 1. CR3-load/store exiting was never requested

The primary processor-based controls only asked for MSR bitmaps and I/O
bitmaps.  On this CPU class (Bochs core2_penryn VMX) the CR3-load and CR3-store
exits are **not mandatory**: `IA32_VMX_PROCBASED_CTLS` allows bits 15/16 to be
0, so a driver that does not ask gets no CR3 exits at all.  The readback now
prints them:

```
VMX: procbased ctrls readback=0x1601E172 (... CR3-load bit15 = 1, CR3-store bit16 = 1 ...)
```

Without the load exit, the AP trampoline's `mov cr3, trampoline_pgd` at
`0x9A036` executed natively while the guest was in 32-bit PAE, so the CPU
walked the long-mode PML4 as a PDPT and triple-faulted:

```
[Sse42Hv] SIPI/VM86: CPU1 left VM86 at rip=0x1044 -> protected mode (CR0=0x80050033)
[Sse42Hv] *** GUEST TRIPLE FAULT *** rip=0x9A036 ... cr3=0x3FB0D000 cr4=0x20F0
[Sse42Hv]   faulting insn @0x9A036: 0F 22 D8 ...        (mov cr3, eax)
```

That was the "Blocker 2" stopping point of `E1_E2_SMP_STATUS.md`, previously
described as "the emulator rejects the VM entry right after the CR4 write".  It
was not a VM-entry rejection: the exit that preceded the triple fault was
reason 28 (CR access) for the **CR4** write, and the CR3 write never trapped.

### 2. RDMSR 0x802 (x2APIC ID) read as 0

`ApicMsrRead()` synthesises 0x802 (ID) and 0x803 (version), but
`ApicIsX2ApicMsr()` only consulted `ApicMsrToOffset()`, which has no entry for
them (they have no xAPIC MMIO twin).  The read fell through to the generic MSR
path and returned 0.  Linux's `secondary_startup_64` finds its CPU number with:

```
mov $MSR_X2APIC_ID, %ecx ; rdmsr ; ... ; lookup cpuid_to_apicid[]
```

so CPU1 resolved to CPU0, adopted CPU0's per-CPU data and CPU0's thread stack,
and never became CPU1.  Symptoms measured before the fix: the AP went silent
right after its EFER RDMSR (no further exits, never reached the kernel), and
the BSP was corrupted - `Attempted to kill init! exitcode=0x00000004` panics in
two runs.  After the fix the AP does `mov cr4`/`mov cr3`/CR4-timer setup in
kernel code (`0xFFFFFFFFA7C2D8xx`) and reports alive.

A third, smaller defect kept the launch from being deterministic: the guest's
SIPI ICR write was forwarded to the physical APIC *in addition to* the
sender-side launch.  A SIPI delivered to a VMX non-root CPU is not modelled as
a VM exit here, so the AP also started natively at the trampoline vector in its
stale firmware context and raced the VM86 launch.  The ICR write is now
suppressed while the launch owns the AP (`SIPI: physical delivery suppressed
for vector=0x99 (hypervisor-owned AP startup)`).

## The other E1 defects, and where they landed

| defect | commit |
|---|---|
| `HandleInit` never linked to `SipiEmulateAndLaunch`; `ApState` 2->3 claim; `HandleSipi` double-launch guard | `0687261` |
| `SipiSetupVm86Guest` missed `CR0_FIXED0.NE` (`VMENTER FAIL: VMCS guest invalid CR0`) | `0687261` |
| VM86 entry left the AP in HLT activity state; GDTR/IDTR not set | `0687261` |
| EFER.LMA/CR3 sequencing: LMA must not be live while the identity PAE PDPT is; deferred CR3 is committed at the EFER write | `0687261` |
| VM86 `mov cr0` with PG=0: keep real PG=1 + identity CR3 + PG=0 read shadow | `0687261` |
| unhandled-#GP skip did not cover an AP in VM86 (re-injection loop) | `0687261` (per-CPU `SipiVm86Guest` flag) |
| VM86 `WBINVD`/`INVD` and `IA32_MISC_ENABLE` 0x1A0 (`cli; wbinvd`, `verify_cpu`) | `ad16490` |
| CR3-load/store exiting not requested | `f7d9df6` |
| x2APIC ID/version MSR recognition | `5b94630` |
| AP triple fault reset the platform | `cbcfcfe` |
| launch enabled | `be202c7` |

An AP triple fault is now contained: it is logged and the AP is parked
(`CPU%lu triple fault contained: AP parked, platform NOT reset`).  Only the BSP
still resets, because the machine cannot continue without it.

## PUSHFD (`66 9C`): the sizing was already correct

The hypothesis that `66 9C` had the same prefix-skip sizing bug as the `66 9D`
POPFD defect fixed in `10a8bbe` is **not confirmed**.  The PUSHFD path in
`EmulateVm86SoftwareInterrupt()` already sizes from `RawFirst`, which
`HandleVm86Privileged()` captures at the instruction start before the
prefix-skip loop, and advances `RIP+1` from the post-prefix RIP - the same
mechanism `10a8bbe` installed for POPFD.  The final log proves the full
instruction is consumed:

```
EXC#2 cpu1 vec=13(#GP) rip=0x1054  insn: 66 9C 66 58 66 89 C3 66 35 ...
EXC#3 cpu1 vec=13(#GP) rip=0x1063  insn: 66 9D 66 9C 66 58 66 39 C3 ...
EXC#4 cpu1 vec=13(#GP) rip=0x1065  insn: 66 9C 66 58 66 39 C3 0F 84 ...
EXC#5 cpu1 vec=13(#GP) rip=0x10F1  insn: 0F 32 ...              (RDMSR 0x1A0)
```

`66 9C` at 0x1054 is followed by `66 9D` at 0x1063 and `66 9C` at 0x1065 -
i.e. pushfd (2 bytes: 0x1054 -> 0x1056), pop eax/mov/xor/push eax (0x1056 ->
0x1063), popfd (2 bytes: 0x1063 -> 0x1065), pushfd again - and the AP then
proceeds to `verify_cpu`'s MISC_ENABLE read and on to the kernel.  A 2-byte
push or a 1-byte advance would have failed verify_cpu's `cmp ebx,eax` and
halted the AP there.

What *was* real about the old observation is the recursive re-injection: an
unhandled #GP from an AP in VM86 was not skippable (the skip was gated on
`GuestVm86Mode`, which only the BSP thunk sets), so it was re-injected into the
real-mode IVT until the platform died.  That is fixed by extending the skip to
`SipiVm86Guest`.  Note: gating that skip on `RFLAGS.VM` instead (one VMREAD in
the #UD path) was measured to re-open a latent SMP bring-up hang - see below -
so the per-CPU flag is used.

## New finding: latent SMP bring-up hang with a raw SIPI to a non-root AP

With the switch OFF, a guest SIPI to a VMX non-root AP is forwarded to the
physical APIC and the AP starts natively at the trampoline vector in its stale
firmware context.  Whether that derails the BSP's `Booting SMP configuration`
wait is timing-sensitive: builds that differ by a few dozen bytes of unrelated
code flipped between 3/3 boots to `/init` and 2/2 deterministic hangs (no exits
after ~8000, BSP silent).  Two builds that hung: C3 with an extra RFLAGS VMREAD
in the #UD path, and C4 (the AP triple-fault containment).  The same builds
without the extra VMREAD booted 3/3.  With the switch ON this path is gone: the
physical SIPI is suppressed and the AP is launched through the INIT kick, which
is deterministic (2/2 OVMF runs to 2 CPUs).  Do not re-enable forwarding the
SIPI while `SSE42HV_SIPI_SENDER_LAUNCH` is 1.

## Verification (same binary, both rigs, private `bc_u_*`/`run_u.ps1` rig)

Driver `out\Sse42HvDxe_RELEASE.efi` 180,192 B sha256 `4150BBC6...`,
container `lb_u.bin` sha256 `9742187F...`.  Private OVMF_u.fd / flash_u.fd /
clover_u.img copies; shared images untouched.

| run | wall | exit | budget | result |
|---|---|---|---|---|
| OVMF final1 | 89.3 s | -1 (killed at marker) | 200 s, marker stop | `/init` @12.17 s, **2 CPUs**, KAT 40/40, x2APIC OK, S3 ARMED, 2 type-9, panic 0, resets 0, VM-entry 0, triple 0 |
| OVMF final2 | 100.1 s | -1 | 200 s, marker stop | `/init` @12.59 s, **2 CPUs**, KAT 40/40, panic 0, triple 0, VM-entry 0 |
| Clover final1 | 116.1 s | -1 | 200 s, marker stop | `/init`, KAT 40/40, one `[SELFTEST] entry`, check_CR0 0, resets 0, gate 0, VM-entry 0 |

Guest SMP line (both OVMF runs):

```
[    7.862727] smp: Brought up 1 node, 2 CPUs
[    7.864393] smpboot: Total of 2 processors activated (1599.67 BogoMIPS)
```

AP launch evidence (com2):

```
SIPI: physical delivery suppressed for vector=0x99 (hypervisor-owned AP startup)
SIPI/VM86: shadow paging ON at the PE transition (guest PG=0, real CR3=0x3FB0D000 stays identity)
SIPI/VM86: CPU1 left VM86 at rip=0x1044 -> protected mode (CR0=0x80050033)
AP1: CR4 access=0 reg=0 value=0xF0 rip=0x9A02E
LMA set while shadow paging was on: deferred CR3=0x9C000 committed, PG=0 illusion ended
AP1: CR4 access=0 reg=1 value=0x70 rip=0xFFFFFFFFA7C2D869
AP1: CR4 access=0 reg=1 value=0xF0 rip=0xFFFFFFFFA7C2D870
```

Artifacts: `bochstest\com1_u_Ovmf_final1.out`, `com2_u_Ovmf_final1.out`,
`bochs_u_Ovmf_final1.log`, `run_u_Ovmf_final1.summary.txt` (and the `final2`
set); `com1_u_Clover_final1.out`, `com2_u_Clover_final1.out`,
`bochs_u_Clover_final1.log`, `run_u_Clover_final1.summary.txt`.
