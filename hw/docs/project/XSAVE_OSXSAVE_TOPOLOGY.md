# XSAVE/OSXSAVE advertisement, CPUID.0BH topology, and the VM86 snapshot audit

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-11-30 (round 4).  Repo `work/Sse42HvDxe`.  The work was done in the
isolated worktree `work/Sse42HvDxe_xsave` on top of `e22d8e4`:

| commit | contents |
|---|---|
| `cae9592` | the XSAVE/OSXSAVE + CPUID.0BH change and the VM86/CR4 read-shadow audit fix |
| `eeb06dc` | diagnostic-only: the sibling KD work's `SSE42HV_POST_EBS_TRACE` (default **0**) applied so the WinPE run can localise the post-ExitBootServices stop |

The shared tree still carries another agent's uncommitted KD edits; none of
this work touches them, and the commits above are the reviewable unit.

## 1. What the guest sees now

Everything below is produced by `Cpuid.c` on every CPUID exit (CPUID always
VM-exits in non-root), except `XCR0` and the CR4/XCR0 writes, which are the
`Xsave.c` emulator.

| leaf / sub-leaf | value | note |
|---|---|---|
| `CPUID.0` | `EAX = 0x0D`, `EBX/ECX/EDX = "GenuineIntel"` | maximum basic leaf raised from the host's `0x0A`; without it a guest that sizes its walk from CPUID.0 never asks for 0xB/0xD |
| `CPUID.1:ECX` | bit 26 XSAVE **set**; bit 27 OSXSAVE **= guest CR4.OSXSAVE**; bits 19/20/23 set; bit 5 VMX, 22 MOVBE, 25 AESNI, 1 PCLMULQDQ, 30 RDRAND cleared; bit 21 x2APIC, 31 HYPERVISOR set | OSXSAVE is re-derived on **every** call from `VMCS_CR4_READ_SHADOW` (`VmxGetGuestCr4View`), never a constant |
| `CPUID.0D.0` | `EAX=0x3`, `EBX=0x240`, `ECX=0x240`, `EDX=0` | x87 + SSE only; 576-byte standard area |
| `CPUID.0D.1` | `EAX=0x1`, `EBX=0x240`, `ECX=EDX=0` | XSAVEOPT (implemented by `XsaveSave`); XSAVEC/XGETBV(1)/XSAVES stay clear |
| `CPUID.0D.n`, n>=2 | all zero | |
| `CPUID.0B.0` | `EAX=0`, `EBX=1`, `ECX=0x100`, `EDX=x2APIC ID` | SMT level, one thread per core |
| `CPUID.0B.1` | `EAX=4`, `EBX=<present vCPUs>`, `ECX=0x201`, `EDX=x2APIC ID` | Core level, one package |
| `CPUID.0B.n`, n>=2 | `EAX=EBX=0`, `ECX=n`, `EDX=x2APIC ID` | type 0 terminates the walk |
| `CPUID.0C` | all zero | reserved leaf; must not echo the host's highest leaf |
| `XCR0` | reset `0x1`; `XSETBV(0x3)` accepted; `XSETBV` of `0x4`/`0x8` (`#GP`) | AVX state is refused, not silently masked |
| `CR4.OSXSAVE` | guest writes 1 -> reads back 1; the real `VMCS_GUEST_CR4` keeps it 0 | CR4_FIXED1[18]=0 on a Core 2; the bit lives only in the read shadow |

`EDX` of leaf 0BH comes from `ApicCpuApicId()` - the same per-vCPU source as
the x2APIC ID MSR 0x802 - so the topology leaf and the MADT/type-9 entries the
driver publishes cannot disagree.

## 2. The audit item: `VmxEnterVm86RealMode`'s snapshot under shadow paging

**Question (expert claim 2, sibling half):** when the guest clears `CR0.PE`
while `ShadowPaging` is TRUE, does `VmxSnapshotLongMode()` capture the
shadow-paging identity CR3 / the faked CR0 instead of the guest's real state,
and would `VmxLeaveVm86RealMode()` then restore the wrong thing?

**Verdict: the capture is real and it is the faked state, but the real-field
restore is correct and required; what was wrong is that the same faked values
were also published as the guest's read shadows.**  Proof, from the code at
`cae9592` (`VmxExit.c`):

1. The CR0-write handler merges the guest's value into the *real*
   `VMCS_GUEST_CR0` and then executes
   `CurGuestCr0 |= CR0_PE | BIT31;` (`SSE42HV_SHADOW_PAGING`).  Therefore, at
   the moment `VmxSnapshotLongMode()` runs, `VMCS_GUEST_CR0` **always** has
   PE=1 and PG=1 - it is the faked CR0, never the guest's PE=0/PG=0 write.
2. `VMCS_GUEST_CR3` is the identity `Pdpt32Phys`/`Pml4Phys` exactly when
   `ShadowPaging` was already armed by an earlier PG=0 write; otherwise it is
   the guest's own CR3.  So the "identity CR3 captured" half is true only in
   that order of events.
3. `VMCS_GUEST_CR4` at that point is the real CR4: PAE is forced while
   `ShadowPaging`, VMXE is set (host state), and **OSXSAVE is always 0**
   because it is host-owned in `VMCS_CR4_GUEST_HOST_MASK`.
4. `Vm86SavedEfer` is *not* a VMCS read: it is `Ctx->GuestEfer`, the software
   shadow (guest's LME view).  This half was already correct.

Restoring `Vm86SavedCr0/Cr3/Cr4` into the real VMCS fields is therefore not a
bug: the real CR0 must keep PG=1 (`CR0_FIXED0`, no Unrestricted Guest) and the
real CR3 must stay identity while `ShadowPaging` remains armed - the guest's
page-table base is kept in `Ctx->ShadowCr3` and is committed by the next
`CR0.PG=1` write.  Restoring the snapshot is what keeps VM entry legal and the
illusion coherent.  The defects were on the guest-visible side:

* the same faked CR0 was written to `VMCS_CR0_READ_SHADOW`, so after the thunk
  the guest read back PE|PG=1 although it had just written PE=1 (typically
  PG=0) - and, inside VM86, `mov r,cr0` reported PE=1 instead of real mode's
  PE=0;
* the faked CR4 (OSXSAVE=0) was written to `VMCS_CR4_READ_SHADOW`, so a guest
  that had virtual OSXSAVE=1 read it as 0 after any thunk, contradicting
  `CPUID.01H:ECX[27]` (which now follows that shadow);
* a CR4 write inside VM86 was masked by `CR4_FIXED1` before being stored in
  the read shadow, dropping OSXSAVE there as well.

**Fix (`cae9592`):** the snapshot now also saves the two read shadows
(`Vm86SavedGuestCr0/Cr4`); VM86 entry installs the guest's own view into the
read shadows while the real fields keep the forced bits; the leave path takes
the CR0 value the stub actually wrote (`RequestedCr0`), merges CD/NW exactly as
`HandleCrAccess` does, and restores the CR4 view from entry.  The VM86
privileged `MOV CR4` handler stores the guest-requested value (minus VMXE) in
the shadow while the real field stays masked.  The SIPI VM86/protected launch
paths and the S3 wake path likewise keep the trampoline's OSXSAVE request in
the read shadow (the real field cannot carry it).  The real-state restore is
unchanged, so the illusion and `ShadowCr3` commit keep working.

Every leave prints one bounded evidence line:

```
[Sse42Hv] thunk: left VM86, long-mode state restored
  (cr0.real=0x... shadow=0x... requested=0x... cr4.shadow=0x... shadowPaging=... cr3=0x...)
```

so a rig run can confirm that `shadow` equals what the stub wrote, not the
forced PE|PG.

## 3. Why the XSAVE advertisement needed more than a CPUID bit

The expert warning was correct and the code had exactly the bug: the
`EmulatorCheckXmmGuards()` XMM/XSAVE guard read `VMCS_GUEST_CR4` - the real
field, whose OSXSAVE is host-owned and therefore **always 0** on this host.
Advertising XSAVE without fixing that would have produced the worst outcome:
guest sets CR4.OSXSAVE, reads 1 back, CPUID agrees, and every `XGETBV`/`XSAVE`
still `#UD`s.  The guard now reads the guest CR4 view (`VmxGetGuestCr4View`,
`Emulator.c`).  Every other `CR4_OSXSAVE` site was audited:

| site | state after the change |
|---|---|
| `Vmx.c` setup | OSXSAVE stays in `VMCS_CR4_GUEST_HOST_MASK`; the real `VMCS_GUEST_CR4` never gets it; the initial read shadow is 0 |
| `VmxExit.c` CR4 write handler | already reflected the guest's write into the shadow; comments corrected, behaviour unchanged |
| `VmxExit.c` VM86 `MOV CR4` handler | was masking the write before storing it in the shadow; now stores the guest's value (VMXE removed) |
| `VmxExit.c` VM86 snapshot/leave | read shadows now snapshot/restore the guest view (section 2) |
| `Sipi.c` (VM86 and protected AP launch) | read shadow carries the trampoline's OSXSAVE request |
| `S3Resume.c` (wake VM86 guest) | real/mask unchanged; the OS trampoline's own CR4 writes are reflected by the handlers above |
| `Emulator.c` guards | **fixed**: guest view, not the real CR4 |
| `Xsave.c` | no `CR4_OSXSAVE` test; RFBM comment corrected (`OSXSAVE` is now a real guest bit) |

`XSETBV`/XGETBV remain emulated from the `#UD` path (the host has no XSAVE
instructions), and `XSETBV` rejects any bit outside XCR0 mask 0x3 with `#GP`.

## 4. Verification

### 4.1 Linux — no regression, and Linux really uses the new state

Final Linux driver `bochstest/Sse42HvDxe_xslin2.efi` (commit `8a70999`,
`PcdSse42HvLinuxDropIoApic=TRUE`), containers built with the same Lifeboat
kernel the sibling's green b4 runs use (`tmp/lifeboat_kernel.efi`, sha256
`328E60C8…`) plus, for S3, the 2,013-byte `n_initrd.gz`.

| rig (tag) | wall | exit | result |
|---|---|---|---|
| OVMF, 2 CPUs (`xsovmf2`) | 93.4 s | -1 (marker) | `x2apic: enabled by BIOS` + `System requires x2apic physical mode` + `physical x2apic`, `smp: Brought up 1 node, 2 CPUs`, `Run /init`, **KAT 79/79**, `S3 ARMED` (2 CPU), MADT **2 type-9**, 0 resets / 0 VM-entry failures / 0 panics |
| Clover, 2 CPUs (`xsclover2`) | 114.9 s | -1 (marker) | `smpboot: Total of 2 processors activated (799.51 BogoMIPS)`, `Run /init`, **KAT 79/79**, `S3 ARMED (wake chain)` 2 CPU, MADT **2 type-9**, check_CR0 0, gate 0, resets 0 |
| Clover, 1 CPU, S3 (`xss3c`) | 181.9 s | -1 (marker) | `S3INIT: WAKE-OK (suspend returned 0x3)` + `ALIVE after resume`, **KAT 79/79**, `S3 ARMED` (1 CPU, stub page 0x84000), MADT **1 type-9**, Bochs `ACPI control: suspend to ram` + `S3 resume will start at firmware waking vector 0x00084000` + `cpu reset: S3 resume`, 0 resets |

The KAT total grew from the previous 76 to **79** and all three new KATs pass
in every run:

```
[KAT] PASS CPUID_XSAVE_OSXSAVE
[KAT] PASS CPUID_LEAF_0D
[KAT] PASS CPUID_LEAF_0B
[KAT] === Summary: 79 passed, 0 failed ===
```

Linux *uses* the newly advertised state, which is the proof that the whole
path works end to end (CPUID exit -> CR4 write trap -> read shadow -> CPUID
0DH -> XSETBV -> XSAVE/XRSTOR emulation):

```
x86/fpu: Supporting XSAVE feature 0x001: 'x87 floating point registers'
x86/fpu: Supporting XSAVE feature 0x002: 'SSE registers'
x86/fpu: Enabled xstate features 0x3, context size is 576 bytes, using 'standard' format.
```

`Enabled xstate features 0x3` can only appear after `cr4_set_bits(OSXSAVE)`
followed by a successful `XSETBV(0x3)`; with the old `EmulatorCheckXmmGuards`
(real-CR4 read) that XSETBV would have `#UD`-ed and the kernel would have
stopped.  The context size 576 comes straight from CPUID.0DH:EBX, and the two
"Supporting XSAVE feature" lines from CPUID.0DH.0:EAX = 0x3.  No AVX state is
claimed (CPUID.7 AVX is still hidden).

### 4.2 The regression the S3 rig found - and fixed (`8a70999`)

The first 1-CPU S3 attempt with the new driver (`xss3`, 208.4 s) did not reach
the S3 program: the kernel panicked in `copy_fpstate_to_sigframe+0xbc`
(`Oops: Bad pagetable: 0009`, CR2 = the user signal-frame address, faulting
instruction `48 0F AE 27` = `xsave64 [rdi]`).  The `#PF(RSVD)` came from this
driver's own page-table walker (`GuestMemory.c`), which treated PTE bits 62:52
as reserved.  Those are the *available* bits - the processor ignores them, and
Linux stores `_PAGE_SOFT_DIRTY` (bit 55) and its other software flags there -
so advertising XSAVE made every emulated `XSAVE` into a user signal frame
inject a spurious `#PF(RSVD)`.  Fixed by checking only the physical-address
field (above MAXPHYADDR) and NX-with-`EFER.NXE=0`; commit `8a70999`.

After the fix, an S3 attempt with the `n_bz.bin` kernel (`xss3b`) no longer
panicked, but that particular kernel never unpacked the external initrd
(no `Unpacking initramfs`, `/init` stayed the built-in `init.sh`), so the S3
program did not run.  The green `xss3c` run above uses the Lifeboat kernel
that the sibling's own green b4 S3 run uses; its log shows the expected
`Unpacking initramfs...` and then the `S3INIT:` sequence.

### 4.3 Windows — no new stage, and the stop is *not* the kernel

Build: `bochstest/Sse42HvDxe_xst.efi` - commit `8a70999`, production PCDs
(`LinuxDropIoApic=FALSE`, S3 armed), plus `SSE42HV_POST_EBS_TRACE=1` for this
run only (the sibling's diagnostic, default 0).  Container `lb_xst.bin`
(hv only).  Rig: `bc_w_disk1.txt` (1 CPU), `winpe_usb4.img` (UEFI BCD, kernel
debug enabled by the KD work), 480.1 s, budget exhausted, exit -1,
com1 105,894 B / com2 47,601 B / Bochs log 1,339,026 B, 0 resets, 0 PANIC,
0 VM-entry failures.

**Windows-side evidence of a new stage: none.**  There is no Windows text on
COM1 (the 12 `FATAL ERROR - RaiseTpl` lines are identical to the pre-change
1-CPU baseline and come from the firmware), the 80x25 text screen is
unchanged (2,025 B, same as baseline), there are no KD packets (COM1's
non-ASCII bytes are all ANSI escapes; COM2 has no `KDPC`/packet leader and
only 25 non-ASCII bytes), and no VGA frame was captured (the instrumented
Bochs did not emit `BX_VGA_RGB` in this run - a capture-side failure, not a
guest state; the text screen dump is unchanged).

The post-EBS trace does, however, correct the picture of *where* it stops:

* `ExitBootServices callback FIRED`, then 160 `POSTEBS` exits are captured
  (the trace budget);
* exit 1: `rip=0x1FE324F cr3=0xBFC01000` (winload inside a firmware call);
* exits 2..11: `cr3=0x1AD000` - **winload's own page tables** - at loader RIPs
  `0x221C179`, `0x21891A7`, `0x221C04E`, `0x221C057`, with the CR0 changing to
  `0x80050033`;
* exits 12..160: 149 of them are the same `RDMSR` at `rip=0x1FE2936`;
* after that the guest stops exiting: the last exit histogram is `exits=76000`
  with `31=16059`, `0=14717`, `10=25547`, `28=13786`, `32=2798` - the
  pre-change 1-CPU baseline (`b3c`) ended at the same `exits=76000` with
  `31=16040`, `0=14694`, `10=25557`, `28=13810`, `32=2800`.

So on **1 CPU `ExitBootServices` does return to the loader** (it is only on
2 CPUs that the sibling's b4 trace shows the firmware AP-parking hang inside
ExitBootServices), and the stop is in winload's post-EBS handoff - a `RDMSR`
poll loop in the loader - not in the kernel and not in `HalpSetupAcpiPhase0`.
The CPUID.0BH/0DH change did not move this: the exit mix is within 0.2% of the
baseline and the boot still ends at the same point, with the kernel never
entered (a kernel that had started would produce thousands of CR3/MSR/CPUID
exits, and there are fewer than 2,000 exits after EBS).

Verdict for the expert hypothesis: synthesizing leaf 0BH was the right thing
to do for a conforming CPUID walk, but it is **not** the explanation of the
WinPE silence - the kernel (and therefore hal.dll) is never entered on either
CPU count.  The remaining Windows blockers are (a) OVMF's ExitBootServices AP
parking on 2 CPUs (firmware INIT/SIPI ownership; AP dies at `0xBF5E4046`), and
(b) a post-EBS stop inside winload on 1 CPU.  Both are outside this change and
need their own fix.

## 5. Artifacts

| file | size | sha256 |
|---|---|---|
| `bochstest/Sse42HvDxe_xst.efi` - WinPE run, production PCDs + POST_EBS_TRACE=1, commit `8a70999` | 287,552 B | `2B16DDB219A553F17EA7E31547F69EB85367E68927A7E93078CA311ADAF7738D` |
| `bochstest/lb_xst.bin` - WinPE container (hv only) | 287,568 B | `F72E4FDE59DFBF8002ADCCB13C357A3E91BBE124176970F8FD883057311D45B6` |
| `bochstest/Sse42HvDxe_xslin2.efi` - final Linux driver (`LinuxDropIoApic=TRUE`), commit `8a70999` | 286,560 B | `E08DCE0856F72D7BEC997C028C44DA3E9EF9C2866F27FA765D2A0E1EB2A8D796` |
| `bochstest/lb_xsln3.bin` - Linux 2-CPU container (hv + Lifeboat kernel) | 34,984,816 B | `267D413853C1B041BF606E591656F3D1D670169005022CAAAED87522578A3264` |
| `bochstest/lb_xsls3c.bin` - Linux 1-CPU S3 container (hv + kernel + 2,013 B S3 initrd) | 34,986,829 B | `94EB8DA20588D454E776EC84A359683EE43DC819637133805B4A1D127A6CEA72` |
| `bochstest/Sse42HvDxe_xs.efi` - earlier production build, commit `cae9592` (predates the walker fix) | 286,656 B | `A9F32EC34655C63FC1448924E7ACC810F2096ADC12FE28A938E3EDDCF51E7990` |

Run records (wall time + exit code + budget state beside every log):
`bochstest/wpe_xs1.meta.txt`,
`bochstest/run_p_Ovmf_xsovmf2.meta.txt`,
`bochstest/run_p_Clover_xsclover2.meta.txt`,
`bochstest/run_p_Clover_xss3c.meta.txt` (green), plus
`run_p_Clover_xss3.meta.txt` (the panic that exposed the walker bug) and
`run_p_Clover_xss3b.meta.txt` (no-initrd kernel variant).
Copies and hashes also in `out/xsave/` (`SHA256SUMS.txt`).
