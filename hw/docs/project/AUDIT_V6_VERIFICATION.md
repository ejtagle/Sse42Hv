# Verification of the v6 Wolfdale audit against the current tree

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Driver 157,184 bytes, HEAD `52bd53d`.  Each claim checked in code; "fixed" cites
the commit that closed it.

## P0 � blockers

| # | claim | status |
|---|---|---|
| 1 | `VmxReadCtlMsr` reads `Msr - 12` although the caller already passed the legacy MSR -> #GP on Penryn | **fixed** `4b6a71f` (plain `AsmReadMsr64 (Msr)`) |
| 2a | Penryn has no WAIT_FOR_SIPI; HLT-parked APs drop SIPIs | **open** - design issue, and the deciding fact (`IA32_VMX_MISC[8]`) must be read on a real E8400. Bochs reports 1 |
| 2b | ICR writes forwarded without inspecting the delivery mode, so INIT/SIPI are not virtualised at the WRMSR 0x830 trap | **open** - this is the APIC-passthrough design; virtualising INIT/SIPI at the trap is the change that makes SMP independent of bit 8 |
| 2c | `SipiEmulateAndLaunch` forces `CR0.PG=1` via `| Cr0Fixed0` with CR3=0 | **fixed** `1b4764c` - `(S.Cr0 & ~(CR0_CD|CR0_NW)) & Cr0Fixed1` |
| 2d | `VmxSetGuestEfer(..., S.Efer)` before `SetMem(&S,0)` - uninitialised value | **fixed** `4b6a71f` (hard-zeroed) |
| 2e | Guest `CR0.PG` writes discarded; `VmxPrepareGuestEntryMode` no-ops without EFER controls, so an AP never reaches long mode | **fixed** - `HostOwned0 = CR0_CD|CR0_NW` (`4b6a71f`) and the function now derives IA-32e from the shadow EFER instead of the VMCS field (this session) |
| 2f | Without MP services the APs run bare metal -> #UD on POPCNT | **open** - platform fact; the Depex no longer requires MP services, but AP virtualisation still uses `StartupAllAPs` |
| 3a | x2APIC ID/version at 0x800/0x801 instead of 0x802/0x803 | **fixed** `4b6a71f` |
| 3b | ICR destination written unshifted -> every IPI to APIC ID 0 | **fixed** `52bd53d` (`<< 24`) |
| 3c | PPR (0x80A) unmapped | **fixed** `52bd53d` |
| 3d | x2APIC logical/cluster mode not equivalent to LDR/DFR | **open** - design gap; only matters if a guest uses logical destination mode |
| 3e | `mApicBaseMsr` global rather than per-CPU | **fixed** `2ff6625` |
| 3f | The self-test exercised the wrong MSRs, which is why it passed | **fixed** `4b6a71f` (self-test reads 0x802) |
| 4 | Host identity map is UC for all RAM (`BIT3|BIT4`), so the exit path runs uncached and aliases the guest's WB memory | **open** - confirmed at `VmxHost.c:246`.  Mapping WB is the right fix but APIC MMIO is reached through that same map, so it needs the MTRR/UC window handled deliberately, not a one-line flip |
| 5 | Launch at ExitBootServices; bootmgfw/winload run unvirtualised | **by design** (documented); the circular-dependency risk it names is real and unchanged |
| 6 | CR0/CR4 not adjusted to FIXED0/FIXED1 before VMXON | **open** - cheap to add, not yet done |

## P1 � important

| claim | status |
|---|---|
| CR3-load/store exiting is mandatory on Penryn; no VPID | true, unavoidable; performance work |
| KVA Shadow will be enabled (ARCH_CAPABILITIES=0) -> two exits per syscall | true; needs a policy decision |
| Raw exit-info copied to VM-entry (should mask 0x80000FFF) | **open** |
| 8-entry interrupt queue drops silently when full | **open** (queue exists since the second review; drop is still silent) |
| NMI in root parks the machine | **open** |
| No `IDT_VECTORING_INFO` re-injection | **open** |
| `VmxHostGpHandler` skips 2 bytes on any root #GP | **open** (known) |
| CR0 handler ignores guest CD/NW writes | intentional (host-owned) |
| LMSW memory operand read from a GPR | **open** |
| CR4.VMXE visible to the guest | **open** |
| Host FPU save/restore is conceptually odd | **disagree** - it saves the *guest* state around root-mode C so the guest's x87/MXCSR/XMM survive; the asm then re-applies emulated XMM changes.  The naming is misleading, the mechanism is right |
| Unlisted MSRs return 0 silently | **open** (by design; would benefit from a one-shot log) |
| INVD ignored | **open** (minor) |
| Global state shared across CPUs without synchronisation | **open** |

## P2 � hygiene

VMCS encoding typos for unused fields (`EPT_POINTER`, `PREEMPTION_TIMER`,
`GUEST_LINEAR_ADDR`), contradictory comments, mojibake, diagnostics in the
production path (now PCD-gated), and missing tooling in the zip - all **open**
and all cosmetic or unreachable.

## What this pass changed

Two real bugs closed, both verified in code first:

* **ICR destination**: the x2APIC MSR carries the ID in bits 63:32, the xAPIC
  register wants bits 31:24.  Unshifted, every guest IPI went to APIC ID 0 -
  back to the sender.
* **PPR**: mapped now (0x80A -> 0xA0), so a guest reading it gets the real
  priority instead of "unsupported".

Plus `A3` from the previous review: TR reconstruction is advisory, so a Windows
AP launch is no longer refused when the stub's GDT has no 64-bit TSS descriptor.

## Honest state

The SMP chain is still the critical path, and two of its pieces are design work
rather than line fixes: virtualising INIT/SIPI at the ICR trap (which removes the
dependency on `VMX_MISC[8]`), and bridging page tables for the AP launch.  The
host identity map's UC attribute is a one-line experiment away from a real
performance and coherency fix, but it must not break APIC MMIO access.
