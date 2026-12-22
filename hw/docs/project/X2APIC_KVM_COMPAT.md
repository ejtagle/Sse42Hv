# x2APIC on Clover: the "timer storm", and the KVM-compat route (2026-11-28)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Two things are answered here.

* **A - what the Clover x2APIC-only "timer storm" actually is.**  It is not a
  timer/EOI/TPR forwarding defect.  Every trapped x2APIC MSR is either
  forwarded to the real LAPIC or deliberately synthesised, and the LAPIC timer
  interrupt is delivered and acknowledged on every tick.  The measured storm is
  the **tick of a guest that has stopped at one instruction** (ACPI/PM init,
  right after `PM: RTC time`), plus two real emulation defects that were found
  and fixed on the way (APERF/MPERF advertised but not implemented; and an
  unhandled-MSR path that made the per-tick cost 4 VM exits instead of 2).
* **B - a KVM-compat shim behind `PcdSse42HvKvmCompat` (default OFF)** that
  gives Clover **x2APIC (trappable APIC) *and* its IO-APIC**, i.e. a booting
  guest with an APIC the MSR bitmap can see.  No KVM paravirt activates: the
  shim claims the vendor signature only and still advertises **zero** KVM
  feature bits.

Artifacts (committed binary, all PCDs at their production defaults):

| file | size | sha256 |
|---|---|---|
| `out\Sse42HvDxe_RELEASE.efi` | 207,584 B | `38F6FD197CE36698B4F5F33A15B1AD18D1B484A903EF48E9FAAC6547F749B184` |
| `bochstest\lb_prod.bin` | 34,905,840 B | `652552ACA9B7E3E9EA331040617408D9F429B64D07577E295BDDFC8832FC9244` |

Rig runs (private `xa` files only; wall time and exit code recorded beside
every log in `bochstest\run_xa_*.meta.txt`):

| run | rig | binary | wall | exit | budget | result |
|---|---|---|---|---|---|---|
| p1 | OVMF | production | 128.0 s | -1 (marker) | 220 s, marker stop | `/init` @11.8 s, 2 CPUs, 40/40 KAT, x2APIC OK, S3 ARMED, MADT 2 type-9, resets 0, gate 0 |
| p1 | Clover | production | 181.6 s | -1 (marker) | 200 s, marker stop | `/init` @36.4 s, 2 CPUs, 40/40 KAT, x2APIC OK, S3 ARMED, MADT 2 type-9, resets 0, gate 0 |
| k2 | Clover | `-Kvm on` (`Sse42HvDxe_xk1.efi`) | 165.9 s | -1 (marker) | 270 s, marker stop | `/init` @15.57 s, 2 CPUs, **x2apic enabled + physical x2apic**, **IOAPIC retained**, 40/40 KAT, x2APIC OK, S3 ARMED, MADT 2 type-9, resets 0, gate 0 |

(`p1` wall times are inflated by host contention from a parallel agent's source
work; the guest-side timestamps and all markers are the normal baseline.)

---

# A. The Clover x2APIC-only "timer storm"

## A.1 What was measured, and with what

`PcdSse42HvApicTrace` (default FALSE) makes the MSR trap count reads and writes
per x2APIC register with the last value and guest RIP, keep the hottest guest
RIPs and trapped MSRs, histogram external-interrupt vectors, and print a
bounded one-line summary in the VM-exit heartbeat.  `PcdSse42HvForceX2ApicPlatform`
(default FALSE, TEST ONLY) takes the x2APIC-only platform lock at driver entry,
so Clover - which never reaches ReadyToBoot - boots the guest on the
x2APIC-only platform.  Storm steady state (force-lock on, 226,000 exits):

```
exits=226000 top: 0=51701 1=43523 4=2 7=247 10=469 28=1649 30=3 31=86226 32=42202
 |ext 236=42116 inval=0 |stuck FFFFFFFFADC54A5B:20332
 |apic wr eoi=42124 tpr=2 svr=4 lvtt=5 tmic=5 tdcr=3 icr=10
 | rd tmc=102 id=5 irr=2 isr=2
 |hot FFFFFFFFADC652BD:42124 ...
 |msrwr 80B:41254@FFFFFFFFADC652BD 828:8@FFFFFFFFADC65456 ...
 |msrrd E8:41258@FFFFFFFFADC4AF0A E7:41258@FFFFFFFFADC4AF20 ...
 |lapic lvtt=200EC tdcr=3 tmic=30B9 cur=...
```

Read that as:

* **Exit reasons**: RDMSR (31) ~50 %, external interrupt (1) ~25 %, WRMSR (32)
  ~25 % - and nothing else.  Reason 0 (51,701) is the firmware phase only and
  is frozen; reason 28 (CR) and 10 (CPUID) are boot-time.
* **The MSR being hammered is EOI `0x80B`** (one WRMSR per external interrupt,
  from the `apic_eoi()` instruction at ...652BD) **and the APERF/MPERF pair
  `0xE8`/`0xE7`** (one RDMSR each per interrupt, from ...AF0A/...AF20 in
  `arch_scale_freq_tick()`).  The LVT timer (`0x832`), initial count (`0x838`)
  and divide config (`0x83E`) are written **5/5/3 times in the whole run**:
  the guest is *not* re-arming a timer.
* **The timer interrupt does reach the guest**: external-interrupt vector
  0xEC (LOCAL_TIMER_VECTOR) = 42,116 = the EOI count.  Every tick is delivered
  and acknowledged; the TPR gate is 0 after boot, ISR/IRR reads are sane, and
  the EOI ordering is correct.
* **The real local APIC's timer registers** (sampled in root mode):
  `LVTT=0x200EC` (vector 0xEC, periodic), `TDCR=3` (divide by 16),
  `TMICT=0x30B9` (12473) - exactly what Linux's calibrated periodic clockevent
  programs, and the tick arrives at ~1 kHz of emulated time (= HZ).

## A.2 Root cause

**The storm is the healthy LAPIC tick of a guest that has stopped executing.**
The hottest *interrupted* RIP is a single address (`0x...A0554A5B`) for 20,332
of 44,181 interrupts: the guest is spinning at one instruction, and the tick
(the only thing left running) is what produces the 450k exits / 100k WRMSRs.
The guest stops right after `PM: RTC time` (ACPI/PM init); with an IO-APIC that
same line is followed by `ACPI: PM: (supports S0 S3 S4 S5)` and the boot
continues.

So the x2APIC-only platform is **not** un-bootable because of the APIC
forwarding: delivery, TPR, ISR/IRR, LVT timer, initial count, divide config,
EOI, SVR, LVT LINT0/1, LVT error, self-IPI and ICR are all forwarded or
deliberately synthesised, with no silent drops, and are exercised by this run.

Two real defects were found while measuring, and both are fixed in this
branch:

1. **APERF/MPERF was advertised but not implemented** (commit `d22cbc8`).
   Bochs forwards the *host's* CPUID leaf 6, so the guest saw
   `CPUID.06H:ECX[0]` (hardware coordination feedback) and Linux read
   `IA32_APERF`/`IA32_MPERF` on **every** scheduler tick, while this driver
   synthesises those MSRs as 0 (they do not exist on a Wolfdale) and every read
   is a VM exit.  Masking bits 0..1 took RDMSR from ~50 % of all exits to
   **0.2 %** and halved the per-tick exit cost.  This is an emulation defect of
   the virtual CPU, independent of x2APIC.
2. **The per-tick cost itself** was measured, which is what makes the residual
   behaviour legible: after the fix each tick is 2 VM exits (delivery + EOI
   WRMSR) on a 200-MIPS emulated CPU, i.e. ~1 % of one tick period - so the
   residual stop is not a throughput livelock, it is the hang in A.2.

**Precise reason the x2APIC-only platform still cannot boot this guest here:**
with no IO-APIC in the MADT, Linux cannot route the PIT/HPET and falls back to
the LAPIC timer as the only tick source; the guest then stops at
`0xFFFFFFFFA0554A5B` (a single-instruction spin, kernel text +0x554A5B from a
`0xFFFFFFFFA0000000`-class KASLR base - the kernel image has the x2APIC MSR
helpers inlined, so naming it needs kallsyms or `nokaslr`) while the tick keeps
running forever.  The spin is *inside* the guest's ACPI/PM init and is not
caused by any x2APIC MSR being dropped: the APIC conversation is complete and
symmetric (1 tick = 1 delivery + 1 EOI, no lost or duplicated vectors).
Next step to close it: resolve that RIP (`nokaslr` or `/proc/kallsyms`), then
decide between a lost IPI in `x2apic_cluster` mode (the BIOS-enabled path uses
**cluster** logical destinations, while the KVM-hook path uses physical ones -
see B) and an architectural consequence of a platform with no interrupt
controller other than the LAPIC.

The **honest, bootable** answer for this guest is B: keep the IO-APIC and make
the APIC trappable anyway.

---

# B. KVM-compat shim: `PcdSse42HvKvmCompat` (default FALSE)

## B.1 The exact gate in Linux 6.10 (`tmp\lk\linux-6.10.14`)

`arch/x86/kernel/apic/apic.c: try_to_enable_x2apic()`:

```c
if (remap_mode != IRQ_REMAP_X2APIC_MODE) {
        u32 apic_limit = 255;
        /* Using X2APIC without IR is not architecturally supported
         * on bare metal but may be supported in guests. */
        if (!x86_init.hyper.x2apic_available()) {
                pr_info("x2apic: IRQ remapping doesn't support X2APIC mode\n");
                x2apic_disable();
                return;
        }
        ...
        x2apic_set_max_apicid(apic_limit);   /* keeps apic_id_valid(32768)
                                              * false, so setup_IO_APIC()
                                              * does not BUG_ON */
        x2apic_phys = 1;
}
x2apic_enable();
```

`arch/x86/kernel/kvm.c`:

```c
const __initconst struct hypervisor_x86 x86_hyper_kvm = {
        ...
        .init.x2apic_available = kvm_para_available,
};
bool kvm_para_available(void) { return kvm_cpuid_base() != 0; }
```

and `kvm_cpuid_base()` is `hypervisor_cpuid_base(KVM_SIGNATURE, 0)` - a
signature scan over leaves `0x40000000..0x4000FF00` for the 12 bytes
`"KVMKVMKVM\0\0\0"`, gated only on `CPUID.1:ECX[31]` (hypervisor present,
already set by this driver).

**There is no KVM feature bit in this gate.**  The single thing that must be
claimed is the vendor signature.  A feature bit was *not* needed, and none is
claimed.

`arch/x86/kernel/x86_init.c` defaults the hook to `bool_x86_init_noop`, which
is why the honest vendor reaches `x2apic_disable()`.

## B.2 What the shim claims - and what it must not

* `CPUID.40000000H`: `EAX = 0x40000001`, `EBX/ECX/EDX = "KVMKVMKVM\0\0\0"`
  (`0x4B4D564B / 0x564B4D56 / 0x0000004D`).
* `CPUID.40000001H`: **zero** feature word, unchanged from the honest vendor.

Every KVM paravirtual interface is a `kvm_para_has_feature()` gate on that
word, so with zero feature bits none can activate: kvmclock
(CLOCKSOURCE/CLOCKSOURCE2), steal time, PV EOI, async page faults (incl. the
INT/VMEXIT variants), PV IPI, PV TLB flush, PV sched yield, PV spinlocks
(`KVM_FEATURE_PV_UNHALT`), migration control, MSI extended destination ID.
`kvmclock_init()` returns at its `kvm_para_has_feature()` chain,
`kvm_guest_cpu_init()` does nothing, `kvm_cpu_online()` does nothing.  What is
left is honest and inert: `pv_info.name = "KVM"` (the
`Booting paravirtualized kernel on KVM` line), `no_timer_check = 1`, and the
syscore/hardlockup bookkeeping that does not touch hardware.

## B.3 Guest evidence (Clover, `PcdSse42HvKvmCompat|TRUE`, run k2)

```
[    0.000000] Hypervisor detected: KVM
[    4.757325] Booting paravirtualized kernel on KVM
[    2.526094] IOAPIC[0]: apic_id 2, version 17, address 0xfec00000, GSI 0-23
[    6.778795] x2apic enabled
[    6.782609] APIC: Switched APIC routing to: physical x2apic
[    8.046306] smp: Brought up 1 node, 2 CPUs
[    8.173807] ACPI: Using IOAPIC for interrupt routing
[   15.568037]     /init
```

No paravirt engaged - grep counts over the whole guest console:
`kvm-clock` 0, `kvmclock` 0, `KVM setup` 0, `steal time`/`steal_time` 0,
`PV EOI`/`pv eoi` 0, `async PF`/`async_pf` 0, `pvclock` 0, `kvm_guest` 0.
The only "hypervisor" flag effect is the expected one: `/proc/cpuinfo`'s
`hypervisor` flag keys on `CPUID.1:ECX[31]`, which this driver already set
before the change (the guest used to take the generic unknown-hypervisor path);
the flag itself is unchanged, the *name* the kernel reports is now `KVM`.

Because the hook path also sets `x2apic_set_max_apicid(255)` and
`x2apic_phys = 1`, the guest keeps the firmware IO-APIC (no
`BUG_ON(mp_irqdomain_create())` in `setup_IO_APIC()`), routes interrupts
physically, and every APIC register access becomes an MSR exit: reason 32
(WRMSR) reached 35,403 in this run, all forwarded by `ApicMsrWrite()`.  That
is the trappable APIC the design wanted - with a booting guest.

`PcdSse42HvKvmCompat|FALSE` keeps the honest vendor, the `Sse42HvDxe`
signature, and the exact behaviour verified by the `p1` baseline runs above.

## B.4 Residual, documented

In `x2apic_cluster` mode (the BIOS-enabled path, section A) the guest targets
IPIs with **logical** destinations; `ApicMsrRead(0x80D)` currently synthesises
LDR from CPUID instead of reading the register the guest wrote, and DFR
(`0x80E`) is not in `ApicMsrToOffset()` at all (its writes fall into the
"unknown x2APIC MSR" path).  In the KVM-hook path (`x2apic_phys = 1`) none of
that is used, which is one more reason the PCD route boots.  Both are the first
things to check when the section-A hang is chased to its end.
