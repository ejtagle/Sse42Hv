# The sender's ICR as a source of `VV`: measured answer

**Outcome:** the xAPIC ICR at `0xFEE00300` reads back the last-written vector
and delivery mode in the model, but it is a per-CPU last-write snapshot that no
exit is guaranteed to report, so a poll is a sampling race rather than a
deterministic capture.

Scope: worktree `tmp/icr-readback/repo` (branch `task/icr-readback`, from
`origin/master`), scratch `G:\icr-readback`.  Everything below is
measured in the local patched Bochs; no K8/K10 board was used.

**One-line answer.**  The xAPIC ICR at `0xFEE00300` *does* read back the
last-written vector and delivery mode in the model, STARTUP (`110b`) is
unambiguous, and the whole chain (intercepted INIT -> the sender's ICR yields
`VV` -> the AP `VMRUN`s at `VV << 12` -> the guest executes) passes end to end
in Bochs.  But the ICR is a *per-CPU, last-write snapshot*: the write itself
causes no VM exit, the value survives only until the sender's next ICR write,
and Intel explicitly does not guarantee that a read returns the last write.
A poll on unrelated BSP exits is a sampling race that is *likely* at boot on
this target, not a deterministic capture.

---

## 1. Does the ICR read back, and what exactly?

### Model

Bochs keeps one `icr_lo` word per LAPIC:

* `cpu/apic.cc:542-544` (xAPIC MMIO write): `icr_lo = value & ~(1<<12); send_ipi (icr_hi, icr_lo);`
* `cpu/apic.cc:440-443` (xAPIC MMIO read): `case BX_LAPIC_ICR_LO: data = icr_lo;`
* `cpu/apic.cc:1474-1476` (x2APIC MSR 0x830 write): the same store, after a
  reserved-bit check (`0xfff32000`).

So the model is a **last-write register**: every write stores the full low
dword except bit 12 (delivery status), which is forced to 0; a read returns
that word.  The high dword is stored masked to `0xff000000`.

Measured (`docs/logs/icr-readback-bochs.txt`, `turion64_tyler`, 2 CPUs):

| written (lo) | read back | meaning |
|---|---|---|
| `0x00000045` | `0x00000045` | fixed, vector 0x45 |
| `0x00000145` | `0x00000145` | lowest priority |
| `0x00000200` | `0x00000200` | SMI |
| `0x00000300` | `0x00000300` | reserved mode 3 |
| `0x00000445` | `0x00000445` | NMI (vector ignored) |
| `0x00000500` | `0x00000500` | INIT |
| `0x00000645` | `0x00000645` | **STARTUP, vector 0x45** |
| `0x00000745` | `0x00000745` | reserved mode 7 |
| `0x00040045` | `0x00040045` | fixed, self shorthand |
| `0x00040645` | `0x00040645` | STARTUP + self shorthand (Bochs rejects the IPI, stores the word) |
| `0xFFF32645` | `0xFFF32645` | reserved bits 31:20,17:16,13 + STARTUP 0x45 |

The high dword (`0x310`) reads back `0x0F000000` after that write (destination
0x0F), i.e. the destination field is readable too.

Two model artifacts must be kept out of any classifier:

1. **bit 12** always reads 0 in the model (the real register shows the current
   delivery status, 0 idle / 1 send pending);
2. **reserved bits are stored** (`0xFFF32645` came back unchanged).  On
   silicon reserved bits read as 0.  Mask to bits 19:0 and 31:24 before
   comparing.

No auto-clear and no read-clear was observed:

* the same `0x645` read twice is still `0x645`;
* after 44.9 ms of emulated time (`0x02AEA541` ticks at `ips=1e9`) the value
  is still `0x645`;
* the STARTUP/overwrite sweep (N = 0 .. 100000 delay iterations) shows the
  STARTUP value **before** the overwrite and the fixed-IPI value **after** it,
  for every N;
* the value already in the register when the test started was
  `0x000C469F` - SeaBIOS's own STARTUP to CPU1 (delivery mode 6, shorthand 3,
  vector 0x9F), written at 12.9 ms emulated and read at 5.9 s emulated.  The
  firmware's STARTUP survived **~5.9 s of emulated time** until this test
  overwrote it.

### Architecture (Intel SDM / AMD APM)

Intel SDM Vol. 3A, 10.6.1 (pp. 10-18/19): the ICR is a 64-bit register at
`FEE0_0300H` / `FEE0_0310H`; "All fields of the ICR are read-write by software
with the exception of the delivery status field, which is read-only."  The
fields are vector 7:0, delivery mode 10:8, destination mode 11, delivery
status 12 (read-only, current state), level 14, trigger 15, destination
shorthand 19:18, destination 63:56.  10.6.1's read-only field is the *current*
delivery status, not the vector.

Intel SDM 10.12.9 (x2APIC) is the decisive caveat: "It remains readable only to
aid in debugging; however, software should not assume the value returned by
reading the ICR is the last written value."  The SDM therefore treats the
read-back value as *implementation-defined*, not as a contract.  The same
sentence is quoted by the Linux/KVM commit that stopped clearing bit 12 on the
ICR read path (`lkml.iu.edu/hypermail/linux/kernel/2003.3/09361.html`).

The AMD APM's ICR table (24593, section 16.5) and the K8 BKDG's ICRLO table
(26094 section 8.8.14 / 32559 section 7.8.15) list Vector, MsgType, Destination
Mode, Trigger Mode, Level and Destination Shorthand as R/W and only Delivery
Status as R/O.  That is consistent with the Intel xAPIC description; neither
document promises that a read returns the last write, and neither was measured
on a board here.

**What reads back, exactly:** the register's current contents - in practice
the last written vector/mode/destination, with bit 12 reflecting the current
delivery state and reserved bits reading 0.  On a K8/K10 with xAPIC the
read-back is *likely* the last write (the model is), but that is a model result
and an AMD table reading, not an architectural guarantee.  On Intel the SDM
explicitly disclaims it.

**x2APIC moves the register.**  If the OS has enabled x2APIC, the ICR is MSR
`830h` and the MMIO page is no longer the register; a read of `0xFEE00300`
would not see the STARTUP.  A K8 has no x2APIC, but a newer AMD with x2APIC
does; the design must either keep the guest in xAPIC mode or read MSR `830h`
(which is the MSRPM option, not this one).

---

## 2. Which bit patterns are unambiguous STARTUPs?

The delivery mode is bits 10:8:

| bits 10:8 | mode |
|---|---|
| `000` | fixed |
| `001` | lowest priority |
| `010` | SMI |
| `011` | reserved |
| `100` | NMI (vector ignored) |
| `101` | INIT |
| `110` | **STARTUP** |
| `111` | reserved |

So a read with bits 10:8 = `110b` is a STARTUP and nothing else; the vector is
bits 7:0.  A fixed IPI to vector `VV` has mode `000b` and is distinguishable;
so are INIT (`101b`, vector 0), lowest priority (`001b`), SMI, NMI and the
reserved modes.  The measured INIT and STARTUP values `0x0000C500` and
`0x00000609` differ in exactly those bits.

What is *not* unambiguous:

* **which AP**: the destination is bits 63:56 (high dword) in physical mode
  with shorthand 00; shorthand 01 (self), 10 (all including self) and 11 (all
  excluding self) or logical destination mode need a separate decoding;
* **freshness**: the register is the last write, so a STARTUP read after the
  fact may be stale (the sender may have already sent something else);
* a STARTUP written to an AP that is not in INIT state is dropped by the
  APIC, but it is still in the ICR - the read cannot tell "sent" from
  "dropped";
* the same `VV` appears in both STARTUPs of the INIT-SIPI-SIPI sequence, which
  is harmless (same vector) but means a catch can be the first or the second
  write.
* if the sender uses x2APIC, the read at 300h sees nothing (see above).

---

## 3. The race: how narrow is the window, and is a poll viable?

**No exit on the write.**  SVM has no APIC-MMIO intercept (APM Table B-1 has
INTR/NMI/SMI/INIT/VINTR and instruction intercepts, no "APIC access"), so the
STARTUP write retires in the guest on the sender CPU and generates no
`#VMEXIT`.  The hypervisor can only sample the register on some *other* exit on
that same CPU.

**Per-CPU, not global.**  Measured: the BSP's ICR read `0x00000607` while
CPU1's own ICR read `0x00000000` (the AP's PM trampoline reads its own
`0xFEE00300` and reports it).  The hypervisor must be running on the CPU that
issued the IPI; "on any BSP exit" is only correct while the BSP is the sender.

**The window is `[STARTUP write, next ICR write on that CPU]`; there is no
hardware timeout.**  Measured persistence: 44.9 ms with no change, and the
firmware's own STARTUP survived ~5.9 s.  The bound comes from the OS.

The OS sequences are large relative to a timer tick:

* **Linux 6.10** `wakeup_secondary_cpu_via_init` (arch/x86/kernel/smpboot.c,
  lines 704-810): INIT assert, `udelay(10 ms)`, INIT deassert, then two
  STARTUPs; each STARTUP is followed by `udelay(300)`, `safe_apic_wait_icr_idle()`
  (a DS poll, read-only) and `udelay(200)`.  After the **last** STARTUP there
  are >= 500 us before the function returns, and then the CPU-hotplug layer
  waits for the AP (milliseconds).
* **Windows 10 `HalpApicStartProcessor`** (the standard INIT-SIPI-SIPI
  sequence): INIT assert, 10 ms, deassert, 200 us, SIPI, 200 us, wait for
  DS=0, 100 us, SIPI, 200 us.  The second SIPI is followed by a 200 us stall
  and then the wait for the AP.

Sampling arithmetic: if the VMM takes one exit per millisecond on the sender
(a 1 kHz timer/INTR intercept), the >= 500 us post-SIPI interval holds a tick
with ~50% probability; if the OS then waits milliseconds for the AP before
sending the next INIT (both do), the interval is milliseconds and a catch is
likely.  With **no** periodic exit source (e.g. exits only on rare I/O) the
poll can miss every AP: it is then a lottery.

**Verdict.**  A bounded poll "on every sender-CPU exit while an INIT is
outstanding" is *viable but opportunistic*: likely at boot on this target if
the VMM has a periodic exit on the sender, a lottery without one, and never a
contract.  It cannot be the only mechanism on which the AP path depends.
The model test below reads the ICR from BSP code that is already running; it
proves the data path, not that a real VMM gets an exit inside the window.

---

## 4. Cost of one ICR read

Bochs has no memory-latency model: this is the honest number, not a silicon
cycle count.

* 10,000 reads of `0xFEE00300` in a `add ebx,[mem]; dec ecx; jnz` loop:
  **95,000 ticks** (`0x17319`).
* 10,000 reads of a RAM dword with the same loop: **95,000 ticks**
  (`0x17319`) - identical.

At the configured `ips=1e9` (`pc_system.cc`: `time_usec() = time_ticks()/m_ips`)
one tick is 1 ns, so the loop costs 9.5 ns per iteration and the MMIO read is
charged as one instruction.  A poll of `mov eax,[0xFEE00300]; and/cmp; jne` is
3-4 instructions, i.e. ~3-4 ns of emulated time; the project's measured host
cost per plain emulated instruction is ~5 ns (`docs/V35_EXIT_PROFILE.md`), so
the poll adds ~20 ns of host time to an exit that costs ~200 us there - about
0.01%.  **The read is cheap; the exit is the cost.**  On silicon an uncached
LAPIC MMIO read is tens to a few hundred cycles, still small against an exit,
but it is not one cycle.

---

## 5. End to end: the minimum viable chain, proved in Bochs

`tools/icr-readback/svmtest.asm` boots on a floppy and does the whole chain
with two CPUs; `docs/logs/icr-svm-chain-bochs.txt` is the raw output:

```
SVM ICR-CHAIN start
Sap in guest
1ap reported #VMEXIT(INIT)
2X3results:
  exit1=0x00000063  exit2=0x00000078
  rax=0x0000BEEF  rip=0x00000003  csbase=0x00009000
  icr=0x00000609  vv=0x00000009
PASS
SVM ICR-CHAIN end
```

What each line is:

1. `S` - CPU1 was SIPI'd (vector 0x07) into a 16-bit stub; the stub enters flat
   protected mode, sets `EFER.SVME`, programs `VM_HSAVE_PA` and `VMRUN`s a
   real-mode VMCB (`CR0=0x10`, `CS.base=0x9000`, `EFER=SVME`, INIT|HLT
   intercepts).  The guest writes an "in guest" flag at `0x5000` and spins.
2. The BSP sends INIT to APIC id 1.  The AP takes `#VMEXIT(INIT)`,
   **exit1 = 0x063**; `#VMEXIT` leaves the INIT pending and GIF=0, and the AP's
   host handler (`1`) sets the INIT flag and polls the shared `VV`.
3. "The OS" writes STARTUP vector `VV=9` to APIC id 1.  The AP is in host mode
   (not architectural INIT state), so the APIC drops the SIPI - and the write
   is still visible in the **sender's** ICR.  The BSP reads `0xFEE00300`:
   `icr=0x00000609`, extracts `vv=9`, and publishes it.
4. The AP host handler sets `VM_CR.R_INIT=1`, clears the INIT intercept, sets
   the VMCB `CS.Base = VV<<12 = 0x9000` and `RIP=0`, overwrites `0x9000` with
   `mov ax,0xBEEF; hlt`, and `VMRUN`s again (`2`).
5. The pending INIT is converted to `#SX`; the real-mode IVT gate lands on a
   handler (`X`) that jumps to `0900:0000` - physical `0x9000` = `VV<<12`.
6. The guest executes `mov ax,0xBEEF` and `hlt`; HLT is intercepted,
   **exit2 = 0x078**, `RAX=0xBEEF`, `RIP=3`, `CS.Base=0x9000`, host handler
   `3` publishes the results and the BSP prints PASS.

Caveats, stated so the evidence is not overread:

* the read is done by BSP code that is **already running**; no VM exit and no
  exit window is exercised (section 3 is that question, and the model cannot
  answer it);
* upstream Bochs requires the non-architectural VMRUN-intercept bit in the
  entered VMCB; this test sets it (the guest never executes VMRUN, so it is
  inert).  The project's patched tree removes that check
  (`0011-svm-harness-fidelity`); the VMCB is otherwise architectural;
* the pending-INIT disposition (`R_INIT` -> `#SX`) is the receiver-side design
  problem of `docs/SVM_DESIGN.md` section 17.2, proved here only in the model;
* the guest reaches `VV<<12` through the `#SX` gate, not as the first
  instruction after `VMRUN`; the VMCB's `CS.Base` is `VV<<12` and the code at
  that address executes, but on silicon the first guest instruction would be
  the parked one unless the same `R_INIT` path is arranged.

---

## 6. What silicon might do differently

| claim | model | architecture | silicon |
|---|---|---|---|
| ICR low dword is readable | yes (`cpu/apic.cc`) | Intel xAPIC: all fields R/W except DS; AMD: same table | assumed; not measured |
| a read returns the last write | yes, exactly (bit 12 forced 0) | **Intel disclaims it** (SDM 10.12.9); AMD does not promise it | likely on K8/K10 xAPIC; must be measured |
| reserved bits read 0 | **no** - Bochs stores them | yes, reserved | mask them |
| value persists until the next write | yes (>= 5.9 s observed) | no auto-clear in the register description | likely |
| read is per-CPU | yes (AP's own ICR = 0) | yes - local APIC at the same physical address on every CPU | yes |
| STARTUP mode is unambiguous | yes | yes, `110b` | yes, if the mode bits read back |
| DS bit | always 0 | current delivery state (0/1) | may read 1 during delivery |
| x2APIC | MSR 830h | ICR moves to MSR 830h; MMIO page disabled | a K8 has no x2APIC; newer AMD does |
| read cost | 1 instruction (no latency model) | uncached MMIO, tens-hundreds of cycles | likely 100-300 cycles |
| sender CPU | BSP | any CPU can write its own ICR | any CPU |

The two facts a product must not assume away: (a) Intel's "do not assume the
last written value", and (b) the write generates no exit.  Everything else is
either a model convenience (reserved bits, zero latency) or a target fact
(x2APIC, per-CPU).

---

## 7. Verdict for the design

* The ICR **is** a usable source of `VV` on this target: readable, the STARTUP
  mode/vector are unambiguous, the value persists until the sender reuses the
  register, and the whole chain runs in the model.
* It is **not** a deterministic capture: no exit is generated by the write,
  the read is only on the sender CPU, and the value is not architecturally
  guaranteed to be the last write.  A poll on exits is a sampling race that is
  likely at boot (Linux/Windows both wait >= 200-500 us after the last SIPI,
  and then wait for the AP) *if* the VMM has a periodic exit on the sender;
  without one it is a lottery.
* Keep the INIT intercept as the park (it is the only thing that stops the
  AP), keep the ICR poll as an **opportunistic accelerator** gated on the AP's
  INIT report, and keep the fail-closed refusal when `VV` is not caught.  Do
  not make the AP path depend on the poll alone; the x2APIC/MSRPM option
  remains the deterministic source.
* The one architectural refinement to the proposal: read the ICR on the
  **sender's** CPU, not "any BSP exit"; at boot the sender is the BSP, and a
  later CPU-hotplug IPI may be sent by an AP.

---

## 8. Reproduction

```powershell
# scratch (G: has the room; C: is the constrained drive)
$d = 'G:\icr-readback'
# NASM 3.02 from a copy: the pinned binary cannot write output on this host
copy <workspace>\tools\nasm-3.02\nasm.exe $d\nasm\nasm.exe   # NASM 3.02
# ICR read-back / pattern / window probe (plain Bochs, 2 CPUs)
& $d\nasm\nasm.exe -f bin -o $d\img\boot.bin   <repo>\tools\icr-readback\boot.asm
& $d\nasm\nasm.exe -f bin -o $d\img\stage2.bin <repo>\tools\icr-readback\icrtest2.asm
.\tools\icr-readback\build-image.ps1 ...        # boot.bin at LBA 0, stage2 at LBA 1
.\tools\icr-readback\run.ps1 -Bochs <bochs.exe> -Image $d\img\icrtest.img
# SVM chain (BX_SUPPORT_SVM=1 build; see tools/icr-readback/build-svm.ps1)
& $d\nasm\nasm.exe -f bin -o $d\img\svmtest.bin <repo>\tools\icr-readback\svmtest.asm
.\tools\icr-readback\run.ps1 -Bochs <bochs-svm.exe> -Image $d\img\svmtest.img
```

Both tests print on Bochs port `0xE9` (`port_e9_hack: enabled=1`) and quit
through port `0x8900`.  The SVM test used the local patched tree rebuilt with
`BX_SUPPORT_SVM=1`; the build script is `tools/icr-readback/build-svm.ps1`
(scratch copy only - the shared tree is not modified).

## History notes

* The read-back work ran on branch `task/icr-readback`, based on
  `origin/master` `39944cc` (2026-12-10).

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 7b01247 | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-10 | 48084e0 | svm: capture VV from the sender's ICR on a PAUSE/RDTSC clock, start the parked AP at VV<<12 |
| 2026-12-10 | c480aa7 | svm: the sender's ICR as a VV source - read-back, race window, end-to-end chain |
