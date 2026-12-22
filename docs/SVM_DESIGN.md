# AMD-V (SVM): the second backend

> **Current state.**  **One image carries both back-ends** (the AMD-V back-end
> is compiled in unconditionally; there is no build switch for it) and the CPU
> gate selects one at runtime from the
> CPUID vendor string (`hw/platform/Sse42HvBackend.h`, `ShouldRunHere()` in
> `hw/platform/DxeMain.c`).  The SVM backend installs on an AuthenticAMD CPU
> with usable AMD-V; the shipped profile contains **8** SVM instructions (three
> `vmrun`, `vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi`).  What the gate does
> not do is *run* it on the wrong vendor: `SvmEnable()` refuses by name unless
> SVM is the selected backend, and `VmxInitializeForCpu()` refuses unless VT-x
> is.  Bochs proves both directions (`rig.yml` `boot-amd`; logs
> `docs/logs/two-model-*.txt`).  **It is still Bochs-only**: no K8/K10 board has
> run it.  Real Linux 6.10.14 guests boot under SVM in Bochs - the required
> `boot-linux-amd` arm (2 CPUs, the OS starts its own AP) and
> `boot-linux-amd-s3` (the full S3 cycle) - and the required WinPE S3 / AMD-V
> cell passes all five stages (2-CPU WinPE, console, marker, `NPROC=2`, the
> guest's own S3 ladder journal).  The image copy is made once, at the very
> first instruction of the driver entry (`VmxHostRelocateSelfEarly`), and the
> driver runs from it; `SvmHostPrepare()` only builds this backend's identity
> page tables (`SvmHostAdoptImageCopy()` records the bases before the copy), so
> the copy-sync manifest and `SvmHostSyncScalar` call sites are identity
> operations.  Status: [`docs/CAPABILITIES.md`](CAPABILITIES.md); the gate:
> [`docs/CI.md`](CI.md), "the one-image gate" and "the two-model arm".  The
> phase sections below are the design and the round records that produced the
> current state; they describe the tree as it stood in their round and are not
> current build policy.  The AMD-V back-end is always compiled in: the old
> `SSE42HV_SVM_LAUNCH` flag is removed and there is no supported build with the
> back-end compiled out or disabled.

This document is the design and the honest plan, not a claim of support.
It answers four questions:

1. What changes when the container around the product is SVM instead of VMX?
2. How much of this repository is actually reused?
3. What would it cost to finish, and why is the second backend cheaper per
   line than the first?
4. What does the pinned Bochs do today, and what would a harness patch need?

The product is the instruction emulator (SSE4.1, SSE4.2, POPCNT, CRC32,
XSAVE, the KAT battery). It is CPU-agnostic and does not change. The backend
is the container: how a guest is entered, how its state is saved, how exits
are dispatched, and how the host is restored. That container is what this
branch starts to twin.

---

## 1. The target parts, and why they are not "a Wolfdale with a different name"

| | **K8 rev F** (Windsor, Orleans, Brisbane, Tyler; 2006-2007) | **K10** (Barcelona/Phenom/Athlon II; 2007-2009) | Wolfdale/Penryn (reference) |
|---|---|---|---|
| CPU family / model | 0xF / 0x40-0x6F | 0x10 / 0x00-0x0A | 6 / 0x16-0x17 |
| AMD-V (SVM) | **yes** (`CPUID.80000001H:ECX[2]`) | **yes** | n/a |
| Nested paging (NPT) | **no** | **yes** (feature bit; first K10 revisions that advertise it) | n/a |
| NRIP save / decode assists | **no** | **no** | n/a |
| POPCNT | **no** | **yes** | **no** |
| SSE4.1 / SSE4.2 | **no / no** | **no / no** | SSE4.1 only |
| Long mode | yes | yes | yes |
| Unrestricted guest (VT-x term) | n/a - SVM runs real mode natively | n/a | **no** |

Two consequences drive the whole design:

* **No NPT on K8 rev F.** With SVM and no NPT, a guest executes with its own
  `CR3` pointing at real page tables, exactly as on the VT-x path. The
  `CR0.PG` illusion ("shadow paging") that this project already ships is not
  a workaround that can be dropped: it is the isolation architecture. The
  guest must be prevented from walking host page tables, and the identity
  map / remembered CR3 / forced PG state machine is the tested answer.
* **No NRIP and no decode assists.** VT-x hands the VMM the intercepted
  instruction's length in a VMCS read-only field. K8 and K10 do not. On every
  intercept that must be stepped over (CPUID, MSR, I/O, HLT after handling,
  ...), the SVM dispatcher has to decode the instruction itself. This is the
  single largest new piece of C in the backend and the one most likely to
  consume debugging time.

SVM is also *better* in two places the VT-x path had to work around:

* a guest may run with paging off and in real mode natively, so the 16-bit
  SIPI trampoline interpreter and the VM86 thunk are not architecturally
  required (they must stay until the SVM equivalents are proven);
* the guest's `EFER.SVME` bit is set in the VMCB and the CPU does the
  EFER switch on entry/exit, so the VT-x `IA32_EFER` MSR-load list machinery
  disappears.

âš ï¸ On K8/K10, `EFER.SVME` **must be 1 in the VMCB guest state** or VMRUN
fails with `VMEXIT_INVALID`; the guest therefore always sees SVME=1. This is
an architectural requirement, not a bug; see the AMD APM and the KVM
nested-SVM tests ([KVM unit test thread](https://kernel.googlesource.com/pub/scm/virt/kvm/kvm-unit-tests/+/refs/heads/svm%5e%21)).

---

## 2. The mapping table

Each row is a VT-x construct, its SVM replacement, and the consequence for
this codebase.

### 2.1 The required rows

| VT-x | SVM | Consequence |
|---|---|---|
| **VMCS** via `vmread`/`vmwrite`, field IDs, revision ID | **VMCB**: one 4 KiB page, control area `0x000-0x3FF`, save area `0x400-0x7FF` | Every field access becomes a typed load/store. The 709 `VmxRead`/`VmxWrite` call sites in `hw/vmx/VmxExit.c` need a field-mapped twin, but that twin is *cheaper*: no instruction, no VMfailValid, no capability MSR. A packed C structure with `STATIC_ASSERT`s (as in `hw/svm/Svm.h`) is the whole accessor layer. |
| `CR4.VMXE` + `VMXON` / `VMXOFF`, VMXON region, revision ID | **`EFER.SVME`** (MSR `0xC0000080` bit 12), plus **`VM_CR.SVMDIS`** (MSR `0xC0010114` bit 4) | Enable is one RDMSR/WRMSR pair. No root region, no revision check, no `VMfailInvalid`/`VMfailValid` distinction. Firmware can veto with `VM_CR.SVMDIS` (and can lock it) - a new, named refusal reason. Disable must restore the saved EFER, because the OS/firmware inherits it. |
| `VMLAUNCH` / `VMRESUME` (and the launch-vs-resume state) | **`VMRUN`** | One instruction and no state distinction. `VMRUN` takes the VMCB physical address in `RAX`; there is no "invalid guest state" instruction-error field (a bad VMCB becomes `VMEXIT_INVALID`). A failed launch is harder to diagnose, not easier - budget debugging time for exactly this. |
| `VMCALL` | **`VMMCALL`** | Different opcode and different exit code (`0x81`, not 18). Only legal in a guest with SVME; executing it in root is a `#UD`, so the existing VMCALL uses are not a drop-in translation. |
| `EXIT_REASON` (VMCS read-only field) | **`EXITCODE`** at VMCB `0x070` (64-bit) | Different numbering and a different set: CPUID is `0x72` (VT-x 10), HLT is `0x78` (VT-x 12), `#UD` is exception `0x40+6 = 0x46` (VT-x 0), I/O is `0x7B` (VT-x 30), NPF is `0x400`. The dispatcher is rewritten, not translated. `EXITINFO1`/`EXITINFO2` replace the exit qualification and have per-exit encodings. |
| MSR bitmap, I/O bitmaps A/B (4 KiB each, 1 bit) | **`MSRPM`** (8 KiB, **2 bits per MSR**, three ranges) and **`IOPM`** (8 KiB, 1 bit per port) | The encoders are different: MSRPM has a read and a write permission bit per MSR (`00` = intercept both, `01` = intercept writes only, ...); IOPM is one bitmap, not an A/B pair. The policy (which MSRs/ports to trap) survives; the encoder and the bitmap plumbing do not. The `PM1a_CNT` S3 trap is a one-bit set in IOPM instead of a VMX I/O bitmap write. |
| VPID | **ASID** (VMCB `0x058`) | ASID 0 is the host and is illegal for a guest. There is no VPID capability MSR; allocate a nonzero ASID per vCPU and use `TLB_CONTROL`. On K8 the TLB is not flushed by ASID on every exit, so the software must reason about it. |
| EPT | **NPT** (`NestedCtl` bit 0 at `0x090`, `NCR3` at `0x0B0`, `NPF` exit `0x400`) | **Absent on K8 rev F.** The shadow-paging design carries over unchanged. On K10 the VMCB field exists and is the feature bit's job to advertise, but the first SVM milestone must not depend on it. |
| Park VMCS (one per AP) | **Park VMCB** (one per CPU) | The idea survives; the state machine does not. VT-x's `WAIT_FOR_SIPI` guest activity state has no SVM twin, and SVM has no SIPI intercept at all. The AP park must be redesigned (see §2.2, SIPI row). |

### 2.2 The rows the table above does not cover, and why they matter

| VT-x | SVM | Consequence |
|---|---|---|
| **Host state in VMCS host fields** (`HOST_CR0/3/4`, host segments, `HOST_GDTR/IDTR`, `HOST_RIP/RSP`, `HOST_IA32_EFER`), plus VM-exit MSR load lists | **HSAVE page** named by MSR `VM_HSAVE_PA` (`0xC0010117`), plus the VMCB save area for the guest | VMRUN writes host state to the HSAVE page and `#VMEXIT` reloads it. The host block becomes a 4 KiB page whose contents are *written by hardware*, not by `VmsetupVmcsHost`. The EFER switch is automatic, so the VT-x `IA32_EFER` list code is deleted, not ported. The relocated-image work (`VmxHostPrepare`, `VmxHostVaToPa`) survives because `HSAVE.RIP` must point into the relocated copy. |
| Guest GPR file saved/loaded by VT-x entry/exit | SVM saves **only `RAX`, `RSP`, `RIP`**; `RBX`, `RCX`, `RDX`, `RSI`, `RDI`, `RBP`, `R8-R15` and all XMM registers are *not* saved | The exit trampoline is not a translation. It must swap 14 GPRs and 16 XMM registers around `VMRUN` and copy them to where the emulator expects `GUEST_CPU_STATE`. This is ~300-400 lines of assembly and a whole class of "host register leaked into the guest" bugs. |
| VM-exit instruction length (`VMCS_RO_EXIT_INSTR_LENGTH`) | **none** on K8/K10 (no NRIP, no decode assists) | New instruction-length decoder in the dispatch path. It can reuse the decoder primitives but must cover *every* intercepted instruction, not only the emulated SSE4.x ones. This is the largest new C surface. |
| VM-entry interruption info / VM-exit interruption info | **`EVENTINJ`** (`0x0A8`), **`EXITINTINFO`** (`0x088`/`0x08C`), **`INT_STATE`** interrupt shadow (`0x068`) | Different encoding; there is no "interrupt-window exiting" control. Virtual interrupts use `V_TPR`/`V_IRQ`/`V_INTR_*`. The existing interrupt-injection state machine needs a VMCB writer, and the shadow (`STI`/`MOV SS`) is software state, not a VMX control. |
| CR0/CR4 guest/host masks, CR3 load/store exiting | VMCB `CR read`/`CR write` intercept bitmaps (16-bit each at `0x000`/`0x002`) | Simpler masks, but the *policy* has to be re-expressed. The shadow-paging state machine (`CR0.PG` write -> install deferred CR3, `CR4.PAE` forcing) is guest-visible behavior and ports; the interception mechanism changes. |
| NMI exiting / interrupt-window exiting | NMI and INTR intercept bits + GIF (`CLGI`/`STGI`) | No NMI window; CLGI/STGI replace the root interrupt-window discipline. The S3/HLT park that relies on NMI protection has to be re-reasoned. |
| Preemption timer (diagnostic RIP sampling) | none | The reason-52 sampler has no SVM twin; a diagnostic loss, not a functional one. |
| `VMLOAD`/`VMSAVE`/`STGI`/`CLGI` | SVM-only | Not in the VT-x vocabulary. `VMLOAD`/`VMSAVE` move the FS/GS/KernelGS-base subset; `STGI`/`CLGI` own the GIF. These are new wrappers and new call sites. |
| VMX S3 script (`VMXON`/`VMPTRLD`/`VMLAUNCH` byte sequences in the ACPI S3 script) | SVM S3 re-arm (restore `EFER.SVME`, rebuild HSAVE/VMCB) | The *shape* (a private page below 1 MiB, a stub that runs after wake) survives; every instruction in it is SVM. This is a separate debugging cycle. |
| SIPI exit (reason 4), `WAIT_FOR_SIPI` activity state | **no SIPI intercept**; INIT intercept only; real-mode guests run natively (section 16.1.6) | The VT-x `hw/guest/Sipi.c` interpreter exists because a UG-less VMX guest cannot run real mode. SVM can. The interpreter can eventually be deleted for the SVM backend, but the AP parking protocol must be redesigned around INIT + host-side launch instead of a "wait for SIPI" guest state. Do not port `hw/guest/Sipi.c` line by line. |
| VM86 thunk | native VM86/compatibility-mode guest | Same argument as SIPI: the thunk was a VT-x limitation. Available simplification, not required for the first launch. |
| VMCS MSR store/load lists | VMCB fields / `VMLOAD`/`VMSAVE` | The `MSRExitStore/Load/EntryLoad` arrays disappear; EFER is automatic, FS/GS/KernelGS are `VMLOAD`/`VMSAVE` or VMCB fields. |

### 2.3 The VMCB layout this repository now pins

`hw/svm/Svm.h` defines the control area and save area as packed C structures
and asserts **every offset the driver uses**:

| field | offset | note |
|---|---|---|
| intercept CR read/write | `0x000` / `0x002` | 16 bits each |
| exception intercept | `0x008` | 32 bits, one bit per vector |
| instruction intercept | `0x00C` | 64 bits: APM word `00Ch` (vector 3) in bits 0-31, word `010h` (vector 4) in bits 32-63; the `014h` word (vector 5) is not used (section 16.1.6) |
| IOPM / MSRPM base | `0x040` / `0x048` | physical, page-aligned |
| TSC offset | `0x050` | |
| guest ASID | `0x058` | 0 is host, illegal for a guest |
| `EXITCODE` / `EXITINFO1` / `EXITINFO2` | `0x070` / `0x078` / `0x080` | written by hardware |
| nested paging control / NCR3 | `0x090` / `0x0B0` | NPT only |
| ES/CS/SS/DS/FS/GS | `0x400` step `0x10` | selector, attr, limit, base |
| GDTR/LDTR/IDTR/TR | `0x460` step `0x10` | same 16-byte record |
| CPL / EFER | `0x4CB` / `0x4D0` | |
| CR4/CR3/CR0/DR7/DR6/RFLAGS/RIP | `0x548`/`0x550`/`0x558`/`0x560`/`0x568`/`0x570`/`0x578` | |
| RSP / RAX | `0x5D8` / `0x5F8` | |
| STAR...CR2, PAT | `0x600`...`0x668` | |
| software GPR slots | `0x708`...`0x778` | AMD-defined in later layouts; reserved on K8/K10, usable as VMM scratch |

The 4 KiB structure is `STATIC_ASSERT`ed to `0x1000`, the control area to
`0x400`, the save area to `0x400`. A compiler that pads a field, or an edit
that moves one, fails the build rather than a K8.

---

## 3. The reuse inventory, with an honest split

The claim "most of the value is reusable" is true, but it is worth being
precise about what "reusable" means, because the backend's hard part is not
the number of lines.

### 3.1 What is CPU-agnostic and does not change

| subsystem | lines (approx.) | why it is vendor-neutral |
|---|---|---|
| Instruction emulator (SSE4.1, SSE4.2, POPCNT, CRC32, XSAVE, crypto) | `hw/emu/Emulator.c` 3,094 + `hw/emu/EmulatorSse41.h` 880 + `hw/emu/EmulatorSse41Fp.h` 1,151 + `hw/emu/EmulatorPcmpxstr.h` 291 | Operates on `GUEST_CPU_STATE` (spilled GPR/XMM) and a `GUEST_PAGING_STATE`; it never reads a VMCS field directly except through the state adapter below. |
| KAT battery and its tables | `hw/emu/EmulatorKAT.c` 8,203 + `hw/emu/EmulatorKATSse41.h` 7,369 + `hw/emu/EmulatorKATPcmpxstr.h` 4,227 + `hw/emu/EmulatorKATPopcnt.h` 251 + `hw/emu/EmulatorKAT.h` 256 | Same values, same instruction streams, same pass/fail labels. A KAT is a property of the emulator, not of the container. |
| Guest memory walker | `hw/guest/GuestMemory.c` 750, `hw/guest/GuestMemory.h` 147 | Takes CR0/CR3/CR4/EFER/CPL as a value structure. No VMX dependency (verified: zero `VmxRead` calls). |
| CPUID / MSR overlays | `hw/cpuid/Cpuid.c` 983 (1 VMCS access), `hw/guest/Msr.c` 2,517 (33 accesses, mostly policy) | The overlay logic (what the guest sees) is CPU-agnostic; the small state-fetch prologue is the adapter. |
| APIC, MADT, x2APIC, ACPI sleep | `hw/cpuid/Apic.c` 1,476, `hw/cpuid/MadtX2Apic.c` 1,608, `hw/s3/AcpiSleep.c` 2,031 | The guest sees an emulated interrupt controller regardless of the host VM extension; AVIC is absent on K8/K10, so the same emulation is the only option. |
| Graphics, panic, fonts, refusal record | `Sse42HvGfx*`, `Sse42HvPanic*`, `Sse42HvRefusal*` | Nothing here knows what a VMCS is. |
| Boot chain and product shell | DUET/Clover blobs, `hw/release/bootmenu`, install tooling, CI harness, SPI reader | 100% reusable; it boots whatever firmware/EFI image the driver produces. |
| Bochs harness | remote debugger, VGA capture, `usbswap`, ICH7 SPI, Merom model | Vendor-neutral capabilities. The SVM model needs a build switch, not a new harness. |

**The emulator is 100% reusable semantically, but not literally
"zero edits":** `hw/emu/Emulator.c` contains **23 `VmxRead` call sites in six
functions**. They are all state fetches (guest CR0/CR3/CR4/EFER/CPL, CS
base/attributes, XMM-guard CR0/CR4), not VMX semantics. Replacing them with
VMCB loads (or with the `gVmxContext[Cpu]` shadows the code already falls
back to) is a one-day mechanical change; every instruction implementation
and every KAT row stays untouched. `hw/guest/Msr.c`'s 33 sites are the same shape.
The product survives; the state adapter does not.

### 3.2 What is VMX-shaped and must be twinned

| file(s) | lines | VMX-specific estimate | why |
|---|---|---|---|
| `hw/vmx/Vmx.c`, `hw/vmx/Vmx.h`, `hw/vmx/VmxExitAsm.S`, `hw/vmx/VmxAsm_sysv.S`, `hw/vmx/VmxBench.c/h` | 5,849 | **100%** | VMXON, VMCS setup, VMX intrinsics, the exit trampoline, VMX benchmarking. |
| `hw/vmx/VmxExit.c` | 15,834 | ~40% (6,334) | The exit-reason dispatch and the VMCS accessors are VMX; the guest-facing policy (CPUID/MSR/IO/exception/`#UD` handling, shadow-paging state machine, instruction-length bookkeeping) is reusable C. The 709 `VmxRead`/`VmxWrite` sites are the mechanical part. |
| `hw/vmx/VmxHost.c` | 1,863 | ~15% (279) | PE relocation, identity page tables, GDT/TSS/IDT, the arena, VA->PA, guest physical access. The VMX-specific part is the VMCS host block; the rest is exactly what the HSAVE page needs. |
| `hw/guest/Sipi.c` | 5,944 | ~50% (2,972) | The real-mode interpreter is motivated by VT-x; the launch glue is VMX. The SVM target can run real mode natively, so the interpreter is a candidate for deletion, not porting. |
| `hw/s3/S3Resume.c` | 3,867 | ~70% (2,707) | The S3 script executes VMXON/VMPTRLD/VMLAUNCH byte sequences; the SVM stub is a different instruction stream. The surrounding S3 plumbing is reusable. |
| `hw/platform/DxeMain.c` | 4,977 | ~10% (498) | Deferred launch, AP sweep, protocol install are reusable; the CPU gate and the launch call are vendor-specific. |
| `hw/guest/Msr.c` | 2,517 | ~10% (252) | Mostly MSR policy; the VMCS-shadow bits are VMX. |
| `hw/emu/Emulator.c` | 3,094 | ~5% (155) | The 23 state-fetch sites and the XMM guards. |

Measured root C/H/S total: **85,099 lines**. Estimated VMX-specific:
**~19,000 lines (22.4%)**; reusable: **~66,000 (77.6%)**. The per-file split
is a judgement, not a measurement - the 5,849 fully-VMX lines are measured.
The largest single block, the ~29,500-line emulator + KAT product, is
semantically 100% reusable.

### 3.3 The honest part

Line count is the wrong denominator for the effort. The VT-x path's cost was
not in writing 85k lines; it was in the **exit trampoline and the first
launch**, where a register leak, a wrong field, or a stale host state is a
silent triple fault. The evidence:

* 166 commits touching `hw/vmx/VmxExit.c`, 62 touching `hw/vmx/Vmx.c`, 38 touching
  `hw/vmx/VmxHost.c`, over 16 calendar days (dates in History notes);
* `v0.22.7` to `v0.25.10` fixed entry-state, trampoline and host-state defects
  after the first VMLAUNCH worked.

The second backend reuses the *evidence machinery* (Bochs, KAT, serial
logging, panic path, refusal record, CI arms), which is most of what made
those 16 days survivable. It does not reuse the trampoline, the dispatch, or
the debugging tail. That is why §6 estimates ~32-49 engineer-days for parity,
not ~19k lines / 1,000 lines-per-day.

---

## 4. The backend architecture

```
                     guest (64-bit OS, or 32-bit thunk)
                              |
   VMCB (4 KiB)  <---- VMRUN ---+--- #VMEXIT ----> HSAVE page (4 KiB)
   control area       (RAX=PA)                       host state, written
   save area (guest)                                 by hardware
        |
        +--> exit trampoline (asm): swap GPRs/XMM, fill GUEST_CPU_STATE
                    |
                    +--> dispatch (C): EXITCODE table
                              |            |
                              |            +--> instruction-length decoder
                              +--> CPUID/MSR/IO/CR/DR/exception/#UD
                                        |
                                        +--> existing emulator (unchanged)
```

The layers, in dependency order:

1. **VMCB layer** (`hw/svm/Svm.h`, `Svm.c`): the packed layout, `STATIC_ASSERT`
   offsets, `SvmEnable`/`SvmDisable`, HSAVE programming. *Landed as scaffold.*
2. **Per-CPU context**: one 4 KiB VMCB + one 4 KiB HSAVE page per logical CPU,
   plus the software guest GPR/XMM block. The VT-x `gVmxContext[]` array is the
   model; the SVM array is its twin with `VmcbPhys`/`HsavedPa` instead of
   `VmcsPhys`/`VmxonRegionPhys`.
3. **Exit trampoline**: `HSAVE.RIP` points at a relocated-image label. It
   saves the live guest GPRs into the VMCB software slots and XMM into
   `gGuest`, loads the host's registers, and calls the C dispatcher. On
   resume it restores the guest's GPRs and XMM and executes `VMRUN`.
4. **Dispatch**: an `EXITCODE` switch. The guest-facing handlers (CPUID,
   MSR, I/O, CR, DR, exceptions, HLT, NPF) are ports of `hw/vmx/VmxExit.c` with
   `VmxRead/Write` replaced by VMCB loads/stores; the instruction-length
   decoder is new.
5. **Shadow paging**: the existing `ShadowPaging`/`ShadowCr3` state machine
   moves behind the VMCB CR intercepts. On K8 rev F this is the isolation
   boundary; NPT is an optional K10 fast path, not the first milestone.
6. **Park/S3/SIPI**: separate milestones, not part of "first VMRUN".

### 4.1 What the scaffold deliberately does not do

The first launch is deliberately the smallest possible guest:

* flat 32-bit protected mode, paging off, no stack use;
* guest code `mov eax, 0x80000001; cpuid; hlt`;
* intercepts: CPUID, HLT, and (for Bochs) VMRUN;
* no GPR swap, no XMM save, no shadow paging, no dispatch, no per-CPU state.

Its only native instruction writes RAX, which VMRUN saves/loads itself. That
is what makes the wrapper `mov %rdi,%rax; vmrun; ret` valid without the full
trampoline. The limitation is documented in `Svm.c` and in the assembly
prologue; the real backend must not inherit it.

---

## 5. Feature detection and the fail-closed gate (landed)

`ShouldRunHere()` now has a vendor branch **before** the Intel check:

* vendor `AuthenticAMD` -> `ShouldRunHereAmd()`;
* vendor neither Intel nor AMD -> the old refusal, with the sentence
  extended to name both supported vendors.

`ShouldRunHereAmd()` calls `SvmProbeHost()` (`hw/svm/Svm.c`) and then
classifies with `SvmClassifyHost()`. The probe reads, and logs:

| fact | source | use |
|---|---|---|
| AMD vendor, family/model/stepping, long mode, SSE4.2 | CPUID.0, CPUID.1, CPUID.80000001H | candidate filter; SSE4.2 parts are "not needed" |
| SVM present | `CPUID.80000001H:ECX[2]` | no virtualization at all vs. SVM present |
| SVM revision, NASID, feature words | `CPUID.8000000AH` EAX/EBX/ECX/EDX | NPT, NRIP, decode assist, VMCB clean bits, flush-by-ASID, LBR, SVMLock, pause filter, AVIC |
| firmware veto | `VM_CR` (`0xC0010114`) `SVMDIS`/`LOCK` | "AMD-V present but disabled" is a different support call from "no AMD-V" |
| current state | `EFER` (`0xC0000080`) `SVME` | already enabled? restore on disable |

The verdict names, in order:

| verdict | meaning | refusal name in the record |
|---|---|---|
| `SvmSupportNotAmd` | vendor is not AMD | "CPU gate: AMD-V vendor" |
| `SvmSupportNoLongMode` | AMD but no x86-64 | "CPU gate: AMD no 64-bit" |
| `SvmSupportNoSvmCpuid` | `ECX[2]=0`: no SVM, or firmware hides it | **"CPU gate: AMD no SVM"** |
| `SvmSupportFirmwareDisabled` | SVM bit set, `VM_CR.SVMDIS=1` | **"CPU gate: AMD-V disabled"** |
| `SvmSupportUsable` | architecturally usable (gate installs the backend) | (none - the backend installs) |

**Current behaviour.**  `SvmSupportUsable` installs the backend.  One image
carries both back-ends (the AMD-V back-end is compiled in unconditionally), and
the gate picks SVM from the CPUID vendor string before this classifier runs.

New refusal stages `Sse42HvRefusalStageSvmProbe` and
`Sse42HvRefusalStageSvmLaunch` were appended to the existing enum so the boot
menu's `D` screen can name the AMD failure without reinterpreting an Intel
one.

**Intel path:** untouched. The AMD branch is inserted before the Intel vendor
check; no Intel code, message or control flow was changed except the shared
"unknown vendor" sentence.  The shipped image contains both back-ends: **8**
SVM instructions (three `vmrun`, `vmmcall`, `vmload`, `vmsave`, `stgi`,
`clgi`), and the ISA guard allows them because the runtime CPU gate selects
SVM only on an AuthenticAMD CPU with usable AMD-V.

---

## 6. The scaffold: VMCB, wrappers, minimal VMRUN

### 6.1 Files

| file | contents |
|---|---|
| `hw/svm/Svm.h` | VMCB packed structures, 76 `STATIC_ASSERT`s pinning every used offset and the three structure sizes, intercept bits, `EXITCODE` values, segment attributes, `SVM_HOST_INFO`, verdict enum, `SvmEnable`/`SvmDisable` and launch-test declarations |
| `hw/svm/Svm.c` | `SvmProbeHost`, `SvmClassifyHost`, `SvmVerdictName`, `SvmCpuClassName`, `SvmEnable`, `SvmDisable`, and `SvmRunMinimalLaunchTest` |
| `hw/svm/SvmAsm_sysv.S` | SysV wrappers: `VMRUN`, `VMMCALL`, `VMLOAD`, `VMSAVE`, `STGI`, `CLGI` |
| `hw/svm/SvmAsm_ms.S` | the Microsoft x64 twin; exactly one emits symbols per build, selected by `hw/vmx/VmxAsmAbi.h` |
| `hw/svm/SvmBuildFlags.h` | the diagnostic build switches (`SSE42HV_SVM_SELFTEST` 0 in the shipped image; the AMD-V back-end itself has no switch) |

Because EDK II modules are flat, the two staging scripts
(`build-profiles.ps1`, `prepare-ovmf.ps1`) copy `hw/svm/` next to the root
sources; the INF lists the files by bare name. The repository layout is the
one requested; the build layout is EDK II's.

### 6.2 The enable/disable sequence

```c
VmCr = readmsr(0xC0010114);            // firmware veto
if (VmCr & SVMDIS) return EFI_UNSUPPORTED;
Efer = readmsr(0xC0000080);            // save for restore
writemsr(0xC0000080, Efer | SVME);
writemsr(0xC0010117, HsavedPa);        // HSAVE page, required by VMRUN
if (!(readmsr(0xC0000080) & SVME)) return EFI_DEVICE_ERROR;  // verify, do not assume
...
writemsr(0xC0000080, SavedEfer);       // disable: restore exactly what was there
```

No `CLGI` around this: the test runs with interrupts enabled and the guest
has `IF=0`; the #VMEXIT restores the host RFLAGS. The real backend will use
`CLGI`/`STGI` around the root windows that must not take a physical interrupt.

### 6.3 The minimal launch, step by step

1. One 9-page below-4-GiB allocation: VMCB, HSAVE, 3 IOPM pages, 2 MSRPM
   pages, guest code, guest stack. (`IOPM`/`MSRPM` are zeroed; Bochs
   validates their base addresses even when no intercepts use them, and real
   hardware requires them page-aligned if MSR/IO intercepts are enabled.)
2. Guest code at a known physical address: `B8 01 00 00 80` (`mov eax,
   0x80000001`), `0F A2` (`cpuid`), `F4` (`hlt`).
3. VMCB: flat 32-bit segments (`CS=0x0C9B`, data `0x0C93`), base 0, limit
   4 GiB; `CR0 = PE|ET` (PG=0), `CR4 = 0`, `EFER = SVME`, `RFLAGS = 2`
   (IF=0); `RIP = code PA`, `RSP = stack top`, `RAX = 0`; a plausible busy
   32-bit TSS in the TR slot (VMRUN validates TR even though this guest never
   uses it); `GuestAsid = 1`; intercept `CPUID | HLT | VMRUN`.
4. `SvmEnable(HsavedPa)`.
5. Loop up to four times: seed `EXITCODE = SVM_EXIT_INVALID`, `MemoryFence`,
   `AsmSvmVmrun(VmcbPa)`, `MemoryFence`, read `EXITCODE`/`RIP`.
   On `0x72` (CPUID) record and `RIP += 2`; on `0x78` (HLT) record and stop;
   anything else is an unexpected exit and is reported as such.
6. `SvmDisable(SavedEfer)`, free the block, return `EFI_SUCCESS` only if the
   observed sequence was exactly `0x72` then `0x78`.

Bochs 3.1's `VMRUN` refuses to enter a VMCB whose VMRUN-intercept bit is clear
(`cpu/svm.cc`, "VMRUN: VMRUN intercept bit is not set!"); the APM only uses
that bit once a *guest* executes VMRUN, and setting it is harmless on real
hardware for this guest (which never executes VMRUN). **The M1 VMCB does not
set the bit**: harness patch 0010 removes Bochs' check, so the same test binary
works in Bochs without it. Recorded in §7; see §11.

### 6.4 What will go wrong on real hardware (and why the scaffold is honest)

> Phase 2 (section 11) addressed three of these; the bullets are kept as the
> phase-1 record, with the outcome appended.

* **HSAVE state.** On real hardware VMRUN writes the host state to the HSAVE
  page; if `VM_HSAVE_PA` is wrong or the page is freed, the first exit lands
  in garbage. The test allocates and programs it, and restores EFER, but it
  does not yet prove the host-state round trip beyond `EXITCODE`/`RIP`.
  *Phase 2: the harness now writes the page and the driver checks
  `HSAVE.RIP/.RSP/.RAX` exactly on every CPU (§11.5); what remains true is
  that Bochs verifies the page rather than loading the host state from it
  (§11.7).*
* **VMCB validity.** A real K8 validates more guest state than Bochs (TR/LDTR
  attributes, segment bases, reserved CR bits). The scaffold gives valid-looking
  values, but only silicon will tell whether "valid-looking" is enough.
  *Still open; phase 2 uses the same flat 32-bit guest state.*
* **No instruction-length decode.** The test hard-codes `RIP += 2` for CPUID.
  The real backend must decode every intercepted instruction; that is the next
  large piece of C.
  *Phase 2 found the scope smaller: an instruction the emulator handles brings
  its own length, so the decoder is only needed for the non-emulated
  intercepts (§11.1, §11.6 item 2).*
* **No GPR/XMM swap.** Deliberate, as above.
  *Phase 2: implemented - `SvmExitAsm.S`, §11.3.*
* **No shadow paging.** A real guest that enables paging and runs an OS is not
  this test.
  *Still open; it is phase 3's first milestone (§11.6).*

---

## 7. The Bochs question

### 7.1 What the pinned Bochs actually implements

The harness is a locally patched **Bochs 3.1.devel**, based on the upstream
commit recorded in History notes, patched by the eighteen-patch series
in `hw/bochs/patches/`. Its `config.h` (the authoritative build
configuration) contains:

```
#define BX_SUPPORT_SVM 0
#define BX_SUPPORT_VMX 2
```

So the **pinned binary `bochs-3.1-usb-uhci-ehci-ohci.exe` cannot execute
SVM**. The source, however, is a different story:

* `cpu/svm.cc` (60,223 bytes) and `cpu/svm.h` (18,712 bytes) implement SVM;
  `configure.ac` has `--enable-svm`; `config.h.in` has `BX_SUPPORT_SVM`.
* `cpu/cpudb/amd/` has 12 AMD models. Seven enable `BX_ISA_SVM`:
  `phenom_8650_toliman` (file `phenomx3_8650_toliman.cc`; K10: NPT + SVMLock,
  measured `CPUID.8000000AH:EDX = 0x5`), `turion64_tyler` (K8 rev G: SVM,
  **no NPT/LBR/NRIP/decode assist**, measured `EDX = 0x0`, NASID `0x40`),
  `trinity_apu`, `zambezi`, `ryzen`, `zen3_vermeer`, `zen4_raphael`.
  `athlon64_venice` (K8 rev E) does **not** enable SVM in Bochs.
* `turion64_tyler` is the closest available model to the K8 rev F target:
  family `0xF`, model `0x68`, real AMD-V, no NPT, no NRIP, no decode assists
  and (at runtime) no LBR virtualization.  It is rev G, not rev F; a future
  harness patch should still add a rev F model for CPUID fidelity (`EDX = 0`,
  model `0x4x`), but the feature shape already matches the target.
* `phenom_8650_toliman` (file `phenomx3_8650_toliman.cc`) is the K10-with-NPT model.

### 7.2 What VMRUN does in that source

`BX_CPU_C::VMRUN` (`cpu/svm.cc:1362`) checks `EFER.SVME` (`#UD` otherwise),
`CPL == 0` (`#GP`), a page-aligned VMCB physical address in `RAX` (`#GP`),
saves host state, loads the control area and the guest save area, and
validates: guest `EFER.SVME = 1`, `CR0`/`CR4` reserved bits, `CR3` physical
address, IOPM/MSRPM base addresses, nonzero guest ASID, segment attributes.
It then executes the guest. `#VMEXIT` writes `EXITCODE` (`0x070`),
`EXITINFO1`/`2` (`0x078`/`0x080`), `EXITINTINFO`, saves the guest state, and
reloads the host state.

Modelled: `CPUID`, `HLT`, `MSR`, `IOIO`, CR/DR reads and writes, exceptions,
`PAUSE`, `INTR`/`NMI`/`INIT`, `VMMCALL`, `VMLOAD`/`VMSAVE`, `STGI`/`CLGI`;
NPT (`NP_ENABLE`, `NCR3`, `NPF` exit `0x400`) and ASID; TSC offset; `V_IRQ`
and `V_TPR`; event injection; NRIP/decode assists behind the model's feature
bits (the K8/K10 models leave them off, which is exactly the target's shape).

### 7.3 Where Bochs deviates from the APM (measured in the source, not assumed)

1. **VMRUN intercept required by the unpatched model - removed by 0010.**
   `SvmEnterLoadCheckControls` rejects a VMCB whose VMRUN-intercept bit is
   clear. The APM only defines that bit for a guest that executes VMRUN. The
   check is removed, the M1 VMCB does not set the bit, and the test passes
   (§11.5).
2. **IOPM/MSRPM base always validated.** Even with no I/O or MSR intercept
    enabled, Bochs requires both base addresses to be valid and page-aligned.
    The scaffold allocates both (and zeroes them).
3. **HSAVE page is written and verified, never loaded.** Bochs stores host
   state in an internal `SVM_HOST_STATE`; `VM_HSAVE_PA` is recorded by WRMSR.
   VMRUN writes the APM host subset into the page and refuses an unusable MSR,
   and `#VMEXIT` verifies it by name, so a wrong HSAVE address is caught on
   every CPU by checking `RIP`/`RSP`/`RAX`. What is still not modelled is
   *loading* the host from the page (§11.7). The scaffold programs the MSR
   anyway because real hardware requires it.
4. **`VM_CR.SVMDIS` is enforced, at `SetEFER()` rather than in `VMRUN()`.**
   `SetEFER()` refuses a write that sets `EFER.SVME` while `VM_CR.SVMDIS=1`
   (the WRMSR faults), so `SVME` can never be 1 on a firmware-disabled part and
   `VMRUN`'s `EFER.SVME` check is sufficient. No hunk was needed (§11.1).
5. **No SVM debugger commands** beyond the existing `BX_DEBUG`/`BX_ERROR`
    logging; the remote channel still works (it is guest-memory/VGA/keyboard
    oriented).

### 7.4 The harness patch a real SVM arm needs

A `0010-svm-amd-model.patch` in the same style as the existing nine, covering
item 2 and the write-and-verify half of item 3; item 4 needed no hunk and item
5 was confirmed unnecessary - see §11.1 and `hw/bochs/README.md` §0010.  The
list below is the plan the patch was written against, so the decisions are
legible:

1. **Build switch.** A dedicated `config-svm.h` (or `BX_SUPPORT_SVM 1` in a
   second configuration) and a build/CI artifact; the default config stays
   `BX_SUPPORT_SVM 0` so the existing VMX evidence is unchanged. `configure
   --enable-svm` already exists for the POSIX build.
   *Phase 2: done by keeping `BX_SUPPORT_SVM 0` in the committed `config.h` and
   flipping it only in the local SVM tree; every 0010 hunk is inside
   `#if BX_SUPPORT_SVM`, so a shipped build cannot change.*
2. **Drop the VMRUN-intercept requirement** (or apply it only when
   `in_svm_guest`), matching the APM.  *Done: the check is removed.*
3. **Model `VM_HSAVE_PA`**: write host state to the HSAVE page on VMRUN and
   reload from it on `#VMEXIT`; at minimum, reject an unprogrammed or
   unaligned HSAVE address like hardware does.  *Done as: refuse an unusable
   MSR, write the page on VMRUN, verify it by name on `#VMEXIT`, restore from
   the internal copy (§11.7 states the deviation).*
4. **Model `VM_CR.SVMDIS`**: when set, ignore `EFER.SVME` writes / `#UD` on
   VMRUN, so the gate's refusal path is testable.  *No hunk needed: Bochs
   already refuses the `EFER.SVME` write when `SVMDIS=1`, and `VMRUN` requires
   `EFER.SVME` (§11.1).*
5. **Add a K8 rev F model** (`athlon64_x2_windsor` or similar): family `0xF`,
   model `0x4B`, SVM, **no** NPT/NRIP/decode assist/LBR, NASID 0x40; and keep
   a K10 rev C model with NPT. The existing `turion64_tyler` remains the
   rev G/close-enough model.  *Confirmed close enough; not added (§11.1).*
6. **Optional**: an `BX_SVM_LOG` diagnostic that dumps the VMCB control area
   on `VMEXIT_INVALID`, which is the SVM equivalent of the VT-x
   "VM-entry failure" dump the project already relies on.  *Not done; the M2
   dispatcher names an unexpected `EXITCODE` instead, which is the same
   diagnostic for the exits this milestone can produce.*

The eighteen-patch precedent matters: every one of these is the same kind of
change the project already makes to Bochs (remote debugger, S3, Merom model,
`usbswap`, framebuffer, SPI, NVMe, virtio-gpu). The series is the proven way to extend the
harness; it is not a new risk category.

### 7.5 What we actually built and ran in this round

* We copied the patched tree to `tmp/svm-bochs`, set `BX_SUPPORT_SVM 1`, and
  built `bochs.exe` (MSVC v143, Release x64). **Build succeeded**; the binary
  is at `tmp/svm-bochs/obj-release/bochs.exe`. This proves the SVM source
  compiles in this harness and that a patch series is practical. The default
  pinned binary stays `BX_SUPPORT_SVM 0`, so the existing VMX evidence is
  unchanged.
* We built the CI launcher OVMF with the driver staged with
  `SSE42HV_SVM_LAUNCH=1` (`out/svm-rig/OVMF-ci-launcher.fd`, 4 MiB,
  SHA256 `C8990E63...D725E0`), and booted it in the SVM-enabled Bochs twice:
  once with **`phenom_8650_toliman`** (K10, NPT) and once with
  **`turion64_tyler`** (K8 rev G, **no NPT**, no NRIP, no decode assists -
  the closest model to the K8 rev F target).
* **Both runs observed the two VMRUN exits and passed.** The K8 run's COM2
  log (`docs/logs/svm-k8-launch-com2.txt`) says, verbatim:

```
[Sse42Hv] CPU gate: AMD K8 rev G (Turion 64 X2 / Athlon 64 X2), family 15 (0xF) model 0x68 stepping 0x2, 64-bit=1, hardware SSE4.2=0
[Sse42Hv] CPU gate: AMD-V CPUID.80000001H:ECX[2]=1; CPUID.8000000AH rev=1 NASID=64 EDX=0x0 (NPT=0 LBR=0 SVMLock=0 NRIP=0 VMCBClean=0 FlushByASID=0 DecodeAssist=0)
[Sse42Hv] CPU gate: AMD-V VM_CR=0x0 (SVMDIS=0 LOCK=0) EFER=0x500 (SVME=0)
[Sse42Hv] CPU gate: AMD-V hardware is usable (... NPT=0 ...), but this build has no installable AMD-V backend: SSE42HV_SVM_BACKEND=0, SSE42HV_SVM_LAUNCH=1. Refusing ...
[Sse42Hv] SVM launch test: PASS - VMRUN #1 EXITCODE=0x72 at RIP=0x3EDF4005 (CPUID, guest RAX=0x80000001); VMRUN #2 EXITCODE=0x78 at RIP=0x3EDF4007 (HLT); 2 exits total
[Sse42Hv] REFUSAL: stage=SVM launch test step=0/0 failed=0 status=Unsupported v0=0x72 v1=0x78 v2=0x80000001 v3=0x2: AMD-V works: VMRUN produced EXITCODE 0x72 (CPUID) then 0x78 (HLT), but this build has no installable AMD-V backend
[Sse42Hv] refusal record published (stage 13) - the boot menu can now name the reason
```

  The K10 run printed the same PASS with `NPT=1` and `EDX=0x5`. The two
  observable facts that matter:
  * `EXITCODE 0x72` and `0x78` prove the SVM entry/exit round trip and that
    the driver reads the VMCB control area at the right offset;
  * `RIP=...4005` then `...4007` and `guest RAX=0x80000001` prove the guest's
    native `mov eax, imm32` executed before the first intercept, and that the
    test's `RIP += 2` advance (the no-NRIP workaround) put the second entry
    exactly on `hlt`.

  The `stage 13` in the refusal line is
  `Sse42HvRefusalStageSvmLaunch`, the new named record the boot menu reads.

* The OVMF build needed three source submodules the local edk2 tree was
  missing (OpenSSL, mbedtls, libspdm); they were fetched at the pinned
  commits from `.gitmodules`. That is an environment repair, not a product
  change: CI already fetches what it needs.
* This is an emulated K8/K10, not silicon. It proves the scaffold and the
  Bochs model; it does not prove that a real K8 rev F accepts every
  segment/TSS detail the VMCB contains. That is the first hardware gate.

---

## 8. Effort estimate

Assumptions: one engineer, the existing harness/KAT/documentation available,
Bochs SVM build and OVMF arm working early, no silicon until the emulator
arm is green. "Day" = one focused engineer-day.

| work item | days | notes |
|---|---|---|
| VMCB layer (structures, asserts, field map, HSAVE, enable/disable, unit test) | 3-4 | the scaffold already covers ~2 days of it |
| Exit trampoline (GPR/XMM swap, per-CPU context, stack, host-state round trip, failure paths) | 3-5 | the highest-risk asm; VT-x's equivalent cost ~2 weeks of the 16 |
| Dispatch (EXITCODE table, CPUID/MSR/IO/CR/DR/exception/HLT/NPF, event injection) | 6-9 | ports `hw/vmx/VmxExit.c` policy, rewrites the accessors, adds the instruction-length decoder |
| Instruction-length decoder (no NRIP/decode assists) | included above / +2 | every intercepted instruction, not only SSE4.x |
| MSRPM/IOPM bitmaps (encoders, policy, KAT) | 2-3 | 2-bit MSR permissions, one IOPM |
| Park VMCBs (per-CPU VMCB/HSAVE, AP bring-up) | 2-3 | the VT-x park state machine has no direct twin |
| S3 resume (persist/rebuild, re-enable after wake, ACPI script) | 3-5 | a separate debugging cycle, like the VT-x S3 path |
| SIPI (native real-mode guest, AP park, INIT handling) | 2-4 | *cheaper* than VT-x: no interpreter required |
| Debugging (first VMRUN, exit storms, Windows/Linux boot, S3/SMP) | 8-12 | the irreducible tail; see §3.3 |
| Integration, regression, docs, CI arm | 3-4 | the second backend must not perturb the Wolfdale gate |

**Total: ~32-49 engineer-days** (6.5-10 weeks for one engineer), with
milestones:

| milestone | cumulative days | what it proves |
|---|---|---|
| M1: minimal VMRUN exits (this scaffold, in Bochs) | 6-9 | VMCB accepted, `EXITCODE` read, `VMRUN`/`#VMEXIT` round trip - **done on the K8/K10 Bochs models in this round** |
| M2: #UD -> emulator -> resume | +5-7 | the product path: guest POPCNT intercepts, `EmulatorEmulate` wins, guest continues |
| M3: launcher boots under SVM (K8 no-NPT model) | +5-8 | shadow paging, dispatch, deferred launch |
| M4: Linux guest boots | +5-8 | APIC, MSR/IO, SIPI/AP |
| M5: Windows/WinPE + S3 + KAT parity | +8-12 | feature parity with the VT-x arms |

Comparison with the VT-x path: 16 calendar days, 166+62+38 commits, and the
harness was being built *while* the hypervisor was debugged. The second
backend inherits the harness, the emulator, the overlays and the KAT, so the
per-line cost is roughly 40-50% lower - but the first-launch/trampoline
debugging is not discounted, which is why the estimate is not "two weeks".

---

## 9. What the next phase is, in order

> **State after phase 2:** steps 1-3 are done (M1 and M2 pass in Bochs on the
> K8 model, on one and on two CPUs); the harness patch is 0010 and it is
> applied; the exit trampoline and per-CPU state exist.  Steps 4-9 remain, and
> section 11.6 restates what step 4 needs in the terms phase 2 measured.

1. **Boot the scaffold under the SVM-enabled Bochs** (Turion/K8 model) with an
   OVMF that embeds the `-SvmLaunch` driver. Acceptance: the COM2 line
   `SVM launch test: PASS - VMRUN #1 EXITCODE=0x72 ... VMRUN #2
   EXITCODE=0x78`. If this fails, fix the VMCB/guest state against Bochs's
   validations and record the failure modes; do not proceed to M2 on a
   partial pass.  **Done in phase 1; re-proven in phase 2 with the VMRUN
   intercept bit clear, which is only legal because of patch 0010.**
2. **Patch the harness** (`0010`): drop the VMRUN-intercept requirement,
   model the HSAVE page and `VM_CR.SVMDIS`, add a K8 rev F model. Re-run M1.
   **Done, with two documented decisions:** `VM_CR.SVMDIS` needed no hunk
   (Bochs already enforces it where the architecture does - §11.1), and
   `turion64_tyler` was *confirmed* close enough instead of adding a rev F
   model (same SVM interface: revision 1, NASID 64, `EDX = 0`, no
   NPT/NRIP/decode assists/LBR, no POPCNT/SSE4.x).
3. **Exit trampoline + per-CPU state**: full GPR/XMM swap, relocated HSAVE
   `RIP`, one VMCB/HSAVE per CPU, host-state round-trip test. M2: a guest
   `POPCNT` (or `CRC32`) takes `#UD` (`EXITCODE 0x46`), the existing
   `EmulatorEmulate` handles it, `VMRUN` resumes, and the guest observes the
   architectural result. This is the first proof that the *product* runs on
   the new backend.  **Done: §11.**
4. **Shadow paging port**: VMCB CR intercepts, deferred CR3, EFER/PG illusion,
   then boot the existing CI launcher on the K8 model (no NPT). M3.
5. **CPUID/MSR/IO overlay port + MSRPM/IOPM**: guest self-test and CPUID
   overlay must match the VT-x run bit for bit; the KAT labels must be
   identical.
6. **Deferred launch at ExitBootServices** and the refusal/panic paths: the
   same `gBS->ExitBootServices` hook, with `VMRUN` replacing `VMLAUNCH`.
7. **AP park/SIPI, MADT, S3**: native real-mode SIPI guest; no interpreter;
   S3 re-arm with `EFER.SVME` restore.
8. **Windows/Linux arms, KAT parity, CI arm `boot-svm-k8`**, then real K8/K10
   hardware (the emulator will not catch every segment/TSS validation rule).
9. **Only then**: consider `SSE42HV_SVM_BACKEND=1`, remove the fail-closed
   refusal, and make the AMD arm part of the release gate.

---

## 10. Risks and open questions

| risk | impact | mitigation |
|---|---|---|
| Real K8/K10 VMCB validation is stricter than Bochs | first launch fails on silicon with `VMEXIT_INVALID` and no detail | harness patch 0010 (VMCB dump on invalid), and a real-hardware test plan before claiming support |
| HSAVE page state | a wrong `VM_HSAVE_PA` is a one-way trip to garbage | verify the MSR read-back, align the page, never free it while SVME is set; hardware test |
| Instruction-length decoder | every intercepted instruction becomes a decode; a wrong length is a silent RIP drift | reuse the existing decoder primitives, KAT the length table, compare against Bochs single-step |
| GPR/XMM swap | one leaked register corrupts the host or the guest | write the trampoline as a reviewed unit, with a both-directions canary test in the KAT |
| No NPT on K8 | shadow paging is mandatory; an NPT-only design would not boot the target | the VT-x shadow-paging state machine is the reference; M3 gates on the no-NPT model |
| S3/SIPI divergence | the VT-x code is not a template for these | separate milestones; use the native real-mode SVM capability rather than porting the interpreter |
| Two backends in one image | regression of the Wolfdale gate | additive only, `SSE42HV_SVM_LAUNCH=0` in shipped profiles, prod ISA guard and the existing CI arms unchanged |

Open questions to answer with the harness before hardware:

* Does Bochs accept the exact flat 32-bit guest state (TR/LDTR, segment
  attributes) the scaffold builds? (M1.)
* Does the K8 model's lack of NRIP correspond to the real rev F behavior for
  every intercept the dispatcher will use? (M2/M3.)
* Is the K10 NPT path worth taking in the first backend, or should the SVM
  backend deliberately use shadow paging on K10 too for one code path?
  (Design answer: shadow paging first, NPT as a later fast path.)

---

## 11. Phase 2: the exit trampoline, per-CPU state, and M2

Phase 1 proved that `VMRUN` enters a guest and that `EXITCODE` is where this
driver reads it.  Phase 2 proves the thing the backend exists for: a guest
instruction this CPU cannot execute reaches the product's own emulator and the
guest continues with the architectural answer.  Three pieces were needed - a
per-CPU context, the GPR/XMM trampoline, and a dispatcher that hands bytes to
`EmulatorEmulateStream()` - and one harness change made the VMCB rules match
the APM.

### 11.1 What changed against the plan

| plan (§9) | what landed | why it differs |
|---|---|---|
| harness `0010`: drop the VMRUN-intercept requirement, model the HSAVE page, enforce `VM_CR.SVMDIS`, add a K8 rev F model | **`0010` landed** with the first two; `VM_CR.SVMDIS` needed no hunk; the rev F model was **confirmed unnecessary** and not added | Bochs already enforces `SVMDIS` where silicon does: `SetEFER()` refuses to set `EFER.SVME` while `VM_CR.SVMDIS=1` (the write faults), and `VMRUN()` requires `EFER.SVME`.  `turion64_tyler` has the target's SVM interface exactly (rev 1, NASID 64, `SVMFeaturesEdx = 0`: no NPT, no NRIP, no decode assists, no LBR) and no POPCNT/SSE4.x, so a rev F model would change a CPUID model number, not a code path.  Both decisions are recorded in `hw/bochs/README.md` §0010. |
| per-CPU VMCB/HSAVE "published through the host-sync mechanism, 44 fields on the VT-x side" | **8 published fields per CPU**: `VmcbPhysical`, `HsavedPhysical`, `IopmPhysical`, `MsrpmPhysical`, `CodePhysical`, `DataPhysical`, `Active`, `CpuIndex` | The VT-x block carries 44 fields because VMX host state is *written by software* into the VMCS: segment descriptors, CRs, `HOST_RSP/RIP`, `IA32_EFER`, `EPTP`.  SVM's host state is written **by the CPU** into the HSAVE page, so the software block shrinks to what no in-copy code can derive: the six *absolute physical* addresses of the pages the CPU must be pointed at.  Everything else in the per-CPU context (the `gGuest[]` GPR/XMM file, the trace counters) is image-relative and therefore already present in both image copies at the same offset - publishing a pointer to it would be a bug, not a safeguard. |
| "~300-400 lines of assembly" for the trampoline | **259 lines** including the documented prologue and the offset tables | The shape is the VT-x one with the VMCB replacing the VMCS; the careful parts are the three registers SVM *does* save and the fact that `RAX` at `#VMEXIT` is the **host's** `RAX` (the VMCB physical address), not the guest's. |
| the instruction-length decoder is "the largest new C surface" | **not needed for M2 at all** - the emulator's own decode advances RIP (`Insn.Length`) | The decoder is only needed for the intercepts the *emulator does not handle* (CPUID, MSR, I/O, CR, HLT-after-handling...).  M1 still hard-codes `RIP += 2` for CPUID; the generic decoder remains phase-3 work, but it is smaller than §2.2 assumed because every emulated instruction brings its own length. |
| `hw/emu/Emulator.c`'s 23 `VmxRead` sites need a state adapter before the emulator can run on SVM | **none of them were needed for M2**, and `hw/emu/Emulator.c` is unmodified | Register-form POPCNT/CRC32 never reach the paging-state adapter: `EmulatorCheckXmmGuards` returns early for non-XMM instructions, and a register operand reads `gGuestCurrent`.  The moment an instruction takes a *memory* operand (or the dispatcher has to decode a non-emulated intercept), the adapter is required - that is phase 3's first item (§11.6). |

### 11.2 The per-CPU context

`hw/svm/Svm.h` defines `SVM_VCPU` and `gSvmVcpu[SVM_MAX_VCPU]`; `Svm.c`
allocates **one 12-page, below-4-GiB, `EfiRuntimeServicesData` block per CPU**:

| page | contents |
|---|---|
| 0 | the 4 KiB VMCB (control area + save area) |
| 1 | the 4 KiB HSAVE page (`VM_HSAVE_PA`) |
| 2-4 | IOPM (12 KiB + 3 bits; Bochs validates `base + 0x2000`, real hardware wants it page-aligned) |
| 5-6 | MSRPM (8 KiB, 2 bits per MSR) |
| 7 | guest code |
| 8 | guest data (the results the guest itself stores) |
| 9 | guest stack |
| 10-11 | spare (alignment/headroom) |

Runtime-typed on purpose: a later phase's `ExitBootServices` launch must find
the same physical addresses, and a guest's `#VMEXIT` must not return into a page
the OS has recycled.  The M2 test does **not** free them.

The block is published with `VmxHostSyncScalar(&gSvmVcpu[Cpu].Published, ...)`
exactly like a VT-x context field.  At driver entry the relocated image copy
does not exist yet (`VmxHostPrepare` runs on the first `VmxInitialize`), so the
call is a no-op there and `SvmPublishVcpu()` exists as the explicit phase-3
re-publish point after `VmxHostPrepare`; the function is idempotent and cheap.

### 11.3 The trampoline (`hw/svm/SvmExitAsm.S`)

```
  AsmSvmRunLoop(VmcbPhysical, VmcbVirtual, GuestState, CpuIndex):
      push rbx,rbp,rsi,rdi,r12..r15          ; the host's callee-saved set: at
      sub  rsp, 0x40                         ; #VMEXIT they hold GUEST values
      frame = { VmcbPhysical, VmcbVirtual, GuestState, CpuIndex, guest R11 }
      gSvmVmrunRsp[CpuIndex] = rsp           ; the RSP the HSAVE page must hold

  .Lenter:                                   ; resume path
      load XMM0..15 and the 14 GPRs from GuestState
      rax = VmcbPhysical ; vmrun
  AsmSvmVmrunReturnPc:                        ; <-- #VMEXIT lands here
      spill the 14 GPRs, then XMM0..15, into GuestState
      GuestState->{Rax,Rsp,Rip,Rflags} = VMCB save area 0x5F8/0x5D8/0x578/0x570
      SvmExitDispatch(VmcbVirtual, GuestState, CpuIndex)   ; EFIAPI
      if 0 -> .Lenter (restore from GuestState, VMRUN again)
      else -> pop the host's callee-saved set, return
```

Four details are the whole risk of this file, so they are stated rather than
implied:

* **`RAX` at `#VMEXIT` is the host's `RAX`**, which is the VMCB physical
  address `VMRUN` was given - the guest's `RAX` is in the VMCB.  VMX is the
  other way round (the CPU never touches `RAX`), which is why this file cannot
  be a copy of `hw/vmx/VmxExitAsm.S`.
* **`RSP` at `#VMEXIT` is the host's**, restored from the HSAVE page, so the
  frame address is stable across every exit in the loop.  That is also what
  makes `gSvmVmrunRsp[]` a *checkable* value: `VM_HSAVE_PA.RSP` must equal it.
* **The guest's `R11` is spilled through a frame slot**, never through the
  register that is the spill pointer.
* **The host's callee-saved registers are saved once**, before the first
  `VMRUN`: after an exit they contain the guest's values, so returning without
  putting them back would hand the C caller guest registers.

The dispatcher writes `RAX/RSP/RIP/RFLAGS` back into the VMCB save area after
every exit (`SvmWriteBackGuest`), because `VMRUN` reads those from the VMCB and
not from the registers - that is how an emulated instruction's result and its
advanced `RIP` reach the guest.

The file is ABI-neutral (it only calls `EFIAPI` functions, and asserts that
`EFIAPI` is the Microsoft x64 convention at assembly time), so there is no
per-ABI twin, exactly like `hw/vmx/VmxExitAsm.S`.  `SvmAsm_ms.S`/`SvmAsm_sysv.S` keep
their one-instruction wrappers.

### 11.4 The dispatcher and the emulator hand-off

`SvmExitDispatch(VmcbVirtual, GuestState, CpuIndex)` is one call per `#VMEXIT`:

| `EXITCODE` | action |
|---|---|
| `0x78` (HLT) | write the guest state back, return 1 (stop) |
| `0x46` (`#UD`, vector 6) | fetch the instruction bytes, call the emulator, write back, return 0 (resume) |
| anything else | record it, write back, return 1 (stop and be named) |

The `#UD` path is the one that matters:

1. **Decode mode** from the guest's `CS.Attrib` (`L` bit 13 -> 64, `D` bit 14
   -> 32, neither -> 16), then `EmulatorSetDecodeMode()`.
2. **Fetch** up to 15 bytes from `CS.Base + RIP` with
   `VmxHostReadGuestPhysical()`.  This milestone's guest has paging off, so
   that linear address *is* the physical address; the fetch is the SVM
   backend's own code, not the emulator's walker.
3. **`EmulatorEmulateStream(bytes, 16)`** - the product's existing test hook,
   unmodified.  It decodes, executes and advances `gGuestCurrent->OrigRip` by
   the instruction's own length.
4. **Fail closed** if the returned slot is not the one the trampoline spilled
   into (`VmxGetCurrentGuestState() != GuestState`), rather than emulating
   against another CPU's registers.
5. `EFI_UNSUPPORTED` means the instruction is not one this product emulates: a
   complete backend re-injects `#UD` through `EVENTINJ`.  M2 does not implement
   event injection, so it **stops and says so** rather than resuming a guest
   that would `#UD` forever.

### 11.5 M2: the guest, the numbers, and what they prove

The guest is deliberately tiny and branch-free after the two probes:

```
  mov  ecx, 0x12345678          ; B9 ...
  popcnt eax, ecx               ; F3 0F B8 C1   -> not in a K8: #UD
  mov  [Data+0], eax            ; A3 ...
  mov  eax, 0x9ABCDEF0          ; the CRC32 seed
  mov  edx, 0x11223344          ; the CRC32 data
  crc32 eax, edx                ; F2 0F 38 F1 C2 -> also absent: #UD
  mov  [Data+4], eax
  mov  ecx, [Data+0]            ; the guest re-reads its own results
  cmp  ecx, 13                  ; and compares them with the architectural
  sete al                       ; answers, without a branch
  movzx eax, al
  mov  ecx, [Data+4]
  cmp  ecx, 0x92A950E4
  sete dl
  movzx edx, dl
  and  eax, edx
  mov  [Data+8], eax            ; 1 = both correct
  hlt
```

The expected values are **independent of the emulator**: the bit count of
`0x12345678` is 13, and CRC32C (Castagnoli, reflected polynomial `0x82F63B78`)
over the four little-endian bytes of `0x11223344` starting from the seed
`0x9ABCDEF0` is `0x92A950E4` (two independent reference implementations agree;
the driver carries both constants and the KAT battery already pins the
emulator's CRC32 family).  The VMCB intercepts **only** HLT and exception
vector 6 - no CPUID, no MSR, no I/O, and **no VMRUN intercept bit**, which is
legal only because harness patch `0010` removed Bochs's non-architectural
requirement for it.

Measured on `turion64_tyler` (K8 rev G, NPT=0, NRIP=0, decode-assist=0), from
`docs/logs/svm-k8-m2-com2.txt`, `cpu: count=2`:

```
[Sse42Hv] SVM launch test: PASS - VMRUN #1 EXITCODE=0x72 ... #2 EXITCODE=0x78 (HLT); 2 exits total
[Sse42Hv] SVM M2: CPU0 (PASS) vmcb=0x3F950000 hsave=0x3F951000 exits=3 (ud=2 hlt=1 other=0) emulated=2
          UD1=0x46@0x3F957005 UD2=0x46@0x3F957018 popcnt=13 crc32=0x92A950E4 verdict=1
          hsave(rip=0x3EC688E7 rsp=0x3FE7F4A8 rax=0x3F950000 -> 1/1/1)
[Sse42Hv] SVM M2: CPU1 (PASS) vmcb=0x3F944000 hsave=0x3F945000 exits=3 (ud=2 hlt=1 other=0) emulated=2
          UD1=0x46@0x3F94B005 UD2=0x46@0x3F94B018 popcnt=13 crc32=0x92A950E4 verdict=1
          hsave(rip=0x3EC688E7 rsp=0x3F0F7D38 rax=0x3F944000 -> 1/1/1)
[Sse42Hv] SVM M2: PASS on 2 CPU(s) - 2 #UD intercept(s) per CPU handed to EmulatorEmulateStream, guest read POPCNT=13 and CRC32=0x92A950E4 as architecturally correct, HSAVE RIP/RSP/RAX match on every CPU
```

Read line by line, that is the milestone:

| observation | what it proves |
|---|---|
| `exits=3 (ud=2 hlt=1 other=0)` per CPU | the guest ran; the two instructions a K8 lacks produced `#UD`, the HLT produced the terminal exit, and nothing else exited |
| `UD1=0x46@0x3F957005`, `UD2=0x46@0x3F957018` | the **`EXITCODE` is `0x46`** (0x40 + vector 6) and the saved `RIP` is the *faulting* instruction's address, i.e. no NRIP is needed to hand the bytes to a decoder |
| `emulated=2` | two instructions completed in `EmulatorEmulateStream()` and the guest resumed after each |
| `popcnt=13`, `crc32=0x92A950E4` | the values the **guest** read back out of its own memory |
| `verdict=1` | the guest's own compare of both results against the architectural answers passed |
| `hsave(rip=0x3EC688E7 rsp=0x3FE7F4A8 rax=0x3F950000 -> 1/1/1)` | `VM_HSAVE_PA.RIP` equals the instruction after the trampoline's `vmrun` (`AsmSvmVmrunReturnPc`), `.RSP` equals the host RSP the trampoline recorded, and `.RAX` equals the VMCB physical address - three exact, independent checks that the page the **CPU** wrote is the page the **driver** programmed |
| `vmcb=0x3F950000 hsave=0x3F951000` vs `vmcb=0x3F944000 hsave=0x3F945000` | two CPUs, **distinct** VMCB and HSAVE pages; the different `rsp` values (`0x3FE7F4A8` vs `0x3F0F7D38`) show two real host stacks, so this is not the BSP run twice |
| `SVM launch test: PASS ... #1 EXITCODE=0x72 ... #2 EXITCODE=0x78` with the VMRUN intercept bit **clear** | the harness now accepts an APM-clean VMCB: patch `0010`'s core hunk is exercised by the same run |

The single-CPU run of the same firmware
(`tmp/svm-rig-p10/m2-k8-1cpu`) reports the same numbers with one `M2: CPU0`
line, so the per-CPU machinery is not required to make M2 pass - it is
independently proven.

**What was reused unmodified.**  `hw/emu/Emulator.c`, `hw/emu/Emulator.h`, `EmulatorKAT.*`,
`X86.*`, `hw/guest/GuestMemory.c` and the KAT tables are untouched by this phase.  The
SVM backend calls exactly two public functions of the product -
`EmulatorSetDecodeMode()` and `EmulatorEmulateStream()` - plus
`VmxGetCurrentGuestState()` to check which CPU's register file it is looking
at.  Nothing in the emulator asks which backend called it.

**What this does *not* prove.**  It is emulation, not silicon; the guest is
register-form only (a memory operand would need the paging adapter of §11.6);
`x87`/`MXCSR` are not preserved across an exit (VT-x has
`XsaveGuestFpuSave/Restore` for that; SVM needs its own snapshot, and this
guest never touches the FPU); a `#UD` the product does not emulate is not
re-injected (`EVENTINJ` is phase 3); and the emulator's page walker is never
reached, so the second page-table implementation of the mapping table is still
unproven on SVM.

### 11.6 What phase 3 (shadow paging / M3) now needs

In the order the next agent should take them, with the reason each is now
visible:

1. **A backend-neutral guest-memory adapter for the emulator.**  This is the
   one change the *product* will need.  `EmulatorGetPagingState()` falls back
   to the live `CR0/CR3/CR4/EFER` when this CPU is not in VMX operation, and in
   SVM root the live CRs are the **host's**; the guest's are in the VMCB.  For
   M2 that fallback is never reached (register operands).  For a memory
   operand it would translate with the wrong `CR3`.  The clean shape is a
   `GUEST_PAGING_STATE` supplied by the *backend* (VMX reads the VMCS, SVM
   reads the VMCB save area, the KAT supplies a synthetic one) - the emulator
   stays backend-agnostic because it consumes a value structure, not a
   backend.
2. **The generic instruction-length decoder for non-emulated intercepts.**
   M1 hard-codes `RIP += 2` for CPUID; MSR (`0F 30/32`), I/O (`EC/EE`,
   `E4..E7`, string forms), `INVD`, `WBINVD`, `PAUSE`, `MONITOR/MWAIT`,
   `RDTSC(P)` and `IRET` all need real lengths once they are intercepted.
   Every *emulated* instruction already brings its own length, which is why
   this is smaller than §2.2 estimated.
3. **Shadow paging on the VMCB CR intercepts.**  The existing
   `ShadowPaging`/`ShadowCr3` state machine moves behind
   `InterceptCrRead`/`InterceptCrWrite` + `EXITCODE 0x10/0x13/0x14`, and the
   EFER/PG illusion behind the `#GP`/`#UD` exception intercepts.  K8 rev F has
   no NPT, so this is the isolation boundary and the M3 gate, not an option.
   The per-CPU VMCB of §11.2 is what it needs; nothing in this phase has to be
   undone.
4. **`EVENTINJ`/`EXITINTINFO`** so an unemulated `#UD` (and every fault the
   emulator raises) is re-injected instead of stopping the run, and so the
   interrupt state machine of `hw/vmx/VmxExit.c` has an SVM twin.
5. **`VMLOAD`/`VMSAVE`** for the FS/GS/KernelGS subset (the M2 guest does not
   use them; a real guest does), plus `STGI`/`CLGI` around the root windows
   that must not take a physical interrupt.
6. **The relocation story for the trampoline.**  `AsmSvmRunLoop` runs from the
   image, so an `ExitBootServices` launch must either run from the relocated
   copy (published scalars, §11.2) or be copied into the arena.  M2 runs before
   EBS and does not settle this; the publication point (`SvmPublishVcpu`) is
   in place for whichever answer phase 3 chooses.
7. **A KAT canary for the register file.**  The trampoline is proven here by
   exact `HSAVE` fields and by the guest's own results, not by a
   both-directions register canary.  Adding one (seed all 14 GPRs and 16 XMM
   with a pattern, run one emulated instruction, compare) is cheap and belongs
   in the phase-3 KAT, because a leaked register is silent.

### 11.7 Bochs-versus-silicon, as measured in this phase

* **Fixed by patch 0010:** the VMRUN-intercept requirement (Bochs demanded a
  bit the APM does not), and the HSAVE page (Bochs never wrote it).
* **Remaining, and it matters:** Bochs's `#VMEXIT` restores the host from its
  **internal copy** and only *verifies* the page (§0010).  Real silicon loads
  the host from the page.  That makes a clobbered HSAVE page a `BX_ERROR` here
  and a wild jump on a board, and it means the driver's HSAVE discipline is
  proven *observable*, not *load-bearing*.  The phase-3 shadow-paging work is
  exactly what keeps a guest from being able to clobber that page, so the two
  are consistent - but the divergence must not be forgotten when this backend
  first runs on a K8.
* **Bochs is stricter in one direction:** it validates the IOPM/MSRPM base
  addresses even with no I/O or MSR intercept enabled (real hardware only
  requires them page-aligned when the intercepts are enabled).  The driver
  allocates both, so this costs nothing, but a smaller VMM would notice.
* **Bochs accepts what silicon might not:** the flat 32-bit guest state (TR
  attribute, segment limits, `CR0`/`CR4` reserved bits) is validated more
  strictly by a real K8.  M2's VMCB is the same shape as M1's, so the M1
  hardware caveat still stands: the first silicon run is the real gate.

---

## 12. Phase 3: guest memory, event injection, and the length decoder

Phase 2's blocker was stated before this round, and it is still the reason the
phase exists: `EmulatorGetPagingState()` fell back to the live CRs in SVM root,
so a guest **memory operand** would have been translated through the host's page
tables.  M3a is the memory-operand counterpart of M2; `EVENTINJ` is how a guest
that expects faults receives them; the instruction-length decoder is what
advances `RIP` for an intercept the emulator does not own.  Shadow paging and
M3 proper are **not** in this round (§12.6).

### 12.1 The backend-neutral paging hook

The emulator now consumes a *value*, not a vendor:

```
  EmulatorSetPagingStateProvider (Provider, Context)   // per CPU, per backend
  EmulatorClearPagingStateProvider ()
  EmulatorGetPagingState() -> provider(Context, &GUEST_PAGING_STATE)  // if set
                           -> the historical VMCS/live-register path     // else
```

* The provider type and registration live in `hw/emu/Emulator.h`; the implementation is
  `SvmGetGuestPagingState()` in `hw/svm/Svm.c`, which reads `CR0/CR3/CR4/EFER`
  and `CPL` from the VMCB save area and reports the K8's 36-bit guest physical
  width.  `EmulatorGuestCpl()` consults the same value (part of the same
  structure) instead of silently treating an SVM guest as ring 0.
* **The Intel backend registers nothing.**  Its code path is byte-for-byte the
  one it always ran, and the seam's diff is **purely additive** - 64 added lines
  in `hw/emu/Emulator.c` (the per-CPU provider table, the two registration functions,
  and two early `return`s in `EmulatorGetPagingState()`/`EmulatorGuestCpl()`)
  and 45 in `hw/emu/Emulator.h` (the typedef, the two prototypes, one include and
  comments).  No existing line changed, so there is no behavioural delta to
  argue about; `hw/emu/Emulator.c` "stays empty" in the phase-2 sense that matters (no
  Intel path was edited).
* The emulator never learns which backend called it: there is no vendor flag,
  no `#if`, and no VMX/SVM test in `hw/emu/Emulator.c`.
* The KAT harness and the pre-VMX boot self-tests register nothing and keep the
  synthetic live-register path.

The negative test for the hook is the M3a control run in §12.3: with the
provider cleared, the same guest reads the **host-CR3** frame and its own
verdict fails.

### 12.2 The instruction-length decoder (`hw/svm/SvmDecode.c`)

Every *emulated* instruction brings its own length (phase 2's finding), so the
decoder is scoped to intercepts the emulator does not own: `CR`/`DR` access,
`MSR`, `INVD`/`WBINVD`, `INVLPG`, `CPUID` when not overlaid, I/O, `HLT`,
`IRET`, `PAUSE`, `MONITOR`/`MWAIT`, `RDTSC(P)`.

It cannot reuse `hw/emu/Emulator.c`'s `Decode()`: that function is `static`, fills an
`X86_DECODED_INSN`, and **assumes every instruction has a ModR/M byte** (it is
an operand decoder for the SSE4.x/POPCNT/CRC32/XSAVE subset).  CPUID (`0F A2`),
`WRMSR` (`0F 30`), `INVD` (`0F 08`) and `PAUSE` (`F3 90`) have none, so feeding
them to it would mis-length them.  The module therefore implements the length
rules itself and shares only the public `X86_DECODE_MODE_*` constants.

Scope is fail-closed: an encoding it cannot classify returns `EFI_UNSUPPORTED`
and the dispatcher stops the run rather than advancing `RIP` by a guess.  It
covers the one-byte map, the two-byte (0F) intercept/common set, `0F 38`,
`0F 3A`, 16/32/64-bit addressing, ModR/M + SIB + displacements, immediate
sizing (including `MOV r64, imm64` and `ENTER`/`far ptr`/`MOFFS`), all bounded
to the architectural 15 bytes (`EFI_BAD_BUFFER_SIZE`, which is `#GP(0)`).

Every byte is fetched through a callback; the SVM backend's callback walks the
**guest's own page tables** (`SvmReadGuestLinear`).  Deliberately one byte per
lookup, not a page cache: this code runs on APs whose stack is the MP protocol's
`PcdCpuApStackSize` (4 KiB), and a page-sized local frame overflowed it.

Live users, so it is not a self-test-only path:

| use | result |
|---|---|
| M1's CPUID intercept | `Vmcb->Save.Rip += Insn.Length` replaced the phase-1 hard-coded `+2`; the second exit is still at `...007` (the independent check) |
| M3a guest at virtual `X+0x100` | the data page holds `0F 01 38` (`INVLPG [eax]`); the decode reads **3** bytes through the guest page tables.  With the host's identity mapping the same address holds the decoy page's zero bytes and the decoder would answer 2 - so this also proves the decoder read guest memory |
| decoder self-test | 100 real NASM-assembled encodings (`hw/svm/SvmDecodeTests.h`, generated by `tools/svm_decode_corpus.py` with `nasm -f bin`) plus a truncated-fetch negative that must fault |

### 12.3 M3a: memory operands through the guest's own page tables

The guest is M2's shape with two changes: it runs with **32-bit PAE paging on**,
and the `POPCNT`/`CRC32` sources are read through a guest virtual address that
the guest's own tables map elsewhere.

```
  guest virtual  X = the physical address of a driver-owned decoy page
  guest physical Y = the data page (holds 0x12345678 at +0, 0x11223344 at +4)
  PTE for X        = Y | P|RW          (the one non-identity entry)
  everything else  = identity, per 2-MiB region (two PT pages if the block
                     straddles a region boundary)
  guest CR3        = the PDPT page's physical address
  VMCB             = CR0.PG|PE|ET, CR4.PAE, EFER.SVME, #UD + HLT + SHUTDOWN
```

> **The PDPT entry is per 1-GiB window.**  In legacy 32-bit PAE the
> PDPTE is selected by linear-address bits 31:30; the 1-GiB rigs put the block
> below `0x40000000` (entry 0), but a 3-GiB WinPE run puts it at `0xBFB48000`
> (window 2), and mapping `PDPT[0]` alone makes the first post-`CR0.PG` fetch a
> `#PF` -> double fault -> triple fault -> `#VMEXIT SHUTDOWN`.  The builder maps
> every window the block touches and the identity-map test walks the
> tables before `VMRUN`; root cause, counterfactual and the guard are in
> [`SVM_IDENTITY_MAP_PDPT.md`](SVM_IDENTITY_MAP_PDPT.md).

The guest executes `popcnt eax, [X]` and `crc32 eax, [X+4]` (the `F3 0F B8 05`
and `F2 0F 38 F1 05` forms), stores the results natively at identity-mapped
addresses and compares them with the architectural answers itself.

**Why X is the decoy page's physical address:** the control run repeats the
identical guest with the backend provider **cleared**.  The emulator then takes
the historical fallback and translates `X` through the live **host** CR3, which
(on this DXE-phase firmware) is an identity map; it therefore reads the decoy
frame instead of `Y`.  The decoy is filled with `0xFFFFFFFF` and `0x00000000`,
so the two answers are known and differ from the architectural ones.

Measured (`docs/logs/svm-k8-m3a-com2.txt`, `turion64_tyler`, `cpu: count=2`):

| observation | what it proves |
|---|---|
| `M3a: CPU0 (PASS) cr3=0x3F956000 X=0x3F959000 -> Y=0x3F954000 (host-CR3: 0x3F959000)` | the guest's CR3 is a page-table page the driver built, and the operand address is **not** identity mapped: X resolves to a different frame Y |
| `exits=3 (ud=2 hlt=1 other=0) emulated=2 UD1@0x3F953000 UD2@0x3F953012` | two `#UD`s at the two memory-form instructions, both completed by the emulator, then the HLT intercept; nothing else exited |
| `popcnt=13 crc32=0x92A950E4 verdict=1 decode=1/3` | the guest read the architectural answers **out of its own memory** after the emulator walked Y, and its own compare passed; the decoder read `INVLPG` through the same paging |
| control `exits=3 (ud=2 hlt=1 other=0) emulated=2 popcnt=32 crc32=0x831EEF9D verdict=0 fault=0` | with the hook removed the emulator read the decoy frame: `popcount(0xFFFFFFFF)=32` and `CRC32C(0x9ABCDEF0, 0x00000000)=0x831EEF9D` (independently computed), so the guest's verdict failed.  **The hook is load-bearing, and its absence is a wrong value, not a lucky one** |

The control's CRC32 value is the architectural answer for four zero bytes, not a
random result, which is what makes the demonstration deterministic rather than
"probably wrong".

### 12.4 `EVENTINJ`

An unemulated `#UD` does not stop the run: the dispatcher builds the event and
resumes:

```
  VMCB.EVENTINJ       = vector | (type=3 << 8) | ERRORCODE_PRESENT? | VALID
  VMCB.EVENTINJ_ERR   = the error code, when the vector has one (#PF/#GP)
```

The guest for this test installs its **own** IDT with a native `LIDT`, executes
`UD2` (an instruction no product path owns), and records what happens.  The
dispatcher sees `EFI_UNSUPPORTED`, and because the guest has an IDT it injects
`#UD` instead of stopping.  Delivering an event through a gate reloads `CS` from
the gate's selector and `IRET` reloads it again, so the guest state now carries
a real **GDT** (the VMCB supplies `GDTR`; the guest never executes `LGDT`).
That was the one hard bug this test found: with `GDTR.limit=0`, delivery raised
`#GP(selector)`, which cascaded to `#DF` and a triple fault.

Measured:

```
[Sse42Hv] SVM EVENTINJ: CPU0 (PASS) vmcb=0x3F94C000 exits=2 (ud=1 hlt=1 other=0)
          emulated=0 injected=1 ud2@0x3F953040 idt=0x3F95A000/0x7FF
          handler=0x5EED1234 continued=0xC0DE5678
```

`handler=0x5EED1234` was written by the guest's `#UD` handler itself (the driver
only reads the data page afterwards), `continued=0xC0DE5678` was written after
the handler's `IRET`, and `idt=0x3F95A000/0x7FF` is the IDTR **the guest's
LIDT installed**, read back from the VMCB: the guest's own IDT, not the VMM's.
The dispatcher only injects when `IDTR.Limit >= 7 && Base != 0`; a guest with no
IDT is still stopped and named (the phase-2 behaviour), because injecting into
it would raise a fault it never caused.

A guest triple fault is now intercepted (`SVM_INTERCEPT_SHUTDOWN`) in every
VMCB, so a guest that cannot resolve an exception comes back as `EXITCODE 0x7F`
and is named, instead of resetting the emulated machine.

### 12.5 Bochs-versus-silicon, measured in this phase

* **The injected event is delivered despite the vector-6 intercept.**  Bochs's
  `SvmInjectEvents()` calls `interrupt()` directly, which does not consult the
  exception intercepts; the test relies on that (and on silicon behaving the
  same way, which is the APM rule).  If a part did re-intercept the injected
  `#UD`, the dispatcher would see a second `#VMEXIT` with `EXITINTINFO` valid
  and would have to clear the intercept; that path is **inferred, not proven**
  here.
* **Bochs clears `EVENTINJ.VALID` in the VMCB itself on every `#VMEXIT`.**  The
  driver clears the field at the start of every dispatch anyway, so a hardware
  part that leaves it set (or a VMM that forgets) is not what the test depends
  on.  This is a harness convenience, not an architectural guarantee.
* **A second `StartupThisAP` round is not delivered to an AP by this Bochs**
  (`CPU 1 started up by APIC, but was not halted at that time`): the AP is
  running its park loop, not in wait-for-SIPI.  M2 still runs on both CPUs; the
  phase-3 tests run on the BSP and the per-CPU machinery is proven by M2.  On
  real firmware the MP protocol's INIT-SIPI-SIPI does wake the AP; this is a
  harness limitation, stated so the two-CPU claim is not overstated.
* **The phase-2 HSAVE divergence still stands** (§11.7): the page is verified
  here, loaded from an internal copy - and shadow paging, which is what protects
  that page on silicon, is not implemented yet.
* **The guest fault path was exercised by the GDT bug:** on Bochs, a guest
  triple fault with no SHUTDOWN intercept reset the emulated machine.  With the
  intercept set it is a named exit.  The reset was a real finding: a VMM that
  leaves `SHUTDOWN` unintercepted turns any unresolvable guest exception into a
  host reset.

### 12.6 What phase 4 needs, in order

1. **Shadow paging on the VMCB CR intercepts** (§11.6 item 3): `CR0`/`CR3` read
   and write guards, the `CR0.PG` illusion, and the commit-point invariant
   (a guest must never see a CR3 the shadow map has not installed).  K8 rev F
   has no NPT, so this is the isolation boundary and the M3 gate.
2. **M3 proper: boot the CI launcher** with the shadow map on, which is the
   first guest that needs both the shadow map and the decoder/EVENTINJ paths.
3. **`VMLOAD`/`VMSAVE`** for the FS/GS/KernelGS subset and `STGI`/`CLGI` around
   the root windows that must not take a physical interrupt.
4. **The trampoline relocation story** for an `ExitBootServices` launch
   (published scalars or a copy in the arena), which phase 2 deferred.
5. **The register-file KAT canary** (§11.6 item 7): seed the 14 GPRs and 16 XMMs,
   run one emulated instruction, compare - a leaked register is silent.
6. **The backend is merged and runtime-selected.**  `SSE42HV_SVM_BACKEND` is
   gone, the launch machinery is unconditional, and the shipped image contains
   the 8 SVM instructions (§ Appendix A).

---

## 13. Phase 4: CR intercepts, the `CR0.PG` illusion, and a guest that pages

Phase 3 ended with three deferrals that all pointed at the same thing: the
guest had never touched a control register.  `SvmParseM3a` filled `CR3` in the
VMCB, the guest ran with the driver's page tables, and the emulator's paging
hook was the only translation path that had been exercised
(§11.6 item 3, §12.6 item 1).  This round gives the guest its own paging: it
writes `CR4.PAE`, loads its own `CR3`, sets `CR0.PG` itself, and reads a memory
operand that only resolves through the tables it installed.  All three writes
and five reads are intercepts; two controls remove one half of the mechanism
each and must produce a different answer.

M3 proper is still not reachable, and §13.6 says exactly what it lacks.

### 13.1 The CR intercept policy, case by case

The VT-x twin is `HandleCrAccess()`'s CR block plus the named decision
`VmxThunkCr0Action()` (17 cases, `docs/V45_S3_WAKE_AP_AND_X2APIC.md`).  The **policy cannot be a port**, and
the reason is architectural:

| | VT-x | SVM |
|---|---|---|
| where the host's paging state is | VMCS host fields (`HOST_CR0/3/4`) | the **HSAVE page**, written by `VMRUN` and reloaded by `#VMEXIT` |
| can the guest's `CR0.PG` be 0 while the guest runs? | **no** - `CR0_FIXED0` has PG, so the VMM forces PG=1 and reports PG=0 through the read shadow | **yes** - `VMCB.Save.Cr0` is loaded literally, so `linear == physical` for real |
| how a PG=0 guest reaches memory | the identity map (`gVmxHostBlock.Pdpt32Phys`), installed as the live CR3 | the CPU's own unpaged translation; no identity map needed |
| host-owned CR bits | `CR0::PE,P G,CD,NW` and `CR4::OSXSAVE,VMXE` | **none** - no guest bit can reach the host's translation |

So the SVM table answers a different question: not "which bit must the VMM
keep", but "which transition is *the guest's* to make, which one is the VMM's
to validate, and which one can the VMM not back".  The classifiers are pure
functions (`SvmCr0Action`, `SvmCr3Action`, `SvmCr4Action` in `hw/svm/Svm.c`)
so a boot KAT pins every row without a `VMRUN` - the same reason
`VmxThunkNestedPmSelfTest` exists.

**CR0 (`SvmCr0Action`, 11 rows).** Order matters: rejections first (the
instruction does not retire), then PE, then the PG edge, then the ordinary
update.

| row | input | action | what it means / VT-x twin |
|---|---|---|---|
| `RejectReserved` | a bit outside the K8's implemented set, or `NW=1 && CD=0` | `#GP(0)`, RIP unadvanced, nothing changes | the architecture's own rejection; VT-x never sees it because its mask owns CD/NW. Bochs raises the `#GP` before the intercept, silicon takes the intercept first - same guest-visible result (§13.5) |
| `PagedRealMode` | `PG=1 && PE=0` | `#GP(0)` | the SDM rule; Bochs's "paged real mode" emulation is a harness convenience, not the architecture |
| `RejectLongModePe` | `PE 1->0` while `EFER.LME=1` | refused **by name**, run stops | needs the CS/segment rebuild VT-x gets from its VM86 thunk; SVM can run real mode natively but not *this* transition |
| `ClearPe` | `PE 1->0`, `PG=0` | applied literally; if PG was on, the illusion arms | **the row with no VT-x counterpart at all**: SVM needs no VM86 thunk, no `VmxThunkVm86ReentryOk` representability check, no `ThunkCallerCr0` |
| `EnterPaging` | `PG 0->1`, `PAE=1`, CR3 usable | **the commit**: `ShadowPaging=FALSE`, the guest's recorded CR3 installed, `TLB_CONTROL=1` | VT-x's `VmxThunkCr0EndPaging` / the `SPof` branch; the commit point |
| `EnterPagingNoPae` | `PG 0->1`, `CR4.PAE=0` | refused **by name**, run stops | VT-x *masks* PAE on and hands over the identity map; the walker here has no 32-bit non-PAE format (`hw/guest/GuestMemory.c` returns `EFI_UNSUPPORTED`), and a silent mask would make the emulator translate with a different format than the CPU uses |
| `EnterPagingNoCr3` | `PG 0->1`, CR3 base = physical 0 | refused **by name** | a #PF-on-first-fetch is the architecture's answer; the VMM cannot back it, so it says so |
| `LeavePaging` | `PG 1->0`, `LME=0` | the illusion arms: save the live CR3, `PG=0` live, guest sees its own value | VT-x's `SPon`; on SVM the live CR3 stays the guest's (the CPU ignores it while PG=0), so there is no identity-CR3 install step - see §13.2 |
| `LeavePagingLong` | `PG 1->0` while `EFER.LME=1` | same, and this is the row the **64->32-bit bootmgr thunk** needs | natively this `mov cr0` is a `#GP` (LMA=1 cannot lose PG); the intercept is the *only* thing that makes the illusion possible - the exact transition the commit point made coherent |
| `NotPaging` | no PG change (incl. `PG=1 -> PG=1`) | ordinary update, sanitized live value | VT-x's normal merge; the `(value|FIXED0)&FIXED1` formula has `FIXED0 = ET` only |
| (`SetPe`) | `PE 0->1`, `PG=0` | folded into `NotPaging` | named in the enum because the VT-x table has a row for it; the apply step is identical |

Pinned deliberately, because they are the *differences* from VT-x:
`SVM_CR0_HOST_OWNED_MASK == 0`, `SVM_CR4_HOST_OWNED_MASK == 0`, and
`SVM_CR0_FIXED0_MASK & (PG|PE) == 0`.  If a future change decides the VMM must
own a CR0 bit (as VT-x owns `CD|NW` so its identity map keeps caching on), it
has to appear in that mask, in this table and in the KAT.

**CR3 (`SvmCr3Action`, 4 rows).**

| row | input | action |
|---|---|---|
| `RejectAddress` | a bit above `MAXPHYADDR` (36 on a K8) | `#GP(0)`, RIP unadvanced - the twin of `VmxCr3ValueIsLegal` + `VmxInjectGuestGp0` |
| `Remember` | the guest's view has `PG=0` | **recorded, not switched**: the value goes into the VMCB (ignored while PG=0) and into `ShadowCr3`; the switch is the `mov cr0`, never this write |
| `Install` | paged, value already aligned | the live base changes, `TLB_CONTROL=1` |
| `LowBitsMasked` | paged, low bits set | live value masked (`31:5` PAE, `63:12` IA-32e), the **view keeps the exact value the guest wrote** - the read-back is the illusion |

**CR4 (`SvmCr4Action`, 3 rows).** `Accept` (every bit inside the K8's
`VME..OSXMMEXCPT` set), `RejectReserved` (`#GP(0)` for `VMXE` and anything
above bit 10 - the opposite of VT-x's deliberate liberality with `OSXSAVE`,
because the SVM VMM advertises nothing it cannot load), and `RejectClearPae`
(clearing `PAE` while paged is a `#GP`, SDM Vol. 3A 4.4.1).

**CR reads.** One rule, and it is an enum so the KAT can pin it:
`SvmCrReadSoftwareView`.  Every CR read is answered from `GuestCr0View` /
`GuestCr3View` / `GuestCr4View` - never from the VMCB field, never from a live
register, never from a stale shadow.  That single line is the
"the host's paging is never observable to the guest" guarantee: the VMCB field
is what the *hardware* uses, the view is what the *guest wrote*, and the two are
allowed to differ exactly where the intercept sanitized the live value.

**The intercept bitmap.** `CR_READ = CR_WRITE = BIT0|BIT3|BIT4` (CR0, CR3,
CR4 - APM Vol. 2 Appendix B).  The CR0 "selected write" bit (bit 5) is left
**clear** on purpose: it would exit on every `TS`/`MP` write (FPU lazy
switching), which is a hot path the policy has no opinion about.

**The KAT caught its own test vectors.**  The first boot run of the 35-case
table failed 2/35 and named the rows: two vectors asked for `PE=0` by clearing
bit 0 of a value that still had `PG=1`, so the classifier correctly answered
`PagedRealMode`/`LeavePaging` instead of `ClearPe`/`RejectLongModePe`.  The
classifier was right; the vectors were wrong.  That is the KAT doing its job,
and it is reported rather than quietly fixed because it is the evidence that
the table is pinned against real decisions.

### 13.2 The `CR0.PG` illusion and the CR3 switch

**The switch is architectural, not software.**  On SVM the CPU does what VT-x's
VMM has to fake:

```
  root:  CR3 = host (firmware)            VMCB.Save.Cr3 = guest's tables
  VMRUN: host CR0/CR3/CR4/EFER -> HSAVE    guest CR0/CR3/CR4/EFER <- VMCB
  guest: CR3 = guest's tables, CR0.PG = whatever the guest wrote
  #VMEXIT: guest state -> VMCB             host CR0/CR3/CR4/EFER <- HSAVE
  root:  CR3 = host again -> the dispatcher dereferences the VMCB by host VA
```

Therefore **only the host address space maps the exit path**.  The guest's page
tables are never used by the exit path, by the C dispatcher, or by the
emulator's *code* - the emulator's *data* access goes through the software
walker with `GUEST_PAGING_STATE` taken from the VMCB (phase 3).  The VT-x
"two-image" design is sometimes described as "the exit path must be mapped in
both address spaces"; on both architectures the real constraint is different
and worth stating precisely:

* the **exit path** needs one mapping (the host's), and it needs its **lifetime**
  to outlive `ExitBootServices` - that is why VT-x relocates the image into
  `EfiReservedMemoryType` and why SVM will have to do the same, not because of
  a second address space;
* the **guest entry path** (the trampoline up to `VMRUN`) runs before the guest's
  CR3 is loaded, so it too needs only the host mapping.

**What "illusion" means on SVM.**  VT-x's illusion substitutes a live state
(PG=1 + identity CR3) for the state the guest asked for and lies about it
through the read shadow.  SVM's illusion is the *same guest-visible contract*
delivered by *not lying*: the guest's `CR0.PG=0` is real, the guest's CR3 is
whatever it wrote (just unused), and the read-back agrees because the view is
its own.  What still needs a decision is the pair of edges:

* **arming** (`mov cr0` clearing PG): remember `ShadowCr3 = Save.Cr3`, set the
  live PG=0.  The guest's `CR3` writes that follow are `Remember` rows - **a CR3
  write is not an exit from the illusion**, which is the invariant the M3b
  evidence checks with `cr3-while-armed=1`.
* **leaving** (`mov cr0` setting PG): the commit.  Validate (`PAE=1`, CR3 base
  non-zero), install `SvmCr3ForLive(GuestCr3View)`, clear the armed flag, flush
  the TLB on the next entry.  **Nothing else may commit it** - not a `WRMSR
  EFER`, not an `#VMEXIT`, not the VMM's own bookkeeping.  That is the
  commit-point rule, restated for the SVM side: the guest's own `mov cr0` is the only exit.

**The one transition SVM has to catch rather than deliver.**  `PG 1->0` while
`EFER.LMA=1` is a `#GP` on silicon.  A 64-bit guest that clears PG (Windows'
`bootmgfw.efi` 64->32-bit thunk does) therefore *cannot* get there natively, and
this is the row (`LeavePagingLong`) where the VMM must intercept and provide the
state.  SVM then runs the guest in legacy protected mode with `LME=1` (legal:
`LMA = LME & PG = 0`), which is exactly the VT-x identity-map state from the
guest's point of view.  **Not exercised by a guest this round** (M3b is 32-bit,
where clearing PG is legal natively); it is pinned by the KAT and named as the
first thing a 64-bit guest will use.

**The software paging state must track the live state, not the view.**  A
`CR0` write intercept changes `VMCB.Save.Cr0` while the VMCB's `EFER.LMA` bit is
still the value the *last* `#VMEXIT` left there - hardware recomputes
`LMA = LME & PG` only at the next `VMRUN`.  The emulator walks *during* that
window, so `SvmPagingStateFromVmcb()` now re-derives LMA instead of trusting the
field.  This was found by writing the paging guest, not by a failure: on Bochs
the stale bit is invisible because `VMRUN` recomputes it.

### 13.3 Relocation: needed or not, and why

**Not needed this round, and the counterpart already exists.**  `SvmPublishVcpu()`
is the publish point (`VmxHostSyncScalar` on `gSvmVcpu[cpu].Published`, the six
absolute physical addresses) and it is called from `SvmVcpuPrepare()`.  It is a
**no-op today** for a structural reason worth recording: the relocated copy of
the PE image is built by `VmxHostPrepare()`, which runs from `VmxInitialize()` -
i.e. only on the Intel path.  On a K8/K10 the copy does not exist at all, so
there is nothing to publish into and nothing to run the exit path from.  Every
SVM test so far, including M3b, runs from the DXE image on the firmware's
identity map, before `ExitBootServices`.

**What an `ExitBootServices` launch needs, and the new part.**  Two
requirements, the second of which is SVM-specific and was not visible before
this round:

1. **Lifetime** - the trampoline and the exit path must live in memory the OS
   will not recycle: the same `EfiReservedMemoryType` relocation VT-x uses, with
   the copy-sync manifest (`docs/V48_AUDIT_FIXES.md` M-03) extended to whatever SVM scalars the
   exit path reads.  `AsmSvmRunLoop` sets `HSAVE.RIP` implicitly (the CPU saves
   the live RIP), so a call into the relocated copy is self-consistent; what
   must be published is the `SVM_VCPU` block and the `gGuest[]` slot the
   dispatcher will use - the phase-2 design already passes `VmcbVirtual` and
   `GuestState` in the trampoline's frame, so the copy's dispatcher would use
   the copy's `gGuest` and the copy's published block.
2. **A host identity map** - SVM's host CR3 at `VMRUN` is whatever CR3 is live.
   Before `ExitBootServices` that is the firmware's identity map, which maps the
   driver image and every physical address the exit path touches.  After it, the
   live CR3 is the OS's, and the OS does not map the driver's linear addresses.
   The SVM backend must therefore install its **own** identity page tables as the
   host CR3 before `VMRUN` (the twin of `gVmxHostBlock.Pml4Phys`), which also
   makes `VmxHostVaToPa()`'s 1:1 invariant explicit instead of inherited.  That
   is a new item for the deferred-launch work, not a phase-4 defect.

### 13.4 M3b: the guest that pages

The guest starts **unpaged** (`CR0=PE|ET`, `CR3=0`, `CR4=0`, `EFER=SVME`) - the
state VT-x can only fake - and does this:

```
  mov eax, cr0            ; 0F 20 C0  -> CR0 read intercept (0x00)
  mov [D+0x100], eax      ; what did the guest see at entry?
  mov eax, cr3            ; 0F 20 D8  -> CR3 read intercept (0x03)
  mov [D+0x104], eax
  mov eax, 0x20
  mov cr4, eax            ; 0F 22 E0  -> CR4 write intercept (0x14)
  mov eax, T2             ; the page tables the guest installs itself
  mov cr3, eax            ; 0F 22 D8  -> CR3 write intercept (0x13), while unpaged
  mov [D+0x11C], eax
  mov eax, 0x80000011
  mov cr0, eax            ; 0F 22 C0  -> CR0 write intercept (0x10): THE commit
  popcnt eax, [V]         ; F3 0F B8 05 -> #UD, emulator walks T2, V -> Y
  mov [D+0x114], eax
  mov eax, cr0            ; 0x00 -> 0x108
  mov eax, cr3            ; 0x03 -> 0x10C
  mov eax, cr4            ; 0x04 -> 0x110
  <branch-free 4-way compare>  -> D+0x118 (verdict)
  hlt                     ; 0x78 -> ends the run
```

`T2` is the PDPT the driver builds for the guest (identity for the whole
16-page block plus one non-identity PTE), `V` is the physical address of a decoy
page, and `Y` is the data page: **the guest's own tables are what send `V` to
`Y`**, and the POPCNT source at `Y+0` is `0x12345678` (popcount 13) while the
decoy holds `0xFFFFFFFF` (popcount 32).  The guest's records live at `D+0x100`
and above precisely so they cannot overwrite the source at `Y+0` before the
operand is fetched - the first version of this test did exactly that, and the
layout comment in `Svm.h` records why the offsets are what they are.

Measured on `turion64_tyler` (`cpu: count=2`, COM2, `docs/logs/svm-k8-m3b-com2.txt`):

```
[Sse42Hv] SVM M3b: CPU0 (PASS) vmcb=0x0 hostCr3=0x3FC01000 guestCr3=0x3F956000
          V=0x3F959000->Y=0x3F954000 exits=10 (ud=1 hlt=1 cr=5+3 other=0)
[Sse42Hv] SVM M3b: CPU0 intercepts cr0w=1 cr3w=1 cr4w=1 cr3-while-armed=1
          pg@0x3F95302A gp=0 entry(cr0=0x11 cr3=0x0)
          back(cr0=0x80000011 cr3=0x3F956000 cr4=0x20) popcnt=13 verdict=1
[Sse42Hv] SVM M3b: CPU0 controls A(crw=0 cr0=0x11 cr3=0x0 verdict=0)
          B(cr3Entry=0x3FC01000 leakedHostCr3=1 verdict=1)
```

(`vmcb=0x0` is the one field the record did not carry when this log was
captured - `SVM_M3B_RESULT.VmcbPhysical` is now filled and a later image prints
it; the VMCB in that run is the `0x3F94C000` the M2 and M3a lines on the same
CPU report.  Nothing in the M3b claim depends on it.)

| observation | what it proves |
|---|---|
| `exits=10 (ud=1 hlt=1 cr=5+3 other=0)` | three write intercepts (CR4, CR3, CR0) and five read intercepts (CR0/CR3 at entry, CR0/CR3/CR4 after the commit) actually fired; nothing else exited |
| `cr0w=1 cr3w=1 cr4w=1` | each write is a *distinct* exit code - the claim is about three registers, not one total |
| `entry(cr0=0x11 cr3=0x0)` | the guest read its own launch state, not the host's: `hostCr3=0x3FC01000` is a different value, and no CR the guest could read ever held it |
| `back(cr0=0x80000011 cr3=0x3F956000 cr4=0x20)` | the values the guest read back are **exactly what it wrote** - the illusion, verified by the guest's own compare (`verdict=1`) |
| `popcnt=13` (not 32) | the operand was translated through the guest's `T2`, not the host's identity map |
| `pg@0x3F95302A` and `cr3-while-armed=1` | the commit happened at the guest's `mov cr0`, and the earlier `mov cr3` did *not* exit the illusion - the commit-point invariant, observed |
| control A `crw=0 cr0=0x11 cr3=0x0 verdict=0` | with the **write** intercepts cleared the writes execute natively and the read shadow is never updated, so the guest reads back the launch values it did not write: the write intercept is load-bearing |
| control B `cr3Entry=0x3FC01000 leakedHostCr3=1` | with the **read** intercepts cleared and the VMCB seeded with the host's live CR3, the guest reads the **host's page-table base**.  The production run of the identical VMCB would still have shown `0x0`, so the read intercept is what keeps the host's paging invisible |

**What this does *not* prove.**  It is emulation, not silicon.  The guest is
32-bit PAE; the 64-bit `LeavePagingLong` path is KAT-pinned only.  The guest
never takes a `#GP` from the policy (`gp=0`), so the `#GP`-with-RIP-unadvanced
plumbing is exercised only by the KAT's classification, not by a guest
handler.  The `TLB_CONTROL` flush is set on every transition but Bochs does not
implement it (§13.5), so its *effect* is unproven until hardware.  And the
whole run is pre-`ExitBootServices`, from the DXE image (§13.3).

### 13.5 Bochs-versus-silicon, measured in this phase

Phase 3 listed five divergences (§12.5).  This round adds four, all found by
building on the CR path:

1. **`TLB_CONTROL` is not implemented by Bochs.**  Every CR3/CR0.PG/CR4 write
   handler sets `VMCB.TLB_CONTROL = 1` ("flush all on the next `VMRUN`"), which
   is what the architecture requires after an *emulated* CR write - the hardware
   did not perform the invalidation the instruction implies.  Bochs ignores the
   field (`svm.cc` has no `tlb_control` use), and the test does not notice
   because the mappings never change.  **On silicon this is load-bearing**; an
   untested flush is the classic "works until the guest reloads CR3" bug.
2. **Bochs raises the CR0 `#GP` checks before the CR0-write intercept.**  In
   `crregs.cc` the illegal-value checks run first and the intercept fires only
   for a value that passed them, so the VMM's own `RejectReserved` /
   `PagedRealMode` rows never execute in the harness.  Silicon checks intercepts
   before the instruction starts (the reading KVM's `svm.c` relies on: it
   validates CR0 itself), so a real K8 *will* deliver those exits to us.  The
   guest-visible result is the same either way - which is why the KAT, not the
   run, is the evidence for those rows.
3. **Bochs forces `CR0.PE` on when it reloads the host state** (`cr0 |= PE` on
   `#VMEXIT`); silicon loads the HSAVE page exactly.  Harmless here (the host
   always runs PE=1), but a VMM that launched from real mode would see the
   difference.
4. **The CR exit carries no value and no register without decode assists**
   (`EXITINFO1 = 0` on this model).  Bochs *does* pass `src`/`dst` when
   `SVM_DECODE_ASSIST` is advertised; a K8 never does.  The decoder makes the
   difference invisible to us, but it is the reason the CR handler must fetch
   and parse the ModR/M itself - and a VMM written against a decode-assist part
   would be wrong on the target.

One harness note, not architectural: the COM2 debug stream interleaves long
`DEBUG()` lines (a ~200-character line is cut where the next one begins - the
same artefact appears in the phase-3 log).  The M3b PASS line was split in two
so the evidence reads cleanly; the per-CPU lines were always short enough.

### 13.6 M3: the checkpoint, and exactly what it lacks

**M3 is not reached in this round, and it is not close.**  "Boot the CI launcher
and reach a marker" means: the OVMF launcher boots a *payload under the VMM*,
with the VMM installed at `ExitBootServices` - the OS/kernel-level marker, not
the driver's own serial output.  The driver already runs inside
`OVMF-ci-launcher.fd` for every test in this document; that is the *host*, not
the guest.

The gap is not the CR policy (done) or the emulator (done since M2) but the
whole OS-facing surface:

* **`VMLOAD`/`VMSAVE`** - `VMRUN` does **not** load FS/GS bases,
  `KernelGSBase`, `STAR`/`LSTAR`/`CSTAR`/`FMASK`, `SYSENTER_*` or `PAT`; those
  are the `VMLOAD` fields.  Without them a 64-bit OS enters with the host's
  `SYSCALL` MSRs and its own `FS` base lost.
* **MSRPM and IOPM** - an OS writes MSRs (`EFER`, `PAT`, `MTRR`, `APIC`,
  `SYSENTER`) at boot and writes I/O ports (the serial port the marker itself
  uses, PCI config, the ACPI PM port).  Our VMCB intercepts neither (the
  bitmaps exist and are zeroed, and the intercept bits are clear), so those
  instructions execute natively - wrong values for an OS that expects a
  virtualized machine, and the serial marker would never appear because the
  guest would own the real UART.
* **CPUID overlay** - `hw/cpuid/Cpuid.c`'s overlay (the product's whole reason to exist
  on Intel) has a VMCS state-fetch prologue, not a VMCB one.
* **The deferred launch itself** - install at `ExitBootServices`, with the
  relocation *and* the host identity map of §13.3.
* **AP park + SIPI and the MADT** - the OS brings up the other CPUs; SVM has no
  SIPI intercept, so the AP protocol must be redesigned (INIT intercept +
  host-side launch) and the MADT must describe the vCPUs.

The checkpoint this round does reach is the one that matters for a real OS: a
guest with its own page tables, its own `CR3` and its own `CR0.PG`, whose CR
writes are intercepted, whose read-backs are its own, and whose memory access
resolves through its tables - with both halves of the mechanism shown to be
load-bearing by controls.  The remaining work is enumerated, ordered and
estimated in §13.7.

### 13.7 The remaining parity list, in order

Effort is engineer-days for the work as scoped, including its evidence; the
order is dependency order, not priority order.  "(M3 gate)" marks the items an
OS boot needs before a marker can be reached.

| # | item | effort | depends on | notes |
|---|---|---|---|---|
| 1 | `VMLOAD`/`VMSAVE` + `STGI`/`CLGI` | 2-3 | - | wrappers already assembled; the work is the *sequencing*: host state saved once per root entry (the VMCB fields are guest state, so the host's FS/GS/KernelGS/PAT/STAR must survive in a trampoline-owned VMCB page), `VMSAVE` on entry / `VMLOAD` on exit, and `CLGI`/`STGI` around root windows that must not take an interrupt.  A register-canary KAT is part of it.  (M3 gate) |
| 2 | MSRPM + IOPM policy and handlers | 4-6 | 1 | 2 bits/MSR over three ranges and 1 bit/port; the encoders are not the VT-x bitmaps.  The handlers are the `hw/guest/Msr.c`/`hw/vmx/VmxExit.c` ports: EFER, APIC, PAT/MTRR, SYSENTER, and the FADT `PM1a_CNT` S3 trap.  (M3 gate) |
| 3 | CPUID overlay reuse | 2-3 | - | `hw/cpuid/Cpuid.c`'s 1 VMCS read becomes a VMCB read; the CPUID intercept becomes a dispatch entry using the phase-3 decoder for the length (M1's `+2` is already retired).  (M3 gate) |
| 4 | Deferred launch at `ExitBootServices` | 6-9 | 1,2,3,5,6 | the largest item: relocation + copy-sync manifest + publication, the **host identity map** (§13.3), the EBS notification hook, and the launch/teardown state machine.  (M3 gate) |
| 5 | AP park + SIPI | 5-8 | 1 | SVM has no `WAIT_FOR_SIPI` and no SIPI intercept: the APs must be parked in a VMCB and released by an INIT intercept plus a host-side `VMRUN`, then handed to the OS.  A redesign, not a port of `hw/guest/Sipi.c`.  (M3 gate) |
| 6 | MADT | 2-3 | 5 | the vCPU list/APIC IDs the OS uses to start the APs (`hw/cpuid/MadtX2Apic.c` reuse).  (M3 gate) |
| 7 | S3 re-arm | 4-6 | 4 | an SVM wake stub (restore `EFER.SVME`, rebuild HSAVE/VMCB) replacing the VMXON/VMPTRLD/VMLAUNCH byte stream. |
| 8 | Guest self-test | 2-3 | 2,3 | the product's KAT as a guest-visible self-test, so an OS boot has a canary that does not depend on the VMM's own serial log. |
| 9 | KAT parity | 3-4 | 1,2 | the VMX-path boot KATs that are pure policy: the CR policy table exists now (35 cases); add the mask/entry-state KAT, the GPR/XMM register-file canary (§11.6 item 7), and the AP-park KAT. |
| 10 | A gating CI arm `boot-svm-k8` | 2-3 | 4 | a `rig.yml` job: build the SVM launch rig, run Bochs `turion64_tyler` with 2 CPUs, assert the M1/M2/M3a/M3b/EVENTINJ markers and the CR policy PASS, fail on any `FAIL`/`REFUSAL`.  The rig recipe exists (§hw/svm/README.md); this makes it a gate instead of a manual run. |
| 11 | Flip `SSE42HV_SVM_BACKEND=1` | 1-2 | all | `ShouldRunHereAmd` returns TRUE, the backend installs its exit path, the refusal goes away, and the ISA guard needs a per-vendor arm (a shipped AMD image *will* contain SVM instructions, which is the point). |
| 12 | Hardware: first silicon K8 rev F | 5-10 (unknown) | 11 | the phase-2 caveat becomes live: silicon loads the host from the HSAVE **page**, so the driver's HSAVE discipline stops being merely observable (§11.7); the VMCB is validated more strictly; `TLB_CONTROL` matters (§13.5 item 1); there is no decode assist, so every length is software's. |

Total: **~40-58 engineer-days**, consistent with §8's 32-49 for "parity" plus
the CI/evidence items that estimate did not include.  The honest shape of the
list is that the CR policy was the *small* half of the remaining work: items
1-3 are mechanical ports, items 4-6 are the OS boot path, and item 5 is the one
with real design risk.


## 14. Phase 5: MSRPM, IOPM, and the deferred launch

Phase 4 left the guest owning its paging but the backend still running from the
DXE image before `ExitBootServices` (§13.6).  This round adds the two items that
gate M3 and records exactly how far each got.

### 14.1 The MSR permissions map

8 KiB, **two bits per MSR** (`0` read, `1` write; set = intercept) over the
APM's four 2 KiB blocks: `0x0000_0000`-`0x0FFF` at `0x0000`,
`0xC000_0000`-`0xC000_0FFF` at `0x0800`, `0x1000`-`0x1FFF` at `0x1000`,
`0xC001_0000`-`0xC001_0FFF` at `0x1800`.  Offset `base + (Msr & 0xFFF) >> 2`,
bit `(Msr & 3) * 2`.  The four blocks are the *encodable* range; outside them
there is no permission bit.  That does **not** mean the access passes through:
APM 15.11 says that with `MSR_PROT` active an access to an MSR "not covered by
the MSRPM" is intercepted unconditionally, so the backend answers it with
`#GP(0)` - the hardware's own answer for an MSR this part does not implement.
The three outcomes (row decision, in-range with a clear bit = native, out of
range = always intercepted) are distinct and the KAT pins all three.

The policy is stated as a table of rows (`mSvmMsrPolicy[]`) whose decisions are
hw/guest/Msr.c's, and both maps are derived from it:

| MSR | name | bits | action | VT-x twin |
|---|---|---|---|---|
| `C0000080` | EFER | R+W | Shadow (SVME masked on read) | `mInterceptMsrs[]` + `GuestEfer` |
| `C0000081..84` | STAR/LSTAR/CSTAR/FMASK | R+W | Shadow | `GuestStar..GuestFmask` |
| `174/175/176` | SYSENTER_CS/ESP/EIP | R+W | Shadow | `GuestSysenter*` |
| `10` | TSC | R+W | Shadow (write absorbed, no TSC_OFFSET) | TSC/TSC_ADJUST via offset |
| `1B` | APIC_BASE | R+W | Shadow | routed through `ApicSetBaseMsr` |
| `277` | PAT | R+W | Shadow (also `VMCB.Save.Pat`) | PAT shadow |
| `FE`, `200..20F`, `250..25F`, `268..26F`, `2FF` | MTRR | none | PassThrough | `mWolfdalePassthroughMsrs[]` |
| `C0010114` | VM_CR | R+W | **RefuseSvm** | none |
| `C0010116` | SMM_CTL | R+W | **RefuseSvm** | none |
| `C0010117` | VM_HSAVE_PA | R+W | **RefuseSvm** | none |

The three refusal rows have no VT-x twin: `VM_CR` holds the firmware's SVMDIS
veto, `SMM_CTL` gates SMM, and `VM_HSAVE_PA` names the page the CPU writes the
**host's** RIP/RSP/CR3 into at `VMRUN`.  They are intercepted in both directions
and answered with `#GP(0)`, RIP unadvanced, delivered through `VMCB.EVENTINJ` so
the guest's own handler runs.  MTRRs pass through for the same reason VT-x
leaves them clear: with no EPT/NPT, the guest's memory types are the machine's.

The table names the MTRR ranges by representative rows (`FE`, `200`, `201`,
`250`, `258`, `268`, `2FF`); every other address in those ranges is absent from
the table and therefore has its MSRPM bits clear - the same PassThrough
decision, reached by the default rather than by a row.  PAT (`277`) is **not**
an MTRR: it lives at an address inside the `200..2FF` range but it is the
`VMCB.Save.Pat` field's MSR (APM Appendix B, state-save offset `268h`), so it is
shadowed while the MTRRs are not.  A range-wide "MTRR untouched" check is
therefore wrong; the KAT checks the MTRR addresses themselves.

### 14.2 The I/O permissions map

12 KiB (8 KiB of ports + one page so a multi-byte access at the top stays
inside the table), one bit per port.  The policy: the two UART blocks
(`0x3F8`-`0x3FF`, `0x2F8`-`0x2FF`) are intercepted and **emulated by proxy**
(the handler decodes `EXITINFO1`, writes/reads the real port from root mode);
every other port is native.  Intercepting everything would turn every
keystroke, timer tick and PCI config cycle into an exit with no device model to
answer it, and the fail-closed rule would stop the boot at the first port the
policy does not name; PS/2, PIC and PIT therefore stay native - the guest OS
owns them.  The UART is intercepted rather than passed through because a native
`OUT` would reach the same UART and prove nothing: the map is what makes the
marker attributable to the guest and gives a future virtual console its seam.
The ACPI `PM1_CNT` row the VT-x map carries is deliberately absent until there
is an SVM S3 path to arm (§13.7 item 7).

### 14.3 Bochs versus silicon, measured in this phase

1. **The harness's MSRPM layout is not the APM's.**  `cpu/svm.cc`'s
   `SvmInterceptMSR` maps the space linearly into three 2 KiB blocks
   (`0x0000`-`0x1FFF` at 0, `0xC000_0000`-`0xC000_1FFF` at 2048,
   `0xC001_0000`-`0xC001_1FFF` at 4096), so `0x1000`-`0x1FFF` and
   `0xC001_0000`-`0xC001_0FFF` sit 0x800 bytes earlier than the APM says.  The
   three MSRs a guest must never touch are in the second of those ranges, so a
   VMM written against either layout alone is wrong on the other.  The encoder
   programs **both** placements; on silicon the extra bit intercepts an MSR the
   part does not implement, which the handler answers with the hardware's own
   `#GP(0)`.  KAT: `VM_CR` at `0x1845` (APM) and `0x1045` (harness).
2. **The harness consults the IOPM only from `allow_io()`, i.e. only when
   `CR0.PE && (VM86 || CPL > IOPL)`.**  A CPL-0 guest's `OUT` never reaches the
   map and executes natively - measured: zero I/O exits, the marker on COM1,
   the guest's counter at 10.  Silicon consults the IOPM for every I/O
   instruction in a guest.  **This is the item that blocked the I/O half of
   M3c** (see §14.5): the two guest-side ways to drive the permission path (a
   CPL-3 `iretd` drop and a VM86 guest) were both attempted this round and did
   not reach the marker inside the time budget, so the handler is written and
   the map is programmed but **the I/O exit is not proven on the harness**.
3. **The harness has an HSAVE-corruption detector; silicon does not.**  The
   patched Bochs checks the HSAVE page at `#VMEXIT` and restores the host from
   an internal copy.  A control run that let `WRMSR VM_HSAVE_PA` execute
   natively (whole MSRPM cleared) pointed the host's save page at guest memory
   and the harness reported it; on hardware the same guest would corrupt the
   host's saved state and appear as a random triple fault.  The lesson is that
   the refusal rows are load-bearing, and control A keeps them armed.
4. `TLB_CONTROL` is still ignored (§13.5 item 1); this phase relies on the
   HSAVE reload for the host CR3 switch, which is architectural, not on the
   flush bit.

### 14.4 M3c: the guest evidence

A 32-bit unpaged guest with its own GDT/IDT reads and writes intercepted MSRs,
is refused two SVM-control MSRs and survives through its own `#GP(0)` handler.
Measured (`turion64_tyler`, 2 CPUs, the `out/svm-p5` bring-up image; the full COM2 log is reproduced in this round's report):

```
[Sse42Hv] SVM M3c: CPU0 (PASS) vmcb=0x3F94C000 hsave=0x3F94D000
          exits=8 (msr=7 io=0 hlt=1 other=0)
          msr(r=4 w=3 refused=2 unknown=0) io(r=0 w=0 bytes=0)
          efer(entry=0x0 back=0x801) pat=0x70406 gp=2 continue=0xC0DE5678
[Sse42Hv] SVM M3c: CPU0 controls A(msrExits=2 eferEntry=0x1000 gp=2) ...
          host PAT 0x7040600070406 -> 0x7040600070406
```

| observation | what it proves |
|---|---|
| `msr(r=4 w=3 refused=2 unknown=0)` | four read and three write intercepts, exactly the rows the policy defines; each is a distinct exit |
| `efer(entry=0x0 back=0x801)` | the guest read its own EFER view at entry (SVME hidden) and got back what it wrote |
| `refused=2 gp=2 continue=0xC0DE5678` | `RDMSR VM_CR` and `WRMSR VM_HSAVE_PA` became `#GP(0)` and the guest's handler ran twice and resumed |
| `pat=0x70406`, host PAT unchanged | the PAT write went to the shadow and `VMCB.Save.Pat`, never to the host |
| control A `msrExits=2 eferEntry=0x1000 gp=2` | with the shadow rows cleared the guest reads the live VMCB EFER - **SVME visible** - so the map is what hides it; the refusals stay armed because a native `WRMSR VM_HSAVE_PA` would hijack the host's save page |

What it does **not** prove: the I/O intercept (divergence 2), the `TSC` write
(absorbed, not offset), and the `APIC_BASE`/x2APIC overlay (shadowed only).
Three guest bugs were found and fixed while getting here and are recorded
because they are the classic ones: advancing the `#GP` error code instead of
the saved EIP; forgetting `add esp, 4` before `IRET`; and letting the main code
grow into the handler at offset 0x100.

### 14.5 The deferred launch: built, and where it stopped

`SvmHostPrepare()` allocates an `EfiReservedMemoryType` copy of the image
**below 4 GiB**, byte-copies it and applies the PE/COFF relocations through
`PeCoffApplyRelocations()` (hw/vmx/VmxHost.c's vendor-neutral walker, made non-static
rather than duplicated; no VMX MSR, VMCS or arena is touched - those are `#GP`
on a K8).  `SvmHostBuildIdentityPageTables()` builds a 1:1 map of 0-4 GiB with
2 MiB pages (6 reserved pages, WB below `0xE0000000`, UC above) and that PML4
is the piece with no VT-x counterpart:

```
  VT-x: the host CR3 is a VMCS field, so the VMM names the exit path's tables.
  SVM:  the host CR3 is whatever CR3 is - VMRUN saves it into HSAVE and #VMEXIT
        reloads it.  Before EBS that is the firmware's identity map, which
        happens to cover the driver; at EBS it is the loader's/OS's, which does
        not.  So the launch captures the live CR3 as the GUEST's and installs
        the PML4 as the HOST's.
```

`AsmSvmLaunchGuest()` is the SVM twin of `AsmVmxLaunchTrampoline`: it captures
the caller's RIP/RSP/RFLAGS (the guest's first instruction is the one after the
`call`), `SvmLaunchGuestPrepare()` fills the VMCB from the live CPU (segments,
GDTR/IDTR/TR, CR0/CR3/CR4, EFER, PAT, the SYSCALL/SYSENTER fields, DR6/DR7),
and `vmrun` enters it.  On success the caller continues in guest mode with the
firmware's CR3 and the host runs on the identity map; no CR intercepts are
programmed, because SVM gives the guest its own CRs natively (the host's are in
HSAVE).  The `gBS->ExitBootServices` wrapper is shared with the VT-x path and
its first branch calls `SvmDeferredLaunch()` **through the relocated address**,
so the exit path's lifetime outlives boot services.  The launch allocates
nothing and calls no boot service.  A copy-sync manifest compares the published
per-CPU fields between the two images and a drift refuses the launch.

**Not exercised end to end.**  The M3c I/O half is the gate before the arming
step, and it cannot pass on this harness (divergence 2), so the launch code
compiled and ran its pre-launch path but never `vmrun`ed a payload.  The next
gap is therefore precise and small: teach the harness to consult the IOPM for
every I/O instruction in a guest (a `0014` patch moving the
`SvmInterceptIO` call out of `allow_io()` into the I/O instruction path, the
same way `0010` removed the non-architectural VMRUN-intercept requirement), or
finish the CPL-3 guest setup.  Either one unblocks the M3c I/O half and, with
it, the deferred launch and the launcher marker.

### 14.6 M3

**Not reached.**  The marker is not from the payload: the CI launcher is not
even dispatched on an AMD machine, because its Depex is `gSse42HvProtocolGuid`
and the refused AMD path never installs it.  A test-only arming step was added
this round (launch build only: publish the protocol with a NULL interface so the
launcher dispatches and reaches `ExitBootServices`) but the M3c gate stops the
run before it, so the deferred launch never fired.  The checkpoint is: MSRPM
policy and handler proven by a guest; IOPM policy, encoder and handler in place
and KAT-pinned, its exit blocked by the harness; relocation, identity map,
capture-and-launch and the shared EBS trigger in place, unexercised.

### 14.7 The trimmed parity list

| # | item | state after phase 5 |
|---|---|---|
| 1 | `VMLOAD`/`VMSAVE` + `STGI`/`CLGI` sequencing | **the GIF re-arm half is closed** (section 15.13.1: `SvmDisable()` re-arms on every CPU, BSP included); `CLGI` around the root windows remains open |
| 2 | MSRPM + IOPM policy and handlers | **done** except the TSC offset, the PM1_CNT row and the harness-blocked I/O exit |
| 3 | CPUID overlay reuse | open (the intercept exists and forwards to hardware) |
| 4 | Deferred launch at EBS | **built**, needs 2's I/O half to be exercisable |
| 5 | AP park + SIPI | open (design risk) |
| 6 | MADT for the vCPUs | open |
| 7 | S3 re-arm | open; the PM1_CNT row belongs here |
| 8 | Guest self-test | open |
| 9 | KAT parity | CR table (35) + MSR/I/O policy (see log), register canary and AP-park KAT open |
| 10 | `boot-svm-k8` CI arm | open, and cheap once 4 is exercised |
| 11 | Flip `SSE42HV_SVM_BACKEND=1` | open by design |
| 12 | First silicon K8 rev F | open |

The honest shape: the MSR half of the OS-facing surface is done and proven; the
I/O half is written but the harness cannot observe it; the launch is written but
has no payload to prove it.  The next round's first commit should be the Bochs
`0014` I/O-intercept patch, because it unblocks items 2 and 4 at once.  **Done as
`0016-svm-iopm-all-cpl` (the number moved when the ACPI window patch took
`0015`); section 15 has the measured I/O exit and the new blocker.**
---

## 15. Phase 5b: the harness fix, the I/O exit, and where the launch still stops

Phase 5 named its blocker precisely: this Bochs consulted the SVM IOPM only from
`allow_io()`, so the I/O half of M3c could not be observed, and that was the gate
before the arming step.  This round fixes the model, proves the I/O exit, and
reaches a new, smaller blocker one step later.  Nothing here is a behaviour
change in a shipped image: every line was inside `#if SSE42HV_SVM_LAUNCH`, the
backend was still `SSE42HV_SVM_BACKEND=0` at this round, and the fail-closed
refusal was unchanged.

### 15.1 The harness patch: `0016-svm-iopm-all-cpl`

The defect is one of **ordering**, and the measurement corrects §14.3's wording.
Bochs consults the map from inside `allow_io()`, i.e. **after** the legacy
permission path has run: the TSS/IOPL check returns `denied` before the map is
ever read.  Silicon checks the IOPM for every I/O instruction a guest executes,
at every CPL, and before the protection checks: a mapped port is a `#VMEXIT`,
never a `#GP`.  Two consequences:

1. a VM86 or `CPL > IOPL` guest whose TSS map denies the port takes `#GP(0)` and
   never reaches the IOPM;
2. the CPL-0 case is intercepted only because the permission path is skipped
   there.  §14.3's "a CPL-0 guest's `OUT` runs natively" was **not reproduced**
   (measured below): the `io=0` phase 5 saw was the *VM86* guest, whose VMCB has
   `TR.Base = 0`, so `allow_io()` answered `denied` and the run stopped before
   the map.

The patch moves the check to the instruction path, behind `BX_SUPPORT_SVM`:

* all 18 `IN`/`OUT`/`INS`/`OUTS` handlers call `SVM_IO_INTERCEPT()` before
  `allow_io()`; `allow_io()` keeps only the legacy logic (plus its SVM block, so
  the old order is still reachable);
* **opt-in**: `BX_SVM_IOPM_ALL_CPL=1` selects the architectural order; the
  default is bit-for-bit the pre-patch behaviour, and nothing outside
  `cpu/io.cc` changes.  The reason is the same one that made 0009/0010/0012
  opt-in: a change in *when* a guest's I/O exits must not perturb an arm that was
  measured without it, and no existing arm needs it.

Verified: the series is **seventeen** patches and applies in order to a fresh
upstream Bochs checkout with `git -c core.autocrlf=false apply -p1`; the result is
39 files changed (36 modified + 3 added), 4111 insertions, 15 deletions.
`series`/`SHA256SUMS` carry the new entry, and `verify.yml`, `rig.yml`,
`winpe.yml`, `docs/CI.md`, `docs/wiki/Tools.md`, `hw/bochs/README.md` and this
document carry the new count.

### 15.2 The I/O exit, proved

M3c's I/O guest is now the CPL-0 guest the control always was: it reads the
UART's line-status register, then writes its ten-byte marker one `out dx, al` at
a time, counting what it sent.  The production run leaves the IOPM programmed
(`0x3F8`-`0x3FF` = `0xFF`); control B clears it and runs the identical guest and
the identical VMCB.

Measured (`turion64_tyler`, 2 CPUs, the `out/p5b-rig` image, the patched Bochs
with `BX_SVM_IOPM_ALL_CPL=1`):

```
[Sse42Hv] SVM M3c I/O: rip=0x3F953000 code=BA FD 03 EC A2 14 41 95 3F BA F8 03 B8 4D 00 00
[Sse42Hv] SVM: CPU0 I/O #1 OUT port=0x3F8 size=1 value=0x33 len=1 rip=0x3F95301D exitinfo1=0x3F80110
... #2..#8: the rest of "C-IO-OK" ...
[Sse42Hv] SVM: CPU0 I/O #9 OUT port=0x3F8 size=1 value=0xA len=1 rip=0x3F95307D exitinfo1=0x3F80110
[Sse42Hv] SVM M3c: CPU0 (PASS) vmcb=0x3F94C000 hsave=0x3F94D000 exits=8 (msr=7 io=9 hlt=1
          other=0) msr(r=4 w=3 refused=2 unknown=0) io(r=0 w=9 bytes=9 exit=0x7B run=10
          hlt=1 other=0/0x0 rip=0x3F95301D..0x3F95307D) efer(entry=0x0 back=0x801)
          pat=0x70406 gp=2 continue=0xC0DE5678 lsr=0x0 sent=10
[Sse42Hv] SVM M3c: CPU0 controls A(msrExits=1 eferEntry=0x1000 gp=0) B(ioExits=0 sent=10 lsr=0x0)
```

| observation | what it proves |
|---|---|
| `io(w=9) exit=0x7B` | the CPL-0 `OUT`s were intercepted and **every exit carried `EXITCODE 0x7B`** - the value is read from `VMCB.EXITCODE` and printed, not assumed |
| `exitinfo1=0x3F80110` on every one | the handler decoded the qualification word: port `0x3F8` (bits 31:16), LEN8 (bit 4), ASIZE32 (bit 8), and advanced RIP by the decoded instruction length (`rip` steps by the 12-byte loop body) |
| `bytes=9` and `3C-IO-OK` on COM1 | the handler performed the real `IoWrite8` from root mode: those nine bytes are the VMM's writes, not the guest's |
| `sent=10` | the guest executed all ten `out`s and its own counter saw them |
| control B `ioExits=0 sent=10`, same guest and VMCB | with the map cleared the identical instructions take **no** exit: the IOPM is load-bearing |
| `lsr=0x0` in both runs | the UART's transmitter was still busy (THRE clear) when the guest read the LSR: that is device state, so the IN is not gated on it.  The same busy transmitter drops control B's back-to-back native bytes, which is why the control's marker is not on COM1; its evidence is the zero exit count with `sent=10` |

**One open harness question, measured and not explained.**  The *first* I/O
instruction a guest run executes is not attributed by this harness: no exit, no
`#GP`, no state change, and the access reaches the device natively.  It was
measured in two guest layouts (LSR first and OUT first: in both, the first access
is missing from the exit count and the remaining nine are present), and it is why
the guest's marker shows nine of its ten bytes.  The same effect is visible in
control A (`msrExits=1 gp=0` where §14.4 claimed `2/2`: the first intercepted MSR
access of that run is the missing one).  It is recorded as an open item, not
inferred away; the gate requires the attributable evidence above and the log
names the counts it saw.  This round's run narrows the shape: the guest's
`in al, dx` (0x3F953003) and the first `out dx, al` (0x3F953011, marker byte
`M`) are the two accesses that do not exit; the exit log's `#1` is the
*second* OUT at 0x3F95301D (`3`).  Every later I/O instruction exits, and the
MSR half of the same run lost none of its seven accesses, so the loss is not a
per-opcode or per-MSR-class rule.  It stays an open harness question.

### 15.3 The arming step: not reached, and why

The patch did what it was meant to do: **M3c now PASSes** (log above; the DxeMain
gate prints `SVM M3c: PASS on 1 CPU(s)`).  The next gate in the entry path is the
MSR/I/O policy KAT, and it now runs for the first time - in phase 5 the M3c
failure returned before it, so §14.4's `SVM MSR/IO policy: PASS` was never
measured on the harness:

```
[Sse42Hv] SVM MSR/IO policy: FAIL - 80/83 cases, first failure msr-row
[Sse42Hv] REFUSAL: stage=SVM MSR/IO policy test ... the MSRPM/IOPM policy table
          failed 3 of 83 cases (first: msr-row)
```

Three of the 83 KAT cases disagree with `mSvmMsrPolicy[]`/`SvmMsrPolicyLookup()`.
The run refuses there, which is the fail-closed behaviour the gate is for, so the
deferred launch is **not armed** and `SvmDeferredLaunch()` is never called.  The
arming code itself is unchanged from phase 5 and carries this round's proof
hooks, none of them exercised yet:

* `SvmHostCheckRelocatedCall()` calls `SvmHostCopyProbe()` through
  `SvmHostRelocated()` and checks that the returned RIP lies inside the copy (the
  same call the ExitBootServices wrapper makes for `SvmDeferredLaunch`);
* `SvmDeferredLaunch()` records its own entry RIP and whether it is in the copy,
  and the first `#VMEXIT` of a launched guest reports the exit path's RIP and
  copy membership;
* the `gBS->ExitBootServices` trigger checks the copy-sync manifest (`drift=0`)
  immediately before the relocated call and prints both addresses;
* `SvmRunIdentityMapTest()` installs the identity PML4 as the host CR3, runs a
  guest that loads its own CR3 and sets `CR0.PG`, and requires the CPUID and HLT
  exits to be handled while `CR3` is still the PML4 (with the guest's marker
  written after paging came on) - the SVM-specific piece that has no VT-x
  counterpart.

**The single next gap**: three rows of the MSR/I/O policy KAT.  It is a pure
table test (no VMRUN, no hardware), so it is the cheapest possible next step; the
arming step, the identity-map test and M3 all sit behind it.

> **This round:** the three cases were test defects (section 15.7), the KAT now
> measures 83/83, and the arming step ran and passed (section 15.8).

### 15.4 M3

**Not reached.**  The marker is still not from the payload.  The CI launcher's
Depex (`gSse42HvProtocolGuid`, installed by the test-only publish) is satisfied
only after the arming step, and the arming step is behind the failing policy KAT,
so the launcher is never dispatched on this image and no `CI-LAUNCHER:` line
appears.  Phase 5's two "known non-starters" are therefore still open in the same
order: (1) the policy KAT, (2) the I/O dependency, which is now *proved* rather
than suspected - with the UART blocks intercepted at CPL 0, the launcher's own
`CiPutC`/LSR polling would take `EXITCODE 0x7B` and be served by the handler.

### 15.5 Bochs versus silicon after this round

| # | divergence | state |
|---|---|---|
| 1 | the harness MSRPM layout is linear, not the APM's four blocks | **open**; the encoder programs both placements (§14.3 item 1) |
| 2 | the IOPM is consulted inside `allow_io()`, after the legacy permission path | **retired by 0016 when `BX_SVM_IOPM_ALL_CPL=1`**; the default keeps the old order, so the divergence is off, not removed |
| 3 | the harness has an HSAVE-corruption detector; silicon does not | open, and load-bearing (§14.3 item 3) |
| 4 | `TLB_CONTROL` is ignored | open (§13.5 item 1) |
| 5 | the first I/O instruction of a guest run is not attributed | **open, new this round** (§15.2) |

§14.3's item 2 is the one this round corrects: the harness does consult the map
for a CPL-0 guest (measured: nine `OUT`s exited at CPL 0); what it gets wrong is
the *order* relative to the legacy path, and that is what 0016 fixes.

### 15.6 The trimmed parity list

| # | item | state after phase 5b |
|---|---|---|
| 1 | `VMLOAD`/`VMSAVE` + `STGI`/`CLGI` sequencing | **the GIF re-arm half is closed** (section 15.13.1: `SvmDisable()` re-arms on every CPU, BSP included); `CLGI` around the root windows remains open |
| 2 | MSRPM + IOPM policy and handlers | **done**; the I/O exit is proved and the harness ordering is fixed; the TSC offset and the PM1_CNT row remain |
| 3 | CPUID overlay reuse | open (the intercept exists and forwards to hardware) |
| 4 | Deferred launch at EBS | built, hooked and **armed**; the relocated-call check, the identity-map test and the launcher's ReadyToBoot handoff are measured (section 15.8).  The launch itself waits on the launcher's 10 ms handoff timer, which did not signal in the run - the new gate |
| 5 | AP park + SIPI | open (design risk); the complete design is section 16.3 option 2.  The guest CPU set is pinned to the virtualized BSP in the meantime (section 16.4), so no AP is advertised to the OS |
| 6 | MADT for the vCPUs | **the fallback half is done**: the guest's MADT advertises only the BSP and the CPUID topology matches it (section 16.4).  A MADT that describes virtual APs is part of option 2, not of this round |
| 7 | S3 re-arm | open; the PM1_CNT row belongs here |
| 8 | Guest self-test | open |
| 9 | KAT parity | the MSR/I/O policy KAT is **83/83** (the three failures were test defects, section 15.7); CR table (35) green; register canary and AP-park KAT open |
| 10 | `boot-svm-k8` CI arm | open, and cheap once 4 is exercised |
| 11 | Flip `SSE42HV_SVM_BACKEND=1` | open by design |
| 12 | First silicon K8 rev F | open |

### 15.7 The three MSR-policy cases: the expectations, settled against the APM

At 80/83 the first failure was `msr-row`, and all three failures were
expectations, not `mSvmMsrPolicy[]`.  APM vol. 2 section 15.11 (MSR Intercepts)
and Table 15-8 (the four ranges the MSRPM covers) settle each case:

1. **`msr-row`, MSR `0000_0000`.**  The test required `Lookup.InTable` for
   every case, but this case exists to pin an *absence*.  The MSR is inside
   the first MSRPM block; its bits are clear, so the access is not intercepted
   (PassThrough).  On a K8 a native `RDMSR 0` faults because the MSR is not
   implemented - the hardware's answer, not the VMM's.
2. **`msr-row`, MSR `1234_5678`.**  Outside all four blocks there is no MSRPM
   bit at all.  Section 15.11 says that with `MSR_PROT` active an access to an
   MSR "not covered by the MSRPM" is intercepted anyway, so the access can
   neither pass through nor be shadowed, and the expectation for this case is
   an explicit refusal.  `SvmMsrPolicyLookup()` reports
   `SvmMsrRefuseUnmapped` (a named action) and `SvmHandleMsrExit()` answers
   `#GP(0)` with RIP unadvanced, which is what the part raises natively for an
   unimplemented MSR.  No row was invented: the MSR cannot be represented in
   the map.
3. **`mtrr-untouched`.**  MSRPM bytes `0x80..0xBF` are the whole
   `0x200..0x2FF` block, which contains byte `0x9D` - MSR `0277`, PAT.  PAT is
   not an MTRR: it is shadowed through `VMCB.Save.Pat` (APM Appendix B,
   state-save offset `268h`).  The MSRPM is per MSR (section 15.11, Table
   15-8), so the check names the 41 MTRR addresses themselves (`FE`,
   `200..20F`, `250..25F`, `268..26F`, `2FF`) and checks only their bits.

The case count is unchanged at **83**: 33 MSR row/encode cases (19 rows; the
14 with bits add one encode case each), 10 offset/encode cases, 38 I/O cases,
one MSRPM-shape and one EFER-view case.  A host replica built from the exact
functions in `Svm.c` reproduced `80/83, first failure msr-row` before the change
and `83/83` after it; the boot KAT then measured the same in Bochs:

```
[Sse42Hv] SVM MSR/IO policy: PASS - 83/83 cases; 21 MSR rows (14 intercepted,
          7 pass-through), 8 UART ports intercepted, both MSRPM layouts programmed
```

### 15.8 Past the KAT: armed, relocated, identity-mapped, and the new gate

With 83/83 the entry path continues into the arming step phase 5b listed as
unexercised.  The same run measured (full COM2, the driver log, in
`docs/logs/svm-k8-m3c-policy-com2.txt`; the launcher's COM1 in
`docs/logs/svm-k8-m3c-policy-com1.txt`):

```
[Sse42Hv] SVM: launch copy orig=0x3EC2C000 new=0x3EB12000 size=0x11A000,
          identity PML4=0x3FB60000 (both EfiReservedMemoryType, below 4 GiB)
[Sse42Hv] SVM: relocated call PASS - probe ran at 0x3EB52ED4, copy
          0x3EB12000..0x3EC2C000, original 0x3EC6CEC9; SvmDeferredLaunch
          0x3EC6D051 relocates to 0x3EB53051
[Sse42Hv] gBS->ExitBootServices hooked (original 0x3FE82DC4)
[Sse42Hv] SVM: deferred launch ARMED (Success) - relocated copy 0x3EB12000,
          identity PML4 0x3FB60000, ExitBootServices hook Success
[Sse42Hv] SVM: TEST marker protocol published (Success)
[Sse42Hv] SVM identity map: PASS - host CR3 0x3FC01000 -> 0x3FB60000
          (identity PML4), guest installed CR3 0x3F956000, cpuid=1 hlt=1
          other=0, guest marker=0xC3D1D0A5, exit-path rip=0x3EC692E7 (in copy=0)
```

| 5b's unexercised item | measured | status |
|---|---|---|
| `SvmHostCheckRelocatedCall()` | probe ran at `0x3EB52ED4` inside the copy `0x3EB12000..0x3EC2C000`; `SvmDeferredLaunch` `0x3EC6D051` relocates to `0x3EB53051` | **proved** |
| entry/exit RIP and copy membership | the identity-map run's exit path is `0x3EC692E7`, `in copy=0` - correct for a pre-EBS run whose exit path is the DXE image; the deferred-launch entry RIP is recorded but the launch itself did not happen | **partial** |
| copy-sync `drift=0` before the relocated call | not reached: the check lives in the `ExitBootServices` wrapper, and `ExitBootServices` was never called | **open** |
| `SvmRunIdentityMapTest()` | PASS: host CR3 `0x3FC01000` -> `0x3FB60000`, guest CR3 `0x3F956000`, 1 CPUID + 1 HLT exit, guest marker `0xC3D1D0A5` | **proved** |

The identity-map guest uses the same `SvmM3aBuildPageTables()` as M3a/M3b.  The
builder maps the PDPTE per 1-GiB window, and `SvmM3aGuestBlockMapped()` refuses
before `VMRUN` if any block page is unmapped; the run above is a
1-GiB run, where the block (`guest CR3 0x3F956000`) is in PDPT window 0.  A
3-GiB WinPE run places the block at `0xBFB48000` (window 2); with only
`PDPT[0]` mapped, the first fetch after `CR0.PG` triple-faults.  See
[`SVM_IDENTITY_MAP_PDPT.md`](SVM_IDENTITY_MAP_PDPT.md).

The launcher then ran - the test-only protocol publish satisfies its Depex -
and reached ReadyToBoot:

```
CI-LAUNCHER: DXE driver entry reached (driver protocol is installed)
CI-LAUNCHER: ReadyToBoot notification armed
CI-LAUNCHER: ReadyToBoot - arming the deferred handoff (one timer tick)
```

and nothing after it.  The 10 ms handoff timer did not signal before BDS gave
up (`BdsDxe: No bootable option or device was found`, then the Boot Manager
prompt), so `ExitBootServices` - and with it the launcher marker, the copy-sync
drift check and the deferred `VMRUN` - was **not reached**.  This is the new
gate, one step later than phase 5b's and in the launcher's
ReadyToBoot-to-timer seam, not in the SVM policy: the driver is armed and the
hook is installed, but nothing calls it.  M3 is still not reached (no
`CI-LAUNCHER: guest CPUID` line exists in the run).  The 240 s run was killed
with the handoff still pending: a 10 ms timer had 240 s to fire, so this is not
"slow", it is "not delivered" in this rig.

### 15.9 The shipped profile, measured

Both profiles are measured from the rebased tree with `build-profiles.ps1`
(warning-gated); phase 5b moved the `#endif` to the end of `Svm.c` so the
M3c code sits inside the `#if SSE42HV_SVM_LAUNCH` block and
`SSE42HV_SVM_LAUNCH=0` compiles:

| profile | bytes | SHA256 (prefix) | SVM instructions | disassembly |
|---|---|---|---|---|
| shipped, `SSE42HV_SVM_LAUNCH=0` | **631,104** | `D114921B0CB705FC` | **0** | 80,392 non-blank lines |
| launch, `SSE42HV_SVM_LAUNCH=1` | 694,336 | `685A5B8B49EA3981` | **8** (three `vmrun`; `vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi`) | - |

The eighth instruction relative to phase 4's seven is `AsmSvmLaunchGuest`'s
`vmrun` in `SvmExitAsm.S`, added for the deferred launch; the shipped image's
zero is the negative half of the pair.  The shipped image is 2,784 bytes larger
than phase 4's 628,320 - the delta is not SVM instructions, which is exactly
what the zero asserts.  The load-bearing half is that zero, and it is asserted,
not assumed.

That assertion now has a CI arm of its own:
`.github/workflows/svm-profiles.yml`, triggered on any push or pull request
touching `hw/svm/**` (plus `Sse42HvDxe.inf`, `hw/platform/DxeMain.c`, `hw/vmx/VmxHost.c` and the
build script).  It builds **both** profiles and fails if either does not
compile, if the shipped image contains one `vmrun`/`vmload`/`vmsave`/
`vmmcall`/`stgi`/`clgi`, or if the launch image contains no `VMRUN`.  That is
the check that catches a regression of the instruction pair.  The CI run
(success, 1m25s) shows: shipped **1,202,528 B / 0 SVM instructions**,
launch **1,370,848 B / 8 (3 `vmrun`)**.  The CI sizes are larger than the local
631,104/694,336 because the runner builds against the pinned modern edk2 tree;
the instruction pair - the assertion - is identical.

---

### 15.10 The handoff timer never ticked, and M3's next gate is the host stack

Phase 5c recorded its blocker as "the 10 ms handoff timer never signals".  This
round measured why, replaced the mechanism, got `ExitBootServices` and the
`VMRUN` to happen, and moved M3 to a new, smaller gate.

**The measurement.**  A diagnostic launcher armed a 100 ms
`EVT_TIMER | EVT_NOTIFY_SIGNAL` heartbeat timer at TPL_CALLBACK in its entry
point and printed every fifth notification.  It printed none: the ReadyToBoot
callback printed `tpl=8 ticks=0`, and nothing followed for the rest of the run
(`docs/logs/svm-k8-handoff-timer-diag-com1.txt`).  So the 10 ms handoff event
was not "slow" and not merely "starved" - it was never signaled at all.  EDK
II's `CoreSetTimer(TimerRelative, 100000)` stores
`TriggerTime = CoreCurrentSystemTime() + 100000`, and `CoreCurrentSystemTime()`
only advances in `CoreTimerTick()`, which only runs from the Timer
architectural protocol's interrupt handler.  On this path no tick reaches the
core, so the trigger time is never reached, `CoreCheckTimers` never calls
`CoreSignalEvent` on the handoff event, and no TPL_CALLBACK notification is
ever queued.  BDS does not supply the missing unwind either: after
`PlatformBootManagerUnableToBoot()`'s two "no bootable option" lines it sits
in `gBS->WaitForEvent(gST->ConIn->WaitForKey)`, a loop that only calls
`CoreCheckEvent` and signals the idle event - it never raises or restores the
TPL.  BDS's earlier `BdsWait` does not prove ticks either: the CI
`PcdPlatformBootTimeOut` is 0, so its 1 s wait loop never executes.

**The mechanism.**  The CI launcher owns no timer.  Its ReadyToBoot
notification drains the notifications still queued behind it, then calls
`gBS->ExitBootServices` itself.  The drain is two boot-service calls:
`RaiseTPL(TPL_HIGH_LEVEL)` followed by `RestoreTPL(TPL_APPLICATION)`.
`CoreRestoreTpl` then dispatches every pending notification above
TPL_APPLICATION - in particular the driver's own ReadyToBoot callback, which
was registered before the launcher's and is therefore still queued (EDK II
queues newest-first and dispatches FIFO) - and leaves the TPL at the level
`GetMemoryMap`/`ExitBootServices` are called from.  The UEFI-required
GetMemoryMap/ExitBootServices retry loop is unchanged.  There is no timer and
no fallback path left to get wrong.  (`hw/ci/launcher/CiLauncher.c`.)

**One more gate the handoff exposed.**  On the AMD bring-up path
`ShouldRunHereAmd()` returns FALSE after it has armed the launch and installed
the `gBS->ExitBootServices` wrapper, and the entry point returned
`EFI_UNSUPPORTED`.  EDK II's `CoreStartImage()` calls
`CoreUnloadAndCloseImage()` when an entry point returns an error, so the image
that owns the wrapper was being freed before anything could call it.  The
entry point now returns `EFI_SUCCESS` when `SvmDeferredLaunchArmed()` holds
(launch profile only), so the image stays resident; a build that refused
before arming still returns `EFI_UNSUPPORTED` and unloads exactly as before.
The "an inactive hypervisor must not boot an OS" gate is untouched: no
backend, no protocol, and the refusal record is still published
(`SVM: staying resident` in COM2).

**M3, measured.**  COM1/COM2 are `docs/logs/svm-k8-m3-handoff-com1.txt` and
`-com2.txt`.  The launcher's drain runs, then:

```
CI-LAUNCHER: ReadyToBoot - calling ExitBootServices (this triggers VMLAUNCH)
[Sse42Hv] SVM: ExitBootServices handoff - copy-sync drift=0, calling
          SvmDeferredLaunch through the relocated address 0x3EB24456
[Sse42Hv] SVM: deferred launch - entry rip=0x3EB24477 (in copy=1) ...
          VMCB=0x3F94C000
[Sse42Hv] SVM: launch guest's first #VMEXIT code=0x3EB12000 ...
```

`ExitBootServices` is now reached from the launcher itself, the copy-sync
`drift=0` check passes, the relocated call lands in the copy, and `VMRUN` is
entered (entry RIP inside the copy, HSAVE RIP inside the copy).  M3 is **not**
reached: the payload never prints its marker.  The first #VMEXIT record is
corrupt - `0x3EB12000` is the copy base, not an SVM exit code - and the guest
then resumes into a return address on its own stack: the firmware's `#GP` dump
shows `RIP=0x3FE7F619 RSP=0x3FE7F598 CR3=0x3FB60000` while the launch had
installed guest `CR3=0x3FC01000`, and Bochs logs
`access_write_linear(): canonical failure`.

**The single next gate: the SVM launch trampoline has no host stack.**
`AsmSvmLaunchGuest` builds its resume frame (VMCB pointer, `GuestState`,
`CpuIndex`, captured RIP/RSP/RFLAGS and the saved callee registers) on the
caller's stack, below the returned RSP.  The guest's RSP *is* the caller's RSP,
so the guest's own first calls overwrite that frame; on the first #VMEXIT the
trampoline reads it back as garbage and resumes from it.  The VT-x twin does
not have this problem: `VmxSetupVmcsHost()` points `VMCS_HOST_RSP` at a
dedicated per-CPU `HostStack` (`hw/vmx/Vmx.c`), so a VM exit switches stacks.  The
fix is the SVM equivalent: `VMRUN` with the host RSP on a dedicated,
identity-mapped host stack (the VMCB guest RSP stays the caller's), and resume
the guest from there.  That is a trampoline change plus one page per CPU; it
is not attempted in this round, and M3 stays at this gate until it lands.

**VT-x regression.**  The same launcher, rebuilt without `-SvmLaunch`, was run
on `core2_penryn_t9600` (120 s and 240 s runs identical).  The driver's
ReadyToBoot callback ran (the drain), `ExitBootServices` was reached, the
deferred `VMLAUNCH` fired and the guest ran the payload's CPUID workload in
VMX non-root: COM2 shows `launching BSP guest (VMLAUNCH, deferred)`,
`guest cpuid(1) raw: eax=0x1067A ...`, `guest CPUID hypervisor leaf OK`,
`ExitBootServices callback FIRED (launched=1)`, `exit-summary why=ebs
total=146 ... cpu-exits 0=119 1=27`, and `ExitBootServices: host state is in
reserved memory - VM-exits remain fully operational`.  The launcher's
post-EBS COM1 text was not captured in this local run (the capture ends at the
EBS call; the CPUID workload is proved driver-side), so the hosted `boot` arm
is what must confirm the COM1 string.  The launch itself is not regressed.
(`docs/logs/vtx-launcher-direct-ebs-com2.txt`.)

**The shipped profile.**  The new code is inside `#if SSE42HV_SVM_LAUNCH`
(`hw/platform/DxeMain.c`) or in the CI-only launcher, so the shipped image is unchanged.
`build-profiles.ps1 -Profiles prod` built it warning-free at **631,104 B**
(80,349 disassembled instructions) with **0** `vmrun`/`vmload`/`vmsave`/
`vmmcall`/`stgi`/`clgi`; the same build with `-SvmLaunch` is **694,496 B** and
contains exactly **8** SVM instructions (three `vmrun`, plus `vmmcall`,
`vmload`, `vmsave`, `stgi`, `clgi`) - the positive/negative pair is intact.
`svm-profiles.yml` re-measures both builds in CI.


## 15.11 The host stack, the RDMSR width, and the next gate

The previous round ended at the first #VMEXIT of the deferred launch: the
trampoline read the copy base (`0x3EB12000`) as the exit code, then resumed the
guest from that corrupted frame and the firmware took a canonical fault.  This
round proves the mechanism, gives the SVM launch the host stack VT-x has always
had, fixes the next gate the launch exposed, and records where it stops now.

### 15.11.1 The mechanism, measured

`AsmSvmLaunchGuest` builds its resume frame on the SVM launch host stack, not
on the caller's stack at `[caller RSP - 0x88, caller RSP)` - a range that
overlaps the guest's RSP (`RSP + 8`) by construction.  The final run measures
the overlap with the canonical VMCB (the page `VMRUN` was actually given in
RAX, so its save area is the CPU's own record, not something the exit path read
back):

```
[Sse42Hv] SVM: launch prepare - guest rip=0x3EB245BA rsp=0x3FE7F5A0 ...
[Sse42Hv] SVM: launch frame DIAG - guest rsp at exit=0x3FE7EE90, guest
          rip at exit=0x3F07A005; caller-stack frame would be
          0x3FE7F510..0x3FE7F598, overwritten bytes=0x708; host frame
          0x3F95BE78..0x3F95BF00, overlap=0x0; canonical exitcode=0x72
[Sse42Hv] SVM: launch guest's first #VMEXIT code=0x72 - exit path
          rip=0x3EB4FB57 (in copy=1), HSAVE rip=0x3EB13463, host
          CR3=0x3FB60000, guest CR3=0x3FC01000
```

The guest's RSP at the first exit is `0x708` below the old frame's top, so its
own pushes had overwritten the whole 0x88-byte frame (and 0x680 bytes below
it).  The same measurement shows the new host frame untouched: the guest RSP is
not in `[0x3F95BE78, 0x3F95BF00)`.  The first exit code is now a real SVM exit
code (`0x72`, CPUID), the exit path and HSAVE RIP are inside the relocated
copy, and the host CR3 is the identity map while the guest CR3 is the
firmware's.  This is the confirmation the previous round lacked; the fix was
not built on a guess.

The architectural asymmetry is worth stating in the design: **VT-x saves and
restores `HOST_RSP` from the VMCS, so the host stack is a field the VMM names;
SVM's `VMRUN` uses whatever RSP is, and `#VMEXIT` returns to it.**  On VT-x the
stack switch is described to the CPU; on SVM it has to be arranged before the
instruction.  That is why the SVM fix is a trampoline change, not a VMCB field.

### 15.11.2 The host stack

One host stack per CPU, in the same `EfiRuntimeServicesData` VCPU block as the
VMCB and HSAVE page:

* **location**: `SVM_VCPU_HOST_STACK_PAGE` (16) of the per-CPU block; the block
  grows from 16 to 24 pages, so pages 16..23 are the stack and page 15 remains
  the M3a spare page table;
* **size**: 8 pages = **32 KiB**, the same `VMX_HOST_STACK_SIZE` the VT-x twin
  uses.  The exit path is C (CPUID, I/O, MSR and HLT handlers, including
  `DEBUG` printing), not a handful of instructions; a 4 KiB page would be a
  guess.  The top `0x100` bytes are the VT-x-style guard, so `RSP` starts at
  `base + 0x8000 - 0x100` and never at the top edge;
* **mapping**: the block is allocated below 4 GiB, and `SvmVcpuPrepare()`
  checks `VmxHostVaToPa(HostStack)` equals the block's physical address, so the
  identity PML4 (0..4 GiB) maps it.  A mismatch is a refusal;
* **alignment**: the block is page aligned and the top is 16-byte aligned
  (`0x8000 - 0x100`).  The trampoline's 0x88-byte prologue leaves RSP at
  8 mod 16, the ABI's function-entry alignment; every call site subtracts
  8 mod 16 before `call`, so the callee enters at 8 mod 16.  The run-loop frame
  ends at the same alignment, so the shared spill/dispatch block is correct for
  both entry points;
* **the switch**: `SvmDeferredLaunch()` passes `HostStackTop` as the fifth
  argument.  The trampoline captures the caller's RIP/RSP/RFLAGS, loads RSP
  from that argument, builds the frame on the host stack, calls
  `SvmLaunchGuestPrepare()`, restores the caller's non-volatile registers and
  `VMRUN`s with RSP still on the host stack.  The guest's RSP is the captured
  caller's RSP and is never changed.  On the host unwind the trampoline writes
  the caller's return address back at `[caller RSP - 8]` (the guest may have
  overwritten it) and `ret`s, so the caller's stack is exactly as a normal
  return would leave it.

### 15.11.3 The next gate the launch exposed: RDMSR width

With the frame intact the launch entered the guest and its first exit was a
CPUID.  The next fault was precise: a #GP at `LocalApicTimerDxe`'s
`WriteLocalApicReg` (`rip=0x3F079D76`) with
`RAX=0x69746E65FEE00000` - the low half was the correct APIC base, the high
half was the CPUID vendor word left in RDX.  `SvmHandleMsrExit()` wrote the full
64-bit value to RAX for a 64-bit guest and never wrote RDX; `RDMSR` always
writes `EDX:EAX`, so the APIC-base read produced a non-canonical address.  The
fix writes both 32-bit halves on every guest width.  The same pass also
inherits the live FS/GS bases into the VMCB segment records and the live CR8
into `IntCtl.V_TPR`; the latter is 0 on this firmware (EDK II implements
TPL_HIGH by disabling interrupts) but is the architecture's guest TPR.

### 15.11.4 Where it stops now, and the single next gate

After the RDMSR fix the guest runs; the first exit is still `0x72` and no
exception exit occurs.  What the VMM sees next is a repeat of **PciSioSerialDxe's
serial-port probe** at `rip=0x3EA64CAA`:

```
[Sse42Hv] SVM: CPU0 I/O #10 IN port=0x3FE size=1 value=0x30 ...
[Sse42Hv] SVM: CPU0 I/O #11 IN port=0x3FC size=1 value=0x3  ...
[Sse42Hv] SVM: CPU0 I/O #12 IN port=0x3FD size=1 value=0x60 ...
[Sse42Hv] SVM: CPU0 I/O #13 IN port=0x2FE size=1 value=0x30 ...
[Sse42Hv] SVM: CPU0 I/O #14 IN port=0x2FC size=1 value=0x3  ...
[Sse42Hv] SVM: CPU0 I/O #15 IN port=0x2FD size=1 value=0x20 ...
```

and no COM1 write: the launcher never regains control, so there is still no
`CI-LAUNCHER: guest CPUID.40000000H` line.  The VMM is not corrupting the
first exit; the guest is stuck in a firmware serial-port path after the launch.

**The single next gate: the guest does not return from the firmware's
post-`VMRUN` `gBS->RestoreTPL`/`ExitBootServices` path to the launcher; it
repeats PciSioSerialDxe's serial-port probe instead.**  The next measurement
must name why that firmware driver runs in a loop (its timer event being
dispatched while the firmware is still tearing down, or a UART status the
handler returns that keeps it polling); only then can M3's payload marker be
reached.

**Closed in section 15.12.**  The UART status was correct; the loop was the
terminal driver's 20 ms `TimerEvent` being dispatched by the guest's first TPL
restore, with an exit path slower than the period.  The launch now quiesces the
timer and M3 is reached on one CPU.

### 15.11.5 VT-x regression and the shipped profile

**VT-x regression.**  The same launcher rebuilt without `-SvmLaunch` was run
on `core2_penryn_t9600` (2 CPUs).  The deferred `VMLAUNCH` fired from the
launcher's `ExitBootServices`: `launching BSP guest (VMLAUNCH, deferred)`,
`guest cpuid(1) raw: eax=0x1067A ...`, `guest CPUID hypervisor leaf OK`,
`ExitBootServices callback FIRED (launched=1)`, `exit-summary why=ebs
total=146 ... cpu-exits 0=119 1=27`, and `ExitBootServices: host state is in
reserved memory - VM-exits remain fully operational`.  COM1 captured two
post-EBS bytes (`IR`) after the `calling ExitBootServices` line: the output
path is alive, but the full launcher string is still not captured locally, so
the hosted `boot` arm remains the authority for that string.  The launch itself
is not regressed.

**The shipped profile.**  At the §15.11 tip, `build-profiles.ps1 -Profiles prod`
built it warning-free at **631,104 B** with **0** `vmrun`/`vmload`/`vmsave`/
`vmmcall`/`stgi`/`clgi`; the same build with `-SvmLaunch` is **695,712 B** and
contains exactly **8** SVM instructions (three `vmrun`, plus `vmmcall`,
`vmload`, `vmsave`, `stgi`, `clgi`).  The positive/negative pair is intact; the
CI `svm-profiles` arm re-measures both, and section 15.12.4 has this round's
re-measurement.

## 15.12 The timer, not the UART: why the guest never returned, and M3

Section 15.11.4 left one question open: after the first real `#VMEXIT` the guest
re-entered `PciSioSerialDxe`'s serial-port probe thousands of times instead of
returning to the launcher.  The first hypothesis - a stale or always-ready UART
status returned by the I/O proxy - is **disproved by measurement**.  The proxy
returned the 16550's real status; the loop was the firmware's own timer-event
dispatch, made unbounded by the launch context and by the cost of the VMM's
synchronous serial log.

### 15.12.1 The measured status bytes

`docs/logs/svm-k8-m3-host-stack-com2.txt` is the baseline capture.  Its launch
exits #10..#24 (the first four iterations) are:

```
I/O #10 IN port=0x3FE size=1 value=0x30
I/O #11 IN port=0x3FC size=1 value=0x3
I/O #12 IN port=0x3FD size=1 value=0x60
I/O #13 IN port=0x2FE size=1 value=0x30
I/O #14 IN port=0x2FC size=1 value=0x3
I/O #15 IN port=0x2FD size=1 value=0x20
```

and the cycle repeats unchanged (#16..#21, #22..#24).  The values are the
UART's registers, not a cache:

| port | register | measured | a 16550 with an empty FIFO |
|---|---|---|---|
| `0x3FE` / `0x2FE` | MSR | `0x30` (CTS, DSR) | Bochs asserts CTS/DSR by default (`serial.cc`: `modem_status.cts = 1`, `dsr = 1`); with no modem DCD/RI are 0 |
| `0x3FC` / `0x2FC` | MCR | `0x03` (DTR, RTS) | the firmware's own initialisation set both; MCR read returns exactly those bits |
| `0x3FD` | LSR | `0x60` (THRE, TEMT; DR=0) | the reset/empty value: transmitter holding and shift registers empty, **no data ready** |
| `0x2FD` | LSR | `0x20` (THRE; TEMT=0) | one character is still shifting on COM2 because the host's DEBUG line is being written there |

The `IN 0x3FD` path never sets bit 0, so the "always data ready" explanation is
not what happened.  The decode is also exact: `EXITINFO1=0x3FD0211` is
`port << 16 | ASIZE64 (0x200) | LEN8 (0x10) | IN (0x1)`, the handler decodes
`Port=0x3FD` and `Size=1`, reads `IoRead8(0x3FD)`, and writes the value back to
RAX.  The IOPM covers `0x2F8..0x2FF`, and the COM2 exits are the proof that the
second UART block is intercepted.  The only architectural inaccuracy is that a
one-byte `IN` writes the whole RAX instead of merging into AL; the guest's
`SerialReadRegister` consumes AL and the marker path agreed, so it is not the
gate.  The rewrite keeps the full-width writes for `IN AX/EAX`.

The three-read sequence identifies the caller.  `TerminalDxe` arms one periodic
`TimerEvent` per serial device (`Terminal.c`: `SetTimer(..., TimerPeriodic,
KEYBOARD_TIMER_INTERVAL)`, and `Terminal.h` pins
`KEYBOARD_TIMER_INTERVAL = 200000` = **20 ms**).  Its notification calls
`SerialIo->GetControl` (`TerminalConIn.c`), which reads MSR, then MCR, then
`SerialReceiveTransmit`, which reads LSR (`SerialIo.c`).  Two terminal devices
therefore produce the six reads per tick, and the baseline's 3,169 I/O exits
are 9 M3c OUTs plus 3,160 launch exits = **526 full six-read iterations plus
four reads** - exactly the two terminal devices on one tick, repeated.

### 15.12.2 The TPL restore is where the loop lives

The launch is called from `Sse42HvDeferredLaunch` inside a
`gBS->RaiseTPL(TPL_HIGH_LEVEL)` window.  On a successful VMRUN the guest
resumes at the caller's next instruction, which is:

```
OldTpl = gBS->RaiseTPL (TPL_HIGH_LEVEL);
Status = LaunchFn (...);        /* the guest resumes here */
gBS->RestoreTPL (OldTpl);       /* <-- the guest runs this */
```

`CoreRestoreTpl` (`MdeModulePkg/Core/Dxe/Event/Tpl.c`) re-enables interrupts and
runs `while (gEventPending != 0) { ... CoreDispatchEventNotifies (...) }`.  The
terminal event is pending; its notification performs six I/O exits; the timer
fires again 20 ms later and re-signals the same event.  On silicon the
notification costs microseconds and the queue drains.  In this VMM each exit
also wrote a synchronous DEBUG line to COM2 at 115200 baud, so the handler took
much longer than 20 ms and the event was re-queued while it ran.  The
`while (gEventPending)` loop could never empty, so the guest never returned to
the EBS wrapper.  The same loop can reappear at the event-lock release inside
`CoreExitBootServices` (`CoreNotifySignalList (&gEfiEventExitBootServicesGuid)`).

The fix is in the launch, not in the UART model:
`SvmLaunchQuiesceTimer()` stops the firmware's periodic timer through
`EFI_TIMER_ARCH_PROTOCOL.SetTimerPeriod(0)` and drains already-queued
notifications **in root mode** before `RaiseTPL`.  The guest's
`gBS->RestoreTPL` then finds an empty queue; the timer is the same one
`CoreExitBootServices` disables a few instructions later.  The per-exit DEBUG
is also capped at `SVM_IO_LOG_LIMIT` (64) exits, with the counters still
counting, so a slow serial channel cannot itself become a scheduling gate.

### 15.12.3 M3: the payload marker (1 CPU)

With the timer quiesced, the same launcher reaches the payload and prints on
COM1 (`docs/logs/svm-k8-m3-marker-com1.txt`):

```
CI-LAUNCHER: ExitBootServices returned
CI-LAUNCHER: guest CPUID.40000000H eax=0x0000000000060F82 ebx=0x0000000000010800 ecx=0x0000000000002001 edx=0x000000001789FBFF
CI-LAUNCHER: guest workload done - halting
```

and the VMM reports the launch's own exit counts at the marker
(`docs/logs/svm-k8-m3-marker-com2.txt`):

```
SVM M3: payload CPUID.40000000H reached - launch exits=864
        (cpuid=13 io=845 msr=6 other=0), io bytes=845
```

The counts are reset immediately before VMRUN, so they are the launch's, not
the M2/M3c tests'.  The I/O count includes the marker's own COM1 characters:
`CiPutC` polls LSR and writes THR, so each character is two intercepted
accesses.  The CPUID values are the emulated K8's answer for leaf `0x40000000`,
not the product's vendor overlay (still the open item of section 13.7 item 3);
the marker is the evidence that the payload ran after `ExitBootServices`, which
is what M3 requires.

**The 2-CPU run does not reach the marker; the next gate is the AP wakeup.**
After the timer fix it gets through `ExitBootServices`, sends an INIT-SIPI to
AP1 (`bochs.log`: `Deliver INIT IPI`, `Deliver Start Up IPI`, then no further
I/O), and stops.  A diagnostic-only PAUSE intercept (temporary, not committed)
logged 64 pauses: the last 35, including #62 and #63, at guest RIP
`0x3F0FC8B2`.  COM1 loads `CpuDxe.efi` at `0x3F0F1000`, so the offset is
`0xB8B2`; `CpuDxe.map` places `WaitApWakeup` at `0xB89C..0xB8B8` and the
disassembly has `pause` at `0xB8B2`.  `MpLib.c`'s `WaitApWakeup` spins in
`InterlockedCompareExchange32(StartupApSignal) != 0` / `CpuPause()` until the
AP clears the startup signal.  The INIT-SIPI is delivered, but the AP never
clears it, so `MpInitChangeApLoopCallback` never reaches its
`while (mNumberToFinish > 0)` loop.  This is **proved** by the RIP; the 1-CPU
M3 is also proved.  The next gate is the AP wakeup / `StartupApSignal`
handshake, settled in section 15.12.5: it is the driver's own GIF handling, not
the emulator and not EDK II, and it is **not** common to both backends - the
VT-x arm stalls at the same callback for a different reason.  Evidence:
`docs/logs/svm-k8-m3-2cpu-pause-com2.txt`.

### 15.12.4 VT-x and the shipped profile

The quiesce and the log cap are inside `#if SSE42HV_SVM_LAUNCH`; a build
without `-SvmLaunch` does not compile them into the launch path.  The deferred
`VMLAUNCH` regression was re-measured this round on `core2_penryn_t9600`:

* **2 CPUs**: `launching BSP guest (VMLAUNCH, deferred)` fires, the guest's
  `cpuid(1)` is emulated (`guest CPUID hypervisor leaf OK`), the
  `ExitBootServices callback FIRED`, and the exit summary is
  `why=ebs total=146 r0=7 r10=82 ... cpu-exits 0=119 1=27`.  COM1 captures only
  the two bytes `IR` after the `calling ExitBootServices` line.
* **1 CPU**: the same launcher and image produce the full COM1 string -
  `IRCI-LAUNCHER: ExitBootServices returned`, then
  `CI-LAUNCHER: guest CPUID.40000000H eax=0x40000001 ebx=0x34657353
  ecx=0x44764832 edx=0x6578`, then `guest workload done - halting`.

So the 2-CPU COM1 gap is not a serial-driver defect and not the deferred
`VMLAUNCH`: it is the same firmware AP-parking wait as the SVM run, but
section 15.12.5 shows it is not the same mechanism - on VT-x the INIT and the
SIPI are emulated by the driver, and the AP guest faults on the firmware's
real-mode-to-protected-mode transition.  The two bytes `IR` immediately precede
the launcher string on the 1-CPU run (their origin is not identified; they do
not break the marker line).  The hosted `boot` arm's string check is therefore
satisfied by a single-CPU arm; a 2-CPU arm needs the AP lifecycle parity named
in 15.12.3.

The shipped profile builds the launch machinery unconditionally:
`SSE42HV_SVM_LAUNCH` and `SSE42HV_SVM_BACKEND` are gone; the CI
`svm-profiles` arm asserts the shipped image's 8 SVM instructions.  The
measurements in the round's tree (both builds warning-free) predate that
unconditional profile: the shipped image is **631,104 B**, SHA256
`3F426C0A9BC7EB458A758BA33FBEC8E5D7F48A87AB48C6BD860CE7B452178030`, with
**0** SVM instructions; the launch image is **697,056 B**, SHA256
`C0219A03C590E3B0D0EEA877587D33D9048E91BBE3454D220849C549FA112508`, with
exactly **8** (three `vmrun`, plus `vmmcall`, `vmload`, `vmsave`, `stgi`,
`clgi`).  The launch image is 256 bytes larger than the previous round's
696,800 because section 15.12.5 adds `SvmDisableAndRearm()`; the shipped image
is the same size and does not contain the new code.

### 15.12.5 The 2-CPU gate: `#VMEXIT` clears GIF, and the AP kept it clear

**Where the AP stops (proved).**  The SIPI is not lost on the way out: on the
2-CPU SVM arm the firmware's ExitBootServices callback sends the INIT and the
SIPI, and the AP's state at each delivery was read with a diagnostic build of
Bochs (local, not committed) that prints the activity state, the event mask,
the pending-event word and GIF:

```
[DIAG] INIT cpu=1 state=1 mask=0x00000f40 pend=0x00000000 async=0x00000001 rip=0x3f0f2001 cs=0x0038
[DIAG]   gif=0 svm_guest=0
[DIAG] SIPI cpu=1 state=1 mask=0x00000f40 pend=0x00000004 async=0x00000001 vec=0x87 rip=0x3f0f2001 cs=0x0038
[DIAG]   gif=0 svm_guest=0
[CPU1 ] CPU 1 started up by APIC, but was not halted at that time
```

`state=1` is HLT - the firmware's own `PlaceAPInHltLoop` (`MpLib.c`) - so the AP
is parked exactly where the firmware put it, and the startup signal is the only
thing missing.  `pend=0x4` is the INIT, latched but not taken; `gif=0` is the
global interrupt flag.  A SIPI only starts a processor in the wait-for-SIPI
state, so the single SIPI this firmware sends on AuthenticAMD
(`BaseXApicX2ApicLib`, `SendInitSipiSipiAllExcludingSelf`, skips the second one
for AMD) is dropped.  The AP stays halted, never enters `ApWakeupFunction`,
never clears `StartupApSignal`, and the BSP spins in `WaitApWakeup` - the RIP
the PAUSE intercept proved in 15.12.3.

**Why GIF was clear (proved).**  `#VMEXIT` clears GIF (AMD64 APM Vol. 2 section
15.6: "Disables interrupts by clearing the GIF, so that after the #VMEXIT, VMM
software can complete the state switch atomically"), and while GIF is clear the
processor holds every event pending (section 15.17; section 15.13.4 for INIT).
The AP's M2 test ends in `#VMEXIT`; `SvmDisable()` then restored `EFER`, and the
AP went back to the firmware's HLT park with GIF=0.  Nothing in the driver ever
executed `STGI`: the wrappers were assembled, but no call site used them.  So
this is the driver's layer, not EDK II's and not the emulator's - Bochs models
15.6 faithfully, and the same sequence on silicon latches the firmware's INIT
the same way.  (The 1-CPU run never noticed: it has no AP to wake.)

**The fix: every exit from SVM re-arms, BSP included.**  `SvmDisable()` now
executes `STGI` before restoring `EFER` (`STGI` is #UD once `SVME=0`) whenever
`SSE42HV_SVM_LAUNCH` is built, and `SvmDisableAndRearm()` is gone.  Keeping a
separate "re-arm" entry point was the defect: it made the correct behaviour look
AP-specific, and every BSP call site used the plain variant, so from the first
SVM test until the deferred launch's `VMRUN` the firmware's timer, NMI and SMI
delivery was held by GIF=0.  A later `VMRUN` sets GIF for its guest regardless,
so re-arming during driver entry cannot weaken the launch.

**The 1-CPU fingerprint moves 864 -> 810, measured.**  The composition is no
longer inferred; both numbers are from the same OVMF launcher, and the delta was
measured by running a control build (`SSE42HV_SVM_CONTROL_NO_REARM=1`) and the
fixed build with the same `SSE42HV_SVM_IO_HISTOGRAM` instrumentation:

| build | exits | cpuid | io | msr |
|---|---:|---:|---:|---:|
| control (no BSP re-arm), histogram build | 850 | 13 | 831 | 6 |
| fixed (general re-arm), histogram build | 796 | 9 | 783 | 4 |
| **delta** | **-54** | **-4** | **-48** | **-2** |
| control (no BSP re-arm), clean build | 864 | 13 | 845 | 6 |
| **fixed, clean build (pinned)** | **810** | **9** | **797** | **4** |

The histogram, bucketed by (port, guest RIP) over exactly the launch's exits,
names the 48 I/O exits:

| port | guest RIP | control | fixed | delta |
|---|---|---:|---:|---:|
| `0x3FD` (COM1 LSR) | `in al, dx` in TerminalDxe | 739 | 695 | -44 |
| `0x2FD` (COM2 LSR) | `in al, dx` in TerminalDxe | 52 | 48 | -4 |
| `0x3F8` (COM1 THR) | `out dx, al` (payload marker) | 40 | 40 | 0 |

The earlier report's "eight more TerminalDxe six-read iterations (48)" is
**wrong in detail**: the extra exits are 44+4 single-byte **LSR polls**, not
eight repeats of a six-read MSR/MCR/LSR sequence.  The terminal handler in this
firmware reads the line-status register once per poll; no MSR/MCR read appears
in any launch bucket on either build.  The mechanism is still the one the report
inferred - a timer tick that used to stay latched is serviced during boot - and
section 15.13.1 proves it with a timer event instead of counting bytes.  The
clean 864/810 pair is the pinned fingerprint; the 850/796 pair exists only to
make the histogram comparison same-overhead (the histogram's per-exit lookup
costs 14 TerminalDxe iterations of timing on both sides).

**The 2-CPU result (proved).**  The same rig now shows the AP reset and started
by the firmware's own INIT-SIPI:

```
[DIAG] INIT cpu=1 state=1 ... gif=1 svm_guest=0
[CPU1 ] cpu software reset
[CPU1 ] CPU[1] is an application processor. Halting until SIPI.
[DIAG] SIPI cpu=1 state=3 ... vec=0x87
[DIAG]   gif=1 svm_guest=0
[CPU1 ] CPU 1 started up at 8700:00000000 by APIC
```

and the payload completes on COM1:

```
CI-LAUNCHER: ExitBootServices returned
CI-LAUNCHER: guest CPUID.40000000H eax=0x0000000000060F82 ebx=0x0000000000010800 ecx=0x0000000000002001 edx=0x000000001789FBFF
CI-LAUNCHER: guest workload done - halting
```

with the VMM summary `SVM M3: payload CPUID.40000000H reached - launch
exits=1159 (cpuid=20 io=1130 msr=9 other=0), io bytes=1130`.  That is 55 fewer
than the AP-only-re-arm measurement of 1224: the BSP re-arm removes the same
latched-timer work here, plus one more I/O exit.  The extra exits over the
1-CPU launch are the firmware's EBS AP handshake running inside the launch
guest: `MpInitChangeApLoopCallback`, the AP's INIT-SIPI, `RelocateApLoop` and
the terminal work it unblocks.  Both CPUs ran the M2 guest earlier in the same
boot (`SVM M2: PASS on 2 CPU(s)`); the launch itself runs only on the BSP
because the AP is not virtualized in this design - it is the CPU the firmware
hands to the OS.

**The post-merge re-measure is 1164, and its cause is bisected.**  The same
OVMF launcher and the same Bochs binary, rebuilt from the merge tree, reach the
same marker,
`MpInitChangeApLoopCallback() done!` and `SVM M2: PASS on 2 CPU(s)`, but report
`launch exits=1164 (cpuid=20 io=1135 msr=9 other=0), io bytes=1135`.  The whole
+5 is I/O; CPUID and MSR counts did not move.

The cause is **bisected, not inferred**: (1) the branch-tip evidence firmware
(`OVMF-ci-launcher.fd`, SHA256 `DECEE070...FA4DE854`) still reports **1159**
under the same rig; (2) rebuilding the merged tree with only
`hw/emu/EmulatorKAT.c` swapped back to its pre-merge content restores **1159**;
(3) restoring the landed `XSAVE_LEGACY_FDP` KAT fix returns **1164**.  The +5 is therefore
the landed KAT fix shifting boot timing by one terminal poll tick, **not** an
SVM change and not the merge resolution.  The five extra I/O exits are not
decomposed by port/RIP in this round; the class split (`io +5`, `cpuid +0`,
`msr +0`) is measured.

**The 2-CPU launch count is fragile, and that is the real lesson.**  It counts
one particular guest's exits in this OVMF/launcher image, so an unrelated
change to boot timing (the KAT fix added two FXSAVE/XRSTOR passes and changed
the image layout) can move it.  A future change that moves it is **not
automatically a regression** and must be bisected one file at a time, as above,
before anyone calls it one.  What must hold is the invariant: the payload
marker is reached from the launch, the firmware's ExitBootServices AP callback
completes (`MpInitChangeApLoopCallback() done!`), `M2: PASS on 2 CPU(s)`, and
`GIF=1 whenever firmware runs`.  On the merged tree all four hold at 1164.

**The 1-CPU result is the new pinned 810:** `launch exits=810 (cpuid=9 io=797
msr=4 other=0)` and the same marker, on the same image.  The delivered lines are
`docs/logs/svm-k8-m3-2cpu-rearm-com1.txt` / `-com2.txt` and
`docs/logs/svm-k8-m3-1cpu-rearm-com2.txt`.

**The VT-x arm: the VM86 handover was already correct; the AP's APIC base was
not (proved, section 15.13.2).**  The earlier reading of this stall - "the guest
runs the protected-mode entry while the physical CPU is still VM86/CPL3" - is
wrong, and the three Bochs lines it was based on are the *intercepted* VM86
instructions, not a failure: `LGDT: CPL != 0 causes #GP` and the two
`MOV_Rd/RdCR0: CPL!=0 not in real mode` messages are what Bochs prints when the
firmware's 16-bit stub executes those privileged opcodes in VM86; the driver's
#GP interception handles each one and advances the guest.  After the stub's
`mov cr0` the driver performs the VM86-to-protected transition in the VMCS
(`RFLAGS.VM=0`, `CS/SS` DPL0, `RIP=Rip+3`), and the AP then takes **CPL0 CR
access exits** (`CR3 0x3FC01000` at `0x3F565043`, `EFER LME` at `0x3F565051`,
`CR0 0x80000033` at `0x3F56505A`) and runs 64-bit CpuDxe code
(`RestoreVolatileRegisters` at `0x3F0FBFA3`, `SaveVolatileRegisters` at
`0x3F0FBF22`).  A CPL3 `mov cr3`/`wrmsr` would have raised #GP and produced
exception exits, not those CR/MSR exits.  The transition mechanism is therefore
already the architectural one: VM86 cannot perform it, so the #GP is intercepted
and the VMM applies the state change atomically before re-entry - no new
handover was needed.

What actually failed is the AP's identity inside the launch guest.  The
firmware's ExitBootServices notification runs *inside* the VT-x guest and wakes
the AP; the AP's `ApWakeupFunction` first resolves itself with
`GetProcessorNumber` -> `GetApicId` -> `GetApicMode` -> RDMSR
`IA32_APIC_BASE`.  That RDMSR is intercepted and answered from the RELOCATED
image copy, whose `mApicBaseValid[]` was still the `VmxHostPrepare` snapshot
(false).  The lazy seed read the host's live MSR - host state, not the guest's
virtual platform - and got 0, so `GetApicId` read the xAPIC ID register at
physical address 0x20 and returned 0.  `GetProcessorNumber` then matched the
BSP's slot, `GetApState` there was not ready, the AP skipped `RelocateApLoop`,
`mNumberToFinish` was never decremented, and the BSP spun in
`MpInitChangeApLoopCallback`'s `while (mNumberToFinish > 0)`.

The diagnostic proof, from the AP's own MpLib path (local test-only edk2 prints,
COM1):

```
[APDBG] wake apic=0 initapic=1 mode=1 apicbase=0x0 idx=0 st=Success state=0 sig=0x0 initflag=2 hob0=0 hob1=1
```

`initapic=1` (the CPU knows it is AP1) while `apic=0`, `mode=1` (xAPIC) and
`apicbase=0` (the virtualization returned no APIC base) is the whole defect.

**The fix.**  `ApicPublishVirtualPlatform()` seeds every vCPU's guest-visible
`IA32_APIC_BASE` with the platform's architectural base (the BSP's already-valid
base, else `0xFEE00000`), marks it valid, and publishes the base / validity /
x2APIC-mode arrays into the relocated copy.  It runs once right after
`VmxHostPrepare()`, before any guest exists, and again from the x2APIC platform
lock.  The guest-visible APIC base is a virtualized resource (`ApicSetBaseMsr`
pins the base and only lets the guest toggle the two software enables), so it
must never be seeded from the host MSR in the first place.

**The result (proved).**  With the fix the same VT-x 2-CPU arm reaches the
payload and the handshake completes:

```
[Sse42Hv] exit-summary why=ebs total=146 r0=7 r10=82 ... cpu-exits 0=119 1=27
[Sse42Hv] AP1: CR3 access=0 reg=0 value=0x3FB6A000 rip=0x3FB6B00B  ; RelocateApLoop's mov cr3
MpInitChangeApLoopCallback() done!
CI-LAUNCHER: ExitBootServices returned
CI-LAUNCHER: guest CPUID.40000000H eax=0x0000000040000001 ebx=0x0000000034657353 ecx=0x0000000044764832 edx=0x0000000000006578
CI-LAUNCHER: guest workload done - halting
```

and the APDBG path after the fix is `apic=1 mode=2 apicbase=0xFEE00C00 idx=1
state=1` -> `invoke RelocateApLoop` -> `RelocateApLoop entered apic=1` ->
`WhoAmI st=Success num=1 apic=1`.  The 1-CPU VT-x arm is unchanged: `why=ebs
total=146`, same marker.  Both 2-CPU arms now complete.

## 15.13 The two remaining AP-side gaps, closed

**Status: both closed.**  Item 1, the BSP GIF re-arm, is closed in
section 15.13.1; item 2, the VT-x AP's APIC identity, is closed in section
15.13.2.  The only *SVM* work left is the OS-AP path and real hardware, listed
in section 15.13.3.

### 15.13.1 The BSP GIF re-arm: hazard, change, fingerprint, proof

**The hazard (proved by the architecture, and by the count it produced).**
`#VMEXIT` clears GIF.  While GIF is clear every event is held: the firmware's
timer, NMI and SMI delivery.  The AP-only fix shipped in section 15.12.5 left
every BSP call site on plain `SvmDisable()`, so from the first SVM test until
the deferred launch's `VMRUN` the BSP ran with GIF=0.  A timer tick that should
have been serviced during boot therefore stayed latched and was delivered to the
launch guest instead.  That is not an untidiness: a firmware watchdog or NMI in
that window would not run either.

**The change.**  `SvmDisable()` now executes `STGI` before restoring `EFER`
(`STGI` is #UD once `SVME=0`), under `#if SSE42HV_SVM_LAUNCH`, for every caller.
`SvmDisableAndRearm()` and the `ReturnToFirmware` parameter are gone: a separate
"re-arm" entry point is what let the BSP call sites drift.  A later `VMRUN`
sets GIF for its guest regardless, so re-arming during driver entry cannot
weaken the launch.

**The fingerprint moves 864 -> 810, with measured composition.**  See the
table in section 15.12.5.  In one line: `exits -54 = cpuid -4, io -48, msr -2`;
the I/O delta is 44 COM1 LSR polls plus 4 COM2 LSR polls at a single
`in al, dx` RIP each, not the "eight six-read iterations" the earlier report
inferred.  The clean control/fixed pair is 864/810; the same-overhead histogram
pair is 850/796 (the histogram's per-exit bucket lookup costs 14 TerminalDxe
iterations of timing on both sides).

**The proof that the BSP now takes interrupts, same image (not inferred).**
The first attempt used an EFI timer event and proved nothing: at driver entry
`SetTimer` succeeds but the notification never runs (the entry point leaves no
CALLBACK window), and at ExitBootServices the firmware's DXE timer notification
path is no longer dispatching even with `RFLAGS.IF=1` and TPL=APPLICATION
(measured: all three phases `NOT TAKEN`).  The hardware interrupt controller is
the authority, so `SvmGifEbsProbe()` (diagnostic-only,
`SSE42HV_SVM_GIF_SELFTEST=1`) reads it directly at the ExitBootServices hook -
after every SVM test, with the timer live, and before `SvmLaunchQuiesceTimer`:

1. `CLGI` with `EFER.SVME` re-set and cleared - the exact pre-fix GIF=0 state;
2. wait 30 ms;
3. read the local APIC IRR/ISR banks and the 8259 IRR (`OCW3=0x0A`);
4. `STGI`, wait 30 ms, read the same registers.

Measured (COM2 of `docs/logs/svm-k8-gif-ebs-probe-com2.txt`):

```
[Sse42Hv] SVM GIF: EBS entry TPL=0x4 RFLAGS=0x206 IF=1 lapic=0xFEE00000
[Sse42Hv] SVM GIF: EBS CLGI (GIF=0, pre-fix state): lapic-irr=0x00000000/0x00000001 lapic-isr=0x00000000 pic-irr=0x00
[Sse42Hv] SVM GIF: EBS STGI (GIF=1): lapic-irr=0x00000000/0x00000000 lapic-isr=0x00000000 pic-irr=0x00
[Sse42Hv] SVM GIF: EBS verdict: held-under-CLGI=1 taken-after-STGI=1 (PASS - the same tick is held, then taken)
```

The timer request is still pending under GIF=0 - LAPIC IRR word 2,
bit 0, i.e. vector **0x40**, the IO-APIC-routed timer vector; the 8259 is not
in the path (`pic-irr=0x00`) - and it is gone 30 ms after the next `STGI`: the
same tick, held then taken, with the ISR already EOI'd at the sample point.  The probe runs before the launch and does not change the launch
fingerprint: the run that contains it still reports `launch exits=810
(cpuid=9 io=797 msr=4)`.
### 15.13.2 The VT-x VM86 SIPI: the stated cause was not the cause

The report said the VT-x 2-CPU arm stalled because "the firmware's protected-mode
entry runs while the physical CPU is still VM86/CPL3".  That is **disproved**:

* the three Bochs lines are the *intercepted* VM86 instructions
  (`LGDT`/`MOV_RdCR0`/`MOV_CR0Rd` are #GP in VM86 by definition); the driver's
  #GP interception handles each and advances the guest;
* after the stub's `mov cr0` the driver performs the VM86-to-protected
  transition in the VMCS (`RFLAGS.VM=0`, `CS/SS` DPL0, `RIP=Rip+3`), and the AP
  then takes CPL0 CR/MSR accesses (`CR3` at `0x3F565043`, `EFER` at
  `0x3F565051`, `CR0 0x80000033` at `0x3F56505A`) - a CPL3 `mov cr3`/`wrmsr`
  would have produced #GP exception exits, not CR-access/MSR exits;
* 64-bit CpuDxe code runs (`RestoreVolatileRegisters` at `0x3F0FBFA3`,
  `SaveVolatileRegisters` at `0x3F0FBF22`), so `ApWakeupFunction` *is* reached.

The real defect is one layer below: the AP's identity.  The firmware's
ExitBootServices notification runs inside the VT-x launch guest and wakes the
AP.  `ApWakeupFunction` resolves itself with `GetProcessorNumber` ->
`GetApicId` -> `GetApicMode` -> RDMSR `IA32_APIC_BASE`; that RDMSR is answered
from the relocated image copy.  The copy's `mApicBaseValid[]` was the
`VmxHostPrepare` snapshot (false), so `ApicGetBaseMsr()` lazily seeded from the
host's live MSR and got 0.  `GetApicId` then read the xAPIC ID register at
physical address 0x20 and returned 0.  The measured APDBG line at the EBS wake:

```
[APDBG] wake apic=0 initapic=1 mode=1 apicbase=0x0 idx=0 st=Success state=0 sig=0x0 initflag=2 hob0=0 hob1=1
```

`initapic=1` says the CPU knows it is AP1; `apic=0` says the virtual platform
told it otherwise.  `GetProcessorNumber` matched the BSP's slot, `GetApState`
there was not ready, `RelocateApLoop` was skipped, `mNumberToFinish` was never
decremented, and the BSP spun in `MpInitChangeApLoopCallback`'s loop.

**The mechanism chosen.**  No VM86 handover change: the existing mechanism is
already the architectural one - VM86 cannot execute the protected-mode
transition, so the `mov cr0` #GP is intercepted and the VMM applies the state
change atomically in the VMCS before re-entry.  The fix is to make the
*virtualized APIC base* correct for every vCPU before any guest runs:
`ApicPublishVirtualPlatform()` seeds each slot with the platform's
architectural base (`0xFEE00000`, BSP flag on CPU0), marks it valid, and
publishes `mApicBaseMsr`/`mApicBaseValid`/`mX2ApicMode` into the relocated copy.
It is called once after `VmxHostPrepare()` and again from
`ApicLockX2ApicPlatform()`.  `ApicSetBaseMsr` already pins the base and only
lets the guest toggle the two software enables, so a live-MSR seed could never
be the guest's platform.  This is **product code**, not launch-only: the
shipped image carries it (632,096 B after the merge with master, Appendix A),
which is correct - a VT-x platform whose AP cannot resolve its own APIC identity
is broken regardless of the AMD-V bring-up.

**The result.**  VT-x 2 CPUs now complete.  The `why=ebs` summary is taken before the AP wake, so it still reads `total=146 (cpu-exits 0=119 1=27)`; the diagnostic build's 155 counted the instrumented handshake.  The proof of completion is:
`MpInitChangeApLoopCallback() done!` and the marker on COM1.  After the fix
the APDBG path is `apic=1 mode=2 apicbase=0xFEE00C00 idx=1 state=1` ->
`invoke RelocateApLoop` -> `RelocateApLoop entered apic=1` ->
`WhoAmI st=Success num=1 apic=1`, and the AP's `RelocateApLoop` `mov cr3
0x3FB6A000` at `0x3FB6B00B` is visible as a CR3 access exit.  VT-x 1 CPU is
unchanged (`total=146`, same marker).

### 15.13.3 What remains for real hardware

* **The exit counts are harness fingerprints,** not product requirements.
  They count one particular VMRUN guest's exits on this OVMF/launcher image;
  another firmware's timer period or terminal driver will produce a different
  number.  The 1-CPU number is 810 on the branch and after the merge; the
  2-CPU number is 1159 on the branch and **1164 after the merge**, because the
  landed KAT fix moves boot timing (section 15.12.5, bisected).  The move
  864 -> 810 is likewise a property of this harness (the same image before and
  after the BSP re-arm), not a performance or compatibility claim about the
  product.  What transfers is the invariant: **GIF=1 whenever firmware runs**,
  the timer is serviced during boot, the payload marker is reached, the EBS AP
  callback completes, and `M2: PASS on 2 CPU(s)` holds.  A future change that
  moves an exit count is not automatically a regression; bisect it first.
* **The timer is proven; NMI/SMI are not directly injected.**  GIF holds all
  three classes, and the same STGI releases them, but only the maskable timer
  path is measured here.  An NMI-delivery experiment needs a Bochs extension (or
  hardware); SMI is not modelled.
* **The VT-x APIC-base fix is proven in Bochs/OVMF.**  It assumes the LAPIC
  base is the architectural `0xFEE00000` and that firmware does not relocate it
  (the driver pins it anyway).  Real firmware that relocates the LAPIC, or an AP
  whose reset APIC_BASE differs, needs a hardware run.
* **Both 2-CPU arms and the 1-CPU arm complete; the Clover/self-start and S3
  paths were not re-run in this round.**  They share `ApicPublishVirtualPlatform`
  and the general re-arm, but their AP lifecycles are different and are the
  first thing to re-measure.
* **M3's OS-AP path: the guest CPU set is pinned, full AP virtualization is
  still unimplemented.**  The deferred launch virtualizes the BSP only; the AP
  stays native.  Section 16 closes the *consistency* half of that gap the
  sound way available on a K8: the launch clears every non-BSP `Enabled` flag
  in the ACPI MADT (and reports the same count in the CPUID topology leaves),
  so the guest never sees an AP it would start with `INIT`-`SIPI` on bare
  metal.  What that does **not** do is give the guest the APs: the machine's
  second CPU is unused by the guest.  Full AP virtualization - the guest's own
  `INIT-SIPI-SIPI` starting an AP under SVM, with its own VMCB - remains open;
  section 16.3 has the design, its cost, and why it is a separate round.  No OS
  has booted on this backend.
* **No board result.**  Every SVM number in this document is Bochs/OVMF, not a
  K8/K10 board.  At this round the backend was still `SSE42HV_SVM_BACKEND=0` and
  the shipped driver refused on usable AMD-V hardware.  That refusal is history:
  the merged tree installs the backend on a usable AMD part - and still has no
  board result.

## 16. The OS-facing AP path: what a K8 permits, the CPU-set pin, and the full design

**Status.** The *fallback* is implemented and proved in Bochs/OVMF: the launch
now pins the guest-visible CPU set to the one CPU this backend actually
virtualizes (the BSP), in the ACPI MADT and in the CPUID topology leaves, and
refuses the launch when it cannot prove that set.  Full AP virtualization - an
OS `INIT`-`SIPI`-`SIPI` starting an AP under SVM, with that AP's own VMCB - is
**not** implemented; section 16.3 records its design, cost estimate and the
reason it is a separate round.  Every number here is Bochs/OVMF, not a K8/K10
board.

**The defect, and the sentence that has to survive it.**  The launch VMCB
carried `InterceptExceptions = 0` while every M2/M3 test guest carried `BIT6`.
A `POPCNT` in the OS-facing guest therefore went to the firmware's
`X64 Exception Type - 06(#UD)` dump instead of the emulator.  Without `BIT6`,
**M3 demonstrates the launch, not emulation on the launched CPU.**  The tests
prove the container, not the product - the
one thing this backend exists for, the emulated SSE4.2 instruction on the CPU
the OS actually runs on, was inactive.  With `BIT6` set, the launch guest takes
the same `SvmEmulateAtRip()` path as M2, and the proof in §16.5.2 is the
regression that keeps it honest.

### 16.1 What a K8 permits

The round's starting statement was "SVM has no intercept for INIT or SIPI".
Measured against the APM, that is true for exactly half of the sequence, and the
half that is false changes the design: **INIT is interceptable; SIPI is not.**
Neither fact is sufficient on its own, because the OS delivers the pair to a CPU
that is not running this VMM.

**16.1.1 INIT: an intercept bit exists, and it really is architectural.**
APM Vol. 2 (24593, Rev. 3.46, October 2026) section 15.13.4, p. 546:

> The INIT intercept allows the VMM to intercept the assertion of INIT while a
> guest is running.  An intercepted INIT remains pending until the VMM sets GIF
> [...], at which point it either takes effect or is redirected.

Table B-1 (VMCB control area), p. 780, vector 3 at offset `00Ch`: bit 0
`Intercept INTR`, bit 1 `Intercept NMI`, bit 2 `Intercept SMI`, **bit 3
`Intercept INIT`**, bit 4 `Intercept VINTR`.  Table 15-12, p. 559, gives the
state machine: `GIF=1` and INIT intercept set means `#VMEXIT(INIT)` with the
INIT still pending; `GIF=0` holds it; with the intercept clear the INIT is
taken normally.  Section 15.21.8, p. 558, adds the sentence that matters for an
APIC-sent INIT: "The actions initiated by the INIT pin may also be initiated by
an incoming APIC INIT interrupt; the mechanisms described here apply in either
case."  So an `INIT` IPI to a CPU that is executing one of our VMCBs can be
turned into an exit.

**16.1.2 SIPI: there is no intercept bit, no exit code, and no exit reason.**
Table B-1 lists three intercept vectors - `00Ch` (APM vector 3), `010h`
(vector 4) and `014h` (vector 5) - and not one SIPI/STARTUP bit; Appendix C's
`SVM` intercept-code table has no SIPI code (the INIT exit is `0x063`).  This
is not an omission in one revision: the SIPI is an APIC message delivery, not
a guest instruction, and no SVM control-area field names it.  No revision that
defines a VMCB names one (APM 3.14, 3.23, 3.32, 3.34 and 3.46, and the Pacifica
33047 reference manual of December 2005); the K8 BKDG (26094 Rev 3.30) does not
enumerate intercept bits at all - it never mentions `SVM` - and the NPT Family
0Fh BKDG (32559 Rev 3.08; the Family 10h BKDG is 31116) does not either (its
"Intercept INIT" is `VM_CR.R_INIT`, the INIT-redirection bit at MSR
`C001_0114h`[1], not a VMCB bit), so neither can add one.  There is therefore
no SIPI vector in `EXITINFO1` either.  Section 16.1.6 does the arithmetic on
the code that was misread as one.  KVM is the cross-reference the APM cannot
provide: its
`svm_exit_handlers[]` table (`arch/x86/kvm/svm/svm.c`) has `SVM_EXIT_INTR`,
`SVM_EXIT_NMI`, `SVM_EXIT_SMI` - and no INIT or SIPI entry.  KVM handles an
AP's INIT/SIPI as vCPU/APIC state (AVIC, the APIC-access page, or its own APIC
page); with `npt=0` it falls back to its shadow MMU (`mmu/shadows`), which is
how it can still trap MMIO.  A K8 has none of those APIC-virtualization
facilities.

A second architectural fact follows from the APIC chapter, section 16.5
(p. 673) and the INIT delivery description (p. 675): the ICR is the
interrupt-command register at APIC MMIO offset `300h`, and "in the INIT state,
the target APIC is responsive only to the STARTUP IPI".  A CPU that is not in
the INIT state ignores a SIPI entirely.  A CPU that *is* in the INIT state is
outside the guest: it has been reset (INIT reinitializes CRs/segments/GPRs,
section 15.21.8) and is no longer running a VMCB, so nothing intercepts the
STARTUP IPI that follows.

**16.1.3 The sender's xAPIC ICR is MMIO and, without NPT, untrappable.**
On K8 there is no nested paging: CPUID `Fn8000_000A_EDX[0]` is 0 (the backend
probes it as `HasNpt`), and VMCB offset `090h` bit 0 `NP_ENABLE` (Table B-1,
p. 784) is the opt-in the CPU checks.  APM section 15.25.2, p. 572, is explicit
about the no-NPT state: "when nested paging is disabled, the VMM's paging
control registers are stored in the host state save area and the paging control
registers from the guest VMCB are the only active versions of those registers"
- i.e. the guest's page tables are the hardware's, and guest-physical equals
system-physical.  The OS's ICR store to `0xFEE00300` therefore reaches the real
local APIC as an ordinary memory write.  SVM's intercept set (Table B-1) is
instruction, exception, MSR and I/O events: there is no data-memory intercept,
and without a second translation level there is no NPT violation to take
instead.

The one way to trap that store is to make the **guest's own page tables** map
the LAPIC page not-present, let the store take `#PF`, and intercept exception
14 through the VMCB's exception-intercept vector (Table B-1, `008h`).  That is
shadow paging: the VMM has to own CR3, translate every guest page-table write,
handle 2 MiB mappings (the OS maps the LAPIC identity page that way), tolerate
the OS remapping the page, and reproduce the guest's own page-fault semantics.
`Svm.c` has no shadow MMU - the launch runs with the firmware's CR3 as the live
CR3, and only the synthetic test guests use the CR handlers.  The VT-x
backend's shadow pager (`hw/vmx/VmxExit.c`) is a separate subsystem, not a transplant.

**16.1.4 The MSRPM does cover the x2APIC ICR - the one architectural lever.**
MSR 0x830 (`IA32_X2APIC_ICR`) is inside the MSRPM's first vector: APM Table
15-8, p. 540, maps MSRPM bytes `000h`-`7FFh` to MSRs
`0000_0000h`-`0000_1FFFh`; at two bits per MSR the ICR's read/write bits are at
offset `(0x830 >> 2) = 0x20Ch`, and section 15.11 (p. 540) says `MSR_PROT`
intercepts a per-MSR access, and any MSR outside the four ranges
unconditionally.  A guest `WRMSR 0x830` is therefore a trap on a K8.

The catch is the same one VT-x has: a K8 also has no x2APIC
(`CPUID.1H:ECX[21] = 0`).  A guest only uses MSR 0x830 if the VMM *tells* it
that the platform is x2APIC - faking the CPUID bit and publishing MADT type-9
entries - and then emulating every x2APIC MSR the OS touches: TPR/EOI, APIC ID,
LDR/DFR, SVR, ISR/TMR/IRR, the LVT entries, the timer and the ICR/self-IPI.
That is a virtual platform (the VT-x backend's `hw/cpuid/Cpuid.c` + `hw/cpuid/MadtX2Apic.c` +
`hw/guest/Msr.c` x2APIC path, which is itself an optional `PcdSse42HvForceX2ApicPlatform`
profile), not an intercept-bit change.

**16.1.5 SVM has no `WAIT_FOR_SIPI` guest state.**  VMX's guest activity state
(`WAIT_FOR_SIPI`) and the SIPI-induced VM exit (reason 4) are the two facilities
the VT-x xAPIC profile relies on.  The SVM VMCB has no activity-state field at
all: Tables B-1 and B-2 (pp. 780-790) define the control area and the state-save
area, and neither contains one.  SVM's HLT intercept stops a guest, but a later
hardware SIPI to that guest produces no exit and cannot be observed.

**16.1.6 The exit-code arithmetic, and the STARTUP claim that must not come
back.**  A recent proposal claimed `INTERCEPT_STARTUP` at "bit 15 of VMCB
offset `00Ch` / Intercept Vector 1" and `VMEXIT_STARTUP` (`0x076`) carrying the
SIPI vector in `EXITINFO1`.  All of it is false, and "Intercept Vector 1" came
from this repository: `hw/svm/Svm.h` numbered the low half of the 64-bit field
"vector 1" while the APM numbers that offset vector 3.  The three words are
`00Ch`/vector 3, `010h`/vector 4 and `014h`/vector 5 (Table B-1, pp. 780-782;
Pacifica 33047, Table C-1, pp. 93-95), and no bit in any of them is a
SIPI/STARTUP intercept in any revision inspected - so there is no SIPI #VMEXIT
and no SIPI vector in `EXITINFO1`.

The exit codes are a bit offset, and the arithmetic is checkable (Appendix C,
Table C-1, pp. 801-802): `060h` + bit for `00Ch`, `080h` + bit for `010h`,
`0A0h` + bit for `014h`.  `06Eh` = `060h` + 14 = `00Ch` bit 14 =
`VMEXIT_RDTSC`; `06Fh` = 15 = bit 15 = `VMEXIT_RDPMC`; `076h` = 22 = bit 22 =
**`VMEXIT_INVD`**.  Reading `0x076` as a STARTUP exit is reading the INVD exit
- and as stated the claim did not fit its own code, because bit 15 of `00Ch`
would exit as `06Fh` (`VMEXIT_RDPMC`), not `076h`.

`EXITINFO1` carries no SIPI vector either: section 15.6 (p. 529) makes
`EXITINFO1`/`EXITINFO2` undefined except where a section indicates their use,
and none does for `VMEXIT_INIT` (section 15.13.4, p. 546 - the INIT stays
pending until GIF is set).  The only exit whose `EXITINFO1` carries an ICR is
`AVIC_INCOMPLETE_IPI` (`0x401`, section 15.29.9.1, p. 605, Table 15-25), which
requires `CPUID Fn8000_000A_EDX[13]` - absent on K8 and K10.

Nor is there a state to park in: VT-x's `WAIT_FOR_SIPI` activity state and its
SIPI exit reason 4 have no SVM twin, and the VMCB control and state-save areas
(Tables B-1/B-2, pp. 780-790) contain no activity-state field.  Hence the
pending-INIT dilemma: take the intercepted INIT and the INIT reset clears
`EFER` (Table 14-1, p. 504), so `EFER.SVME=0` and no VMCB runs; hold it pending
with GIF=0 and the core is never in INIT state, so the SIPI is dropped (a
STARTUP IPI is accepted only in INIT state, section 16.5, p. 675).  INIT
redirection (`VM_CR.R_INIT`, section 15.21.8, pp. 558-559) converts the INIT to
`#SX` but still never enters INIT state.  So Phase A's
`[AP-INIT-63-SIPIDROP]` is the correct disposition, not a limitation: the INIT
exit is observable, the SIPI is not, and only the sender's ICR (MSRPM/x2APIC,
section 16.1.4) can yield the vector.

**The VT-x contrast, stated once.**  VMX has the SIPI exit reason and
`WAIT_FOR_SIPI`; SVM has neither, and the proposal was the VT-x design
transplanted.  KVM (`svm_exit_handlers[]`, and the codes in
`arch/x86/include/uapi/asm/svm.h`) and Xen (`VMEXIT_EXITCODE`,
`GenericIntercept*bits` in `xen/arch/x86/hvm/svm/vmcb.h`) name the intercept
bits and exit codes they implement and have no STARTUP/SIPI entry.  "Not in
Bochs" proves less: Bochs' SVM header stops at `014h` bit 4 (`TLBSYNC`) yet
still defines the `0A5h`/`0A6h` exit codes, so it is not a complete enumeration
either.  The invariant across document generations is what settles it: `00Ch`
bit 22 is INVD and `076h` is `VMEXIT_INVD` in Pacifica 33047 (December 2005),
APM 3.14 and APM 3.46 alike.  `hw/svm/Svm.h` now records that its own
`SVM_INTERCEPT_*` list is a truncated APM 3.32-era subset (it ends at `RDPRU`),
so absence from that list is not evidence about the architecture either.

### 16.2 The VT-x path, and why it cannot be copied

The VT-x side is the working reference, and it is worth stating exactly which
half of it is portable.

* The deferred launch virtualizes the BSP at `ExitBootServices`; the APs are
  virtualized separately (`V40_CPU1_ONLINE.md`), each with its own VMCS, and an
  INIT to an AP in VMX non-root **always** exits (reason 3; there is no opt-out
  bit in the pin-based controls).  `HandleInit` (`hw/vmx/VmxExit.c`) puts that AP into
  the VMCS `WAIT_FOR_SIPI` activity state without touching its guest RIP/RSP/CR
  state, so the follow-up SIPI can start it in real mode.
* A SIPI delivered to a non-root CPU in `WAIT_FOR_SIPI` is exit reason 4, and
  `HandleSipi` runs `SipiEmulateAndLaunch` (`hw/guest/Sipi.c`).  Wolfdale has no
  "unrestricted guest", so a real-mode VM entry with `CR0.PE=0` is rejected:
  the trampoline the OS wrote is interpreted in VM86 (LGDT/`mov cr0` take #GP,
  the handler applies the transition in the VMCS) until it reaches protected
  mode, and then the AP is VMRESUMEd there.
* In the default xAPIC profile the physical INIT and SIPI are **not**
  suppressed: the hardware delivers them, and the two mandatory exits model
  them.  In the optional x2APIC-only profile (`PcdSse42HvForceX2ApicPlatform`)
  the guest's `WRMSR 0x830` is intercepted by the MSR bitmap, the driver decodes
  delivery mode/destination, records the SIPI vector, withholds the physical
  ICR write for APs it owns, and kicks the AP with a physical INIT (which always
  exits) so `HandleInit` runs the same VM86 launch.  `hw/guest/Msr.c` documents the
  xAPIC blind spot in the same words the APM does: no APIC-access
  virtualization, no EPT, and an MMIO store is not an I/O-port access.

On a K8 the default VT-x profile is not available: it needs the activity state
and the SIPI exit, and SVM has neither (16.1.5).  The x2APIC profile's
sender-side half *is* portable, because the MSRPM is the MSR bitmap's SVM
equivalent (16.1.4) - but the rest of that profile (the virtual x2APIC platform)
and the per-AP VMCS/SVM park are exactly the multi-round work.  That is the
complete path, and it is not a VMCS-field port.

### 16.3 The options, ranked

| # | option | mechanism | cost | correctness consequence |
|---|---|---|---|---|
| 1 | **Pin the guest CPU set (implemented)** | Clear the MADT `Enabled` bit of every processor except the BSP; report the same count in CPUID topology; refuse unless the guest sees exactly the BSP | one round; ~150 lines + a MADT helper + an opt-in proof | **Sound.** Every CPU the OS can run is the virtualized BSP, so feature emulation is consistent by construction.  The machine's APs are unused by the guest (SMP lost).  Reachable today and provable end to end. |
| 2 | **Virtualize the APs and trap the sender's ICR** | Fake x2APIC (CPUID bit + MADT type-9), intercept MSR 0x830 via the MSRPM, decode INIT/SIPI, withhold the physical ICR write, park each AP (INIT intercept / HLT) and launch its own VMCB in real mode at the SIPI vector; handle the firmware's EBS handshake through the same path | 3-6 rounds: virtual x2APIC platform (all MSR classes), per-AP VMCB/park, sender-side state machine, real-mode CR/MSR handling, the EBS handshake, plus hardware validation | **Complete answer.** Sound in principle on K8: the only mechanism that can see the SIPI vector without a shadow MMU.  Unproven on silicon and much larger than one round; a half-built version (APs visible but not launchable, or launched native) is *worse* than option 1. |
| 3 | **Shadow paging to trap the LAPIC page** | Own CR3, shadow the guest's page tables, keep `0xFEE00000` not-present, handle the resulting `#PF` and emulate the ICR | port/write a shadow MMU: multi-round, high risk | Could give the full answer without x2APIC, but it is the largest option and it changes the memory model of every guest.  Not viable on this codebase today. |
| 4 | **Cooperative (paravirtual) AP entry** | The guest's AP trampoline calls into the VMM | small | Requires guest cooperation and a modified OS/loader; not acceptable for the unmodified-Windows premise. |

**Decision.**  Option 2 is the right complete design but is a multi-round
subsystem, and the round's rule is not to present a design as implemented.
Option 1 is the strongest *sound* answer reachable now: it removes the
inconsistency rather than papering over it.  It is explicitly the fallback, and
the test that would let it be retired is in section 16.6.

### 16.4 What was implemented: the CPU-set pin and the launch #UD path

Four pieces, all inside `#if SSE42HV_SVM_LAUNCH` except the MADT helper:

1. **`Sse42HvMadtKeepOnlyProcessor()`** (`hw/cpuid/MadtX2Apic.c` / `.h`).  Locates the
   firmware MADT through the RSDP/RSDT/XSDT exactly like the existing MADT
   rewrite, validates its length and checksum, then walks the type-0 and type-9
   processor structures.  Every entry whose APIC ID is not the BSP has its
   `Enabled` flag (bit 0) cleared; the table checksum is repaired in place.  It
   records the changed flag words so `Sse42HvMadtUndoKeepOnlyProcessor()` can
   put them back, and returns the number of *enabled* entries that matched the
   BSP: `1` is the only acceptable answer, `0` (no MADT, no matching entry) and
   `>1` (a duplicate) are refusals.

2. **`SvmPinGuestCpuSet()`** (`SvmHost.c`).  Reads the BSP's APIC ID from
   `CPUID.1H:EBX[31:24]`, calls the helper, and checks that exactly one enabled
   entry remains and that it is the BSP's ID.  It runs in `SvmDeferredLaunch()`
   **after** `SvmEnable()` (so a failed SVM enable never touches the table) and
   **before** `VMRUN`, on the relocated copy, with the identity map active.  A
   failure returns `EFI_SECURITY_VIOLATION`, disables SVM, restores the host CR3
   and refuses the launch.  If the launch returns in host mode with *zero*
   exits (VMRUN did not enter the guest), the pin is undone: a refused launch
   leaves the machine's CPU list as the firmware published it.

3. **The launch VMCB intercepts #UD** (vector 6).  This is the fix the proof
   run itself produced: the launch VMCB used to carry
   `InterceptExceptions = 0`, so a `POPCNT`/`CRC32` in the OS-facing guest was
   delivered natively to the firmware's IDT - the run printed an OVMF
   `X64 Exception Type - 06(#UD)` dump and stopped.  Every M2/M3 test guest had
   the #UD intercept; the launch guest, the one that matters to the OS, did
   not.  With `BIT6` set, a #UD in the launch guest takes the same
   `SvmEmulateAtRip()` path as M2: the emulator handles the instruction and the
   guest continues, and an instruction the emulator does not own is re-injected
   into the guest's own IDT as the architectural #UD.  This is product
   behaviour, not test scaffolding, and the feature-consistency proof depends
   on it.

4. **CPUID topology** (`SvmHandleCpuidExit()`).  Once the pin has run,
   `SvmHostGuestCpuCount()` is non-zero and the handler rewrites
   `CPUID.1H:EBX[23:16]` to the pinned count and `CPUID.80000008H:ECX[7:0]` to
   `count - 1`.  A guest that cross-checks the MADT against CPUID sees the same
   one CPU.  Before the pin (`GuestCpus == 0`, every M1/M2/M3a/M3b/M3c test
   guest) nothing is rewritten, so the existing tests and their fingerprints are
   untouched.

The **invariant** is:

```
guest_visible_cpus  <=  virtualized_cpus
                    =   1 (the BSP)          [this round]
```

and the launch enforces it by refusing when it cannot prove
`guest_visible_cpus == 1` with that one entry being the BSP.  Full AP
virtualization raises the right-hand side (one VMCB per AP); it does not lower
the left-hand side by hiding CPUs the OS could use.

**What this is not.**  It is not AP virtualization, and it is not SMP: the
guest sees one CPU and the machine's other CPUs stay in the firmware's park,
unused by the OS.  It is also not a substitute for the CPUID overlay work
(section 13.7 item 3): the SVM guest still sees the hardware CPUID, so today it
is not told it has SSE4.2 at all.  The pin is what makes the *eventual* overlay
sound without doing the AP work first: the only CPU that will ever report the
overlay is the one under SVM.

### 16.5 Evidence, measured

Environment, for every number below: the OVMF-ci-launcher rig built from this
tree (`out/ap-fallback2/OVMF-ci-launcher.fd`, SHA256 `518BFA13...94D80BCC` for
the CPU-pin runs; `out/ap-proof/...`, SHA256 `B70AEDE7...844342` for the proof),
the local `BX_SUPPORT_SVM=1` Bochs binary, `turion64_tyler` (K8 rev G, NPT=0)
with `BX_SVM_IOPM_ALL_CPL=1` for SVM and `core2_penryn_t9600` for VT-x, 1024 MiB,
and `run2.ps1` (deletes `*.lock`, stops on the COM1 marker).  All of it is
Bochs/OVMF; there is no K8/K10 board result.

**The control.**  The same scripts, the same rig and the same host run against
the unmodified tree reproduce the pinned fingerprints exactly:
**1 CPU 810** (`cpuid=9 io=797 msr=4`) and **2 CPUs 1164**
(`cpuid=20 io=1135 msr=9`), both with the payload marker and
`SVM M2: PASS on 2 CPU(s)`.  That is the tree those numbers describe, so a
difference below is a property of this tree, not of the rig.

| measurement | baseline | this tree |
|---|---|---|
| M3, 1 CPU | **810** (9/797/4), marker | **809** (9/796/4), marker |
| M3, 2 CPUs | **1164** (20/1135/9), marker | **1171** (20/1142/9), marker |
| M2 | PASS on 2 CPU(s) | PASS on 2 CPU(s) |
| guest CPU pin | - | `MADT enabled=1 (BSP APIC ID 0, kept entry 0), disabled 1 AP entr(ies)` |
| guest-visible MADT | 2 enabled | **1 enabled of 2**: `ids=0E,1D` from the guest |
| guest CPUID SSE4.2 | hardware (0 on this K8) | 0, and POPCNT/CRC32 still correct |
| guest SSE4.2 proof | - | `popcnt(0x12345678)=13`, `crc32c(0x9ABCDEF0,0x11223344)=0x92A950E4` |
| VT-x, 2 CPUs | (prior rounds: `146`) | marker + `MpInitChangeApLoopCallback() done!` (summary `total=155`) |
| profiles | 0 / 8 | **0 / 8** (below) |

Profile re-measure from this tree (`build-profiles.ps1`, both warning-free):
shipped `SSE42HV_SVM_LAUNCH=0` **632,096 B**, SHA256
`28A9A9E90E9AEA0E5243D940ABE118A396D9D805CB6878D69EC175073B1D0887`, **0**
`vmrun`/`vmload`/`vmsave`/`vmmcall`/`stgi`/`clgi` instructions; launch
`SSE42HV_SVM_LAUNCH=1` **700,096 B**, SHA256
`9787D8EC4F774F11C8650731297EE7C7E5962A7BC9A71C213BD9CE0C66EE6F7F`, exactly **8**
(three `vmrun`, plus `vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi`).  The launch
image is 68,000 B larger than the shipped one; the pin adds no SVM instruction.
At this round `SSE42HV_SVM_BACKEND` was still 0 in `SvmBuildFlags.h` and the
fail-closed refusal path was untouched.  The SHA256s embed the build identity
(`Sse42HvBuildId.h` carries the commit) and are that build's fingerprints, not a
reproducibility contract: a rebuild in a different tree reproduces the sizes and
the instruction counts exactly and can still differ in the hash (the PE carries
the toolchain's paths).  The guard asserts the size and the instruction count,
not the hash.

**16.5.1 The fingerprints moved, all of it I/O, and it is the documented
fragile class.**  810 -> 809 is `-1` I/O; 1164 -> 1171 is `+7` I/O; CPUID and
MSR counts are unchanged in both, and the first 64 I/O exits (the only ones the
log prints) are the same ports, guest RIPs and values in every run.  The
difference is late `TerminalDxe` LSR polls, the same class section 15.12.5
already records: the landed KAT fix moved the 2-CPU count +5 the same way.  The
cause here is the pre-`VMRUN` work the pin adds (the MADT walk plus its log
lines) and the deliberately changed guest-visible platform, i.e. boot timing -
not a changed guest path (the 1-CPU case, where the MADT and CPUID values are
already "1", moved too).  The functional invariants are unchanged: the marker
is reached, M2 passes on both CPUs, the EBS AP handshake completes, and the
VT-x arm still reaches its marker.  The exact 810/1164 are **not** reproduced on
this tree and are recorded, not excused; per section 15.12.5 a future change that
wants them back must bisect the pre-`VMRUN` timing, not revert the pin.

**16.5.2 The feature-consistency proof (the launcher's opt-in block).**  The
committed launcher is unchanged (`CI_LAUNCHER_AP_PROOF` defaults to 0).  A
test-only copy with the block enabled runs after `ExitBootServices` returned -
i.e. as the launched guest - reads the guest-visible MADT through the RSDP, and
executes the two instructions a real K8 does not implement:

```
CI-LAUNCHER: guest MADT: enabled=1 of 2 processor entr(ies), bsp_id=0 ids=0E,1D
CI-LAUNCHER: guest CPUID.1H:ECX=0x00002001 SSE4.2=0
CI-LAUNCHER: guest SSE4.2 popcnt(0x12345678)=13 crc32c(0x9ABCDEF0,0x11223344)=0x92A950E4
CI-LAUNCHER: AP proof PASS - guest sees 1 CPU (the virtualized BSP) and the SSE4.2
             instructions it executed on that CPU were emulated
```

`ids=0E,1D` is the launcher's own encoding: APIC ID 0 **E**nabled, APIC ID 1
**D**isabled.  The guest is told SSE4.2 is absent (`ECX[20]=0`) and still gets
the architectural POPCNT/CRC32 answers: the instructions were taken as `#UD`
exits and emulated on the only CPU the guest can run.  That is the property the
fallback exists to preserve - there is no second CPU on which they could behave
natively.

The proof also produced the defect it fixes: before the launch VMCB intercepted
`#UD`, the same launcher crashed the guest with an OVMF
`X64 Exception Type - 06(#UD)` dump at the first `POPCNT`.  The launch guest
had `InterceptExceptions = 0` while every synthetic test guest had `BIT6`; the
emulation the product exists for was therefore **not active on the OS-facing
CPU**.  That is now item 3 of section 16.4 and the proof above is its
regression.  Read it as the round's correction: **`M3` demonstrated the launch;
it did not demonstrate emulation on the launched CPU**, and the tests as they
stood proved the container, not the product.  The committed proof is what turns
that sentence from a caveat into a measured property.

**Proved vs inferred.**

| claim | state |
|---|---|
| INIT is interceptable, SIPI is not | **proved by the APM text** (section 16.1); not measured on silicon |
| the launch pins the guest-visible MADT to the BSP | **proved** in Bochs (guest reads 1 of 2 enabled; driver logs the pin) |
| the SSE4.2 path is emulated on the launched guest | **proved** (CPUID says absent; POPCNT/CRC32 return the architectural values) |
| every CPU the guest can run is virtualized | **proved for this tree** by construction of the pin (1 visible = 1 virtualized) and the MADT count |
| the OS honours a disabled MADT entry and never starts the APs | **inferred** from ACPI semantics; not measured with a production OS here |
| the native APs stay parked after EBS | **inferred** from the firmware park; the EBS handshake is measured only through the marker |
| the CPUID topology leaves report the pinned count | **implemented and code-pathed**; the guest-side print is a board item (16.6) |

### 16.6 What a real K8 board must confirm

1. **The part and its features**: `CPUID Fn8000_000A EDX[0] = 0` (no NPT) and
   `Fn8000_0001 ECX[2] = 1` (SVM) at the exact family/model/revision; the pin
   uses only `CPUID.1H:EBX[31:24]` and the MADT.
2. **The MADT is the OS's table**: it is writable (`EfiAcpiReclaimMemory`), the
   checksum repair is accepted, and no component caches the pre-EBS table.  A
   firmware that republishes or re-reads it after the pin would defeat it.
3. **The OS honours `Enabled = 0`** on type-0 and type-9 processor entries
   (Windows and Linux both do, but this is a guest-OS behaviour, not an
   architecture guarantee).  An OS that enumerates from the MP table, SRAT or
   SMBIOS instead of the MADT needs those pinned too; otherwise move the pin
   into the generation of the tables the OS actually parses.
4. **The native APs stay parked** after the firmware's EBS handshake: no SMI,
   NMI or firmware wake runs code on them after the OS starts.  The Bochs run
   only shows the marker; a board with a watchdog or SMI source needs the AP
   state read at runtime.
5. **The firmware's own EBS AP handshake still completes** with the patched
   MADT (it uses MP services, not the MADT, in this OVMF tree; another firmware
   might differ).
6. **The #UD path**: the guest's IDT is valid after EBS, and an instruction the
   emulator does not own is re-injected as the architectural `#UD` rather than
   becoming a silent stop.
7. **MSRPM layout** if option 2 is pursued: the APM Table 15-8 placement of
   `IA32_X2APIC_ICR` (offset `20Ch` for MSR `830h`) must be confirmed on the
   part; the backend's encoder already programs both placements for the ranges
   where its labels and the harness differ (section 14.3 item 1).
8. **The exit counts are harness fingerprints** (section 15.12.5), not product
   requirements; 810/1164/809/1171 transfer nowhere.

### 16.7 What remains

* **Full AP virtualization (option 2 of 16.3) is the remaining product work.**
  Its pieces, in dependency order: (a) a virtual x2APIC platform for the
  launched guest - CPUID `ECX[21]`, MADT type-9, the APIC MSRs the OS touches;
  (b) a per-AP VMCB/HSAVE/host-stack park, entered before `ExitBootServices`
  and surviving it, with the INIT intercept armed; (c) the sender-side ICR
  state machine (INIT/SIPI decode, withhold the physical write, publish the
  vector); (d) a real-mode VMCB launch at the SIPI vector with CR/MSR intercepts
  for the trampoline; (e) the firmware EBS handshake routed through the same
  path.  The SVM backend already runs unpaged (`PG=0`) guests natively and the
  VMCB/CR/MSR machinery exists; the AP's real-mode VMCB is a `CR0=0x10` variant
  with no identity map or PG shadowing (section 17.1), and the one unmeasured
  piece is a `PE=0` launch.  But the AP park and the x2APIC platform do not
  exist.  Estimate: 3-6 focused rounds,
  with a board run before it is called done.  Until then the pin is the sound
  answer: one CPU, all of it virtualized.
* **The CPUID overlay (SSE4.2 advertisement)** is still open (section 13.7 item
  3).  With the pin, enabling it becomes sound for the one guest CPU; until
  then the SVM guest is not told it has SSE4.2 even though the emulator is now
  armed on that CPU.
* **A real-OS run of the pin**: boot Windows or Linux through the launch and
  confirm it enumerates one processor and never sends `INIT`-`SIPI` to the
  parked APs.  The proof launcher is a synthetic guest, not an OS.
* **The exact 810/1164** are not reproduced on this tree (16.5.1).  If the
  project wants them back as the pinned fingerprint, bisect the pre-`VMRUN`
  timing (the MADT walk and its log lines) against the baseline; do not drop
  the pin to restore a count.
* **No board result**, the backend was still `SSE42HV_SVM_BACKEND=0` at this
  round, and the fail-closed refusal was unchanged.

---

## 17. The two AP questions: `CR0.PG=0`, and why INIT interception does not retire the ICR trap

**Status.** Analysis plus one test-only increment: a real-mode (`CR0=0x10`)
VMCB is added to the M1 bring-up test (section 17.5) and passes in Bochs/OVMF.
No AP path is added and the option-2 path is not started. This section answers
the two questions the option-2 design left open in section 16.3 and corrects
two of its assumptions.
Architecture statements cite the AMD64 APM Volume 2 (24593, Rev. 3.46, October
2026) by its printed page numbers; every measurement is Bochs/OVMF, not a
K8/K10 board.

### 17.1 Q1: a K8 guest may run with `CR0.PG=0`, so the identity-mapped shadow table is unnecessary

The design under review says a K8 without Intel's Unrestricted Guest requires
`VMCB.CR0.PG = 1`, so the AP's real mode must be faked with an identity-mapped
shadow page table plus CR intercepts. That is a VT-x constraint, not an SVM
one, and this tree already implements the opposite (section 13.1's comparison
table says so in one line).

**The APM.** VMRUN loads the guest's CR0/CR3/CR4/EFER from the VMCB state-save
area (section 15.5.1, p. 524: "CR0, CR2, CR3, CR4, EFER - Guest paging mode").
The consistency-check list on pp. 526-527 is the complete set of guest states
that make VMRUN exit with `VMEXIT_INVALID`; it has no `CR0.PG=1` requirement.
Its PG-related rows are long-mode consistency rules: `EFER.LME=1` with
`CR0.PG=1` requires `CR4.PAE=1` and `CR0.PE=1`, and `LME+PG+PAE` cannot
coexist with both `CS.L` and `CS.D` set. None requires `PG=1`. The same list
permits the opposite oddity, `PE=0` with `PG=1` ("paged real mode", section
15.19, p. 554; p. 527 states it explicitly). If `PG=1` were mandatory, the list would say so; these
checks are architectural, not a per-model option, and the APM nowhere
conditions them on nested paging.

**KVM agrees, but only where its shadow MMU is not in the way.** KVM's
`svm_set_cr0()` stores the guest CR0 in the VMCB literally, then forces
`X86_CR0_PG | X86_CR0_WP` into the hardware value only when `!npt_enabled`
(`arch/x86/kvm/svm/svm.c`, v6.10, lines 1874-1878). That is KVM's shadow pager
requiring a paged hardware mapping, not a silicon rule: with NPT enabled KVM
runs unpaged guests. A K8 has NPT=0, so KVM takes its shadow path; this VMM has
no shadow pager and runs the guest with the guest's own CRs, which the APM
allows.

**What this code does, and what it proved.** The M1/M2 VMCBs are
`Vmcb->Save.Cr0 = 0x00000011` ("PE=1, ET=1, PG=0", `hw/svm/Svm.c:990` and
`:1417`); the CR policy pins `SVM_CR0_HOST_OWNED_MASK == 0` and
`SVM_CR0_FIXED0_MASK == BIT4 (ET)` (`hw/svm/Svm.h:1146`, `:1155`), so no bit a
guest can write reaches the host's translation. M3b starts a guest at
`cr0=0x11` and the guest then executes `mov cr0, 0x80000011` itself; the
committed log `docs/logs/svm-k8-m3b-com2.txt` records exactly
`entry(cr0=0x11 cr3=0x0)` and `back(cr0=0x80000011 ...)`, and the same run's
KAT says `PG is not in FIXED0`.

**Consequence for the AP VMCB.** Build it as real mode: `CR0=0x00000010`
(ET only, PE=0, PG=0), `CS.Base = VV << 12`, CS 16-bit present code (attrib
`009Ah`, limit `FFFFh`), `EIP=0`, `EFER=SVME`, `CR3=CR4=0`, and no CR
intercepts for PG. The AP's first instructions then run unpaged at the SIPI
vector; when the OS trampoline sets PE/PG the same handlers M3b exercised take
over. There is no identity map and no shadow page table anywhere in the
receiver path.

**One thing was not measured until this round.** M3b's entry is `PE=1/PG=0`,
not `PE=0`. The APM says a `CR0=0x10` VMCB is legal - Table B-2 (p. 787) forces
CPL to 0 in real mode and the consistency list contains no `PE=0/PG=0` row -
and Bochs implements real and paged-real entry (`cpu/svm.cc:642-655`). Section
17.5 closes this with a real VMCB launch; it is a receiver-side shape test, not
an AP path, and it does not need the ICR trap.

**Model vs silicon.** Bochs's `SvmEnterLoadCheckGuestState()` does not check PG
at all (`cpu/svm.cc:511-655`). For this question that is not a
model-permissiveness hole: the APM independently says PG=0 is legal, so the
model is not granting something the architecture forbids. The residual risk is
ordinary model fidelity (real-mode address formation if the test page is high
in physical memory), not a known architectural divergence. Contrast the VMRUN
intercept bit: Bochs used to reject a VMCB with that bit clear, a check the
APM does not have, and the SVM harness-fidelity patch removed it (`Svm.c:946-951`;
the patch is `0011-svm-harness-fidelity.patch` in the current 18-patch series,
though its own comment and older sections still call it `0010`). That
was a model-vs-APM divergence; PG=0 is not.

### 17.2 Q2: INIT interception at a parked AP is real, but it cannot replace the ICR trap

The proposal: park each AP inside its own VMCB; a physical INIT becomes
`#VMEXIT(INIT)` and is swallowed; a SIPI to a CPU that is not in INIT state is
ignored; the hypervisor then emulates the startup itself. The question is
whether that removes the need to trap the sender's ICR write.

**INIT: the intercept is architectural and does fire in guest mode.** APM
section 15.13.4, p. 546, and Table B-1, p. 780 (intercept vector 3 at `00Ch`,
bit 3). Table 15-12, p. 559, gives the state machine: with `GIF=1` and the
intercept set, the result is `#VMEXIT(INIT)` and the INIT is still pending;
with `GIF=0` it is held. A VMRUN sets GIF to 1 for its guest (section 15.5.1,
p. 525), so a parked AP running a VMCB with the bit armed does take the exit.
`#VMEXIT` saves the guest state, clears the intercepts, reloads the host state
(section 15.6, p. 529) and leaves the INIT pending. If the VMM had enabled SVM
on that core, the host EFER reloaded from the HSAVE page has `SVME=1`, and the
guest EFER saved in the VMCB still has `SVME=1`; no reset happened. The design
is right about this half.

**The state after the exit is the problem the proposal does not name.** Table
15-12 says the INIT remains pending. `#VMEXIT` sets `GIF=0`, so the AP can stay
in host mode with the INIT held - but the normal SVM exit path re-enables GIF
before returning to firmware (`SvmDisable()` executes `STGI` while `SVME=1`,
`hw/svm/Svm.c:504-514`, and section 15.13.1 of this document explains why every
exit must re-arm). At that `STGI` the pending INIT is taken: Table 14-1,
p. 503, gives `EFER = 0` after INIT, i.e. `SVME` is cleared and the core resets
to the reset vector. `VM_CR.R_INIT` can redirect it to `#SX` instead of a reset
(section 15.21.8, pp. 558-559), but then the VMM needs an `#SX` handler (or an
`#SX` exception intercept in a guest) and the AP still is not in INIT state. A
park-and-swallow design therefore needs a pending-INIT disposition on every
path that re-enables GIF; arming the bit is not by itself a stable state. A
test that parks an AP, takes `#VMEXIT(INIT)` and then lets `SvmDisable()`
re-arm would reset that AP.

**SIPI: no intercept, and only an INIT-state core accepts it.** Table B-1 has
three intercept vectors (`00Ch`, `010h`, `014h`) and no SIPI/STARTUP bit; the
exit-code table (Appendix C) has no SIPI code. Table B-2 has no activity-state
field (section 16.1.5). The APIC chapter is the rule: an INIT IPI causes the
target to assume the INIT state, and "in the INIT state, the target APIC is
responsive only to the STARTUP IPI" (section 16.5, p. 675). A STARTUP IPI
"caus[es] the CPU core to start processing the platform firmware boot-strap
routine whose address is specified by the Vector field" (same page), and
INIT/STARTUP are sent directly to the CPU core (section 16.6.3, p. 679). The
AMD text does not use Intel's "wait-for-SIPI" name, but the rule is the same:
outside INIT state a STARTUP is not accepted. After a swallowed INIT the core
is in host mode (or, if the VMM re-enters, in guest mode), not in INIT state;
the SIPI is therefore dropped. It is not a normal-vector delivery and it is not
`VMEXIT_INVALID`.

The model says the same thing. Bochs `deliver_SIPI()` acts only when
`activity_state == BX_ACTIVITY_STATE_WAIT_FOR_SIPI`; otherwise it logs "started
up by APIC, but was not halted at that time" and ignores the message
(`cpu/event.cc:521-537`); the firmware APs enter that state at
`cpu/init.cc:1427-1428`. KVM states the rule in one line: "SIPIs are dropped if
the CPU isn't in wait-for-SIPI (WFS)" (`arch/x86/kvm/lapic.c:3314-3318`) and
only delivers the recorded vector when `mp_state == INIT_RECEIVED`
(`lapic.c:3332-3339`).

**Can `VV` be recovered some other way?** Not architecturally on a K8. The
vector exists only in the sender's ICR write (APIC offset `300h`, section 16.5,
p. 673); the receiver's SIPI carries it but is dropped, and the target never
records it anywhere the VMM can read. There is no data-memory intercept in SVM,
and with NPT=0 the guest's ICR store is an ordinary physical store to the local
APIC (section 16.1.3). The only mechanisms that see it are:

1. make the LAPIC page not-present in the guest's own page tables and take the
   `#PF` (shadow paging, option 3 of section 16.3); or
2. fake x2APIC and trap `WRMSR 0x830` through the MSRPM (option 2, section
   16.1.4).

KVM is the cross-check for what a working implementation must do: it does not
use the SVM INIT intercept at all (`INTERCEPT_INIT` is not defined in
`arch/x86/kvm/svm/svm.h`; `init_vmcb()` arms INTR/NMI/SMI but not INIT). It
sees INIT and SIPI because it owns the APIC: `__apic_accept_irq()` records
`apic->sipi_vector` for `APIC_DM_STARTUP` and sets a pending event
(`lapic.c:1375-1383`), and `kvm_apic_accept_events()` delivers it only to a
wait-for-SIPI vCPU. That is exactly the sender-side trap the K8 design needs,
and it is the piece the INIT intercept does not provide.

**Verdict.** The INIT intercept is useful and should stay armed as a safety
net - it turns a stray physical INIT into an exit and preserves `SVME` instead
of resetting the AP - but it cannot replace the ICR trap, because the SIPI
vector is still unknowable and a physical SIPI is dropped. Q2's cheaper path
is closed.

### 17.3 The corrected cost

Q1 removes the receiver-side shadow paging from option 2: the AP's real-mode
VMCB is a `CR0=0x10` variant of the M2/M3b VMCB and needs no identity map and
no CR intercepts to fake PG. That is a real reduction in risk, but not the
dominant cost.

Q2 does not remove the sender-side ICR trap, and with the INIT intercept armed
it adds a pending-INIT state machine (redirect with `R_INIT` and handle `#SX`,
or never re-enable GIF on that core). That is a small addition on the receiver
side, not a subtraction.

Therefore:

* **Option 2** (fake x2APIC + MSRPM `0x830`, per-AP VMCB/park, real-mode launch
  at `VV`, pending-INIT disposition): still **3-6 focused rounds**. The
  receiver half is now a known quantity (`CR0=0x10`, no shadow MMU); the
  x2APIC platform, the sender state machine, the pending-INIT handling and the
  board run remain.
* **Option 3** (shadow paging to trap the LAPIC page): unchanged,
  multi-round/high risk. Q1 does not help it, because it is the guest's page
  tables, not the guest's CR0, that must be shadowed.
* **The one-round increment done here:** a `PE=0/PG=0` VMCB test
  (`CR0=0x10`, 16-bit CS at a vector base, HLT intercept) is now part of M1
  (section 17.5). It proves the last unmeasured receiver fact and cannot
  regress the product because it is compiled only under
  `SSE42HV_SVM_LAUNCH`.
* Until option 2 lands, section 16.4's CPU-set pin remains the sound answer.

### 17.4 Proved vs inferred, and model vs silicon

| claim | state |
|---|---|
| `CR0.PG=0` is legal guest state on SVM, with no generation-specific `PG=1` check | **proved by the APM text** (sections 15.5.1, 15.19; Table B-2); not measured on silicon |
| this tree runs a PG=0 guest and the guest enables PG itself | **proved** in Bochs/OVMF (M3b log: `entry(cr0=0x11 ...)`, `back(cr0=0x80000011 ...)`) |
| a `PE=0/PG=0` (real-mode) VMCB is legal | **proved in Bochs/OVMF** (section 17.5); the APM also says legal; not measured on silicon |
| an intercepted INIT in a guest gives `#VMEXIT(INIT)`, INIT pending, no reset | **proved by the APM** (section 15.13.4, Table 15-12); Bochs models it; not measured on silicon |
| a SIPI outside INIT state is dropped, with no exit | **APM implication** (section 16.5: only the INIT state responds to STARTUP) plus the KVM comment/model; Bochs code; not measured on silicon |
| a pending INIT is taken at the next `STGI`, clearing `EFER.SVME` and resetting | **proved by the APM** (Table 14-1, Table 15-12); Bochs models it; not measured on silicon |
| `VV` is unrecoverable without an ICR/APIC trap | **proved by the absence of any SIPI intercept/state** plus the APIC delivery rule; no silicon run |
| full AP virtualization costs 3-6 rounds | **inferred estimate**, unchanged |

**The model-permissiveness line, explicitly.** For Q1 the Bochs model does not
grant anything the APM forbids: the APM says `PG=0` is legal, so the model is
not the authority here but it is also not diverging. For Q2 the model implements
the APM's `#VMEXIT(INIT)`, pending-INIT and dropped-SIPI rules, but none of
that has run on a K8. The places where this harness has historically been more
permissive than silicon are different ones (the VMRUN intercept bit, patch
0010; the IOPM CPL check, patch 0016); those are named in section 7 and in the
patch series, and Q1/Q2 do not add a new one.

### 17.5 The increment: the real-mode VMCB test

`SvmRunMinimalLaunchTest` (M1) now runs a second VMCB after its CPUID/HLT
guest. The shape is the AP's receiver side: `CR0=0x10` (ET, PE=0, PG=0),
16-bit CS/DS/ES/FS/GS/SS (`attrib 009Ah`/`0092h`, limit `FFFFh`),
`CS.Base = the code page's 64-KiB-aligned physical address`, `EIP=0`,
`EFER=SVME`, `CR3=CR4=0`, HLT intercept, and no CR intercepts. The guest
executes `mov ax,0x1234; hlt`; the test asserts exit `0x78`, RIP 3,
`RAX=0x1234`, VMCB `CR0=0x10`, and host `EFER.SVME=1`.

Measured (Bochs/OVMF, `turion64_tyler`, 2 CPUs, `bochs-svm.exe` built from
the patched tree with `BX_SUPPORT_SVM=1`; log
`docs/logs/svm-k8-real-mode-com2.txt`):

```
[Sse42Hv] SVM real-mode: PASS - CR0=0x10 (PE=0, PG=0, no identity map),
          CS.base=0x3F008000, exit=0x78 rip=0x3 rax=0x1234 efer.svme=1
[Sse42Hv] SVM launch test: PASS - ... 2 exits total
```

The same boot also passes M2 (2 CPUs), M3b, the 35/35 CR-policy KAT and M3c
(83/83 MSR/IO), so the extra VMCB did not disturb the per-CPU tests.

Profile evidence for this tree:

* launch (`SSE42HV_SVM_LAUNCH=1`): 700,800 B, exactly **8** SVM instructions
  (3 `vmrun`, `vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi`; the same count as
  section 16.5; the +704 B is the test code and its strings).
* shipped (`SSE42HV_SVM_LAUNCH=0`): 632,000 B, **0** SVM instructions. A
  clean control built from the pre-change tree with the same EDK tree is byte-identical
  (SHA256 `C7400C02...04FFFB` on both), so the shipped image is unchanged by
  this round; the 632,096 -> 632,000 difference is the build environment, not
  the test.
* At this round `SSE42HV_SVM_BACKEND=0` and the fail-closed refusal were
  untouched.

Two findings from the test itself, both relevant to the AP work:

1. The first version put `B8` + four immediate bytes in a 16-bit code segment.
   In real mode `B8` takes a 16-bit immediate; the guest consumed `34 12` as
   `mov ax,0x1234`, then executed the remaining bytes (`ED` = `in ax,dx`,
   `5E` = `pop si`) and still reached the HLT at a different offset. A real AP
   trampoline that wants a 32-bit immediate in real mode must use the
   operand-size prefix (`66 B8`); the test records the corrected `mov ax`
   form.
2. `CS.Base` is the code page's physical address (`0x3F008000`), not
   `VV << 12`; the AP path must set the latter. The test proves a 16-bit CS at
   a high physical base works; the SIPI-vector arithmetic is the only delta.

**What this does not prove.** It is a BSP VMCB, not an AP, and there is no
INIT/SIPI and no per-AP park. It proves the receiver-side VMCB shape is legal
and runs; the sender-side ICR trap (17.2) remains the blocker for AP
virtualization.

---

## 18. Guest `HLT` is an idle, not a stop (the SVM launch fix)

**Status.** Implemented in `hw/svm/Svm.c` (`SvmExitDispatch`, the `0x78` case),
`hw/svm/Svm.h` (`SVM_VCPU.HltResumable`) and `hw/svm/SvmHost.c`
(`SvmLaunchGuestPrepare`); proved in Bochs/OVMF with a CI-launcher payload that
idles six times and wakes six times.  Full detail, including the alternative
mechanisms, the exit sequence and the board checklist, is in
[`SVM_HLT_RESUME.md`](SVM_HLT_RESUME.md).  No board result; at this round the
shipped profile was still 0 SVM instructions and `SSE42HV_SVM_BACKEND` was
still 0.

**Scope.**  This is the AMD-V (`SVM`) launch path.  `SvmExitDispatch` is
installed only by the bring-up build (`SSE42HV_SVM_LAUNCH=1`) after
`ShouldRunHereAmd()` returns TRUE; the shipped profile has no SVM instruction.
The ASUS **P5G41T-M LX / E7500** is the Intel rig and runs the VT-x backend,
whose `HandleHlt()` already treats a guest `HLT` as an idle.  The SVM dispatcher
never runs on that board, so this fix cannot change it and must not be credited
with a symptom observed there.  The machine this branch needs for a board test
is an AMD-V one.

**The defect.**  The `0x78` case wrote the guest back, returned 1 and so *ended
the launch*.  The guest did not fault and did not print: the trampoline's
launch unwind returned to `SvmDeferredLaunch()`, which saw host mode, disabled
SVM, restored the host CR3 and returned `EFI_DEVICE_ERROR`; the
`ExitBootServices` hook then reported "the OS continues natively" and re-ran
the original `ExitBootServices` from the host, on a world the guest had already
completed that call in and then booted a kernel on.  A Windows guest executes
`HLT` within milliseconds of getting its idle thread, so the last frame the
guest had drawn stays on the screen while the host resumes underneath it - a
frozen frame with no exception and no message (measured on the AMD-V model as
`deferred launch guest STOPPED (dispatcher=1)`; see `SVM_HLT_RESUME.md` 4.3).

The VT-x backend already does the right thing (`HandleHlt()` in `hw/vmx/VmxExit.c`:
advance RIP, park in `GUEST_ACTIVITY_STATE = HLT`; its comment says in as many
words why it must not resume immediately).  SVM has no activity-state field, so
its twin is to let the guest execute the instruction for real.

**The mechanism.**  `HltResumable` is set by the launch VMCB builder and left
FALSE by every synthetic test VMCB (whose HLT is the run's completion signal).
For a resumable vCPU the dispatcher leaves RIP **on** the `HLT`, clears
`SVM_INTERCEPT_HLT` for one re-entry, counts the idle and returns 0, so the next
`VMRUN` executes the `HLT` natively: the CPU stops until an interrupt is pending
and resumes at `HLT+1` with the guest's own IDT, APIC and TPR.  The next exit of
any kind re-arms the intercept, so the next idle after an exit is observed
exactly once and there is no `VMRUN` loop while the guest is halted.  No
`EVENTINJ`, no `V_IRQ`, no `STGI`: nothing is injected, so nothing can be lost.

**Evidence (Bochs/OVMF, `turion64_tyler`, 2 CPUs).**  The launcher's test-only
`CI_LAUNCHER_HLT_IDLE` block runs as the launched guest after
`ExitBootServices`, installs one gate for vector `0x40`, runs a periodic LAPIC
timer on it, and six times does `CPUID` + `HLT`.  The instruction after each
`HLT` reads the wake counter **before printing anything**; it is 2 every time,
which proves an interrupt had been delivered and the handler had run before the
guest continued.  The guest then finishes its normal workload, AP proof and
AP-start test included; the driver prints one bounded `HLT idle N` line per
resumed exit, all six at the same guest RIP (`0x3ED6A771`), with the exit
counter advancing by a constant +926 between them (the COM1 output plus the
interleaved CPUID), and never prints `deferred launch guest STOPPED`.  Firmware
`out/rig/OVMF-ci-launcher-hlt.fd` (4,194,304 B, SHA256
`5D12DBD6FF8D5E6A52E80E34FCD183A490CA69E97D22914657A60944C92AE96D`), 34.3 s to
the completion marker.  Build: `tools/hlt-resume/build_fw.ps1`; run:
`tools/hlt-resume/run.ps1`; logs `docs/logs/svm-hlt-resume-com1.txt` /
`-com2.txt`.  The same payload built against the pre-fix driver stops at the
first `HLT` and never reaches the marker (`SVM_HLT_RESUME.md` 4.3).  The
profile guard was re-run: shipped 632,096 B / **0** SVM instructions, launch
716,832 B / **8** (3 `vmrun` + `vmmcall`/`vmload`/`vmsave`/`stgi`/`clgi`), no
growth.

**Proved vs inferred.**  Proved in Bochs: the dispatch clears the intercept and
resumes; a real LAPIC interrupt is taken and the guest's own handler runs
*before* the instruction after the `HLT`; the guest continues at that
instruction; six times; and the guest then keeps running to its completion
marker.  That the halt itself is native (not a VMM emulation of the stop) is a
property of this code path and of the Bochs model - `cpu/proc_ctrl.cc` tests the
SVM HLT intercept before `enter_sleep_state`, so a clear intercept executes the
instruction natively, and `cpu/event.cc` delivers the wake-up to the guest when
the INTR intercept is clear - not something the guest can observe.  Inferred
(APM section 15.16/15.17, not silicon): that a K8 delivers a maskable interrupt
to the guest with GIF=1 and the INTR intercept clear, and that a guest-mode
`HLT` with the intercept clear wakes on it.  The same disposition is already
relied on by the parked AP (section 16.1.5) and by every firmware timer tick the
launch guest takes.

---

## Appendix A: evidence collected in this round

Phase 1 (the scaffold) rows first, then the phase-2 rows, then the phase-3
rows; every number is from a run of the image named beside it.

| item | result |
|---|---|
| Branch | `feat/svm-amd-v`, based on `origin/master` |
| Prod build (phase 1) | `out/svm-prod-tip/Sse42HvDxe_prod.efi`, 628,192 bytes, SHA256 `FA3294CC...EC5E3B`, 0 warnings, built at the branch code tip |
| OVMF arm (phase 1) | `out/svm-rig/OVMF-ci-launcher.fd`, 4,194,304 bytes, SHA256 `C8990E63...D725E0`, CI launcher + the `-SvmLaunch` driver embedded |
| VMRUN observed (phase 1) | **yes, twice**: K8 (`turion64_tyler`, NPT=0) and K10 (`phenom_8650_toliman`, NPT=1) models, `EXITCODE 0x72` then `0x78`, guest `RAX=0x80000001`, RIP `0x3EDF4005` then `0x3EDF4007`; see `docs/logs/svm-k8-launch-com2.txt` and §7.5 |
| Harness patch 0010 | `hw/bochs/patches/0010-svm-harness-fidelity.patch`, 16,751 bytes, SHA256 `F4CAC4A4...4B879696`; applies to a clean upstream Bochs checkout after 0001-0009 with `git -c core.autocrlf=false apply -p1`, producing **33 files changed, 3080 insertions(+), 11 deletions(-)** (30 modified + 3 added); the patched tree compiles (MSVC v143, Release x64) |
| Bochs SVM build (phase 2) | `tmp/svm-bochs`, `BX_SUPPORT_SVM 1`, `bochs.exe` 2,673,664 bytes, rebuilt with 0010 applied - the binary every M1/M2 run below used |
| Launch build (phase 2) | `out/svm-p2/Sse42HvDxe_prod.efi`, 636,768 bytes, SHA256 `EF5D4AF3...1CA2BB`, 0 warnings, 56.8 s (`-SvmLaunch`) |
| OVMF arm (phase 2) | `out/svm-p2-rig/OVMF-ci-launcher.fd`, 4,194,304 bytes, SHA256 `13998B6F37E0CFEE28085794BA35FA247CD8E4FABA8A1D21CC13D9ECE5F8478F` |
| **M1 re-proven with the VMRUN-intercept bit clear** | `SVM launch test: PASS - VMRUN #1 EXITCODE=0x72 ... #2 EXITCODE=0x78`; the VMCB no longer sets `SVM_INTERCEPT_VMRUN`, so this line is only reachable with patch 0010 applied |
| **M2, one CPU** | `SVM M2: CPU0 (PASS) vmcb=0x3F952000 hsave=0x3F953000 exits=3 (ud=2 hlt=1 other=0) emulated=2 UD1=0x46@0x3F959005 UD2=0x46@0x3F959018 popcnt=13 crc32=0x92A950E4 verdict=1 hsave(... -> 1/1/1)` |
| **M2, two CPUs** | `docs/logs/svm-k8-m2-com2.txt`: CPU0 `vmcb=0x3F950000 hsave=0x3F951000`, CPU1 `vmcb=0x3F944000 hsave=0x3F945000`, each `exits=3 (ud=2 hlt=1 other=0) emulated=2`, both `popcnt=13 crc32=0x92A950E4 verdict=1`, each HSAVE `rip/rsp/rax` matching `1/1/1`; `SVM M2: PASS on 2 CPU(s)` |
| Guest-visible results | `POPCNT(0x12345678) = 13`, `CRC32C(seed 0x9ABCDEF0, 0x11223344) = 0x92A950E4`, both read back by the **guest** from its own memory and both compared **in the guest** (`verdict=1`) |
| Emulator reuse | `hw/emu/Emulator.c` / `hw/emu/Emulator.h` / `EmulatorKAT.*` / `X86.*` / `hw/guest/GuestMemory.c` **unmodified** in this phase; the SVM backend calls `EmulatorSetDecodeMode()` and `EmulatorEmulateStream()` only |
| Prod build (phase 2, shipping profile) | `out/svm-p2-prod/Sse42HvDxe_prod.efi`, 628,192 bytes, SHA256 `84233D13...7AF302`, 0 warnings, 58.5 s (no `-SvmLaunch`, built at the phase-2 tip): **the same size as phase 1's prod image**, i.e. the phase-2 code is compiled out of a shipped build |
| ISA guard (prod, phase 2) | 79,733 instructions, 0 disallowed, 13 reviewed guest probes; "every instruction is inside the Wolfdale baseline" (unchanged from phase 1) |
| SVM instructions in the phase-2 prod image | **0** in 80,103 disassembled lines (`vmrun`/`vmload`/`vmsave`/`vmmcall`/`stgi`/`clgi`); the launch build contains exactly 7 (the six wrappers plus the trampoline's `vmrun`), so the check is a real positive/negative pair |
| VT-x regression | **not re-run locally in phase 2 either.** The phase-2 diff touches `hw/svm/*`, `Sse42HvDxe.inf` (+1 `.S`), the AMD branch of `hw/platform/DxeMain.c`, `docs/` and `hw/bochs/patches/` - no Intel handler, no VMX assembly, no shared emulator file. The prod build and the ISA guard are green; the CI arms (`rig.yml`) remain the authoritative "VT-x still green" gate. |
| **Prod build (phase 3, shipping profile)** | `out/svm-p3-prod/Sse42HvDxe_prod.efi`, **628,320 bytes**, SHA256 `4EA7FCAECD2AFB4A7E443D8C00C5BE33B3CD7AADD700893637D7C707B16E66A2`, 0 warnings, built at the phase-2 code tip plus the phase-3 working tree with no `-SvmLaunch`.  128 bytes larger than phase 2's 628,192: the whole delta is the additive emulator paging-state seam (§12.1).  The SVM test code and the decoder are compiled out; the image contains **0** SVM instructions |
| **Launch build (phase 3)** | `out/svm-p3/Sse42HvDxe_prod.efi`, 655,072 bytes, SHA256 `F8D0BD28378B075E37D88D6AAD7C76DAD74616315D14E2E8AF25EF97E976477B`, 0 warnings, 85.2 s (`-SvmLaunch`).  The evidence run used this image.  One edit landed after it: the two phase-3 helper *declarations* at the top of `Svm.c` were wrapped in `#if SSE42HV_SVM_LAUNCH` so a shipping build does not carry unused static declarations.  In a launch build that macro is 1, so the preprocessed translation unit is unchanged; rebuilt from the committed tree it is **655,072 bytes again** (same size; the hash differs only by build timestamp).  The edit exists to make the prod build warning-free |
| **OVMF arm (phase 3)** | `out/svm-p3-rig/OVMF-ci-launcher.fd`, 4,194,304 bytes, SHA256 `E896686BB68695D6F9CB8F4B28DD5646892EF3119A4EADB0F16D04A320BABC9F` |
| **M1 (phase 3)** | `PASS - VMRUN #1 EXITCODE=0x72 at RIP=0x3EDE0005 ... VMRUN #2 EXITCODE=0x78 at RIP=0x3EDE0007; 2 exits total`: the CPUID advance now comes from the decoder through the guest paging state, and the second exit's RIP is the independent check that it returned 2 |
| **M2 regression (phase 3)** | CPU0 `vmcb=0x3F94C000 hsave=0x3F94D000`, CPU1 `vmcb=0x3F93C000 hsave=0x3F93D000`, each `exits=3 (ud=2 hlt=1 other=0) emulated=2 ... popcnt=13 crc32=0x92A950E4 verdict=1`, HSAVE `-> 1/1/1`; `SVM M2: PASS on 2 CPU(s)` |
| **M3a** | `SVM M3a: CPU0 (PASS) cr3=0x3F956000 X=0x3F959000 -> Y=0x3F954000 (host-CR3: 0x3F959000) exits=3 (ud=2 hlt=1 other=0) emulated=2`, `UD1@0x3F953000 UD2@0x3F953012 popcnt=13 crc32=0x92A950E4 verdict=1 decode=1/3`.  The operand's X is not identity mapped: the emulator resolved it through the guest's CR3 to Y |
| **M3a control (backend hook cleared)** | the identical guest and bytes, no provider registered: `exits=3 (ud=2 hlt=1 other=0) emulated=2 popcnt=32 crc32=0x831EEF9D verdict=0 fault=0`.  The emulator translated X through the live **host** CR3 and read the decoy frame (`0xFFFFFFFF`/`0`); `CRC32C(0x9ABCDEF0, 0x00000000)=0x831EEF9D` was verified independently.  A wrong value, not a fault - and deterministic |
| **EVENTINJ** | `SVM EVENTINJ: CPU0 (PASS) exits=2 (ud=1 hlt=1 other=0) emulated=0 injected=1 ud2@0x3F953040 idt=0x3F95A000/0x7FF handler=0x5EED1234 continued=0xC0DE5678`: the guest's own IDT (installed by its LIDT, read back from the VMCB) ran the handler and the guest continued after `IRET` |
| **Decoder** | in-driver self-test **100/100** real NASM encodings + the bounds negative PASS; the same source also passes a host harness (100 encodings + a page-crossing negative).  Live: M1's CPUID (+2) and the M3a guest-paged `INVLPG` at `X+0x100` (3 bytes) |
| **ISA guard (prod, phase 3)** | 79,761 instructions, **0 disallowed**, 13 reviewed guest probes; "every instruction is inside the Wolfdale baseline" |
| **SVM instructions in the phase-3 prod image** | **0** in 80,131 disassembled lines; the launch image contains exactly **7** (`vmrun`/`vmload`/`vmsave`/`vmmcall`/`stgi`/`clgi` wrappers plus the trampoline's `vmrun`) - the same positive/negative pair as phase 2 |
| VT-x regression (phase 3) | **not re-run locally.**  The shared-code diff is the additive seam: 64 added lines in `hw/emu/Emulator.c` and 45 in `hw/emu/Emulator.h`, no existing line changed, no Intel path or VMX assembly touched.  With no provider registered the Intel backend's paging-state code is the same code it always ran.  The prod build and the ISA guard are green; `rig.yml` remains the authoritative gate |
| Phase-3 log | `docs/logs/svm-k8-m3a-com2.txt` (COM2 of the run above) |
| **Prod build (phase 4, shipping profile)** | `out/svm-p4-prod/Sse42HvDxe_prod.efi`, **628,320 bytes**, SHA256 `F75D757AFDC9F2AEF921EB18B4FB21E535B0EAD0B08535353B122C70AE163D76`, 0 warnings, 89.4 s, built at the phase-4 tip with no `-SvmLaunch`.  **The same size as phase 3's prod image**: every phase-4 addition is inside `#if SSE42HV_SVM_LAUNCH`, so the shipped binary carries no CR policy, no M3b guest and no new instruction |
| **Launch build (phase 4)** | `out/svm-p4/Sse42HvDxe_prod.efi`, **664,480 bytes**, SHA256 `79DEE3CB4692EEFF76B949C1E7A6B9F06840F3C013AA6C49DFE9A7FE254CA4A3`, 0 warnings, 79.5 s (`-SvmLaunch`): +9,408 bytes over phase 3's 655,072 for the CR policy, its 35-case KAT, the CR handlers and the M3b guest |
| **OVMF arm (phase 4)** | `out/svm-p4-rig/OVMF-ci-launcher.fd`, 4,194,304 bytes, SHA256 `2C38EF9DFC13AF221DC88999C2033BDC233714E1010EDA31FA3101B65B6CB714` - the firmware the evidence run below used.  One source-level fix landed after it (the M3b record now carries the VMCB physical address, so the captured line prints `vmcb=0x0`; the VMCB is the same `0x3F94C000` the M2/M3a lines on that CPU report).  The fix is compiled out of a shipped build |
| **ISA guard (prod, phase 4)** | 79,761 instructions, **0 disallowed**, 13 allowed guest probe(s): "every instruction is inside the Wolfdale baseline" |
| **SVM instructions in the phase-4 prod image** | **0** in 80,131 disassembled lines; the launch image contains exactly **7** in 86,340 (`vmrun`/`vmload`/`vmsave`/`vmmcall`/`stgi`/`clgi` wrappers plus the trampoline's `vmrun`) - the same positive/negative pair as phases 2 and 3 |
| **CR policy KAT** | `SVM CR policy: PASS - 35/35 cases`.  The **first** boot run of the same table failed **2/35** and named the rows: two vectors cleared `PE` on a value that still had `PG=1`, so the classifier correctly answered `PagedRealMode`/`LeavePaging` instead of `ClearPe`/`RejectLongModePe`.  The vectors were wrong, the classifier was right; the fix is a test-data fix and the failure is kept in this record because it is the evidence the table is pinned |
| **M3b (the guest that pages)** | `SVM M3b: CPU0 (PASS) vmcb=0x0 hostCr3=0x3FC01000 guestCr3=0x3F956000 V=0x3F959000->Y=0x3F954000 exits=10 (ud=1 hlt=1 cr=5+3 other=0)`, then `intercepts cr0w=1 cr3w=1 cr4w=1 cr3-while-armed=1 pg@0x3F95302A gp=0 entry(cr0=0x11 cr3=0x0) back(cr0=0x80000011 cr3=0x3F956000 cr4=0x20) popcnt=13 verdict=1`.  Three write intercepts and five read intercepts fired; the guest read back exactly what it wrote; its POPCNT operand resolved through its own tables (13, not the decoy's 32); the commit happened at its `mov cr0` and the earlier `mov cr3` did not leave the illusion |
| **M3b control A (write intercepts cleared)** | `A(crw=0 cr0=0x11 cr3=0x0 verdict=0)`: the writes execute natively and the read shadow is never updated, so the guest reads back the **launch** values it did not write - the write intercept is load-bearing |
| **M3b control B (read intercepts cleared, VMCB seeded with the host CR3)** | `B(cr3Entry=0x3FC01000 leakedHostCr3=1)`: the guest's first `mov eax, cr3` returns the **host's** page-table base.  The identical VMCB with the read intercept on returns the guest's own `0x0`, so the read intercept is what keeps the host's paging invisible |
| **M2/M3a/EVENTINJ/decoder regression (phase 4)** | all PASS on the same image and run: `M2: PASS on 2 CPU(s)`, `M3a: PASS on 1 CPU(s)` (X through the guest CR3, control reads the decoy), `EVENTINJ: PASS on 1 CPU(s)` (`0x5EED1234`/`0xC0DE5678`), `decode: PASS - 100/100` |
| New Bochs-vs-silicon divergences (phase 4) | four, §13.5: `TLB_CONTROL` unimplemented (the flush is set and unproven until hardware), the CR0 `#GP` checks run before the intercept (our `#GP` rows are KAT-only evidence), the host `CR0.PE` is forced on `#VMEXIT`, and CR exits carry no value/register without decode assists |
| Phase-4 log | `docs/logs/svm-k8-m3b-com2.txt` (COM2 of the run above) |

| **Policy KAT (phase 5c)** | `SVM MSR/IO policy: PASS - 83/83 cases`; before the fix a host replica of the same functions measured `80/83, first failure msr-row`.  The three failures were test defects, not table rows (section 15.7). |
| **Shipped profile (phase 5c, re-measured)** | `out/p5c-prod2/Sse42HvDxe_prod.efi`, **631,104 bytes**, SHA256 `D114921B0CB705FC11B074AB89EA61A4D2FC04A2CFC143165D1EF1174C5F4BB5`, 0 warnings, **0** SVM instructions in 80,392 non-blank disassembly lines.  The launch profile is 694,336 bytes with 8 SVM instructions (three `vmrun`).  Phase 5's "unchanged prod" was measured on a build that excluded the code by accident (section 15.9). |
| **Arming (phase 5c)** | `SVM: deferred launch ARMED`; `SVM: relocated call PASS - probe ran at 0x3EB52ED4 ...`; `SVM identity map: PASS ... guest marker=0xC3D1D0A5`; full COM2 in `docs/logs/svm-k8-m3c-policy-com2.txt`. |
| **M3 (phase 5c)** | not reached: the launcher reached `ReadyToBoot - arming the deferred handoff (one timer tick)` and no later line; `ExitBootServices` was never called (section 15.8). |
| **I/O proxy status (this round, pre-fix)** | COM1 `0x3FE=0x30` (MSR: CTS\|DSR), `0x3FC=0x03` (MCR: DTR\|RTS), `0x3FD=0x60` (LSR: THRE\|TEMT, DR=0); COM2 `0x2FE=0x30`, `0x2FC=0x03`, `0x2FD=0x20` (THRE; TEMT=0 while the host's COM2 line is shifting).  All are the real 16550's values; the "always data ready" hypothesis is disproved.  `EXITINFO1=0x3FD0211` decodes to `LEN8` + `ASIZE64` + `IN`, port `0x3FD`; the handler reads that same port at width 1. |
| **The loop (this round, pre-fix)** | 3,169 I/O exits = 9 M3c + 3,160 launch = 526 six-read iterations + 4.  Each iteration is `TerminalDxe`'s 20 ms `TimerEvent` handler (`SerialIo->GetControl`: MSR, MCR, then `SerialReceiveTransmit`: LSR) for COM1 and COM2.  The guest's first instruction after VMRUN is `gBS->RestoreTPL(OldTpl)`; `CoreRestoreTpl`'s `while (gEventPending)` re-dispatches the event because the handler takes longer than 20 ms with the synchronous per-exit COM2 log. |
| **The fix (this round)** | `SvmLaunchQuiesceTimer()` stops the firmware timer through `EFI_TIMER_ARCH_PROTOCOL.SetTimerPeriod(0)` and drains pending notifications in root mode before `RaiseTPL`; `SVM_IO_LOG_LIMIT` caps the per-exit DEBUG at 64 while counters keep counting.  No gate or KAT changed; `hw/emu/Emulator.c` untouched. |
| **M3 (this round)** | **reached on 1 CPU**: `CI-LAUNCHER: ExitBootServices returned`; `CI-LAUNCHER: guest CPUID.40000000H eax=0x0000000000060F82 ebx=0x0000000000010800 ecx=0x0000000000002001 edx=0x000000001789FBFF`; `CI-LAUNCHER: guest workload done - halting`.  VMM summary: `SVM M3: payload CPUID.40000000H reached - launch exits=864 (cpuid=13 io=845 msr=6 other=0), io bytes=845`. |
| **2-CPU next gate (this round)** | **proved** by a diagnostic PAUSE intercept: 35 of the last 64 pauses, including #62/#63, are at `0x3F0FC8B2`; `CpuDxe.efi` is loaded at `0x3F0F1000`, offset `0xB8B2` is the `pause` in `CpuDxe.map`'s `WaitApWakeup` (`0xB89C..0xB8B8`), and `MpLib.c`'s `WaitApWakeup` spins until the AP clears `StartupApSignal`.  The INIT-SIPI is delivered but the AP never clears it, so `MpInitChangeApLoopCallback` never reaches `while (mNumberToFinish > 0)`.  The VT-x 2-CPU arm stalls at the same callback, so it is not SVM-only.  Log: `docs/logs/svm-k8-m3-2cpu-pause-com2.txt`.  Root cause and fix: section 15.12.5. |
| **VT-x regression (this round)** | **passes, 2 CPUs now complete**: `launching BSP guest (VMLAUNCH, deferred)`, `guest cpuid(1)`, `ExitBootServices callback FIRED`, `exit-summary why=ebs total=146 ... cpu-exits 0=119 1=27`, then `MpInitChangeApLoopCallback() done!` and the COM1 marker (`ExitBootServices returned`, guest CPUID, `guest workload done - halting`).  1 CPU unchanged (full marker).  The earlier 2-CPU stall was the AP's zero guest-visible APIC base, not GIF; the stated VM86-SIPI cause is disproved in section 15.13.2. |
| **Phase-5d log** | `docs/logs/svm-k8-m3-marker-com1.txt` and `svm-k8-m3-marker-com2.txt` (the 1-CPU M3 run above). |
| **2-CPU AP-wakeup root cause** | **proved**: the AP is halted (`state=1` HLT) with `gif=0` when the firmware's EBS INIT is delivered; the INIT is latched (`pend=0x4`) and the single AMD SIPI is dropped (`state=1`, not wait-for-SIPI), so `ApWakeupFunction` never runs and `StartupApSignal` is never cleared.  `#VMEXIT` clears GIF (APM Vol. 2 section 15.6) and nothing in the driver executed `STGI`.  State read with a local, uncommitted `BX_SUPPORT_SVM=1` Bochs build that prints activity state, event mask, pending events and GIF at `deliver_INIT`/`deliver_SIPI`. |
| **2-CPU AP-wakeup fix** | First attempt: `SvmDisableAndRearm()` (`STGI`, then restore `EFER`; `STGI` is #UD once `SVME=0`) used by the AP's M2 procedure only.  **Superseded** by the general fix in 15.13.1: `SvmDisable()` re-arms on every CPU (BSP included), which is what makes the firmware's timer/INIT delivery work before the deferred launch.  The BSP-side sequencing is **closed**, not open. |
| **M3 on 2 CPUs (general re-arm)** | **reached**: `CI-LAUNCHER: ExitBootServices returned`; `CI-LAUNCHER: guest CPUID.40000000H eax=0x0000000000060F82 ebx=0x0000000000010800 ecx=0x0000000000002001 edx=0x000000001789FBFF`; `CI-LAUNCHER: guest workload done - halting`; `MpInitChangeApLoopCallback() done!`.  Branch-tip VMM summary `SVM M3: payload CPUID.40000000H reached - launch exits=1159 (cpuid=20 io=1130 msr=9 other=0), io bytes=1130`; **post-merge the same rig reports 1164 (20/1135/9)** - the +5 is the landed KAT fix's boot-timing shift, bisected by swapping only `hw/emu/EmulatorKAT.c` back to its pre-merge content (restores 1159); section 15.12.5.  `SVM M2: PASS on 2 CPU(s)` earlier in the same boot.  The launch guest runs on the BSP only (the AP is native by design). |
| **M3 on 1 CPU (general re-arm)** | `launch exits=810 (cpuid=9 io=797 msr=4 other=0)`, same marker, same image. |
| **VT-x 2 CPUs (this round)** | **completes**: `exit-summary why=ebs total=146 ... cpu-exits 0=119 1=27` (the summary precedes the AP wake), then `MpInitChangeApLoopCallback() done!` and the marker on COM1.  The earlier "VM86 SIPI emulation" explanation is **disproved**; the three Bochs VM86 lines are intercepted instructions and the real defect was the AP's guest-visible `IA32_APIC_BASE` reading 0 (section 15.13.2). |
| **Profiles (phase 5b, before the merge)** | Shipped prod build: **631,456 B**, SHA256 `35AB225242318F2853B5288B2B83BA4564D7AF074FF228FB5B24803EF4084108`, 0 warnings, **0** SVM instructions.  `-SvmLaunch` build: **697,152 B**, SHA256 `230CC7CF8EEFB282C927A54AE86190F3500C99AB8D4D80674E1676ADB150E1F7`, exactly **8** (three `vmrun`, `vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi`).  The prod image grew 352 B over the phase-5c round (631,104) because `ApicPublishVirtualPlatform()` is a product fix, not launch-only.  `SSE42HV_SVM_BACKEND=0` and the fail-closed refusal are unchanged. |
| **2-CPU evidence log** | `docs/logs/svm-k8-m3-2cpu-fixed-com1.txt` (COM1 marker) and `svm-k8-m3-2cpu-fixed-com2.txt` (COM2 summary and the firmware EBS handshake). |

| **General BSP GIF re-arm (this round)** | `SvmDisable()` executes `STGI` before restoring `EFER` on every CPU; `SvmDisableAndRearm()`/`ReturnToFirmware` removed.  **1-CPU launch fingerprint 864 -> 810**: `810 (cpuid=9 io=797 msr=4 other=0)` vs `864 (cpuid=13 io=845 msr=6 other=0)`.  **2-CPU launch 1224 -> 1159** (`cpuid=20 io=1130 msr=9`), `MpInitChangeApLoopCallback() done!` and the marker both still reached. |
| **The 54-exit composition (measured, not inferred)** | Control build `SSE42HV_SVM_CONTROL_NO_REARM=1` vs fixed, both with `SSE42HV_SVM_IO_HISTOGRAM=1`: `850 (13/831/6)` vs `796 (9/783/4)`, delta `-54 = cpuid -4, io -48, msr -2`.  Histogram: COM1 LSR `0x3FD` at one `in al,dx` RIP `739 -> 695` (-44); COM2 LSR `0x2FD` `52 -> 48` (-4); COM1 THR `0x3F8` `40 -> 40`.  **The earlier "eight six-read iterations" breakdown is wrong in detail**: the 48 are 44+4 single-byte LSR polls, no MSR/MCR reads. |
| **BSP timer delivery proved** | `SvmGifEbsProbe()` at the ExitBootServices hook reads the interrupt controller: entry `TPL=0x4 RFLAGS=0x206 IF=1`; CLGI (pre-fix GIF=0) leaves `lapic-irr=0x00000000/0x00000001` - vector 0x40, the IO-APIC timer - pending; after `STGI` `lapic-irr=0x00000000/0x00000000` (delivered, EOI'd); 8259 not in the path (`pic-irr=0x00` both times).  Verdict `held-under-CLGI=1 taken-after-STGI=1 PASS`.  The same image still pins `launch exits=810`.  Log: `docs/logs/svm-k8-gif-ebs-probe-com2.txt`. |
| **VT-x 2-CPU root cause (proved)** | APDBG at the EBS wake, pre-fix: `apic=0 initapic=1 mode=1 apicbase=0x0 idx=0 state=0`.  The guest-visible `IA32_APIC_BASE` came from the relocated copy's unset shadow, which lazily seeded the host MSR (0).  The VM86-to-protected transition was already correct (CPL0 CR/MSR exits at `0x3F565043`/`0x3F56505A`; 64-bit CpuDxe at `0x3F0FBFA3`). |
| **VT-x 2-CPU fix and result** | `ApicPublishVirtualPlatform()` seeds and publishes `mApicBaseMsr`/`mApicBaseValid`/`mX2ApicMode` after `VmxHostPrepare()` and at the x2APIC lock.  After: `apic=1 mode=2 apicbase=0xFEE00C00 idx=1`, `RelocateApLoop entered`, `WhoAmI Success`, `exit-summary why=ebs total=146 (0=119 1=27)` (the summary precedes the wake), `MpInitChangeApLoopCallback() done!`, marker on COM1.  VT-x 1 CPU unchanged: `total=146`, marker. |
| **Profiles (post-merge re-measure)** | `build-profiles.ps1 -Profiles prod` warning-free: **632,096 B**, SHA256 `0DB43C82F84708AE49AEEA775767ACCCA77E42B8871C1E994692230FE4FF0E29`, **0** SVM instructions; the same build with `-SvmLaunch`: **697,792 B**, SHA256 `436B10DE03331F70BFEA6144C03E73E4D8640F366FA445AFA6DA1C25ABB6F9FE`, exactly **8** (three `vmrun`, `vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi`).  The +640 B shipped / +640 B launch over the phase-5b rows is master's post-branch work landing beside the SVM branch (the `hw/emu/EmulatorKAT.c` XSAVE_LEGACY_FDP fix among it), not new SVM code: the shipped image still contains **0** SVM instructions.  `SSE42HV_SVM_BACKEND=0` and the fail-closed refusal are unchanged. |

| **§16 CPU-set pin, code** | `Sse42HvMadtKeepOnlyProcessor()` / `Sse42HvMadtUndoKeepOnlyProcessor()` in `hw/cpuid/MadtX2Apic.c`; `SvmPinGuestCpuSet()` + `SvmHostGuestCpuCount()` in `hw/svm/SvmHost.c`, called from `SvmDeferredLaunch()` after `SvmEnable()` and before `VMRUN`; `CPUID.1H:EBX[23:16]` / `CPUID.80000008H:ECX[7:0]` masked in `SvmHandleCpuidExit()` once the pin has run; the launch VMCB now sets `InterceptExceptions = BIT6` (the #UD emulation path).  Refusal on any pin failure. |
| **§16 fallback runs (this tree, `turion64_tyler`)** | 1 CPU **809** (`cpuid=9 io=796 msr=4`), 2 CPUs **1171** (`cpuid=20 io=1142 msr=9`), both markers reached and `SVM M2: PASS on 2 CPU(s)`.  The unmodified tree run on the same rig reproduces **810** (9/797/4) and **1164** (20/1135/9).  Pin log: `guest CPU pin - MADT enabled=1 (BSP APIC ID 0, kept entry 0), disabled 1 AP entr(ies)`; launch log `guest CPUs=1 (MADT-pinned)`.  The movement is all I/O, the first 64 logged exits are identical, and it is the fragile-fingerprint class of section 15.12.5.  Logs: `docs/logs/svm-k8-osap-cpupin-1cpu-*.txt`, `-2cpu-*.txt`. |
| **§16 feature-consistency proof** | The test-only launcher (`CI_LAUNCHER_AP_PROOF=1`, default 0) runs after `ExitBootServices` returned: `guest MADT: enabled=1 of 2 processor entr(ies), bsp_id=0 ids=0E,1D`; `guest CPUID.1H:ECX=0x00002001 SSE4.2=0`; `guest SSE4.2 popcnt(0x12345678)=13 crc32c(0x9ABCDEF0,0x11223344)=0x92A950E4`; `AP proof PASS`.  Before the #UD intercept landed, the same launcher stopped the guest with an OVMF `X64 Exception Type - 06(#UD)` - the launch guest did not intercept #UD, so the emulation was not active on the OS-facing CPU.  Logs: `docs/logs/svm-k8-osap-proof-*.txt`. |
| **§16 VT-x 2-CPU regression (this tree)** | `core2_penryn_t9600`, 2 CPUs, same launcher: `launching BSP guest (VMLAUNCH, deferred)`, `guest CPUID hypervisor leaf OK`, `exit-summary why=ebs total=155 ... cpu-exits 0=128 1=27`, `MpInitChangeApLoopCallback() done!`, then COM1 `ExitBootServices returned` / `guest CPUID.40000000H eax=0x40000001 ...` / `guest workload done - halting`.  The exit-summary count is 155 here rather than the older 146 (boot timing on this tree); the marker and the AP handshake are the regression.  Logs: `docs/logs/svm-k8-osap-vtx-2cpu-*.txt`. |




## Appendix B: references

* AMD64 Architecture Programmer's Manual, Volume 2: System Programming
  (24593), chapter 15 (SVM), Appendix B (VMCB layout, Tables B-1/B-2) and
  Appendix C (SVM intercept exit codes, Table C-1).  Revisions 3.14, 3.23,
  3.32, 3.34 and 3.46 were checked for this document.
* AMD Secure Virtual Machine Architecture Reference Manual (33047), Rev 3.02
  (December 2005), Appendix C (VMCB layout, Table C-1) - the first published
  form of the three intercept words.
* BIOS and Kernel Developer's Guide for AMD Athlon 64 and AMD Opteron
  Processors (26094), Rev 3.30: no SVM chapter, so it cannot enumerate
  intercept bits.
* BIOS and Kernel Developer's Guide for AMD NPT Family 0Fh Processors (32559),
  Rev 3.08 (the Family 10h BKDG is 31116): its "Intercept INIT" is
  `VM_CR.R_INIT`, not a VMCB intercept bit.
* KVM (revision recorded in History notes): `arch/x86/include/uapi/asm/svm.h` (exit codes) and
  `arch/x86/kvm/svm/svm.c` (`svm_exit_handlers[]`) -
  <https://raw.githubusercontent.com/torvalds/linux/master/arch/x86/include/uapi/asm/svm.h>,
  <https://raw.githubusercontent.com/torvalds/linux/master/arch/x86/kvm/svm/svm.c>.
  Both name the bits/codes they implement and have no STARTUP/SIPI entry.
* Xen: `xen/arch/x86/hvm/svm/vmcb.h` (`VMEXIT_EXITCODE`,
  `GenericIntercept1/2/3bits`) -
  <https://raw.githubusercontent.com/xen-project/xen/master/xen/arch/x86/hvm/svm/vmcb.h>.
* QEMU `target/i386/svm.h` for the same offsets and exit codes, used as a
  cross-check: <https://raw.githubusercontent.com/qemu/qemu/master/target/i386/svm.h>.
* KVM unit test for nested SVM `EFER.SVME` on VMRUN:
  <https://kernel.googlesource.com/pub/scm/virt/kvm/kvm-unit-tests/+/refs/heads/svm%5e%21>.
* `hw/bochs/README.md` for the pinned Bochs baseline and the eighteen-patch
  series.
* `docs/ISA_BASELINE.md` for the root-code ISA contract (AMD targets are
  covered in the new AMD section).

## History notes

* The VT-x effort counts (166 `hw/vmx/VmxExit.c`, 62 `hw/vmx/Vmx.c`, 38
  `hw/vmx/VmxHost.c` commits) cover 16 calendar days, 2026-11-23 to 2026-12-08.
* The Bochs harness is based on upstream commit
  `8012eb41ac32fbab381307a0f2debe75a59902d9` (shortened `8012eb4`/`8012eb41a`
  in earlier text).
* The PDPT correction of 2026-12-16: the `SvmM3aBuildPageTables()` sketch held
  only while the block sat in window 0; the per-1-GiB-window PDPTE mapping and
  the pre-`VMRUN` walk are in `SVM_IDENTITY_MAP_PDPT.md`.
* The M3a measurement (`docs/logs/svm-k8-m3a-com2.txt`) was taken on
  2026-12-09 at 03:05.
* `cf7a3da` is the commit that established the commit-point invariant ("a guest
  must never see a CR3 the shadow map has not installed"); "the commit point"
  in the body refers to it.
* At the phase-4 stage the tree kept `SSE42HV_SVM_BACKEND=0`, the gate refused
  on usable AMD hardware, and the shipping image contained no SVM instruction.
  Since 2026-12-12 the backend is merged and runtime-selected.
* The svm-profiles CI arm was added after `70e0b52`; its first run
  `48377733051` (success, 1m25s) showed shipped 1,202,528 B / 0 SVM
  instructions and launch 1,370,848 B / 8 (3 `vmrun`).
* At the 15.12.4 round the shipped profile still defaulted
  `SSE42HV_SVM_LAUNCH` and `SSE42HV_SVM_BACKEND` to 0; its shipped image was
  631,104 B (0 SVM instructions) and its launch image 697,056 B (8).  Since
  2026-12-12 `SSE42HV_SVM_BACKEND` is gone and the launch machinery is
  unconditional.
* Post-merge re-measure (2026-12-10): the branch merged into `master` at
  `7a6fd4b`.  The branch-tip evidence firmware (SHA256 `DECEE070...FA4DE854`)
  was built from `3e941c5`; swapping `hw/emu/EmulatorKAT.c` back to its
  `3e941c5` content restored 1159; restoring master's landed `adf513e`
  (`XSAVE_LEGACY_FDP`) KAT fix returned 1164.
* "Both closed" in §15.13 was dated 2026-12-10.
* The §16.5 control and baseline table used the unmodified tree `0072853`; the
  §17.4 profile control was a clean `dd06360` build with the same EDK tree.
* Appendix A provenance: branch based on `origin/master` `fda9ea2`; phase-1
  prod build at code tip `68987cb`; harness patch 0010 applied to a clean
  `8012eb41a`; phase-2 prod build at the phase-2 tip `1935d17`; phase-3 prod
  build at `d24e6db` plus the phase-3 working tree; post-merge M3 count at
  `7a6fd4b`; post-merge profile re-measure at `1debd79`.
* The KVM reference was read at `17e6e84`.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-18 | `bf7baf8` | docs: the four-cell S3 matrix is green on 8c1df88; record the two AMD-V fixes |
| 2026-12-16 | `06430c3` | docs: record the first gated WinPE S3 / AMD-V run (49913034330): 3 green / 1 red |
| 2026-12-16 | `dc623d3` | svm: map the PDPT entry for the block's 1-GiB window; gate SHUTDOWN on its exit code; promote WinPE S3 / AMD-V to a required CI cell |
| 2026-12-14 | `0b7393b` | hw/bochs: patch 0018 - the virtio-gpu 2D device (viogpudo binding + D3/S3) |
| 2026-12-12 | `3a757f0` | build: move the guest/platform/gfx modules into hw/ (source-tree step 4/4) |
| 2026-12-12 | `a4a850b` | build: move CPUID/APIC and ACPI/S3 into hw/cpuid/ and hw/s3/ (source-tree step 3/4) |
| 2026-12-12 | `81c8884` | build: move the instruction emulator into hw/emu/ (source-tree step 2/4) |
| 2026-12-12 | `2b1746e` | build: move the VT-x backend into hw/vmx/ (source-tree step 1/4) |
| 2026-12-12 | `97dac2c` | docs: the Bochs series is seventeen patches everywhere, and NVMe is proved in the model |
| 2026-12-12 | `7dfb2b1` | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-12 | `3cb679b` | docs: fix the section-sign mojibake and the CPUID-advertising comments |
| 2026-12-12 | `3f70745` | one image, both back-ends: runtime CPUID selection, refused per vendor |
| 2026-12-11 | `22876f4` | fix(svm): resume a guest HLT instead of ending the launch |
| 2026-12-11 | `bb108b4` | wip(svm): guest HLT resumable - partial work recovered after sandbox restart |
| 2026-12-10 | `fae0b36` | docs(svm): correct the intercept-word numbering and record why there is no STARTUP exit |
| 2026-12-10 | `236cebe` | svm: a real-mode VMCB at CR0.PG=0, and the INIT/SIPI AP analysis |
| 2026-12-10 | `39944cc` | docs(svm): the quoted profile SHA256s are fingerprints, not a reproducibility claim |
| 2026-12-10 | `493c08e` | docs: state the launch #UD fix, the OS-AP CPU pin, and the moved fingerprints |
| 2026-12-10 | `07d6204` | svm: pin the guest-visible CPU set to the virtualized BSP |
| 2026-12-10 | `c26b751` | docs(svm): pin the post-merge profile hashes to 1debd79 |
| 2026-12-10 | `1debd79` | docs(svm): record the post-merge 1164 fingerprint, its bisected cause and the SVM limits |
| 2026-12-10 | `3e941c5` | fix(svm/vtx): re-arm GIF on every SVM exit; fix the VT-x AP's APIC identity |
| 2026-12-09 | `6bb3ac3` | docs(svm): label the BSP-side STGI exit-count delta inferred, not measured |
| 2026-12-09 | `43c4200` | fix(svm): re-arm GIF when the AP leaves SVM, so the firmware's EBS INIT can wake it |
| 2026-12-09 | `b17abc9` | docs(svm): prove the 2-CPU gate is WaitApWakeup, not an inference |
| 2026-12-09 | `3b25964` | docs(svm): the 2-CPU AP-park gate is not SVM-only |
| 2026-12-09 | `7b8c41e` | docs(svm): record this round profile measurements |
| 2026-12-09 | `e9756df` | fix(svm): quiesce the firmware timer before the capture launch; reach M3 |
| 2026-12-09 | `261fdef` | feat(svm): give the launch a host stack, and name the next gate |
| 2026-12-09 | `1462cc4` | fix(ci): hand off to ExitBootServices from ReadyToBoot, not a timer |
| 2026-12-09 | `5d34a03` | docs(svm): commit the launcher COM1 evidence for the handoff-timer gate |
| 2026-12-09 | `fe7f23d` | docs(svm): record the svm-profiles run ID and its result |
| 2026-12-09 | `d8db01b` | docs(svm): phase 5c - 83/83, the armed launch, and the shipped-profile correction |
| 2026-12-09 | `c126c0b` | feat(svm): phase 5b - the IOPM at every CPL, the I/O exit proved, and the next blocker |
| 2026-12-09 | `8f0a242` | docs(svm): phase 5 - the MSRPM/IOPM policy, M3c evidence, and the deferred-launch checkpoint |
| 2026-12-09 | `071d015` | fix(ci,docs): usbswap idle queue, wiki republish, capabilities refresh |
| 2026-12-09 | `697926c` | docs(svm): phase 4 - CR intercepts and the CR0.PG illusion |
| 2026-12-09 | `7eea7e9` | feat(svm): backend paging hook, M3a, EVENTINJ and the length decoder |
| 2026-12-09 | `d24e6db` | docs(svm): cite the prod image built at the phase-2 tip |
| 2026-12-09 | `1935d17` | test(svm): publish the M2 evidence and fit the refusal record's 160 bytes |
| 2026-12-09 | `03df8e9` | feat(svm): per-CPU VMCB/HSAVE, exit trampoline, and M2 |
| 2026-12-08 | `a7fad5b` | docs(svm): record the prod image built at the branch code tip |
| 2026-12-08 | `68987cb` | docs(svm): correct the branch base and name the VT-x regression gap |
| 2026-12-08 | `ca5e011` | feat(svm): AMD-V backend scaffold - VMCB, fail-closed gate, first VMRUN |
