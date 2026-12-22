# V24 integration: the post-EBS RDMSR is IA32_EFER, and the 2-CPU AP park death

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-11-30 (round 5).  Repo `work/Sse42HvDxe`, integration worktree
`work/Sse42HvDxe_v24` (branch `v24-integration`, plus `v24-diag` for the
diagnostic build).  Base `292429c`; `v23-fixes` tip `bb51bd1`; `xsave-osxsave`
commits `cae9592` + `8a70999` (the diagnostic-only `eeb06dc` was **not**
integrated).  Private package `Sse42HvV24`; rigs unchanged.

## 1. Integration

| step | commit | note |
|---|---|---|
| merge v23-fixes | `5ec2a6d` | 7 commits, no conflict |
| cherry-pick xsave feature | `2ec0643` | `cae9592`, auto-merged |
| cherry-pick walker fix | `775916b` | `8a70999`, clean |
| (diagnostic, separate branch) | `9799313` | prints guest RCX in the bounded POSTEBS line |

No textual conflict, so the manual audit checked the one semantic overlap the
brief warned about: V23-5's CR0/CR4 FIXED0/FIXED1 masking and the xsave
CR0/CR4 read-shadow work.  The merged `HandleCrAccess` keeps them separate and
correctly ordered:

* the read shadow receives the guest's own value (`NewCr4` minus VMXE;
  `NewCr0` minus CD/NW) - CPUID.01H:ECX[27] and the PG=0 illusion read from it;
* the real `VMCS_GUEST_CR4` keeps OSXSAVE/VMXE host-owned, gets PAE forced
  while `ShadowPaging`, and is finally `(v | FIXED0) & FIXED1`;
* the real `VMCS_GUEST_CR0` keeps PE|PG while `ShadowPaging` and is finally
  `(v | FIXED0) & FIXED1`.

The VM86 snapshot/leave paths take the shadows from the xsave commit and do
not feed them through V23-5's mask (correct: they restore an already-legal
snapshot).  Both sides' KATs coexist; the run total is **80**.

Artifacts (all built from the merged tree; `PcdSse42HvLinuxDropIoApic` only
differs):

| file | size | sha256 |
|---|---|---|
| `bochstest/Sse42HvDxe_v24diag.efi` (production PCDs + POST_EBS_TRACE=1) | 291,072 B | `AFF21238C442EC36D3F559E0C166E96E167A594767040A93D0BA11E29B570033` |
| `bochstest/lb_v24diag.bin` (WinPE container, hv only) | 291,088 B | `B227E875E1AA36872444EC91287A71E1956BA435F284EB9D4437E980AC7BB2FF` |
| `bochstest/Sse42HvDxe_v24lin.efi` (Linux rigs, DropIoApic=TRUE) | 289,952 B | `8BAABFA84695C3013EE9F4F795ABA8EA8EC5A27AD3D051FCBBAC402C3E111E20` |
| `bochstest/lb_v24.bin` (2-CPU Linux container) | 34,988,208 B | `291713279283FAE2F94DC3770CF39378508E522C5477DCFFC9DBAEBAFFF7C093` |
| `bochstest/lb_v24s3.bin` (1-CPU S3 container) | 34,990,221 B | `36EC3B4DA56A8CD409FE3CB425ACD1F66A34B9B97D8784ED5F50633D5906D93E` |

## 2. Linux rigs (merged tree) - green

Script `bochstest/v24_verify.ps1` (private tags `v24ovmf` / `v24clover` /
`v24s3c1`; runs `run_p.ps1` with the merged driver and the same Lifeboat
kernel / S3 initrd as the v23 documentation).  Wall time and exit code are in
the `run_p_*_v24*.meta.txt` records beside each log.

| rig | wall / exit | result |
|---|---|---|
| OVMF 2 CPU, `lb_v24.bin` | 89.8 s / `exit -1` (marker `Run /init`) | `/init`; `smp: Brought up 1 node, 2 CPUs`; `x2apic: enabled by BIOS` + `physical x2apic` + driver `x2APIC self-test OK`; `S3 ARMED`; MADT 2 type-9; **KAT 80/0**; VM-entry failures 0; triple faults 0; resets 0; `check_CR0` 0; gate flood 0; panic 0 |
| Clover 2 CPU, `lb_v24.bin` | 113.0 s / `exit -1` (marker) | `/init`; `smpboot: Total of 2 processors activated (800.02 BogoMIPS)`; `S3 ARMED`; MADT 2 type-9; **KAT 80/0**; 0 VM-entry failures / resets / `check_CR0` / gate flood / panic. (2,251 `VMWRITE field=0x2806` lines: the pre-existing Bochs-model EFER-field noise, 2,563/2,551/2,247 on the v23/b4/xsave Clover logs - not a merge regression.) |
| Clover 1 CPU S3, `lb_v24s3.bin`, `bc_p_clover1.txt` | 174.8 s / `exit -1` (marker) | `S3INIT: WAKE-OK (suspend returned 0x3)` + `ALIVE after resume`; MADT 1 type-9; **KAT 80/0**; `S3 ARMED`; Bochs `ACPI control: suspend to ram` + `S3 resume will start at firmware waking vector 0x00084000`; 0 resets |

`KAT` total **80** = 76 pre-existing + 1 `MSR_CORE2_PASSTHROUGH` (V23-1) + 3
`CPUID_XSAVE_OSXSAVE` / `CPUID_LEAF_0D` / `CPUID_LEAF_0B` (xsave).

## 3. WinPE 1 CPU: the MSR at `rip=0x1FE2936` is **IA32_EFER (0xC0000080)**, and V23-1 does not remove it

Run `v24w1` (`bc_w_disk1.txt`, `winpe_usb4.img`, `lb_v24diag.bin`, 540 s;
`bochstest/wpe_v24w1.meta.txt`: wall 540.4 s, exit -1, budget exhausted, com1
109,814 B, com2 50,068 B, log 1,396,152 B, 0 resets).

The bounded POSTEBS line now prints guest RCX (the RDMSR/WRMSR MSR index; the
VM-exit qualification is *not* the MSR index - RCX is).  The complete
post-EBS exit mix is:

| count | exit | rip | rcx |
|---|---|---|---|
| 1 | CR access (reason 28) | `0x1FE324F` | `0x22C0DE0` (firmware page-table switch) |
| 6 | CPUID (10) | `0x221C179` x4, `0x21891A7/B8/261` | - |
| 1 | RDMSR EFER (31) | `0x221C04E` | **`0xC0000080`** |
| 1 | WRMSR EFER (32) | `0x221C057` | **`0xC0000080`** (EFER 0xD00 -> 0xD01: SCE=1) |
| **149** | RDMSR (31) | **`0x1FE2936`** | **`0xC0000080`** |

There is **no access to 0xCD or 0xCE anywhere in the post-EBS window** (0 lines
with `rcx=0xcd/0xce`).  The EFER WRMSR enables SYSCALL (bit 0) and the 149
reads are all `IA32_EFER`.

### 3.1 What `0x1FE2936` is

`ld`-free mapping: `tmp/winload.efi` is the WinPE UEFI OS loader (PE32+,
`SizeOfImage 0x334000`).  Scanning 4 KiB-aligned load bases for the one where
**all** post-EBS RIPs land in `.text` and the byte at `0x1FE2936` is `0F 32`
(RDMSR) gives a single answer: **base `0x1FAA000`**, i.e. RVA `0x38936`.
`llvm-objdump` names the function there:

```
0000000180038924 <BlArchIsFiveLevelPagingActive>:
  180038924: xor  r8b, r8b
  180038927: mov  rax, cr0
  18003892a: bt   rax, 0x1f          ; CR0.PG
  18003892f: jae  18003895b          ; not paging -> 0
  180038931: mov  ecx, 0xc0000080    ; IA32_EFER
  180038936: rdmsr                   ; <-- the trapping instruction
  180038938: shl  rdx, 0x20
  18003893c: or   rax, rdx
  18003893f: bt   rax, 0xa           ; EFER.LMA
  180038944: jae  18003895b          ; not long mode -> 0
  180038946: mov  rax, cr4
  180038949: bt   rax, 0xc           ; CR4.LA57
  18003894e: movzx r8d, r8b
  180038952: mov  eax, 1
  180038957: cmovb r8d, eax
  18003895b: mov  al, r8b
  18003895e: ret
```

It is a **pure function with no loop**.  So the "149 identical exits" are 149
*calls* to a 5-level-paging capability check, made by winload's boot memory
manager: the call sites in that address cluster resolve to the exported
`BlMmRemapVirtualAddress`, `BlMmDisableStaticDescriptors`, `BlMmIsLeafPte`
(plus `BlArchKernelSetup` and the `Osl*`/VSM helpers elsewhere).  Each call
costs one VM exit **only because this driver intercept-emulates IA32_EFER**
(`mInterceptMsrs[]`); on real hardware the RDMSR is a few-cycle instruction.

The value the handler returns is the guest shadow `0xD01`
(SCE|LME|LMA|NXE), i.e. exactly what the guest wrote - not a bogus 0.  This is
**not** the `RDMSR <unknown> -> 0` class of defect.

### 3.2 A/B: V23-1 makes no difference

| measurement | baseline `xs1` (xsave only, **no** V23-1) | merged `v24w1` (V23-1 in) |
|---|---|---|
| POSTEBS exits at `0x1FE2936` | 149, all RDMSR | 149, all RDMSR, `rcx=0xC0000080` |
| final histogram (exits=76000) | `0=14694 10=25547 28=13810 31=16040 32=2800` | `0=14717 10=25559 28=13782 31=16039 32=2798` |
| VGA 80x25 text screen sha256 | `DA94BD60A2D6D5A888447D3C34EADCFDC01DAF8144F1EE03FFDADE3081729304` | identical |
| KD packets on COM2 | none (25 non-ASCII bytes) | none (25 non-ASCII bytes) |
| Windows text on COM1 | none | none (the +3.9 KB is OVMF firmware debug text - `Loading driver at` / `InstallProtocolInterface` / `RaiseTpl` lines; 98 `Loading driver at` lines and one driver init in both) |

**The hypothesis is refuted**: winload never reads 0xCD/0xCE in this window,
the "RDMSR loop" is EFER, and V23-1 (passing 0xCD/0xCE through) leaves the
post-EBS exit sequence, the exit histogram, the screen and the KD silence
unchanged.  V23-1 is correct for real Wolfdale silicon (TSC ratio /
dynamic-frequency) but it is not this blocker.

### 3.3 What winload is doing after EBS (precise statement)

* It is **not** polling a useless MSR value: the 149 EFER reads are 149
  `BlArchIsFiveLevelPagingActive` calls from the BlMm page-table code.
* After the 160-line trace budget the guest performs **five more EFER writes**
  (five `VMWRITE field=0x2806 err=2 insnerr=12` lines - the best-effort
  `VMCS_GUEST_IA32_EFER` write in `VmxSetGuestEfer`, unsupported on this Bochs
  model) and then produces **no further exit histogram** (fewer than 2,000
  exits after EBS).
* The run's 540 s budget expired ~10 s after ExitBootServices, so this run
  cannot distinguish "winload finished the page-table pass and moved into a
  phase that makes no traps" from "winload blocked".  The earlier 1-CPU
  control `b3c` did have a long post-EBS quiet period (~250 s with <2,000
  exits), so a quiet phase is real - but it is not localised by this run, and
  it is definitely **not** the 0xCD/0xCE trap.
* Windows-side evidence of a new stage: **none** (screen byte-identical, no KD
  packets, no kernel CR3/RIP, 0 resets).

## 4. WinPE 2 CPUs: why the AP dies at `0xBF5E4046`, and why EBS never returns

Run `v24w2` (`bc_w_disk.txt`, `winpe_usb4.img`, `lb_v24diag.bin`, 330 s;
`bochstest/wpe_v24w2.meta.txt`: 330.0 s, exit -1, budget exhausted, com1
100,157 B, com2 44,728 B, log 1,247,661 B).  The merged build (including
V23-6) reproduces the b4 picture exactly:

```
[Sse42Hv] S3 park: page 0x9F000, 1 AP slot(s), ... park=WAIT_FOR_SIPI
[Sse42Hv] ExitBootServices callback FIRED
... cpu0: firmware RIPs 0xBF17xxxx, CR3=0xBFC01000, EFER=0xD00
[Sse42Hv] INIT exit: CPU1 state=1 waitSipi=0
[Sse42Hv] SIPI/VM86: CPU1 left VM86 at rip=0x35 -> protected mode (CR0=0x80000033)
[Sse42Hv] POSTEBS n=26 cpu1 basic=31 rip=0xBF5E401A rcx=0xC0000080 cr0=0x80000033 cr3=0xBFAFD000 efer=0x0
[Sse42Hv] POSTEBS n=27 cpu1 basic=32 rip=0xBF5E4020 rcx=0xC0000080 ... efer=0x0
[Sse42Hv] POSTEBS n=28 cpu1 basic=28 rip=0xBF5E4043 rcx=0xBFC01000 ... efer=0x800
[Sse42Hv] POSTEBS n=29 cpu1 basic=2  rip=0xBF5E4046 cr3=0xBFC01000 efer=0x800  *** TRIPLE FAULT ***
```

Bochs log, same address: `| CR2=0xbf5e4046` /
`0x00000000bf5e4046: (instruction unavailable) page not present`.

### 4.1 What `0xBF5E4046` is

`0xBF5E4000` is OVMF's **AP wake-up transition buffer**:
`CpuMpData->WakeupBufferHigh = AllocateCodePage(...)` (`DxeMpLib.c`), an
`EfiBootServicesCode` page allocated with `AllocateMaxAddress` from
`BASE_4GB-1`, so with 3 GiB RAM it lands just below the firmware's own
allocations.  `MpLib.c` copies `MpFuncs.nasm`'s `Flat32Start` there
(`ModeTransitionOffset` -> end) and points the 16-bit SIPI stub's far jump at
it (`ExchangeInfo->ModeTransitionMemory`).

The byte offsets match `UefiCpuPkg/Library/MpInitLib/X64/MpFuncs.nasm`
`Flat32Start` exactly, with the buffer based at `0xBF5E4000`:

| guest address | bytes | instruction |
|---|---|---|
| `0xBF5E4015` | `B9 80 00 00 C0` | `mov ecx, 0xC0000080` (EFER) |
| `0xBF5E401A` | `0F 32` | `rdmsr` (exit n=26) |
| `0xBF5E401C` | `0F BA E8 0B` | `bts eax, 11` (NXE) |
| `0xBF5E4020` | `0F 30` | `wrmsr` (exit n=27; value **0x800 = NXE**, not LME) |
| `0xBF5E4022` | `0F 20 E0` | `mov eax, cr4` |
| `0xBF5E4025` | `0F BA E8 05` | `bts eax, 5` (PAE) |
| `0xBF5E4038` | `0F 22 E0` | `mov cr4, eax` |
| `0xBF5E4040` | `8B 0C 33` | `mov ecx, [ebx+esi]` (Cr3 = 0xBFC01000) |
| `0xBF5E4043` | `0F 22 D9` | `mov cr3, ecx` (exit n=28) |
| **`0xBF5E4046`** | **`B9 80 00 00 C0`** | **`mov ecx, 0xC0000080`** - the next instruction, the one that faults |

So the AP dies on the first instruction after the firmware's `mov cr3`, in the
standard OVMF long-mode enable sequence.

### 4.2 Root cause

`Flat32Start` is written to run with **paging disabled** at this point: it
loads CR3 while `CR0.PG=0`, sets `EFER.LME`, and only then executes
`mov cr0` with PG=1, which atomically activates long mode with the new CR3 as
a PML4.  That is why the firmware can use its long-mode page tables
(`0xBFC01000`) here.

Our driver cannot run the stub unpaged (no Unrestricted Guest on Penryn), so
the VM86 leave path resumes the AP in 32-bit protected mode with **PG already
forced on** (`CR0=0x80000033`) and its own identity tables
(`Pdpt32Phys=0xBFAFD000`).  The guest's `mov cr3, 0xBFC01000` is therefore
installed **live**, and the CPU immediately interprets `0xBFC01000` as a
**32-bit PAE PDPT**, not as a PML4 (EFER is still `0x800`, LME=0).  In that
interpretation the PDPTE for `0x80000000-0xBFFFFFFF` is `PML4[2]` - a
long-mode entry for the 512 GiB+ range - instead of the `PDPT[2]=0xBFC05023`
that maps the firmware image.  The fetch at `0xBF5E4046` therefore has no
translation (`page not present`); with IDTR base 0 the resulting #PF cannot be
delivered and the CPU triple-faults.  Our containment parks the AP, so the
firmware's wake-up handshake never completes: `MpInitChangeApLoopCallback`
(`DxeMpLib.c`) stays in `while (mNumberToFinish > 0) CpuPause();` inside
`ExitBootServices`.  **EBS never returns**, so on 2 CPUs winload never gets
control at all (no kernel, no KD, no screen change).

(The earlier b4 doc's POSTWALK "does not map" observation was right by
accident: `VmxPostBootWalk` always walks 4 levels, but the mode in force is
32-bit PAE.  The Bochs "page not present" line plus the mode/CR3 records above
are the direct evidence.)

**Is our parking path executing at EBS when Windows is present?** Yes: the
driver parks every AP at load (`S3 park: ... park=WAIT_FOR_SIPI`), so
`HandleInit` consumes OVMF's EBS INIT and launches the AP through the VM86
path.  V23-6 (INIT deassert gating / no re-arm of a launched AP) does not
change this: the merged run's AP trace is byte-for-byte the b4 sequence.

This is a **distinct bug** from the 1-CPU stop: 2 CPUs die *inside* firmware
code during EBS (AP park handshake), 1 CPU returns from EBS into winload and
continues its BlMm page-table work.

### 4.3 Fix directions

1. **Do not own/park the APs until after ExitBootServices.**  Arm the AP
   takeover from `VmxHostNotifyExitBootServices` (or a ReadyToBoot-ordering
   that runs after OVMF's `MpInitChangeApLoopCallback`), so the firmware's own
   INIT/SIPI park completes natively; the hypervisor then claims the parked
   APs.  This removes the AP-death class entirely.
2. **Keep the PG=0 illusion armed across the VM86 leave for this stub.**  If
   `ShadowPaging` stays TRUE when the AP executes `Flat32Start`, the `mov cr3`
   is deferred into `ShadowCr3` (the existing `if (Shadow)` branch in
   `HandleCrAccess`), the stub continues on the identity tables, and the
   guest's own `mov cr0` with PG=1 commits `ShadowCr3` in long mode - the
   architectural order.  This is a targeted change in
   `VmxLeaveVm86RealMode`/`HandleCrAccess`, but the state machine must be
   audited for the S3/VM86 thunks that also rely on the current leave.

Either fix needs a 2-CPU WinPE run to prove EBS returns; the 1-CPU run then
tells whether winload proceeds past the BlMm pass.

## 5. Run records / artifacts

| tag | rig | wall | exit | log |
|---|---|---|---|---|
| `v24w1` | OVMF 1 CPU, `winpe_usb4.img`, merged diag driver | 540.4 s | -1 (budget) | `bochstest/wpe_v24w1.meta.txt`, `com1_w_v24w1.out`, `com2_w_v24w1.out`, `bochs_w_v24w1.log` |
| `v24w2` | OVMF 2 CPU, `winpe_usb4.img`, merged diag driver | 330.0 s | -1 (budget) | `bochstest/wpe_v24w2.meta.txt`, `com1_w_v24w2.out`, `com2_w_v24w2.out`, `bochs_w_v24w2.log` |
| `v24ovmf` | OVMF 2 CPU Linux | 89.8 s | -1 (marker) | `bochstest/run_p_Ovmf_v24ovmf.*` |
| `v24clover` | Clover 2 CPU Linux | 113.0 s | -1 (marker) | `bochstest/run_p_Clover_v24clover.*` |
| `v24s3c1` | Clover 1 CPU S3 Linux | 174.8 s | -1 (marker) | `bochstest/run_p_Clover_v24s3c1.*` |

Note: the `-MemDump` attempt on `v24w2` produced no file (the instrumented
Bochs dump timer never wrote it), so the page-table contents at `0xBFC01000`
were not captured; the AP diagnosis rests on the exit records, the byte-exact
`Flat32Start` match, the Bochs `page not present` line and the architectural
mode/CR3 argument.  Also note `wpe_run.ps1 -Lb` is silently ignored by the
script (no `[CmdletBinding]`); use `-LoadFile`.
