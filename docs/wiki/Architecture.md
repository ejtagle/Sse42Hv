# Architecture

This page describes how the hypervisor works, for a reader who knows x86.  It is
a summary of the design as implemented; the authoritative description, with the
reasoning for each decision, is
[`README.md` §3](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#3-what-it-does)
and §4 ("How it works").  Nothing here is a hardware result: every behaviour described below has been
exercised under Bochs 3.1 with `cpu: model=core2_penryn_t9600` (and, where
stated, the Merom or K8/K10 models), not on the target board.

## 1. The machine: VMX root and non-root, first generation

`Sse42HvDxe` is one X64 DXE driver
([`Sse42HvDxe.inf`](https://github.com/ejtagle/Sse42Hv/blob/master/Sse42HvDxe.inf),
entry point `Sse42HvDxeEntry`).  It turns VMX on at driver entry and keeps the
booting CPU in **VMX root**; the guest is the eventual OS loader and kernel in
**VMX non-root**.  The CPU generation fixes the feature set:

| Facility | Available | What the design does instead |
|---|---|---|
| EPT (second-level translation) | **no** | guest-physical is machine-physical; the host runs on an identity map |
| VPID | **no** | CR3 load/store exiting is requested, so an address-space switch is a VM exit |
| Unrestricted Guest (`CR0.PG=0` in a guest) | **no** | the `CR0.PG` illusion (§3) and a VM86 model for firmware thunks (§6) |
| APIC access virtualization / APICv | **no** | INIT/SIPI exits plus a software real-mode trampoline for AP bring-up |
| Hardware XSAVE / SSE4.2 / POPCNT | **no** | emulated instruction by instruction, see [Emulated instructions](Emulated-instructions) |
| VMX preemption timer, NMI/HLT exiting | optional | the capability gate reads the allowed-1 bits and degrades or disables the dependent diagnostic |

The exit set is deliberately small: `#UD` is the primary intercept, CPUID exits
unconditionally, and the MSR and I/O bitmaps, CR3 load/store exiting, the
CR0/CR4 guest/host masks and the INIT/SIPI exits provide the rest
([`hw/vmx/Vmx.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/vmx/Vmx.c),
[`hw/vmx/VmxExit.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/vmx/VmxExit.c)).  An
exit reason the dispatcher does not implement advances the guest RIP and counts
itself; `PcdSse42HvHaltOnUnhandledExit=TRUE` makes that fatal instead.

## 2. No EPT: guest-physical equals machine-physical

Without EPT there is no second-level translation, so **a guest-physical address
is a machine-physical address**.  While the guest runs, its own CR3 is loaded;
on every exit the CPU loads the host CR3, which is the driver's identity PML4:
a 1:1 map of the part's 36-bit physical space (64 GiB) using 2 MiB pages, RAM
write-back and the device window uncached
([`hw/vmx/VmxHost.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/vmx/VmxHost.c),
`VmxHostBuildIdentityPageTables`).  The low 4 GiB are mapped user-accessible
because a VM86 guest runs at CPL 3 and legacy PAE PDPTEs cannot carry a user
bit.

Two consequences follow, and both are load-bearing:

* the emulator can read a guest memory operand only by walking the **guest's own
  page tables in software**, with a small translation cache
  ([`hw/guest/GuestMemory.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/guest/GuestMemory.c),
  [`hw/guest/FetchCache.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/guest/FetchCache.c));
  the walker enforces the 36-bit physical width and faults like the guest's own
  page tables would;
* there is **no boundary between guest memory and hypervisor memory**.  The
  guest can read or write the hypervisor.  This is a compatibility shim for a
  trusted single-tenant guest, not a security boundary
  ([`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status),
  "Known limitations").

## 3. The `CR0.PG` illusion: shadow paging

`IA32_VMX_CR0_FIXED0` contains `PG`, and this CPU has no Unrestricted Guest, so
a VM entry with `CR0.PG=0` is rejected.  Legacy boot protocols and the Windows
boot manager's own 64-bit-to-32-bit "call unpaged code" thunk clear paging
anyway.  When the guest clears `PG`, the driver:

1. keeps real `PG=1` and switches the real CR3 to the identity PML4;
2. remembers the guest's value in `ShadowCr3`;
3. reports `PG=0`/`PAE=0` through the CR read shadows and `LME=0` through the
   EFER shadow.

The guest's later `PG=1` write commits the deferred CR3 and ends the illusion.
The CR read/write shadows are per-CPU and published into the relocated image, so
the exit path sees them ([`hw/vmx/VmxExit.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/vmx/VmxExit.c),
[`hw/vmx/Vmx.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/vmx/Vmx.c)).

## 4. One image: the early copy

UEFI loads the driver into `EfiBootServicesCode`/`EfiBootServicesData` memory.
At `ExitBootServices` the OS takes ownership of the memory map and may reuse
those pages - but the VMCS `HOST_RIP` (and the AMD-V exit path) points at code
inside that image.  The driver therefore copies itself at the **very start of
its entry point**, before any other initialization (`VmxHostRelocateSelfEarly`,
called from `Sse42HvDxeEntry`):

1. allocates a **relocated copy** of the loaded PE/COFF image as
   `EfiReservedMemoryType` below 4 GiB and byte-copies code, data and BSS into
   it.  It is deliberately *not* `EfiRuntimeServices*`: a loader's e820
   conversion reports runtime memory as usable RAM, and the OS would then hand
   the pages out and overwrite the VMX/SVM state;
2. walks the PE base-relocation directory and applies the delta to every
   absolute address in the copy;
3. tail-jumps to the copied entry point.  The CPU gate, KATs, protocol
   installs, event registration, AP bring-up, the deferred launch and every VM
   exit then run from the copy; the original image is never executed again.

```
UEFI-loaded image                                relocated copy
EfiBootServicesCode / EfiBootServicesData        EfiReservedMemoryType
  .text  .data  .bss                               the same image at a new base
  read only by the copy                            all code, data and callbacks
  freed when the OS takes the memory map           outlives ExitBootServices
```

There is no second copy and no post-copy snapshot to synchronize: a global or a
callback registered after the jump already holds the copy's address.  The few
values captured before the copy are mapped by `VmxHostGetRelocatedSymbol` /
`VmxHostCopyOf`; once the driver runs from the copy those helpers are identity
operations, as are `VmxHostSyncScalar` and the copy-sync comparison (kept for
the pre-copy window;
[`hw/vmx/VmxHost.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/vmx/VmxHost.c),
`VmxHostCheckCopySync`;
[`hw/platform/DxeMain.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/platform/DxeMain.c)).
The per-CPU VMX arena (VMXON regions, VMCSs, MSR/I/O bitmaps, host stacks,
GDT/TSS/IDT slots) and the identity page tables are allocated separately by
`VmxHostPrepare()` below 4 GiB in `EfiReservedMemoryType`; the AMD-V backend
builds its own identity map and adopts the shared copy through
`SvmHostAdoptImageCopy()`.

Library constructors run before the entry point and are the one place that
could still capture a pointer into the original image; the fixed set this
driver links was audited and stores only protocol and HOB pointers.

**Layout sensitivity (measured).**  The WinPE-arm build is a DEBUG OVMF build of
the driver, and its loaded image size has a hard effect on the WinPE VT-x cell:
every run whose `SizeOfImage` was `0x127000` failed stage 4 at the same guest
point (CPU0 XGETBV, then a broadcast NMI; no console, no marker, no ladder) and
every run whose `SizeOfImage` was `<= 0x126000` passed.  The failing layout puts
the copy at `0xBEACE000` (original image `0xBEBF5000..`); the passing layout
puts it at `0xBEAD0000` (original `0xBEBF6000..`).
The mechanism behind the boundary is still unknown (the failing and passing
guest logs are identical up to the crash); the working rule is to check the
WinPE-arm image's `SizeOfImage` after a change and bisect before calling a
crossing a regression.  See [`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md).

The exit path itself:

```
VMX non-root (guest)                            VMX root (the driver)
  #UD (vector 6)          ---- VM exit ---->    VmxAsmHostEntry
  CPUID                   ---- reason 10 --->      save guest state
  RDMSR / WRMSR           ---- 31 / 32 ----->      load host CR3 (identity PML4)
  MOV CRx                 ---- 28 ---------->      VmxExitDispatch
  IN / OUT                ---- 30 ---------->        decode, emulate, re-inject
  INIT / SIPI delivery    ---- 3 / 4 ------->        or inject the pending fault
  ...                                              VMRESUME
```

`VmxExitDispatch()` is the single dispatcher; the `#UD` handler decodes the
faulting instruction, reads the saved GPR/XMM state, emulates it and resumes.  A
memory operand is translated through `hw/guest/GuestMemory.c` (§2).  Everything in root
runs from the copy, so `ExitBootServices` cannot free it.

## 5. Launch point: driver entry (entry-time launch)

UEFI boot time is full of real-mode BIOS callbacks: CloverEFI's video/disk
thunks and DUET's CSM block driver clear `CR0.PE`, far-jump to a 16-bit stub and
issue `INT 10h`/`INT 13h`.  On a CPU without Unrestricted Guest those
transitions cannot be represented in a VMX guest, so the driver emulates the
thunk guest's modes itself (§6).  With `PcdSse42HvLaunchAtEntry=TRUE` (the
default) and `PcdSse42HvThunkNestedPm=TRUE` the BSP is launched at driver entry;
the DUET+CSM boot reaches the boot menu and `bootmgfw.efi`.  The AMD-V backend
uses the same launch point: its gate calls the SVM capture at driver entry and
`VMRUN`s there.  The AMD-V guest runs the firmware's real-mode and
protected-mode phases natively (AMD-V has no Unrestricted Guest restriction),
so the VM86/nested-PM model is the VT-x counterpart only; the shared emulator
is active from the first guest instruction.  On AMD-V the MADT CPU-set pin and
the AP invariant run at ExitBootServices, in the guest, because the ACPI
tables do not exist at driver entry.

`PcdSse42HvLaunchAtEntry=FALSE` keeps the earlier design for both back-ends:
the BSP stays in VMX root (or SVM host) through the firmware boot and is
launched when the OS loader calls `ExitBootServices`.  The standard ExitBootServices *notification* is not
sufficient: EDK2 queues it at `TPL_CALLBACK` and dispatches it only when the
TPL unwinds below that level, which does not happen on every
firmware/loader combination.  The driver instead installs a thin wrapper in the
`gBS->ExitBootServices` pointer: it runs the deferred launch first (VMX
instructions only - no allocation, no protocol call, no memory-map key change)
and then calls the firmware's own implementation.  The APs are brought up and
parked in VMX non-root at driver entry; the BSP joins them at this point.  The
wrapper is installed in both modes and is one-shot.

The edge this leaves open is named in
[`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status):
a loader that never calls `ExitBootServices` leaves a split machine - native
BSP, virtualized APs.  If a launch is *refused* after APs are already in
non-root, `Sse42HvRefuseOrFailStop` tears them down and POST-halts (0xE3) rather
than returning a split machine.

## 6. Firmware thunks: VM86 and the nested 32-bit protected-mode phases

Once the launch has happened, code that clears `CR0.PE` and expects real mode -
Clover's BIOS video/disk thunks, DUET's CSM block I/O - runs as a **VM86
guest**, with the long-mode state snapshotted at entry and restored at
completion.  Completion is the guest returning to its caller, not a `mov cr0`:
either the thunk's own epilogue restores the CR0 value it saved, or the caller
re-enables paging after an unpaged excursion.

The thunk guest is a small emulated machine that may leave VM86 for **32-bit
protected mode** and come back - SeaBIOS's USB `INT 13h` handler does exactly
that through `LIDT`/`LGDT`/`mov cr0`, and may also turn paging on there.  Every
`mov cr0` inside a thunk is classified by one pure function,
`VmxThunkCr0Action()`
([`hw/vmx/VmxExit.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/vmx/VmxExit.c)):

| Guest writes | From | Meaning |
|---|---|---|
| no thunk active | - | the caller's normal path |
| `PE=0` | VM86 | already real mode; retire |
| `PE=1`, `PG=0` | VM86 | enter the nested 32-bit PM phase (its GDT/IDT go live) |
| `PG=1`, equal to the caller's CR0 (CD/NW aside) | any | the thunk's own `Thunk16` epilogue: completion |
| `PG=1`, caller was unpaged | PM | the caller's own 32->64-bit paging commit (the §3 illusion) |
| `PG=1` from the PM phase, other CR0 | PM | the thunk's own paged 32-bit phase: leave the `PG=0` illusion, commit `ShadowCr3`/CR4.PAE; `PG=0` again re-arms it |
| `PG=1`, anything else | VM86 | **refused**: POST `0xE4` and the panic screen, never guessed at |
| `PE=0` | PM | back to VM86 (architectural re-entry rule: paragraph-aligned CS base below 1 MiB, 16-bit RIP) |

`VmxThunkNestedPmSelfTest()` pins the whole table at boot: **19 cases** - the
`VmxThunkCr0Action` transitions plus six VM86 re-entry representability cases.
A wrong answer refuses the launch.  The transitions are counted and logged, so a
board that never does this reports zero and a board that does shows the counts.

Two more pieces of the thunk return were fixed for the entry-time path: the
RFLAGS at completion are the flags the guest had at the `mov cr0` (the thunk's
`cli` -> IF=0), captured before the snapshot restore; and the window inside
EDK2's `_BackFromRealMode` where `popfq` would set IF=1 while SS/DS are still
the thunk's 16-bit selectors is kept interrupt-disabled.  A VM86 `POPF/POPFD`
under VME writes the popped IF image into VIF.

## 7. Interrupts, APs and the park VMCSs

In the default profile the guest drives the **real xAPIC MMIO page**.  When the
guest sends INIT or SIPI, the exit is taken on the **receiving** CPU (reasons 3
and 4); the driver runs that AP's real-mode startup trampoline in software until
it switches to protected mode, then launches it under VMX
([`hw/guest/Sipi.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/guest/Sipi.c),
[`hw/vmx/VmxExit.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/vmx/VmxExit.c)).  An AP
that the OS later parks with `cli; hlt` is not taken over: a per-CPU HLT-park
ownership predicate, pinned by its own six-case KAT, refuses to park an
OS-owned CPU.

For S3, each AP gets a **park slot** in one reserved page below 1 MiB, 256 bytes
per AP, containing a stub and a per-AP **park VMCS** built by the BSP
(`S3AllocateParkSlots`/`S3BuildParkVmcs`,
[`hw/s3/S3Resume.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/s3/S3Resume.c)).  The
AP is reset and woken by an 8-bit SIPI vector into the stub; the stub
`VMPTRLD`s its park VMCS and enters in the `WAIT_FOR_SIPI` activity state, so the
OS's later INIT-SIPI-SIPI is delivered as a VM exit and handled by the normal
SIPI machinery.  The park page is below 1 MiB because a SIPI vector can only
reach a page below 1 MiB, and the park VMCS must survive the OS.

In the opt-in x2APIC profile (`PcdSse42HvForceX2ApicPlatform=TRUE`) MSRs
`0x800`-`0x8FF` are trapped and forwarded to the real xAPIC, ICR writes are
intercepted, and the MADT is rewritten with type-9 records
([`hw/cpuid/Apic.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/cpuid/Apic.c),
[`hw/cpuid/MadtX2Apic.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/cpuid/MadtX2Apic.c)).
x2APIC is not the default: Windows' HAL makes interrupt remapping mandatory for
native x2APIC and this machine has no IOMMU; the measured result is a `0x5C`
bugcheck ([`Sse42HvDxe.dec`](https://github.com/ejtagle/Sse42Hv/blob/master/Sse42HvDxe.dec)).

The MADT is truncated to the CPUs the driver actually virtualized: a guest told
about a CPU it did not virtualize will try to start it natively, and the first
POPCNT on that CPU faults on bare metal.

## 8. CPUID and MSR virtualization

Every guest CPUID exits and is answered from the host's real CPUID with the
feature bits patched ([`hw/cpuid/Cpuid.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/cpuid/Cpuid.c)):
SSE4.1 (bit 19), SSE4.2 (20), POPCNT (23) and XSAVE (26) are set; OSXSAVE (27)
is derived from the guest's virtual `CR4.OSXSAVE`; VT-x (5), AES-NI (25),
PCLMULQDQ (1), MOVBE (22), RDRAND (30) and the AVX/AVX-512 bits are cleared.
The maximum basic leaf is raised to `0x0D` so the synthesised topology leaf
`0x0B` and the XSAVE state leaf `0x0D` can be read.  The extended leaves
`0x80000000`-`0x80000004` (brand string) and the real family/model pass through
unchanged - which is exactly why Windows 11 Setup still refuses the CPU; see
[Installing](Installing) and [FAQ](FAQ).

The MSR bitmap passes through the MSRs Wolfdale really has and traps the ones it
does not, which are emulated conservatively so the guest sees an honest 2008 CPU
([`hw/guest/Msr.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/guest/Msr.c)).  EFER, PAT,
APIC_BASE and the machine-check globals are shadowed rather than passed through,
and an MSR that is neither present nor explicitly emulated raises `#GP(0)` like
absent silicon.  MTRR and `IA32_PERF_*` writes reach the real MSRs; that
host-integrity exposure is documented and accepted on this CPU class
([`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status)).

## 9. ACPI and S3

The FADT is parsed at driver entry and the PM1a_CNT port is placed in the I/O
bitmap, so a sleep write traps.  **S3 has no build switch**: the driver arms it
whenever the platform can service it, and the only inputs are the platform's own
facts - a FACS, a park slot that can be re-run, a resume hook.  When the platform
cannot service S3 the driver removes `\_S3` from the DSDT/SSDTs and drops the
SLP_EN write.  When it can, it registers a PI S3 boot-script dispatch entry that
points at `S3VmxReArm` **in the relocated image**, re-enables VMX and
re-launches the boot-script executor before the wake vector, and parks the APs in
the stub described in §7.  On
firmware without the PI S3 stack it takes over the FACS wake vector instead
([`hw/s3/AcpiSleep.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/s3/AcpiSleep.c),
[`hw/s3/S3Resume.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/s3/S3Resume.c)).  The
reason is simple: an OS that resumes on bare metal executes emulated instructions
on hardware that raises `#UD` for them, so resume has to happen under VMX or not
at all.

Multi-vCPU S3 is armed like any other configuration: the resume re-parks every
AP, so the arm does not depend on the vCPU count and there is no separate PCD for
it.  Real-hardware multi-vCPU resume is still unvalidated - the 2-CPU cycle is
proved in Bochs only
([`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status)).

## 10. The KAT gates: fail closed, refuse to launch

At driver entry, before any VMXON or AP bring-up, the driver runs the emulator
KAT suite ([`hw/emu/EmulatorKAT.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/emu/EmulatorKAT.c)):
hand-written corner cases plus dense vector tables generated from Bochs oracles
([`hw/emu/EmulatorKATSse41.h`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/emu/EmulatorKATSse41.h),
[`hw/emu/EmulatorKATPcmpxstr.h`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/emu/EmulatorKATPcmpxstr.h)),
the per-encoding POPCNT table, the XSAVE/XRSTOR state model, decode and
exception-guard corners, the guest page-table walker, the APIC ICR paths, the S3
stubs, the CPU-gate decode, the MSR shadows, the thunk table (§6), the HLT-park
ownership table and the arena budget.  A failure returns from the driver entry
point, so nothing is launched; there is no "warn and continue" path for the
emulator.

Immediately before `VMLAUNCH` there is a second, narrower gate: the MADT
truncation, the copy-sync comparison (§4) and the S3-trust checks set a refusal
flag, and a refused launch is logged and painted
([`hw/platform/DxeMain.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/platform/DxeMain.c),
`Sse42HvDeferredLaunch`).  The property that matters is that there is **no path
that launches the guest on an emulator whose KAT failed**.

The KAT total is measured, not hard-coded: the harness prints its own count and
[`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md) owns
the current number and the static floor derived from the `KAT_PASS` call sites.
This wiki deliberately does not repeat it.

## 11. The AMD-V (SVM) twin: VMCB, HSAVE, and what is reused

The second backend is a **twin of the container, not of the product**.  The
instruction emulator, the KAT battery, the guest page-table walker, the
CPUID/MSR overlays, the APIC/MADT/S3 policy, the panic screen and the whole
boot/install toolchain are CPU-agnostic; they do not read a VMCS field except
through a small state adapter.  The measured split in
[`docs/SVM_DESIGN.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/SVM_DESIGN.md)
§3 is **~66,000 of 85,099 root lines (77.6%) reusable**, of which the
~29,500-line emulator+KAT block is semantically 100% reusable.

| VT-x (shipping) | SVM (in progress) | Consequence |
|---|---|---|
| VMCS via `vmread`/`vmwrite` | **VMCB**, one 4 KiB page: control area `0x000-0x3FF`, save area `0x400-0x7FF`, laid out as `STATIC_ASSERT`ed C structs in `hw/svm/Svm.h` | the 709 `VmxRead`/`VmxWrite` sites become typed loads/stores, not instructions |
| `CR4.VMXE` + `VMXON`/`VMXOFF` | `EFER.SVME` (MSR `0xC0000080` bit 12) + `VM_CR.SVMDIS` (MSR `0xC0010114` bit 4) | enable is one MSR pair; firmware can veto with `SVMDIS`, and the gate names that refusal |
| `VMLAUNCH`/`VMRESUME` | **`VMRUN`** (VMCB physical address in RAX) | no launch-vs-resume state; a bad VMCB becomes `VMEXIT_INVALID` |
| VMCS host fields + exit MSR lists | **HSAVE page** named by `VM_HSAVE_PA` (`0xC0010117`), written by `VMRUN` and reloaded by `#VMEXIT` | `VmxHostPrepare`/relocation survives; the host block is hardware-written |
| exit reason (VMCS read-only) | **`EXITCODE`** at VMCB `0x070`: CPUID `0x72`, HLT `0x78`, `#UD` `0x46`, I/O `0x7B`, NPF `0x400` | the dispatcher is rewritten, not translated |
| MSR/I/O bitmaps | **MSRPM** (8 KiB, two bits per MSR) and **IOPM** (8 KiB) | the policy survives; the encoders do not |
| EPT | **NPT** (K10 only; absent on K8 rev F) | K8 keeps the shadow-paging architecture unchanged; NPT is not a dependency |
| VPID | **ASID** (0 is the host) | allocate a nonzero ASID per vCPU; no VPID capability MSR |
| VM-exit instruction length (`VMCS_RO_EXIT_INSTR_LENGTH`) | **no NRIP and no decode assists on K8/K10** | a new instruction-length decoder in the dispatch path - the largest new C surface |

Two architectural differences help: SVM runs real mode and `CR0.PG=0` natively,
so the SIPI interpreter and the VM86 thunk are not architecturally required for
this backend (they stay until the SVM equivalents are proven), and `EFER.SVME`
switches automatically on entry/exit, so the VT-x MSR load-list machinery
disappears.

**Status.**  Phases 1-5b and the OS-AP round are merged (minimal `VMRUN`, M2
POPCNT/CRC32 on 1 and 2 CPUs, M3a paging, `EVENTINJ`, the 100/100 length decoder,
M3b CR intercepts and the `CR0.PG` illusion, the MSR/I/O permission maps, the
deferred launch and the CPU-set pin).  The launch reaches the M3 payload marker
on 1 CPU (`launch exits=809 = 9/796/4`) and 2 CPUs (`=1171 = 20/1142/9`; the
pre-pin tree reproduced 810/1164 on the same rig, so the counts moved, all of it
I/O - the added pre-`VMRUN` work shifts boot timing, §16.5.1 of the design;
`MpInitChangeApLoopCallback() done!` holds), and the VT-x 2-CPU control arm
completes too (`why=ebs total=155`, marker).  **The launch VMCB intercepts
`#UD` (`BIT6`)**, so the M2 emulation path applies to the OS-facing guest: a
`POPCNT` is emulated rather than taking the firmware's X64 `#UD` dump, and the
guest-side proof shows `enabled=1 of 2` MADT entries, `CPUID.1H:ECX[20]=0`,
`popcnt=13`, `crc32c=0x92A950E4` and `AP proof PASS`.
`guest_visible_cpus <= virtualized_cpus` is the invariant: the launch
advertises exactly the CPUs it pre-staged (the BSP and every parked AP) and
refuses if it cannot prove it.  The OS's own INIT-SIPI-SIPI starts each parked
AP as a `VMRUN` guest at the OS's vector; the required `boot-linux-amd` arm
measures 2 CPUs online.  It is **Bochs-only and runtime-selected**: one image
carries both back-ends and the CPU gate installs SVM on a usable AMD-V part.
In Bochs the required `boot-linux-amd` / `boot-linux-amd-s3` arms boot Linux
6.10.14 to `/init` with 2 CPUs and complete the full S3 cycle, and the WinPE S3
/ AMD-V cell is required; no AMD board has run it.  A fourth suspend/resume
cycle, NMI/SMI delivery beyond the measured timer path, the VT-x LAPIC-base
assumption and any board result remain unproven.  The full parity list is §13.7
of the design document.

## 12. The panic screen

Every fatal route paints an 80x25 text screen into the VGA text buffer at
`0xB8000` with the failing path, POST code, CPU, VMCS/shadow RIP,
CR0/CR3/CR4/EFER, the last exit reasons and the last boot milestone, then
freezes; the paint is always compiled in and enabled, and the platform reset is
gated by `PcdSse42HvPanicReset` (FALSE), so a fault leaves the evidence on
screen.  After `ExitBootServices` the guest has usually selected a graphics
mode, so the same screen is blitted into the linear framebuffer with the
embedded 8x16 font ([`hw/gfx/Sse42HvGfxPanic.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/gfx/Sse42HvGfxPanic.c)).
The mode is discovered from VBE at panic time, the GOP mode cached at entry and
`ReadyToBoot`, then the VBE mode observed at entry, and finally a
PCD-gated probe that is off by default; if none works, the text screen and the
POST toggle remain.  The target board has no serial port, so a photograph of the
screen is the only evidence a failure there can produce.  A worked example with
a captured screen is in
[Booting under the hypervisor](Booting-under-the-hypervisor).

---

*Sources:* [`README.md` §3-§4](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#3-what-it-does),
[`hw/vmx/Vmx.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/vmx/Vmx.c),
[`hw/vmx/VmxHost.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/vmx/VmxHost.c),
[`hw/vmx/VmxExit.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/vmx/VmxExit.c),
[`hw/vmx/VmxExitAsm.S`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/vmx/VmxExitAsm.S),
[`hw/platform/DxeMain.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/platform/DxeMain.c),
[`hw/cpuid/Cpuid.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/cpuid/Cpuid.c),
[`hw/guest/Msr.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/guest/Msr.c),
[`hw/s3/S3Resume.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/s3/S3Resume.c),
[`hw/emu/EmulatorKAT.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/emu/EmulatorKAT.c),
[`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md).

*Sse42Hv wiki: [Home](Home) | [Booting under the hypervisor](Booting-under-the-hypervisor) | [Architecture](Architecture) | [Emulated instructions](Emulated-instructions) | [Boot chain](Boot-chain) | [Installing](Installing) | [Tools](Tools) | [Verification](Verification) | [Limitations](Limitations) | [FAQ](FAQ)*

## Document history

Notes moved from the body:

* Layout sensitivity was first bisected on 2026-12-17: a CR-exit trace in SVM-only code pushed the image over the boundary and broke the VT-x cell; deleting the trace restored it (`edc9179` -> `979a95f`).
* The old model mistook SeaBIOS's `PE=1/PG=0` write for the thunk returning.
* Both legacy S3 PCDs were deleted on 2026-12-12.
* Before the launch VMCB intercepted `#UD` (`BIT6`), a `POPCNT` took the firmware's X64 `#UD` dump, and M3 demonstrated the launch; it did not demonstrate emulation on the launched CPU.

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | svm/unflag-always-on | Always-on switches removed: SSE42HV_SHADOW_PAGING, SSE42HV_SIPI_VM86, SSE42HV_SIPI_SENDER_LAUNCH and SSE42HV_VM86_REALMODE_THUNKS are gone (the paths are unconditional); PcdSse42HvS3WakeChain, PcdSse42HvPanicScreen and PcdSse42HvPanicGfx are gone (their features are always compiled in and enabled). |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-18 | bf7baf8 | docs: the four-cell S3 matrix is green on 8c1df88; record the two AMD-V fixes |
| 2026-12-12 | 3a757f0 | build: move the guest/platform/gfx modules into hw/ (source-tree step 4/4) |
| 2026-12-12 | a4a850b | build: move CPUID/APIC and ACPI/S3 into hw/cpuid/ and hw/s3/ (source-tree step 3/4) |
| 2026-12-12 | 81c8884 | build: move the instruction emulator into hw/emu/ (source-tree step 2/4) |
| 2026-12-12 | 2b1746e | build: move the VT-x backend into hw/vmx/ (source-tree step 1/4) |
| 2026-12-12 | 7dfb2b1 | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-12 | 3f70745 | one image, both back-ends: runtime CPUID selection, refused per vendor |
| 2026-12-10 | 493c08e | docs: state the launch #UD fix, the OS-AP CPU pin, and the moved fingerprints |
| 2026-12-10 | 1debd79 | docs(svm): record the post-merge 1164 fingerprint, its bisected cause and the SVM limits |
| 2026-12-09 | 071d015 | fix(ci,docs): usbswap idle queue, wiki republish, capabilities refresh |
| 2026-12-07 | a35e401 | docs(wiki): the guided tour - Home, architecture, instructions, boot chain |
