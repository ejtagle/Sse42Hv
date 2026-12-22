# Making SMP work on Wolfdale: x2APIC MSR interception

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Status: **design, not implemented.** Everything below is grounded in the SDM and
in what the hardware actually supports on Penryn. The staged plan in §6 lets you
prove the central mechanism (step 3) in an afternoon, before committing to the
rest.

---

## 1. Why the obvious approaches fail

**AP-side interception (what the code does today).** SIPI delivery to a guest in
VMX non-root is only converted to a VM exit when the guest is in the
`wait-for-SIPI` activity state:

> "A start-up IPI (SIPI) that arrives while a logical processor is in the
> wait-for-SIPI activity state causes a VM exit directly. INIT signals that
> arrive while the processor is not in the wait-for-SIPI activity state cause VM
> exits directly." — SDM Vol. 3C §25.2
>
> "SIPIs that arrive while a logical processor is in the active state and in VMX
> non-root operation are discarded and do not cause VM exits."

`IA32_VMX_MISC[8] = 0` on Penryn/Wolfdale, so the VMCS cannot be put into
wait-for-SIPI. `HandleInit` parks the AP in HLT instead, and the OS's SIPI is
then *discarded by hardware*. No amount of work in `Sipi.c` fixes this: the
hypervisor never gets control.

**APIC-access virtualization (the natural first idea).** "Virtualize APIC
accesses" is secondary processor-based control bit 0, and it requires an
APIC-access address (a 4 KiB page that the guest's APIC accesses are redirected
to). Penryn has **no secondary processor-based controls at all** — the
`IA32_VMX_PROCBASED_CTLS2` MSR does not exist (reading it `#GP`s). So the APIC
MMIO page at `0xFEE00000` cannot be trapped. There is also no EPT to remap it.

**Conclusion:** on this silicon the APIC is invisible unless you change the
*access method* the guest uses.

---

## 2. The idea: move the guest to x2APIC, where the APIC is MSRs

In x2APIC mode every local-APIC register is accessed through `RDMSR`/`WRMSR`
in the range `0x800..0x8FF`. MSR accesses are trapped by the **MSR bitmap**,
which Penryn *does* support (primary control bit 28). That gives the hypervisor
exactly what it needs: visibility of the ICR write, i.e. the moment the guest
tries to start an AP.

> "All 64 bits of the ICR are written by using WRMSR to access the MSR with
> index 830H. If ECX = 830H, WRMSR writes the 64-bit value in EDX:EAX to the
> ICR…" — SDM, x2APIC ICR description

The trick that makes this practical: **the real APIC stays in xAPIC mode and
keeps delivering interrupts**; the hypervisor translates each trapped x2APIC MSR
access into an access to the real APIC's MMIO page, which VMX root can touch
directly. Only the ICR is special-cased.

```
 guest                hypervisor (VMX root)                 hardware
 ------               ----------------------                --------
 wrmsr 0x830, icr --> #VMEXIT -->
                        decode delivery mode + dest -->
                        if INIT/SIPI to an unlaunched AP:
                            queue work for that AP       (no hardware action)
                        else:
                            mov [0xFEE00300], icr64 ----> real xAPIC delivers
                        advance RIP, VMRESUME
```

Nothing else about the machine changes: the timer, EOI, TPR, ISR, LVT entries
and interrupt delivery all remain in the real APIC.

---

## 3. Required changes

### 3.1 Advertise x2APIC

`CPUID.1:ECX[21] = 1`. Windows' HAL then programs the APIC through MSRs.

### 3.2 Trap `IA32_APIC_BASE` (0x1B)

The guest will write bit 10 (x2APIC enable). **The real CPU does not implement
it** (Penryn has no x2APIC), so the write must never reach hardware:

* keep the real MSR with bit 10 = 0 and bit 11 = 1 (APIC enabled) and the base
  address unchanged at `0xFEE00000`;
* return the guest's requested value on `RDMSR`, with bit 8 (BSP) and bits 35:12
  handled per SDM, and bit 10 set once the guest has asked for it;
* reject writes that change reserved bits with `#GP`.

### 3.3 Trap the x2APIC MSR range and forward it

Trap `0x800..0x8FF` in the MSR bitmap. For every access except the ones below,
translate to the real APIC page:

```
offset = (Msr & 0xFF) << 4;          /* APIC register index * 16 */
read : value = *(volatile u64 *)(0xFEE00000 + offset)
write: *(volatile u32 *)(0xFEE00000 + offset) = (u32)value;  /* 32-bit regs */
```

Special cases:

| MSR | Handling |
|---|---|
| `0x830` ICR | decode; queue INIT/SIPI for unlaunched APs, otherwise forward the 64-bit value to `0xFEE00300` |
| `0x83F` self-IPI | forward by writing the ICR with destination = own APIC ID |
| `0x80B` EOI | write 0 to `0xFEE000B0` |
| `0x802` APIC ID | read `0xFEE00020` |
| `0x803` version | read `0xFEE00030` |
| `0x80D/0x80E` LDR/DFR | read/write `0xFEE000D0`/`0xFEE000E0` |
| `0x832..0x837` LVT | forward (`0xFEE00320` … `0xFEE00370`) |
| `0x838/0x839` timer count | forward (`0xFEE00380`/`0xFEE00390`) |
| `0x83E` divide config | forward (`0xFEE003E0`) |

Those are the registers a HAL actually touches; the rest of the range is
read-as-zero/write-ignored (or forwarded to the matching offset — the mapping is
uniform, so forwarding everything is simpler and correct for implemented
registers).

### 3.4 ICR decode

```
icr      = EDX:EAX
vector   = icr[7:0]
delivery = icr[10:8]      // 0 fixed, 1 lowest, 2 SMI, 4 NMI, 5 INIT, 6 SIPI
dest_sh  = icr[19:18]     // 0 none, 1 self, 2 all-incl-self, 3 all-excl-self
dest_id  = icr[63:32]
```

Rules:

* `delivery == 5` (INIT) or `delivery == 6` (SIPI), target an AP that is not yet
  launched → **do not forward**; post `{INIT|SIPI, vector}` to that AP's work
  slot and wake the AP (§4).
* Everything else (fixed/lowest/NMI/SMI/extINT, and INIT/SIPI aimed at an
  already-launched CPU) → forward to the real ICR and let the hardware deliver
  it. An AP already in non-root receives it as an ordinary external-interrupt
  exit and the existing `HandleExternalInterrupt` re-injects it.
* Broadcast shorthands (`all excluding self`, `all including self`) expand to
  the set of APIC IDs in `mApicIdToCpuIndex[]`.

This is the piece that was missing: **the INIT/SIPI is seen at the sender, so
the target AP never has to catch it in non-root.**

### 3.5 Keep the CR8/TPR path consistent

The guest writes TPR through MSR `0x808`; forwarding it to `0xFEE00080` keeps
the real APIC's priority state (and therefore interrupt masking) in sync with
what the guest believes. No `PROC_USE_TPR_SHADOW` is needed, and CR8 exits stay
disabled.

---

## 4. AP lifecycle with this design

The key change: **APs are never launched into non-root until the guest has
started them.**

1. **At ExitBootServices** (or driver entry, on the non-deferred path): VMXON
   each AP and give it its VMCS, but do **not** `VMLAUNCH`. Park it in a stub in
   reserved memory:

   ```
   park:  sti
          hlt                     ; wakes on any delivered interrupt
          cmp  dword [slot], 0
          je   park
          jmp  run_work           ; INIT/SIPI work posted by the BSP
   ```

   The AP runs in VMX **root**, so its real LAPIC is fully functional and a
   normal fixed IPI wakes it through the private root IDT (add one vector, e.g.
   `0xF0`, whose handler is just `iretq`). `MONITOR`/`MWAIT` on the slot word is
   an alternative with zero idle cost (Wolfdale supports MONITOR/MWAIT).

2. **Guest sends INIT** to AP *n* → the BSP's `wrmsr 0x830` handler posts
   `{INIT}` to slot *n* and sends a wake IPI. AP *n* resets its VMCS guest state
   to the architectural INIT state (long mode off, CR0/CR3/CR4 as the OS expects
   after INIT, activity state `ACTIVE` — the OS will send a SIPI next).

3. **Guest sends SIPI** with vector *V* → the BSP posts `{SIPI, V}` and wakes
   the AP. AP *n* now runs the existing real-mode interpreter (`Sipi.c`) **on
   its own CPU**, against guest memory, starting at `CS.base = V << 12`.

4. When the interpreted trampoline reaches 64-bit long mode with paging enabled,
   AP *n* writes the resulting state into its VMCS and `VMLAUNCH`es. From then on
   it is an ordinary virtualized CPU.

This makes `Sipi.c` reachable — it was written for exactly this and is currently
dead code — but two known defects must be fixed first:

* **`SipiEmulateAndLaunch` forces `CR0.PG = 1` with `CR3 = 0`**
  (`GuestCr0 = S.Cr0 | Cr0Fixed0`; `IA32_VMX_CR0_FIXED0` has PE and PG set on
  every IA-32e part). The launch therefore begins with paging on and a null page
  directory → `#PF` on the first fetch. The interpreter must keep interpreting
  until the *guest* has set CR3 and enabled paging, then launch that state.
* **The TR/TSS requirement** demands a 16-byte TSS descriptor in the guest's
  trampoline GDT. The hypervisor already owns a TSS (`gVmxHostBlock.Tss`); use
  its selector for the guest TR instead of requiring one from the guest.

Also fix the 10 MiB self-imposed address cap in `Sipi.c` (§11 of the audit):
page tables on a 4 GB machine live far above 10 MiB, so the paging-aware path
cannot work with the current window.

---

## 5. The ACPI side

Windows decides between xAPIC and x2APIC from the MADT as well as from CPUID: it
enumerates processors from MADT entries, and the "Processor Local x2APIC"
structure (type 9) is the form that carries a 32-bit APIC ID. A MADT that still
contains only type-0 entries may keep the HAL on xAPIC even with CPUID[21] set.

So the ACPI patching path (already present for `_S3` handling) must rewrite the
MADT: convert each type-0 entry (8 bytes) to a type-9 entry (16 bytes), which
grows the table by 8 bytes per CPU. That means re-allocating the MADT, fixing the
header length and checksum, and updating the pointer in the XSDT (or RSDT).
Budget 4–16 bytes per processor; on a 2-core machine the table grows by 16 bytes.

Sanity check after patching: `UEFI Shell`'s `acpidump` (or a small DXE app)
should show MADT type 9 entries with the same APIC IDs that `CPUID.1:EBX[31:24]`
reports.

---

## 6. Staged plan — prove it before building it

| Stage | Work | Proof |
|---|---|---|
| 1 | Trap `0x1B`; shadow the x2APIC-enable bit; keep the real APIC in xAPIC mode | Windows still boots single-CPU; `RDMSR 0x1B` reads back what the guest wrote, hardware still uses `0xFEE00000` |
| 2 | Trap `0x800..0x8FF`, forward to MMIO | Windows still boots; interrupts and timers work; EOI/TPR round-trip |
| 3 | **Intercept the ICR and log it** (no AP action yet) | During a Windows boot the log shows the INIT-SIPI-SIPI sequence with vector and destination — *this is the decisive experiment*: it proves the mechanism with ~50 lines of code |
| 4 | AP park/wake protocol + work slots; APs stay in root | The log shows each AP entering the park stub and waking on command |
| 5 | Point stage 3 at the AP work slots; run `Sipi.c`; fix the CR0.PG/CR3 launch bug | `KeQueryActiveProcessorCount` = 2; both CPUs visible in Task Manager |
| 6 | MADT type-9 conversion | HAL reports x2APIC; no "APIC ID mismatch" in the log |

Do stage 3 first even if you never finish the rest: it is cheap, it is
independently useful (it also gives visibility of every IPI, which helps debug
TLB-shootdown hangs), and its result decides whether SMP is worth the rest.

---

## 7. Costs and risks

* **Exit frequency.** Every EOI, TPR change and IPI becomes a VM exit. On a
  2-core Wolfdale that is on the order of 10⁴ exits/s — acceptable, but it
  interacts with the exit-path performance work in `PRODUCTION_PLAN.md` §P3.
* **MMIO forwarding cost.** Each forwarded register access is an uncached read
  or write to `0xFEE00000`. Keep the mapping uniform and inline; do not build an
  APIC register model.
* **The APIC page becomes ordinary memory.** In real x2APIC mode, MMIO accesses
  to `0xFEE00000` are no longer decoded by the APIC — they would fall through to
  RAM. A guest component that pokes the MMIO page directly (some ACPI/BIOS code
  does) would then read garbage instead of APIC registers. Windows does not do
  this once it is in x2APIC mode; the firmware might, before the switch. Watch
  for it in the log.
* **`Sipi.c` correctness.** Once reachable, its interpreter must cover the
  entire real-mode→long-mode trampoline that this Windows build emits. That is a
  real test-and-fix effort: run it under a Windows 10 guest first, where the
  trampoline is simpler, then 25H2.
* **Single-CPU fallback stays valid.** If stage 3 shows something unexpected,
  hiding the APs (MADT with one processor) remains a supported configuration.

---

## 8. What this buys beyond SMP

Intercepting the ICR also gives the hypervisor a clean place to implement

* the S3/S4 park protocol (the current one issues INIT-SIPI from the VMM to APs
  the OS owns — see the audit), and
* IPI tracing for debugging TLB-shootdown and scheduler hangs.

Both are currently among the least debuggable parts of the system.
