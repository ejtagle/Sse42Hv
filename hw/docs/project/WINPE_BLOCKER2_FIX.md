# WinPE 25H2 blocker 2: the deferred-CR3 / PG=0 illusion path was engaged wrongly (fix `cf7a3da`)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-11-30 (round 2).  Repo `work/Sse42HvDxe`, fix commit **`cf7a3da`** on top of
`34a160a`.  Rig: OVMF (private `bochstest/OVMFW.fd`, sha256 `231C9D41…`) + Bochs 3.1 VMX=2,
2x core2_penryn_t9600, 3072 MB, guest console COM1, driver DEBUG on COM2.
WinPE ISO sha256 `F4803EC3…` (unchanged), FAT32 image `winpe_usb2.img` sha256 `C9C28782…`.

## 1. Was the deferred-CR3 path wrongly engaged?  YES — and here is the trace

The path exists for the Linux AP trampoline / Clover BIOS thunks, but the Windows 11
25H2 **boot manager has a 64→32-bit mode-switch thunk too**, and it is on the WinPE boot
path.  Instrumentation (`VmxTraceModeEvent`, always printed, bounded) shows the sequence
on the BSP at the end of the WIM load (`bochstest/com2_w_b2a.out`, run b2a, 246.5 s):

```
MODE CR3w cpu0 rip=0x1025D6B6 ... cr3=0x1AB000 efer=0x500 a=0x1AB000 b=0xBFC01000
MODE EFER cpu0 rip=0x5859F3 ... efer=0xD00 a=0xD00 b=0x500 c=0xD00      ; EFER.NXE := 1
MODE CR0w cpu0 rip=0x6D0F93 ... efer=0xD00 a=0x10033 b=0x80010033        ; mov cr0, PG=0
MODE SPon cpu0 rip=0x6D0F93 ... sh0=0x10033 cr3=0xBFAFD000 sh3=0x1AB000 sp=1
LMA set while shadow paging was on: deferred CR3=0x1AB000 committed, PG=0 illusion ended
MODE LMAc cpu0 rip=0x6D0F93 ... sp=0
MODE EFER cpu0 rip=0x6D0FA3 ... efer=0x800 a=0x800 b=0x900 c=0x800
*** GUEST TRIPLE FAULT *** rip=0x6D0FA5 ... cr0=0x80010033 cr3=0x1AB000
  VMCS rip=0x6D0FA5 cs=20 ar=C09B base=0x0 sh0=0x80010033 sp=0
  faulting insn @0x6D0FA5: unreadable          <- 0x6D0FA5 is not mapped by CR3=0x1AB000
  phys @0x6D0FA5: 58 FF D0 58 B9 80 00 00 C0 0F 32 0F BA E8 08 0F
```

The faulting RIP is **inside the thunk** and the thunk's own memory dump
(`VmxDiagDumpPhys(0x6D0F80)`) decodes as the classic "call 32-bit code with paging
off" helper:

```
6D0F88: 50 52 51              push rax/rdx/rcx
6D0F8B: 0F 20 C0              mov rax, cr0
6D0F8E: 25 FF FF FF 7F        and eax, 0x7FFFFFFF
6D0F93: 0F 22 C0              mov cr0, rax        <- CR0.PG := 0
6D0F98: B9 80 00 00 C0        mov ecx, 0xC0000080
6D0F9D: 0F 32                 rdmsr
6D0F9F: 0F BA F0 08           btr eax, 8          ; EFER.LME := 0  (leave long mode)
6D0FA3: 0F 30                 wrmsr
6D0FA5: 58                    pop rax             ; <- the 32-bit function pointer
6D0FA6: FF D0                 call rax            ; call it unpaged, LME=0
6D0FA8: 58                    pop rax
6D0FA9: B9 80 00 00 C0        mov ecx, 0xC0000080
6D0FAE: 0F 32                 rdmsr
6D0FB0: 0F BA E8 08           bts eax, 8          ; EFER.LME := 1  (re-enter long mode)
6D0FB4: 0F 30                 wrmsr
6D0FB6: 0F 20 C0              mov rax, cr0
6D0FB9: 0D 00 00 00 80        or eax, 0x80000000
6D0FBE: 0F 22 C0              mov cr0, rax        ; PG := 1 -> long mode again
6D0FC1: EB 00                 jmp $+2
6D0FC3: 58 FF E0              pop rax; jmp rax    ; return to the 64-bit caller
```

(That the guest really writes `EFER = 0x800` at 0x6D0FA3 — LME cleared — is what the
instrumented WRMSR reports: `a=0x800 b=0x900`.)

### Root cause (two defects, both in the illusion's bookkeeping)

**(a) LMA was derived from the real CR0, not from the guest's view.**
`VmxSyncGuestLma` used `VMCS_GUEST_CR0`, whose `PG` is forced to 1 while the illusion is
armed.  So the guest's `mov cr0` that cleared PG left `LMA=1`, and the *same* exit also
ran the "deferred CR3 commit" block: CR3 became bootmgfw's long-mode PML4 `0x1AB000`
and the CR0 read shadow was rewritten to PG=1.  The illusion ended before a single
instruction of the guest's unpaged code ran, and the guest resumed in **32-bit PAE with
a PML4 in CR3** — so RIP `0x6D0FA5` is unmapped, the #PF cannot be delivered (bootmgfw's
IDT is its own), and the CPU triple-faults.

**(b) The VM-entry EFER MSR-load value was illegal while the illusion was armed.**
With (a) fixed, the guest kept running, but the very next entry died with
`VM-entry failure: basic=34 (MsrLoading) instr_error=0xC RIP=0x6D0F96`: loading
`IA32_EFER` with `LME=1` while the forced real `CR0.PG=1` is the architectural
"attempt to change LME while paging is enabled".  While the illusion is armed the
hardware must load `LME=LMA=0`; the guest keeps its own LME in the shadow (its RDMSR
still sees it).

### Fix (`cf7a3da`)

* `VmxSyncGuestLma`: derive LMA from the **guest-visible** `CR0.PG`
  (`Cr0View = Cr0 & ~CR0_PG` when `ShadowPaging`).  The commit-at-LMA hack is deleted:
  the architectural commit point is the guest's `CR0.PG=1` write, which **always traps**
  because the processor compares the written value with the CR0 **read shadow**
  (SDM Vol. 3C 25.6.2; Bochs `cpu/vmexit.cc` `VMexit_CR0_Write`:
  `(cr0_mask & read_shadow) != (cr0_mask & val)`), and the shadow reports PG=0.
  `HandleCrAccess`' shadow-paging-OFF branch installs `ShadowCr3` there and the
  following `VmxSyncGuestLma` derives LMA=1.
* New `VmxRefreshEferMsrList()` computes the loadable EFER (`LME|LMA` cleared while
  `ShadowPaging`); called from `VmxSetGuestEfer`, `VmxEnableEferMsrLists`, every
  `ShadowPaging` flip (CR0 path, SIPI/VM86 leave, S3 wake forward) and once per VM entry
  as a safety net.
* Diagnostics (bounded, `DEBUG_ERROR`, because the firmware debug mask `0x80400040`
  filters `DEBUG_WARN` — which is *why* the illusion being ARMED was invisible in the
  earlier WinPE logs): `VmxTraceModeEvent` per-CPU ring (dumped on a triple fault), the
  full triplet on every CR0/CR3/EFER mode transition, and a much richer triple-fault
  dump (VMCS RIP vs software shadow, CS sel/AR/base, CS.L/D, CR0 read shadow,
  paging-independent physical bytes).  A single-step tracer (#DB + RFLAGS.TF) and
  in-illusion #GP interception are compiled out (`SSE42HV_STEP_TRACE`,
  `SSE42HV_ILLUSION_GP_TRACE` = 0) but were what decoded the thunk.

## 2. How far WinPE gets now

Same rig, same ISO/image, production PCDs, one boot, 285 s (`bochstest/wpe_b2s.meta.txt`):

* **no triple fault, no VM-entry failure, no platform reset** — the machine no longer
  reboots into the firmware a second time (old run `com1` 198,688 B with two boots and a
  second KAT run; new run `com1` 99,847 B, one boot, `Bochs` log has no `resetting`);
* the guest executes the 32-bit thunk **instruction by instruction** and returns to its
  unpaged 32-bit code (single-step trace in run b2f/b2g: `0x6D0F98 → 0x6D0F9D → 0x6D0FA3
  → 0x6D0FA6 → 0x0 …`);
* the guest's screen never leaves the firmware splash (framebuffer dumps at 3/34/38/66/72 s
  are byte-identical), so there is **no Windows-side screen evidence** of a new stage:
  bootmgfw does not draw its UI on this rig and there is no bugcheck text.

Claimed, and nothing more: **the triple fault is gone; the guest now runs a real Windows
mode-switch thunk to completion and faults on the next thing.**  winload.efi was not
reached and no kernel output exists.

## 3. The next blocker (measured)

The thunk's `pop rax; call rax` pops the function pointer from the guest's own stack and
gets **0**; the guest jumps to linear 0 and executes the real-mode IVT as code.  With
in-illusion #GP interception on (diagnostic build b2h) the first #GP is
`vec=13 rip=0x9F00F err=0x0 cs=0x20 cr3=0xBFAFD000 efer=0x800`, then `err=0x6B`
(= 13*8+2+1, "gate descriptor invalid for vector 13"): the guest's 32-bit context still
has its long-mode IDT (base `0xBBF3BE58`, limit `0xFFF`, 16-byte gates) loaded, so #GP
delivery finds an invalid gate and Bochs loops in `interrupt()` (237 MB of log,
`interrupt(): gate descriptor is not valid sys seg (vector=0x0d)`).

Where the null pointer comes from is the next question.  The caller is a 64-bit helper at
`0x6B3700` (`push rbp/rsi/rdi/rbx; mov ax,0x30; mov ds/fs/gs/ss,ax; mov rax,0x6B372A;
mov rbx,[rip+0x7FF43]; push 0x20; push rbx; retf`) which far-returns to the thunk with
**CS=0x20** and `RAX=0x6B372A` (continuation).  The thunk's saved RCX (the function
pointer) is 0 at the push, so the value was already 0 before the hypervisor saw anything
in this path; it is Windows state, not a clobbered register (the only exit before the
push is the `mov cr0`, whose handler touches RAX only).

Next experiment: dump `*(0x733668)` (the thunk pointer the helper loads) and the 32-bit
function-pointer table in the `0x58xxxx/0x6Bxxxx/0x6D0Fxx` blob, and trace the 64-bit
caller of `0x6B3700` (return address `0x586D98`) to see which value should be in RCX —
i.e. which module/entry the boot manager expected to have loaded at that point.

## 4. Linux rigs (same sources, `PcdSse42HvLinuxDropIoApic=TRUE`)

| rig | wall | exit | result |
|---|---|---|---|
| OVMF 2 CPU (`run_p_Ovmf_b2ovmf`) | 86.0 s | -1 marker | `x2apic: enabled by BIOS` + `physical x2apic`, `smp: Brought up … 2 CPUs`, `Run /init`, KAT **76/76**, `S3 ARMED`, MADT 2 type-9, 0 VM-entry failures / triple faults / resets / panics |
| Clover 2 CPU (`run_p_Clover_b2clover`) | 105.9 s | -1 marker | `smp: Total of 2 processors activated`, `Run /init`, KAT **76/76**, `S3 ARMED` (wake chain), check_CR0 0, gate 0, 0 resets |
| Clover 1 CPU S3 (`run_p_Clover_b2s3_1cpu`) | 123.9 s | -1 marker | `S3INIT: WAKE-OK (suspend returned 0x3)`, `Run /init`, KAT **76/76**, `S3 ARMED`, `suspend to ram`/`S3 resume vector` in the Bochs log, 0 resets |

## 5. Artifacts

| file | sha256 |
|---|---|
| `out/Sse42HvDxe_RELEASE.efi` (canonical `tools/build_efi.ps1 -Target RELEASE` from `cf7a3da`, production PCDs) | `1100B503B3C8EF5F750D1560CF029A92D3EB225430B8333FD6D16B323736C028` |
| `bochstest/Sse42HvDxe_b2q.efi` — WinPE binary actually exercised (same sources, private package path embedded) | `4064017CAFD142F61BDB11FF2537F0D597E86407C98ED8485EC17716D10F4735` |
| `bochstest/lb_b2q.bin` — WinPE container | `6B83104DCEDF0D4BFBC5626786BB99F833725A11E01AC5BFEABD97F69DE9EF81` |
| `bochstest/Sse42HvDxe_b2wl.efi` — Linux rig build (`LinuxDropIoApic=TRUE`) | `29BEC3FAE851189F3EF9FF857C53F491A809149AD4F16201D085C0D37FD470BA` |
| `bochstest/lb_b2wl.bin` / `lb_b2s3.bin` — Linux containers | `6776FDC18AB9D9833D52BEA1E63445203920FAB86EFB592DD7E7E552D69EC5AE` / `A1D88CDB20B9079181B47F97BD45CA2DB90B76A5356B730C8BB627923AACA99E` |

Run records: `bochstest/wpe_b2*.meta.txt`, `bochstest/run_p_*_b2*.meta.txt` with the
serial captures and Bochs logs tagged the same way.  Screenshots:
`bochstest/wpe_shots/10_b2s_38s.png`, `11_b2s_72s.png` (firmware splash; the guest screen
does not change — reported as such, not as progress).
