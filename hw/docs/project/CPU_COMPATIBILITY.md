# CPU compatibility: which hosts this driver installs on, and why

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Status: **code-reviewed and capability-gated, not hardware-proven on NetBurst.**
The only real rig CPU in this project is a Penryn/Wolfdale class part (Bochs
`core2_penryn_t9600`). Bochs models Penryn, not NetBurst. NetBurst support was
added from the architectural capability MSRs and public CPU documentation; no
Pentium 4 / Pentium D / NetBurst Xeon has ever run this driver. Treat a
NetBurst install as an experiment whose first boot log is the evidence, not as
a validated configuration.

## The gate

`ShouldRunHere()` (`DxeMain.c`) now:

1. requires a **GenuineIntel** CPU with CPUID.1H;
2. decodes family/model/stepping architecturally (extended family for 0xF,
   extended model for families 6 and 0xF - `CpuGate.h`, shared with the KAT);
3. accepts **family 6** with model `< 0x25` and **family 0xF (NetBurst)** with
   model `<= 0x6` as *candidates*;
4. skips the machine if hardware SSE4.2 is advertised (the driver exists to
   emulate it), or if a family-6 model is `>= 0x25` (SSE4.2 by definition);
5. requires CPUID.1H:ECX.VMX and a usable `IA32_FEATURE_CONTROL` (locked with
   VMXON-outside-SMX clear is a refusal, with the firmware-toggle advice);
6. reads the VMX capability MSRs and **refuses unless every control the driver
   depends on is in the allowed-1 set**;
7. logs every capability found, then ACCEPT/REFUSE. Refusals happen before any
   allocation, CR4.VMXE write, VMXON, VMCS write or guest launch, so a refused
   machine is left exactly as firmware left it.

The family/model step is only a candidate filter. It cannot see fusing, BIOS
settings or S-Spec differences, which is why VT-x and the VM-entry/exit/MSR/IO
capability bits are checked at runtime on the actual part.

### Required VMX capabilities (refusal if absent)

| Capability | Where it is checked | Why the driver needs it |
|---|---|---|
| **IA-32e mode guest** (VM-entry control bit 9) | `IA32_VMX_TRUE_ENTRY_CTLS` allowed-1 when `IA32_VMX_BASIC[55]=1`, else `IA32_VMX_ENTRY_CTLS` | Every guest here is 64-bit. Without this bit VMLAUNCH fails with "invalid guest state" (VM-instruction error 7) after the driver has claimed the machine. **This was the gap in the CPU audit: it verified basic VMX but not this bit.** |
| Host address-space size on VM exit (exit control bit 9) | TRUE/legacy `IA32_VMX_EXIT_CTLS` | The host and firmware are 64-bit; a VM exit must return to 64-bit mode. |
| External-interrupt exiting (pin bit 0) | TRUE/legacy `IA32_VMX_PINBASED_CTLS` | Root-mode interrupts become VM exits and are re-injected; without it they hit the fatal host IDT. |
| MSR bitmaps (proc bit 28) | TRUE/legacy `IA32_VMX_PROCBASED_CTLS` | Guest RDMSR/WRMSR trapping (CPUID/MSR isolation, EFER handling). |
| I/O bitmaps (proc bit 25) | same | Guest IN/OUT trapping, including the PM1a_CNT S3 trap. |
| CR3 load/store exiting (proc bits 15/16) | same | Shadow-paging and SIPI CR3 interception. |
| CR4.VMXE settable | `IA32_VMX_CR4_FIXED0/1` bit 13 | VMXON cannot execute otherwise. |
| CPUID.VMX + `IA32_FEATURE_CONTROL` | CPUID.1H:ECX bit 5, MSR 0x3A | VT-x exists and is enabled/lockable. |

`CR4.VMXE`, VMXON and the per-CPU `IA32_FEATURE_CONTROL` re-check remain in
`Vmx.c` (`VmxEnableCr4`, `VmxSupported`) exactly as before; the gate only adds
the earlier, more specific refusal.

### Optional capabilities (degrade, never refuse)

| Capability | If absent |
|---|---|
| **NMI exiting** (pin bit 3) | WARN + degrade. NMIs taken in VMX root go to the root NMI handler (counted, not forwarded); an AP parked in the HLT+flag SIPI fallback cannot be NMI-protected (the park logs `SIPI park runs WITHOUT NMI protection` and does **not** set the unsupported control bit, which would otherwise make the next VM entry fail). VMX still runs. Some 65 nm/NetBurst parts do not offer this bit. |
| **VMX preemption timer** (pin bit 6) | INFO. The reason-52 RIP sampler is disabled; diagnostic only. Bochs/Penryn already lacks it. |
| **WAIT_FOR_SIPI activity state** (`IA32_VMX_MISC[8]`) | INFO. APs park in HLT with RFLAGS.IF=0 and a software `WaitForSipi` flag; the SIPI kick still runs the real-mode trampoline (the Penryn/Wolfdale path). |
| **HLT exiting** (proc bit 7) | WARN. A queued ACKed interrupt cannot force a halted guest out; delivery waits for the next external event. AP park uses the fallback above. |
| **MWAIT exiting** (proc bit 10) | INFO. Only matters if the guest executes MWAIT, which the guest's own CPUID.MWAIT gates. |
| **PAUSE exiting** (proc bit 30) | INFO. **Not requested by the driver**; guest PAUSE executes natively with architectural semantics. |

The HLT/MWAIT bits are already masked with the capability MSR at the point
they are armed (`VmxHaltMwaitExitBits`, `VmxExit.c`); the preemption timer is
masked in `VmxSetupVmcsControls`; WAIT_FOR_SIPI is read once in
`VmxHostPrepare`. None is assumed present.

### How IA-32e mode guest is checked, exactly

`IA32_VMX_BASIC[55]` selects the capability MSR flavour (the TRUE_* MSRs do
not exist on older silicon; reading them would #GP). The gate reads the
allowed-1 half of the VM-entry controls and requires bit 9. The allowed-1 set
is the architectural "may be 1" set, and bit 9 is architecturally 0 on a CPU
that does not support Intel 64, so a 32-bit-only VT-x part is refused with:

```
[Sse42Hv] CPU gate: REFUSE - VMX capability missing: IA-32e mode guest
(VM-entry control bit 9; ...). a 64-bit guest cannot be entered, so VMLAUNCH
would fail with 'invalid guest state' (VM-instruction error 7) instead of
running the OS. The driver was NOT installed: no VMXON was executed, no VMCS
was allocated and no guest launch was attempted.
```

The check is available on every VT-x part (the capability MSRs are part of
VMX). On all NetBurst VT-x SKUs Intel documents as 64-bit (EM64T), bit 9 is
expected to be settable; if a particular S-Spec does not offer it, the driver
refuses instead of failing later in VMLAUNCH. The exit-side counterpart (host
address-space size) is checked too, because a 32-bit-only VMX would fail that
way as well.

### Serial-log constraint

`BaseDebugLibSerialPort` formats one `DEBUG()` into a 256-byte buffer, so a
single long refusal paragraph is silently truncated at 255 bytes - exactly the
part that explains the refusal would be lost. Every refusal and degrade
message above is therefore emitted as several short lines (capability, why it
is fatal, and `NOT installed - no VMXON, no VMCS, no guest launch`). This is
deliberate; do not re-join them into one line.

## Compatibility table

`CPUID.VMX` is the deciding evidence in every row: the family/model range
only says "candidate". "Gate" is the resulting behaviour **assuming the row's
VT-x is present**; a row marked "S-Spec" or "fused off" can still be refused by
the CPUID.VMX / `IA32_FEATURE_CONTROL` checks even though its family/model is
in range.

| CPU (codename) | Family/model | 64-bit | VT-x | Gate | Notes / traps |
|---|---|---|---|---|---|
| Pentium 4 6xx (Prescott 2M) | 0xF / 4 | yes (EM64T) | only on VT-enabled S-Specs (e.g. 662/672); earlier 6xx are VT-x-less | accept if CPUID.VMX=1 and caps pass | The 6xx family is **not** uniformly VT-x: check the S-Spec and the CPUID bit. |
| Pentium 4 6x1 (Cedar Mill) | 0xF / 6 | yes | S-Spec dependent | accept if CPUID.VMX=1 | 65 nm single-core; verify the exact S-Spec. |
| Pentium D 8xx (Smithfield) | 0xF / 4 | yes | **no** | refuse (CPUID.VMX=0) | Despite being 64-bit NetBurst, 8xx has no VT-x; only 9xx (Presler) added it. |
| Pentium D 9xx (Presler) | 0xF / 6 | yes | yes | accept if caps pass | The main NetBurst target. |
| Pentium EE 955/965 (Presler) | 0xF / 6 | yes | yes | accept if caps pass | Same silicon class as 9xx. |
| Xeon 5000/7000 (Nocona/Dempsey/Tulsa) | 0xF / 4 or 6 | yes | S-Spec dependent | accept if CPUID.VMX=1 and caps pass | Server S-Specs vary; the capability log is the evidence. |
| Core 2 Duo T5500/T5600 (Merom) | 6 / 0xF | yes | **most steppings lack VT-x; only some (reported stepping 2) have it** | refuse unless CPUID.VMX=1 | The canonical false-positive trap: model in range, VT-x absent. |
| Core 2 Duo P7350 (Penryn, mobile) | 6 / 0x17 | yes | **fused off except some Apple units** | refuse unless CPUID.VMX=1 | Do not infer VT-x from "Penryn"; check the bit. |
| Core 2 E5xxx / Celeron E3xxx etc. (Wolfdale) | 6 / 0x17 | yes | **S-Spec dependent** (many have VT-x fused off) | refuse unless CPUID.VMX=1 | The desktop counterpart of the T5500 trap. |
| Core 2 E7xxx/E8xxx, T8xxx/T9xxx (Penryn/Wolfdale) | 6 / 0x16 or 0x17 | yes | yes | accept | This is the class the rigs model; the proven configuration. |
| Core 2 Merom T7xxx / Conroe E6xxx | 6 / 0xF | yes | yes | accept | Pre-Penryn 64-bit Core 2. |
| Nehalem / Core i7 9xx | 6 / 0x1A | yes | yes | **skip** (SSE4.2 present) | Nehalem **has SSE4.2**; the old DxeMain comment claiming model 0x1A "lacks SSE4.2 by spec" was wrong. The CPUID.SSE4.2 bit decides, not the model. |
| Sandy Bridge and later | 6 / >= 0x25 | yes | yes | skip (SSE4.2 by model and by CPUID) | Driver not needed. |
| Atom (Bonnell), Pentium M, Pentium III and older | 6 / various | varies | no | refuse (CPUID.VMX=0) | Family 6 model range < 0x25 is a candidate filter only; no VT-x means no install. |

### Mobile rows: two extra requirements

A mobile CPU that passes the CPU checks still needs:

1. **a firmware VT-x switch.** Many 2006-2008 laptops ship with
   "Virtualization Technology" (sometimes "VT-x", "Vanderpool" or under a
   separate "Security" menu) **disabled**. `IA32_FEATURE_CONTROL` is then
   locked with bit 2 clear and the driver refuses with the firmware-toggle
   message. A BIOS update may also be required: some early BIOSes lock the MSR
   with VT-x off and never expose the toggle.
2. **64-bit DXE firmware.** This driver is X64-only. A 32-bit UEFI firmware
   (common on that generation, and on some "64-bit CPU, 32-bit EFI" machines)
   cannot load it at all - the CPU family/model is irrelevant if the DXE phase
   is IA32.

## Test hook: exercising the refusal paths

`PcdSse42HvCpuGateFault` (UINT32, FixedAtBuild, default 0) is a test-only
override; it is never set in a shipped image. In a private DSC copy the build
helper sets:

| Value | Forces | Expected log |
|---|---|---|
| 1 | unsupported family (family 7) | `TEST HOOK` + `CPU gate: REFUSE - unsupported CPU family/model` |
| 2 | IA-32e-mode-guest allowed-1 bit cleared | `TEST HOOK` + `REFUSE - VMX capability missing: IA-32e mode guest` |
| 3 | NMI-exiting allowed-1 bit cleared | `TEST HOOK` + `WARN - NMI exiting is unavailable` + `ACCEPT` (degrade, not refuse) |
| 4 | unsupported NetBurst model (0xF/7) | `TEST HOOK` + `REFUSE - unsupported NetBurst model` |

The refusal runs assert, from the serial log, that the gate stopped the driver:
no `VMXON region phys=`, no `VMXON err=`, no `VMX: pin MSR`, no
`raw CPUID.1:` entry-time line, no `[KAT]`, no `VM-entry failure:`.

## KAT

The in-guest KAT harness includes the three CPU-gate tests.  The suite's total
is printed at run time in the `Summary:` line and grows as tests are added; the
last recorded full-battery summary is **171 passed, 0 failed**
(`[KAT] === Summary: 171 passed, 0 failed ===`, README §8,
`docs/V56_AUDIT_FIXES.md` §6).  171 is a measurement, not a compile-time
invariant; older records below say 76/76 because that was the total at the
time.  The CPU-gate tests:

* `CPU_GATE_CORE2` - Merom/Penryn/Nehalem decode incl. extended model;
* `CPU_GATE_NETBURST` - Prescott/Presler/Northwood decode, extended-family
  0x10 rejection, model 0..6 vs 7 boundary;
* `CPU_GATE_BOUNDARIES` - family-6 model 0x24 vs 0x25, SSE4.2 override,
  family 5 rejection.

They call the same `Sse42HvDecodeCpuidSignature()` / `Sse42HvClassifyCpu()`
helpers as `ShouldRunHere()`, not a copy.

## What remains unproven

* **No NetBurst hardware has ever run this driver.** The rig CPU is Penryn
  (`core2_penryn_t9600`); Bochs does not model NetBurst. VT-x control
  behaviour, VM-entry/exit corner cases, the HLT-park fallback on a part
  without NMI exiting, and 65 nm/90 nm errata are all untested on real
  0xF silicon.
* The IA-32e-guest and other capability checks prove the *advertised*
  capability set. They cannot prove that a particular S-Spec implements every
  control without errata; the boot log records exactly what the part
  advertised, which is the best available evidence on an undebuggable machine.
* Mobile VT-x toggles and 64-bit DXE firmware are platform/firmware
  properties the driver can only detect at the CPU/MSR level (it does detect
  the locked-MSR case, but not "the BIOS has no toggle at all").

## Verification performed for this change

Built RELEASE/CLANGPDB in the linked worktree `work\Sse42HvDxe-cpugate`
(based on `98f4d9f`) through a private EDK2 package (`Sse42HvC`); all builds
returned `rc=0` (56-79 s each). The rigs are Bochs `core2_penryn_t9600`,
2 vCPUs (1 for S3), and model Penryn - **not NetBurst**.

| artifact | build PCDs | size | sha256 |
|---|---|---|---|
| `Sse42HvDxe_cpugateprod.efi` (production) | `LinuxDropIoApic=FALSE`, `CpuGateFault=0` | 277,664 B | `E57EF4A725677D40FF6618E59F26F046338659590C5DB4A283D1BB4BCB188BC7` |
| `Sse42HvDxe_cpugate.efi` (rig) | `LinuxDropIoApic=TRUE`, `CpuGateFault=0` | 277,664 B | `86BBABEF14EC5D1445EF99B1E4B926F77FD601C3CAC25FAC3D8E75F4A1DDFE86` |
| `lb_cpugate.bin` (rig container) | Linux kernel/initrd from `lb_z.bin` | 34,975,920 B | `A4521F1FEA2C242213CA88C9832B6E8375E610DD279B97C1B77A1A56D0B1151E` |
| `lb_cpgs3.bin` (S3 container) | test initrd from `lb_s3fix3.bin` | 34,977,933 B | `92E63E0B83C6D9940D5473B3886EA012F5754FDA3E87A007540A50C36445E18E` |

The production artifact was **not booted**: the only rig guests are Linux
6.10, which needs `PcdSse42HvLinuxDropIoApic=TRUE` (the committed FALSE
combination panics Linux at ~7.2 s for a reason unrelated to this change).
Its only difference from the booted artifact is that MADT PCD.

Gate decision as printed by the OVMF rig on the final build (complete lines):

```
[Sse42Hv] CPU: GenuineIntel family 6 (0x6) model 0x17 stepping 0xA (Core 2 Penryn/Wolfdale), hardware SSE4.2=0
[Sse42Hv] CPU gate: IA32_FEATURE_CONTROL=0x5 (lock=1 vmxon-outside-smx=1)
[Sse42Hv] VMX caps: basic=0xD810000000002B true-ctrls=1 pin.allowed1=0x3F proc.allowed1=0xF7F9FFFE exit.allowed1=0x4003FFFF entry.allowed1=0x3FFF cr4.fixed0=0x2000 cr4.fixed1=0x427FF misc=0x401E0
[Sse42Hv] VMX caps found: ia32e-guest=1 extint-exit=1 msr-bitmaps=1 io-bitmaps=1 cr3-exit=1 nmi-exit=1 hlt/mwait-exit=1/1 pause-exit=1 ptimer=0 wait-for-sipi=1
[Sse42Hv] CPU gate: INFO - VMX preemption timer unavailable (pin bit 6); reason-52 RIP sampling disabled (diagnostic only)
[Sse42Hv] CPU gate: ACCEPT - family 6 model 0x17 (Core 2 Penryn/Wolfdale), no SSE4.2, all required VMX controls present
```

`entry.allowed1=0x3FFF` contains bit 9, and `ia32e-guest=1` confirms the
critical VM-entry control is present on the rig CPU. `ptimer=0` is the known
Bochs/Penryn capability gap and is correctly a non-refusal.

| run | wall | marker / exit | result |
|---|---|---|---|
| OVMF 2 CPU, final rig build | 102.7 s | `Run /init`, process stopped by runner (`exit -1`) | 2 CPUs (`1 node, 2 CPUs`), `/init`, `x2apic: enabled by BIOS` + `physical x2apic`, KAT 76/76, `S3 ARMED`, 2 type-9, 0 VM-entry failures / resets / panics |
| Clover 2 CPU, final rig build | 146.2 s | `Run /init`, runner stop (`exit -1`) | 2 CPUs (`1 node, 2 CPUs`), `/init`, KAT 76/76, `S3 ARMED` (wake chain), `check_CR0` 0, gate 0, resets 0, 0 VM-entry failures |
| Clover 1 CPU S3, final rig build | 135.7 s | `S3INIT: WAKE-OK`, runner stop (`exit -1`) | `S3INIT: WAKE-OK`, KAT 76/76, 1 type-9, `check_CR0` 0, resets 0, 0 VM-entry failures |
| OVMF forced NMI-exiting absence (fault 3) | 97.6 s | `Run /init`, runner stop (`exit -1`) | gate printed the two NMI-degrade WARN lines then **ACCEPT**; KAT 76/76, 2 CPUs, x2APIC OK, `S3 ARMED`, 0 failures -> degrade works, no refusal |
| forced unsupported family (fault 1) | 13.8 s | gate `REFUSE`, runner stop | complete 3-line refusal; 0 VMXON/VMCS/KAT/launch |
| forced missing IA-32e guest (fault 2) | 14.1 s | gate `REFUSE`, runner stop | complete 3-line refusal; 0 VMXON/VMCS/KAT/launch |
| forced unsupported NetBurst model 0x7 (fault 4) | 15.2 s | gate `REFUSE`, runner stop | complete 3-line refusal; 0 VMXON/VMCS/KAT/launch |

"exit -1" is Bochs being stopped by the runner after the success marker; it is
the normal documented rig outcome, not a guest failure.

The `76/76` in this table is the total as of that round (the previous 73 tests
plus the three new `CPU_GATE_CORE2` / `CPU_GATE_NETBURST` /
`CPU_GATE_BOUNDARIES` tests).  The current last recorded full-battery total is
171/0 (see KAT above).

Fault-build artifacts (test only, `CpuGateFault != 0`; never shipped):
`Sse42HvDxe_cpgf1.efi` `7CD2F114E3762532257F9E50F4A270B50D9AD5E8D74B603C82A4771793E5A372`,
`Sse42HvDxe_cpgf2.efi` `1F0A96F5C34FE9673BEF29650E8D046FD88CCD83F1A798D669BA2F81B4CC5E52`,
`Sse42HvDxe_cpgf3.efi` `11B78D15D634891F43B0682AF69D80BFA32D9B07A29EA6DD43624E101351ADB2`,
`Sse42HvDxe_cpgf4.efi` `87607AF4943279D2045CA3AF764D9FF1F8C523F424255493D496D6AF4C510E46`.

