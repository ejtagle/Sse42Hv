# The NMI doorbell: arming the ICR capture, and forwarding real NMIs

**Outcome:** the NMI doorbell works and starts the AP at `VV << 12`, but it is
not deterministic on K8/K10: a real NMI coalescing with the doorbell in the
one-deep pending latch is indistinguishable from it.

One image carries both back-ends and the CPU gate selects one at runtime from
the CPUID vendor string.  Current status: [`docs/CAPABILITIES.md`](CAPABILITIES.md).

Scope: worktree `tmp/nmi-doorbell/repo` (branch `task/nmi-doorbell`, base
`task/icr-capture`, plus the `task/icr-doorbell` docs/test
cherry-picked), scratch `G:\nmi-doorbell`.  Two models, both the local patched
16-patch Bochs with `BX_SUPPORT_SVM=1`, `turion64_tyler`:

* standalone two-VMCB test: `G:\icr-readback\bochs-svm\bochs-svm.exe`, sha256
  `352FEFB52B46A97FA4D8307969A0A26F737519020804D35F607BBEA7833B8C61`,
  2 CPUs, `ips=1e9`;
* product rig: `G:\ap-bringup\bin\bochs-svm.exe`, sha256
  `298681C11698E7FF21D4D3F9675E63D2B4391B3C50883880EA0C3F0D0C9CF93B`,
  2 CPUs, `ips=4e8`, OVMF `OVMF-ci-launcher.fd` 4,194,304 B sha256
  `77EEC03B4F0F27C0512CE517D6D1D2260E7D1868DF2129466F22B70A4D4886B9`.

No K8/K10 board was used.  The product build, the refusal and the 16-patch
Bochs series were not touched.

**One-line answer.**  The NMI doorbell works: the `NMI` intercept is armed at
launch, the parked AP rings the sender from its INIT `#VMEXIT` with an xAPIC
NMI (`100b`), the sender takes the latched NMI in the host, classifies it with
a flag the AP sets before it rings, arms PAUSE+RDTSC, captures `VV` on the next
RDTSC exit, and starts the AP at `VV << 12` - in the product rig, parked AP ->
`0x63` -> `0x61` -> `0x6E` -> AP at `0x8F000` -> guest marker, with just **one**
added `#VMEXIT`.  A real NMI is forwarded through `EVENTINJ` type 2 after the
intercepted physical NMI has been taken in the host, so the guest sees it
exactly once (`guest_nmi_count=1`).  But the mechanism is **not deterministic
on this target**: a real NMI that coalesces with the doorbell NMI in the
one-deep hardware pending latch is indistinguishable from it, and the model
measures exactly that loss (`COALESCE`: one `0x61`, one host take, guest sees
**0**).  K8/K10 have no NMI virtualisation (`V_NMI`/`V_NMI_MASK`), so there is
no architectural source discriminator.  The deterministic route remains
x2APIC/MSRPM.

---

## 1. The intercept: vector 3, bit 1, exit `61h`

AMD APM Vol. 2 (24593 Rev. 3.46):

* **Table B-1, "VMCB Layout, Control Area", p. 780**: byte offset `00Ch`
  (intercept vector 3), **bit 1 = "Intercept NMI"** (bit 0 is INTR, bit 3 INIT,
  bit 14 RDTSC, bit 23 PAUSE).
* **Table C-1, "SVM Intercept Codes", p. 801**: **`61h` `VMEXIT_NMI` "Physical
  NMI"**.  The table's preamble says the exit code is the bit position in the
  intercept vector, so bit 1 gives `61h` by construction.
* **Section 15.13.2 "NMI Intercept", p. 544**: the intercept affects
  non-maskable interrupts.
* **Table 15-13 "NMI Handling in Different Operating Modes", p. 559**:
  `GIF=1, NMI intercept=1 -> #VMEXIT(NMI), NMI is still pending`; `GIF=0 ->
  held pending until GIF=1`.  **Section 15.21.9, p. 559**: "When intercepted,
  NMIs cause an exit from the guest and are held pending."
* **Table 15-10, p. 553**: while `GIF==0`, NMI is held pending until `GIF==1`.

Cross-check: Linux KVM sets `INTERCEPT_NMI` in `init_vmcb()` (`svm.c:1170`),
has `nmi_interception()` (`svm.c:2277`, returns to the vcpu loop), and takes
the pending physical NMI in the host after `stgi()` with the comment "Any
pending NMI will happen here" (`svm.c:4745`).  It injects the guest's copy
with `event_inj = SVM_EVTINJ_VALID | SVM_EVTINJ_TYPE_NMI` (`svm_inject_nmi`,
`svm.c:3932`).  That is the same inject-or-take split this document implements.

The intercept **must be armed at launch**: the APM says `VMRUN` reads the
control area (section 15.5.1, pp. 523-524), and the prior round proved
measured that an AP's write to the sender's VMCB is inert until the sender
re-enters (`docs/SVM_ICR_DOORBELL.md` §1, `-DAP_ARMS`).  The NMI is what
causes that re-entry, so it cannot be the thing armed by that re-entry.  It
then stays armed for the guest's whole life: the capture window is the
PAUSE/RDTSC part (`SvmApIcrDisarm()` clears only those), and the NMI intercept
is never dropped.

**Why the intercept is never dropped** is a measured counterfactual, not a
preference.  Drop `SVM_INTERCEPT_NMI` once every parked AP carries a `VV`
(`SvmApVvDoorbellDisarm()`, on the theory that the doorbell has no work left)
and the WinPE AMD-V cell hits the race: the capture
resolves on the first ring while the AP is still ringing during the BSP's scan,
the pending NMI sits latched at the sender, the `[AP-VV-DB] drop` clears the
guard, and the guest takes that NMI as a hardware one - Windows bugchecks
`NMI_HARDWARE_FAILURE` (0x80) just before the console.  With the intercept left
armed - `SvmApVvDoorbellSettle()` only reports the resolved mask
(`[AP-VV-DB] keep resolved=...`) and `SvmApHandleNmi()` consumes every
in-flight/later ring by its `DoorbellSeq != DoorbellAck` flag - a real NMI is
still forwarded exactly once through the host-take + EVENTINJ path, which is
also how KVM runs (`INTERCEPT_NMI` left set in `init_vmcb()`).

## 2. The AP rings the sender from its INIT handler

`hw/svm/SvmApPark.nasm`, on `#VMEXIT(INIT 0x63)`, after publishing `InitSeen`
and `EFER.SVME`, and only when the sender's status page says the doorbell is
enabled:

```
    mov eax, [ebp + 0x6C]           ; DoorbellEnable (the sender's host gate is up)
    test eax, eax
    jz .no_doorbell
    mov dword [0xFEE000F0], 0x000001FF   ; SVR: this AP's xAPIC enabled
    mov dword [0xFEE00080], 0            ; TPR 0
    mov eax, [ebp + 0x54]           ; DoorbellSeq
    inc eax
    mov [ebp + 0x54], eax           ; the flag is set BEFORE the ring
    mfence
    mov edi, [ebp + 0x50]           ; BspApicId (8-bit xAPIC destination)
    shl edi, 24
    mov [0xFEE00310], edi           ; ICR high: destination
    mov dword [0xFEE00300], 0x00000400   ; ICR low: message type 100b = NMI
```

Why this is legal from the AP's INIT host context:

* The AP is in **host mode** (the SIPI stub's 32-bit protected mode, paging
  off), so `0xFEE00300`/`0xFEE00310` are the physical xAPIC page.  The write
  is a plain memory store, not an interceptable instruction or an event take.
* `GIF=0` on the AP and `RFLAGS.IF=0` do not gate **sending**.  `GIF` gates
  taking events (APM Table 15-10), not issuing an IPI.  The xAPIC ICR itself
  is the architectural sender: **APM §16.5 "Interprocessor Interrupts
  (IPI)", p. 674**: "`100b` = NMI - The IPI delivers a non-maskable interrupt
  to the target local APIC specified in the Destination field.  The Vector
  field is ignored."  NMI is not maskable by `RFLAGS.IF` (APM §8.2.3, p. 251:
  "NMI cannot be masked").
* `mfence` orders the flag store before the ICR store, so a sender that takes
  the `#VMEXIT(0x61)` sees the flag.

Measured, not inferred: the standalone test runs with `VMCB0.RFLAGS = 0x2`
(`IF=0`), the AP never executes `STI`/`STGI`, and the chain passes; the
BSP's `#VMEXIT(0x61)` and the capture are in
`docs/logs/icr-nmi-standalone-main.txt`.  This is the difference from the
INTR doorbell, which the prior round measured as *not firing at all* with the
sender's `IF=0` (`docs/SVM_ICR_DOORBELL.md` §3, `-DNO_STI`).

## 3. Ours vs a real NMI: the flag, the host-take, `EVENTINJ`

### The protocol

The AP's status record (`SVM_AP_PARK_STATUS`, pinned offsets) carries:

| offset | field | writer |
|---:|---|---|
| `0x50` | `BspApicId` | sender (park path) |
| `0x54` | `DoorbellSeq` | AP: incremented **before** the ICR write |
| `0x58` | `DoorbellAck` | sender's host: set to `Seq` when it consumes the ring |
| `0x5C` | `DoorbellTakes` | sender's host: host NMI entries observed on that exit |
| `0x60` | `NmiExits` | sender's host: `#VMEXIT(0x61)` count |
| `0x64` | `RealForwarded` | sender's host: real NMIs injected into the guest |
| `0x68` | `GuestNmiCount` | guest's NMI handler (rig only) |
| `0x6C` | `DoorbellEnable` | sender: mirrors the live launch VMCB's NMI bit |

On `#VMEXIT(0x61)` (`SvmApHandleNmi`, `hw/svm/SvmAp.c`):

1. **Take every pending NMI in the host.**  With `GIF=0` the intercepted NMI
   is still latched (Table 15-13).  `SvmHostTakePendingNmi()` masks `IF`, sets
   `GIF` (`STGI`), lets the host IDT vector 2 gate count the entry and `IRET`,
   then clears `GIF` (`CLGI`) and restores `IF`.  The gate is a 4 KiB IDT built
   before the launch `VMRUN`; every other vector points at the fail-closed
   halt.  This step is what makes "not delivered twice" true: the physical NMI
   is consumed here.
2. **Classify with the flag.**  An outstanding `DoorbellSeq != DoorbellAck`
   is ours: consume exactly one (write `Ack=Seq`), arm PAUSE+RDTSC, and forward
   one extra NMI if the same take also held a real edge.  No outstanding
   sequence is real: forward it.  `EVENTINJ` carries one event per `VMRUN`, so
   if a single host-take drains more than one real NMI only one is forwarded;
   safe multi-injection needs KVM's IRET-intercept NMI-blocking tracking,
   which this backend does not have.  That is a second, narrower delivery gap
   beyond the coalescing race.
3. **Forward a real NMI through `VMCB.EVENTINJ` type 2.**  APM Vol. 2
   Figure 15-5 and Table 15-11 (p. 555): `V` is bit 31, `TYPE` bits 10:8, and
   **type 2 is NMI with the VECTOR field ignored**.  The dispatcher sets
   `SVM_EVENTINJ_VALID | SVM_EVENTINJ_TYPE_NMI` after the host-take and
   `VMRUN`s; that is the guest's single copy.

This is the KVM shape (host-take, then `svm_inject_nmi`).  `EVENTINJ` has no
NMI-specific field, but type 2 is exactly the architectural NMI injection.

### The negative control that proves the host-take is load-bearing

`tools/nmi-doorbell/nmi.asm` with `-DDIRECT_FORWARD` injects the NMI and
clears the intercept **without** taking the latched physical one.  The guest
runs its NMI handler **twice** (`guest_nmi_count=0x2`,
`docs/logs/icr-nmi-standalone-direct-forward.txt`).  The main path takes the
physical NMI in the host and the guest runs exactly once.  So: one copy, not
two, and the copy is delivered.

`-DNO_FORWARD` takes the real NMI in the host but does not inject it: the
guest count is 0.  That is the control for "the inject is what delivers it".

### The race, settled as far as the architecture allows

The flag is written **before** the ring, which gives three measured cases:

| run | what happens | measured |
|---|---|---|
| `NO_REAL_NMI` | no real NMI | `guest_nmi_count=0`; no second `0x61` |
| `REAL_FIRST` | a real NMI arrives before the doorbell's | `guest_nmi_count=1`, `real_forwarded=1`, two `0x61`s |
| `COALESCE` | a real NMI arrives while the doorbell NMI is already latched | **one `0x61`, `host_nmi_takes=1`, `guest_nmi_count=0`** |

In `REAL_FIRST` the guest sees exactly one NMI: if the real edge produced its
own exit it is forwarded and the doorbell is consumed afterwards; if both were
pending when the sender ran, the sender consumes one and forwards one.  The
guest's observable count is preserved.

In `COALESCE` the hardware has only **one** pending NMI latch.  A real NMI and
the doorbell NMI arriving before the sender runs are the same bit; the
`#VMEXIT(0x61)` carries no source information (Table C-1: "Physical NMI"; no
EXITINFO field, unlike `62h` SMI).  The sender sees one exit, one host take,
and - because the AP's flag is outstanding - consumes it as the doorbell.  The
real NMI is lost.  Bochs models the latch as a single `BX_EVENT_NMI` bit
(`cpu/event.cc`, `signal_event`/`clear_event`), which is the architectural
one-deep behaviour, so this is not a model artefact in kind; only the timing
window differs from silicon.

**What the guest sees and why it is correct - and where it is not.**  In all
cases except coalescing, the guest sees exactly one NMI per real NMI (or none
when there is none), which is the correct observable: NMI carries no payload,
so a count-preserving swap is not distinguishable to the handler.  In the
coalescing case the guest sees one fewer: a real NMI was swallowed.  There is
no architectural way to tell the two edges apart on K8/K10: the CPU has no NMI
source register, and NMI virtualisation (`V_NMI_PENDING`/`V_NMI_MASK`,
APM §15.21.10, CPUID `Fn8000_000A_EDX[VNMI]`) does not exist on these parts.
The flag narrows the window to "the real edge is latched before the sender
runs", but cannot close it.  A VMM that must never lose a real NMI cannot use
this doorbell as a deterministic contract.

## 4. The full chain in Bochs

### 4.1 Standalone two-VMCB test (`tools/nmi-doorbell/nmi.asm`)

CPU0 is the BSP/sender guest (32-bit PE=1, HLT + NMI intercepts, `IF=0`); CPU1
is the AP (real-mode VMCB, INIT+HLT); on INIT the AP's host writes the flag,
rings, waits for the ack, sends one REAL NMI, waits for VV, sets
`VM_CR.R_INIT`, points `CS.Base` at `VV<<12` and `VMRUN`s.  The BSP host takes
the NMI(s), classifies, arms, forwards the real one; the first clock exit
reads the sender's ICR.  `docs/logs/icr-nmi-standalone-main.txt`:

```
NMI-DOORBELL start
ap in guest
VhT00000001A armed PAUSE+RDTSC
hT00000001 real NMI
FNC clock exit, ICR sampled
  icr=0x0100068F  vv=0x0000008F  rip=0x0000A07F
  ap_init_exit=0x00000063  bsp_nmi_exit1=0x00000061  bsp_nmi_exit2=0x00000061
  bsp_capture_exit=0x0000006E  ap_hlt_exit=0x00000078
  host_nmi_takes=0x00000002  guest_nmi_count=0x00000001
  real_forwarded=0x00000001  nmi_exits=0x00000002  exits=0x00000003
  icr=0x0100068F  vv=0x0000008F  csbase=0x0008F000  rax=0x0000BEEF  rip=0x0000000D
  ap_marker=0x000000A5
PASS - NMI doorbell chain: ICR captured, AP at VV<<12
```

The order is the answer:

| order | CPU | exit | meaning |
|---|---|---|---|
| 1 | AP | `0x63` | the sender's INIT, intercepted on the AP |
| 2 | BSP | `0x61` | the AP's NMI doorbell; host-take 1, flag outstanding, arm |
| 3 | BSP | `0x61` | a REAL NMI; host-take 1, flag clear, forward via EVENTINJ |
| 4 | BSP | `0x6E` | RDTSC in the post-STARTUP loop; ICR = `0x0100068F`, VV=0x8F |
| 5 | AP | `0x78` | the started guest's HLT at `VV<<12` |

The guest's NMI handler ran once (`guest_nmi_count=1`).  `icr=0x0100068F` is
delivery mode `110b` (STARTUP), vector `0x8F`, destination APIC ID 1;
`csbase=0x8F000` is `VV<<12`; `rax=0xBEEF` and the AP marker at `0x8F800` are
the payload's own record.

### 4.2 Product rig, two CPUs

Firmware `out/rig/OVMF-ci-launcher.fd` (`-Variant launcher -SvmLaunch`), built
from this tree; driver run on CPU0, one parked AP.  `COM2`
(`docs/logs/icr-nmi-product-com2.txt`):

```
[AP-EBS]
HP[AP-OK][AP-INIT-INTERCEPT-ARMED][AP-PARKED][AP-RET] ... launch exits=2081 ...
I
[AP-ICR-ARM] via NMI doorbell
[AP-ICR-NMI] doorbell takes=0x00000001
 doorbell=0x00000001
 real=0x00000000
SX
[AP-ICR-CAPTURE] icr=0x0100068F
 vv=0x0000008F
 exit=0x0000006E
 rip=0x3ED6E915
[AP-START] vv=0x0000008F
 exit=0x00000078
 rax=0x0000BEEF
 rip=0x0000000D
 csbase=0x0008F000
```

`COM1` (`docs/logs/icr-nmi-product-com1.txt`):

```
CI-LAUNCHER: ReadyToBoot - draining the notification queue, then handing off
CI-LAUNCHER: ReadyToBoot - calling ExitBootServices (this triggers VMLAUNCH)
MpInitChangeApLoopCallback() done!
CI-LAUNCHER: ExitBootServices returned
...
CI-LAUNCHER: AP proof PASS - guest sees 1 CPU ...
CI-LAUNCHER: AP-start test: parked APIC ID 1, vector 0x8F, target 0x0008F000
CI-LAUNCHER: AP-start PASS - the captured VV started the parked AP at VV << 12
             and its guest wrote the marker
CI-LAUNCHER: guest workload done - halting
```

The exit sequence is `AP 0x63 -> BSP 0x61 -> BSP 0x6E -> AP 0x78`: the AP's
INIT, the doorbell, the capture, the started guest's HLT.  The launcher's
pre-SIPI stall was changed to a clock-free spin (`CiDelaySpin`) so that the
doorbell's arm does not meet an RDTSC/PAUSE exit before the STARTUP exists;
that is what makes the first clock exit after the arm the post-STARTUP RDTSC.
`Bochs` logged exactly **one** "Deliver NMI" in the whole run (`APIC0`), i.e.
no other NMI was involved.

The product integration found and fixed two real defects:

* `SvmApVerifyLaunchInvariant()` runs in the relocated copy before the park,
  but the copy's `mSvmApStagedMask` / `gSvmVcpu[Cpu].Data` were never published
  after `SvmApPrepareLaunch()`: the first run refused the launch with
  "machine CPU1 was never pre-staged" (`Security Violation`).  The arm-time
  sync now publishes the staged/parked masks and the whole `gSvmVcpu` array;
  the invariant passes and the later park re-syncs the same fields.
* The dispatcher's opportunistic `SvmApIcrMaybeArm()` runs on **every** exit,
  including `0x61`, so the first doorbell run armed twice and logged "via
  sender exit" before "via doorbell".  The opportunistic arm now skips
  `SVM_EXIT_NMI` and `SvmApIcrArmNow()` is idempotent (a second trigger cannot
  restart the TSC/poll window).  The product log now shows a single
  `[AP-ICR-ARM] via NMI doorbell`.

## 5. Cost

**Exits added per AP bring-up.**  The doorbell adds exactly **one**
`#VMEXIT(0x61)` to the chain.  The product run is 4 exits in the AP bring-up
window: AP `0x63`, BSP `0x61`, BSP `0x6E`, AP `0x78` (the clock-only capture
had `0x63`, `0x6E`, `0x78` = 3).  The host also enters its vector-2 gate once
per taken NMI (one `STGI`/`CLGI` pair and an `IRET`), which is small relative
to the exit.

**Wall time.**  The full 2-CPU product run (OVMF boot, driver KAT/M1/M2/M3,
EBS launch, park, AP INIT -> doorbell -> capture -> start, launcher marker)
completed in **47.6 s** (`markerSeen=True`; the armed-capture round was
55.8 s).  It did not regress: the launcher's 10 ms RDTSC/PAUSE pre-SIPI stall
was replaced by a clock-free spin, which removed the I/O/clock exits that the
old arming marker produced.  The standalone tests take ~30-42 s of wall time,
dominated by the emulator's fixed test delays; they are not a cost measure.

**Model instruction cost.**  The project's measured exit cost remains
204.1 us per exit (`docs/V35_EXIT_PROFILE.md` §3); one extra exit is ~0.204 ms
of host time per AP bring-up, plus the host-take handler.

**Profiles.**  Every profile builds the one image with the AMD-V back-end
compiled in unconditionally; it contains **exactly 8** SVM instructions
(three `vmrun`, plus
`vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi`) and the VT-x instructions
(`docs/CAPABILITIES.md`).  `-SvmSelftest` changes which tests run, not which
back-end is built.

## 6. Proved vs inferred, model vs silicon

| claim | state |
|---|---|
| `NMI` is vector 3 bit 1, exit `61h` | **proved by APM** Table B-1 p. 780, Table C-1 p. 801 |
| an intercepted NMI is held pending and can be taken in the host with `STGI` | **proved by APM** Table 15-10 p. 553, Table 15-13 p. 559, §15.21.9 p. 559; **model-measured** (`host_nmi_takes` > 0, guest count 0 for ours) |
| `EVENTINJ` type 2 injects an NMI, vector ignored | **proved by APM** Figure 15-5, Table 15-11 p. 555; **model-measured** (guest NMI handler runs) |
| KVM uses `INTERCEPT_NMI`, host-takes, then injects | **proved by source** `svm.c:1170, 2277, 3932, 4745` |
| the AP can ring from host mode with `GIF=0`/`IF=0` | **proved by APM** §16.5 p. 674 (ICR `100b` is an IPI; GIF/IF gate taking, not sending); **model-measured** with `VMCB0.RFLAGS=0x2` |
| the sender distinguishes ours from real with the pre-ring flag | **model-measured** (`REAL_FIRST`: real forwarded once, doorbell consumed) |
| a real NMI is forwarded exactly once, not twice | **model-measured** (`guest_nmi_count=1`; `DIRECT_FORWARD` without host-take gives 2) |
| a real NMI coalescing with the doorbell is lost | **model-measured** (`COALESCE`: one `0x61`, one take, guest 0); architectural one-deep latch |
| an armed NMI intercept catches real NMIs during the window | **proved by APM** §15.13.2/Table 15-13; **model-measured** (`NO_REAL_NMI` vs `REAL_FIRST`) |
| the product chain reaches `VV<<12` and the guest marker | **proved in Bochs** (COM1 AP-start PASS, COM2 capture + `[AP-START]`, marker `0xA5`) |
| the same works on a K8/K10 board | **not measured**; model-only |
| the coalescing window can be removed on K8/K10 | **disproved**: no NMI source field, no `V_NMI` virtualization on these parts |
| the first product run's invariant refusal is fixed by the copy sync | **proved in Bochs** (next run reaches the chain) |

What a K8/K10 board must confirm: (a) the AP's ICR NMI store from host mode
with `GIF=0` is accepted; (b) `STGI` releases the latched intercepted NMI to
the host gate as modelled; (c) `EVENTINJ` type 2 reaches the guest IDT[2]
exactly once and does not also deliver the latched physical NMI; (d) the
one-deep latch and its timing window (the model shows the loss exists; silicon
decides how often).

**"Bochs permits it" vs "silicon does it".**  The model is the only execution
evidence for the host gate, the `STGI` take and the `EVENTINJ` forwarding.
The APM supports each step, and KVM does the same shape, but none of it was
measured on a K8/K10.  The coalescing loss, by contrast, is an architectural
consequence of a one-deep NMI latch, not a Bochs convenience: Bochs stores it
as one bit for the same reason the CPU has one pending bit.

## 7. Verdict

The NMI doorbell solves the problem the INTR doorbell could not: it gives the
sender the exit its latched VMCB needs, at the AP's moment, with the sender at
`IF=0`, and it forwards a genuine NMI to the guest through the architectural
`EVENTINJ` type 2 after the host has consumed the physical edge.  The entire
chain - parked AP, INIT, NMI, `0x61`, arm, `0x6E`, `VV`, AP at `VV<<12`,
marker - is proved in Bochs on two CPUs, and the product rig reaches it.

It is **not deterministic**, and this is not softened: a real NMI that
coalesces with the doorbell NMI in the one-deep pending latch is lost and
cannot be distinguished on K8/K10, which have no NMI virtualisation or NMI
source identifier.  The flag makes the normal cases correct (no NMI, real
before the doorbell, real after the doorbell) and the host-take makes the
forward single-delivery, but the coalescing case is a correctness hole the
architecture does not let a VMM close.

The ICR clock/capture therefore remains what `docs/SVM_ICR_CLOCK.md` and
`docs/SVM_ICR_CAPTURE.md` called it: an opportunistic accelerator.  The
**deterministic** source for `VV` remains the x2APIC/MSRPM platform.

## 8. Reproduction

```powershell
# standalone two-VMCB test (Bochs-SVM, 2 CPUs, ips=1e9)
.\tools\nmi-doorbell\run.ps1 -Name main
.\tools\nmi-doorbell\run.ps1 -Name real-first -Defines REAL_FIRST
.\tools\nmi-doorbell\run.ps1 -Name coalesce   -Defines COALESCE
.\tools\nmi-doorbell\run.ps1 -Name direct-forward -Defines DIRECT_FORWARD

# product rig: profiles, OVMF launcher, 2-CPU run
.\.github\scripts\build-profiles.ps1 -EdkRoot <edk2> -RepoRoot . `
    -OutDir out\prod -Profiles prod
.\.github\scripts\build-profiles.ps1 -EdkRoot <edk2> -RepoRoot . `
    -OutDir out\launch -Profiles prod -SvmLaunch
.\.github\scripts\prepare-ovmf.ps1 -EdkRoot <edk2> -RepoRoot . `
    -OutDir out\rig -Variant launcher -SvmLaunch
.\tools\nmi-doorbell\run-product.ps1 -OutDir G:\nmi-doorbell\run-prod
```

The AP park stub is regenerated from source with NASM 3.02 from a copy:

```powershell
python hw\svm\gen_ap_park_blob.py --nasm <copy>\nasm.exe `
    --source hw\svm\SvmApPark.nasm --out hw\svm\SvmApParkBlob.h
```

## 9. Model and integration gotchas worth keeping

* **The launch invariant runs in the relocated copy before the park.**  Every
  scalar the copy's invariant reads (`mSvmApStagedMask`, `mSvmApParkedMask`,
  `mSvmApPrepared`, and `gSvmVcpu[Cpu].Data` through `SvmApStatus()`) must be
  published in `SvmArmDeferredLaunch` right after `SvmApPrepareLaunch`, not
  only from `SvmApParkAfterEbs` (which runs after the launch).  The first
  product run failed exactly there.
* **The opportunistic arm runs on every exit, including `0x61`.**  Exclude
  the NMI exit from it, and make the arm idempotent, or the doorbell logs
  "armed via sender exit" on its own exit and restarts the TSC window.
* **Do not leave a clock instruction in the pre-SIPI stall in the rig.**  Once
  the doorbell arms PAUSE+RDTSC, a `pause`/`rdtsc` stall becomes an exit storm
  (or a pre-STARTUP capture miss that narrows RDTSC away).  `CiDelaySpin`
  executes neither.
* **The host gate is a 4 KiB IDT copy, not the caller's IDT.**  It is installed
  before the launch `VMRUN`; every vector except 2 halts.  The `IF` window
  around `STGI` is forced to 0 so only the NMI can be delivered.
* **Bochs clears `EVENTINJ.VALID` on `#VMEXIT`** (`svm.cc`, `Svm_Vmexit`), but
  the driver still clears the field explicitly at the top of every exit: a
  stale injection must never ride a later `VMRUN`.
* **The NMI latch is one bit.**  `COALESCE` is a real architectural case, not
  a test bug; the run above reproduces it deterministically in the model.

## History notes

* The NMI work ran on branch `task/nmi-doorbell`, based on `task/icr-capture`
  `48084e0` with the `task/icr-doorbell` `54042f3` docs/test cherry-picked
  (2026-12-10).
* WinPE AMD-V run **50348414996** (2026-12-18, commit `0bd941f`) hit the race:
  the capture resolved on the first ring while the AP was still ringing, the
  pending NMI sat latched, and dropping the intercept delivered it as
  `NMI_HARDWARE_FAILURE` (0x80).

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-18 | bf7baf8 | docs: the four-cell S3 matrix is green on 8c1df88; record the two AMD-V fixes |
| 2026-12-12 | 7dfb2b1 | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-12 | 7b01247 | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-10 | 88e0463 | docs: correct the Table C-1 page citation and the standalone wall range |
| 2026-12-10 | baf9db4 | svm: arm the ICR capture with an NMI doorbell and forward real NMIs once |
