# Bug backlog: what is fixed, what remains

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Driver builds (201,408 bytes), HEAD `db1555b`.  Health gate on the rig after the
last batch: CPUID self-test OK, VMXON OK, guest launches (no "BSP launch
failed"), and the only failure is the known long-mode entry issue in the
boot-protocol path (unchanged, tracked separately).

## Fixed in this session

| commit | fix |
|---|---|
| `52bd53d` | x2APIC ICR destination now shifted to the xAPIC 31:24 layout (every IPI used to go to APIC ID 0); PPR (0x80A) mapped |
| `a446cde` | TR reconstruction is advisory, so a Windows AP launch is not refused when the stub GDT has no 64-bit TSS descriptor |
| `1b4764c` | SIPI launch CR0 no longer force-ORs PG and clears CD/NW; BSP pin seeds from the live MSR; MADT type-10 LINT# at byte 10 and wildcard UID widened; CORE_CAPABILITIES 0xCF |
| `eee7f74` | VmxAdjustControl restored to the must-be-1 convention (the earlier "fix" broke VMLAUNCH) |
| `002a5f1` | guest long-mode exit cooperation + MdePkg AsmDisablePaging64 |
| `996695f` | three VMCS field encodings corrected (0x201A / 0x482E / 0x640A); exit-interrupt info masked to 0x80000FFF; CR4.VMXE hidden from the guest |
| `93c9715` | INVD flushes (WBINVD); LMSW honours a memory operand via GUEST_LINEAR_ADDR |
| `db1555b` | CR0/CR4 fixed-bit constraints applied before VMXON |

Earlier in the session: control-MSR double offset, per-CPU APIC_BASE shadow,
x2APIC MSR numbering, BSP pinning, SIPI EFER, S3 SIPI vector, CR0.PG ownership.

## Still open

### Design-level (the real remaining work)

1. **INIT/SIPI virtualisation at the ICR trap.** Today ICR writes are forwarded,
   so SIPI delivery depends on `IA32_VMX_MISC[8]` (WAIT_FOR_SIPI), which Penryn
   does not have.  Intercepting delivery mode 5/6 at the WRMSR 0x830 path and
   driving the existing SIPI interpreter from there removes that dependency -
   this is the change that makes SMP viable on this silicon.
2. **Bridging page tables for the AP launch.** The AP starts with PE=1, PG=0,
   CR3=0; Windows later sets CR3 and PG.  A guest CR3 load with PG=0 is fine,
   but the moment PG is set the AP needs a valid directory; the S3 path already
   builds identity tables and the launch path does not.
3. **x2APIC logical destination mode** (LDR/DFR translation for cluster mode).
4. **Host identity map is UC for all RAM** (`VmxHost.c:246`).  WB is the right
   attribute, but APIC MMIO is reached through the same map, so the UC window
   must be handled deliberately.
5. **IDT_VECTORING_INFO is not re-injected** and an NMI in root still parks the
   machine; no post-mortem channel.
6. **Cross-CPU shared globals** (exit counters, relocated .data copy) are
   unsynchronised.

### Small, known, not yet done

* `VmxHostGpHandler` skips 2 bytes for any root #GP (correct only for
  RDMSR/WRMSR).  The MSR pre-validation is the real defence; the handler should
  at least log RIP and opcode.
* Interrupt queue (8 entries) drops silently when full.
* `ApicCurrentCpu()` clamps the out-of-range sentinel to 0.
* Comma-level hygiene: contradictory comments, mojibake, CRLF/LF mix, the
  remaining `PcdSse42HvVerbose`-gated diagnostics in the production path.
* Sipi.c interpreter latent list (popa order, `ret imm16`, PUSHF 0x66, segment
  overrides, fail-open classes, near-call IP masking).

### Needs real hardware

* `IA32_VMX_MISC[8]` on an actual E8400 - go/no-go for SIPI-by-forwarding.
* Whether CloverEFI/DUET publishes `EFI_MP_SERVICES_PROTOCOL` (AP virtualisation
  depends on it).
* `StartupAllAPs` blocking inside the ExitBootServices callback (interrupt state).

## One open question for the next session

The driver grew from ~157 KB to ~201 KB across four small commits.  The tree has
no duplicated functions (each marker appears once) and the build is clean, so
this is probably debug-string growth from the new diagnostics, but it is worth a
look at the map file before adding more code.

## Next concrete step

The boot-protocol path now reaches the CR0 trap, our handler clears LME/LMA and
the entry control, and the next VM entry still fails with
`basic=33 (InvalidGuestState)`.  The `instr_error=0xC` is stale (it is the earlier
failed EFER VMWRITE).  The next hypothesis to test is guest **CR4.PAE=1 with
CR0.PG=0**: EDK2's transition clears PAE after PG, but our VMCS guest CR4 keeps
it set, so clearing PAE in GUEST_CR4 alongside PG - exactly what the transition
itself does - is the next thing to try.
