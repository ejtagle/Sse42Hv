# V36: the VM86 descriptor-table operand decode (Windows CPU1 SIPI triple fault)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-12-02.  Worktree `work\Sse42HvDxe-sipi`, branch `v36-sipi-dt`, commit
`8e86d4e` on top of master `50db1ae`.  Private package `edkenv\edk2\Sse42HvV36`
via `tools\build_v36.ps1` (the re-root-every-INF/DSC variant).
This file is the run report; sections 5-7 are filled from the rigs.

---

## 1. The observation, restated with bytes

Every long Windows run printed one contained AP triple fault in the first
minutes:

```
CPU1: SIPI vec=0x01 -> launch (activity=3 waitSipi=1 apState=1 sipiPark=0)
*** GUEST TRIPLE FAULT *** rip=0x675 rsp=0xFFFE cr0=0x80000031 cr3=0xBFAFD000 cr4=0x2021
  VMCS rip=0x675 cs=100 ar=9B base=0x1000 sh0=0x31 sp=1 scr3=0xBFAFD000 cs.l/d=0/0
  faulting insn @0x1675: 8E D8 66 67 FF 6F 60 8B 87 A8 00 00 00 25 FF FF
  GDTR base     = 0x0
  GDTR limit    = 0x0
  IDTR base     = 0x0
  IDTR limit    = 0xFFFF
```

`vec=0x01` means the OS wrote ICR with vector 1, i.e. the AP starts in real
mode at CS = 0x100 (base 0x1000), IP = 0.  Linear 0x1675 = base 0x1000 + RIP
0x675, and the bytes there are `8E D8` = **`mov ds, ax`**.

The instruction stream before it, from the per-#GP `insn:` dumps of the same
run (all addresses are CS.base + RIP, CS.base = 0x1000):

| linear | bytes | instruction |
|---|---|---|
| 0x1650 | `66 2B C0` | `sub eax, eax` |
| 0x1653 | `8C C8` | `mov ax, cs`  (AX = 0x100) |
| 0x1655 | `8E D8` | `mov ds, ax`  (DS = 0x100, base 0x1000) |
| 0x1657 | `66 C1 E0 04` | `shl eax, 4`  (EAX = 0x1000) |
| 0x165B | `66 8B F8` | `mov edi, eax`  (EDI = 0x1000) |
| 0x165F | `66 67 0F 01 15 0C 00 00 00` | `lgdt fword ptr [0x0000000C]` |
| 0x1668 | `0F 20 C0` | `mov eax, cr0` |
| 0x166B | `66 83 C8 11` | `or eax, 0x11` |
| 0x166F | `0F 22 C0` | `mov cr0, eax` |
| 0x1672 | `B8 20 00` | `mov ax, 0x20` |
| 0x1675 | `8E D8` | **`mov ds, ax`  <- the fault** |
| 0x1677 | `66 67 FF 6F 60` | `jmp fword ptr [edi+0x60]` (= [0x1060]) |

Registers at the fault (from the `EXC#5` dump, which is one instruction
earlier: `mov eax, cr0` at 0x1668): `rax=0x1000 rbx=0 rdx=0 rsp=0xFFFE`,
`rflags=0x30046` (VM=1, RF=1, IF=0), `cs=0x100`, and the VMCS `cr0=0x80000031`
= what our emulation wrote (requested `0x31` | our forced PG) with
`CR0_READ_SHADOW=0x31` - i.e. the guest asked for **PE=1, PG=0**.

At the faulting instruction AX = **0x20**: the two bytes at 0x1672 are
`B8 20 00` = `mov ax, 0x20` (16-bit operand size, no prefix), so AX is 0x0020
by construction.  (Honesty about the source: the per-#GP dumps carry GPRs, and
`EXC#5` at 0x1668 shows `rax=0x1000`, but the triple-fault dump has no GPR
block - AX at 0x1675 is a decode of the instruction stream, not a sampled
register.  The empirical confirmation is in section 6.2: on the fixed build the
same instruction sequence completes and CPU1 reaches 64-bit ntoskrnl, which it
could not do if `mov ds, 0x20` still faulted.)  So the load is

    mov ds, 0x20          ; GDT index 4: the trampoline's protected-mode DATA selector

and it is a **selector load**, not a real-mode segment load.  The guest is
doing the architectural real-mode -> protected-mode transition: LGDT while
still in real mode, `mov cr0` with PE=1, then reload the segment registers from
the GDT it just installed.  On hardware that is exactly what happens, because
in real-address mode LGDT is legal at CPL 0 and takes effect immediately.

Here the load #GP'd, and the dump says why: **GDTR base 0, limit 0**.  Our
emulation had installed an empty GDT.

## 2. Root cause: the `[disp32]` operand was decoded as `[di]`

`HandleVm86Privileged` emulates LGDT/LIDT/SGDT/SIDT for a VM86 guest.  Its
memory-operand decoder was a 16-bit-only ModR/M table:

```c
if (Mod == 0 && Rm == 6) { Ea = disp16; }
else { switch (Rm) { 0=[bx+si] 1=[bx+di] 2=[bp+si] 3=[bp+di]
                     4=[si] 5=[di] 6=[bp] 7=[bx] } ... }
```

The instruction at 0x165F has a **0x67 address-size prefix**, so its ModR/M is
32-bit: `mod=00 rm=101` is `[disp32]`.  The 16-bit table reads that same Rm as
`[di]`, and the trampoline had just set EDI = CS << 4 = 0x1000.  With DS base
0x1000 the handler therefore read the pseudo-descriptor at linear
**0x2000** (zero-filled memory) instead of linear **0x100C**, and wrote
GDTR base 0 / limit 0 into the VMCS.

| quantity | value |
|---|---|
| instruction | `66 67 0F 01 15 0C 00 00 00`, no segment override -> DS |
| DS selector / base | 0x100 / 0x1000 |
| architectural EA | 0x0C -> linear **0x100C** (inside the trampoline page) |
| decoded EA (pre-v36) | rm=101 as `[di]`, EDI = 0x1000 -> linear **0x2000** |
| what 0x2000 holds | zeros -> GDTR base 0x0, limit 0x0 |
| consequence | `mov ds, 0x20` -> #GP (limit 0) |
| escalation | IDTR still the real-mode IVT (base 0, limit 0xFFFF) -> triple fault |

So the answer to "is `mov ds, ax` supposed to be a real-mode segment load or a
PM selector load" is: **PM selector load**, AX = 0x20 is a GDT index, and the
state that has to be correct when it executes is the guest's own GDTR - which
is exactly the piece our emulation dropped.

Two more encodings were wrong in the same decoder and are fixed with it:

| ModR/M with 0x67 | architectural | 16-bit table read |
|---|---|---|
| `mod=00 rm=101` | `[disp32]` | `[di]` |
| `mod=00 rm=110` | `[esi]` | `[disp16]` |
| `mod=00 rm=100` | `[SIB+disp32]` | `[si]` |
| `mod=01/10 rm=100` | `[SIB+disp8/disp32]` | `[si]` + disp |

This is why Linux's AP trampoline was never affected: it writes
`0F 01 16 <disp16>` (16-bit `[disp16]`, which the old table handled) and the
Windows trampoline writes the 32-bit `[disp32]` form.  Same hypervisor path,
one encoding apart.

## 3. Is it the same defect as `0xFF65` and the x2APIC AP loss?

**No for the 2-CPU S3 `0xFF65` fault.**  Same *class* (an AP lost during a
real-mode -> protected-mode transition we emulate), different mechanism, and
the register state says the descriptor tables were fine:

| | Windows SIPI (fixed here) | Clover 2-CPU S3 (`v35s3p2`) |
|---|---|---|
| guest mode at fault | 16-bit PM, CS 0x100 base 0x1000, `cs.l/d=0/0` | **64-bit**, CS 0x10 base 0, `ar=A09B`, `cs.l/d=1/0` |
| GDTR | **base 0x0 limit 0x0** | **base 0x8E030 limit 0x1F** (valid, the guest's own GDT) |
| IDTR | base 0 limit 0xFFFF (IVT) | base 0 limit **0x0** |
| faulting bytes | `8E D8` = `mov ds, ax` (code) | `07 00 00 00 07 00 00 00 ...` (**data**, not code) |
| RIP | 0x675 inside the OS's 16-bit trampoline | 0xFF65, no code there |

The S3 wake guest had already left VM86 at `rip=0x1044`, published its own GDT,
built long mode (EFER 0x901, CR0 0x80050033) and *then* jumped to a linear
address that holds data, with IDTR limit 0 so no fault could be delivered.
That is a wake-vector/stack-value problem, not a descriptor-table decode one;
the decode fix cannot change it (there is nothing to decode - the guest is in
long mode and the faulting instruction is not a descriptor-table access).
Re-measured on the fixed build (§6) to confirm it is unchanged.

**No for the x2APIC AP loss.**  On that rig the guest boots Linux with
`x2apic: enabled by BIOS` / `APIC: Switched APIC routing to: physical x2apic`,
and ends with `smp: Brought up 1 node, 1 CPU` at ~17.5 s.  The driver's COM2
log for that rig contains **no `SIPI vec=` line at all** (the AP is never
launched through our SIPI interception), so no descriptor-table access is
involved - in x2APIC mode the IPI is issued by WRMSR to 0x830 and/or the
x2APIC MMIO page, and the SIPI never reaches the sender-side path that this fix
touches.  Distinct defect (SIPI delivery/interception under x2APIC), unchanged
by v36.

## 4. The fix

One new pure function, `Vm86DecodeDtOperand` (VmxExit.c), replaces the three
hand-rolled 16-bit ModR/M decoders (SGDT/SIDT store, LGDT/LIDT shadow,
LGDT/LIDT direct).  It honours the address-size prefix, including full ModR/M +
SIB decoding for 32-bit addressing, and reports a register operand (mod=3)
instead of inventing an address.  The three call sites now share it, so the
same encoding can no longer be decoded two different ways in two places.

Being pure (bytes + a register array) is deliberate: the boot KAT
`VmxVm86DtOperandSelfTest` pins **12 cases** - the five 16-bit forms, the four
32-bit forms whose encodings collide with 16-bit ones, both SIB shapes it
matters for, and mod=3 - with the measured Windows vector as case 1 and 2.
The KAT runs at every boot and refuses to launch the guest on failure, like the
AP-lifecycle and EFER-fallback KATs.  It earned its keep immediately: a wrong
SIB byte in *my test vector* (0xED encodes index=EBP, not ESI) made the driver
refuse to launch, which is the intended behaviour for "the decoder is wrong"
(the first diagnostic run was void and is archived as
`tmp/kat_vector_bug_com2.txt`).

Bounded evidence line, printed for the first six descriptor-table instructions
a SIPI-launched VM86 guest executes (`DEBUG_ERROR`, so it is in the prod image):

```
VM86 dt: SIPI guest LGDT at rip=0x65F addr32=1 ea=0xC -> dsbase+ea=0x100C
         limit=<guest's> base=<guest's> (16-bit decode would read 0x2000: ...)
```

## 5. Builds

Release CLANGPDB, private package `Sse42HvV36`, 0 compiler warnings, every
image 473,024 B.

| profile | sha256 |
|---|---|
| prod | `648E1B49D97B248F40F97D33FD7545A1E5AA68427A796A865659A4E31D50D52C` |
| lin | `661A0BB3C8C70FBFD530E27D61DB5754D19E22BBFA62C3BFCBB69234390A8559` |
| diag | `D7D7FFD42E44DE65958C946C4B55259DE385290FA7919430739B72F4A23ADD2B` |
| s3test | `187EB2AA5C46CFF1E051B63BED2C4E9180F31CB98FA0A70702E018DF68D5953B` |
| x2 | `5BC7DE6DC87B6F08279A1AE8D8D5FA38DB8833CC2E19BB80C867D8378794A5F8` |

Containers (`tools\mk_container.py`; kernel = the exact 34,698,240-byte blob
extracted from `lb_v35_lin.bin`, `tmp\lifeboat_kernel_v35.bin` sha256
`328E60C865773F65C180C9B90A6DE7DE06416533D56228BBC30EBD93B97C285F`, so the
Linux guest is byte-identical to v35; `--initrd bochstest\n_initrd.gz` only for
the S3 profile):

| container | sha256 |
|---|---|
| `par\lb_v36_win.bin` | `ADAC75E00FC2D8F4C8B731F3457431DB1A6708B5CE8E71D88B7B108881BEB603` |
| `par\lb_v36_lin.bin` | `8B88516F6356EB095D127C46903FB79145ACF5804AF7A640B80B153253706D10` |
| `par\lb_v36_kat.bin` | `A61B9EC83E8AD45C99D6DEC92461DA0B76784D159D15E09548003D6A1AD8E7C3` |
| `par\lb_v36_s3.bin` | `C0D1C5401DE8B62A3636F2CEAF9EC6C5006C83D86B9F24DD0D82BF45FA8FA6BC` |
| `par\lb_v36_x2.bin` | `2EAB0929CCD15466ABA56C49E11EBEE11832101A8FACBCD633CE8245090612F4` |

Media: `bochstest\winpe_m2_pristine.img` sha256
`55FD134B05B36B58EFBD92AEE5C46884C8DD545551E5238DB83AAE0AAB7884AD` before and
after every run (`diskMode=volatile`, journal in `bochstest\par\vol_<tag>.*`).

## 6. Rigs

All rigs run from `bochstest\par\launch_par.ps1` / `launch_when_free.ps1` with
unique tags; wall clock is contended and is never the verdict - every verdict
below is a guest-side marker, a KAT count or a driver log line.

### 6.1 Linux (one pool, MaxWorkers 3, pool `sipi_linux6b`, 303.8 s)

| tag | rig | exit | verdict |
|---|---|---|---|
| `sipi_ovmf2` | OVMF 2-CPU | 0 (marker `/init`) | **`smp: Brought up 1 node, 2 CPUs` @8.10 s**, `Run /init` @11.85 s, `triple_fault=0` |
| `sipi_kat` | OVMF 2-CPU, diag image | 0 (marker `/init`) | **KAT 126/0**, `KAT VM86 descriptor-table operand decode: PASS (12/12)`, AP-HLT 6/6, EFER fallback 6/6, 2 CPUs |
| `sipi_x2` | OVMF 2-CPU x2APIC | 0 (marker `/init`) | boots, `x2apic: enabled by BIOS`, `/init` @27.55 s, **1 CPU** - the pre-existing x2APIC AP loss, unchanged (§3) |
| `sipi_clov2` | Clover 2-CPU | 0 (marker `/init`) | **`smp: Brought up 1 node, 2 CPUs` @8.14 s**, `Run /init` @15.04 s, `triple_fault=0` |
| `sipi_s3c1` | Clover **1-CPU** S3 | 0 (marker `S3INIT: WAKE-OK`) | **WAKE-OK**, 1 CPU, `/init` @19.71 s, `triple_fault=0`, 104,000 exits |
| `sipi_s3p2` | Clover **2-CPU** S3 (known red) | 0 (marker `S3INIT: WAKE-OK`) | WAKE-OK reached; see §6.3 |

The 2-CPU AP path also runs on the *firmware's* vector (`SIPI vec=0x87`,
`lgdt cs:[si]`, addr32=0) in every UEFI boot: the fix keeps that path exact
(`ea=0x68 -> 0x87068 limit=0x47 base=0xBF9EB000` on the Windows rigs, §6.2) and
the Linux 2-CPU rigs are the proof that the 16-bit form still behaves.

### 6.2 Windows: the milestone, 4 long runs

Media `winpe_m2_pristine.img` sha256
`55FD134B05B36B58EFBD92AEE5C46884C8DD545551E5238DB83AAE0AAB7884AD` **before and
after every run** (`disk_unchanged = True`, `diskMode=volatile`; journals
`bochstest\par\vol_sipi_wL*.a*`), driver prod sha
`648E1B49D97B248F...`, container `ADAC75E00FC2D8F4...`.

| tag | wall | exit (pool / bochs) | stop | `triple_fault` | resets | CPU1 | shell |
|---|---|---|---|---|---|---|---|
| `sipi_wL1` | 1812.2 s | 0 / -1 (budget) | budget | **0** | 0 | alive to the last line, 56 samples | **reached** ~1707 s |
| `sipi_wL2` | 1812.1 s | 0 / -1 (budget) | budget | **0** | 0 | alive to the last line, 43 samples | **reached** ~1707 s |
| `sipi_wL3` | 1812.0 s | 0 / -1 (budget) | budget | **0** | 0 | alive to the last line, 43 samples | **reached** ~1707 s |
| `sipi_wL4` | 1810.7 s | 0 / -1 (budget) | budget | **0** | 0 | **#400000 sampler window, 64 samples** | **reached ~1240 s, `NUMBER_OF_PROCESSORS=2`** |

(`bochs_exit=-1` is the runner killing Bochs at the budget; `stop_reason=budget`
is the documented shape of a 1800 s arm in every previous round.  The pool's
own per-instance exit code is 0 in all four.)

**No `CPU1 triple fault contained` in any of the four runs** - the string the
v35 report counted exactly once per boot - and `triple_fault=0` in each
`RESULT.json`, against `triple_fault=1` in every v35 Windows run.  `crash_detect`
returns CLEAN for all four.

**The 2-CPU proof is guest-declared in `sipi_wL4`.**  The WinPE console
(`symbols\kd\sipi_wL4\last_frame.png`) shows, four times:

```
X:\Windows\System32>set N
NUMBER_OF_PROCESSORS=2
```

i.e. the Windows guest's own processor count is 2 - the guest is scheduling on
both vCPUs, not "one CPU plus a hypervisor that thinks it launched two".  (The
`set N` probe is 6 bytes; a 33-character command does not fit the i8042 queue
in one injection, which is why the first three runs could not show this.)

The byte-level evidence, identical in all four runs (`com2_<tag>.out`):

```
CPU1: SIPI vec=0x87 -> launch (activity=3 waitSipi=1 apState=0 sipiPark=1)
VM86 dt: SIPI guest LGDT at rip=0x28 addr32=0 ea=0x68 -> dsbase+ea=0x87068 limit=0x47 base=0xBF9EB000
CPU1: SIPI vec=0x01 -> launch (activity=3 waitSipi=1 apState=1 sipiPark=0)
EXC#4 cpu1 vec=13(#GP) rip=0x65F ... cs=0x100 rflags=0x30006
VM86 dt: SIPI guest LGDT at rip=0x661 addr32=1 ea=0xC -> dsbase+ea=0x100C limit=0x3F base=0x1018
         (16-bit decode would read 0x2000: limit=0x0 base=0x0)
EXC#5 cpu1 vec=13(#GP) rip=0x668 ...
EXC#6 cpu1 vec=6(#UD) rip=0xFFFFF801AD6BAA61 ... cs=0x10     <- CPU1 is in 64-bit ntoskrnl
```

That one line is the whole defect and the whole fix in one measurement: the
guest's pseudo-descriptor is at linear 0x100C with **limit 0x3F, base 0x1018**
(a 8-entry GDT right after the pseudo-descriptor - selector 0x20 is index 4),
and the pre-v36 decode would have read linear 0x2000, i.e. **limit 0 base 0**.

CPU1 after the trampoline: `EXC#6 cpu1 vec=6(#UD)` at `0xFFFFF801AD6BAA61`
(ntoskrnl, CS 0x10 = 64-bit) and then, for the rest of the boot, per-CPU
`rip-sample#N cpu1 tag=6` windows - the exception sampler that counts emulated
SSE4.2 instructions.  Its last window is `#350000` (wL1) / `#300000` (wL2,
wL3) versus `#400000` on CPU0: **CPU1 carried 43-47 % of the kernel's
emulated-instruction load for the whole boot**, which is what "two processors"
means in this guest.

Total `rip-sample` lines carrying `cpu1`: 56 / 43 / 43 (v35wL1: 0 - CPU1 never
took a single exception after the trampoline, because it was parked).

Shell: the screen reaches the WinPE desktop + `cmd.exe - startnet.cmd` console
and the prompt, with `wpeinit` finished.  In the three contended runs that took
~1707 s; in `sipi_wL4` (machine quiet) it took ~1240 s.  The 1.65x difference
between the two is **not** a property of this fix: the first three guests ran
at 0.083x emulated speed because a 4-way `build.py` was running on the same
host throughout that pool (the other agent in this session confirmed it and has
since stopped building during runs; v35's own 3-worker runs measured 0.22x,
`sipi_wL4` measured 0.22x with the machine to itself).  The guest-side
milestone is binary and it was reached 4/4; wall time is not comparable across
arms.

### 6.2b KAT

`sipi_kat` (diag image, OVMF, 2 CPUs) prints, in order:

```
[Sse42Hv] KAT AP-HLT-park ownership: PASS (6/6: state 0/1/2 parkable, state 3 and retired never)
[Sse42Hv] KAT VM86 descriptor-table operand decode: PASS (12/12: 16-bit [disp16]/[bx+si]/[bp+di+d8]/[bp+d16],
          32-bit [disp32]/[esi]/[SIB+d8]/[SIB+d32]/[ebp+d32], mod=3 rejected)
[Sse42Hv] KAT EFER fallback (PG=0 mask, shadow retained): PASS (6/6)
[KAT] === Summary: 126 passed, 0 failed ===
```

126/0 is the v34/v35 count, unchanged; the new decoder KAT is the additional
12/12 line and refuses to launch the guest on failure (it did exactly that on
its first run, when a wrong SIB byte in my own test vector made it fail - see
`tmp/kat_vector_bug_com2.txt`).

### 6.3 The two other surfaces, re-measured

**2-CPU S3 (`cf7a3da`, `rip=0xFF65`): unchanged, and now positively explained.**
Two arms, both on the fixed build: `sipi_s3p2` (stopped at the WAKE-OK marker,
`wall=172.2 s`) and `sipi_s3p2b` (same rig with the stop marker disabled so it
runs the full 300 s, `wall=300.1 s`, 98,000 exits).  Both reach
`S3INIT: WAKE-OK` **and both reproduce the identical fault** that `v35s3p2`
shows (`triple_fault=1` in both `RESULT.json`):

```
*** GUEST TRIPLE FAULT *** rip=0xFF65 rsp=0x94020 cr0=0x80050033 cr3=0x3FB61000 cr4=0x20B0
  VMCS rip=0xFF65 cs=10 ar=A09B base=0x0 cs.l/d=1/0
  faulting insn @0xFF65: 07 00 00 00 07 00 00 00 00 00 00 2E 08 00 00 A2
  GDTR base = 0x8E030   GDTR limit = 0x1F
  IDTR base = 0x0       IDTR limit = 0x0
```

and the new evidence line shows **the S3 wake stub's own descriptor-table
instructions are decoded correctly** on the fixed build:

```
VM86 dt: SIPI guest LIDT at rip=0x102D addr32=0 ea=0x60 -> dsbase+ea=0x8E060 limit=0x0 base=0x0
VM86 dt: SIPI guest LGDT at rip=0x1033 addr32=0 ea=0x30 -> dsbase+ea=0x8E030 limit=0x1F base=0x8E030
```

So: the stub's GDT is published (the fault dump's GDTR 0x8E030/0x1F *is* the
0x8E030/0x1F the instruction asked for), and the LIDT the same stub executes
addresses a pseudo-descriptor whose six bytes at 0x8E060 are **all zero** -
i.e. the guest asks for IDTR base 0 / limit 0, which is why the first exception
at 0xFF65 cannot be delivered.  The descriptor-table decode is therefore not
the S3 defect, and the fix changes nothing there (measured, not presumed).  What
is wrong is *where the wake guest jumps*: RIP 0xFF65 with CS.L=1 holds data, not
code, so the fault is a wake-vector/stack-value problem in the S3 relaunch - a
different mechanism in the same family (an AP lost while our VM86 leave is in
effect).  The 1-CPU S3 rig is green: `sipi_s3c1`, `S3INIT: WAKE-OK`, 1 CPU,
`/init`, `triple_fault=0`, 104,000 exits.

**x2APIC AP loss: unchanged, and it never reaches the fixed code.**
`sipi_x2` boots Linux with the x2APIC profile and reaches `/init` @27.55 s with
`x2apic: enabled by BIOS` / `APIC: Switched APIC routing to: physical x2apic`,
and `smp: Brought up 1 node, 1 CPU` @17.52 s - the same 17.5 s as the archived
`v33x2`/`v34x2`/`v35x2` arms.  The driver's log for that rig contains **no
`SIPI vec=` line at all**, and that line is `DEBUG_ERROR` so a prod image would
print it: the AP is never launched through the sender-side SIPI path, so no
VM86 guest ever executes an LGDT/LIDT there and the decoder cannot be involved.
This is a SIPI-delivery/interception defect under x2APIC (the guest's IPI path
does not reach `HandleSipi`), not a descriptor-table one.

## 7. What was not exercised

- Real hardware: none of this round.  The fix is validated on the emulated
  Core-2-Penryn/Bochs model only.
- The `mov cr0` PE=1 state we present *after* the leave: CS AR 0x9B / limit
  0xFFFF / base = vector<<12 and SS/DS/ES AR 0x93 are unchanged from v35 and
  are what the guest expects; only the GDTR was wrong.  Segment limits/bases
  are not re-derived from a descriptor (a real `MOV CR0` from real mode also
  keeps the cached 64 KiB segments), so this is faithful, but it is not
  independently measured.
- VM86 LIDT from a SIPI guest: still written live into the VMCS IDTR (the
  `GuestVm86Mode` shadow/defer path is deliberately not used for SIPI guests).
  No guest in this round does it; a SIPI stub that LIDTs a *protected-mode* IDT
  before `mov cr0` would still break VM86 exception delivery.  Pre-existing,
  unchanged, and specifically not fixed here.
- SGDT/SIDT with a 0x67-prefixed operand: the decode is fixed and KAT-pinned,
  but no rig in this round executed that encoding.
- SIB addressing in a real guest: KAT only (no stub uses it).
- The 2-CPU S3 `0xFF65` fault and the x2APIC AP loss are diagnosed, not fixed.
- Windows boot on 2 CPUs: **guest-declared** in `sipi_wL4`
  (`NUMBER_OF_PROCESSORS=2`, four times); in the `wL1..wL3` arms the console
  appeared too late for the 33-character probe to fit the i8042 queue, so those
  three carry only the driver-side CPU1 evidence (sampler windows, no fault).
- Wall-clock comparability: the three `wL1..wL3` arms ran at 0.083x emulated
  speed under a foreign build; only `sipi_wL4` (0.22x, quiet) is comparable to
  the v35 numbers.  No timing claim is made from the contended arms.

