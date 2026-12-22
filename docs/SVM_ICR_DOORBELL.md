# The ICR doorbell: a fixed IPI to force a sender exit

**Outcome:** the INTR intercept fires for a cross-CPU fixed IPI and the guest
never sees it, but the doorbell cannot be armed at the moment it is needed, so
the fixed-IPI/INTR doorbell is not deterministic on this target.

One image carries both back-ends and the CPU gate selects one at runtime from
the CPUID vendor string.  Current status: [`docs/CAPABILITIES.md`](CAPABILITIES.md).

Scope: worktree `tmp/icr-doorbell/repo` (branch base `task/icr-window-clock`),
scratch `G:\icr-doorbell`.  Model: local patched Bochs 3.1.devel,
`BX_SUPPORT_SVM=1`, `bochs-svm.exe` sha256
`352FEFB52B46A97FA4D8307969A0A26F737519020804D35F607BBEA7833B8C61`,
`turion64_tyler`, 2 CPUs, `ips=1e9`.  No K8/K10 board was used.

**One-line answer.**  The INTR intercept exists and does fire for a fixed IPI
from the other CPU: in the model the chain is
`AP INIT 0x63 -> BSP INTR 0x60 -> host takes the IPI -> arm PAUSE+RDTSC ->
BSP PAUSE 0x77 -> ICR 0x00000609 -> VV=9 -> AP HLT 0x78 at 0x9000`, and the
guest never sees the IPI.  The spurious-interrupt question has a hard answer:
**no vector is architecturally ignorable** (0-15 are illegal and are dropped,
so they never ring the doorbell at all; `0xFF` is not a free ignore), so the
VMM must consume the IPI in the host, which the model proves it can.  But the
doorbell cannot be armed at the moment the proposal needs: a write from the
AP's INIT handler to the BSP's VMCB is inert until the BSP's next `VMRUN`
(proved), so the INTR intercept has to be armed at launch.  Armed at launch it
intercepts *every* maskable interrupt on the BSP for the whole
launch-to-AP-bringup window, and it does not fire at all if the sender runs
with `IF=0` (proved).  The fixed-IPI/INTR doorbell is therefore **not
deterministic**; the NMI variant (`0x61`, proved below even with `IF=0`) is the
strongest surviving candidate but still needs a real-NMI policy and silicon.
The deterministic source remains x2APIC/MSRPM.

**Follow-up.**  The NMI variant is implemented and measured in
[`SVM_ICR_NMI.md`](SVM_ICR_NMI.md): the NMI intercept (vector 3 bit 1, exit
`0x61`) is armed at launch, the AP rings from its INIT `#VMEXIT` with an xAPIC
NMI, the sender host-takes the latched NMI, forwards a real one through
`EVENTINJ` type 2, and the chain reaches `VV<<12` in the product rig.  That
verdict is still not deterministic: a real NMI that coalesces with the
doorbell in the one-deep pending latch is indistinguishable from it on
K8/K10.  The x2APIC/MSRPM fallback therefore stands.

---

## 1. The INTR intercept exists, and it fires for a cross-CPU fixed IPI

### Architecture

AMD APM Vol. 2 (24593 Rev. 3.46), Table B-1 "VMCB Layout, Control Area",
p. 780: byte offset `00Ch` (intercept vector 3), **bit 0 = "Intercept INTR
(physical maskable interrupt)"**, bit 1 NMI, bit 3 INIT, bit 14 RDTSC, bit 23
PAUSE, bit 24 HLT.  Table C-1 "SVM Intercept Codes", p. 801: **`60h`
`VMEXIT_INTR` "Physical INTR (maskable interrupt)"**, `61h` NMI, `63h` INIT,
`6Eh` RDTSC, `77h` PAUSE, `78h` HLT.  Table C-1's preamble says the exit code
is the bit position in the intercept vector, so `0x60` is bit 0 of vector 3 by
construction.

Section 15.13 "Interrupt Intercepts", p. 544, is the decisive semantic:

> External interrupts, when intercepted, cause a #VMEXIT; the interrupt is
> held pending so that the interrupt can eventually be taken in the VMM.

Section 15.13.1 adds that the INTR intercept "affects physical, as opposed to
virtual, maskable interrupts".  A fixed-delivery IPI is a physical maskable
interrupt delivered by the target's local APIC, so it is in scope: there is no
architectural distinction between an IPI, the local timer and an external pin
at the point where the CPU takes INTR.  The model confirms it: the AP writes
the ICR and the BSP takes `#VMEXIT(0x60)`, and the guest never executes the
vector.  This is **proved in Bochs, and architecturally supported by the APM**;
it was not measured on silicon.

Two details matter for a product:

* The `0x60` exit **does not carry the vector**.  Section 15.13 gives no
  EXITINFO field for INTR (unlike `7Bh` IOIO or `7Ch` MSR), and KVM's
  `intr_interception()` reads none.  A VMM that can receive more than its own
  IPI must read the local APIC's IRR (or otherwise know what is pending).
* The interrupt is held pending.  It is not delivered to the guest at the
  intercept, and it is not lost; it is delivered when the guest is next
  resumeable with the intercept clear (or taken in the host, section 2).

### Cross-check: KVM

KVM uses exactly this bit and exit code as its physical-interrupt path:

* `init_vmcb()` sets `INTERCEPT_INTR` (`arch/x86/kvm/svm/svm.c:1169`);
* `intr_interception()` returns 1 to the vcpu loop (`svm.c:2287-2291`);
* `[SVM_EXIT_INTR] = intr_interception` (`svm.c:3485`) and
  `svm_handle_exit_irqoff()` has a `case SVM_EXIT_INTR` (`svm.c:5120`);
* the nested path tests `INTERCEPT_INTR` (`svm/svm.h:871-873`).

The important part is not the symbol name but the shape: KVM sets the INTR
intercept and handles the physical interrupt **on the host side**, then
virtualises a different interrupt into the guest through its own APIC.  That
is the same inject-or-swallow split this document is about.  KVM is a
cross-check that `0x60` is the normal architectural encoding and that the
"take it in the VMM" reading of APM 15.13 is the intended one.

### The arming problem the proposal did not remove

The proposal says the AP's INIT exit handler arms the BSP's VMCB with the INTR
intercept and then sends the IPI.  That does not work on a VMCB that is
already running.  APM section 15.5.1 (pp. 523-524) says VMRUN "reads
additional control bits from the VMCB" and saves the host state before
entering the guest; the guest runs until an intercept, and #VMEXIT resumes the
host at the instruction after VMRUN.  The control area is consumed at VMRUN.
A write by another CPU to that VMCB page changes memory, not the intercepts
the running VMRUN loaded.

The test isolates this (`tools/icr-doorbell/doorbell.asm -DAP_ARMS`): the BSP
launches VMCB0 with no INTR intercept; the AP's INIT handler executes
`or dword [VMCB0 + 0x00C], 1` and then sends the fixed IPI.  Measured:

```
ap in guest
VSPUR
```

`V` is the BSP's VMRUN, `SPUR` is the BSP *guest* taking vector `0x40` through
its own IDT.  There was no `0x60` exit.  The AP's write is inert until the
BSP's next VMRUN, and the doorbell itself is what would have to cause that
VMRUN.  The intercept must therefore be armed **at launch** â€” before the
BSP's first VMRUN â€” and left armed until the AP's doorbell arrives.

That is the form proved in section 3.  It is not "an exit at a moment we
choose" in the sense of arming at that moment; the AP chooses *when to ring*,
not when the intercept is loaded.

---

## 2. Inject or swallow: settled, and it is swallow-in-the-host

### No vector is architecturally ignorable

The obvious way out would be a vector the guest never sees: send something the
local APIC discards, or something the CPU treats as spurious.  Neither exists
as a usable doorbell.

* **Vectors 0-15 are illegal for fixed delivery.**  APM 16.4 (p. 667): "Valid
  values for the vector field are from 16 to 255.  A value of 0 to 15 when
  the message type is fixed results in an illegal vector APIC error."
  Section 16.6.3 (p. 679) says the acceptance registers have "bits 255:16
  ... with 255 being the highest priority; bits 15:0 are reserved", and Table
  15-27 (p. 606) names "Invalid IPI Vector ... illegal value (VEC < 16)".
  Bochs implements the same rule: `bx_local_apic_c::trigger_irq()` calls
  `signal_error(APIC_ERR_RX_ILLEGAL_VEC)` and returns without setting IRR for
  `vector < BX_LAPIC_FIRST_VECTOR` (16), `cpu/apic.cc`.
  Measured (`-DILLEGAL_VEC`, AP sends vector `0x0F` with the INTR intercept
  armed): **no `0x60` exit at all**.  The guest spun until its timeout, HLTed,
  and the host saw only the HLT `0x78`.  So the "ignorable vector" doorbell
  does not ring.

* **Vector `0xFF` is not a free ignore.**  APM 16.4.7 (p. 672) defines a
  spurious interrupt as the *acknowledge race*: when the task priority is at
  or above the interrupt being acknowledged, the local APIC delivers the
  spurious vector instead, and "the ISR is unaffected ... the handler
  completes without sending an EOI".  That is a property of the APIC's
  acknowledge path, not a licence to send a fixed IPI to `0xFF` and have it
  ignored.  A fixed IPI with vector `0xFF` sets IRR (`0xFF` is in the
  255:16 range), is delivered through `IDT[0xFF]`, and sets the ISR bit; the
  guest must run a handler and EOI it.  If a product used `0xFF` as a host
  doorbell and ever let it reach the guest, Windows would take an unexpected
  vector.  It is not "architecturally ignorable" in the required sense.

So the doorbell vector must be a normal vector (>= 16), and whatever the VMM
does with it must happen before the guest.

### The host can take it, and the model does

APM 15.13 says the intercepted interrupt is held pending "so that the
interrupt can eventually be taken in the VMM".  That is the sanctioned
disposition: take it in host mode, do not resume the guest with it pending.
On #VMEXIT the GIF is 0 (APM 15.17, Table 15-10, p. 553: `INTR and vINTR` are
held pending while `GIF==0`), so the host does `STGI`, allows the interrupt,
and its own IDT handles it.  The host must have a gate for the chosen vector
and must EOI the local APIC.  The guest never sees the vector.

The test does exactly that.  The BSP's host IDT is at `0x3000`
(`HOSTIDT`), its vector `0x40` gate points at `doorbell_handler`, which does
`pushad; inc [DB_TAKEN]; out 0xE9,'D'; mov [APIC+0xB0],0; popad; iretd`.
The guest's IDT is a *separate* table at `0x3400` (`GUESTIDT`) whose vector
`0x40` points at `guest_spurious` (print `SPUR`, quit), so the two tables
cannot mask the experiment.  The BSP's first doorbell exit:

```
VB  doorbell exit 0x60
DT  host took the IPI (host IDT, EOI)
```

`D` is the host handler's marker, `T` is the post-swallow path, and
`doorbell_taken=1` is in the results.  The guest never printed `SPUR` and
continued to the STARTUP write and the delay loop.

The counterfactuals are the point:

| run | what it does | measured |
|---|---|---|
| `-DNO_INTR` | VMCB0 launched without bit 0 | `VSPUR` â€” no intercept, the guest takes vector `0x40` |
| `-DNO_SWALLOW` | 0x60 is taken, PAUSE/RDTSC armed, INTR cleared, **no host-take** | `VB` then `NSPUR` â€” the held IPI is delivered to the guest on resume |
| main | 0x60, host-take, EOI, then resume | `DT`, no `SPUR`, chain continues |

So "take the exit" alone is not enough; the interrupt must be consumed in the
host.  This is also what KVM does: physical interrupts are intercepted and
handled by the host, then virtual interrupts are injected into the guest by
the APIC model.  The fixed-IPI doorbell therefore needs a host interrupt
handler, a host IDT (the guest's IDTR is in the VMCB; the host IDTR is saved
by VMRUN), `STGI`/`STI`, and an EOI.  That is a real mechanism, not a
courtesy.

`STGI` here is on the **BSP doorbell path**, not on the AP park path.  The AP
park path in `SvmAp.c` still never executes `STGI`; this test does not change
that.

### What host-take does not solve

Host-take removes the spurious-vector bug for the IPI.  It does not remove the
problem of *other* interrupts sharing the INTR intercept.  The `0x60` exit
carries no vector, so a VMM that has armed INTR receives every maskable
interrupt, not just its own.  If a timer is pending with higher priority than
the doorbell, the host's acknowledge picks the timer, and the host must either
consume a guest interrupt (a lost tick, and for a level-triggered IOAPIC line
a stuck interrupt) or implement physical-interrupt virtualisation
(V_IRQ/V_TPR/V_INTR_MASKING and EOI interception).  The product has neither.
This is not a corner case on Windows: the sender is the BSP, and the window
between launch and the OS's AP bring-up is exactly when the kernel starts
taking interrupts.

---

## 3. The full chain in Bochs

`tools/icr-doorbell/doorbell.asm` is a 16-bit boot sector stage 2 (loaded at
`0x8000` by `tools/icr-readback/boot.asm`'s 16-sector loader).  CPU0 is the
BSP: native setup starts CPU1, then VMRUNs VMCB0 (32-bit PE=1, HLT + INTR
intercept, `RFLAGS.IF=1`).  The guest plays the OS: INIT the AP, wait (with
`STI`) for the doorbell handler's flag, write STARTUP `0x609`, run the
`delay_tsc` shape (`RDTSC`, `PAUSE`), then a later ICR write and HLT.  CPU1 is
the AP: SIPI `0x07` into a stub that VMRUNs VMCB1 (real mode at `0x9000`,
INIT + HLT intercepts); on INIT it sends the fixed IPI to APIC id 0, waits for
`VV`, sets `VM_CR.R_INIT`, points VMCB1 `CS.Base` at `VV<<12`, VMRUNs, and the
guest executes `mov ax,0xBEEF; hlt`.

Raw output with `-DPAUSE_ONLY` (only PAUSE armed by the doorbell handler; the
clean sequence the proposal describes):

```
ICR-DOORBELL start

ap in guest

VB  doorbell exit 0x60

DT  host took the IPI (host IDT, EOI)

P  armed PAUSE+RDTSC; pause exit 0x77

 X icr_capture=0x00000609  vv=0x00000009  exit_rip=0x0000A083

  ap_init_exit=0x00000063  bsp_doorbell_exit=0x00000060  bsp_pause_exit=0x00000077  bsp_rdtsc_exit=0x00000000  ap_hlt_exit=0x00000078

  doorbell_taken=0x00000001  ipi_sent=0x00000001  exits=0x00000002

  rax=0x0000BEEF  rip=0x00000003  csbase=0x00009000

  icr=0x00000609  vv=0x00000009

PASS - doorbell exit, ICR captured, AP launched at VV<<12

ICR-DOORBELL end
```

The exit sequence is:

| order | CPU | exit | meaning |
|---|---|---|---|
| 1 | AP (CPU1) | `0x63` | the OS's INIT, intercepted; the AP's host sends the doorbell |
| 2 | BSP (CPU0) | `0x60` | the fixed IPI, INTR intercept, host takes it (EOI) |
| 3 | BSP (CPU0) | `0x77` | PAUSE in the post-STARTUP `delay_tsc`; ICR read here |
| 4 | AP (CPU1) | `0x78` | the launched guest's HLT at `VV<<12` |

`exit_rip = 0x0000A083` is the `pause` instruction (the guest is copied to
`0xA000`; the PAUSE is at `0xA083`, two bytes `F3 90`).  The captured ICR is
`0x00000609`: delivery mode `110b` (STARTUP), vector `9`.  The AP's
`CS.Base = 0x9000`, `RAX = 0xBEEF`, `RIP = 3` after the guest executes.

The `STARTUP` the guest writes is *dropped* by the APIC because the AP is
halted inside its VMCB, not in architectural INIT state; the Bochs log says
`CPU 1 started up by APIC, but was not halted at that time`, then the AP's
host converts the pending INIT with `R_INIT`; the log's `SVM INIT Redirect to
#SX` is the launch.  That is the same Phase A disposition the earlier docs
proved.

With `-D` default (both PAUSE and RDTSC armed), the first clock exit is
RDTSC `0x6E`, because `delay_tsc` does `RDTSC` before `PAUSE`; the host
disarms only RDTSC and the next exit is the PAUSE `0x77`, capturing the same
value.  That is one extra exit, not a different answer:

```
R  rdtsc exit 0x6e first; RDTSC disarmed
P  armed PAUSE+RDTSC; pause exit 0x77
```

The ICR read is `0x00000609` at the PAUSE exit; the later `0x45` write is
after the delay and is never reached.

### The negative controls

All in the same model and the same source, with build-time defines:

* `-DNO_INTR`: no INTR intercept.  `VSPUR`; the guest takes the IPI.
* `-DNO_SWALLOW`: the `0x60` is taken and PAUSE is armed, but the host resumes
  with INTR cleared and the IPI pending.  `VB` then `NSPUR`.
* `-DILLEGAL_VEC`: the AP sends vector `0x0F`.  No `0x60`; the guest times out
  and HLTs; `exits=1` (the BSP's `0x78`).
* `-DNO_STI`: `RFLAGS.IF=0` in VMCB0 and no `STI` in the guest.  The fixed IPI
  stays pending; there is **no `0x60`**; the guest times out and HLTs.  This
  is the maskable-doorbell limitation, proved.
* `-DAP_ARMS`: the AP writes `VMCB0`'s INTR bit from its INIT handler and then
  rings.  `VSPUR`; the write is inert until the BSP's next VMRUN.

### The NMI variant

The same source with `-DNMI_DOORBELL`: the AP sends delivery mode 4 (NMI)
instead of the fixed vector, VMCB0 has the NMI intercept (bit 1) instead of
INTR, and the host's IDT has a gate at vector 2 whose handler just `IRET`s (no
EOI; an NMI does not enter the ISR).  With `-DNMI_DOORBELL -DNO_STI` (the
sender is *not* interruptible) the chain still passes:

```
NT  host took the IPI (host IDT, EOI)
R   rdtsc exit 0x6e first; RDTSC disarmed
P   armed PAUSE+RDTSC; pause exit 0x77
 X  icr_capture=0x00000609  vv=0x00000009
  ap_init_exit=0x00000063  bsp_doorbell_exit=0x00000061  bsp_pause_exit=0x00000077  ap_hlt_exit=0x00000078
  rax=0x0000BEEF  rip=0x00000003  csbase=0x00009000
PASS
```

`0x61` is Table C-1's `VMEXIT_NMI`; the NMI is held pending by the GIF
(Table 15-10) and taken in the host, not delivered to the guest.  (The
`doorbell exit 0x60` banner line is hard-coded; the measured code is the
`bsp_doorbell_exit` field, `0x61` here.)  This is the
important result of the exercise: a non-maskable doorbell **does** work on a
sender with `IF=0`, and it has no vector and no EOI to get wrong.  It also
scopes the "other interrupts" problem to NMIs instead of the whole timer
stream.  It is not ship-ready for the reasons in section 5.

---

## 4. Cost

**Exits per AP bring-up.**  In the `PAUSE_ONLY` chain, 4 exits total: the AP's
`0x63`, the doorbell `0x60`, the capture `0x77`, and the AP's `0x78`.  The
doorbell adds exactly **one** exit over the prior clockchain (which had
`0x63`, `0x77`, `0x78`).  With both PAUSE and RDTSC armed, 5 exits; the extra
`0x6E` is the `delay_tsc` prologue's RDTSC, avoidable by arming PAUSE only.
The host-take adds one host interrupt entry, the `EOI` MMIO write and an
`IRET`; that is small relative to the exit and was not separately measured.

**Silicon cost.**  The project's measured exit cost is **204.1 us** per exit
(`docs/V35_EXIT_PROFILE.md` §3, 20,000-exit storm, host wall time).  The
doorbell therefore costs about **0.204 ms** of host time per AP bring-up,
plus the host interrupt handler.

**The arm-at-launch figure that made the PAUSE intercept untenable.**  A
`delay_tsc` loop executes one PAUSE per ~19.5 ns (the prior measurement:
10,256 PAUSE in a 200 us window, 25,641 in 500 us).  The Windows pre-SIPI
stall is ~10 ms, so arming PAUSE at launch is:

```
10 ms / 19.5 ns                  = 512,820 PAUSE exits
512,820 x 204.1 us               = 104.7 s of host time per AP bring-up
```

Even the 200 us post-SIPI window alone is 10,256 exits = 2.09 s.  The
doorbell is **one** exit, about 0.204 ms â€” roughly 500,000x fewer exits than
the 10 ms arm-at-launch PAUSE storm.  That is the doorbell's whole
justification, and it is real.

**Wall time.**  Bochs is not a silicon timing model.  The chain runs in
**~10 us of emulated time** from the AP's INIT (log index 00590092120) to the
shutdown (log index 00590191397): `0x63` at 59.009 ms, the dropped STARTUP at
59.017 ms, the `#SX` launch at 59.0173 ms.  Host wall time for the collected
runs is 34-76 s depending on how long the guest/AP spins and on Bochs host
speed; it is not a cost measurement.  The portable numbers are the exit count
(4/5) and the 204.1 us/exit figure.

---

## 5. Verdict: not deterministic as proposed; the fallback stands

The doorbell works in the model, and the spurious-interrupt question is
settled in its favour.  It is still not a deterministic contract on this
target, for three reasons that are independent of each other:

1. **It cannot be armed when it is needed.**  VMRUN consumes the control
   area; a write from the AP's INIT handler to the BSP's VMCB is inert until
   the BSP's next VMRUN (`-DAP_ARMS`: `VSPUR`, no `0x60`).  The BSP's next
   VMRUN would have to be caused by the doorbell, whose intercept is the thing
   being armed.  The intercept must be armed at launch, so the armed window
   is the whole launch-to-AP-bringup interval, not the microseconds around
   the AP's INIT.

2. **The armed intercept is not selective.**  INTR is one bit for all
   physical maskable interrupts; `0x60` carries no vector.  In that whole
   interval the BSP's timer, device interrupts and IPIs all take `0x60`.
   Host-take avoids the spurious guest vector but either loses those guest
   interrupts or needs a full physical-interrupt virtualisation layer
   (`V_IRQ`/`V_TPR`/`V_INTR_MASKING`, EOI interception) that this product does
   not have.  That is a correctness problem of the same class as the spurious
   interrupt, just on the other side.

3. **It does not fire when the sender masks interrupts.**  `-DNO_STI`
   proves the fixed IPI is held pending when the guest's `IF=0`; no `0x60`,
   no arming, no capture.  Windows' AP bring-up is early kernel code; whether
   the BSP has `IF=1` across the `INIT`-to-`SIPI` window is not a documented
   contract and was not measured on Windows here.  A mechanism whose
   correctness depends on that is not deterministic.

The spurious-interrupt bug itself is solved: the host can take the IPI and
the guest never sees a vector (`DT`, `doorbell_taken=1`, no `SPUR`; the
counterfactuals `-DNO_INTR` and `-DNO_SWALLOW` both print `SPUR`).  That is
necessary but not sufficient.

The **NMI variant** is the strongest surviving candidate.  It is proved in
the model with `IF=0`, it has no vector and no EOI, and it cannot be consumed
by the timer stream.  But it too must be armed at launch (the same VMRUN
argument), so it intercepts *real* NMIs during the launch-to-doorbell window;
swallowing a machine-check NMI is a correctness bug, and forwarding an NMI to
the guest is implemented through `EVENTINJ` type 2 (`SVM_ICR_NMI.md`) but a
self-NMI after disarming is untested.  It needs a real-NMI policy and a
K8/K10 measurement before it can be called deterministic.  It is a follow-up,
not a shipping answer.

**Therefore the deterministic version of the proposed fixed-IPI/INTR doorbell
is closed.**  The x2APIC/MSRPM platform remains the deterministic source for
`VV`; the ICR clock/capture remains an opportunistic accelerator, exactly as
`docs/SVM_ICR_CLOCK.md` and `docs/SVM_ICR_READBACK.md` concluded.  The product
build, the refusal and the 16-patch Bochs series are untouched; this work adds
only a test under `tools/` and this document.

---

## 6. Proved vs inferred

| claim | state |
|---|---|
| APM defines `00Ch` bit 0 as INTR and `0x60` as `VMEXIT_INTR` | **proved by APM** Table B-1 p. 780, Table C-1 p. 801 |
| an intercepted INTR is held pending and can be taken in the VMM | **proved by APM** §15.13 p. 544; Table 15-10 p. 553 |
| KVM uses `INTERCEPT_INTR` and handles `SVM_EXIT_INTR` on the host | **proved by source** `svm.c:1169, 2287, 3485, 5120` |
| a fixed IPI from CPU1 causes `0x60` on CPU0 when the intercept is loaded | **proved in Bochs** (`chain-pause`, `chain-both`) |
| the host can take the IPI (STGI/STI, host IDT, EOI) and the guest never sees it | **proved in Bochs** (`DT`, `doorbell_taken=1`, no `SPUR`); host IDT/gate is test scaffolding, not product code |
| without host-take the guest receives the IPI | **proved in Bochs** (`-DNO_SWALLOW` -> `NSPUR`; `-DNO_INTR` -> `VSPUR`) |
| vectors 0-15 are illegal and do not ring the doorbell | **proved by APM** §16.4 p. 667, §16.6.3 p. 679; **model-measured** (`-DILLEGAL_VEC`: no `0x60`) |
| `0xFF` is not an ignorable vector | **inferred from APM** §16.4.7 p. 672 (spurious is the ack race, not a sendable ignore); not separately measured |
| the AP's write to the BSP's VMCB is inert until the BSP's next VMRUN | **proved in Bochs** (`-DAP_ARMS` -> `VSPUR`); **proved by APM** §15.5.1 (VMRUN reads the control bits) |
| the maskable doorbell does not fire with the sender at `IF=0` | **proved in Bochs** (`-DNO_STI`: no `0x60`, guest timeout) |
| the NMI doorbell (`0x61`) fires and is taken in the host with the sender at `IF=0` | **proved in Bochs** (`-DNMI_DOORBELL -DNO_STI` -> PASS) |
| the ICR retains the STARTUP `0x609` and the AP runs at `VV<<12` | **proved in Bochs** (`icr=0x00000609`, `csbase=0x00009000`, `rax=0xBEEF`) |
| the same intercepts and host-take work on a K8/K10 board | **not measured**; this is the model-only boundary |
| Windows runs the AP bring-up with `IF=1` and no competing maskable interrupt armed | **not proved**; it is the assumption that fails the determinism test |
| a real NMI in the launch-to-doorbell window can be forwarded to the guest | **not designed/tested** |

---

## 7. Reproduction

```powershell
$d = 'G:\icr-doorbell'
# NASM 3.02 from a copy
& $d\nasm\nasm.exe -f bin -o $d\img\doorbell.bin <repo>\tools\icr-doorbell\doorbell.asm
& $d\nasm\nasm.exe -f bin -o $d\img\boot.bin    <repo>\tools\icr-readback\boot.asm
# boot.bin at LBA 0, doorbell.bin at LBA 1, 1.44 MiB image; port_e9_hack=1,
# cpu: count=2, ips=1e9, model=turion64_tyler, BX_SUPPORT_SVM=1 Bochs.
```

The variants are the `-D` defines on `doorbell.asm`:
`PAUSE_ONLY`, `NO_INTR`, `NO_SWALLOW`, `ILLEGAL_VEC`, `NO_STI`, `AP_ARMS`,
`NMI_DOORBELL` (combinable, e.g. `NMI_DOORBELL,NO_STI`).  Evidence:
`docs/logs/icr-doorbell-*.txt` (stdout) and `docs/logs/icr-doorbell-bochs-timeline.txt`
(the model's IPI/INIT timeline).  Quit is Bochs port `0x8900`
("Shutdown"); output is port `0xE9`.

## 8. Model gotchas worth keeping

* **The stage-2 image now overlaps the AP's destination page.**  The test
  binary is ~4.3 KB loaded at `0x8000`, so it reaches `0x90xx`; `ap_guest`
  lives at `~0x8FF0` and is copied to `APGUEST = 0x9000`, and `os_guest`
  reaches into the same region while being copied to `0xA000`.  A forward
  `rep movsb` and a backward `rep movsb` are each safe for one relative
  position and corrupt the source for the other.  The fix is to stage each
  block through a scratch page (`0x6200`/`0x6500`) and then copy it down.
  This produced a real, reproducible failure (`0x80` VMRUN exit on the AP)
  that looked like an SVM bug; record it before the next test.
* **Host and guest IDTs must be different tables.**  If both point at the
  same vector table, host-take and guest-delivery are indistinguishable, and
  a negative control silently passes.  `HOSTIDT = 0x3000`,
  `GUESTIDT = 0x3400` here.
* **Bochs `0x8900` shutdown is `BX_FATAL`.**  It ends the process via the
  panic path (exit code 1) but the port-`0xE9` stdout and the log are
  complete; the runner treats "the last line was printed" as success.
* The VMCB segment `Attrib` word, the `prev_rip` PAUSE RIP and the
  `HSAVE_PA` behaviour are the same model caveats recorded in
  `docs/SVM_ICR_CLOCK.md` §9.

## History notes

* The doorbell work ran on branch base `task/icr-window-clock` `29992ed`
  (2026-12-10).
* `00590092120` and `00590191397` in the wall-time paragraph are Bochs log
  positions (line indexes), not commit hashes or CI run IDs.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 7dfb2b1 | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-12 | 7b01247 | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-11 | 2c28355 | docs: correct the eight stale claims AGENTS.md points a new agent at |
| 2026-12-11 | acebc51 | chore: strip the trailing blanks and doubled CRs the pushed-range gate rejects |
| 2026-12-10 | baf9db4 | svm: arm the ICR capture with an NMI doorbell and forward real NMIs once |
| 2026-12-10 | 7a9dbde | svm: the INTR doorbell rings, but cannot be armed at the AP's moment; the NMI variant survives |
| 2026-12-10 | 54042f3 | svm: the INTR doorbell rings, but cannot be armed at the AP's moment; the NMI variant survives |
