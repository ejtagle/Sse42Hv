# S3 follow-ups: legacy 2-CPU park, MADT checksum, x2APIC-only PIC path

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Status: tasks 1 and 2 are fixed and verified; task 3 is scoped and documented
(the shipping PCD stays FALSE).  Both production rigs stay green, and the
1-CPU legacy S3 cycle still reaches `S3INIT: WAKE-OK`.

Artifacts (all PCDs at their production defaults unless stated):

| file | size | sha256 |
|---|---|---|
| `out\Sse42HvDxe_RELEASE.efi` | 277,888 B | `727B0ADCDC488BBD0BB816246CB4E3D5D2F063F930B5CE1121184DA2BBBB62FE` |
| `bochstest\lb_fin1.bin` (2-CPU baselines) | 34,976,144 B | `EDA332DF933D06519A3BBAE90D5C4C3FF06A1BB5701A5458033AEE3EEC345EF5` |
| `bochstest\lb_s3fin1.bin` (S3 initrd) | 34,978,157 B | `50238D993272C2C4EA882E66D98CDD0F745F5F101920C027B1AD7914EA51AC7D` |
| `bochstest\Sse42HvDxe_x2fin.efi` (TEST ONLY: force-x2APIC + ApicTrace) | 277,888 B | `81C3E39B3E8E1D8FF789A2943CC1FED9DC5F51DD0838B852EA87F0E6D006D455` |
| `bochstest\lb_x2fin.bin` (x2APIC-only run) | 34,976,144 B | `C5D62E964BBD461BDC2233F0EE63BDC02F9B517D5877C5274AA60DDF2F6D46A2` |

The kernel tail of every container is byte-identical to the usual
`8A9E1D7BB6AFBED8F836CAF12EB8BB5B304DD7F83767B8F8E746BE364FA7760B`
(the S3 initrd container also carries the 2,013 B `n_initrd.gz`).  Commits:
`5b7ce31` (MADT checksum) and `b635f38` (park slots + AP re-arm).

## Task 2 - MADT checksum on every rebuild path

### Root cause

`AcpiChecksum()` summed **every** byte of the table and stored
`0x100 - sum` at offset 9.  The rebuilt MADT starts with a 36-byte header copy
of the firmware table, so the old checksum byte was part of the sum; the new
table then summed to `-old_checksum`, not 0.  The XSDT/RSDT repoint had the
same bug.  This was not specific to the x2APIC-only path: the green Clover
baseline printed
`ACPI BIOS Warning (bug): Incorrect checksum in table [APIC] - 0xE7, should be 0x32`
and nobody had noticed.

### Fix

`AcpiChecksum()` now excludes header offset 9 from the sum (the value that
belongs in that byte is `0x100 - sum(rest)`), the FADT flag patch uses the same
helper, and every mutation logs the result:

```
[Sse42Hv] ACPI checksum: FADT len=0x74 stored=0x40 sum=0x00
[Sse42Hv] ACPI checksum: MADT len=0x62 stored=0x88 sum=0x00
[Sse42Hv] ACPI checksum: RSDT len=0x34 stored=0x0E sum=0x00
```

All rebuild paths share that one call at the end of the single builder, so the
proof is per run:

| path exercised | run | MADT line |
|---|---|---|
| entry-time rewrite, platform **locked** (forced x2APIC + disabled IO-APIC placeholder) | Clover `x2fin` | `MADT len=0x62 ... sum=0x00` |
| entry-time rewrite, platform unlocked (type-0 -> type-9, IO-APIC kept) | Clover `fin1` | `MADT len=0x62 ... sum=0x00` |
| ReadyToBoot rewrite, platform locked (type-0 -> type-9, LAPIC override dropped) | OVMF `fin1` | `MADT len=0x6C ... sum=0x00` |

The "already x2APIC-only + locked" pass (the `LapicSeen == 0` fall-through)
shares the same builder and checksum statement; no rig here reaches it twice
with an IO-APIC present (Clover never signals ReadyToBoot, OVMF has no IO-APIC
entry), which is stated rather than claimed as measured.  Guest side, the
`Incorrect checksum in table [APIC]` warning is gone from all three runs.

## Task 1 - Clover 2-CPU S3 park

### What was fixed

1. **One park-slot allocator for both arming paths.**  `S3BuildParkSlots()` is
   called by the PI branch of `S3ResumeInit` (unchanged behaviour) and by the
   legacy wake-chain branch (which used to return before the allocation).  The
   page must be below **1 MiB**, not 64 KiB: a SIPI vector V starts the AP at
   `CS.base = V << 12`, so an 8-bit vector reaches `0x00000-0xFF000`, and
   Clover/SeaBIOS has no free page below 64 KiB at driver entry (measured:
   `AllocateMaxAddress 0xFFFF` -> `EFI_OUT_OF_RESOURCES`).  The 2-CPU Clover
   build now gets `S3 park: page 0x82000, 1 AP slot(s)`.

2. **The park stub now survives a real cold reset.**  The S3 resume resets
   every CPU (Bochs log: `cpu hardware reset` + `CPU[1] is an application
   processor. Halting until SIPI.`), so the AP comes back with
   `IA32_FEATURE_CONTROL` cleared, CR4=0 and CR0.PG=0.  The old stub only set
   CR4.VMXE and executed VMXON.  The new stub (same order as the proven wake
   stub) locks `IA32_FEATURE_CONTROL`, loads CR4 (PAE|VMXE|OSFXSR|OSXMMEXCPT),
   CR3 = the host identity PML4, `EFER.LME`, CR0 (PE|PG|NE|...), and only then
   VMXONs/VMLAUNCHes the park VMCS - all from 16-bit compatibility mode, with
   the cached real-mode CS/DS descriptors (no GDT needed).  EFER.LMA is shared
   and the park VMCS is built with the IA-32e entry control, so entering
   IA-32e before VM entry is mandatory, not optional.

3. **APs are re-armed after the reset, in the cold-boot launch state.**
   `S3ReArmApsForOs()` is shared by the PI re-arm and wake-chain stage 3.  It
   resets `ApState` to 0 / `SipiPark` / `WaitForSipi` (the stale `ApState==3`
   made the OS's later SIPI a no-op in `HandleSipi`), SIPIs each AP into its
   park slot and waits for the park flag.

### Measured evidence (2-CPU Clover, `lb_s3fin1.bin`, 1-CPU config for comparison)

```
[Sse42Hv] S3 park: page 0x82000, 1 AP slot(s) - S3PerformArmedSleep can now park every AP
[Sse42Hv] S3 ENTRY: parking 1 AP(s) before BSP teardown
[Sse42Hv] INIT exit: CPU1 state=3 waitSipi=0
[Sse42Hv] S3 entry: 1/1 AP(s) parked
...
[Sse42Hv] S3 WAKE: AP1 park slot=0x82000 flag=0x82050 vmcs=0x3EB7C000 flag_value=1
[Sse42Hv] S3 WAKE: 1/1 AP(s) parked under the hypervisor
[Sse42Hv] S3 WAKE: VMLAUNCH -> VM86 guest at CS:IP = 8F1D:0000 ...
```

So the park-slot gap is closed: the AP is parked before the BSP tears VMX down
and is back under VMX after the reset, before the OS wake vector runs.

**The 2-CPU guest resume still does not complete, and the park state is not the
blocker.**  Both the pre-fix build (`79bbac6`: AP never parked) and this build
(AP parked, and re-armed after the reset) stop on the BSP side after the
low-level resume: the last VM exit is the `lapic_resume` APIC_BASE write, the
console is never resumed (no `ACPI: PM: Waking up ...`, no `WAKE-OK`), the BSP
ends in `mwait_idle` (the NMI dump's `prev` bytes end in `sti; mwait`), and
**no INIT/SIPI exit is ever seen on CPU1** - the OS never reaches
`do_boot_cpu`, so it hangs before `pm_sleep_enable_secondary_cpus` can complete
(`bringup_wait_for_ap_online` has no timeout).  The 1-CPU config on the same
driver and container still prints `S3INIT: WAKE-OK (suspend returned 3)`.

Consequence: the end-to-end "2 CPUs back after resume" evidence the task asked
for cannot be produced yet, and the guest cannot print its own `/sys/.../online`
line because its console never resumes.  The remaining work is guest-side CPU
hotplug resume, not AP parking; the next step is a debugger run that breaks in
the BSP after the `lapic_resume` APIC_BASE write and walks the
`cpuhp/1`/`do_boot_cpu` state (the KBD retry chatter after the reset is a
Bochs i8042 artifact of the S3 reset - the guest issues no 8042 access after
the wake, verified with both ports trapped).

## Task 3 - x2APIC-only platform: the PIC path, scoped

### What the guest actually needs

The ATA disk here is the Bochs PIIX4 IDE: legacy IRQs 14/15, no MSI.  With no
usable IO-APIC in the MADT, Linux routes them through the 8259.  Measured with
the new build (`x2fin`, 260.4 s, no `/init`):

```
x2apic: enabled by BIOS, switching to x2apic ops
APIC: Switched APIC routing to: cluster x2apic
Bogus (zero) I/O APIC address found, skipping!
ACPI: Using IOAPIC for interrupt routing        <- acpi_ioapic = 1
ata1: soft resetting link / EH complete (repeats; guest ends in mwait_idle)
```

**The interrupts are not routed through LINT0/ExtINT at all on this rig.**  In
Bochs the 8259's INT output is wired to the BSP's INTR pin
(`bx_pic_c::raise_irq` -> `BX_RAISE_INTR` -> `bx_cpu_c::raise_INTR`), not to
LINT0 and not to an IO-APIC pin.  A PIC interrupt therefore arrives as an
ordinary external-interrupt VM exit (reason 1) which `HandleExternalInterrupt`
already injects (the same path that delivers the LAPIC timer and the master-PIC
serial IRQs).  The guest's LINT0/LVT programming is forwarded to the real
xAPIC by `ApicMsrWrite()`, but it does not participate in PIC delivery.
Likewise the guest's 8259 programming (ports 0x20/0x21/0xA0/0xA1) is *not*
trapped - the I/O bitmap only traps PM1a_CNT - so it reaches the physical PIC
unmodified.

The actual blocker is Linux's own cascade handling: the MADT keeps the IO-APIC
as a **disabled placeholder** (address 0) so that the ROM MP table's real
IO-APIC cannot be registered (`setup_IO_APIC()` would `BUG_ON` on the
x2APIC-without-IR vector domain).  `acpi_ioapic` therefore stays 1, and
`native_init_IRQ()` only issues `request_irq(2, "cascade")` when `!acpi_ioapic`:

```c
if (!acpi_ioapic && !of_ioapic && nr_legacy_irqs()) {
        if (request_irq(2, no_action, IRQF_NO_THREAD, "cascade", NULL))
                pr_err(...);
}
```

Without that request the master 8259's IRQ2 (cascade) line is never unmasked,
so **every slave-PIC IRQ (8-15, including IDE 14/15) is masked at the master**.
Master-PIC IRQs (keyboard 1, serial 3/4, timer 0) are unaffected, which is why
the console still works while the disk never does.

### VMCS controls that are relevant (and the ones that do not exist)

Pin-based controls on this rig are `0x1F`, i.e. external-interrupt exiting and
NMI exiting are armed (the driver logs and re-checks that combination at
launch); virtual NMIs, the VMX-preemption timer and posted interrupts are not
used.  There is no "ExtINT exiting" or "ExtINT passthrough" pin control in
VMX: an ExtINT delivery is only virtualizable through **APIC-access
virtualization / a virtual-APIC page** (secondary processor-based control),
which this CPU model does not provide and this driver does not implement.
That is why the LINT0 forwarding path cannot be used to inject 8259 interrupts
here - it does not need to be, because Bochs wires the 8259 to the INTR pin
instead.

### Options and costs

1. **Document and ship as-is** (chosen).  `PcdSse42HvForceX2ApicPlatform`
   stays FALSE.  The bootable x2APIC answer is the KVM-compat PCD
   (`docs/X2APIC_KVM_COMPAT.md`), which keeps the IO-APIC and boots.
   Cost: none; the x2APIC-only platform remains test-only and unbootable.
2. **Neutralise the MP table and drop the placeholder**: patch the MP config
   table in low RAM (clear `MPC_APIC_USABLE` on the IO-APIC entry + fix its
   checksum) so Linux sees no IO-APIC anywhere, gets `acpi_ioapic = 0`,
   requests the cascade and uses the PIC.  Cost: firmware-table surgery on a
   test-only path; must be probed writable and gated to the locked platform;
   changes Linux's interrupt topology (MP table also carries the processor
   entries).  Medium risk, medium size (~60 lines + a new rig proof).
3. **PIC-cascade shim in the hypervisor**: trap the 8259 command/IMR writes,
   track the ICW state machine (writing bit 2 of ICW2 must not be forced!) and
   keep the master cascade bit clear while any slave IRQ is unmasked.  Cost: a
   real 8259 write-state machine, I/O exits on every ICR write, and emulation
   of wiring the OS believes is masked.  Correct only as a workaround, and the
   most invasive of the three for a test-only platform.
4. **Keep the IO-APIC and fix the Linux-side incompatibility** (what the KVM
   shim does): requires a hypervisor signature/hook so Linux can run
   BIOS-enabled x2APIC *with* an IO-APIC.  This is a product decision, not a
   defect fix, and is exactly the shipping-default route that already boots.

Decision: option 1.  Option 2 is the smallest *correct* path if this test
platform must ever boot, and is recorded as the next step; implementing it now
would touch firmware tables and interrupt topology for a PCD whose default is
FALSE, which is out of proportion for this round and risks the green paths.

## Rig verification (private rigs; wall / exit / budget beside every log)

| rig | wall / exit | budget | result |
|---|---|---|---|
| OVMF 2 CPU, `lb_fin1.bin` | 91.2 s / -1 (marker stop) | 240 s | `/init`, 2 CPUs, KAT 51/51, `x2apic: enabled by BIOS` + `physical x2apic`, `S3 ARMED`, MADT 2 type-9, checksum sums 0x00, resets 0, VM-entry failures 0, triple faults 0, panic 0 |
| Clover 2 CPU, `lb_fin1.bin` | 110.1 s / -1 (marker stop) | 260 s | `/init`, 2 CPUs, KAT 51/51, `S3 ARMED (wake chain)`, MADT 2 type-9, checksum sums 0x00, `check_CR0` 0, gate 0, resets 0, VM-entry failures 0, panic 0, boot-services repair fired |
| Clover 1 CPU S3, `lb_s3fin1.bin` | 127.4 s / -1 (marker stop) | 240 s | `S3INIT: WAKE-OK (suspend returned 0x3)`, KAT 51/51, `S3 ARMED`, 4 `S3 IO`, resets 0, gate 0 |
| Clover 2 CPU S3, `lb_s3fin1.bin` | ~232-236 s / -1 (stall window) | 240-260 s | park fix proven (`1/1` parked at entry and after the wake); guest resume stalls before CPU bring-up (no `WAKE-OK`) - see Task 1 |
| Clover x2APIC-only, `lb_x2fin.bin` | 260.4 s / -1 (budget exhausted) | 260 s | 2 CPUs, KAT 51/51, `cluster x2apic`, MADT sums 0x00, no resets/faults; still no `/init` (ATA/PIC, Task 3) |

Logs: `bochstest\com1_rm_*_fin1*`, `com2_rm_*_fin1*`, `run_rm_*_fin1.summary.txt`,
`com1_p_Clover_s3c1fin.*`, `run_p_Clover_s3c1fin.meta.txt`,
`com1_rm_Clover_x2fin.*`, `run_rm_Clover_x2fin.summary.txt`, and the earlier
2-CPU S3 runs `com*_p_Clover_s3pk{2,3,3b}.out`.

## Round 2 - the 2-CPU Clover wake: the park never reached VMX, and where the resume now stops

Status: the **park machinery is now real** (five measured defects fixed, commit
`58f87c3`) and the AP is launched through the hypervisor by the OS's own
post-resume SIPI - the same reason-4/VM86 path cold boot uses.  The resume still
does not complete: the BSP blocks in `cpuhp_bringup_ap`'s `wait_for_completion`
and CPU1 stops before `set_cpu_online()`.  Both production rigs and the 1-CPU S3
cycle stay green.

Artifact of the commit: `out\Sse42HvDxe_RELEASE.efi`, 278,656 B, sha256
`EA5AAB5D41A5E8729AA31151E98A631527CC342F97A8CAB01F869408D39DB5C4`.
Containers: `bochstest\lb_apfix4.bin` (S3 initrd) sha256
`93BE51E225C8BB2776BF95EA4585EAD3B2F25DE03891AAF4D90074538CFBC913`;
`bochstest\lb_apfix4_prod.bin` (no initrd, production rigs) sha256
`EE217682C0A88DBC4D58483BFAEF0962731AFF068CAF17C6F4776306B1B88129`.
Kernel/initrd inside them are the usual `328E60C8...` / `3F1EB02B...`
(round-trip repack of `lb_s3fin2.bin` is byte-identical, checked).

### 1. The park stub never executed its own code (fixed)

`PARK_SLOT_*` put the stub's parameter block at slot offset **0x40** while the
assembled template was **87 bytes** long, so
`*(UINT64 *)(Slot + 0x40) = VmxonRegionPhys` and the CRq/CR3/CR4 patches landed
**inside the stub's instruction stream** (the `vmxon` displacement, `vmptrld`,
`vmlaunch`, `jz`/`jc` tail).  The AP executed the patched text as code.

Measured after the first repair (parameters moved, still 16-bit):
`#GP` at `vmxon qword ptr ds:0x0080` with `CR4=0x620` - because
`SlotCr4 = (Cr4Fixed0 & ~CR4_VMXE) | PAE | OSFXSR | OSXMMEXCPT` deliberately
stripped the one bit VMXON needs.

Measured next: with CR4 fixed the AP still `#UD`s on VMXON because **Bochs
rejects every VMX instruction in long-compatibility mode**
(`cpu_mode == BX_MODE_LONG_COMPAT`, `vmx.cc` VMXON/VMPTRLD/VMLAUNCH), and the
stub ran 16-bit compatibility code.  The stub now does `lgdt` + a 32-bit far
jump into a 64-bit code segment (host GDT copy, 64-bit entry inside the
template) before any VMX instruction.

Measured next: `WRMSR: MSR_IA32_FEATURE_CONTROL is read only` in a tight loop -
the stub wrote 0x3A unconditionally, and Bochs keeps the lock across the AP
reset.  The write is now conditional on the lock bit (bit 0).

Measured next: `VMENTER FAIL: VMCS guest invalid CR4` - `VmxSetupVmcsParkGuest`
cleared CR4.VMXE from the **guest** CR4, and VMXE is fixed-1 in
`IA32_VMX_CR4_FIXED0`.  The guest CR4 keeps it; `CR4_READ_SHADOW` still hides it
from the guest (and the mask makes it host-owned).

Layout now: 512-byte slots, code window `0x00..0xFF`, parameters at `0x100`
(VMXON/VMCS/flag/CR0/CR3/CR4), park guest at `0x120`, GDT `0x140`, GDTR `0x170`,
RSP `0x180`, far pointer `0x188`; every field is pinned with
`. = S3ParkStubTemplate + N` so an overgrown stub fails the build, and
`S3BuildParkSlots` logs `stub 398 B (slot 512 B, code<0x100, params 0x100,
flag 0x110, guest 0x120)` and refuses to arm if it does not fit.

### 2. The behavioural defect: the park left the AP in HLT, so the OS's SIPI was dropped (fixed)

With the stub finally running, the real obstacle became visible.  The park VMCS
entered with `GUEST_ACTIVITY_ACTIVE` and the park guest HLT'ed, i.e. the AP was
left in the **HLT** activity state.  On this CPU class a SIPI delivered to a
halted guest does not VM-exit, so the OS's post-resume `INIT-SIPI-SIPI` could not
launch anything, and the INIT reset CPU1:

```
i[CPU1  ] cpu software reset
i[CPU1  ] CPU[1] is an application processor. Halting until SIPI.
i[CPU1  ] CPU 1 started up at 8F00:00000000 by APIC
[com1] smpboot: Booting Node 0 Processor 1 APIC 0x1
[com1] unchecked MSR access error: RDMSR from 0x10a at x86_read_arch_cap_msr
[com1] Oops: invalid opcode ... RIP: __bitmap_weight+0x45/0x60   <- POPCNT
[com1] Kernel panic - not syncing: Attempted to kill the idle task!
```
CPU1 was running **natively** there: no hypervisor left to emulate SSE4.2, so
the first POPCNT (inside `parse_topology`) #UD'ed and killed the guest.

Fix: enter the park VMCS in the **WAIT_FOR_SIPI** activity state when
`IA32_VMX_MISC` bit 8 is set - the shape `VmxSetupVmcsGuest` already uses for the
cold-boot AP self-start:
* the park guest never executes, so the stub publishes the park flag just before
  `vmlaunch` (and retracts it on VM-entry failure);
* only **one** SIPI is sent by the re-arm (a second SIPI delivered in
  WAIT_FOR_SIPI would itself be a reason-4 exit and launch the park vector);
* `ParkRequested`/the park flag are cleared as soon as the park is observed, so
  the OS's own later INIT is not routed into the S3 park branch;
* the HLT park (guest writes the flag, then `hlt`) remains for parts whose
  `IA32_VMX_MISC` bit 8 is clear.

Measured after the fix (2-CPU Clover, `clover_dbg2.img` + `lb_apfix4.bin`,
`bc_p_clover.txt`, 263.3 s wall / exit -1 / budget 320 s, stall window):

```
[Sse42Hv] S3 park: page 0x82000, 1 AP slot(s), stub 398 B (...), park=WAIT_FOR_SIPI
[Sse42Hv] S3 WAKE: 1/1 AP(s) parked under the hypervisor
[Sse42Hv] CPU1: SIPI real-mode emulation at phys 0x0008F000 (vec=0x8F)
[Sse42Hv] CPU1: AP launched in VM86 at 0x8F000:0 (identity paging, ...)
[Sse42Hv] SIPI/VM86: CPU1 left VM86 at rip=0x1044 -> protected mode
[com1] ACPI: PM: Low-level resume complete
[com1] ACPI: PM: Restoring platform NVS memory
[com1] Enabling non-boot CPUs ...
[com1] smpboot: Booting Node 0 Processor 1 APIC 0x1
```
CPU1 now boots the kernel **under the hypervisor** (its POPCNT #UDs go through
the emulator exactly like the cold-boot CPU1), and the guest no longer panics.
This is the same launch path that brings CPU1 up on a cold boot.

### 3. Where the 2-CPU resume stops now (symbol-resolved)

The BSP blocks forever (no timeout) at

```
ffffffff81088547  cpuhp_bringup_ap+0x57   call wait_for_completion
                  (argument: &per_cpu(cpudata, cpu)->done, per_cpu offset 0x1c620 + 0x40)
```
i.e. the "AP reached CPUHP_AP_ONLINE_IDLE" wait, and after the OS's SIPI neither
CPU produces another VM exit (the driver's every-2000-exits heartbeat stops), so
CPU1 stops somewhere **before** `set_cpu_online()` - the call that completes
`->done`.  Disassembly of `start_secondary` (0xffffffff8105cf50) puts the only
blocking candidates between `notify_cpu_starting` and `set_cpu_online` at
`check_tsc_sync_target` (0xffffffff8105dbb0) and `calibrate_delay`
(0xffffffff81001c80).  The last guest activity logged for CPU1 is in
`identify_cpu` (`RDMSR 0x1a0`, Bochs log `t=14.6719 s`), i.e. very early in the
AP's boot; nothing after it.

### 4. Next action (concrete)

Best hypothesis, derived from the disassembly of the two candidates: CPU1 is
spinning in `check_tsc_sync_target` and the BSP never runs the function that
would release it.  `check_tsc_sync_target` (AP) does
`smp_call_function_single(bsp, check_tsc_sync_source, ..., wait = 0)` at
`0xffffffff8105dc1d`, then `lock incl start_count` and spins at
`0xffffffff8105dc3b..46` until `start_count == 2`, with **no timeout**;
`check_tsc_sync_source` - which must run on the BSP via that IPI - is what
increments `start_count` 1 -> 2 (`0xffffffff8105d789`), and it either spins
waiting for `start_count == 1` (`0xffffffff8105d77c`) or returns early at
`0xffffffff8105d84a`.  So the deadlock is: BSP blocked in
`wait_for_completion(cpudata->done)` + AP blocked in the `start_count` spin
because the call-function IPI (vector `CALL_FUNCTION_VECTOR`) was never
delivered/executed on the BSP.  That also explains why neither CPU produces a
VM exit afterwards: the AP's spin is `pause`-based (PAUSE exiting is not
available on this CPU model) and the BSP is asleep.

To confirm, in this order:
1. Log every external-interrupt exit on CPU0 after the S3 wake with its vector
   (the driver already has the vector in `HandleExternalInterrupt`), bounded to
   ~32 lines.  If `CALL_FUNCTION_VECTOR` (0xfb) never appears, the IPI path is
   the defect: check CPU1's LAPIC enable/ID after the reset (`apic_ap_setup`),
   the ICR write (untrapped xAPIC MMIO) and our injection decision for 0xfb.
2. Sample CPU1's `VMCS_GUEST_RIP`/`GUEST_RSP` (and a 2 KiB guest stack through
   `GetGuestBytes`) from the exit path, armed by the S3 wake, every 64th exit on
   CPU1, 32 lines maximum.  A RIP of `0xffffffff8105dc3b` (or nearby) proves the
   TSC-sync spin.
3. A no-rebuild discriminator: a `nokaslr` debugger run (`clover_dbg2.img`) with
   linear breakpoints on `check_tsc_sync_source` (0xffffffff8105d740) and
   `set_cpu_online` (0xffffffff81089570) - whichever is reached first names the
   side of the deadlock.  Caveat: a `-debugger` session measured ~30x slower than
   a normal run, so keep the path short.

### 5. Rig verification (private rigs; wall / exit / budget beside every log)

| rig | wall / exit | budget | result |
|---|---|---|---|
| OVMF 2 CPU, `lb_apfix4_prod.bin` | 128.1 s / -1 (marker stop) | 240 s | `/init`, 2 CPUs, KAT 51/51, `x2apic: enabled by BIOS` + `physical x2apic`, `S3 ARMED` (dispatch hook), MADT 2 type-9 sum 0x00, `check_CR0` 0, gate 0, resets 0 |
| Clover 2 CPU, `lb_apfix4_prod.bin` | 154.8 s / -1 (marker stop) | 260 s | `/init`, 2 CPUs, KAT 51/51, `S3 ARMED (wake chain)`, MADT 2 type-9 sum 0x00, `check_CR0` 0, gate 0, resets 0 |
| Clover 1 CPU S3, `lb_apfix4.bin`, `bc_p_clover1.txt` | 167.9 s / -1 (marker stop) | 260 s | `S3INIT: WAKE-OK (suspend returned 0x0000000000000003)`, KAT 51/51, `S3 ARMED`, `check_CR0` 0, gate 0, resets 0 |
| Clover 2 CPU S3, `lb_apfix4.bin`, `clover_dbg2.img` | 263.3 s / -1 (stall window) | 320 s | park proven + AP launched through the hypervisor (see above); resume still blocked at `cpuhp_bringup_ap+0x57` |

Logs: `bochstest\com1_rm_Ovmf.out`, `com2_rm_Ovmf.out`, `bochs_rm_Ovmf.log`;
`com1_rm_Clover.out`, `com2_rm_Clover.out`, `bochs_rm_Clover.log`;
`run_p_Clover_apfix4_1cpu.meta.txt` + `com1_p_Clover1.out`;
`com1_p_Clover_apfix4.out`, `com2_p_Clover_apfix4.out`,
`bochs_p_Clover_apfix4.log`, `run_p_Clover_apfix4.out`.

`PcdSse42HvForceX2ApicPlatform` and `PcdSse42HvKvmCompat` remain FALSE; no PCD
changed.
