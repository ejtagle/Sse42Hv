# AMD-V (SVM): the second backend

Status: **branch started, scaffold landed, and the minimal VMRUN test runs
in Bochs on both a K8-class (no NPT) and a K10-class model. No OS has booted
on it yet, and it has not run on real hardware.**
Branch `feat/svm-amd-v`, based on `origin/master` `fda9ea2` (2026-12-08,
which already carries the DUET BlockIo revert `f5eec94`).  The remote advanced
to `7c97e52` (one unrelated `docs(bios)` commit) while this branch was being
written; the branch deliberately stays on the earlier tip it was cut from.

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

⚠️ On K8/K10, `EFER.SVME` **must be 1 in the VMCB guest state** or VMRUN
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
| **VMCS** via `vmread`/`vmwrite`, field IDs, revision ID | **VMCB**: one 4 KiB page, control area `0x000-0x3FF`, save area `0x400-0x7FF` | Every field access becomes a typed load/store. The 709 `VmxRead`/`VmxWrite` call sites in `VmxExit.c` need a field-mapped twin, but that twin is *cheaper*: no instruction, no VMfailValid, no capability MSR. A packed C structure with `STATIC_ASSERT`s (as in `hw/svm/Svm.h`) is the whole accessor layer. |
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
| SIPI exit (reason 4), `WAIT_FOR_SIPI` activity state | **no SIPI intercept**; INIT intercept only; real-mode guests run natively | The VT-x `Sipi.c` interpreter exists because a UG-less VMX guest cannot run real mode. SVM can. The interpreter can eventually be deleted for the SVM backend, but the AP parking protocol must be redesigned around INIT + host-side launch instead of a "wait for SIPI" guest state. Do not port `Sipi.c` line by line. |
| VM86 thunk | native VM86/compatibility-mode guest | Same argument as SIPI: the thunk was a VT-x limitation. Available simplification, not required for the first launch. |
| VMCS MSR store/load lists | VMCB fields / `VMLOAD`/`VMSAVE` | The `MSRExitStore/Load/EntryLoad` arrays disappear; EFER is automatic, FS/GS/KernelGS are `VMLOAD`/`VMSAVE` or VMCB fields. |

### 2.3 The VMCB layout this repository now pins

`hw/svm/Svm.h` defines the control area and save area as packed C structures
and asserts **every offset the driver uses**:

| field | offset | note |
|---|---|---|
| intercept CR read/write | `0x000` / `0x002` | 16 bits each |
| exception intercept | `0x008` | 32 bits, one bit per vector |
| instruction intercept | `0x00C` | 64 bits: vector 1 in bits 0-31, vector 2 in 32-63 |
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
| Instruction emulator (SSE4.1, SSE4.2, POPCNT, CRC32, XSAVE, crypto) | `Emulator.c` 3,094 + `EmulatorSse41.h` 880 + `EmulatorSse41Fp.h` 1,151 + `EmulatorPcmpxstr.h` 291 | Operates on `GUEST_CPU_STATE` (spilled GPR/XMM) and a `GUEST_PAGING_STATE`; it never reads a VMCS field directly except through the state adapter below. |
| KAT battery and its tables | `EmulatorKAT.c` 8,203 + `EmulatorKATSse41.h` 7,369 + `EmulatorKATPcmpxstr.h` 4,227 + `EmulatorKATPopcnt.h` 251 + `EmulatorKAT.h` 256 | Same values, same instruction streams, same pass/fail labels. A KAT is a property of the emulator, not of the container. |
| Guest memory walker | `GuestMemory.c` 750, `GuestMemory.h` 147 | Takes CR0/CR3/CR4/EFER/CPL as a value structure. No VMX dependency (verified: zero `VmxRead` calls). |
| CPUID / MSR overlays | `Cpuid.c` 983 (1 VMCS access), `Msr.c` 2,517 (33 accesses, mostly policy) | The overlay logic (what the guest sees) is CPU-agnostic; the small state-fetch prologue is the adapter. |
| APIC, MADT, x2APIC, ACPI sleep | `Apic.c` 1,476, `MadtX2Apic.c` 1,608, `AcpiSleep.c` 2,031 | The guest sees an emulated interrupt controller regardless of the host VM extension; AVIC is absent on K8/K10, so the same emulation is the only option. |
| Graphics, panic, fonts, refusal record | `Sse42HvGfx*`, `Sse42HvPanic*`, `Sse42HvRefusal*` | Nothing here knows what a VMCS is. |
| Boot chain and product shell | DUET/Clover blobs, `hw/release/bootmenu`, install tooling, CI harness, SPI reader | 100% reusable; it boots whatever firmware/EFI image the driver produces. |
| Bochs harness | remote debugger, VGA capture, `usbswap`, ICH7 SPI, Merom model | Vendor-neutral capabilities. The SVM model needs a build switch, not a new harness. |

**The emulator is 100% reusable semantically, but not literally
"zero edits":** `Emulator.c` contains **23 `VmxRead` call sites in six
functions**. They are all state fetches (guest CR0/CR3/CR4/EFER/CPL, CS
base/attributes, XMM-guard CR0/CR4), not VMX semantics. Replacing them with
VMCB loads (or with the `gVmxContext[Cpu]` shadows the code already falls
back to) is a one-day mechanical change; every instruction implementation
and every KAT row stays untouched. `Msr.c`'s 33 sites are the same shape.
The product survives; the state adapter does not.

### 3.2 What is VMX-shaped and must be twinned

| file(s) | lines | VMX-specific estimate | why |
|---|---|---|---|
| `Vmx.c`, `Vmx.h`, `VmxExitAsm.S`, `VmxAsm_sysv.S`, `VmxBench.c/h` | 5,849 | **100%** | VMXON, VMCS setup, VMX intrinsics, the exit trampoline, VMX benchmarking. |
| `VmxExit.c` | 15,834 | ~40% (6,334) | The exit-reason dispatch and the VMCS accessors are VMX; the guest-facing policy (CPUID/MSR/IO/exception/`#UD` handling, shadow-paging state machine, instruction-length bookkeeping) is reusable C. The 709 `VmxRead`/`VmxWrite` sites are the mechanical part. |
| `VmxHost.c` | 1,863 | ~15% (279) | PE relocation, identity page tables, GDT/TSS/IDT, the arena, VA->PA, guest physical access. The VMX-specific part is the VMCS host block; the rest is exactly what the HSAVE page needs. |
| `Sipi.c` | 5,944 | ~50% (2,972) | The real-mode interpreter is motivated by VT-x; the launch glue is VMX. The SVM target can run real mode natively, so the interpreter is a candidate for deletion, not porting. |
| `S3Resume.c` | 3,867 | ~70% (2,707) | The S3 script executes VMXON/VMPTRLD/VMLAUNCH byte sequences; the SVM stub is a different instruction stream. The surrounding S3 plumbing is reusable. |
| `DxeMain.c` | 4,977 | ~10% (498) | Deferred launch, AP sweep, protocol install are reusable; the CPU gate and the launch call are vendor-specific. |
| `Msr.c` | 2,517 | ~10% (252) | Mostly MSR policy; the VMCS-shadow bits are VMX. |
| `Emulator.c` | 3,094 | ~5% (155) | The 23 state-fetch sites and the XMM guards. |

Measured root C/H/S total: **85,099 lines**. Estimated VMX-specific:
**~19,000 lines (22.4%)**; reusable: **~66,000 (77.6%)**. The per-file split
is a judgement, not a measurement - the 5,849 fully-VMX lines are measured.
The largest single block, the ~29,500-line emulator + KAT product, is
semantically 100% reusable.

### 3.3 The honest part

Line count is the wrong denominator for the effort. The VT-x path's cost was
not in writing 85k lines; it was in the **exit trampoline and the first
launch**, where a register leak, a wrong field, or a stale host state is a
silent triple fault. That is why the history is:

* 166 commits touching `VmxExit.c`, 62 touching `Vmx.c`, 38 touching
  `VmxHost.c`, over 16 calendar days (2026-11-23 to 2026-12-08);
* `v0.22.7` to `v0.25.10` are still fixing entry-state, trampoline and
  host-state defects after the first VMLAUNCH worked.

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
   MSR, I/O, CR, DR, exceptions, HLT, NPF) are ports of `VmxExit.c` with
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
| `SvmSupportUsable` | hardware usable, no backend in this build | **"CPU gate: AMD-V not implemented"** |

`SSE42HV_SVM_BACKEND` is 0 in `hw/svm/SvmBuildFlags.h`; until a real backend
exists the gate therefore refuses on a usable K8/K10 with the named
"not implemented" record instead of falling through to the Intel path or
installing nothing silently. `SSE42HV_SVM_LAUNCH` is a separate switch for the
bring-up build (see §7).

New refusal stages `Sse42HvRefusalStageSvmProbe` and
`Sse42HvRefusalStageSvmLaunch` were appended to the existing enum so the boot
menu's `D` screen can name the AMD failure without reinterpreting an Intel
one.

**Intel path:** untouched. The AMD branch is inserted before the Intel vendor
check; no Intel code, message or control flow was changed except the shared
"unknown vendor" sentence. The release image built from this branch contains
**no SVM instruction at all**: `SSE42HV_SVM_LAUNCH` is 0 by default, the
assembly bodies are `#if`'d on it, and the ISA guard reports 0 disallowed
instructions on the prod image (see §8 evidence).

---

## 6. The scaffold: VMCB, wrappers, minimal VMRUN

### 6.1 Files

| file | contents |
|---|---|
| `hw/svm/Svm.h` | VMCB packed structures, 76 `STATIC_ASSERT`s pinning every used offset and the three structure sizes, intercept bits, `EXITCODE` values, segment attributes, `SVM_HOST_INFO`, verdict enum, `SvmEnable`/`SvmDisable` and launch-test declarations |
| `hw/svm/Svm.c` | `SvmProbeHost`, `SvmClassifyHost`, `SvmVerdictName`, `SvmCpuClassName`, `SvmEnable`, `SvmDisable`, and `SvmRunMinimalLaunchTest` behind `SSE42HV_SVM_LAUNCH` |
| `hw/svm/SvmAsm_sysv.S` | SysV wrappers: `VMRUN`, `VMMCALL`, `VMLOAD`, `VMSAVE`, `STGI`, `CLGI` |
| `hw/svm/SvmAsm_ms.S` | the Microsoft x64 twin; exactly one emits symbols per build, selected by `VmxAsmAbi.h` |
| `hw/svm/SvmBuildFlags.h` | the committed build policy (`LAUNCH` 0, `BACKEND` 0) |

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

Why `VMRUN` is in the intercept set: Bochs 3.1's `VMRUN` refuses to enter a
VMCB whose VMRUN-intercept bit is clear (`cpu/svm.cc`, "VMRUN: VMRUN intercept
bit is not set!"). The APM only uses that bit once a *guest* executes VMRUN.
Setting it is harmless on real hardware for this guest (which never executes
VMRUN) and makes the same test binary work in Bochs. This is a harness
deviation, recorded in §7.

### 6.4 What will go wrong on real hardware (and why the scaffold is honest)

* **HSAVE state.** On real hardware VMRUN writes the host state to the HSAVE
  page; if `VM_HSAVE_PA` is wrong or the page is freed, the first exit lands
  in garbage. The test allocates and programs it, and restores EFER, but it
  does not yet prove the host-state round trip beyond `EXITCODE`/`RIP`.
* **VMCB validity.** A real K8 validates more guest state than Bochs (TR/LDTR
  attributes, segment bases, reserved CR bits). The scaffold gives valid-looking
  values, but only silicon will tell whether "valid-looking" is enough.
* **No instruction-length decode.** The test hard-codes `RIP += 2` for CPUID.
  The real backend must decode every intercepted instruction; that is the next
  large piece of C.
* **No GPR/XMM swap.** Deliberate, as above.
* **No shadow paging.** A real guest that enables paging and runs an OS is not
  this test.

---

## 7. The Bochs question

### 7.1 What the pinned Bochs actually implements

The harness is a locally patched **Bochs 3.1.devel**, upstream commit
`8012eb41ac32fbab381307a0f2debe75a59902d9`, patched by the nine-patch series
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

1. **VMRUN intercept required.** `SvmEnterLoadCheckControls` rejects a VMCB
   whose VMRUN-intercept bit is clear. The APM only defines that bit for a
   guest that executes VMRUN. The scaffold sets it.
2. **IOPM/MSRPM base always validated.** Even with no I/O or MSR intercept
   enabled, Bochs requires both base addresses to be valid and page-aligned.
   The scaffold allocates both (and zeroes them).
3. **HSAVE page is not written.** Bochs stores host state in an internal
   `SVM_HOST_STATE`; `VM_HSAVE_PA` is recorded by WRMSR but the page is never
   written or read. The scaffold programs the MSR anyway because real
   hardware requires it. A Bochs test cannot catch a wrong HSAVE address.
4. **`VM_CR.SVMDIS` is not enforced.** The MSR and its bits exist, but VMRUN
   checks only `EFER.SVME`; a firmware-disabled SVM is not modelled. The
   gate's "AMD-V disabled by firmware" refusal therefore needs a harness
   patch (or real hardware) to exercise.
5. **No SVM debugger commands** beyond the existing `BX_DEBUG`/`BX_ERROR`
   logging; the remote channel still works (it is guest-memory/VGA/keyboard
   oriented).

### 7.4 The harness patch a real SVM arm needs

A `0010-svm-amd-model.patch` in the same style as the existing nine:

1. **Build switch.** A dedicated `config-svm.h` (or `BX_SUPPORT_SVM 1` in a
   second configuration) and a build/CI artifact; the default config stays
   `BX_SUPPORT_SVM 0` so the existing VMX evidence is unchanged. `configure
   --enable-svm` already exists for the POSIX build.
2. **Drop the VMRUN-intercept requirement** (or apply it only when
   `in_svm_guest`), matching the APM.
3. **Model `VM_HSAVE_PA`**: write host state to the HSAVE page on VMRUN and
   reload from it on `#VMEXIT`; at minimum, reject an unprogrammed or
   unaligned HSAVE address like hardware does.
4. **Model `VM_CR.SVMDIS`**: when set, ignore `EFER.SVME` writes / `#UD` on
   VMRUN, so the gate's refusal path is testable.
5. **Add a K8 rev F model** (`athlon64_x2_windsor` or similar): family `0xF`,
   model `0x4B`, SVM, **no** NPT/NRIP/decode assist/LBR, NASID 0x40; and keep
   a K10 rev C model with NPT. The existing `turion64_tyler` remains the
   rev G/close-enough model.
6. **Optional**: an `BX_SVM_LOG` diagnostic that dumps the VMCB control area
   on `VMEXIT_INVALID`, which is the SVM equivalent of the VT-x
   "VM-entry failure" dump the project already relies on.

The nine-patch precedent matters: every one of these is the same kind of
change the project already makes to Bochs (remote debugger, S3, Merom model,
`usbswap`, framebuffer, SPI). The series is the proven way to extend the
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
| Dispatch (EXITCODE table, CPUID/MSR/IO/CR/DR/exception/HLT/NPF, event injection) | 6-9 | ports `VmxExit.c` policy, rewrites the accessors, adds the instruction-length decoder |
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

1. **Boot the scaffold under the SVM-enabled Bochs** (Turion/K8 model) with an
   OVMF that embeds the `-SvmLaunch` driver. Acceptance: the COM2 line
   `SVM launch test: PASS - VMRUN #1 EXITCODE=0x72 ... VMRUN #2
   EXITCODE=0x78`. If this fails, fix the VMCB/guest state against Bochs's
   validations and record the failure modes; do not proceed to M2 on a
   partial pass.
2. **Patch the harness** (`0010`): drop the VMRUN-intercept requirement,
   model the HSAVE page and `VM_CR.SVMDIS`, add a K8 rev F model. Re-run M1.
3. **Exit trampoline + per-CPU state**: full GPR/XMM swap, relocated HSAVE
   `RIP`, one VMCB/HSAVE per CPU, host-state round-trip test. M2: a guest
   `POPCNT` (or `CRC32`) takes `#UD` (`EXITCODE 0x46`), the existing
   `EmulatorEmulate` handles it, `VMRUN` resumes, and the guest observes the
   architectural result. This is the first proof that the *product* runs on
   the new backend.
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

## Appendix A: evidence collected in this round

| item | result |
|---|---|
| Branch | `feat/svm-amd-v`, based on `origin/master` `fda9ea2` |
| Prod build | `out/svm-prod-tip/Sse42HvDxe_prod.efi`, 628,192 bytes, SHA256 `FA3294CC...EC5E3B`, 0 warnings, 57.6 s, built at code tip `68987cb` (later commits on the branch are docs-only) |
| ISA guard (prod) | 79,733 instructions, 0 disallowed, 13 reviewed guest probes; "every instruction is inside the Wolfdale baseline" |
| SVM instructions in prod image | none (`vmrun`/`vmmcall`/`vmload`/`vmsave`/`stgi`/`clgi` absent from the disassembly) |
| Launch build | `out/svm-launch2/` (`-SvmLaunch`), 630,560 bytes, SHA256 `A3EBF949...13DF157`, 0 warnings, 57 s; all six SVM instructions present (`vmrun`, `vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi`) |
| OVMF arm | `out/svm-rig/OVMF-ci-launcher.fd`, 4,194,304 bytes, SHA256 `C8990E63...D725E0`, CI launcher + the `-SvmLaunch` driver embedded |
| Bochs SVM build | scratch tree `tmp/svm-bochs`, `BX_SUPPORT_SVM 1`, `bochs.exe` built (MSVC v143, Release x64) |
| VMRUN observed | **yes, twice**: K8 (`turion64_tyler`, NPT=0) and K10 (`phenom_8650_toliman`, NPT=1) models, `EXITCODE 0x72` then `0x78`, guest `RAX=0x80000001`, RIP `0x3EDF4005` then `0x3EDF4007`; see `docs/logs/svm-k8-launch-com2.txt` and §7.5 |
| VT-x regression | **not re-run locally in this round.** The branch is additive (one vendor branch before the Intel gate; no Intel handler changed) and the prod build + ISA guard are green, but the local OVMF rebuild for the Intel arm stalled inside EDK2's `Trim` step and was abandoned rather than left half-built. The existing CI arms (`rig.yml` launcher/Linux arms) remain the authoritative gate for "VT-x still green". |

## Appendix B: references

* AMD64 Architecture Programmer's Manual, Volume 2: System Programming,
  chapter 15 (SVM) and Appendix B (VMCB layout).
* AMD64 APM Volume 3, Appendix C (`EXITCODE` values).
* QEMU `target/i386/svm.h` for the same offsets and exit codes, used as a
  cross-check: <https://raw.githubusercontent.com/qemu/qemu/master/target/i386/svm.h>.
* KVM unit test for nested SVM `EFER.SVME` on VMRUN:
  <https://kernel.googlesource.com/pub/scm/virt/kvm/kvm-unit-tests/+/refs/heads/svm%5e%21>.
* `hw/bochs/README.md` for the pinned Bochs baseline and the nine-patch
  series.
* `docs/ISA_BASELINE.md` for the root-code ISA contract (AMD targets are
  covered in the new AMD section).
