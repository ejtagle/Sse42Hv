# The SIPI vector from a DR7 data breakpoint on the ICR

> **Outcome.** The DR7 route is dead: the breakpoint compares the guest's linear
> address, so it can never see a production OS's ICR store (§1.1, §2.3).  The
> live triggers are the NMI doorbell and the one-CPU pin; the full VV cascade
> is in [`docs/SVM_AP_CASCADE.md`](SVM_AP_CASCADE.md).

Rig: worktree `tmp/dr7-icr/repo` (branch `task/dr7-icr`, from the
`task/icr-capture` tree), scratch `G:\dr7-icr`.  Everything below is a
local patched Bochs 3.1.devel (`BX_SUPPORT_SVM=1`, `BX_X86_DEBUGGER=1`),
`turion64_tyler`, 2 CPUs, `ips=1e9`; no K8/K10 board was used.

**One-line answer.**  A guest `DR7` data breakpoint **is honoured under SVM**
(the APM says so and the model fires it), and it fires as a **trap at the
ICR write**: `#VMEXIT(0x041)`, `DR6.B3=1`, the ICR already holds the STARTUP,
`VV=0x8F`, and the parked AP is then started at `0x8F000` via the proved
`R_INIT -> #SX` path.  **But the breakpoint compares the guest's virtual
(linear) address, not the physical address.**  `DR3 = 0xFEE00300` therefore
fires only if the guest reaches the ICR with linear address `0xFEE00300`.
A paged OS maps the LAPIC at a kernel virtual address (Linux:
`APIC_BASE = fix_to_virt(FIX_APIC_BASE)`), so its STARTUP store is at a
different linear address and the breakpoint never fires.  The model proves
both halves in one run: the identical physical ICR write traps through the
identity mapping and does **not** trap through a `0x40000000 -> 0xFEE00000`
alias.  The DR7 trigger is therefore real but cannot see a production OS's
SIPI.  With x2APIC/MSRPM unavailable on this target, the surviving trigger is
the NMI doorbell (already proved in the model, with a real-NMI policy still
unsolved) and the final fallback remains the one-CPU pin.

---

## 1. The architecture, cited

APM = *AMD64 Architecture Programmer's Manual, Volume 2: System Programming*,
publication 24593, Rev. 3.46, October 2026 (the copy used here is
`G:\apm\apm.txt`, extracted from the 3.46 PDF).

### 1.1 `DR7`, and what a data breakpoint compares

| claim | citation |
|---|---|
| `DR7` fields: `L3-L0` = bits 6, 4, 2, 0; `G3-G0` = bits 7, 5, 3, 1; `R/W3-R/W0` = bits 29:28, 25:24, 21:20, 17:16; `LEN3-LEN0` = bits 31:30, 27:26, 23:22, 19:18; `GD` = bit 13; bit 10 must be 1; upper 32 bits MBZ. | APM §13.1.1.4 and Figure 13-3, pp. 396-399 |
| `R/Wn = 01b` means "only on data write"; `LENn = 11b` means a 4-byte range, aligned on a dword boundary; the range is `DRn & ~3` .. `DRn | 3`. | APM §13.1.1.4, p. 398; §13.1.2, pp. 404-405 |
| `R/Wn = 00b` with `LENn != 00b` is undefined. | APM §13.1.1.4, p. 399 |
| `DR0-DR3` hold the **virtual (linear) address** of the breakpoint. | APM §13.1.1.1, p. 393: "Software can load a virtual (linear) address into any of the four registers"; §13.1.2, p. 404: "The values loaded into these registers represent the breakpoint-location virtual address"; §13.1.3.2, p. 408: "loading a breakpoint-address register (DRn) with the desired data virtual-address" |
| A data breakpoint is a **trap**: it occurs **after** the data-access instruction, `DR6.Bn` is set, and the saved `RIP` points at the following instruction. | APM §13.1.3.2, p. 408; §13.1.3, pp. 405-406; §15.7.1, p. 531 |
| `#DB` is exception vector 1. | APM §13.1.3, p. 406; §15.12.2, p. 542 |

The AMD PPR for family 17h uses the same wording in a register description:
"mask for **DR linear address** data breakpoint DR3"
([55803, p. 43](https://www.amd.com/content/dam/amd/en/documents/processor-tech-docs/programmer-references/55803-ppr-family-17h-model-31h-b0-processors.pdf)).

### 1.2 The SVM intercepts

| claim | citation |
|---|---|
| `004h` (vector 1) bits 15:0 = "Intercept reads of DR0-15, respectively"; bits 31:16 = "Intercept writes of DR0-15, respectively". | APM Table B-1, p. 780 |
| `008h` (vector 2) bits 31:0 = "Intercept exception vectors 0-31, respectively" (bit 1 = `#DB`). | APM Table B-1, p. 780 |
| Table C-1: `20h-2Fh` = `VMEXIT_DR[0-15]_READ`; `30h-3Fh` = `VMEXIT_DR[0-15]_WRITE`; `40h-5Fh` = `VMEXIT_EXCP[0-31]`. The exit code equals the bit position of the corresponding flag in the intercept vector. | APM Appendix C, p. 801 |
| Consequently `DR7` read = `0x027`, `DR7` write = `0x037`, `DR0-DR3` write = `0x030-0x033`, and `#DB` = `0x040 + 1 = 0x041`. | derived from Table B-1 and Table C-1 |
| `DR6` and `DR7` are guest state: guest-state offsets `160h` and `168h` in the state-save area, i.e. VMCB offsets `560h`/`568h`. There are **no `DR0-DR3` fields** in the VMCB. | APM Table B-2, pp. 786-788 |
| VMRUN loads the guest's `DR6`/`DR7` ("the guest's breakpoint state"); `#VMEXIT` disables all breakpoints in the host `DR7`. | APM §15.5.1, p. 525; §15.7 saved-host-state list, p. 530 |
| Intercept operation checks "instruction breakpoints for the current instruction and pending data breakpoint traps from the previous instruction" **before** instruction intercepts. | APM §15.7, p. 530 |
| A guest instruction that triggers a data breakpoint `#DB` trap which is intercepted leaves the guest state **after** the instruction: saved `CS:rIP` points to the following instruction, and the saved `DR6`/`DR7` reflect the match. `EXITINFO1/2` are undefined; the intercept differs from a fault-type `#DB`. | APM §15.7.1 example, pp. 530-531; §15.12.2, p. 542 |

### 1.3 Cross-checks

* **KVM** uses exactly this encoding.  `dr_interception()` decodes
  `exit_code - SVM_EXIT_READ_DR0`; `>= 16` is a write
  (`arch/x86/kvm/svm/svm.c`, local artifact lines 2753-2781).  The DR exit
  codes are contiguous from `SVM_EXIT_READ_DR0`, which is the APM's
  `20h-3Fh` numbering.  KVM writes the guest `DR7` into the VMCB
  (`svm_set_dr7`) and leaves `DR0-DR3` as host registers; its guest-debug
  ABI stores guest **virtual** addresses in `DR0-DR3`.
* **Bochs** corroborates both halves: `cpu/access.cc` calls
  `hwbreakpoint_match(laddr, len, rw)` with the **linear** address;
  `cpu/svm.cc` loads `dr7.set32(guest.dr7 | 0x400)` and saves `DR6`/`DR7`,
  and does not touch `DR0-DR3`; `cpu/crregs.cc:hwdebug_compare()` matches
  `dr[n] & ~alignment_mask[LENn]` against that linear address.
* **Bochs is not a complete enumeration.**  Its `SVM_VMEXIT_DR*` codes are
  absent from `cpu/svm.h` and its `dr_rd_ctrl`/`dr_wr_ctrl` VMCB fields are
  read but not used by the `MOV DRn` path, so the model **cannot** test the
  guest-visible `MOV DR7` interception.  The APM (Table B-1/C-1) and KVM are
  authoritative there; the model's omission proves nothing.

**Conclusion of §1.**  All four statements in the task's premise are true:
`DR7`/`DR6` are VMCB guest state; vector 1 is interceptable at `008h` and
exits as `0x041`; `DR` reads/writes are interceptable at `004h` with exit
codes `20h-3Fh`; and a data breakpoint **does** fire in guest mode under SVM.
The premise that does **not** survive is the address domain: the trap matches
the guest's linear address, not the physical ICR address.

---

## 2. The chain in Bochs (2 CPUs)

### 2.1 The rig

`tools/dr7-icr/dr7chain.asm` (16-bit boot stage 2, `ORG 0x8000`, loaded from
LBA 1 by `tools/dr7-icr/boot.asm`; Bochs port `0xE9`, shutdown port `0x8900`):

* CPU0 is "the OS": a 32-bit protected-mode SVM guest in VMCB0, **paged**
  (`CR0=0x80000011`, `CR3=0x20000`, `CR4.PSE=0x10`).  Its page directory
  maps `0-4 MiB` identity and `0xFEC00000-0xFEFFFFFF` identity with 4 MiB
  pages (so the LAPIC is at linear `0xFEE00300`), and maps
  `0x40000000 -> 0xFEE00000` with a 4 KiB page (the alias control).
  VMCB0 intercepts HLT and exception vector 1 (`008h = 0x00000002`); its
  `DR7` (`560h`) is `0xD0000440` = `L3 | R/W3=01b | LEN3=11b | bit 10`;
  the host writes `DR3 = 0xFEE00300` with `MOV DR3` before `VMRUN`.
* CPU1 is the AP: an INIT-SIPI-SIPI to vector `0x07` enters a stub that
  `VMRUN`s a real-mode VMCB1 at `0x8F000` with the INIT intercept armed
  (`00Ch` bit 3).  On `#VMEXIT(INIT 0x63)` the stub sets `INIT_FLAG`, waits
  for `VV`, sets `VM_CR.R_INIT=1`, clears the INIT intercept, sets
  `CS.Base=VV<<12`, `CS.Selector=VV<<8`, `RIP=0`, writes
  `mov ax,0xBEEF; hlt` there, and `VMRUN`s; the pending INIT becomes `#SX`
  and the guest runs at `VV<<12`.
* The sender's sequence: read the ICR (a write-only breakpoint must not
  fire), write TPR/EOI/ICR-high (other LAPIC offsets), INIT assert,
  INIT deassert, wait for `INIT_FLAG`, then a STARTUP through the alias and
  a STARTUP through the identity mapping, then a marker and `HLT`.

### 2.2 The measured exit sequence

Run log: [`docs/logs/svm-dr7-icr-chain.txt`](logs/svm-dr7-icr-chain.txt).
Bochs: 2,686,464 B, sha256
`2a2b63534ae9b41feceea608d77ad40f3a1d6e0391bf8530b14d0741b53c3264`;
Bochs config `BX_SUPPORT_SVM=1`, `BX_X86_DEBUGGER=1` (16-patch tree); test
image sha256 `fe11b7699fe5118b5a231ccdd76dc77ba2467ab681a893ac8889092a3f91176b`.

```
V  dr3/dr7/vmcbdr7=0xFEE00300/00000400            <- host DR3 armed, host DR7 disabled
  dr3/dr7/vmcbdr7=0xFEE00300/00000400/D0000440    <- VMRUN loaded the guest DR7
  exit=0x00000041  dr6=0xFFFF0FF8  db icr=0x0000C500   <- INIT assert
  db icr=0x0000C500
  dr3/dr7/vmcbdr7=0xFEE00300/00000400/D0000440
  exit=0x00000041  dr6=0xFFFF0FF8  db icr=0x00008500   <- INIT deassert
  db icr=0x00008500
  dr3/dr7/vmcbdr7=0xFEE00300/00000400/D0000440
  exit=0x00000041  dr6=0xFFFF0FF8  db icr=0x0000068F   <- STARTUP
  db icr=0x0000068F
  dr3/dr7/vmcbdr7=0xFEE00300/00000400/D0000440
  exit=0x00000078  dr6=0xFFFF0FF0  db icr=0x0000068F   <- sender HLT
  icr=0x0000068F  vv=0x0000008F  dr6=0xFFFF0FF8  db_count=0x00000003
  alias_marker=0x000A11A5
  exit1=0x00000063  exit2=0x00000078
  rax=0x0000BEEF  rip=0x0000000D  csbase=0x0008F000  appmark=0x000000A5
PASS - #DB at the ICR write, captured VV, AP at VV<<12
```

Reading it:

* **The exit is at the write.**  Each `0x041` is an instruction-boundary
  trap after the 4-byte store: `DR6=0xFFFF0FF8` (`B3` set), and the ICR read
  *in the exit handler* already returns the value just written
  (`0xC500`, `0x8500`, `0x68F`).  This is the lead's ordering point: the
  store has retired and the APIC has already been asked to dispatch the
  SIPI before the handler runs.
* **The SIPI is dropped, because the AP is parked.**  Bochs' timeline
  ([`docs/logs/svm-dr7-icr-bochs-timeline.txt`](logs/svm-dr7-icr-bochs-timeline.txt)):

  ```
  03602341715i[APIC1 ] Deliver INIT IPI
  03603144478i[APIC1 ] Deliver Start Up IPI
  03603144478i[CPU1  ] CPU 1 started up by APIC, but was not halted at that time
  03603144478i[APIC1 ] Deliver Start Up IPI
  03603144478i[CPU1  ] CPU 1 started up by APIC, but was not halted at that time
  03603145858i[CPU1  ] SVM INIT Redirect to #SX
  ```

  The two STARTUPs are the alias and identity stores; both reach the APIC
  and both are declined because CPU1 is not in architectural INIT state (the
  INIT was intercepted and is pending, and the stub is in host mode with
  `GIF=0`).  APM §16.6.1: "In the INIT state, the target APIC is responsive
  only to the STARTUP IPI"; a core that is not in INIT state does not accept
  the SIPI.  No AP ran natively.  The AP is then started by **our** VMRUN at
  `0x8F000`, and its guest writes `0xA5` at `0x8F800` (the `appmark`).
* **The AP side is the proved Phase A shape**: `#VMEXIT(INIT 0x63)`, then
  `VM_CR.R_INIT=1`, INIT intercept cleared, `CS.Base=VV<<12`, pending INIT
  becomes `#SX`; the started guest's HLT exits `0x78` with `RAX=0xBEEF`,
  `RIP=13`, `CS.Base=0x8F000`.

### 2.3 The alias control: the breakpoint is on the linear address

The same run writes the same STARTUP twice.  The alias store
(`linear 0x40000300 -> physical 0xFEE00300`) executes (`alias_marker =
0x000A11A5` is set immediately after it) and is delivered to the APIC (the
timeline's first dropped SIPI), but produces **no** `#DB`.  The identity
store (`linear 0xFEE00300 -> physical 0xFEE00300`) produces the third
`#DB`.  `db_count = 3`, not 4: the alias store did not trap.  The ICR read,
TPR (`0x080`), EOI (`0x0B0`) and ICR-high (`0x310`) accesses also did not
trap.

That is the architectural statement of §1.1 measured directly: the
comparator sees the guest's **linear** address.  The identical physical ICR
write is invisible through a non-identity mapping.  A production OS uses
exactly such a mapping:

* Linux: `#define APIC_BASE (fix_to_virt(FIX_APIC_BASE))` in
  `arch/x86/include/asm/apicdef.h` (v6.10), and
  `native_apic_mem_write()` does `*(APIC_BASE + reg) = v`
  (`arch/x86/include/asm/apic.h`, v6.10).  `FIX_APIC_BASE` is a fixmap slot
  in the top of the kernel address space, not `0xFEE00300`.
* Windows: **inferred, not measured** here.  The HAL maps the LAPIC page
  with `MmMapIoSpace` and stores the returned VA in `HalpApicBase`; the ICR
  store is through that VA.  It is not an identity mapping.

Therefore `DR3 = 0xFEE00300` cannot fire for a paged OS.  This is not a
statement about whether SVM honours `DR7` — it does — but about which
address the comparator uses.

---

## 3. The guest-visible conflict, and the slot

The design below is what the mechanism would need if the address problem did
not exist.  It is specified from the APM and KVM; the model does not
implement `MOV DRn` interception, so none of it could be measured in Bochs.

### 3.1 The state split

| register | where it lives | guest-visible handling |
|---|---|---|
| `DR0-DR3` | **host** registers (not in the VMCB) | intercept all reads and writes (`004h` bits 0-3 and 16-19, exits `0x020-0x023`/`0x030-0x033`), shadow them, and keep the physical registers in sync for the guest's own slots |
| `DR6` | VMCB `568h` | the guest sees the shadow; bits caused by our breakpoint (`B3`) are cleared in the saved `DR6` before resuming |
| `DR7` | VMCB `560h` | the guest sees the shadow (our slot masked off); the hardware `DR7` is the shadow with our slot re-armed |
| `GD` | `DR7` bit 13 | emulate general detect: a guest `MOV DRn` while `GD=1` is a fault-type `#DB` **before** the instruction, `DR6.BD=1`, `GD` cleared; do not execute the access |

`DR0-DR3` not being guest state is the non-obvious part: a guest `MOV DR3`
would otherwise replace our breakpoint address, and a guest `MOV DR3, reg`
read would reveal `0xFEE00300`.  The DR read/write intercept word at `004h`
covers both directions for all 16 registers (Table B-1), so all of them are
shadowed.

### 3.2 Slot selection, at arm time and on every change

1. At launch (and at S3 resume, because the OS re-runs AP bring-up), read the
   guest's shadow `DR7` and find a slot with `Ln=0` and `Gn=0`.  Prefer the
   highest index (`DR3` first).  Record `Trigger=Dr7` and the slot.
2. `VMCB.DR7` = guest shadow `DR7` with `L3=1`, `R/W3=01b`, `LEN3=11b`;
   host `DR3 = 0xFEE00300`.
3. On a guest `MOV DR7` write (`0x037`): decode the ModRM/REX, read the
   source GPR, validate the reserved pattern (bits 15:14 and 12:11 zero,
   bit 10 one, upper 32 bits zero) and raise `#GP(0)` if it is wrong;
   compute the new shadow; if the guest enabled **our** slot (`L3` or `G3`),
   the guest has claimed the register: switch `Trigger=Nmi`, re-arm the NMI
   intercept, and give the guest the real slot — **never silently drop a
   guest breakpoint**.  Otherwise re-write `VMCB.DR7` with our slot and
   resume.  The `MOV DR7` exit itself is the arming point, so the NMI switch
   costs no extra machinery.
4. On a guest `MOV DR7`/`DR6` read (`0x027`/`0x026`): return the shadow with
   our slot and our `DR6` bits masked out; advance `RIP` past the
   instruction.
5. If no slot is free at arm time: `Trigger=Nmi`, do not touch `DR7`.
6. If the guest writes `DR7` with `GD=1`: the shadow keeps `GD`; every
   subsequent guest `MOV DRn` is emulated as the general-detect `#DB`
   above.  Our own `MOV DR3`/`MOV DR7` happen in host mode with the host
   `DR7` (`GD=0`), so they are unaffected.
7. `DR6`: after a `#DB` whose `B3` is ours, clear `B3` in `VMCB.DR6` before
   `VMRUN`.  Our `#DB` is **not** injected (the access was architecturally
   fine).  Any other `#DB` cause that the exception intercept also catches
   (`TF`, `GD`, task switch, bus lock) is injected as vector 1 with the
   correct fault/trap `RIP`; `#DB` has no error code.

### 3.3 The cascade

| trigger | when | mechanism |
|---|---|---|
| `Dr7` | a slot is free at arm time and the guest has not claimed it | data breakpoint on `FEE00300h`, `#DB` -> `0x041` at the store |
| `Nmi` | no free slot, or the guest claims our slot, or S3 re-runs with no slot | the AP rings the BSP with an NMI (ICR delivery mode `100b`, `IF`-independent); the BSP takes `#VMEXIT(0x61)` and reads **its own** ICR.  A flag distinguishes ours; genuine NMIs are forwarded via `EVENTINJ`, never swallowed.  The NMI intercept must be armed before the BSP's `VMRUN` (a VMCB write from the AP is inert until the next `VMRUN`, proved in `docs/SVM_ICR_DOORBELL.md`) |
| pin | neither established | the current shipped one-CPU pin |

Both triggers converge on the same tail (already proved): publish `VV` to the
AP's status page, `VM_CR.R_INIT=1`, clear the INIT intercept,
`CS.Base=VV<<12`, `VMRUN`; the pending INIT becomes `#SX`, the IVT gate
lands at `VV<<12`, and the OS's real startup code runs.  That path is not
duplicated here.

**What this means for the cascade:** the `Dr7` rung is not merely
"unverified"; it is **architecturally unable to fire for a paged OS** (§2.3).
On this target (G41, no IOMMU, x2APIC ruled out), the cascade therefore
degenerates to the `Nmi` rung and then the pin.  The `Dr7` rung can only be
used by a guest that accesses the ICR at linear `0xFEE00300` — a
paging-off/identity-mapped guest such as a firmware test, not a production
OS.

---

## 4. Cost

**Exits added per AP bring-up, measured.**  The chain has **3 `#DB`
exits**: the INIT assert, the INIT deassert, and the STARTUP.  The other
LAPIC accesses (ICR read, TPR, EOI, ICR-high) and the alias STARTUP cost
zero.  The AP side adds its `#VMEXIT(INIT 0x63)` and the started guest's HLT
`0x78` (the park/launch path's own exits).  So the sender cost is **one exit
per ICR write while armed**, not ~1 per AP: an OS sends INIT and one or two
STARTUPs, so 2-3 `#DB` per AP.  At the project's measured ~204 us per exit
(`docs/V35_EXIT_PROFILE.md` §3) that is ~0.4-0.6 ms of host time per AP.

**No storm.**  The breakpoint is write-only at one 4-byte address, so there
is no per-instruction trap.  But every ICR write by the guest (INIT, SIPI,
and every fixed IPI) traps while the slot is armed, and the armed window is
launch-to-AP-bring-up.  On an SMP OS that window contains IPIs; the
breakpoint must be disarmed once the AP bring-up is complete (or the NMI
rung takes over).  The model did not produce a storm: 3 traps in the whole
chain.

**The matched range.**  `LEN=11b` at `DR3=0xFEE00300` matches the 4 bytes
`FEE00300h-FEE00303h` inclusive: any access whose bytes intersect that range
(and, with `R/W=01b`, only writes).  The other LAPIC registers are outside
it: TPR `080h`, EOI `0B0h`, ISR `100h`, IRR `200h`, ICR-high `310h`, timer
`320h`.  A 4-byte store at `FEE00300` matches; a store at `FEE00304` does
not; a read at `FEE00300` does not (`R/W=01b`).  Measured in the run above.

---

## 5. The `HLT` interaction

`SvmExitDispatch()` currently treats a guest `HLT` as terminal:
`Svm.c:4039-4043` counts `HltExits`, writes the guest back, and returns 1
(stop the run).  For this route that does **not** matter: the capture exit is
the `#DB` at the store, and the sender does not need to `HLT`.  The started
AP's `HLT` is an intercept used as evidence (`0x78`), and the AP park stub's
`HLT` is the stub's own host `hlt`, not a guest exit.  A real Linux guest
will eventually idle `HLT` on the BSP, and that still stops the guest — a
pre-existing blocker for running an OS at all, orthogonal to this route and
not fixed here.  In the rig the sender's `HLT` is only the end-of-test
marker.

---

## 6. The park is load-bearing

The ordering "store retires -> APIC dispatches -> handler runs" is safe
**because the destination is already parked**.  The AP is halted inside its
VMCB with the INIT intercept armed; the OS's INIT becomes
`#VMEXIT(INIT 0x63)` and stays pending, and the AP is not in architectural
INIT state, so the SIPI is dropped (APM §16.6.1; the run's timeline shows
both "not halted at that time").  The AP is then started by the `R_INIT ->
#SX` path.  If any AP were not parked, its SIPI would start it natively,
outside the hypervisor.  The product's `SvmApVerifyLaunchInvariant()` and
`SvmApFailClosed()` are unchanged on this branch; the same tree's product
run is [`docs/logs/icr-capture-bochs.txt`](logs/icr-capture-bochs.txt)
(`[AP-EBS] HP[AP-OK][AP-INIT-INTERCEPT-ARMED][AP-PARKED][AP-RET]`, launcher
"AP proof PASS", "AP-start PASS").  **The product OVMF rig was not re-run for
this evidence**; the standalone rig uses the same VMCB1 shape but not the
product's park/invariant code.  A product run of the DR7 leg would pass only
because the UEFI launcher's page tables identity-map the LAPIC, i.e. it
would validate the test artifact, not a production OS.

---

## 7. Verdict: what it leaves

The DR7 data breakpoint is a real, clean, write-at-the-source trigger:

* it is honoured in guest mode under SVM (APM §15.7.1; measured);
* it is a trap, so the ICR is already updated when the handler runs;
* it needs no doorbell, no clock, no sampling, and no `IF`;
* it costs one exit per ICR write, with no storm;
* its match is exactly `FEE00300h-FEE00303h`.

It is nevertheless **not usable as the production `VV` source on this
target**, because the comparator is the guest **linear** address.  Linux
maps the LAPIC at `fix_to_virt(FIX_APIC_BASE)` and Windows maps it with
`MmMapIoSpace`; neither store is at linear `0xFEE00300`, so the breakpoint
never fires for the SIPI (the model's alias control is the direct
measurement of this).  Making it fire would require knowing the guest's
APIC VA (a per-OS, config-dependent mapping) or identity-mapping the page —
both outside this design and the latter is page-table work the task rules
out.

With x2APIC/MSRPM unavailable (no IOMMU on the G41 target, and no faked
x2APIC), what remains is:

1. the **NMI doorbell** (proved in the model in `docs/SVM_ICR_DOORBELL.md`,
   including with the sender at `IF=0`; it still needs a real-NMI policy and
   a K8/K10 measurement), and
2. the **one-CPU pin** (the shipped state), which is sound: the guest sees
   one CPU and the APs stay parked.

The DR7/cascade design above is the right shape for a machine whose OS
accesses the ICR at the physical address (or whose VMM knows the VA), and
the guest-visible shadowing is the correct way to keep a guest breakpoint
alive; it does not rescue this target.

---

## 8. Proved vs inferred

| claim | state |
|---|---|
| `DR7` layout (`RW`, `LEN`, `L0-L3`, `GD`) and the 4-byte write range | **proved by APM** §13.1.1.4/Figure 13-3 (pp. 396-399), §13.1.2 (pp. 404-405) |
| `DR0-DR3` hold the virtual (linear) address | **proved by APM** §13.1.1.1 (p. 393), §13.1.2 (p. 404), §13.1.3.2 (p. 408); **measured in Bochs** by the alias control (§2.3) |
| `DR6`/`DR7` are VMCB guest state at `560h`/`568h`; `DR0-DR3` are not | **proved by APM** Table B-2 (pp. 786-788); **Bochs** `svm.cc` loads only `DR6`/`DR7` |
| `#DB` bit 1 at `008h`; exit `0x041` | **proved by APM** Table B-1 (p. 780), Table C-1 (p. 801); **measured** `exit=0x41` |
| `DR` read/write intercepts at `004h`; exits `20h-3Fh`; `DR7` read/write `0x027`/`0x037` | **proved by APM** Table B-1/C-1 and the bit-position rule; **cross-checked in KVM** `dr_interception()`; **not modelled by Bochs** |
| a guest data breakpoint is honoured under SVM | **proved by APM** §15.7.1 example (pp. 530-531) and §15.12.2 (p. 542); **measured in Bochs** (3 `#DB` exits) |
| the trap is after the instruction; ICR already holds the value; `DR6.B3`; `RIP` after the store | **proved by APM** §13.1.3.2/§15.7.1; **measured** (`db icr=0x68F`, `dr6=0xFFFF0FF8`) |
| the SIPI is dropped when the AP is parked (not in INIT state) | **proved by APM** §16.6.1 (p. 677); **measured** ("not halted at that time", twice); the product's canary is in `docs/SVM_AP_PHASE_A.md` |
| the AP starts at `VV<<12` via `R_INIT -> #SX` and writes `0xA5` | **proved in Bochs** (`exit1=0x63`, `exit2=0x78`, `csbase=0x8F000`, `appmark=0xA5`) |
| the breakpoint matches the linear address, so a paged OS's ICR store does not trap | **proved by APM** + **measured in Bochs** (alias store: `alias_marker` set, no `#DB`, `db_count=3`) |
| Linux's LAPIC access is at `fix_to_virt(FIX_APIC_BASE)`, not `0xFEE00300` | **proved by source** `arch/x86/include/asm/apicdef.h` and `apic.h` (v6.10) |
| Windows' LAPIC access is `HalpApicBase + reg`, not identity | **inferred** (HAL `MmMapIoSpace`); not measured here |
| the guest-visible `MOV DRn` shadowing works on silicon | **proved by APM** and KVM's use of the intercepts; **not modelled by Bochs** and not measured on a board |
| the NMI doorbell works with `IF=0` | **proved in Bochs** in `docs/SVM_ICR_DOORBELL.md`; not silicon |

---

## 9. Reproduction

```powershell
# Bochs with SVM and the x86 hardware-breakpoint support.  The 16-patch
# harness series is applied by tools/bochs/build_local.ps1; the only change
# is the build configuration (BX_SUPPORT_SVM=1, BX_X86_DEBUGGER=1), not a
# patch.  The product profile is untouched.
# (The tree was built from the pinned upstream Bochs with the 16 patches;
# BX_SUPPORT_SVM=1 and BX_X86_DEBUGGER=1.)

# NASM 3.02 from a copy
& G:\dr7-icr\nasm\nasm.exe -f bin -o G:\dr7-icr\img\boot.bin    tools\dr7-icr\boot.asm
& G:\dr7-icr\nasm\nasm.exe -f bin -o G:\dr7-icr\img\dr7chain.bin tools\dr7-icr\dr7chain.asm
# boot.bin at LBA 0, dr7chain.bin at LBA 1, 1.44 MiB image
# bochsrc: cpu count=2 model=turion64_tyler ips=1e9, floppy, nogui,
# port_e9_hack=1, panic/error=report, log=<file>
```

The evidence files are `docs/logs/svm-dr7-icr-chain.txt` (stdout) and
`docs/logs/svm-dr7-icr-bochs.log` (full model log), with the SIPI/INIT
timeline extracted to `docs/logs/svm-dr7-icr-bochs-timeline.txt`.

## History notes

* The DR7 work ran on branch `task/dr7-icr`, based on `task/icr-capture`
  `48084e0` (2026-12-10).
* The Bochs tree was built from the pinned upstream `8012eb4` (full commit
  `8012eb41ac32fbab381307a0f2debe75a59902d9`) with the 16-patch harness series.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-11 | 2c28355 | docs: correct the eight stale claims AGENTS.md points a new agent at |
| 2026-12-10 | 77a867f | svm: the DR7 ICR breakpoint fires at the write, but only at the guest linear address |
