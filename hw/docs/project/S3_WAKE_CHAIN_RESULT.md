# S3 wake chain — RESULT (legacy Clover/SeaBIOS path)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


**Verdict: the chain works end-to-end.** The platform suspends, resumes at our
stub, the stub re-arms VMX, VMLAUNCHes into the OS's own FACS wake vector as a
VM86 guest, the new forward-continuation path survives the OS's real→protected
transitions, and Linux resumes — `/sys/power/state` write returns, `PM: suspend
exit`, `S3INIT: WAKE-OK`.  0 resets, 0 triple faults, 0 VM-entry failures.

Commits on top of `7a00efe`:

| commit | content |
|---|---|
| `21e9aeb` | fix(acpi): re-apply the learned sleep state after the per-CPU context is zeroed (prerequisite: without it the SLP_EN trap never recognises S3 on Clover) |
| `82af697` | feat(s3): legacy FACS wake chain (wake page/stub, stage-3 C, VM86 wake guest, forward-continuation leave/enter, F6 page tables, PCDs) |

Final artifact: `out\Sse42HvDxe_RELEASE.efi`, 203,296 B,
sha256 `58D57D50EFFB1AD3E49E2D5817E5A2939D274A3BEE67FCC7E95BC5CC0154DB72`.
`PcdSse42HvTestTriggerS3` stays FALSE.  Private rig only (`run_p.ps1`,
`bc_p_*`, `clover_p.img`, `com1_p_*`/`com2_p_*`/`bochs_p_*`; shared images and
`bc_*.txt` untouched).

## Baselines (final artifact, trigger off, private rig)

| rig | wall | exit | result |
|---|---|---|---|
| OVMF 2 CPU | 89.2 s | -1 (marker stop, budget 240 s) | /init, 40/40 KAT, x2APIC OK, S3 ARMED (PI), MADT 2 type-9, resets 0, VM-entry failures 0, triple faults 0 |
| Clover | 108.5 s | -1 (marker stop, budget 300 s) | /init, 40/40 KAT, 1 CPU, MADT 1 type-9, check_CR0 0, resets 0, gate 0, VM-entry failures 0, triple faults 0, panic 0, S3 ARMED (wake chain) |

Containers used for the baselines and the chain run are byte-identical to the
final artifact's (`lb_pfinal.bin` sha `FC6C750E…`, `lb_pfinal_s3.bin` sha
`1FB472EC…`).  Logs: `bochstest/run_p_*`, `com1_p_*`, `com2_p_*`, `bochs_p_*`.

## The four questions, with evidence (run `s3d`/`s3c`, 117.1 s, hit=WAKE-OK)

1. **Is our wake stub entered?** Yes.
   - `bochs_p_Clover_s3c.log`: `ACPI control: suspend to ram`,
     `ACPI: S3 resume will start at firmware waking vector 0x00083000`,
     `cpu reset: S3 resume, waking vector 0x00083000`.
   - `com1_p_Clover_s3c.out`: `AMG4PEC3LK` (A=entered, M=block magic,
     G=GDT/IDT, 4=CR4.PAE, P=identity PML4, E=EFER.LME, C=CR0 paging on,
     3=32-bit compat, L=64-bit, K=calling the C stage).

2. **Reach VMXON/VMLAUNCH and enter the OS vector as a VM86 guest?** Yes.
   - `com2_p_Clover_s3c.out`:
     `S3 WAKE: stage 3 (C) entered, wake page 0x83000, vector 0x8F1D0`
     `S3 WAKE: block: vmxon=0x3EB5C000 vmcs=0x3EB5D000 pml4=0x3EB17000 pdpt32=0x3F056000`
     `S3 WAKE: IA32_FEATURE_CONTROL 0x0 re-locked with VMX-outside-SMX`
     `S3 WAKE: VM86 guest: vector 0x8F1D0 -> CS=8F1D base=0x8F1D0 rip=0x0, cr0=0x80000031 cr4=0x2021 cr3=0x3F056000 efer=0x801 vme=1`
     `S3 WAKE: VMLAUNCH -> VM86 guest at CS:IP = 8F1D:0000 (linear 0x8F1D0), the OS's own wake vector`
   - 0x8F1D0 is exactly the vector the OS published into `FACS+0x0C`
     (`S3 wake: FACS=0x3FFF00C0 … wake32=0x8F1D0`).

3. **Does the forward-continuation path handle the OS's first CR0.PE=1?** Yes
   (and the two later transitions).
   - `S3 WAKE: forward continuation - CR0.PE=1 at rip=0x11E9 (cr0 0x60000011 -> real 0xE0000031, shadow paging 1, cr3=0x3F056000, cs.base=0x8E000)`
   - `S3 WAKE: CR0.PE=0 -> back to VM86 at 8E00:11FD (linear 0x8F1FD)`
   - `S3 WAKE: forward continuation - CR0.PE=1 at rip=0x1044 (cr0 0x50033 -> real 0x80050033, shadow paging 1, …)`
   These are Linux's `wakeup_asm.S` (real→16-bit PM), its return to real mode to
   repair segments, and `trampoline_64.S` (real→32-bit PM).  No snapshot restore:
   the guest's own CS base/RIP continued.

4. **How far does the OS wake get, where does it stop?** It does not stop: it
   resumes.
   - `com1` after the breadcrumbs: `ACPI: PM: Waking up from system sleep state S3`,
     `PM: suspend exit`, `S3INIT: WAKE-OK (suspend returned 0x0000000000000003)`.
   - No second suspend, no reset, no panic in the run.

## PI path (OVMF) still works

- Production configuration: `S3WakeChain` stays FALSE because
  `EFI_S3_SAVE_STATE_PROTOCOL` is present; baseline green (above).
- Test build (`PcdSse42HvTestTriggerS3=TRUE`, direct ReadyToBoot trigger because
  the 40 ms timer is never dispatched on this rig): suspend → OVMF resume →
  boot-script dispatch → `S3VmxReArm` → `S3 ENTRY: parking 1 AP(s)` /
  `1/1 AP(s) parked` → `S3 resume: BSP re-launched into VMX non-root` →
  firmware completes the resume (`Install PPI: 88C9D306-…`).  0 resets,
  0 VM-entry failures.  2-CPU runs then hit the *pre-existing* AP1 park-stub
  `prefetch: EIP [00010000] > CS.limit` Bochs panic (documented P2.7, not this
  code); the 1-CPU build completes the re-arm.

## Exposures accepted / new findings

- **N9 / R4**: the wake guest runs on its own 32-bit PAE PDPT: first 2 MiB
  user-accessible (IVT/BDA/EBDA + the OS's real-mode blob/stack), everything
  above supervisor-only, so the guest-supplied real-mode code cannot write
  hypervisor memory while it is on our tables.  Once the OS installs its own CR3
  and runs at CPL 0 it can map anything — unavoidable without EPT; the N9
  identity map itself is NOT widened.
- **R1/R6 materialised in a mild form**: on this legacy rig EfiReservedMemoryType
  is not preserved in the OS's e820 view, so the wake page and the OS's own
  real-mode blob share the low 1 MiB.  They did not collide in the verified run
  (page 0x83000, blob 0x8F1D0), but a different OS/allocation could collide.
  A production legacy design must exclude the wake page from the OS memory map
  (e.g. a reserved e820 hole), not just from EFI.
- **F1 confirmed**: the wake block, not the FACS, is what the stub reads after
  the reset.
- **Caveat, not this code**: with `clover_x_master.img` this binary layout hits
  a pre-existing Clover/Linux EFI-runtime fault in `efi_enter_virtual_mode`
  (firmware `SetVariable` called through a physical pointer; depends on the
  KASLR-chosen kernel load address).  It reproduces with the wake chain
  compiled out and with the `Vmx.c` fix alone; it does not occur with
  `clover_n_s3_master.img` (byte-identical first 1 MiB), which is what all
  Clover evidence here uses.
