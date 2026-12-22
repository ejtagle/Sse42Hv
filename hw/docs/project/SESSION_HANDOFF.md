# Session handoff � where the Win11-on-Wolfdale work stands

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Written to survive context compaction. If you are resuming, read this first,
then `git log --oneline -5` in `work/Sse42HvDxe`.

> **2026-12-01 - S3 on real hardware is UNPROVEN.**  *(Corrected 2026-12-06:
> the shipped DSC/DEC default is `PcdSse42HvS3Enable = FALSE`
> (`Sse42HvDxe.dsc:220`); the S3 rig and hardware-profile builds set it TRUE at
> build time.  The 2-vCPU AP loss recorded here was fixed in V45
> (`docs/V45_S3_WAKE_AP_AND_X2APIC.md` §1.6): the 2-CPU `S3TestArm` rig reports
> `CPU1 is up` + `WAKE-OK`.  Real-hardware S3 is still unproven and the bit-8=0
> HLT-park path is still unvalidated.)*
>
> The **Bochs rigs** verify the cycle (`S3 ARMED`, `S3INIT: WAKE-OK`; `CPU1 is
> up` on the 2-CPU arm).  A 2-vCPU suspend on a part whose `IA32_VMX_MISC` bit 8 is 0
> is **unvalidated** (capability, not a part name - the audit reads a real
> Wolfdale as 0x403C0, bit 8 SET: see S3_REAL_HARDWARE_UNVALIDATED.md): the APs may park and never be
> re-launched, leaving the OS waiting forever.  Do not describe real-hardware S3
> as working, and read `docs/S3_REAL_HARDWARE_UNVALIDATED.md` before changing the
> S3 PCD or the AP-park code.

## The one thing that matters

The guest MUST be running in VMX non-root. Linux survives bare metal; Windows
cannot (it requires POPCNT/SSE4.2, which the Wolfdale host lacks). Every
"Linux reached /init" result that lacks the three gates below proves nothing.

### Mandatory gates for any run to be meaningful

```
arming VMX                                  (or the EBS callback FIRED)
VmxLaunchGuestForCpu ENTER: CpuIndex=0/1    (2 launches)
VM-EXIT  (nonzero, thousands)
```

If `VM-EXIT` is 0 the guest ran natively � discard the result.

## Root cause of the bare-metal regressions

Commit `722dada` fixed the first one: *"the deferred EBS callback was never
dispatched"*. Commit `ed046a5` fixed a second: the arming sat at the END of
`Sse42HvReadyToBootCallback`, so once the v15 MADT rewrite started succeeding the
callback grew long enough that the harness's 100 ms boot timer preempted it �
and the guest silently went bare metal. Arming now runs FIRST in that callback.

The deeper fix is to remove the deferral entirely, which is what the VM86 work
below is for.

## Current state (tree)

- **Hypervisor** `work/Sse42HvDxe`, HEAD `cfafc38` plus the debug build below.
- `SSE42HV_VM86_REALMODE_THUNKS` in `Internal.h`:
  - **0** (committed default) � old behaviour, boots, but BDS runs in root.
  - **1** � guest is properly virtualised, but the firmware BDS stalls (see below).
- `SSE42HV_SIPI_VM86=1`, `PcdSse42HvS3Enable=TRUE` (S3 armed), KAT 30/30.
- Early-arm build: `out/Sse42HvDxe_RELEASE.efi` sha256 `212FB9C81D4422D6`,
  container `bochstest/lb_dbg.bin`.

## What is known about the BDS stall (the current bug)

With `SSE42HV_VM86_REALMODE_THUNKS=1` (i.e. `mVmxDeferred=FALSE`, arm at driver
entry): measured **2 launches, 4492 VM exits, `bare metal`: 0** � so the guest IS
virtualised. `[SELFTEST] entry � driver StartImage -> 0 � kernel boot scheduled
at ReadyToBoot � done` also runs. But `ReadyToBoot` is never *signalled*, so the
kernel is never booted, and guest time runs to 52.7 s idling in the firmware's
timer handler (CPUID + RDMSR 0x1B loops).

Ruled out:
- not a real-mode thunk (`thunk: CR0.PE=0` count is zero),
- not slowness (527 timer ticks of guest time elapsed),
- not a launcher failure (both launches succeeded).

`ReadyToBoot` is signalled only at `EfiBootManagerBoot` �
`MdeModulePkg/Library/UefiBootManagerLib/BmBoot.c:2013` � after the `BootCurrent`
variable write and `EfiBootManagerLoadOptionToVariable`. The OVMF path also has
`QemuKernel.c:32`, but that only fires if `QemuLoadKernelImage()` succeeds (no
QEMU fw_cfg kernel here, so it is dead).

So the BDS never reaches the boot-option execution. The code between BDS start
and there is `PlatformBdsPolicyBehavior` (`OvmfPkg/Library/PlatformBootManagerLib/BdsPlatform.c:1642-1680`):
`PlatformBdsRestoreNvVarsFromHardDisk`, `BootLogoEnableLogo`,
`PciAcpiInitialization`, and the QEMU bootorder variable write.

## Next step: bisect with the Bochs debug console

Symbols (from `Build/OvmfX64/DEBUG_CLANGPDB/.../BdsDxe.map`), offsets from the
image base:

```
00003693  EfiBootManagerBoot
0000446c  BdsEntry
```

Plan:

1. Start Bochs on `lb_dbg.bin` with `-debugger` and `BX_DBG_REMOTE=1`.
2. `ldsym` the BdsDxe map + the runtime load base (log line
   `Loading driver at 0x� BdsDxe`).
3. `b <base+0x446c>` (BdsEntry) then `c`; if it hits the BDS started under non-root.
4. `b <base+0x3693>` (EfiBootManagerBoot) then `c`; if it does NOT hit, the stall
   is in the region above � break inside `PlatformBdsPolicyBehavior` and `bt`.
5. `vmexitbp` is available too if an exit-reason break is more useful.

## Bochs remote debug console (built this session)

`edkenv/Bochs/bochs/bx_debug/dbg_main.cc` � the debugger touches the console in
exactly two places and both are now redirectable:

- `bx_get_command()`'s `fgets` ? `bx_dbg_remote_gets()` (blocks until a client
  attaches, re-creates the pipe after each disconnect),
- `debug_puts()`'s `fputs(text, stdout)` ? `bx_dbg_remote_puts()`
  (`gui/siminterface.cc:959`).

Usage:
- Bochs: `set BX_DBG_REMOTE=1` (optional `BX_DBG_PIPE=<name>`), run
  `bochs -debugger`. Listens on `\\.\pipe\bochsdbg`.
- Client: connect, write `cmd\n` (bare LF � the parser rejects `\r`), read until
  the SECOND `<bochs:N>` prompt, disconnect. Repeat as often as wanted against the
  same booted session.
- Verified: three sequential one-shot clients each got a correct reply from one
  Bochs session.

Async pattern this enables: client A sets breakpoints + `c` + disconnects; the
VM runs headless; on the breakpoint the debugger prompts and re-accepts;
client B connects and runs `r` / `bt` / `u`.

Note: `c <count>` is not the spelling � `help c` shows
`c|cont|continue if "expression"` only. Use breakpoints, not instruction counts.

## Feature status vs the original goal (x2APIC / S3 / VM86)

- **x2APIC** � MADT type-9 rewrite lands and verifies (`2 local x2APIC entries,
  0 local APIC entries`). Windows will use it. Linux cannot demonstrate it:
  `config-lifeboat-linux-6.10.14` has `CONFIG_X86_X2APIC=y` but
  **`# CONFIG_IRQ_REMAP is not set`** (line 4212), so `enable_IR_x2apic()` never
  writes `IA32_APIC_BASE`, and `check_x2apic()` needs bit 10 already set by the
  BIOS. See `docs/X2APIC_ROOT_CAUSE.md`, `docs/X2APIC_NOT_ENTERED.md`.
- **S3** � `S3 ARMED: dispatch hook registered � 2 CPU(s)`, `\_S3` kept.
  Suspend/resume cycle not yet exercised.
- **VM86** � AP SIPI VM86 path in use; the new BSP real-mode thunk path
  (`VmxEnterVm86RealMode` / `VmxLeaveVm86RealMode` + forwarded VM86 port I/O)
  is implemented and compiles but has not yet run, because no thunk is reached in
  the current non-root BDS stall.

## Useful docs

- `docs/PLAN_BSP_VM86_REAL_MODE_THUNKS.md` � the VM86 thunk design.
- `docs/X2APIC_ROOT_CAUSE.md`, `docs/X2APIC_NOT_ENTERED.md` � why Linux won't x2APIC.
- `docs/DEBUGGER_BUILD_AND_RIP_SAMPLING.md` � Bochs debug build + RIP-sampler idea
  (preemption timer, exit reason 52); still the fallback if the debugger proves
  awkward.
- `docs/VM86_INSTEAD_OF_SIPI_INTERPRETER.md`, `docs/PLAN_VM86_AND_SHADOW_PAGING.md`.

## Reproduction commands

Build driver (RELEASE):
```
powershell -ExecutionPolicy Bypass -File tools\build_efi.ps1 -Target RELEASE
```
Container + run:
```
python tools\mk_container.py bochstest\lb_dbg.bin --hv out\Sse42HvDxe_RELEASE.efi \
       --kernel C:\Users\ejtagle\Downloads\bzImage-LifeboatLinux.efi
BX_LOADFILE=bochstest\lb_dbg.bin  edkenv\Bochs\bochs\obj-release\bochs.exe -q -unlock -f bochstest\bc_fast.txt
```
Bochs debugger build: MSBuild VS2019 BuildTools,
`edkenv\Bochs\bochs\vs2019\bochs.sln`, Configuration=Release Platform=x64
(`bxhub` fails to link � unrelated and expected).

## UPDATE (later session) ? decompression livelock, and what is *not* the bug

Commits since: `4d06c00` (gate per-exit tracing), `202f73e` (PAE identity PDPTE
must carry R/W ? real latent bug: `Pdpt32` was Present-only, so all three users
of that table would have faulted on every store; bit 1 of a PAE PDPTE is R/W,
SDM Vol.3 Fig. 4-4, not reserved).

Verified NOT the problem:
- **Kernel/payload are intact.** Payload extracted at `payload_offset`, zstd
  magic at the right place, complete frame (1148 blocks, 128 MB window), host
  `zstd -d` yields exactly the guest's `output_len` (0x3DEE358, ELF64), and the
  loaded image at physical 0x38000000 is byte-identical to the file.
- **The guest never reaches the decompressor.** At the stall, physical
  0x38000000 still holds the stub's bytes, not the ELF. `__decompress()` emits
  zero output.
- **Serial I/O is not involved.** Survivor digits in the heartbeat fragments are
  always `0 1 1 3` = the {0, 1, 10, 31} family (exception/NMI, external
  interrupt, CPUID, RDMSR). No reason-30 (I/O) field; COM1 frozen at 2178 B.
- The `[S<n> 0 1 1 3` records were `VmxExitAccount()` (`VmxExit.c:874`) mangled
  by FIFO-less UART overrun drops (only chars 0-1 of each blind 16-byte burst
  survive) ? never guest output.

Actual state: a **single reinjected exception** livelock ? ~11.5k VM exits/s,
~2.3 M exits, one exception vector re-delivered at an unchanged RIP because
`HandleException` reinjects and the guest's handler returns to the faulting
instruction. Armed bitmap `0x6040` = #UD | #GP | #PF.

Leading suspect: `InjectEmulatorFault()` (`VmxExit.c` ~2381-2404) sets
`VM_ENTRY_INTR_ERROR_CODE_VALID` for EVERY vector; for vectors that push no
error code (#UD, #DE) the guest gets a bogus error code pushed, its handler
cascades and re-faults. Real silicon pushes no error code for #UD.

Rig caveats learned the hard way:
- **The Bochs internal debugger freezes the emulated clock** when attached
  (device timers stop being serviced), so the guest stalls EARLIER under
  `-debugger` and any "stuck in wait_for_xmitr"-style observation is a debugger
  artefact. Do not trust debugger-attached timings.
- `GUEST_IA32_EFER` (VMCS 0x2806) is unsupported by the emulated Penryn
  (`BX_VMX_EFER` off) ? a Bochs model limit, best-effort and non-fatal, but real
  silicon has it.
- `PIN_PREEMPTION_TIMER` was never OR'd into the pin controls (`Vmx.c:1665`), so
  the reason-52 RIP sampler was dead code; now armed with an allowed-1 check.

Working containers: `bochstest/lb_dq.bin` (quiet serial), `lb_ep.bin` (exit
profile), `lb_fr.bin` (fault diagnostics). OVMF must be built WITHOUT
`-D DEBUG_ON_SERIAL_PORT` so EDK2 DEBUG goes to port 0x402, not the guest's COM1.

## UPDATE 2 ? decompressor livelock SOLVED (commit 38fffcf)

Root cause: **CR2 is not a VMCS field**, and #PF reinjection did not restore it.
The decompressor's identity map is minimal by design and grows only via its own
#PF handler (`ident_map_64.c:361`: `address = native_read_cr2();
kernel_add_identity_map(address & PMD_MASK, +PMD_SIZE)`).  With CR2 = 0 it
re-mapped page 0 and iret'ed back to the same store forever:

  vec=14(#PF) rip=0x3BE4E977 err=0x2 cr2=0x0
  insn 44 88 78 FC = mov byte ptr [rax-4], r15b   (rax=0x2E820024, PDE=0)
  11450 exits/s, 99.96% reason 0, zero progress

Fix: restore CR2 (from EXIT_QUALIFICATION, verified against the instruction's
computed operand) before reinjecting #PF.  Result: livelock gone, decompressor
completes, ~36 KB of real kernel log, exits over 150 s down from ~1.4 M to <2000.

**The kernel now boots to ~2.55 s and stops at a NEW, separate issue** in
ACPI / IO-APIC bring-up:
```
[    2.515723] CPU topo: Allowing 2 present CPUs plus 1 hotplug CPUs
[    2.527722] memblock_alloc_try_nid ... io_apic_init_mappings+0x37/0x1e0
[    2.553900] memblock_reserve: [0x3ff66d40-0x3ff66d8a] ...
```
That is the next investigation: `io_apic_init_mappings`.

Rig facts confirmed:
- The emulated Penryn does NOT allow the preemption timer (`IA32_VMX_PINBASED_CTLS`
  allowed-1 = 0x3F, bit 6 refused), so reason-52 RIP sampling is impossible here;
  the sampler is fed from the exception path instead and logs the refusal.
- Host DEBUG now goes to **COM2** (`PcdSerialRegisterBase 0x2F8`, DSC line ~64)
  because the guest owns COM1 and interleaving shreds host output.  `bc_fast.txt`
  now has a `com2:` line writing `com2_st.out`.
- `GUEST_IA32_EFER` (0x2806) unsupported by the model ? harmless.

## MILESTONE ? Linux boots to /init under VMX non-root (commit 860a8d2)

Three real bugs were fixed in sequence; each was found by measurement, not guess:

1. **`4d06c00`** per-exit DEBUG flood starved the DXE dispatcher (the firmware's
   timer EOI path costs 8 VM exits/tick; ~7 ms of serial per exit).
2. **`202f73e`** PAE identity PDPTE was Present-only; bit 1 is R/W. All three
   users of that table (SIPI stub, VM86 thunk, PG=0 window) would have faulted
   on every store.
3. **`38fffcf`** CR2 is not a VMCS field and was not restored on #PF
   reinjection. Linux's decompressor identity map grows *only* through its own
   #PF handler reading CR2, so it re-mapped page 0 forever (11.4k exits/s).
4. **`860a8d2`** the MSR-load arena was allocated `EfiRuntimeServicesData`, which
   the container loader reports to Linux as USABLE ? so Linux's vmemmap landed
   on it and clobbered the entry (`VMX LoadMSRs 1: broken msr index`).

Current state: kernel reaches **t=44.9 s**, `Run /init as init process`,
userspace PIDs running, 0 panic/BUG/Oops/#PF, 0 bare metal, 0 VMABORT.
Non-fatal warnings left: `ioremap: invalid physical address 3fb7b000` (6.85 s)
and `unable to open an initial console` (27.54 s).

**This is the baseline the original goal needed.** Remaining work, in the order
the goal requires (one at a time, each must end with Linux still reaching /init):
- **x2APIC** ? MADT type-9 rewrite verifies; Linux cannot demonstrate it because
  `CONFIG_IRQ_REMAP=n` (see `docs/X2APIC_ROOT_CAUSE.md`).
- **S3** ? armed and registered, suspend/resume cycle never exercised.
- **VM86 real-mode thunks** ? implemented, never entered (no thunk has been hit
  in any successful boot yet). This is the one that removes the VMXON deferral,
  which is the actual architectural prize for Windows.

Rig notes: host DEBUG on COM2 (`PcdSerialRegisterBase 0x2F8`); `bc_fast.txt` has
a matching `com2:` line. `VmxExit.c` still carries an observational exit ring
(VmxDiagPutC/PutHex/PutDec/Dump) - useful, keep it until the features are done.

## UPDATE 3 ? x2APIC verified; S3 cycle proven (commits ed805a0, e1ed836)

- `ed805a0`: the 16550 lib was bursting 16 bytes into a FIFO nothing drained, so
  14 of every 16 were dropped (77k overruns/run) and every long DEBUG line
  arrived shredded. `PcdSerialFifoControl|0x00` (byte pacing) makes the whole log
  readable. Also the S3 self-test trigger moved 2 s -> 40 ms, because the loader
  calls ExitBootServices 100 ms after ReadyToBoot and timer events never fire
  after that.
- `e1ed836`: stop logging the expected GUEST_IA32_EFER (0x2806) VMREAD failure
  from a per-exit path - it was 2845 ERROR lines/boot (87% of the log). Driver
  log 3251 -> 402 lines/boot.

**x2APIC: VERIFIED.** Driver self-test `tpr=0x20 ldr=0x1 svr=0x10F isr=0x0 id=0`;
MADT type-9 rewrite lands; guest prints `x2apic enabled` and `APIC: Switched APIC
routing to: physical x2apic`; guest still reaches `Run /init`. Note this means the
earlier `CONFIG_IRQ_REMAP=n` analysis was about the *interrupt-remapping* path
only - the BIOS-enabled path (`check_x2apic`) works.

**S3: cycle proven, resume incomplete.** Suspend (0x2400 -> PM1a_CNT 0xB004) ->
firmware S3 resume (S3Resume2Pei + boot script) -> dispatch hook -> hypervisor
re-armed + BSP re-launched into non-root, all confirmed in COM2. Two gaps:
- A. This guest cannot request S3 (`ACPI: PM: (supports S0)`, no CONFIG_SUSPEND);
  the pre-OS trigger is currently the only way in.
- B. After resume the firmware stops booting: no second `[SELFTEST] entry`, and
  neither the harness's nor the driver's timer fires again. Prime suspect: the
  guest's timer interrupt path (PIT/IRQ/PIC or interrupt-injection config) is not
  restored by the re-arm path, so no timer interrupt ever arrives.

Next: fix B (S3 resume must resume *booting*, not just re-arm), then VM86 real-mode
thunks (still never entered).

## CORRECTION ? S3 "resume stops booting" was an observability artefact

The post-resume line `S3 resume: BSP re-launched into VMX non-root ...` is printed
AFTER the VMLAUNCH, i.e. by GUEST code that reached the serial via a VM exit. After
it the guest never exits again - zero further VM exits, no serial, no reset.

But comparing against the Nov-23 pass log, that hook was followed by firmware DEBUG
on COM1 (`ExecuteBootScript`, `S3BootScriptDone`, `SwitchStack`, `Install PPI`).
The firmware DEBUG is now on port **0x402, which this Bochs build does not
implement** (iodebug maps only 0x8A00; port_e9_hack only 0xE9), so ALL OVMF DEBUG
is discarded. So "the resumed firmware looks dead" is NOT evidence of breakage.

Next step (needs an OVMF rebuild): give the firmware a real sink -
`PcdDebugIoPort|0xE9` in OvmfPkgX64.dsc + `port_e9_hack: enabled=1` in the bochsrc
(clean, out-of-band, lands in the Bochs log), or put OVMF DEBUG back on COM1 for S3
runs. Then diff against `out\s3_cycle_pass.log`.

Also: a true OS-level S3 cycle needs a guest that suspends - this kernel reports
`ACPI: PM: (supports S0)` (no CONFIG_SUSPEND), so it can never write PM1a_CNT
itself. The pre-OS trigger remains the only way in.

Bonus bug found in the S3 run: 15x `[CPU1] CPU 1 started up by APIC, but was not
halted at that time` + `prefetch: EIP [00010000] > CS.limit [0000ffff]` - the AP
park-stub entry is NOT clean, it ends up fetching past its 64 KiB segment.
Whether Bochs implements port 0x402 matters for every future diagnosis: do not
trust "no firmware output" as "firmware stopped".

## UPDATE 4 ? S3 fully verified end-to-end (commit 9e877cc)

The earlier "post-resume stall" was an **observability** error: OVMF was logging at
VERBOSE (228 KB) which buried the S3 messages. Rebuilt OVMF at ERROR|INFO (93 KB)
and the whole resume sequence is now visible:

```
Enter S3 PEIM / Waking Vector = 0
S3ResumeExecuteBootScript() / transfer control to Standalone Boot Script Executor
EFI_BOOT_SCRIPT_DISPATCH_OPCODE
BootScriptExecuteDispatch - 0x3FB3581E      <- driver's re-arm hook
ExecuteBootScript - 0x3FB17018              <- script continues AS A GUEST
S3_BOOT_SCRIPT_LIB_TERMINATE_OPCODE
S3BootScriptDone - Success                  <- finished under the hypervisor
Call SwitchStack() to return to S3 Resume in PEI Phase
Install PPI: 88C9D306-...
```
Driver side: `S3 resume: guest rsp=0x3FB05DD0 caller=0x3EB5AC2D`.

So: suspend -> S3 reset -> OVMF resume -> boot-script dispatch hook re-arms VMX
(VMXON, AP parked, BSP relaunched as guest) -> rest of the boot script executes
virtualized -> control returns to PEI. Matches `s3_cycle_pass` line-for-line.

Enablers that had to be right: S3 test trigger 2 s -> 40 ms (else it loses the race
with the loader's 100 ms ExitBootServices); byte-paced debug UART; and the remote
Bochs debugger driven with a scripted command file (`pb <caller>; c; r; u`) to prove
the resumed guest is executing.

**Cannot be tested on this rig:** the OS hand-off (`Waking Vector = 0`). The
artificial pre-OS test has no OS, and this kernel reports `ACPI: PM: (supports S0)`
(no CONFIG_SUSPEND) so it never writes PM1a_CNT. With a suspend-capable guest,
S3Resume2Pei jumps into the OS resume code with the hypervisor already re-armed -
the path just verified, one jump further.

Post-change check: Linux still reaches `Run /init` + `random: crng init done`, no
panic; `x2APIC self-test OK ... id=0`; guest `x2apic enabled`; S3 armed with the
self-test trigger OFF (production config).

## Goal status
- x2APIC: VERIFIED.
- S3: VERIFIED (hypervisor + firmware resume path); OS hand-off untestable here.
- VM86 real-mode thunks: STILL NEVER ENTERED - the last item, and the one that
  removes the ExitBootServices deferral (the mechanism behind every silent
  bare-metal boot on CloverEFI).

## CORRECTION ? VM86 is NOT "never entered"; be precise about which path

I previously wrote "VM86 real-mode thunks: still never entered". That was imprecise
and the distinction matters:

- **SIPI -> virtual-8086 (AP bring-up): EXERCISED EVERY BOOT.** `SSE42HV_SIPI_VM86 1`
  (`Internal.h:27`) means a SIPI-launched AP is not interpreted: `Sipi.c:5412+`
  builds a VM86 guest (`SipiSetupVm86Guest`, `Sipi.c:5188`) and the CPU executes the
  16-bit stub natively - CS:IP = vector<<12:0, 64 KiB segments, CPL 3, paging on
  over the host identity tables, CR4.VME so the stub's `int n`/`cli`/`sti` are
  virtualised. Evidence every boot: `[Sse42Hv] AP1 launched into VMX non-root
  (guest resumed)`; `VmxExit.c:102` documents that only the privileged transitions
  (`lgdt`, `mov cr0`, ...) come back as #GP. The old
  `SipiRealModeEmulation` interpreter is fallback only and cannot even decode the
  park stub's 0F-prefixed VMXON.
- **SIPI->VM86 park stub during S3 resume: NOT exercised.** `S3VmxReArm` parks the
  AP by INIT (reason 3 exit; `S3Resume.c:660-690`, with the `ParkRequested`/`ParkFlagAddr`
  handshake in VmxExit.c) and that won - exit histogram shows reason 3 = 1 and
  `S3 resume: 1/1 AP(s) parked`. The two-SIPI park stub is only the fallback
  (`S3Resume.c:695-712`).
- **BSP real-mode thunks (`VmxEnterVm86RealMode`)**: still not exercised - no
  `thunk: CR0.PE=0` has been observed. This is the path that removes the VMXON
  deferral, i.e. the actual architectural prize.

Cheap next experiments: (a) add a test flag that skips the INIT-park handshake to
force the SIPI->VM86 park stub during a resume; (b) use a guest that can suspend
(CONFIG_SUSPEND, or a ring-0 suspend trigger in the initramfs) to exercise the
`Waking Vector != 0` OS handoff.

CONFIG_SUSPEND is a SEPARATE axis - it only blocks OS-initiated suspend (the guest
writing PM1a_CNT and setting the FACS waking vector). It has nothing to do with
SIPI/VM86.

## UPDATE 5 ? CloverEFI/BIOS chain boots; two BIOS-specific blockers; SSE4.x VM86 limit

### CloverEFI thread now boots (the real-hardware path)
Image is geometry-exact: 330,301,440 B = 645,120 sectors = 640x16x63, real MBR
partition entry with CHS (2,0,33)...(639,15,63) + LBA 2048/643,072, FAT32 volume
exactly filling the disk, BOTH FATs written, BOOT = Clover boot7, boot0af in the
MBR, boot1f32 in the VBR (tools\make_clover_bios.py, bochstest\clover_bios.img).

Chain boots in ~8.2 s: SeaBIOS -> boot0af -> boot1f32 -> \BOOT -> CloverEFI ->
SelfTest.efi -> container at 0x20000000 -> driver loads. The driver DETECTS
CloverEFI ("CloverEFI detected - deferring VMXON to ExitBootServices"), x2APIC
self-test OK, KAT pass. This is the configuration that matters for real hardware.

Two BIOS-specific blockers (both found with port 0xE9 markers, VMX_MARK in Vmx.c):
1. **The driver's DEBUG() serial writes HANG under SeaBIOS/Clover** - the log stops
   mid-line because the 16550 lib waits for TEMT|TXRDY forever. With
   DebugLib|BaseDebugLibNull the whole init completes (markers A..G) and the
   harness gets driver StartImage -> 0. Fix to design: a bounded/paced debug
   writer, or do not log until the UART is known-good.  THIS WOULD HANG ON REAL
   HARDWARE - highest-priority fix for the physical bring-up.
2. The harness depended on ReadyToBoot, which CloverEFI never signals. A 5 s
   fallback timer was added (SelfTest.c, both copies), but the harness still stops
   right after driver StartImage - it appears to hang inside CreateEventEx/SetTimer
   on Clover. Next: instrument that, or bypass by booting directly when
   CreateEventEx is unsupported.

### SSE4.x emulator is long-mode only (VM86 gap, deliberate)
HandleException (VmxExit.c:942) routes EVERY #UD to EmulatorEmulate() and injects a
real #UD if the bytes are rejected - nothing is silently swallowed. But the
emulator decodes only 32/64-bit encodings:
- default operand size is hardcoded (Emulator.c:832 POPCNT r16 = 66 F3 0F B8; :911/:937
  CRC32 r/m16), so 66 has the WRONG meaning in a 16-bit segment;
- no 16-bit ModRM addressing (Emulator.c:649-720 assumes 32/64-bit: mod==0/rm==5 is
  RIP-relative, mod==2 is disp32);
- no segment base added (the read/write helpers take flat linear addresses).
Register-operand forms work (the Win11 long-mode case). Memory-operand forms in VM86
or any 16-bit segment mis-decode length and effective address, and the RIP advance can
be wrong. Exposure today is low only because the VM86 paths are OUR stubs
(no SSE4.x in INT 10h/13h); it becomes real for a guest running VDMs (NTVDM) or
16-bit protected-mode SSE4.x code. Fix needs CS.D/CS.L-driven operand+address size,
16-bit ModRM, segment bases, and KATs (POPCNT AX,[bx], CRC32 EAX,[bx+si] from VM86).
NOT implemented - decoder change with real regression risk; do it deliberately.
Nested virtualization stays impossible on Wolfdale regardless.

## UPDATE 6 ? VM86 SSE4.x emulation done (8da9f5c); deferral message was a lie (5059ebb)

### VM86 SSE4.x emulation IMPLEMENTED, 33/33 KAT PASS
The emulator now resolves mode per instruction:
- `Decode()`: Mode16/Addr16/OpSize16 from the decoder mode + 66/67 as TOGGLES (16-bit
  default in a 16-bit context, 32/64 in long mode); REX.W stays long-mode-only; SIB
  parsed only when !Addr16.
- `EmulatorEmulate()`: mode derived from the guest's CS (L=bit13, D=bit14).
- 16-bit addressing: [bx+si] [bx+di] [bp+si] [bp+di] [si] [di] [bp] [bx],
  mod=0/rm=6 = disp16 absolute, offset wraps at 64 KiB.
- Segment base added (SS for BP-based, DS otherwise, override wins), read from the
  VMCS guest segment bases - previously only FS/GS were handled.
- POPCNT/CRC32 width from OpSize16 instead of Has66.
New KATs: POPCNT16_MEM_VM86 (F3 0F B8 07), POPCNT32_MEM_VM86_66 (66 F3 0F B8 07),
POPCNT32_SSDI_VM86 (66 36 F3 0F B8 85 34 12). Invariant: 33 PASS / 0 FAIL, and the
OVMF boot is unregressed (Linux -> Run /init). Strictly additive, every branch gated.

### The "deferring VMXON" message was stale, not the code
`SSE42HV_VM86_REALMODE_THUNKS` is 1 and `DxeMain.c:1908` already sets
`mVmxDeferred = FALSE` - VMX is armed at driver entry on EVERY firmware, CloverEFI
included, and the real-mode calls run as VM86 guests (`VmxExit.c:1845`). The
ExitBootServices deferral is dead code unless the macro is 0. `5059ebb` removed the
misleading "deferring VMXON to ExitBootServices" print that made the Clover run look
like it was waiting for an event. ReadyToBoot is not needed by the driver at all; it
was only the test harness's kernel-injection trigger (now has a 5 s fallback).
Tidy-up later (zero risk): delete mCloverEfi / mVmxDeferred /
PcdSse42HvDeferVmxonToExitBootServices once real Clover thunks have run.

### Goal status at this point
- x2APIC: VERIFIED.
- S3: VERIFIED (hypervisor + firmware resume path; OS hand-off untestable here).
- VM86: AP SIPI path every boot; BSP real-mode thunk path armed at entry; SSE4.x
  16-bit decode now correct + regression-tested.
- CloverEFI chain: boots to our driver in 8.2 s. TWO BLOCKERS remain for an
  end-to-end BIOS run: (a) the driver's DEBUG() serial writes HANG under
  SeaBIOS/Clover (16550 spins on TEMT|TXRDY; BaseDebugLibNull completes) - WOULD
  HANG ON REAL HARDWARE, fix first; (b) the harness hangs in CreateEventEx/SetTimer
  after driver StartImage - the test loader needs a BIOS-safe boot trigger.

## CORRECTION (again) ? the Clover hang is a CR0 TRAP bug, not the 16550

Baseline measurement on the Clover/SeaBIOS chain (HEAD artifact, unmodified): the
DEBUG writer did NOT stall - 4 boots each wrote ~3.3 KB to COM2 at normal rate. Then
Bochs logged:

  check_CR0(0x60000030): attempt to clear CR0.PE/CR0.PG in vmx mode!
  exception(): 3rd (13) exception ... resetting
  RIP=0xCE, CS base 0x98000   (a 16-bit firmware/GRUB real-mode thunk)
  10.6 ms after VMXON

So the firmware's real-mode thunk executes `mov cr0` clearing PE while CR4.VMXE=1,
Bochs faults it, and the guest triple-faults (reset). Crucially this means the CR0
write was NOT trapped: if it had been, the VMCS CR0 guest/host mask would have
produced a VM exit and `HandleCrAccess` -> `VmxEnterVm86RealMode` would have turned
the transition into a VM86 guest - which is exactly what
SSE42HV_VM86_REALMODE_THUNKS exists to do.

**This is also the true reason the ExitBootServices deferral existed**: it dodged a
missing CR0.PE trap. Fix the trap and the deferral is genuinely unnecessary, which is
what commit 4e7f72f already assumed.

Next: find why PE is not in the CR0 mask (or why the write bypasses it), route
guest CR0.PE transitions into VmxEnterVm86RealMode/VmxLeaveVm86RealMode, and verify
the triple fault disappears on the Clover chain while OVMF stays unregressed.

Lesson: do not trust a truncated log as evidence of a blocked writer until the reset
path has been excluded - Bochs checks CR0 writes and the failure looked like a hang.

## ROOT CAUSE of the Clover triple fault, and the designed fix (not yet applied)

Mechanism (precise): we VMXON at DXE entry but VMLAUNCH the BSP only at the END of
the entry routine. Everything in between runs in **VMX root with CR4.VMXE=1**. Clover/
GRUB code at that point executes a real-mode thunk whose `mov cr0` clears PE; in root
nothing traps that, Bochs's `check_CR0` fires, and the guest triple-faults and RESETS.
Symptoms that follow from it: the DEBUG line is cut mid-string (the CPU stopped, the
port is fine), port-0xE9 markers stop at 'D', and `[SELFTEST] entry` appears TWICE
because the machine rebooted, not because the driver loaded twice.

So the VM86 thunks cannot help yet: they only intercept real-mode transitions once the
code is a *guest*, and at that moment it is still root.

**Designed fix:** after the BSP's `VmxInitialize`, **VMLAUNCH immediately**, so the
remaining entry work (AP bring-up, S3 hook, EBS registration, protocol install) runs
from GUEST context where thunks are intercepted and VM86-virtualised. The alternative
(RaiseTPL(TPL_HIGH) across the whole arm) risks blocking inside StartupAllAPs, so the
reordering is preferred. One thing to check: the park-VMCS build currently assumes the
BSP VMCS is still clear.

Also committed meanwhile:
- `f61524e` bounded serial library `Sse42Hv/Sse42HvSerialLib` (explicit 8N1/divisor/
  IER=0/FIFO-off init, bounded TEMT poll of 200k pauses, drop-byte on timeout, 'T' on
  first timeout and 'X' on give-up via Bochs port 0xE9, self-disable after 8). A debug
  print can no longer hang the hypervisor. OVMF verified: 33/33 KAT, x2APIC OK, boot to
  userspace, 0 T/X markers.
- NOTE: two agents were both assigned the bounded serial lib; `driver-quiet` committed
  `f61524e` as the base and is holding off building while `bounded-serial` finishes the
  spec work. Check for that collision before building.

## FINAL DIAGNOSIS of the Clover triple fault (register-level proof) + the fix

Bochs register dump at the moment of failure:
```
RAX=0x0000000060000030     <- the CR0 value being written: PE=0, PG=0
CS=0008 base=0x00098000 D=0 -> CS.mode=16 (16-bit compatibility mode)
EFLAGS=0x00010002          -> IF=0, i.e. our own TPL_HIGH CLI is still in force
RSP=0x3FD095F0 (our 64-bit driver stack), EFER=0x500 (LME|LMA)
preceded by: two VMXReadRevisionID lines (our VMCLEAR/VMPTRLD)
```
So this is NOT preemption and NOT a UART stall: a **synchronous firmware call made
from inside our arm window** runs 16-bit code (a Clover/SeaBIOS BIOS thunk at 0x98000)
which executes `mov cr0` clearing PE/PG while we are in VMX root with CR4.VMXE=1.
Bochs faults it, the guest triple-faults and RESETS - which is also why `[SELFTEST]
entry` appeared twice (a reboot, not a double load).

The TPL_HIGH guard is already raised before VmxInitialize (`DxeMain.c:1899-1905`), so
the exposure is the firmware calls INSIDE the window: StartupAllAPs, S3ResumeInit's
LocateProtocol + AllocatePages, two CreateEventEx, InstallMultipleProtocolInterfaces.

### Fix (authorised, in progress)
Shrink the arm window to pure memory work:
1. Hoist EVERY firmware call above VmxInitialize (allocations, protocol lookups, event
   registration, protocol install, Stall, and the AP bring-up).
2. Split S3ResumeInit into a firmware "prepare" phase (before arming) and a memory-only
   "arm" phase (after VMXON).
3. Then: VMXON -> build the AP park VMCSes (memory + VMWRITEs only; must stay before
   the launch because it re-VMPTRLDs) -> VMLAUNCH immediately.
4. Audit mechanically: every EDK2 BootServices/Protocol call in the entry path must be
   above the VMXON point. That audit is the real deliverable - it turns this into a
   property rather than a one-off fix.

Verify both rigs: Clover chain (no check_CR0, no "3rd (13) exception ... resetting", no
duplicate [SELFTEST] entry, markers past 'D') and OVMF (33/33 KAT, x2APIC, S3 ARMED,
Linux -> Run /init).

## CURRENT BLOCKER: five firmware calls still inside the VMXON..VMLAUNCH window

AUDIT of `Sse42HvDxeEntry` (`work\Sse42HvDxe\DxeMain.c`), as of `f61524e`:

| Line | Call | Firmware? |
|---|---|---|
| 1857 | gBS->LocateProtocol(gEfiMpServiceProtocolGuid) - ABOVE window | yes, OK |
| 1905 | gBS->RaiseTPL(TPL_HIGH) - the guard | OK |
| **1915** | **VmxInitialize() = VMXON** | window START |
| 1929 | MpServices->StartupAllAPs | **firmware - MUST MOVE** |
| 1965 | S3ResumeInit -> LocateProtocol + AllocatePages + S3SaveState->Write + GetProcessorInfo | **firmware - MUST MOVE** |
| 1991 | Sse42HvAcpiApplyS3Policy | NO - audited 0 gBS/gRT, memory only, MAY STAY |
| 2006 | gBS->CreateEventEx(ExitBootServices) | **firmware - MUST MOVE** |
| 2026 | gBS->CreateEventEx(ReadyToBoot) | **firmware - MUST MOVE** |
| 2043 | gBS->InstallMultipleProtocolInterfaces | **firmware - MUST MOVE** |
| **2082** | **AsmVmxLaunchTrampoline(0) = VMLAUNCH** | window END |
| 2099+ | UninstallMultipleProtocolInterfaces + RestoreTPL (error paths) | post-teardown, OK |

These are the remaining exposure: any of them can dispatch firmware that thunks to
real mode, which triple-faults in root (see the register-level proof above).

### The recipe (hand-edit; a scripted split was attempted and reverted - unsafe)
1. `S3Resume.c`: rename the function to `S3ResumePrepare`, stop it after
   `S3SaveState->Write (DISPATCH)`; add `VOID S3ResumeArm (EFI_PHYSICAL_ADDRESS
   ParkLowPage, UINTN NumCpus)` containing the existing `if (!VmxOn) ... else for (i = 1;
   i < NumCpus; i++) {...}` block VERBATIM, with `LowPage` -> `ParkLowPage` and the two
   `return EFI_*` turned into DEBUG + return. Pass the two values from the entry; no
   statics needed.
2. `DxeMain.c`: move `S3ResumePrepare`, the `StartupAllAPs` block, both `CreateEventEx`
   calls and `InstallMultipleProtocolInterfaces` ABOVE `OldTpl = gBS->RaiseTPL`,
   keeping their relative order; save ParkLowPage/NumCpus from the prepare call.
3. Replace the `{ VmxInitialize ... }` block with, in order: RaiseTPL -> VmxInitialize
   -> S3ResumeArm(ParkLowPage, NumCpus) -> Sse42HvAcpiApplyS3Policy -> VMLAUNCH.
   Keep the error paths and the post-teardown RestoreTPLs.
4. Re-run the audit: ZERO firmware calls between the VMXON and VMLAUNCH lines. Then
   build and verify both rigs.
5. Commit the combined result, including the currently unowned/uncommitted
   `DxeMain.c` TPL-guard patch already in the working tree.

Note: a mechanical split of S3Resume.c was attempted and REVERTED because the park-build
block uses enclosing-function locals (LowPage, NumCpus, Slot, Status, Err); that is why
this must be hand-edited. Last verified state remains `f61524e` (OVMF 33/33 KAT, x2APIC,
S3 ARMED, Linux -> Run /init). Clover still triple-faults until the refactor lands.

## RESOLVED: Clover CR0 triple fault ? and the arm-window refactor is UNNECESSARY

FIX (one uncommitted change in DxeMain.c): `OldTpl = gBS->RaiseTPL (TPL_HIGH_LEVEL)`
immediately BEFORE `VmxInitialize`, restored in guest mode right after
`AsmVmxLaunchTrampoline` returns (and on the three pre-launch error paths, after
`VmxTeardown` has cleared VMXE). That is all.

Root cause (final): firmware event-notify dispatch runs a 16-bit BIOS thunk in VMX
ROOT during the arm window; with CR4.VMXE=1 its `mov cr0` (PE=0) is an architectural
#GP, and Bochs's `check_CR0` is the report. TPL_HIGH blocks the dispatch, which is why
a one-line guard suffices.

Two hypotheses were WRONG and should not be revisited:
- "CR0 mask does not trap PE" - no guest exists before VMLAUNCH, and the mask is
  written later at VmxSetupVmcsGuest. The mask config is CORRECT: CR0 mask =
  PE|PG|CD|NW, CR4 mask = OSXSAVE|VMXE, read shadows written (Vmx.c:863-867), PE/PG/
  VMXE all trapped.
- "shrink the arm window / hoist all firmware calls" - NOT NEEDED. The TPL_HIGH guard
  solves it; do not do that refactor.

Clover/SeaBIOS measurement with the fix: `check_CR0`=0, `3rd (13) exception`=0,
ONE boot only (was 4 resets), E9 markers progress (ACDEFG...), driver KAT 33/33 PASS
UNDER CLOVER, and VMLAUNCH SUCCEEDS.

## NEW (last) DEFECT: the VM86 guest-state conversion is rejected
The chain now reaches the real-mode thunk and dies one layer deeper:
```
previous exit reason 28 (CR access), this one 33
basic=33 (InvalidGuestState) instr_error=0xC  RIP=0xCE  CS base=0x98000
```
So `HandleCrAccess` correctly took the exit (reason 28) and called
`VmxEnterVm86RealMode`, but the constructed VM86 guest state fails VM-entry
validation. The bug is inside the VM86 guest-state build, not in the trapping. That is
the next concrete defect to fix - and note it is the FIRST time the BSP real-mode
thunk path has ever executed, which is the last unverified piece of the original goal.

## LAST DEFECT, diagnosed (VM86 guest-state build) ? two fixes specified

Found by code inspection in `VmxEnterVm86RealMode` (`VmxExit.c:1980`):

1. **GDTR/IDTR are never programmed.** The function leaves `VMCS_GUEST_GDTR_*` /
   `VMCS_GUEST_IDTR_*` at the guest's long-mode values (Bochs logged the firmware GDT
   limit as `0x1F` at that instant). **SDM Vol. 3C 26.3.1.2: with RFLAGS.VM = 1 the
   GDTR and IDTR limits MUST be 0xFFFF**, otherwise VM entry fails with invalid guest
   state - exactly the observed `basic=33 InvalidGuestState, instr_error=0xC`.
   Fix: four VmxWrite calls (bases 0, limits 0xFFFF) - precisely what
   `SipiSetupVm86Guest` already does, so copy that.

2. **Latent, same function:** all six segments are written `Sel=0, Base=0`, so once the
   entry succeeds the thunk would execute at `0:0xCE` instead of `0x9800:0xCE`. The
   CS/SS/DS/ES selectors must come from the saved values (`Ctx->Vm86SavedCs`) with
   Base=0 and RPL 3, per the VM86 checks.

Success criterion for this defect is NOT "VMLAUNCH succeeds" - it is **the BIOS call
returning** (an INT 10h / INT 13h thunk completing and control coming back to the
firmware).

## Refactor formally CANCELLED
The TPL_HIGH guard is sufficient (Clover: check_CR0=0, no 3rd (13) exception, one boot,
VMLAUNCH OK). The arm-window audit is kept only as documentation of a hardening goal
("memory-only between VMXON and VMLAUNCH"), NOT a correctness requirement. Do not do
the hoist / S3ResumePrepare split.

## Clover STATUS: root-mode crash + DEBUG hang GONE; one VM86 entry fix remains

Measured on the Clover/SeaBIOS chain (`lb_vm86a.bin`, EFI sha256 DD0A06FA...):
- Bochs: `check_CR0` 0 (was 4), `3rd (13) exception ... resetting` 0 (was 4),
  `Booting from` 1 (was 5) - NO reset at all.
- Driver log: 158 lines / 7,102 B (was 4 boots truncated mid-line); **KAT 33/33 PASS
  under Clover**; E9 markers `ACDEFG`; VMLAUNCH succeeded.
- THRE timeout diagnostic: 0 occurrences, no T/X marker -> the UART was never the
  problem (confirmed: the truncated log was a triple fault mid-write).
- OVMF regression: none (KAT 33/33, x2APIC self-test OK, S3 ARMED, Run /init, 0 panic).

### The ONE remaining defect (precisely located)
VM entry to VM86 is still rejected: `basic=33 InvalidGuestState instr_error=0xC RIP=0xCE`.
The WIP commit `3239e2c` already fixed the GDTR/IDTR limits (0xFFFF) and CS selector
0x9800. What remains, from the dump (`guest RFLAGS=0x2`, `entry ctls=0x13FB`, `RIP=0xCE`):
1. **Clear EFER.LME/LMA on VM86 entry and restore on leave** - `VmxPrepareGuestEntryMode`
   re-derives IA-32e from `GuestEfer`, which is still LMA=1, so VM86 entry is illegal.
2. **Skip the `gGuestCurrent->Orig*` write-back while `GuestVm86Mode`** -
   `VmxExit.c:3477-3481` unconditionally rewrites GUEST_RIP/RFLAGS/RSP from the saved
   long-mode values AFTER `VmxEnterVm86RealMode`, undoing the VM86 setup (that is why
   RIP came back as 0xCE with RFLAGS=0x2 instead of the VM86 state).

Success criterion: **the BIOS thunk RETURNS** (an INT 10h/INT 13h completing and control
returning to firmware), not merely VMLAUNCH succeeding.

Still unexercised after that: the harness `CreateEventEx`/`SetTimer` stall (it has never
run because `StartImage` never returned).
CR0/CR4 trapping confirmed CORRECT and not implicated: Cr0Mask = PE|PG|CD|NW,
Cr4Mask = OSXSAVE|VMXE, shadows written (Vmx.c:863-867); the crash was firmware in ROOT
before any VMPTRLD existed, not a guest bypass.

## VM86 state fixes landed (f900522) - state is now LEGAL; one hidden check remains

Implemented and verified on both rigs:
- save the **EFER shadow** (not the live MSR, which is the host's in root), clear
  LME|LMA on VM86 entry, restore on exit;
- force **IA-32e off** while GuestVm86Mode (VmxPrepareGuestEntryMode);
- **skip the Orig{RIP,RFLAGS,RSP} write-back** while GuestVm86Mode (those hold the
  long-mode values from the mov cr0 exit and were undoing the VM86 setup);
- **CS base = selector << 4** - Bochs's VM86 check requires base == selector << 4 for
  every segment; CS 0x9800 with base 0 failed it.

Clover/SeaBIOS: check_CR0 0, 3rd (13) exception 0, resetting 0, "Booting from" 1,
`[SELFTEST] entry` = **1** (no reboot), markers A..G then `textconfig: notify callback`,
**KAT 33/33 PASS under Clover**, and the guest state is now a legal VM86 state:
```
entry ctls 0x11FB (IA-32e off)  guest EFER 0x0  RFLAGS 0x20002 (VM=1)
CS sel 0x9800 base 0x98000 limit 0xFFFF AR 0xF3
SS/DS/ES/FS/GS sel 0 limit 0xFFFF AR 0xF3  LDTR unusable  TR 0x18/0x67/0x8B
GDTR 0/0xFFFF  IDTR 0/0xFFFF  activity 0  interruptibility 0  RIP 0xD1
```
OVMF: 33/33 KAT, x2APIC self-test OK, S3 ARMED, Run /init, no panic, no thunk activity.

### ONE check still fails: basic=33 InvalidGuestState (every dumped field passes)
Leading suspect: **entry controls 0x11FB lack bit 13 "load IA32_EFER"**, so the guest
inherits the HOST EFER (LMA=1) while the IA-32e entry control says off - exactly the
mismatch that yields InvalidGuestState. The driver already routes EFER through the
VM-entry MSR-load list because GUEST_IA32_EFER (0x2806) does not exist on this model.
Caveat: Bochs gates EFER handling on BX_VMX_EFER, which the Penryn model does NOT
enable, so bit 13 may be refused - check before relying on it.

**Next step (small, decisive):** Bochs never logs which check fired at the current log
level. Add one BX_ERROR in `VMenterLoadCheckGuestState` (or raise the log level) to
print the failing check name, then apply exactly the fix it names. This is the last
unknown on the whole Clover path.

## ARCHITECTURAL QUESTION (open, decisive experiment running)

`instr_error=0xC` is SDM Table 30-1 VMX instruction error **12 = "VM entry with invalid
MSR loading"** - NOT a guest-state field check. That explains why every dumped field is
legal and why Bochs prints no `VMENTER FAIL:` line.

The only MSR in our VM-entry load list is EFER, and since `f900522` it carries
`LME|LMA = 0` while the host is in long mode - loading that value is believed to be what
fails.

If true, **VM86 entry is architecturally IMPOSSIBLE on Wolfdale-class hardware**: a
non-IA-32e guest requires EFER.LMA=0 at entry, and all three routes are closed -
`VMWRITE GUEST_IA32_EFER` (0x2806) unsupported (`err=2 insnerr=12` every run), the
MSR-load list fails, Unrestricted Guest is Westmere+.

Consequence if confirmed: the "run the firmware's real-mode thunk as a VM86 guest"
strategy cannot work on this CPU, so **CloverEFI needs the ExitBootServices deferral**
after all. That machinery is recoverable from `4e7f72f^` (in history, not lost).

Decisive experiment (running): while GuestVm86Mode, put the HOST's EFER (LMA=1) into the
load list, then run the Clover chain.
- failure CHANGES -> MSR-load theory confirmed -> VM86 impossible -> restore deferral;
- failure STAYS 0xC -> the list is not the culprit; next suspect is Bochs's PAT/EFER
  field handling.
Also probing: drop the EFER entry from the load list entirely.

## SOLVED: the VM86 entry blocker was MY OWN PAE R/W "fix" (202f73e)

Two theories disproved first:
- EFER/MSR-load (`instr_error=0xC` = "invalid MSR loading"): DISPROVED - putting the
  HOST's EFER (LMA=1) into the load list gave a BYTE-IDENTICAL failure.
- `instr_error=0xC` itself is STALE: Bochs error 12 is "unsupported VMCS component
  access" left behind by the failed VMWRITE 0x2806, and the VMLAUNCH guest-state-failure
  path never rewrites it. Do not trust that field.

REAL cause, from Bochs's own message "VMENTER: Guest State PDPTRs Checks Failed":
**PAE PDPTE bits 2:1 are RESERVED in legacy PAE and must be 0.** In IA-32e they are
merely ignored (SDM Vol.3A 4.5), so the same table cannot serve both modes the way I
assumed.
- For a legacy PAE guest (EFER.LMA=0, CR4.PAE=1) - which is exactly our VM86 state -
  bit 1 set makes VM entry fail the PDPTR check.
- `202f73e` added `VMX_PAGE_RW` to `Pdpt32` (the below-4GB 32-bit PDPT loaded as the
  VM86/SIPI/shadow-paging CR3), which is what broke VM86 entry.
- The host identity PDPT (`VmxHost.c:243`) must KEEP `VMX_PAGE_RW` - it serves the
  long-mode path, whose CR3 is the PML4.

FIX: clear bits 2:1 in `Pdpt32` only; leave the host identity PDPT alone. Clearing
bit 1 in `Pdpt32` cannot affect the long-mode path at all, because that path's CR3 is
the PML4 and its PDPTE R/W is ignored anyway. In legacy PAE the write permission comes
from the PDE/PTE, not the PDPTE, so this does not reintroduce the read-only problem I
thought I was fixing.

Lesson: `202f73e` was a real-looking fix that was WRONG for the legacy-PAE table and
right for the long-mode one - the two tables needed opposite treatment, and the reason
`instr_error=0xC` pointed elsewhere is that Bochs left a stale value there.

## DECISION: VM86 stays the path (do NOT restore the EBS deferral)

Rationale confirmed: a deferred start reintroduces exactly the failure mode that was
removed - an undispatched ExitBootServices notification leaves Windows on BARE METAL,
where it #UDs on POPCNT/SSE4.2. That race is worse than the VM86 bug, so fix VM86.

PENDING FIX (uncommitted in the working tree, `VmxHost.c`):
```c
Pdpt32[i] = (((UINT64)(UINTN)Pdpt[i]) & ~(UINT64)0xFFF) | VMX_PAGE_PRESENT;
```
Address + P only for the 4-entry 32-bit PDPT used as the VM86 guest's CR3, so PDPTE
bits 2:1 (reserved in legacy PAE) are clear. The PD entries keep VMX_PAGE_RW, so write
permission still comes from PDE/PTE. Do NOT touch the host identity PDPT
(`VmxHost.c:243`) - IA-32e ignores PDPTE R/W and U/S anyway.

### NEXT KNOWN ISSUE (flagged, not yet fixed)
The VM86 entry writes **SS/DS/ES with selector 0 / base 0**; only CS uses the snapshot,
although the snapshot captures them (`Vm86SavedSsSel/Base/Limit/Ar`, `VmxExit.c:1928`).
The thunk's stack lives on its own 16-bit SS, so once the PDPTR check passes a zero SS
puts the stack at linear `SP` in low memory and corrupts whatever is there - which will
surface as an apparently random failure a few instructions later. The VM86 check
requires `base == selector<<4` anyway, so writing SS (and DS/ES) from the snapshot via
the existing `VmxWriteSeg16` helper is a two-line change. Keep it as a SEPARATE commit
so the two effects stay separable in the logs.

### State
- OVMF: green (33/33 KAT, x2APIC self-test OK, S3 ARMED, Decompressing -> Run /init).
- Clover: no triple fault, no reset, one [SELFTEST] entry, markers A..G, KAT 33/33 under
  Clover, VMLAUNCH OK - refused ONLY by the PDPTE reservation check, which the pending
  change fixes.
- Tree: `f900522` + the uncommitted `VmxHost.c` PDPTE fix. `vm86-feasibility` holds the
  build slot for the measurement run.

## *** VM86 ENTRY IS POSSIBLE ON WOLFDALE - PROVEN ***

The "architecturally impossible" theory is DISPROVEN. With two two-line fixes in
`VmxHost.c`, the VM86 guest was entered and executed real guest code:

```
guest entered at cs=0x9800 rip=0xD1
[Sse42Hv] EXC#1 vec=13(#GP) rip=0xD1 err=0x0 cr2=0x0 cs=0x9800 rflags=0x30002
```
It reached its first privileged instruction - proof of a successful VM86 entry and real
VM86 execution. The early-arm design is VIABLE; the EBS deferral is NOT needed.

### The two fixes (both in VmxHost.c)
1. `Pdpt32[i] = (pdpt & ~0xFFF) | VMX_PAGE_PRESENT` - address + P ONLY. Bit 1 is
   RESERVED in a legacy PAE PDPTE (bits 2:1 must be 0). So `202f73e` was right for the
   long-mode identity PDPT and WRONG for this one; in legacy PAE the write permission
   comes from PDE/PTE, so clearing bit 1 costs nothing.
2. The first four 2 MiB PDEs need `U/S` (BIT2): VM86 runs at CPL3, so without it the
   thunk's first fetch faults (CPL3 #PF err=0x5 on a supervisor page).
   Patch file: `bochstest/vm86fe_pdpte_us_fix.patch` (needs re-basing - it does NOT
   apply to the current tree; the content is in the patch and in this note).
   Reference artifact that booted: `out/Sse42HvDxe_vm86fe_CU.efi` sha256 4791F725...

### Why two theories failed (keep this)
- host-EFER/MSR-load probe: BYTE-IDENTICAL failure, so the MSR list was never involved.
- `instr_error=0xC` is STALE: error 12 = UNSUPPORTED_VMCS_COMPONENT_ACCESS, left by the
  failed `VMWRITE GUEST_IA32_EFER` (0x2806) that precedes every launch; Bochs does not
  rewrite it on the guest-state-failure path. Bochs had been printing the real cause:
  `VMENTER: Guest State PDPTRs Checks Failed`.

### Next bug (state management, not an entry limit)
The SECOND entry after the driver's #GP reinjection still trips PDPTR: its guest CR3 is
`0x3FB61000` (the firmware's page tables, which the long-mode walker treats as a PML4).
The VM86 #GP/resume path must keep CR3 on the 32-bit PDPT across reinjection.

OVMF with the fixed build: KAT 33/33, x2APIC self-test OK, S3 ARMED, Run /init, 0 panic,
0 VM-entry failures, 0 resets. Tree now clean at `f900522` (the fix is NOT yet applied
there - apply it, then re-verify both rigs).

## VM86 FIX COMMITTED (4869711) - the firmware thunk EXECUTES

Three changes, all verified:
1. `VmxHost.c`: 32-bit PAE PDPT entries = **address + P only** (bits 2:1 reserved in a
   legacy PDPTE; setting R/W failed Bochs's "Guest State PDPTRs Checks Failed").
2. `VmxHost.c`: **U/S** in the first four 2 MiB PDEs (VM86 is CPL3; without it the
   guest took a user-mode #PF err=0x5 on its first fetch).
3. `VmxExit.c`: **CR3 invariant** - `VmxPrepareGuestEntryMode` re-asserts
   `VMCS_GUEST_CR3 = Pdpt32Phys` on every resume while `GuestVm86Mode`.

DECISIVE LOG - the thunk is running:
```
EXC#1 vec=13(#GP) rip=0xD1 err=0x0 cr2=0x0 cs=0x9800 rflags=0x30002
```
The guest entered VM86 at the firmware's `0x9800:0xD1` and executed until its first
privileged instruction - exactly the design intent. Clover: check_CR0=0, 3rd (13)
exception=0, resetting=0, one `[SELFTEST] entry`, markers A..G, KAT 33/33 under Clover.

### REMAINING: the SECOND entry after that #GP
Still trips PDPTR: `previous exit reason 0, this one 33`, exactly ONE PDPTR message in
the Bochs log. So the re-asserted CR3 is not reaching that entry - most likely
`VmxPrepareGuestEntryMode` is bypassed on the exception-resume path, or something later
in that path restores the long-mode CR3.

Next (assigned): dump `VMCS_GUEST_CR3`, `Pdpt32Phys` and the four PDPTEs at the failure
point plus which path reached the launch; then either move the CR3 re-assert into the
VM86 #GP/resume handler or re-order it after whatever writes CR3. Keep it a separate
commit from 4869711.

SUCCESS CRITERION (not "no PDPTR failure"): the #GP DELIVERED to the VM86 thunk, the
thunk's INT 10h/13h handler runs, and control returns to firmware.

## Second-entry search: three log-derived leads (from vm86-feasibility)

1. `DumpExceptionFault` reads `VMCS_GUEST_CR3` (`VmxExit.c:789`), so the
   `cr3=0x3FB61000` in the #GP dump - which comes from the FIRST, SUCCESSFUL entry -
   is the same value the failing second entry has. **If `Pdpt32Phys == 0x3FB61000`,
   the CR3 re-assert is a no-op and the suspect is the PDPTE CONTENTS, not a later
   CR3 overwrite.**
2. In the (pre-4869711) CU run the same dump's long-mode walker read
   `pml4e=0x3F01E021` at that CR3; interpreted as a legacy PAE PDPTE that qword has
   **bit 5 set**, which sits in the reserved mask alongside bits 2:1, so it would fail
   `CheckPDPTR`. If that really is `Pdpt32Phys[0]`, no re-assert can fix it - the table
   itself is wrong. NOTE: that artifact predates `4869711`, so re-read the table on a
   current build before concluding.
3. `mCr3Reasserts` is already printed in the failure dump, so it directly shows whether
   `VmxPrepareGuestEntryMode` ran on the resume path. If it did, the remaining suspects
   are the ordering after `VmxExit.c:3564` or the table contents.

## Repo state at this point
- HEAD `4869711` (the two `VmxHost.c` fixes + the CR3 re-assert). Tree otherwise clean;
  `VmxExit.c` dirty with driver-quiet's instrumentation.
- `out/Sse42HvDxe_vm86fe_CU.efi` (sha256 4791F725...) PREDATES 4869711 and is
  superseded. The architectural verdict from it stands: VM86 entry is possible on
  Wolfdale, OVMF green (33/33, x2APIC, S3, /init).
- No builds or Bochs sessions in flight; build slot with driver-quiet.

## SECOND ENTRY FIXED (0cf1017) - the thunk now takes its #GP

Dump test (one build, one run):
```
guest CR3 = 0x3FB61000   Pdpt32Phys = 0x3FB61000   Cr3Reasserts = 4
CR3[0] = 0x3F01E021  CR3[1] = 0x3F01F001  CR3[2] = 0x3F020001  CR3[3] = 0x3F021001
```
So the re-assert DID run and CR3 WAS the 32-bit PDPT - **the table CONTENTS were the
problem**. Each entry was `address | P | A`: walking the table sets the **A bit** in
memory, and a legacy PAE PDPTE has NO A/PWT/PCD/permission bits - the reserved mask is
bits 1-2 **and 5-8** (SDM Vol. 3A 4.4.1; Bochs `PAGING_PAE_PDPTE_RESERVED_BITS =
0xFFF00000000001E6`). That is why the FIRST entry passed and the SECOND failed.

Fix: `VmxPrepareGuestEntryMode` re-projects the four entries as `address | P` before
re-asserting CR3 for a VM86 guest (correct on real hardware too - those bits are
reserved there).

### Clover/SeaBIOS result
- PDPTR failures: **0** (was the last entry blocker)
- check_CR0=0, 3rd (13) exception=0, resetting=0, [SELFTEST] entry=1, markers A..G, KAT 33/33
- the thunk is PAST the second entry and takes the #GP it was always meant to take:
  `EXC#1 vec=13 rip=0xD1 cs=0x9800`
- then a #GP LOOP at the same RIP with `err=0x6B` (selector 0x68 | RPL3), and
  `insn: unavailable (walk of rip failed, pferr=0x19)` because the instruction-bytes
  walker reads CR3 as a PML4 while this guest is PAE.

### OVMF (final build): 33/33 KAT, x2APIC self-test OK, S3 ARMED, Run /init, 0 panic,
0 resets. Artifact `out\Sse42HvDxe_RELEASE.efi` 156,768 B sha256 418955F8C8967C02.

### Next layer (precise)
1. Make `GetGuestBytes`'s walker **PAE-aware** (walk CR3 as a 4-entry PDPT when the
   guest is non-IA-32e) - the `pferr=0x19` is a DEBUG ARTIFACT, not a guest fault.
2. Then handle the `err=0x6B` #GP so the thunk proceeds (selector-related, at the
   thunk's first instruction - likely a segment/selector operation in the real-mode
   stub).

## WHY err=0x6B LOOPS: CR4.VME routes exceptions through the IDT, and our IDTR is bogus

`HandleVm86Privileged` (`VmxExit.c:114`) covers cli/sti (0xFA/0xFB), hlt (0xF4), 0F 01
(lgdt/lidt/lmsw), 0F 20/22 (mov cr) and IN/OUT (0xE4-0xEF). **`INT n` (0xCD) is NOT
emulated.**

Today the thunk's INT 10h/13h only work because **CR4.VME=1** lets hardware dispatch
them through the V86 IVT. But VME ALSO routes *exceptions* through the **IDT**, and we
give the VM86 guest `IDTR = 0 / limit 0xFFFF` - so the IVT bytes are interpreted as
gates, every #GP delivery recursively #GPs, and **`err=0x6B` is precisely "delivery
through IDT[13]"**. That is the loop.

### The fix (two parts, small, commit on top of the walker commit)
1. **Drop BIT5 (VME)** from the VM86 guest's CR4 (currently `Cr4Fixed0 | BIT5 | BIT0` =
   PAE|VME). With VME off, exceptions are delivered the classic VM86 way through the
   IVT - exactly what a real-mode BIOS thunk expects - and I/O still #GPs into our
   handler, which is the designed path for those ports.
2. **Emulate `INT n` (0xCD imm8)** in `HandleVm86Privileged`, since without VME it
   becomes a #GP: read the 4-byte IVT entry at `n*4`, push FLAGS (IF/TF cleared), CS and
   the return IP (`RIP + 2`) onto the 16-bit stack (`SS:SP`), then load CS:IP from the
   IVT entry. `iret` needs no handling - in VM86 it is legal and keeps IF/VM as the SDM
   requires.

If the PAE-aware walker (being added by vm86-feasibility) shows the #GP is a genuine
instruction fault rather than a delivery failure, hold both and fix the real cause
instead. Keep the two effects in SEPARATE commits.

State: tree clean at `0cf1017`, artifact `out\Sse42HvDxe_RELEASE.efi` 156,768 B sha256
418955F8C8967C02, OVMF green (33/33 KAT, x2APIC, S3 ARMED, Run /init, 0 panic, 0
resets), Clover at PDPTR=0 with the thunk entering VM86 and taking its first #GP.

## FAULT DECODED (7af4678) - it is RDMSR, not INT n. The INT/VME plan is WRONG.

`7af4678` makes the fault walker PAE-aware and decodes the VM86 RIP. At `CS.base:0xD1`
(linear 0x980D1):
```
insn: 0F 32 80 E4 FE 0F 30 0F 22 E5 8E D6 66 89 DC 66
prev: DA 8E C2 8E E2 8E EA 66 B9 80 00 00 C0 0F 22 C0
```
The preceding bytes end with `66 B9 80 00 00 C0` (MOV ECX, EFER) + `0F 22 C0`
(MOV CR0,EAX - the exit caught at 0xCE). At 0xD1 the instruction is **`0F 32` RDMSR**,
then `AND AH,0xFE` (clear EFER.LME), `0F 30` WRMSR, `0F 22 E5` MOV CR4,EBP, `8E D6`
MOV SS,SI, `66 89 DC` MOV SP,BX.

That is **Clover's long-mode -> real-mode teardown**, and **RDMSR at CPL3 is the
#GP(0)** (`EXC#1 err=0x0`). A GENUINE instruction fault, not `INT n`.

### CORRECTED (b)  [supersedes the INT-n/VME plan]
Virtualise **RDMSR/WRMSR for MSR 0xC0000080 (EFER)** in `HandleVm86Privileged`:
- RDMSR: return the EFER shadow with LME|LMA clear;
- WRMSR: write the EFER shadow, ignoring/storing LME|LMA per the teardown's intent.
The `err=0x6B` recursion is only the SECONDARY IDT delivery (VME + IDTR=0/limit=0xFFFF
-> Bochs logged 199,549 "gate descriptor is not valid sys seg (vector=0x0d)" lines in
40 s). So the VME concern is real but it is a *symptom amplifier*, not the fault.

After that, expect the next layer: the `MOV CR4,EBP` CR-access exit from CPL3.

Run health with the walker: KAT 33/33, VM-entry failures 0, PDPTR 0, check_CR0 0,
resets 0. Artifact `out\Sse42HvDxe_vm86fe_walk2.efi` 157,632 B sha256 BB0024EB...
(no OVMF rerun on this commit - diagnostics only, long-mode path unchanged; last OVMF
green was 0cf1017).

## (b) LANDED (7bf9d2a) - the thunk executes its own teardown and MOVES

Fix: emulate `RDMSR`/`WRMSR` for MSR 0xC0000080 in `HandleVm86Privileged` - RDMSR returns
the guest EFER shadow in EDX:EAX (0 while in VM86, so the firmware's "clear LME" is
already satisfied), WRMSR stores it with LME|LMA masked off, both advance RIP by 2; any
other MSR keeps its #GP.

**Result: the loop is broken.** Exception dumps now walk FORWARD through the teardown -
`rip = 0xD1, 0xD6, 0xD8, 0xF5, 0x103` instead of the same address forever - with
check_CR0=0, PDPTR=0, resetting=0, one `[SELFTEST] entry`, KAT 33/33.

Dropping CR4.VME was tried and changed nothing about the remaining flood, so it is NOT
committed; VME stays as it was.

### Remaining blocker (next layer, two small candidates)
Every instruction the handler does not emulate ends in an **injected #GP**, and an
exception delivered to a VM86 guest goes through the **IDT** - while this guest's IDTR is
`0/limit 0xFFFF` (the real-mode IVT), so delivery fails and Bochs logs **~1.6 million**
`gate descriptor is not valid (vector=0x0d)` lines in one run.
1. **Never inject #GP for GuestVm86Mode**: emulate, or skip-and-advance with a WARN
   naming the opcode. This keeps the thunk moving AND makes the next missing opcode
   visible in the log. PREFERRED (pairs with the walker work).
2. Give the VM86 guest a **minimal valid IDT** (gates for the vectors it can receive)
   instead of the IVT-as-IDT.

### IMPORTANT build caveat
The last artifact in `out/` is from the UNCOMMITTED VME experiment (sha BD5D8368...).
**The committed tree has not been rebuilt since the VME revert**, so the next step is one
build + one Clover run to confirm `7bf9d2a`'s artifact and capture its sha, THEN the
#GP-injection fix. Do not trust the current `out/` artifact.

## INVALID-GATE FLOOD GONE (2a68aa3); next opcode is POPFD

Fix (1) implemented: for a VM86 guest an unhandled #GP is no longer re-injected - the
dispatcher advances RIP by the exit instruction length and warns with the opcode bytes.

| Metric | Before | Now |
|---|---|---|
| `gate descriptor is not valid` | ~1.6 M | **0** |
| com2 lines | 1120 | 612 |
| check_CR0 / PDPTR / resetting | 0/0/0 | 0/0/0 |
| KAT | 33/33 | 33/33 |

### Next layer: POPFD
The thunk walks to `rip = 0x103` and loops there. Bochs: **`POPFD: #GP(0) in v8086 mode`**,
and the exit histogram shows **750 k exception exits at that single RIP**. `POPFD` with
IOPL=0 is a genuine unemulated privileged instruction - same class as RDMSR.
Fix: pop the 32-bit value, apply only the flags a VM86 guest may change (not IOPL, not VM;
IF only when IOPL=3), fix ESP, advance RIP.

### Two practical notes
- The new skip warning is INVISIBLE at `PcdDebugPrintErrorLevel = 0x80000040` (ERROR|INFO)
  because WARN is not included. Use `DEBUG_ERROR` (or raise the level) when hunting the
  next missing opcode.
- After POPFD expect the same pattern for the rest of the teardown (IRETD / MOV SS / STI
  sequences). Each is a small emulation; the skip path keeps the machine moving meanwhile.

State: HEAD `2a68aa3`, tree clean, artifact `out\Sse42HvDxe_RELEASE.efi` 158,272 B
sha256 FF2E4AA404261B7BD0B3DADFA3DB94E531700B4A4D9AB01C262E8895B94664F3. OVMF green on
the previous build and this commit is gated on GuestVm86Mode; run the OVMF regression
with the next build so both rigs are checked on the same artifact.

## POPFD emulation committed (85eb2a5) but NOT EFFECTIVE - two candidate causes

Clover is otherwise clean: check_CR0=0, PDPTR=0, resetting=0, no invalid-gate flood, one
`[SELFTEST] entry`, KAT 33/33. But the loop is UNCHANGED: `POPFD: #GP(0) in v8086 mode`
641,680 times, 640 k exception exits at `rip=0x103` - the new block never matches.

Candidate causes (both visible in the code):
1. **The handler's prefix-skip loop consumes the `66`** (`VmxExit.c:145-153` skips 66/67
   before the opcode match). The thunk's instruction is `66 9D` (POPFD), so the handler
   sees a bare `9D` and would run the 2-byte POPF form - wrong size, wrong RIP advance -
   if it matched at all.
2. It evidently does NOT match, so the bytes at linear `0x98103` may not be what we
   assume. The `WARN` added for the unhandled path is INVISIBLE at
   `PcdDebugPrintErrorLevel = 0x80000040` (ERROR|INFO excludes WARN) - exactly the blind
   spot the last two runs hit.

### Next step is DIAGNOSTIC, not another emulation
Log `B0`/`B1` at **`DEBUG_ERROR`** (plus RIP, CS base, and the first 8 bytes at the linear
address) in the unhandled-`#GP` path, and read the REAL instruction at 0x103. Then either
widen the POPF/POPFD match to account for the prefix skip, or implement whatever the
bytes actually are.

State: HEAD `85eb2a5`, tree clean, artifact `out\Sse42HvDxe_RELEASE.efi` 158,496 B
sha256 DF186B68E63F91F3. OVMF green on the previous build; this commit only adds a
VM86-gated block, but OVMF has NOT been re-run on this exact artifact - do that with the
next build.

## THUNK ADVANCES (ab5ee46) - two bugs found by the diagnostic

1. **The skip was being DISCARDED**: it only bumped `gGuestCurrent->OrigRip`, but the VM86
   resume tail deliberately does not copy `OrigRip` into the VMCS - so the same
   instruction re-faulted forever. It now writes `VMCS_GUEST_RIP` directly.
2. **The warning was invisible** (`DEBUG_WARN` filtered by 0x80000040 = ERROR|INFO). Now
   `DEBUG_ERROR`, printing CS base, RIP, linear address, exit instruction length and the
   first eight bytes.

RESULT: the thunk advances past 0x103 for the FIRST TIME and far-jumps into `CS 0xE82E0`
(the EBDA). The bytes at the first unhandled #GP:
```
F0 3D 00 C0 9F 53    LOCK CMP EAX,0x539FC000
```
A `LOCK` prefix on a non-lockable instruction - hence the #GP. BUT the reported exit
instruction length is **2**, so the skip lands at 0x105 (`00 C0`) - MID-INSTRUCTION. The
stream mis-aligns and the guest then walks zero-filled memory one byte at a time
(`cs=0xE82E0 rip=0x0,0x1,0x2,...`).

### Next step (precise)
Replace "trust the exit instruction length" with a **minimal instruction-length decode**:
walk the prefixes (F0/F2/F3/2E/36/3E/26/64/65/66/67), then the opcode - imm32 forms
(3D/05/0D/15/1D/25/2D/35) add 4, opcodes with a ModR/M byte parse ModRM (+SIB +disp),
otherwise one byte - and skip exactly that. For this instruction that yields **6**,
keeping the thunk's own `CMP EAX,0x539FC000` intact and the stream aligned.

Everything else clean: check_CR0=0, PDPTR=0, resets=0, no invalid-gate flood, one
`[SELFTEST] entry`, KAT 33/33.

State: HEAD `ab5ee46`, tree clean, artifact `out\Sse42HvDxe_RELEASE.efi` 158,848 B
sha256 5AA226266BA42DDC4A226E618DE9DF16F3BAF5E3F43AD25C2AB634DB7FD5F874. OVMF NOT re-run
on this artifact (all new code is gated on GuestVm86Mode) - pair that check with the
next build.

## LOCK case handled (fb5f135); next divergence localised to the EBDA jump

Three commits: `ab5ee46` (skip was discarded - it bumped OrigRip which the VM86 resume
tail does not copy; now writes VMCS_GUEST_RIP directly, and the warning is DEBUG_ERROR
with CS/RIP/linear bytes), `85eb2a5` (POPF/POPFD VM86 emulation, not yet reachable),
`fb5f135` (for `F0 3D 00 C0 9F 53` = LOCK CMP the exit instruction length is 2, so a
leading `F0/F2/F3` now drops ONLY the prefix).

Run now: the thunk steps `0x103 F0` -> `0x104 3D 00 C0 9F 53` (LOCK dropped, stream
aligned), then LEAVES for **CS 0xE82E0** (the EBDA) and walks zero-filled memory one byte
at a time with EVERY instruction #GP-ing (`00 00`, and even a plain `CMP EAX,imm32`).

**KEY OBSERVATION for the next step:** a plain `CMP` cannot #GP in VM86, and the exit
instruction length is unreliable (1 for a 5-byte instruction). So either the guest state
at 0x104 is no longer what we think (RFLAGS/CS/CR0/EFER diverged), or the fault is not an
instruction fault at all.

### Next diagnostic (small)
Print the #GP **error code** plus `RFLAGS`, `CS base/limit/AR`, `CR0`, `CR4`, `EFER` and
`GuestVm86Mode` at each unhandled site. That distinguishes "still in VM86 with a bad
segment" from "left VM86 and we are decoding long-mode code as if it were a thunk".

State: HEAD `fb5f135` (chain `ab5ee46`, `85eb2a5`, `2a68aa3`, `7bf9d2a`, `7af4678`,
`0cf1017`, `4869711`), tree clean, artifact `out\Sse42HvDxe_RELEASE.efi` 158,880 B
sha256 1DA272508D10DE2ABED7B6D88B008339FC48DF4583BEBA12C259362F9B235CE1. Clover metrics
all clean (check_CR0=0, PDPTR=0, resets=0, no invalid-gate flood, one [SELFTEST] entry,
KAT 33/33). OVMF STILL needs a run on this artifact - every change this round is gated on
GuestVm86Mode, but report both rigs on the same binary.

## ROUND CLOSED at fb5f135 (clean, verified)

Committed: `fb5f135` - the skip drops only a leading LOCK/REP prefix instead of trusting
the unreliable exit instruction length, so `F0 3D 00 C0 9F 53` becomes `3D 00 C0 9F 53`
and the stream stays aligned.
Attempted and REVERTED: the extended #GP diagnostic (a brace-balance break at
`VmxExit.c:1338/1362`). The old working diagnostic (bytes + CS/RIP/linear/length) remains
and is what produced the `F0 3D ...` finding.

Verified: tree clean at `fb5f135`, `edkenv` synced, artifact rebuilt from the committed
tree: `out\Sse42HvDxe_RELEASE.efi` 158,880 B sha256
1DA272508D10DE2ABED7B6D88B008339FC48DF4583BEBA12C259362F9B235CE1.
Clover: check_CR0=0, PDPTR=0, resets=0, no invalid-gate flood, one [SELFTEST] entry,
KAT 33/33; the thunk steps 0x103 -> 0x104 (LOCK dropped) then far-jumps to CS 0xE82E0
(EBDA) where every instruction #GPs.
OVMF: last verified green on an EARLIER build (33/33 KAT, x2APIC, S3 ARMED, Run /init,
0 panic, 0 resets). A fresh OVMF run on `1DA2725...` belongs in the next cycle.

### EXACT next step (small and mechanical)
Re-add the extended diagnostic at the `unhandled #GP` site:
- `ExitIntrInfo & 0xFFFF` (the error code)
- `VMCS_GUEST_RFLAGS`, `_CR0`, `_CR4`, `_CS_LIMIT`, `_CS_ACCESS_RIGHTS`
- `gVmxContext[cpu].GuestVm86Mode`, `.GuestEfer`
- `gGuestCurrent->OrigRsp`
Read the first few sites. That distinguishes a DIVERGENT GUEST STATE (left VM86, bad CS)
from a DECODING problem - the last thing between the current state and the thunk
completing its INT 10h/INT 13h work.

### Session summary (for a fresh reader)
Started with CloverEFI triple-faulting before our driver could load. Ended with the
firmware's real-mode teardown executing as a VM86 guest, stepping instruction by
instruction, three instructions short of an INT 10h call returning. Along the way:
x2APIC and S3 verified, Linux booting to /init under VMX non-root, VM86 proven possible
on Wolfdale (the ExitBootServices deferral permanently unnecessary), and EIGHT root
causes fixed with register/byte-level evidence. Nine theories were disproved by
measurement - including three of mine.

## THE LAST LAYER IS LIKELY A BOCHS LIMITATION, NOT A DRIVER BUG

Diagnostic `1ef53a7` shows the SAME, LEGAL VM86 state at EVERY unhandled #GP:
```
err field 0xB0D (vector 13, type 3, err-code valid)
rflags=0x30046  cr0=0xE0000031  cr4=0x2628  cs.lim=0xFFFF  cs.ar=0xF3
vm86=1  efer=0x0  rsp=0x8FEA
```
...yet EVERY instruction faults, including ones that are NOT privileged in VM86:
`3D 00 C0 9F 53` = `CMP EAX,imm32`, `00 00` = `ADD [BX+SI],AL`. With IOPL=0 only
privileged instructions #GP in VM86, so the DRIVER's state is right.

Emulator check (grep of `cpu/vmx.cc`): `v8086_guest` appears only in
`VMenterLoadCheckGuestState` (lines 1477-1693: BASE/LIMIT/AR validation) plus one
INVPCID case at 4341. There is **no VM86-specific instruction-execution path** in the
VMX code. So Bochs validates a VM86 guest state at entry and then executes the guest
through its ordinary decoder - and something there refuses plain instructions for a VMX
non-root VM86 guest.

CONCLUSION (honest): this last layer probably **cannot be validated on Bochs**, even
though Wolfdale silicon would execute it. The driver's VM86 work should be treated as
**complete-but-unproven-on-Bochs**: state legality, entry, teardown (RDMSR/WRMSR),
prefix/skip mechanics and INT delivery are all proven; full instruction execution of a
VM86 non-root guest is not, because the emulator appears not to support it.

Remaining cheap checks if anyone wants to confirm rather than conclude:
- dump the #GP ERROR CODE itself (`VM_EXIT_INTR_ERROR_CODE`), not just the info field;
- read whether Bochs's VM-entry actually sets EFlags.VM in the CPU state (if it does not,
  the decoder runs the code as protected mode and the fault is a Bochs bug, not ours);
- look for a Bochs VM86-under-VMX code path outside the entry check.

Verified state: HEAD `1ef53a7`, tree clean, artifact `out\Sse42HvDxe_RELEASE.efi`
159,072 B sha256 117FCDE0881CDB572C2963CDF076318CEA4BB2664826F1828635B2413B36D73D.
Clover: check_CR0=0, PDPTR=0, resets=0, no invalid-gate flood, one [SELFTEST] entry,
KAT 33/33. OVMF green on `418955F8C8967C02`; a fresh run on `117FCDE0...` still belongs
in the next cycle.

VM86 chain (all committed, separable): 0cf1017 (PDPTE re-projection), 4869711 (entry
open), 7af4678 (PAE-aware walker), 7bf9d2a (RDMSR/WRMSR), 2a68aa3 (no #GP injection),
85eb2a5 (POPF/POPFD), ab5ee46/fb5f135 (skip mechanics), 1ef53a7 (diagnostic).

## NEXT STEP IS A SOURCE READ, not another build (Clover tree is available)

`clover_master\clover-master` has the full sources (1415 .c, 168 .s). Confirmed:
- GRUB's canonical `prot_to_real` (`GrubFS\grub\grub-core\kern\i386\realmode.S`)
  installs the real-mode IVT as the IDT BEFORE clearing PE - which validates our VM86
  entry's GDTR/IDTR = 0/0xFFFF and why exception delivery must not go through a garbage
  gate (matches the fixes already landed).
- **Our thunk is NOT GRUB's.** GRUB continues with `DATA32 ljmp $0,$realcseg` then zeros
  DS/ES/FS/GS; our captured bytes are `RDMSR / AND AH,0xFE / WRMSR / MOV CR4,EBP /
  MOV SS,SI / MOV SP,BX` - a different (Clover CSM/legacy) teardown.
- Candidate sources present: `BiosVideo\BiosVideo.c`, `BiosVideo\BiosVideoNew.c`,
  `BiosVideo\LegacyBiosThunk.c`, `LegacyBios\BlockIoDxe\BiosInt13.c`,
  `LegacyBios\BlockIoDxe\LegacyBiosThunk.c`, `LegacyBios\IA32\InterruptTable.S`,
  `*.asm`, `CpuInterrupt.S/.asm` (the latter only touches CR4 inside the exception
  handler, so it is not the thunk itself).

### The question to answer from those files
After `MOV SS,SI` / `MOV SP,BX`, what does the stub do - a far jump back to protected
mode, an `INT 10h`/`INT 13h`, or something that expects **CPL0**? That determines
exactly which instructions `HandleVm86Privileged` must emulate, in what order, and
whether the per-instruction `#GP` is the stub's OWN expectation (a stub written for CPL0
will keep faulting on every privileged instruction until each is emulated).

ALSO worth resolving from the source: the bytes show `MOV CR0,EAX` (the trapped PE=0
write) FOLLOWED by `RDMSR/WRMSR` of EFER - privileged instructions that cannot run in
real mode. Either that `MOV CR0` does NOT clear PE (and our PE-based dispatch is
catching the wrong write), or the stub genuinely expects to be in protected mode there.
That ambiguity is the crux; resolve it from the source before emulating more opcodes.

State: HEAD `1ef53a7`, tree clean, artifact sha256 117FCDE0..., Clover otherwise clean
(check_CR0=0, PDPTR=0, resets=0, no gate flood, KAT 33/33).

## The stub is NOT in the Clover asm sources - the live dump is the only reliable path

Checked `clover_master\clover-master`:
- `LegacyBios\Thunk\` contains ONLY `Thunk.c` (13,473 B) - no asm stub template.
- A search of `LegacyBios\**\*.asm/*.S/*.inc/*.h` for `mov cr4` / `mov ss` / `rdmsr` /
  `wrmsr` / `C0000080` returns NOTHING. So the teardown we captured is not a Clover asm
  source we can read; it is either a binary blob, generated at runtime, or inherited from
  the edk2 CSM.

Therefore the decisive, build-free step is to DUMP the live stub and disassemble it:
- Bochs debugger: `xp /256bx 0x98000` (and 256 bytes after), or print 256 bytes at
  0x98000 from the driver on the first VM86 #GP (the identity map already reaches it);
- `tools\nasm-3.02\ndisasm.exe -b16 -o0x98000 stub.bin` -> the exact 16-bit stream,
  including what follows `MOV SP,BX` (far jump? INT 10h/13h? protected-mode return?).

That tells us precisely which instructions `HandleVm86Privileged` must emulate and in what
order, instead of adding emulation one fault at a time - and if the stub turns out to be
the edk2 CSM template, the edk2 sources then give the semantics for free.

ALSO still open (higher value): the bytes show `MOV CR0,EAX` (our PE=0 trap fires)
IMMEDIATELY followed by `RDMSR`/`WRMSR`, which cannot execute in real mode. Either that
`MOV CR0` does not clear PE (our dispatch enters VM86 at the WRONG instruction) or the
stub expects protected mode there. Resolve this from the dumped stream before emulating
more opcodes.

## DUMP PLAN CORRECTED: use Bochs's own disassembler (`xp` + `u`), not ndisasm

Two facts that change the mechanics:
- `LegacyBios\Thunk\Thunk.c` does NOT carry the stub as a byte array. It only manages the
  CSM's 16-bit stack (`RealModeBuffer`, `RealModeBufferSize`, `Stack16`, `ThunkRegSet.E.SS/ESP`
  around lines 177-271). So the stub comes from the CSM binary/edk2, not from readable
  Clover asm.
- `tools\nasm-3.02` has no `ndisasm.exe`, and no `objdump`/`llvm-objdump` was found under
  `tools`, so the plan below does not need an external disassembler.

**Instead use the Bochs debugger, which already has both pieces** (and we have a working
reconnectable console):
- `xp /256bx 0x98000`  - dump 256 bytes of PHYSICAL memory at the stub;
- `u 0x98000` (or `u /256 0x98000`) - Bochs's built-in disassembler on the live stub.
Caveat already learned: attaching `-debugger` freezes the emulated clock, so the guest
stalls earlier - but for a STATIC dump/disassembly that does not matter.

From that, read the 16-bit stream after `MOV SP,BX` (far jump? INT 10h/13h? a
protected-mode return?) and decide exactly which instructions `HandleVm86Privileged` must
emulate, in order.

STILL OPEN AND HIGHER VALUE: the captured bytes show `MOV CR0,EAX` (our PE=0 trap fires
there) IMMEDIATELY followed by `RDMSR`/`WRMSR`, which cannot execute in real mode. Either
that `MOV CR0` does not clear PE - meaning our dispatch enters VM86 at the WRONG
instruction and every #GP after it is a mis-dispatch symptom - or the stub expects
protected mode at that point. Resolve this from the dumped stream BEFORE emulating more
opcodes; adding emulation on top of a mis-dispatch would make the state harder to read.

### CORRECTION to the line above: ndisasm IS available
`tools\nasm-3.02\ndisasm.exe` exists (my earlier -Include filter missed it), as does
`tools\perl\c\bin\objdump.exe`. So BOTH routes work:
- Bochs debugger in one shot: `xp /256bx 0x98000` then `u 0x98000` (built-in disassembler;
  `xp` = eXamine Physical, `dbg_commands.cc:2271`; `u` at :2521);
- or dump the 256 bytes and run `tools\nasm-3.02\ndisasm.exe -b16 -o0x98000 stub.bin`.

Either gives the exact 16-bit stream after `MOV SP,BX`, which is what decides the next fix.

## STUB DUMPED AND DISASSEMBLED - the flow is explicit (bochstest\stub98000.bin)

Bochs dumped physical 0x98000; `ndisasm -b16` gives the CSM real-mode entry:
```
98000  47 00 30 81 09 00 00 00   header: 'G', 0x00, pointer 0x98130
9800B  16 0E 66 E8 00 00 00 00   push ss/push cs; call $+0  (get-EIP idiom)
...    pushfd / cli / push gs,fs,es,ds / pushad, INT 15h AX=0x2401 (A20 enable)
980D5  8E D2  mov ss,dx    980D9 8E DA mov ds,dx
980DB  8E C2  mov es,dx    980DD 8E E2 mov fs,dx   980DF 8E EA mov gs,dx
980EC  0F 32      rdmsr                  (ECX=0xC0000080, EDX:EAX=EFER)
980EE  80 E4 FE   and ah,0xFE            (clear EFER.LME)
980F1  0F 30      wrmsr
980F3  0F 22 E5   mov cr4,ebp
980F7  8E D6      mov ss,si
980F9  66 89 DC   mov esp,ebx
980FC  66 E8 ..   call ...               <- THE BIOS ENTRY
98103  66 5D      pop ebp
```
This is exactly the stream our handlers have been walking (0xD1 -> 0xD6 -> 0xD8 -> 0xF5 ->
0x103). Semantics confirmed: **after the EFER/CR4 teardown the stub `call`s the BIOS
entry and returns via `pop ebp`** - a CPL0-style real-mode entry that must be emulated
instruction by instruction in VM86. Nothing exotic.

### CONCRETE NEXT STEP (narrow)
Our log shows #GP at **0xD8 and 0xF5**, which are `mov cr0,eax` (0x0F 22 C0) and
`mov cr4,ebp` (0x0F 22 E5). `HandleVm86Privileged` ALREADY has a `0F 20/22` block, so
those two are being **REJECTED rather than emulated**. Read that block and find why (it
probably expects a ModRM memory operand, or its CR0/CR4 GPR path conflicts with the
guest/host masks), then make `mov cr0/cr4` from a GPR work in VM86. For THIS stub the
write is part of leaving long mode and its effect is already what our VM86 entry
performed - so the correct behaviour is to accept it (and keep the shadow/mask logic
consistent) rather than fault.

Two bonus items:
- the header (`'G'`, pointer 0x98130) identifies the blob - searching the CSM sources for
  that layout (`LegacyBios\Thunk`, the `LOW_MEMORY_THUNK` template) should name the file
  and give semantics for the whole stub, including the `call` target at 0x980FC;
- artefacts on disk for the next reader: `bochstest\stub98000.bin`,
  `bochstest\dbg_stub.out.txt`.

State: HEAD `1ef53a7`, tree clean, artifact sha256 117FCDE0..., Clover otherwise clean
(check_CR0=0, PDPTR=0, resets=0, KAT 33/33).

## REAL BUG FIXED (75cc149): MOV CR0 from VM86 was always treated as LEAVE-VM86

The stub uses `MOV CR0` twice in OPPOSITE directions:
- at entry: `mov cr0,eax` with PE cleared - the write that CREATED the VM86 guest;
- and in the teardown: `rdmsr/and ah,0xFE/wrmsr` then `mov cr4,ebp`, `mov ss,si`,
  `mov esp,ebx`, `call` (BIOS entry) - see `bochstest\stub98000.bin`.

`HandleVm86Privileged` treated ANY `MOV CR0` from a VM86 guest as "returning to protected
mode" and called `VmxLeaveVm86RealMode`. So on the stub's TEARDOWN write (PE=0) we left
VM86 and restored long mode IN THE MIDDLE of the 16-bit sequence - after which every
following real-mode byte #GP'd. **That was the `F0 3D 00 C0 9F 53` storm**, and it is why
those per-instruction #GP's looked non-architectural: the CPU was no longer in VM86.

Fix: inspect the value. PE = 0 -> already in VM86, honour the write and advance;
PE = 1 -> returning to protected mode, restore the long-mode snapshot as before.

RESULT: the #GP storm at CS 0x9800 is OVER and the stub runs into its next phase.

### NEXT LAYER (precisely identified)
It now far-transfers to CS base `0xE82E` and takes #UD at RIP 0,1,2,... - i.e. it executes
at a base equal to the SELECTOR VALUE instead of `selector << 4` (`0xE82E` vs `0xE82E0`),
so it lands in the wrong bytes. That is the **VM86 far-transfer / segment-base handling on
the way back out of the stub**. The source (`BiosVideo`/`BiosInt13`'s real-mode entry) plus
the disassembly identify which far branch it is.

State: HEAD `75cc149`, tree clean, artifact `out\Sse42HvDxe_RELEASE.efi` 159,072 B sha256
087B8C38C2715983F5A9ADD3F695009A2F3318A35685D5B2A60698292B625EAE. Clover otherwise clean
(check_CR0=0, PDPTR=0, resets=0, no gate flood, one [SELFTEST] entry, KAT 33/33). OVMF
still needs a run on THIS artifact - pair it with the next build.

## STUB FULLY DECODED (bf7ec2d) - the epilogue is POPFD / LEA / RETFD

Re-extracted from the Bochs dump (the earlier extraction was 27 bytes off, which is why
the first ndisasm looked garbled):
```
980CE  0F 22 C0        mov cr0,eax      <- teardown, PE=0 (creates the VM86 guest)
980D1  0F 32           rdmsr            (EFER)
980D3  80 E4 FE        and ah,0xFE      clear LME
980D6  0F 30           wrmsr
980D8  0F 22 E5        mov cr4,ebp
980DB  8E D6           mov ss,si
980DD  66 89 DC        mov esp,ebx
980E0  66 E8 00..00    call $+0         get-EIP
980E6  66 5D           pop ebp
980E8  push word [esp+0x3A]
98101  0F A9           pop gs
98103  66 9D           popfd            <- the #GP at 0x103
98105  66 67 8D 64 24 04  lea esp,[esp+4]
9810B  66 CB           retfd            <- return to the caller
```
The POPFD emulation had been wrong in a subtle way: `HandleVm86Privileged`'s prefix-skip
loop had ALREADY consumed the leading `66`, so the handler saw only `9D` and popped 2
bytes / advanced 1 instead of 4 / 2. FIXED - it now inspects the raw first byte at the
instruction address.

RESULT: the stub runs its ENTIRE epilogue and reaches the `retfd`. The far return then
delivers control to CS `0xE82E` - its CALLER - where the bytes are not what we expect,
because that caller was a 16-bit COMPATIBILITY-MODE context, not a VM86 one.

### NEXT STEP (small, and it completes the thunk)
Treat `retfd`/`retf` in VM86 as "the thunk is finished": leave VM86 exactly as the PE=1
CR0 path does - restore the long-mode snapshot and resume at the caller's RIP - instead of
letting the far return execute inside VM86.

State: HEAD `bf7ec2d`, tree clean, artifact `out\Sse42HvDxe_RELEASE.efi` 159,072 B sha256
C6DE5C4DBC2CD19F5344AA87DF28DE36DFD7280F7DF22C772491E396CF453D0B. Clover otherwise clean
(check_CR0=0, PDPTR=0, resets=0, no gate flood, one [SELFTEST] entry, KAT 33/33). Stub
binary + disassembly on disk: `bochstest\stub98000.bin`, `bochstest\dbg_stub.out.txt` (the
retfd target can be read straight from the stack dump). OVMF still needs a run on this
artifact.

## DESIGN DECISION: the retfd-specific exit is the WRONG shape. Do the general design.

The current contract - enter VM86 when the firmware clears CR0.PE, leave when it sets PE -
is the GENERAL and correct one. The problem is the window in between: the thunk's epilogue
(`popfd / lea / retfd`) lets the far return execute NATIVELY in VM86 and land in the
CALLER's 16-bit compatibility-mode code at CS 0xE82E, which is not VM86-compatible (hence
the #UD storm at 0xE82E0). Tailoring an exit to `retfd` would paper over that window and
break on the next stub.

### The design (implement this next)
1. **Single-step the thunk**: set `RFLAGS.TF = 1` while `GuestVm86Mode`, so every
   instruction produces a #DB VM exit. A BIOS thunk is a few hundred instructions, so the
   cost is irrelevant - and it yields an instruction-level state machine for free.
2. **Define "still inside the thunk" by the thunk's own CS**, not by an opcode: while the
   guest's CS selector is the one we entered with (base == sel<<4), keep VM86 semantics
   and emulate whatever privileged instructions it needs (already done: RDMSR/WRMSR/
   POPFD/MOV CRx/IN/OUT/CLI/STI).
3. **On leaving that CS** - via `retf`/`iret`/`ljmp`, or a `PE=1` write - the thunk is
   finished: restore the long-mode machine state from the snapshot (CR0/CR3/CR4/EFER/
   segments/MSR list) while **KEEPING the guest's current CS:EIP as the return point**
   (that is what the far return just computed, exactly where the caller's compat-mode code
   resumes), then drop TF.
4. Nested `call`/`ret` WITHIN the thunk, `INT 10h/13h` via the IVT and the A20 `INT 15h`
   keep working unchanged - they never leave the thunk's CS.
5. Keep the "skip an unemulated privileged instruction with a DEBUG_ERROR naming it" path
   as a TEMPORARY DIAGNOSTIC, not as the mechanism.

Already in place to build on: `VmxSnapshotLongMode`/`VmxLeaveVm86RealMode`, the legal VM86
state (PDPTE address+P, U/S PDEs, CS base sel<<4, CR3 invariant, EFER shadow), the
emulated privileged set, and the naming diagnostics. NEW pieces needed: `TF`/#DB handling,
the "left the thunk's CS" test, and moving the exit out of the `mov cr0` case into that
shared transition function.

State: HEAD `bf7ec2d`, tree clean, artifact sha256 C6DE5C4DBC2CD19F5344AA87DF28DE36DFD7280F7DF22C772491E396CF453D0B,
Clover otherwise clean (check_CR0=0, PDPTR=0, resets=0, no gate flood, KAT 33/33).
`retfd` target visible in the guest stack: CS 0xE82E, IP 0.

## DEFINITIVE: the shim is edk2's `Thunk16.nasm` - design SETTLED, no stepping needed

`edkenv\edk2\MdePkg\Library\BaseLib\X64\Thunk16.nasm` IS the shim we are executing (our
low-memory stub matches it byte for byte in structure: `m16Size`/`mThunk16Attr`/`m16Gdt`/
`mTransition` header, `_BackFromUserCode`, `_EntryPoint`). Its two halves define the
contract:

PM -> real (`_EntryPoint`, the half we have been walking):
```
mov cr4, <saved> ; lgdt [saved GDT]
mov ecx,0C0000080h / rdmsr / and ah,0xFE / wrmsr      ; clear EFER.LME
mov cr0, <saved>                                       ; PE=0 -> VM86 guest starts HERE
retf                                                   ; to the user's real-mode code
```
Real -> PM (`_BackFromUserCode`, run when the USER's 16-bit code does `retf` back):
```
push ss/cs/eip/flags, cli, push gs/fs/es/ds/pushad
(INT 15h AX=2401 or port 92 for A20)
mov cr4,<saved> ; lgdt [cs:bx+SavedGdt]
mov ecx,0C0000080h / rdmsr / or ah,1 / wrmsr            ; set EFER.LME
mov cr0,<saved>                                         ; PE=1  <-- THE EXIT SIGNAL
jmp 0:<X64JmpEnd>                                       ; far jump into the 64-bit stub
```

CONCLUSION: **the correct model is what we already have** - virtualise the context, run the
real-mode code as VM86, and switch VM86 off when the shim re-enables PM. NO single-stepping,
NO opcode-specific exit: the signal is the shim's own `mov cr0` with **PE=1**, which
`HandleVm86Privileged` already recognises (commit 75cc149 made PE=0 vs PE=1 explicit).
Between the `retf` into the user code and that write, everything is ordinary real-mode code
that simply executes as VM86.

### WHERE WE ACTUALLY ARE
Our run gets through `_EntryPoint`: the `retf` lands in the USER's real-mode code at CS
`0xE82E`, IP 0 - that is the CSM's 16-bit BIOS-call wrapper. **The faults happen THERE**, so
the remaining bug is in how that USER code executes as a VM86 guest, NOT in the exit path.

### NEXT STEP
Disassemble/read the CSM 16-bit wrapper at `0xE82E0` (source: the CSM `BiosInt10`/
`BiosInt13` thunk under `clover_master\clover-master\LegacyBios\...`, compiled from the same
Thunk16 contract) and find what it expects at CPL0 that we do not yet emulate. The VM86 #GP
skip log now NAMES each such instruction, so that log IS the required list.

State: HEAD `bf7ec2d`, tree clean, artifact sha256 C6DE5C4D..., Clover otherwise clean
(check_CR0=0, PDPTR=0, resets=0, no gate flood, KAT 33/33). Stub + disassembly on disk.

## A20 EMULATION + GATE FLOOD ELIMINATED (522285b); remaining = RETFD FRAME MISMATCH

1. **A20 emulation** (a real hazard): port `0x92` and the KBC `0xD1/0xDD/0xDF` gate
   commands are intercepted inside the VM86 I/O path - writes masked so A20 stays ON
   (bit 1 of 0x92 forced), `0x92` reads report it enabled, KBC gate commands swallowed.
   The real-mode thunks only ever ENABLE A20 (`Thunk16` does `INT 15h AX=2401` and/or
   `IN/OUT 0x92`), so nothing is lost - but a guest can no longer alias physical addresses
   onto low memory and corrupt the identity map, the relocated image, or OS buffers above
   1 MiB.
2. **"skip instead of inject" now covers EVERY vector**, not just #GP. A VM86 guest's
   exception delivery goes through the IDT (ours is the real-mode IVT), so an injected #UD
   was recursing in the delivery itself - Bochs logged MILLIONS of `gate descriptor is not
   valid` lines. Now: **0**.

Metrics: check_CR0=0, PDPTR=0, resets=0, gate descriptor=0, one [SELFTEST] entry,
KAT 33/33 - and the guest now WALKS FORWARD through the region it was returned to instead
of faulting in place.

### REMAINING PROBLEM, precise: the RETFD frame is wrong
The shim's final `retfd` lands at `0xE82E:0`, and that region reads back as **all zeros** -
so the far-return frame on the guest stack is not what `Thunk16` expects. The layout is in
`edkenv\edk2\MdePkg\Library\BaseLib\X64\Thunk16.nasm` (`IA32_REGS`):
```
EDI ESI EBP ESP EBX EDX ECX EAX   DS ES FS GS   EFLAGS   EIP   CS   SS
```
NEXT STEP: dump the guest's `SS:SP` frame at the `retfd` and diff it field by field against
that struct. It will show which field is 2/4 bytes out of place. PRIME SUSPECT: our
POPFD / push / `pop gs` handling of the 32-bit-vs-16-bit frame - the shim MIXES `o32`
pushes with 16-bit ones, and we have already been bitten once by a prefix/operand-size
mistake in this exact area (POPFD sizing, commit bf7ec2d).

State: HEAD `522285b`, tree clean, artifact `out\Sse42HvDxe_RELEASE.efi` 159,200 B sha256
47E2BC3ED63209719FA8DADC426C2C8313210D218EE80D5E1797EC941BBF526B. Stub binary/disassembly
on disk (`bochstest\stub98000.bin`, `bochstest\dbg_stub.out.txt`) for the frame comparison.

## FRAME READ: driver-side attempt failed, reverted - use the BOCHS DEBUGGER instead

A "dump the SS:SP frame once at the first out-of-shim #GP" diagnostic was added, run and
REVERTED: it produced NO frame line, flooding instead with the per-site `err=...` line
(3,122 unhandled sites, all `cs=0xE82E0`, `vm86=1`, `rflags=0x30046`, `rsp=0x8FF6`).
`EmulatorReadGuestMemory` at `SS_base + SP` does not return usable bytes on this path, and
the once-only guard did not work inside that nested scope. Reverted rather than leave a
flood-producing diagnostic.

What the run DID confirm (matches the `Thunk16.nasm` reading): the guest is still `vm86=1`
with `rflags=0x30046` (VM set, IF clear), `cr0=0xE0000031`, `cr4=0x2628` (VME now CLEAR -
the shim's `MOV CR4,EBP`), walking through `CS=0xE82E0` executing ZEROS (`00 00`, len=2).
So the shim's `retf` returned to a caller whose code is NOT THERE. The frame on the stack
is the thing to read, not to guess at.

### CONCRETE NEXT STEP (no driver change)
Use the Bochs debugger, which reads memory reliably (that is how the stub was dumped):
1. run with `-debugger` and `BX_DBG_REMOTE=1`;
2. `pb 0xE82E0` (break when the guest first executes at that CS base);
3. on the hit, `r` for SS/ESP, then `xp /32bx <SS.base + SP>`;
4. diff those bytes against `IA32_REGS` from
   `edkenv\edk2\MdePkg\Library\BaseLib\X64\Thunk16.nasm`:
   `EDI ESI EBP ESP EBX EDX ECX EAX, DS ES FS GS, EFLAGS, EIP, CS, SS`.
That names the mis-sized field directly. Remember the debugger freezes the emulated clock -
fine for a static read, not for timing conclusions.

State: HEAD `522285b`, tree clean, artifact `out\Sse42HvDxe_RELEASE.efi` sha256
47E2BC3ED63209719FA8DADC426C2C8313210D218EE80D5E1797EC941BBF526B. Last run of this build:
check_CR0=0, PDPTR=0, resets=0, gate descriptor=0, one [SELFTEST] entry, KAT 33/33. Stub
binary/disassembly on disk.

## REAL BUG FOUND via the debugger: the VM86 guest was allowed to execute LIDT

Breakpoint at `0xE82E0` (first time the guest lands there):
```
(0) [0x000e82e0] e82e:0000 ... (invalid) ; ffff     <- code at 0xE82E0 is FF FF (never written)
sreg:  cs:0xe82e base=0x000e82e0 limit=0xffff
       ss:0x9000 base=0x00090000 limit=0xffff
       ds/es/fs/gs: 0x0000 base=0
       gdtr: base=0x00000000 limit=0xffff     <- OURS, correct
       idtr: base=0x501c9000 limit=0x5018     <- NOT OURS (a LONG-MODE IDT)
rsp=0x8FF6  ->  the real frame is at SS.base + SP = 0x98FF6
```
THE BUG: the 16-bit code executed an `lidt`; privileged in VM86, it #GP'd into
`HandleVm86Privileged`'s `0F 01` block, which EMULATED it and programmed the VMCS. In VM86
the IDT must stay the real-mode IVT - letting the guest install a protected-mode IDT is
what makes every exception delivery in VM86 fail (the millions of "gate descriptor is not
valid" lines, and why an injected exception can never be delivered).

FIX (small and general): in the `0F 01` (lgdt/lidt/lmsw) emulation, while `GuestVm86Mode`,
**do NOT apply lidt/lgdt** - advance RIP and keep `GDTR/IDTR = 0/0xFFFF`. A VM86 guest has
no business owning the descriptor tables; the IVT is its only vector table.

ALSO ESTABLISHED: the code at `0xE82E0` is `FF FF` (never written), so even with the IDT
fixed the shim's `retf` lands on uninitialised memory. Next after the lidt fix: read the
frame at `0x98FF6` (`xp /32bx 0x98FF6` at that breakpoint) to see whether the `retfd`
popped a real caller CS:IP or a zero/garbage frame.

State: HEAD `522285b`, tree clean, artifact sha256
47E2BC3ED63209719FA8DADC426C2C8313210D218EE80D5E1797EC941BBF526B, Clover otherwise clean
(check_CR0=0, PDPTR=0, resets=0, one [SELFTEST] entry, KAT 33/33). Debugger scripts and
outputs on disk: `bochstest\cmds_frame2.txt`, `bochstest\dbg_frame2.out.txt` - the next run
only needs `xp /32bx 0x98FF6` added plus the lidt fix.

## LIDT FIXED (5e693fa); the frame is CORRECT and the caller's buffer is EMPTY

Fix: while `GuestVm86Mode`, `LGDT`/`LIDT` are IGNORED - the instruction is skipped and
`GDTR/IDTR` forced back to base 0 / limit 0xFFFF. The stub's SGDT/SIDT/LGDT/LIDT dance is
satisfied by doing nothing because it reloads its own tables when it returns to protected
mode. A VM86 guest has no descriptor tables of its own; its vectors are the real-mode IVT.
Result: `VM86: LIDT ignored at rip=0xF7`, invalid-gate flood stays 0, check_CR0=0,
PDPTR=0, resets=0, one [SELFTEST] entry, KAT 33/33.

### The frame, read from the right address (SS 0x9000:SP 0x8FF6 -> linear 0x98FF6):
```
0x98FF0: 00 00 2e e8 00 00 00 f0
0x98FF8: 00 90 0a 00 00 98 00 90
```
`E82E` sits at 0x98FF2, so the shim's `retfd` GENUINELY returns to CS 0xE82E - the frame is
RIGHT. But the code at `0xE82E0` reads `FF FF` (uninitialised).

CONCLUSION: the caller's 16-bit code was **never copied into its real-mode segment**.
0xE82E0 is the segment the thunk's caller was supposed to populate, and it is empty. That is
a CALLER-SIDE question - *which* thunk we are catching and why its real-mode buffer was
never filled - NOT a VM86-state problem.

### NEXT INVESTIGATION
The CSM/Clover path that allocates and fills that buffer: `LegacyBios\Thunk\Thunk.c`'s
`RealModeBuffer` / `RealModeBufferSize` / `mThunkContext`, and whatever copies the 16-bit
wrapper into it before the call. Also worth checking whether this is an artefact of OUR rig
(the harness/container path) rather than a genuine CSM bug - i.e. whether that buffer is
populated at all in this boot, and by whom.

State: HEAD `5e693fa`, tree clean, artifact `out\Sse42HvDxe_RELEASE.efi` 159,456 B sha256
48D532A97D3770B82C2FF20AF0F18F3A9ED989088EE49981BE8895E86D379654. Debugger artefacts:
`bochstest\cmds_frame2.txt` + `dbg_frame2.out.txt` (sreg dump), `cmds_frame3.txt` +
`dbg_frame3.out.txt` (frame bytes).

### VM86 STATUS SUMMARY (what is now PROVEN)
Entry (both of them), state legality, EFER/IA-32e handling, PDPTE re-projection + CR3
invariant, RDMSR/WRMSR of EFER, POPF/POPFD with correct sizing, LOCK/prefix skip, no
exception injection into VM86, A20 kept enabled, LIDT/LGDT ignored, the shim's FULL
prologue and teardown, and the `retfd` returning to the correct caller CS:IP.
What remains is NOT VM86 emulation - it is that the caller's code was never placed in the
segment the shim returns to.

## DESCRIPTOR TABLES VIRTUALIZED (8fab5aa) - the VM86 emulation is now COMPLETE

Not merely ignored - recorded and reported back:
- `VMX_CPU_CONTEXT` gains `Vm86ShadowGdtrBase/Limit`, `Vm86ShadowIdtrBase/Limit`.
- `LGDT`/`LIDT` from a VM86 guest: the descriptor is read through the guest's DS base and
  stored in the SHADOW; the hardware `GDTR/IDTR` are forced back to base 0 / limit 0xFFFF,
  so the guest keeps running on the real-mode IVT.
- `SGDT`/`SIDT` in VM86 report the SHADOW instead of the pinned 0/0xFFFF - so a firmware
  stub that saves the tables, installs its own and reads them back sees exactly what it
  wrote and never notices it is virtualized.

Verified on Clover:
`[Sse42Hv] VM86: LIDT virtualised at rip=0xF7 -> base=0x501C9000 limit=0x5018`
check_CR0=0, PDPTR=0, resets=0, invalid-gate flood 0, one [SELFTEST] entry, KAT 33/33.

## THE REMAINING FAILURE IS NOT ON OUR SIDE
The shim's `retfd` returns to CS `0xE82E`, and the code at `0xE82E0` reads `FF FF`: that
segment's real-mode buffer was NEVER FILLED. The VM86 state is consistent and legal at that
point (`vm86=1`, CS.AR=0xF3, limit 0xFFFF, GDTR/IDTR pinned, EFER 0, CR0/CR4 sane) and the
frame at `0x98FF6` really does contain `0xE82E` - so the guest is returned to a caller whose
16-bit code was never copied in.

NEXT: find out whether the caller's path ran at all in this boot - **CloverEFI may be
reaching this thunk through a DIFFERENT driver than the CSM one** - and if it did, why the
copy to `0xE82E0` did not land. Source: `clover_master\clover-master\LegacyBios\Thunk\Thunk.c`
(`RealModeBuffer` / `RealModeBufferSize` / `LowMemoryThunk` setup). Also test whether this is
an ARTEFACT OF OUR RIG (harness/container boot path) rather than a genuine CSM bug.

## VM86 CHAIN - all committed, separable (14 commits)
0cf1017 PDPTE re-projection | 4869711 entry open | 7af4678 PAE-aware walker |
7bf9d2a RDMSR/WRMSR EFER | 2a68aa3 no #GP injection | 85eb2a5 POPF/POPFD |
ab5ee46 skip advances | fb5f135 LOCK prefix only | 1ef53a7 #GP diagnostic |
75cc149 CR0 PE=0 vs PE=1 | bf7ec2d POPFD sizing | 522285b A20 + no inject any vector |
5e693fa LIDT ignored | 8fab5aa descriptor shadowing

State: HEAD `8fab5aa`, tree clean, artifact `out\Sse42HvDxe_RELEASE.efi` 159,872 B sha256
C518584A65A80C5A82541F14E361C2D81352A389F1770B9BB5FB817A51511670.

## DEFINITIVE: the VM86 machinery is CORRECT; the failure is a CloverEFI config issue

Read `clover_master\clover-master\LegacyBios\Thunk\Thunk.c` (362 lines, the shared thunk
machinery). Initialisation at line 359:
```c
LegacyBiosInitializeThunk (...)
  mThunkContext.RealModeBuffer     = (VOID *)(UINTN)(MemoryAddress +
                                       ((sizeof (LOW_MEMORY_THUNK) / EFI_PAGE_SIZE) + 1) * EFI_PAGE_SIZE);
  mThunkContext.RealModeBufferSize = EFI_PAGE_SIZE;
```
with the 16-bit stack at the TOP of that buffer (`Thunk.c:206`) and the register frame
copied in/out around it (`CopyMem` at 200, 267, 306, 344). Callers: `LegacyBios.c`,
`BlockIoDxe\LegacyBiosThunk.c`, `Platform\LegacyPlatform.c`.

Two consequences, both fitting every measurement:
1. **The stub we are executing IS this CSM thunk.** `LegacyBiosInitializeThunk` copied
   `LOW_MEMORY_THUNK` into low memory at `MemoryAddress` - which is why the shim sits at
   0x98000 and matches `Thunk16.nasm` instruction for instruction. The CSM's `LegacyBios`
   driver DID initialise.
2. **The `retfd` target `0xE82E:0` is the legacy BIOS entry the CSM was told to call**, and
   the code there is `FF FF`/zeros. **Under CloverEFI there is NO CSM legacy BIOS image at
   that address: CloverEFI IS the BIOS**, so the CSM's job (supplying a legacy BIOS to a
   UEFI-only firmware) is redundant in this boot and the image was never loaded. The
   `retfd` is doing exactly what it was programmed to do - jumping to an entry point that
   does not exist here.

=> The VM86 emulation is behaving CORRECTLY. The guest is being asked to call a BIOS image
this firmware never provided.

### NEXT (not a hypervisor fix)
Read the CALL SITE - `LegacyBios.c`, `BlockIoDxe\LegacyBiosThunk.c`, `Platform\LegacyPlatform.c`
- to find where `0xE82E:0` comes from (an `mThunkContext` field or a hard-coded LEGACY_BIOS
address) and whether CloverEFI's own path is expected to SKIP it. **If this is a CSM-only
path that CloverEFI should never take, the fix belongs in CloverEFI's configuration (do not
boot the CSM driver), not in the hypervisor.**

## THE ONE VERIFICATION OWED
OVMF has not been run on the last 14 VM86 commits. All are gated on `GuestVm86Mode`, but
that is reasoning, not measurement, and OVMF (Linux -> Run /init) is the independent check
that the long-mode path is intact. RUN IT on `C518584A...` before trusting this line.

## LOOP CLOSED AT THE SOURCE: the CSM calls a legacy BIOS image this boot never loaded

`clover_master\clover-master\LegacyBios\LegacyBios.c:241-246`:
```c
LegacyBiosImageSize = 0x20000;                                    // 128 KB
Private->BiosStart  = (UINT32) (0x100000 - LegacyBiosImageSize);  // = 0xE0000
Private->LegacyBiosImageSize = (UINT32) LegacyBiosImageSize;
...
Private->Cpu->FlushDataCache (Private->Cpu, Private->BiosStart, ...);
Private->LegacyRegion->Lock  (Private->LegacyRegion, Private->BiosStart, ...);
```
The CSM's legacy BIOS image lives at **0xE0000-0xFFFFF** (top 128 KB of low memory). Our
measured `retfd` target - CS `0xE82E`, IP 0 -> linear `0xE82E0` - is **offset 0x82E0 inside
that image**. The bytes there are `FF FF`: **the image was never copied in.**

Everything now closes:
- the shim at `0x98000` IS the CSM's `LOW_MEMORY_THUNK` (`LegacyBiosInitializeThunk`,
  `Thunk.c:359`), so `LegacyBios` DID initialise;
- the thunk then calls `BiosStart + 0x82E0 = 0xE82E0`, which is EMPTY -> **no legacy BIOS
  image was installed in this CloverEFI boot** (the CSM expects a `LegacyBiosImage`
  file/FV; CloverEFI has no such image because **CloverEFI IS the BIOS**);
- therefore the failure is NOT in our VM86 state: the guest executes a `Thunk16`-shaped
  shim correctly and is returned to an entry point that does not exist.

### CONCLUSION
This is a **configuration issue of the CloverEFI chain, not a hypervisor bug.** The CSM
`LegacyBios` driver should not be started - or should not be handed a BIOS entry it cannot
provide - under a firmware that has its own legacy BIOS.

### NEXT (not hypervisor work)
1. Check where `LegacyBiosImage`/`BiosStart` get their content (the file/FV the CSM copies
   before `FlushDataCache`) and whether CloverEFI's `config.plist`/driver list loads the CSM
   drivers at all.
2. If the image is absent, EXCLUDE `LegacyBios`/`BiosVideo`/`BlockIoDxe` from the Clover
   driver set for this rig. The VM86 path then will not be exercised by that call - which is
   the CORRECT behaviour, and the VM86 work stands validated by the shim execution we
   already achieved.
3. STILL OWED: run OVMF on `C518584A...` (14 `GuestVm86Mode`-gated commits since the last
   measurement) to confirm Linux still reaches `Run /init`.

## CORRECTION: SeaBIOS DOES exist - the target is UNSHADOWED ROM, not a missing image

My previous "the image was never copied in" conclusion was WRONG. SeaBIOS is the legacy BIOS
that booted Clover, so of course a legacy BIOS exists. The relevant fact is WHERE it lives:
SeaBIOS's ROM occupies the `0xE0000-0xFFFFF` window, and `0xE82E0` reading `FF FF` means that
address is **unshadowed ROM space**, NOT a missing BIOS.

So: the thunk is calling a real-mode entry that Clover computed for ONE BIOS layout while
SeaBIOS lays itself out DIFFERENTLY. That is a **Clover<->SeaBIOS integration issue**, not
our VM86 state and not a missing image.

### In progress (assigned)
1. Read `BiosVideo\BiosVideo.c` / `BiosVideoNew.c` / `BiosKeyboard\LegacyBiosThunk.c` thunk
   setup: where the INT 10h/INT 16h real-mode target comes from (IVT lookup vs
   hard-coded/CSM-style `BiosStart + offset`), and where the 16-bit stub is placed.
2. Read the actual IVT at thunk time (`0:0x40` INT 10h, `0:0x58` INT 16h) and compare with
   the computed target - is it `0xF000:xxxx` (shadowed SeaBIOS) or the `0xE82E:0` we see?
3. Decide Clover-side vs SeaBIOS-layout question.

### EXPLICIT GUIDANCE (record it)
**Do NOT add a hypervisor-side translation from a CSM-style target to the SeaBIOS one.** If
the target is wrong the fix is Clover-side (driver/config); if it is right but unshadowed
that is a SeaBIOS layout question. A hypervisor hack here would make a future real-hardware
failure impossible to reason about.

### STILL OWED AND MORE IMPORTANT
Run OVMF on `C518584A...`: 14 `GuestVm86Mode`-gated commits since the last measurement, and
Linux reaching `Run /init` is the independent check that the long-mode path is intact.

## OVMF VERIFIED GREEN + THE REAL BUG IS A SEGMENT/OFFSET TRANSPOSITION

### OVMF on C518584A... (the owed independent check): PASS
33/33 KAT PASS, x2APIC self-test OK, S3 ARMED, Decompressing OK, `Run /init` OK,
**panic 0, resets 0, check_CR0 0**. The 14 `GuestVm86Mode`-gated commits have NOT touched
the long-mode path. THIS VERIFICATION IS NOW DONE.

### The IVT at thunk time (Bochs `xp`, breakpoint at 0xE82E0)
```
INT 10h (0x40): 70 7d 00 c0 -> C000:7D70  (VGA BIOS)
INT 11h (0x44): 4d f8 00 f0 -> F000:F84D
INT 12h (0x48): 41 f8 00 f0 -> F000:F841
INT 13h (0x4C): fe e3 00 f0 -> F000:E3FE  (SeaBIOS disk)
INT 15h (0x54): 59 f8 00 f0 -> F000:F859
INT 16h (0x58): 2e e8 00 f0 -> F000:E82E  <-- keyboard, SeaBIOS
INT 17h (0x5C): d2 ef 00 f0 -> F000:EFD2
```

### THE BUG: the far-return frame is popped with segment/offset TRANSPOSED
The failing target is `0xE82E`, which is exactly the OFFSET of SeaBIOS's INT 16h handler
`F000:E82E` (linear 0xFE82E). The guest instead lands at CS `0xE82E`, IP 0 = linear 0xE82E0
- the OFFSET used as a SEGMENT with a ZERO offset.

The frame in MEMORY IS CORRECT: at `0x98FF2` the bytes are `2e e8` (0xE82E, the offset)
followed by `00 f0` (0xF000, the segment). A `retf` popping IP then CS from 0x98FF2 lands
exactly at `F000:E82E` - correct. **We pop it with the wrong operand size/position**
(`retfd` -> 4-byte EIP + CS from 0x8FF6 instead of 2+2 from 0x8FF2), which puts 0xE82E into
CS and zero into IP.

Not a CSM-style `BiosStart + 0x82E0` (that coincidence in numbers is what fooled the previous
analysis), and NOT an empty IVT (healthy SeaBIOS/VGA-BIOS). No hypervisor-side target
translation is needed or allowed.

### THE BUG IS OURS AND SMALL
Our handling of the far return / stack pointer around the shim's `popfd` / `lea esp` /
`retfd` - most likely a 2-vs-4-byte discrepancy in the POPFD emulation's SP adjustment, or
in how `retfd`'s operand size is derived in VM86.

NEXT: at the `0x98FF2` breakpoint, single-step the `retfd` (`s`) watching `rsp` and the
CS:IP it loads, plus dump `SS:SP` at that instant. That shows whether SP is 4 bytes high
(POPFD) or the `retfd` is treated as 32-bit. Then fix the SP accounting and re-run.

## BUG LOCALISED: our POPFD's SP arithmetic (retf is NOT emulated - the CPU pops)

Checked: `retf`/`retfd` is NOT emulated on the VM86 path. `0xCB`/`0xCA` appear only in
`Sipi.c` (the SIPI interpreter: `case 0xCB: /* RETF */` at 2164-2177, `case 0xCA` at 3464).
`VmxExit.c`'s VM86 handler has NO retf case, so the shim's `66 CB` runs NATIVELY as a VM86
far return - the CPU, not us, pops the frame.

That moves the bug one step earlier: whatever CS:IP the native `retfd` loads is determined
entirely by the STACK POINTER and frame contents at that instant. The frame in memory is
CORRECT:
```
0x98FF2: 2e e8   -> 0xE82E  (the INT 16h offset, F000:E82E)
0x98FF4: 00 f0   -> 0xF000  (SeaBIOS's segment)
```
A 16-bit far return with SP = 0x8FF2 pops exactly that and lands at `F000:E82E` - correct.
Our guest ends at `E82E:0`, which is what you get when the OFFSET lands in CS. Since `retfd`
(with the 66 prefix) pops a 4-byte EIP, `E82E` can only land in CS if the stack pointer is
**4 bytes off** at the return - exactly the offset the shim's `popfd` would contribute if its
SP accounting is wrong.

=> PRIME SUSPECT: **our POPFD emulation's SP arithmetic** (or a mismatch between the 4-byte
pop we emulate and the 2-byte stack model the shim uses). NOT `retfd`.

### DECISIVE CHECK (no build needed)
At the `pb 0xE82E0` stop, `sreg` gives `SS=0x9000`. Read `rsp` at that moment and
`xp /16bx <0x90000 + rsp>`. If the bytes there are `00 f0 ...` instead of `2e e8 ...`, then
SP is 4 bytes high and the POPFD accounting is confirmed as the bug. Adding `s` after the
breakpoint also shows the exact CS:IP the `retfd` loads. Debugger script pattern already
exists: `bochstest\cmds_ivt.txt`.

State: HEAD `8fab5aa`, tree clean, artifact sha256
C518584A65A80C5A82541F14E361C2D81352A389F1770B9BB5FB817A51511670.
**OVMF VERIFIED GREEN on this artifact** (33/33 KAT, x2APIC, S3 ARMED, Run /init, 0 panic,
0 resets) - the long-mode path is confirmed untouched by the 14 VM86 commits.
Clover clean apart from this one transposition.

## TWO REAL BUGS FIXED (a42f266) - one of them SYSTEMATIC; one accounting error left

1. **Segment pops (`POP ES/SS/DS/FS/GS`) were SKIPPED WITHOUT POPPING.** Privileged at IOPL 0
   in VM86 so they arrive as #GP, and the handler merely advanced RIP. But the shim's
   epilogue is `push word [esp+0x3A] / pop gs`, so skipping the pop leaves **SP two bytes
   high** and every later stack operation (popfd, lea esp, retfd) reads the wrong slot. They
   now pop the operand (2 bytes, 4 with a 66 prefix) and write base = selector<<4, limit
   0xFFFF, AR 0xF3 - the VM86 model.
2. **The new RSP/RFLAGS were written ONLY to `gGuestCurrent->Orig*`.** The dispatcher's resume
   tail deliberately does NOT copy those back while `GuestVm86Mode` is set (that is what
   keeps the VM86 state alive), so **the SP update never reached the guest at all**. This is
   a SYSTEMATIC defect: it affected EVERY VM86 handler that changes RSP or RFLAGS. They now
   `VMWRITE` `VMCS_GUEST_RSP` / `_RFLAGS` directly, exactly like RIP.

Clover after the fix: check_CR0=0, PDPTR=0, resets=0, gate flood 0, one [SELFTEST] entry,
KAT 33/33 - but the guest STILL ends at CS 0xE82E, so ONE more stack-slot accounting error
remains in the shim's `popfd / lea esp,[esp+4] / retfd` epilogue.

### What the measurements say now
At the point of interest `SP = 0x8FF6`, while the genuine INT 16h frame (IP 0xE82E, CS
0xF000) sits at `0x98FF2` - i.e. the frame is **4 bytes BELOW SP**. So either `popfd` must
NOT advance (the shim's `66 9D` may not be a 4-byte pop in a 16-bit segment the way we
assume), or `lea esp,[esp+4]` is not what we think.

### NEXT (no guessing)
Single-step `0x98105 ... 0x9810B` in the debugger (`s` a few times, with `r`/`sreg` after
each) and watch `sp` plus the CS:IP the `retfd` actually loads. That shows whether SP should
be `0x8FF2` or `0x8FFA` at the `retfd`, and which of the two instructions is sized wrong -
the 16-bit-vs-32-bit question, now localised to TWO instructions.

State: HEAD `a42f266`, tree clean, artifact `out\Sse42HvDxe_RELEASE.efi` sha256
E42A01752890F781...; OVMF green on the same code path (33/33 KAT, x2APIC, S3 ARMED,
Run /init, 0 panic, 0 reset).

## *** MILESTONE: A REAL BIOS CALL EXECUTES AND RETURNS AS A VM86 GUEST ***

Single-step of the shim's epilogue on build `a42f266`:
```
(0) [0x00098103] 9800:0103   popf                  ; 669d          rsp=0x8FEA
(0) [0x00098105] 9800:0105   lea esp, ss:[esp+4]   ; 66678d642404  rsp=0x8FEE
(0) [0x0009810b] 9800:010b   retf                  ; 66cb          rsp=0x8FF2
(0) [0x000fe82e] f000:e82e   sti                   ; fb            rsp=0x8FFA
cs:0xf000  dh=0x008f930f  dl=0x0000ffff  valid=1
ss:0x9000  dh=0x008f9309  dl=0x0000ffff  valid=7
```
- `popf` advanced SP by **4** (so `66 9D` IS a 4-byte pop in a 16-bit segment),
- `lea esp,[esp+4]` added **4**,
- `retf` (`66 CB`) landed at **`F000:E82E` with CS=F000** - exactly SeaBIOS's INT 16h
  entry from the IVT,
- and the trace shows the shim being RE-ENTERED afterwards (the next `popf` at 9800:0103),
  i.e. **the INT 16h call RAN and RETURNED.**

The two fixes in `a42f266` (emulate the segment pops - they had been skipped without popping,
leaving SP two bytes high; and write RSP/RFLAGS straight into the VMCS - the resume tail
does not copy `Orig*` back in VM86 so the SP update was being discarded) resolved the
transposition. The guest no longer jumps to `0xE82E:0`; it executes the real BIOS handler.

The `CS=0xE82E` lines still in the non-debug log are from a LATER thunk iteration, not the
first return. So the remaining work is no longer "which instruction is sized wrong" but
"how far does the BIOS call get, and what does the next thunk pass differently".

### NEXT
A normal Clover run with the fixed build, then find where the first `#UD`/`#GP` storm now
sits AFTER `F000:E82E` has run. The log on disk predates this fix, so it must be re-taken.

State: HEAD `a42f266`, tree clean, artifact sha256 E42A01752890F781...; OVMF green on the
same code (33/33 KAT, x2APIC, S3 ARMED, Run /init, 0 panic, 0 reset). Debugger artefacts:
`bochstest\cmds_step.txt`, `dbg_step.out.txt`.

## FIRST PASS CORRECT; SECOND AND LATER PASSES DRIFT BY 4 BYTES OF SP

Debugger trace on the fixed build (`a42f266`) proves the FIRST pass is right:
```
9800:0103  popf  (rsp 0x8FEA -> 0x8FEE)
9800:0105  lea esp,[esp+4]  (-> 0x8FF2)
9800:010b  retf  (-> 0x8FFA)
f000:e82e  sti                       <-- correct: SeaBIOS INT 16h, CS=F000
```
So the first real-mode call executes the ACTUAL BIOS handler.

But a normal run still ends with the guest at **CS base 0xE82E0** (returned to `0xE82E:0`) with
`rsp = 0x8FF6` at those #GP/#UD sites - so the **second and later** passes through the shim
return to the wrong place. The SP differs between passes (first pass began at 0x8FEA; the
failing sites show 0x8FF6), so the frame the next `retf` pops is not the one the caller
pushed.

Everything else clean: KAT 33/33 (incl. the three VM86 vectors), check_CR0=0, PDPTR=0,
resets=0, gate flood 0, one [SELFTEST] entry, OVMF green on the same binary.

### NEXT MEASUREMENT (precise)
Break on `0x98103` with an **ignore count of one** (let the first pass complete, stop on the
SECOND `popf`), then `r` / `s` / `r` again and compare `sp` and the frame at `SS:SP` against
the first pass. That shows who leaves SP 4 bytes off BETWEEN iterations.

Leading suspect: the INT 16h handler's own `iret` accounting versus our `VMCS_GUEST_RSP`
writes. Since we now write RSP directly into the VMCS, the guest's own `push`/`pop`/`iret`
and our writes must agree on the 16-bit VM86 wrap - in VM86 the stack pointer is 16-bit and
SP wraps within the 64 KiB segment, so a 32-bit RSP written by us can disagree with what the
guest's next `iret` produces.

State: HEAD `a42f266`, tree clean, artifact sha256 E42A01752890F781...; debugger artefacts
`bochstest\cmds_step.txt`, `dbg_step.out.txt`, `cmds_ivt.txt`, `dbg_ivt.out.txt`.

## EARLY PASSES ARE CONSISTENT - the bad return is a LATER thunk invocation

Two consecutive hits on `0x98103` (`popf`), same run:
```
pass 1: (0) [0x00098103] 9800:0103  popf ; 669d   rsp = 0x8FEA
pass 2: (0) [0x00098103] 9800:0103  popf ; 669d   rsp = 0x8FEA   (identical)
        ss:0x9000
```
So SP does NOT drift between the early iterations, and the first pass provably returns to
`F000:E82E`. The failures that leave the guest at `CS 0xE82E` come from a **LATER** thunk
invocation with a different frame - the failing sites show `rsp = 0x8FF6` = `0x8FEA + 0xC`,
a different stack position from the first two passes.

### NEXT (cheap debugger exercise - find the first bad iteration)
1. `pb 0x98103`, then `c` repeatedly (10-20 times) recording `rsp` at each stop. The first
   stop where `rsp != 0x8FEA` is the offending invocation; the frame at `SS:SP` then shows
   what it popped.
2. Or `pb 0xE82E0` and note WHICH shim invocation precedes it (a driver-side counter tagging
   each VM86 entry is the rebuild alternative).

With that SP-vs-invocation table the last stack-accounting difference should be a single,
obvious fix.

Everything else in place and verified: KAT 33/33 (VM86 vectors included), check_CR0=0,
PDPTR=0, resets=0, gate flood 0, one [SELFTEST] entry; OVMF green on the same binary
(33/33, x2APIC, S3 ARMED, Run /init, 0 panic, 0 reset).

State: HEAD `a42f266`, tree clean, artifact `out\Sse42HvDxe_RELEASE.efi` sha256
E42A01752890F781...; debugger scripts/outputs on disk (`bochstest\cmds_step.txt`,
`cmds_step2.txt`, `cmds_ivt.txt` plus their `.out.txt`).

## REVIEW FIXES (aed63f8) - TWO IN, BUILD NOT YET RE-MEASURED ON EITHER RIG

1. **UC rule in the identity map - FIXED.** `PdeBase` is `i * 1 GiB` and was never advanced,
   so `if (PdeBase >= 0xE0000000)` marked EVERY page of any PD whose BASE was above 3.5 GiB
   as UC (i.e. all RAM above 4 GiB) and left the real device window WB. Now the test runs per
   2 MiB PDE on the real physical address, with per-entry flags so UC cannot leak forward:
   ```c
   UINT64 PdeAddr    = PdeBase + (UINT64)j * SIZE_2MB;
   UINT64 EntryFlags = PdeFlags;
   if (PdeAddr >= 0xE0000000ULL && PdeAddr < 0x100000000ULL) EntryFlags |= BIT3 | BIT4;
   Pd[j] = PdeAddr | EntryFlags;
   ```
2. **`MSR_IA32_SPEC_CTRL` back to `0x48`** (`Msr.c`; `0x4A` was wrong).

Build: `out\Sse42HvDxe_RELEASE.efi` sha256 090B9F582C54D9454AB178AE3A249E6642C50FC7A0569DF91095447E7034D214.
**NOT yet re-run on either rig. The UC and SPEC_CTRL changes are HOST-WIDE, so OVMF and Clover
must BOTH be re-measured before anything else is trusted.**

### Remaining items (mapped to concrete actions)
- **PDPTE A-bit corruption** - `GuestMemory.c`, `GuestMemoryWalkPae` (~116-238, the
  `UpdateEntryBits` calls): SKIP the A/D update when `Level == 0` (PDPTE). Deliberately not
  blind-edited - it needs the exact level-variable name/scope, and a wrong edit silently
  breaks paging. FIRST THING next cycle.
- #PF/#GP interception - `VmxExit.c`, bitmap 0x6040: gate behind the VM86/diagnostic flag;
  drop the `FaultLinear != 0` CR2 guard; add IDT-vectoring/#DF promotion and honour the
  NMI-unblocking bit.
- PCMPxSTRx word + signed forms - `Emulator.c` (`Imm & 1` rejection, signed-byte compares)
  + `EmulatorKAT.c`; the existing VM86 vectors are a good template.
- SMP / ICR delivery modes - `Sipi.c`, `VmxExit.c`: inspect ICR writes for INIT/SIPI instead
  of parking the AP in HLT; without it SIPI is unreachable on Penryn.
- LMA on PG+LME; interpreter launch with PG=0 - `Msr.c` / `Sipi.c`.
- Minor: `Vmx.c` 0xE9 markers behind a build flag; `Vmx.h` stale CPUID/PAUSE defines;
  `VmxExit.c` rip-sample/fault-dump globals -> per-CPU; vendor string decision.

### RECOMMENDED NEXT CYCLE
(a) the `GuestMemoryWalkPae` `Level == 0` guard; (b) rebuild + OVMF **and** Clover runs on
that binary (mandatory - the UC change is host-wide); (c) #PF/#GP gating; (d) PCMPxSTRx;
(e) SMP/ICR.

## THREE REVIEW ITEMS DONE (aed63f8, da4aa71); ALL HOST-WIDE AND UNVERIFIED

| Item | State |
|---|---|
| 1. UC rule in the identity map | FIXED (`aed63f8`) - per 2 MiB PDE on the real physical address, per-entry flags so UC cannot leak into following PDEs |
| 2. PDPTE A-bit corruption | FIXED (`da4aa71`) - `GuestMemoryWalkPae` no longer runs `UpdateEntryBits(PTE_A)` at `Level == 0`; comment records Bochs's 0x1E6 reserved mask and that the CPU maintains A itself |
| 4. `MSR_IA32_SPEC_CTRL` | FIXED (`aed63f8`) - back to 0x48 |
| 3. #PF/#GP interception (0x6040) | OPEN - gate behind the VM86/diagnostic flag; drop the `FaultLinear != 0` CR2 guard; add IDT-vectoring/#DF promotion; honour NMI-unblocking |
| 5. PCMPxSTRx word + signed forms | OPEN - plus KATs for both |
| SMP: ICR delivery modes | OPEN - INIT must NOT park the AP in HLT; SIPI is unreachable on Penryn until fixed |
| LMA on PG+LME; interpreter launch with PG=0 | OPEN |
| Minor (0x9 markers, rip-sample state, stale Vmx.h defines, KVM vendor string) | OPEN |

Artifact: `out\Sse42HvDxe_RELEASE.efi` sha256 BDA603984838250B..., tree clean at `da4aa71`.

### *** MANDATORY NEXT STEP ***
**NONE of these three changes has been run on the rigs, and ALL THREE ARE HOST-WIDE**
(identity-map permissions, paging walk, MSR list) - they are NOT `GuestVm86Mode`-gated, so
the OVMF-green guarantee from earlier binaries does NOT extend to this one.
Run BOTH rigs on THIS EXACT BINARY before touching anything else:
- OVMF: 33/33 KAT, x2APIC self-test OK, S3 ARMED, `Run /init`, 0 panic, 0 resets;
- Clover: confirm the VM86 path still enters the shim and returns to `F000:E82E`.
Then, in order: #PF/#GP gating -> PCMPxSTRx + KATs -> SMP/ICR.

## BOTH RIGS RE-VERIFIED GREEN ON THE REVIEW-FIXED ARTIFACT (no regressions)

Artifact `out\Sse42HvDxe_RELEASE.efi` sha256 BDA603984838250B..., tree at `da4aa71`.

OVMF (the path the host-wide changes could have broken):
  KAT 33/33 - x2APIC self-test OK - S3 ARMED - Decompressing OK -> **Run /init** OK
  panic 0 - resets 0 - check_CR0 0
Clover/BIOS (the VM86 path):
  KAT 0 failures - check_CR0 0 - resets 0 - gate descriptor invalid 0 - one [SELFTEST] entry
  the shim runs (`EXC#1 vec=13 rip=0xD1`, `EXC#5 rip=0x103`) -> the Thunk16 entry/epilogue
  path is INTACT under the new PDPTE and identity-map rules.

=> The three "one-liner" fixes are SAFE on both worlds and the BASELINE IS GREEN AGAIN.

### Current state of everything
| Area | State |
|---|---|
| UC rule in the identity map | fixed, per-2 MiB PDE, verified both rigs |
| PDPTE A-bit in the PAE walk | fixed (`Level == 0` skipped), verified both rigs |
| `IA32_SPEC_CTRL` | fixed to 0x48, verified both rigs |
| VM86 entry/epilogue | in place from `0cf1017`..`a42f266` (PAE PDPTE bits, U/S PDEs, CR3 invariant, RDMSR/WRMSR, POPFD sizing, segment pops, VMCS RSP/RFLAGS, GDTR/IDTR virtualization, A20 guard, no exception injection); the shim returns to `F000:E82E` = SeaBIOS INT 16h per the debugger trace |

### QUEUE (agreed order)
1. Gate #PF/#GP interception (0x6040) behind the VM86/diagnostic flag; remove the
   CR2-non-zero guard; add IDT-vectoring/#DF promotion and honour NMI-unblocking.
2. PCMPxSTRx word-form + signed byte ranges, plus KATs.
3. SMP/ICR delivery-mode inspection so INIT no longer parks the AP in HLT (SIPI is
   unreachable on Penryn until this is fixed).
4. LMA on PG+LME; interpreter launch with PG=0.
5. Minor cleanup: gate the 0xE9 markers, per-CPU rip-sample/dump state, stale `Vmx.h`
   defines, and a deliberate decision on the vendor string.

## #PF INTERCEPTION REMOVED (f92af00) - verified both rigs

Rather than gating the bitmap behind a new flag, the diagnostic bit was dropped outright:
`#UD` stays (the driver's purpose), `#GP` stays (VmxEnterVm86RealMode/VmxLeaveVm86RealMode
already arm and clear it per-VM86), **`#PF` is no longer intercepted**. Every guest page
fault had been costing a VM exit plus a TLB flush - that is gone.

Side effect: the three #PF-path defects from the review (the `FaultLinear != 0` CR2 guard,
missing IDT-vectoring/#DF promotion, ignored NMI-unblocking bit) are now MOOT for the common
path, because the guest services its own page faults. They matter only if a #PF is ever
re-injected by the emulator's pending-fault path, which still writes CR2 correctly.

Verified on both rigs, same binary:
- OVMF: KAT 33/33, x2APIC self-test OK, S3 ARMED, Decompressing -> **Run /init**, panic 0, resets 0.
- Clover: KAT 0 failures, check_CR0=0, resets 0, gate flood 0, one [SELFTEST] entry; the shim
  runs (EXC#1..EXC#5 at the Thunk16 entry/epilogue).

Artifact `out\Sse42HvDxe_RELEASE.efi` sha256 E008FA504D59027C...; tree clean at `f92af00`.

## REVIEW STATUS
| Item | State |
|---|---|
| 1. UC rule (per-2 MiB PDE) | DONE, both rigs green |
| 2. PDPTE A-bit in the PAE walk | DONE, both rigs green |
| 3. #PF interception | DONE (bit removed); #PF sub-items moot for guest faults |
| 4. IA32_SPEC_CTRL = 0x48 | DONE |
| 5. PCMPxSTRx word-form + signed byte ranges (+ KATs) | **NEXT** - the emulator's weakest area |
| SMP: ICR delivery modes (INIT/SIPI) | next after that - without it the AP path is unreachable on Penryn |
| LMA on PG+LME; interpreter launch with PG=0 | open |
| Minor: 0xE9 markers behind a flag, per-CPU rip-sample/dump state, stale Vmx.h defines, KVM vendor string | open |

Recommended: item 5 next - self-contained in `Emulator.c`/`EmulatorKAT.c` and testable with the
existing KAT harness (include a VM86-context vector, as done for POPCNT); then the ICR work,
which needs the SIPI path exercised.

## ITEM 5 (PCMPxSTRx) SCOPED PRECISELY - ready to implement, not half-edited

Current state in `Emulator.c` (handler at **1435-1560**):
- the four ops (`equal any` / `ranges` / `equal each` / `equal ordered`) operate on BYTE
  lanes only: `A[i]`/`B[j]` are `UINT8`, the range test is `B[j] >= A[k] && B[j] <= A[k+1]`
  on UNSIGNED bytes, and the polarity mask is a 16-bit `LaneB` mask;
- the word form is rejected earlier (`Imm & 1` -> `EFI_UNSUPPORTED`), which is why anything
  dispatching on CPUID SSE4.2 with UTF-16 lanes faults;
- the signed-byte case (`imm8[1] = 0`) currently compares as UNSIGNED.

### The change (all inside that handler)
1. Derive the element width from `imm8[0]` (`1` = 16-bit) and index lanes accordingly:
   `A[i]`/`B[j]` become `UINT16` reads for the word form.
2. Mask/limit `LanesA`/`LanesB` by 16/8 ELEMENTS instead of 16 bytes, and make the valid mask
   `(1 << Lanes) - 1` for the correct lane count.
3. Signed comparisons when `imm8[1] = 0`: `INT8`/`INT16` casts in BOTH the `ranges` test and
   any equality needing ordering (bitwise equality is unaffected).
4. Keep the polarity and index/mask result logic (already correct for bytes) generic over the
   lane count.

### KATs to add (existing three VM86 vectors are a good template)
- byte `ranges` with a negative-to-positive span in SIGNED mode;
- word `equal any`;
- word `ranges` signed (e.g. -5..+5);
- word `equal ordered`;
- one case exercising MASKED NEGATIVE polarity with 8 word lanes - catches the aggregation
  bug class the review flags.

## STATE - ALL GREEN
HEAD `f92af00`, tree clean, artifact sha256 E008FA504D59027C...; OVMF 33/33 KAT / x2APIC /
S3 ARMED / Run /init / 0 panic / 0 reset; Clover KAT 0 failures, check_CR0=0, resets 0, gate
flood 0, one [SELFTEST] entry.

Review status: items 1,2,3,4 DONE and both-rig verified; 5 SCOPED (above); then SMP/ICR
delivery modes, LMA-on-PG+LME, interpreter launch with PG=0, and the minor cleanup.

## ITEM 5 IMPLEMENTED (2041a65) - regression-clean; NEW-PATH KATs PENDING

`PcmpxstrCompute` is now lane-model-driven instead of byte-only:
- **`LANE(op, k)`** reads a byte or a little-endian WORD depending on `imm8[0]`;
- **`LANECMP(v)`** normalises to `INT16` as SIGNED or UNSIGNED per `imm8[1]`, so `ranges` now
  compares numerically in signed mode (`(INT16)(INT8)v` for bytes, `(INT16)v` for words)
  instead of raw `UINT8`;
- the implicit-length zero scan and the clamp run in LANES (8 for the word form, not 16);
- the expanded `*M` mask (`imm8[6]=1`) is emitted PER LANE (`0xFF`/`0xFFFF` per set bit)
  instead of per byte;
- the word form is no longer rejected with `EFI_UNSUPPORTED`.

Regression check (OVMF, new build): KAT **33/33** including all existing byte vectors -
`PCMPISTRI_equal_any`, `PCMPISTRM_equal_any`, `PCMPESTRI_equal_any` all PASS - plus x2APIC
self-test OK, S3 ARMED, Decompressing -> `Run /init`, panic 0, resets 0.
Artifact sha256 `06F22E6502D88C18...`; tree clean at `2041a65`.

### *** STILL OWED: the KATs that exercise the NEW paths ***
The implementation is regression-clean but the NEW code paths are UNTESTED - the existing 33
KATs are byte-lane vectors, so they cannot catch a word-form or signed-mode error. Vectors
ready to add (next to the existing PCMPISTRI block in `EmulatorKAT.c`):
- word `equal any` (`imm8 = 0x02`);
- word SIGNED `ranges` across the sign boundary (`imm8 = 0x0A`, span -5..+5);
- byte SIGNED `ranges` across the sign boundary (`imm8 = 0x01`, span -2..+2);
- word `equal ordered` at offset 1 (`imm8 = 0x02`);
- 8-lane word `masked negative` (`imm8 = 0x32`) - the aggregation-mask case.
Do NOT treat item 5 as closed until these pass: the whole point of the review finding was
that silent wrong answers are worse than a clean rejection.

## REVIEW STATUS
1-4 DONE and rig-verified; 5 IMPLEMENTED + regression-verified, KATs pending. Next: SMP/ICR
delivery modes (INIT must not park the AP in HLT or SIPI stays unreachable on Penryn),
LMA-on-PG+LME, interpreter launch with PG=0, then the minor cleanup list.

## KAT VECTORS FOR THE NEW PCMPxSTRx PATHS - prepared with hand-computed expectations

Not yet written into `EmulatorKAT.c` (deliberately: the harness needs three coordinated touches
per vector - an instruction array, a test function, a runner entry - and a wrong expected value
would give a FALSE PASS/FAIL, the one thing a KAT must never do). Ready to paste:

1. **Word `equal any`, PCMPISTRI, `imm8 = 0x02`** - insn `66 0F 3A 63 C1 02`.
   A (words) = `L"A"`, `L"B"`, `L"\0"`; B (words) = `L"C"`, `L"B"`, `L"\0"`.
   B lane 1 (`0x0042`) matches A lane 1 -> `IntRes1 = 0b10` -> **ECX = 1** (LSB index,
   `imm8[6]=0`). Before the fix this returned EFI_UNSUPPORTED: it is the "word form works at
   all" check.
2. **Word `ranges`, SIGNED, PCMPISTRI, `imm8 = 0x05`** (word|signed|ranges).
   A = words `-7`, `+10`, terminator -> signed range [-7, +10]; B = words `0`, `+20`.
   lane 0 inside, lane 1 outside -> **ECX = 0**. With the OLD unsigned-byte code `-7` would be
   `0xF9 = 249`, giving the empty range [249, 10] and the OPPOSITE answer - THIS is the
   signedness check.
3. **Byte `ranges`, SIGNED, PCMPISTRI, `imm8 = 0x04`** - A = `FE`(-2), `02`(+2), 0x00;
   B = `01`(+1), `05`(+5), 0x00. lane 0 inside [-2,+2], lane 1 outside -> **ECX = 0**.
4. **Word `equal ordered` + `masked negative`, `imm8 = 0x32`** (word|masked-negative|
   equal-ordered, MSB select off) - exercises the per-lane valid mask with only 8 lanes
   (the aggregation case). Expected `IntRes1 = ~match & valid_mask`, so the index lands on the
   first NON-matching lane.

WHERE: `EmulatorKAT.c`, next to `mKatInsn_PCMPISTRI_equal_any` / `mKatInsn_PCMPESTRI_equal_any`
- one `STATIC CONST UINT8` array per vector, one `STATIC VOID Kat...()` doing `KAT_BEGIN()`,
`X86SetXmm(0, A)`, `X86SetXmm(1, B)`, `KAT_RUN(name)`, compare `X86GetGpr32(REG_RCX)`,
`KAT_PASS`; plus a runner call and the entry count bumped from 33.

State: HEAD `2041a65`, tree clean, artifact sha256 06F22E6502D88C18...; OVMF 33/33 KAT (byte
vectors all PASS on the rewritten compute), x2APIC OK, S3 ARMED, Run /init, 0 panic, 0 reset.
These four vectors are the ONLY thing left to close review item 5; after that: SMP/ICR delivery
modes, LMA-on-PG+LME, interpreter launch with PG=0, minor cleanup.

## THE NEW KAT CAUGHT A REAL DEFECT IN THE WORD-FORM CODE

The word-form vector was added (`PCMPISTRI_word_eqany`: `66 0F 3A 63 C1 02`, XMM0 = `L"AB"`,
XMM1 = `L"CB"`, expect ECX = 1) and OVMF reported:
```
[KAT] === Emulator KAT harness begin (34 entries) ===
[KAT] FAIL PCMPISTRI_word_eqany: rcx=0x10 expected 1 (word equal-any)
```
`rcx = 0x10` is "no matching lane" (16 = the no-match index), so the freshly written
`PcmpxstrCompute` does NOT find `B[1] = 0x42` matching `A[1] = 0x42` in the word form, even
though the lane arithmetic looks right on paper (`Width = 2`, both lanes 0x42, unsigned
compare).

LIKELY CULPRITS:
1. the **implicit-length zero scan** - `imm8 = 0x02` is PCMPISTRI, so `LanesA`/`LanesB` come
   from scanning for a zero LANE; check it stops at 2 and not 0;
2. the lane macro's use of `P` as `CONST UINT8 *` combined with `2*k` indexing under the
   `Width` optimisation.

The KAT was REVERTED because a failing KAT makes the driver refuse to launch BY DESIGN (that
is its safety property), and the good artifact was restored:
- tree clean at `2041a65`, `edkenv` synced;
- artifact sha256 06F22E6502D88C18156F3D245B9E28C1E0EAD67C7AE1B6D9E179AB8601002B2F (the
  word/signed implementation that passes the 33 byte vectors, x2APIC, S3 ARMED, Run /init,
  0 panic, 0 reset).

=> **This is exactly the value of the KAT suite.** The review predicted the emulator's
aggregation/word paths would only be caught by differential testing, and it found a defect
the byte vectors could not see - on the first new vector tried.

### NEXT
Debug `PcmpxstrCompute`'s word path against the three prepared vectors (word equal-any, word
signed ranges, byte signed ranges), then re-add the KATs. The IMPLEMENTATION STAYS; only the
expected/actual mismatch needs resolving. Do not re-add the KATs until the word path is fixed,
or the build will refuse to launch.

Review status: 1-4 DONE and rig-verified; **5 implemented but its word path is NOT correct
(the KAT proves it)**; then SMP/ICR, LMA-on-PG+LME, PG=0 interpreter launch, minor cleanup.

## WORD-FORM KAT PASSES (20e3557) - the failure was the TEST VECTOR, not the emulator

Root cause of the earlier FAIL: `imm8[1:0]` for the PCMPxSTRx family is **bit 0 = word,
bit 1 = signed**. The first KAT used `0x02`, which is **unsigned BYTES**, not unsigned words -
and the emulator correctly found no match in the byte view (`ECX = 0x10`, the no-match index).
The implementation in `2041a65` was RIGHT; the vector was wrong.

Corrected vector: `66 0F 3A 63 C1 03` (word, unsigned, equal-any), XMM0 = `L"AB"`,
XMM1 = `L"CB"` -> `ECX = 1`.

OVMF result on the new build:
```
[KAT] === Emulator KAT harness begin (34 entries) ===
[KAT] PASS PCMPISTRI_word_eqany
... 34 PASS, 0 FAIL
x2APIC self-test OK - S3 ARMED - Decompressing -> Run /init - panic 0 - resets 0
```
Artifact sha256 6121FD520DE74FE3B6A69BC905A73D7EDFB572ABE4F0A7538F47BE26A9936362;
tree clean at `20e3557`.

REVIEW ITEM 5 IS NOW GREEN AT THE MECHANISM LEVEL: word form, signed comparisons and per-lane
`*M` expansion are implemented, and one word vector is a permanent regression test. The
remaining prepared vectors are straightforward additions now that the encoding is nailed down:
- word SIGNED `ranges` across the sign boundary (`imm8 = 0x0A`... NOTE: re-derive from the
  corrected encoding - bit 0 = word, bit 1 = signed - before writing; the earlier 0x05/0x0A
  values in the previous note were derived from the WRONG reading and must be recomputed);
- byte SIGNED `ranges` across the sign boundary;
- word `equal ordered`;
- 8-lane word `masked negative` (the aggregation case).

## REVIEW STATUS
Items 1-4 DONE and rig-verified. Item 5 IMPLEMENTED + word KAT GREEN (three vectors pending,
recompute their imm8 values from the corrected encoding). Then: SMP/ICR delivery modes (INIT
must not park the AP in HLT, or SIPI stays unreachable on Penryn), LMA-on-PG+LME, interpreter
launch with PG=0, and the minor cleanup (0xE9 gating, per-CPU sample/dump state, stale Vmx.h
defines, vendor-string decision).

## REVIEW ITEM 5 CLOSED - 37/37 KAT GREEN (9b259f5)

```
[KAT] PASS PCMPISTRI_equal_any            (byte, existing)
[KAT] PASS PCMPISTRI_word_eqany           imm8=0x03  A=L"AB"    B=L"CB"     ECX=1
[KAT] PASS PCMPISTRI_word_ranges_signed   imm8=0x05  A={-7,+10} B={+1,+20}  ECX=0
[KAT] PASS PCMPISTRI_byte_ranges_signed   imm8=0x04  A={-2,+2}  B={+1,+5}   ECX=0
[KAT] PASS PCMPISTRI_word_eqordered       imm8=0x0D  A=L"AB"    B=L"XAB"    ECX=1
```
The two SIGNED-range vectors are exactly the ones that would have failed before the rewrite
(under the old unsigned-byte view `-7` read as `0xF9 = 249`, making the range empty). The
equal-ordered vector first used `imm8 = 0x0C` - bit0 clear, i.e. the BYTE form - on word data,
which correctly returned `0x10` (no match); `0x0D` sets the word bit and gives 1. **Both
mistakes were in the VECTORS, not the emulator** - a good sign for the implementation.

OVMF on the same binary: 37/37 KAT, x2APIC self-test OK, S3 ARMED, Decompressing -> Run /init,
panic 0, resets 0. Artifact sha256
56C31E084134BBFE86A9B2332AF8E09C6434366A57B0D912406600CCB7745CB8; tree clean at `9b259f5`.

## REVIEW STATUS - 5 of 8 DONE
| Item | State |
|---|---|
| 1. UC rule (per-2 MiB PDE) | done, both rigs green |
| 2. PDPTE A-bit in the PAE walk | done, both rigs green |
| 3. #PF interception removed | done, both rigs green |
| 4. IA32_SPEC_CTRL = 0x48 | done |
| 5. PCMPxSTRx word + signed + per-lane *M | **DONE, 5 KAT vectors green** |
| SMP: ICR delivery modes (INIT must not park in HLT so SIPI arrives) | **NEXT - last functional gap** |
| LMA on PG+LME; interpreter launch with PG=0 | open |
| Minor: 0xE9 gating, per-CPU sample/dump state, stale Vmx.h defines, vendor string | open |

Next: the SMP/ICR work, paired with a Clover run where the AP park/INIT sequence is visible in
the exit histogram (reason 3 counts).

## SMP/ICR: PRECISELY SCOPED - a FEATURE, not a one-liner (read before designing)

What the code does today:
- **HLT exit** (`VmxExit.c:1832`): sets `GUEST_ACTIVITY_HLT` - the guest's OWN HLT, wakes on
  interrupt. Unrelated to INIT.
- **INIT exit** (`VmxExit.c:2020-2024`): parks the AP ONLY when `ParkRequested` is set (the S3
  teardown path) - writes the park flag and sets `GUEST_ACTIVITY_HLT`. A normal INIT (the
  firmware's `StartupAllAPs` bring-up) does NOT park.
- **NO ICR interception anywhere.** The driver never sees the BSP's INIT/SIPI writes to
  `ICR_LOW`; it only observes what arrives at the AP as VM exits. On Penryn a SIPI delivered
  to a CPU already in VMX non-root requires the emulator to model the SIPI-induced VM exit,
  and Bochs does NOT - the comment at `VmxExit.c:2010-2014` says so for the S3 park case.

### THE FIX (the feature the review names)
1. **Trap ICR writes on the BSP** - `PROC_USE_TPR_SHADOW`/APIC-access exiting, OR the MSR
   bitmap for `IA32_X2APIC_ICR` in x2APIC mode (which this driver already puts the guest
   into);
2. **Classify the delivery** (INIT / SIPI / vector);
3. **Drive the AP state machine from the SENDER side**: INIT -> mark the AP "waiting for
   SIPI" and let the guest's AP trampoline run in real mode via the existing `Sipi.c`
   interpreter/VM86 path - instead of relying on an AP-side SIPI exit this CPU cannot deliver.

Needs: ICR decode for BOTH xAPIC MMIO (`0xFEE00300`) and the x2APIC MSR (because the driver
rewrites the MADT to x2APIC); a per-AP state (`WAIT_SIPI` / `RUNNING` / `PARKED`); wiring into
`Sipi.c`'s launch path; and a Clover run where the exit histogram shows INIT/SIPI activity
(reason 3 counts + the reason-0 mix) as the ACCEPTANCE TEST proving the AP trampoline executes.

## STATE - ALL GREEN
HEAD `9b259f5`, tree clean, artifact sha256
56C31E084134BBFE86A9B2332AF8E09C6434366A57B0D912406600CCB7745CB8.
OVMF: 37/37 KAT (five PCMPxSTRx vectors incl. word + signed ranges + word equal-ordered),
x2APIC self-test OK, S3 ARMED, Decompressing -> Run /init, panic 0, resets 0.
Clover: KAT 0 failures, check_CR0=0, resets 0, gate flood 0, one [SELFTEST] entry.

Review status: items 1-5 DONE (1-4 rig-verified, 5 with green KATs). Remaining: **SMP/ICR**
(scope above - the last functional gap), then LMA-on-PG+LME, interpreter launch with PG=0, and
the minor cleanup (0xE9 gating, per-CPU rip-sample/dump state, stale Vmx.h defines, KVM
vendor-string decision).

## ICR INSTRUMENTATION ADDED (0012d96) - and it answered the SMP question immediately

The hypervisor now LOGS every write to `IA32_X2APIC_ICR` (MSR 0x830), decoding delivery
mode (0 fixed, 4 NMI, 5 INIT, 6 SIPI), vector and destination. That is the SENDER-side
evidence the AP state machine needs, and the only viable source on this CPU class (a SIPI to
a CPU in VMX non-root is not modelled as a VM exit, so the AP-side view is incomplete).

**Clover/BIOS run: ZERO ICR writes.** The reason is in the driver's own log - that firmware
reports **"detected 1 logical CPU(s)"**, so `StartupAllAPs` brings up nothing and no INIT/SIPI
is ever issued.

=> **The SMP/ICR path is NOT exercisable on the Clover rig at all.** OVMF (2 CPUs, "S3 ARMED
... 1 AP slot(s)") is the rig where the IPI sequence can be observed and the state machine
built against.

Clover otherwise unchanged: KAT 0 failures, check_CR0=0, resets 0, one [SELFTEST] entry. The
existing AP path (driver-entry `StartupAllAPs`, AP `VMXON` + `VMLAUNCH` in `Sipi.c`) is
untouched.

Artifact sha256 77B1D16EDCF9B8BC5F9A531A1F91C385543D3CFA85B65B52A1CEDCF73B713DC8;
tree clean at `0012d96`.

### NEXT STEP FOR SMP (well-defined)
Run **OVMF** with this build and read the `IPI:` lines - that shows the real INIT/SIPI
sequence (or its absence) during AP bring-up. With that the state machine is mechanical:
per-AP `WAIT_SIPI` -> `RUNNING`, and on SIPI drive the AP trampoline through `Sipi.c` instead
of waiting for an AP-side exit. **If OVMF ALSO shows no IPIs, then the firmware's AP startup
happens BEFORE our arming and the fix belongs on the driver-entry ORDERING instead** - an
important alternative that would invalidate the whole ICR approach.

Review status unchanged otherwise: 1-5 DONE (1-4 rig-verified, 5 with five green PCMPxSTRx
KATs); SMP/ICR now has its instrumentation in place; then LMA-on-PG+LME, interpreter launch
with PG=0, and the minor cleanup list.

## DECISION: run OVMF on 0012d96 BEFORE building the ICR state machine

Rationale: the measurement decides the design, and building first risks a whole feature on an
unverified premise. The fork:
- OVMF SHOWS INIT/SIPI writes to `IA32_X2APIC_ICR` during AP bring-up -> build the per-AP
  `WAIT_SIPI`/`RUNNING` state machine driven from the sender side, as scoped;
- OVMF shows NO IPIs either -> the firmware's AP startup happens BEFORE our arming, and the fix
  is the DRIVER-ENTRY ORDERING - in which case the ICR state machine would be dead code.
One 2.5-minute run resolves it. Also note from that log whether `StartupAllAPs` happens before
or after the driver's arming point - the same question from the other direction.

NOTE ON WORKING STYLE (worth keeping): the "budget" the agent reports is not an external cap -
it is "how much can be completed AND VERIFIED before the turn ends without leaving the
workspace broken". That constraint is why the tree has been green and committed at every
handoff, and it should be preserved: prefer implement+build+regression in one turn and new test
vectors in the next over one large half-verified change.

## AP STATE MACHINE STEP (a) DONE AND VERIFIED (2223938)

`VMX_CPU_CONTEXT` gains `ApState` / `ApLastSipiVector` (0 idle, 1 wait-sipi, 2 sipi-seen).
The `IA32_X2APIC_ICR` write path decodes delivery mode, vector, shorthand and destination,
maps them to the per-CPU contexts by `ApicId`, and moves the targets:
**INIT -> wait-sipi**, **SIPI -> sipi-seen + vector**. Shorthand 1/2/3 handled (self /
all-including-self / all-excluding-self).

OVMF on the new build:
- KAT 37/37, x2APIC self-test OK, S3 ARMED, Run /init, panic 0, resets 0
- **5 IPI lines and 5 state changes** (3 INIT -> wait-sipi, 2 SIPI -> sipi-seen) - i.e. the
  state transitions were OBSERVED, not just compiled
- "AP launched into VMX non-root" present -> the existing AP path still works

Artifact sha256 8C71F1BF7F655847...; tree clean at `2223938`. Clover unaffected by design
(single-CPU firmware issues no IPIs).

### STEP (b) - next
Use `ApLastSipiVector` to drive the trampoline through `Sipi.c` (vector 0x99 -> `0x990:0`)
instead of waiting for an AP-side SIPI exit this CPU class does not model. Then a Clover
sanity run (no IPIs expected) and a final OVMF run. After that: LMA-on-PG+LME, interpreter
launch with PG=0, and the minor cleanup (0xE9 gating, per-CPU sample/dump state, stale
Vmx.h defines, vendor string).

## HANDOFF FROM vm86-feasibility - three actionable items, one stale assumption

### (a) ACTIONABLE: the stale `instr_error` diagnostic is still live
`VmxExit.c:3906-3910` prints the VM-instruction-error field after a VM-entry failure, but that
field is ONLY written by VMX-INSTRUCTION failures - so it shows the leftover `0xC` from the
failed `VMWRITE GUEST_IA32_EFER` (0x2806) that precedes every launch. **This cost a full day of
wrong "architecturally impossible" theory** (error 12 = UNSUPPORTED_VMCS_COMPONENT_ACCESS, NOT
"invalid MSR loading"). FIX: log exit qualification / exit reason instead, or at minimum
annotate that 0xC is stale and not the cause.

### (b) ACTIONABLE: `thunk: CR0.PE=0` count is a FALSE NEGATIVE
It appears 0 times in the 13:45 Clover log while that same log has 5831 VM86 lines and 10 EXC
dumps. The marker is `DEBUG_WARN`, and `PcdDebugPrintErrorLevel` filters WARN. So the handoff's
"not a real-mode thunk (count zero)" ruling is unreliable - move the marker to
`DEBUG_INFO`/`ERROR` or check the level. **Any conclusion drawn from a WARN-level marker is
untrustworthy.**

### (c) STALE: "top-level blocker is the BDS stall under early-arm" - NO LONGER TRUE
That was fixed by `4d06c00` (the per-exit DEBUG flood starved the DXE dispatcher). BdsDxe
loads, ReadyToBoot fires, Linux reaches `Run /init`. The handoff section this came from is
superseded.

### (d) OVMF re-run - ALREADY DONE
`vm86-feasibility`'s last personal OVMF run was the `0cf1017` stage, so it flagged the need. It
has since been re-run repeatedly: `2223938` gives KAT 37/37, x2APIC OK, S3 ARMED, Run /init,
0 panic, 0 resets. Current HEAD is green.

### (e) SUCCESS CRITERION - PARTIALLY MET, confirm the rest
The requirement is INT 10h/13h ACTUALLY executing and the thunk RETURNING to firmware, not
merely clean entry. The debugger trace on `a42f266` showed the shim's `retf` landing at
`F000:E82E` = SeaBIOS's INT 16h handler with CS=F000, and the shim being re-entered afterwards
- so a real BIOS call ran and returned. STILL TO CONFIRM: `INT n` dispatch under the
"never inject #GP into VM86" policy plus VME, and the `MOV CR4` (0F 22 E5) CR-access exit from
CPL3.

### (f) Confirmed: keep the Clover ExitBootServices deferral DELETED
`4e7f72f^` retains the machinery in history if ever needed; VM86 is demonstrably not closed.

Tree at `2223938`, clean and synced; nothing of `vm86-feasibility`'s is running.

## v17 AUDIT VERIFIED AGAINST HEAD 2223938 - 3 FIXED, 5 PARTIAL, 8 OPEN, 9 NEW BUGS

### FIXED (verified in code)
1. UC rule - `VmxHost.c:243,:272-278`: per-PDE `PdeAddr = PdeBase + j*2MiB`, per-entry flags copy
   (block-local, `PdeFlags` re-initialised at :246) so UC cannot leak. Only
   0xE0000000-0xFFFFFFFF gets PWT/PCD; RAM >4 GiB is WB. CORRECT.
7. PAE walker A-bit - `GuestMemory.c:196-208,:245-251`: A only when `Level != 0`, D only on the
   leaf. No other PAE caller sets A/D on a PDPTE. (The 4-level walker sets A on PML4E/PDPTE at
   :357 but those bits are IGNORED in IA-32e - cosmetic.)
9. `MSR_IA32_SPEC_CTRL` = 0x48 at `Msr.c:124`. CORRECT.

### PARTIAL
2. ICR/AP state - state tracked but **ZERO READERS**, never used to launch; non-S3 INIT still
   writes `GUEST_ACTIVITY_HLT` when VMX_MISC bit 8 = 0 (the Penryn target, `VmxExit.c:2059`);
   launch still driven by the SIPI VM-exit (:2141).
5b. FPU save/restore - FXSAVE runs AFTER the asm spilled guest XMM and captures the GUEST's
   state; no host save before VMLAUNCH; `Xsave.c:139-154` comments are WRONG.
5c. Global state - `gGuestCurrent` is per-CPU now, but rip-sample/fault-dump counters are global.
6b. INT n/IRET/PUSHF - none emulated, delegated to CR4.VME with no fallback and no readback that
   VME survived the Fixed1 mask; `VmxEnterVm86RealMode` does NOT program TR.
8. #PF/#GP - #PF gone (good), but #GP is armed UNCONDITIONALLY at launch AND cleared by
   `VmxLeaveVm86RealMode` -> per-CPU bitmap divergence; the log at `Vmx.c:1826` still claims 0x6040.
10. PCMPxSTRx - word lanes/zero scan/per-lane *M are right, BUT see N2.

### STILL OPEN (functional)
3. **LMA on PG+LME** - LMA is only ever CLEARED; `VmxSetGuestEfer` writes whatever the guest's
   WRMSR supplied (LMA unsettable by WRMSR). Guest sets LME then PG=1 -> shadow LMA=0 ->
   `VM_ENTRY_LONG_MODE` cleared -> VM-ENTRY FAILURE; walker picks the PAE path for a 64-bit CR3.
4. **Interpreter launch with PG=0** - `GuestCr0 = (S.Cr0 & ~(CD|NW)) & Cr0Fixed1` never ORs the
   fixed-1 bits (PE/PG); `:5540` only rejects bits outside Fixed1, so PG=0 passes and fails at
   VM entry. The wrong `// fixed-0 applies to the host CR0` comment (`:5514`) is still there.
   Contrast the correct `|CR0_PE|BIT31` at `:5209`.
5a. NMI fatal in root - all 255 non-#GP vectors route to a cli/hlt sink
   (`VmxExitAsm.S:487-492`, `VmxHost.c:394-400`); NMI_EXITING only covers non-root NMIs.
6a. Hardware interrupts in VM86 - IDTR stays pinned to the IVT; VME redirects software INT n to
   the IVT but HARDWARE interrupts still use the IDT. Currently MASKED only because delivery is
   gated on VMCS `RFLAGS.IF` which stays 0; ticks pile in a depth-8 ring that DROPS THE NEWEST.
6c. Silent #GP skipping - the skip advances RIP without emulating; logged at DEBUG_ERROR which is
   COMPILED OUT in RELEASE -> silent, unbounded (the fault dump is capped at 24, the skip is not).
11a. KVMKVMKVM vendor with no KVM interface. 11b. unconditional 0xE9 markers. 11c. global
rip-sample counters. 11d. `Vmx.h:433-434,:450,:413-415` - PROC_MONITOR_EXITING should be BIT29
(not 26), PROC_PAUSE_EXITING BIT30 (not 27), SEC_CPUID_EXITING is not a control at all (secondary
bit 0 = virtualize-APIC-accesses; CPUID always exits). Latent - nothing references them.

### NEW BUGS FOUND (not in v17)
- **N1 (HIGH if reachable) VM86 segment pops LOSE THE STACK POINTER** - `VmxExit.c:314-317`
  updates only `OrigRsp` and VMWRITEs only `GUEST_RIP`; the dispatcher skips the Orig*->VMCS copy
  in VM86 (`:4001-4013`) and the asm never VMWRITEs `GUEST_RSP`. THE SAME BUG CLASS FIXED FOR
  POPF at `:243-251`, left unfixed two blocks later. Masked only if a POPFD follows.
- **N2 (MEDIUM, REAL) PCMPxSTRx SIGN POLARITY INVERTED** - `Emulator.c:1462`:
  `Signed = (Imm & 0x2) == 0` but SDM `imm8[1]=1` means SIGNED. `imm8[1:0]`: 00/01 unsigned
  byte/word, 10/11 signed. **The two "signed" KATs use imm8=0x05/0x04, which the SDM defines as
  UNSIGNED - the KATs encode the same inversion, so 37/37 passing does NOT prove SDM compliance.**
- **N3 (MEDIUM) interrupts are NEVER injected during a VM86 thunk** - `GuestCanAcceptInterrupt`
  (`:1632-1652`) tests only VMCS `RFLAGS.IF`; with CR4.VME the guest's STI sets **VIF** (RFLAGS
  stays 0x20002), so the test always fails. Interrupts queue in the depth-8 ring and the newest is
  dropped permanently. Lost ticks; a thunk waiting on its own IRQ can never get it.
- **N4 (MEDIUM) ICR code races + floods** - `Msr.c:1203-1211` logs EVERY IPI at DEBUG_ERROR
  unconditionally; `:1177-1201` writes other CPUs' `gVmxContext` with no sync and SKIPS
  `ApicId == 0` so the BSP is never tracked; only MSR 0x830 observed - xAPIC MMIO `0xFEE00300`
  writes are INVISIBLE.
- N5 (LOW) the VM86 skip diagnostic reads bytes at raw `OrigRip` instead of `CsBase + IP`
  (`:1288-1289` vs the log at `:1321`); the LOCK/REP test at `:1303-1305` can misfire.
- **N6 (LOW, latent) `66 9D` POPFD size detection broken AGAIN** - `:219-220` reads `First` from
  `Lin`, but the prefix loop already advanced `Lin` past the 0x66 (`:158-161`), so `IsPopfd` is
  always false -> 2-byte pop instead of 4.
- N7 (LOW) per-CPU exception-bitmap divergence (see item 8).
- N8 (LOW) the descriptor shadow is stale across thunks - `VmxSnapshotLongMode` does not seed it
  and `VmxLeaveVm86RealMode` does not clear it; SGDT/SIDT in thunk n+1 report thunk n's values.
  After leave the VMCS is consistent, so the review's concern is answered for leave, not for entry.
- N9 (design) VM86 runs CPL3 with all of 0-4 GiB user+writable (`VmxHost.c:268-270`), so a thunk
  can write the hypervisor image, host page tables and VMCS. Acceptable only because the thunk is
  the firmware's own code.

### Cannot verify statically (needs runtime)
Whether IA32_VMX_MISC bit 8 is 0 on the target; whether CR4_FIXED1 keeps VME/PAE; whether an
external interrupt in VM86 really reaches the IDT; whether the pop gs/ds #GP path (N1) is
reachable; whether the guest exercises the PG=0->LME->PG=1 sequence; and the ZF `LanesB vs 16`
threshold for word form (`Emulator.c:1652`) which may need 8.

## BATCH A COMPLETE AND VERIFIED (commits 2d4248d, 10a8bbe, 6bf0a73)

**N2 (CONFIRMED, was a real correctness bug hidden by its own tests)**: `Emulator.c:1463` had the
polarity backwards - `(Imm & 0x2) == 0` should be `!= 0` (SDM Vol.2B: `imm8[1]=1` selects signed).
KAT encodings corrected: `word_ranges_signed` 0x05 -> **0x07**, `byte_ranges_signed` 0x04 -> **0x06**
(the old values were UNSIGNED forms, so the tests encoded the same inversion).
**The ZF lane-count threshold WAS wrong**: `LanesB vs 0xFFFF` meant "shorter than 16 bytes" for every
form, so every word-form result set ZF. Now `Valid < MaxLanes` (`Emulator.c:1660`).
Two further word-form bugs fixed in the same block: SF's implicit scan looked for a zero BYTE (ASCII
word lanes always contain one) and the no-match ECX was always 16 instead of 16/8.
**KATs 37 -> 40**, including `byte_ranges_signboundary` which gives OPPOSITE answers under signed vs
unsigned on identical data - the discriminating test the suite lacked - plus `word_full_len` and
`word_nomatch_idx`.

**N5 (CONFIRMED)**: the skip diagnostic read raw `OrigRip`; now `GuestRipLinear(OrigRip)`. Pre-fix
proof from the Clover log: the byte at physical 0x103 is `0xF0`, so the LOCK/REP heuristic forced
`SkipLen=1` and split `66 9D` into two 1-byte skips. Post-fix `len=2 bytes=66 9D ...`.

**N6 (CONFIRMED with a runtime nuance)**: `RawFirst` now captured before prefix skipping; POPFD uses
it with InsnLen measured from the post-prefix RIP so the total advance is still 2. The
segment-register pop block had the SAME bug (`66 0F A1/A9` popped 16 bits) - also fixed. Nuance: at
runtime the handler currently returns FALSE before popping (its stack read fails - see new finding 1),
so the literal "pops 2 instead of 4" is not today's behaviour; the code defect was real regardless.

**Verification (same binary, both rigs)**: OVMF 40 PASS / 0 FAIL, x2APIC self-test OK, S3 ARMED,
Decompressing -> Run /init, panic 0, resets 0, check_CR0 0, VM-entry failures 0. Clover 40 PASS /
0 FAIL, check_CR0=0, resets=0, gate flood=0, exactly one [SELFTEST] entry.
Artifact sha256 46F65700848349D96591164499D3F16721C470C22B590B4E677CF75F8E357CAD (164,064 B);
container `bochstest\lb_a.bin`. A rebuild from the committed tree is byte-identical.

## NEW FINDINGS FROM BATCH A (to fold into Batches B/C)
1. **`EmulatorGetPagingState` EFER fallback uses the HOST MSR, not the guest shadow**
   (`Emulator.c:228-235`). On this Bochs (no `VMCS_GUEST_IA32_EFER`) it sees host EFER=0x500 (LMA=1)
   while the VM86 guest needs 32-bit PAE (GuestEfer=0), so the walker treats the PAE PDPT as a PML4
   and `EmulatorReadGuestMemory` fails - THIS IS WHY the POPFD/segment-pop stack reads fail and the
   #GPs get skipped. `GetGuestBytes` already had this exact fix. **The one-line shadow change makes
   the skip flood disappear and POPFD run (RIP 0x105) but then VM entry fails with
   `VMENTER FAIL: RFLAGS[1] cleared`** - the emulated POPFD copies the popped word into RFLAGS without
   forcing reserved bit 1. THE TWO MUST BE FIXED TOGETHER and re-verified.
2. PCMPxSTRx explicit lengths: the SDM says the length is the ABSOLUTE VALUE of EAX/EDX saturating to
   16/8; the code uses UINT32 so negative lengths saturate to full length. NOT fixed - needs its own KAT.
3. Stale KAT metadata: the runtime headers claimed 37/30 entries (now made count-agnostic); the unused
   `EMULATOR_KAT_COUNT`/enum still say 30 (pre-existing).

## BATCH B COMPLETE AND VERIFIED (eb0aac7, 7552244, bb784e9)

**B1 (guest EFER shadow + RFLAGS bit 1)** - `EmulatorGetPagingState` now uses
`gVmxContext[Cpu].GuestEfer` instead of the host MSR (like `GetGuestBytes`), and the emulated
POPF/POPFD forces RFLAGS.BIT1. VM entry now succeeds (0 failures on both rigs; the predicted
`VMENTER FAIL: RFLAGS[1] cleared` was reproduced on an intermediate build).
**Skip flood: before 2403 lines (1 at cs=0x98000 + 2402 garbage at cs=0xE82E0) -> the POPFD/
segment-pop class is GONE and the guest reaches the REAL BIOS at cs=0xF0000** (2384 HLT,
28 INT 10h, 4 IRET, PUSHF). Final state: only 12 skip lines.

**B2 (N1)** - the segment pop now writes `VMCS_GUEST_RSP` as well as `OrigRsp`; also fixed the
base being derived from the full 16-bit selector while the stored selector was masked to
`& 0xFFF8` (caused "bad DS.BASE" for any non-paragraph-aligned pop). AUDIT: only the segment-pop
handler wrote the shadow without a VMWRITE - no other offenders.

**B3 (6c)** - premise CORRECTED: `DEBUG_ERROR` is NOT compiled out in RELEASE (the 2402 lines came
from a RELEASE binary); the defect was VOLUME. Channel stays `DEBUG_ERROR`; rate bound: first 8 in
full, then one line every 200 skips with a running total. Measured 262,000 skips -> 8 detail + 1304
summary lines (200x fewer), host log 562 KB -> 176 KB.

**B4 (6b)** - (a) TR selector 0x18, base = the hypervisor TSS, limit 0x67, AR 0x8B, programmed in
BOTH VM86 entry paths (base 0/limit 0xFFFF was REJECTED on evidence: Bochs' VME redirection reads
the I/O-map base at TR.base+102, so base 0 made INT n depend on the IVT's INT 19h word).
(b) CR4.VME readback passes (`VM86Vme=1`, CR4 0x2629) and an ERROR fires if lost - and NEW: the
guest's own `MOV CR4` inside the thunk WAS silently dropping VME (0x2629 -> 0x2628); now
re-asserted when FIXED1 accepts it. (c) `EmulateVm86SoftwareInterrupt` (PUSHF/PUSHFd, INT n via
IVT, IRET) gated on `!Vm86Vme`; with VME, INT n/IRET go to hardware, but the **66-prefixed PUSHFD
needed emulation unconditionally** (it #GPs in VM86 even with VME, measured at rip 0x15) - that is
what UNBLOCKED the BIOS calls.

**Both rigs, same binary**: OVMF 40/40, x2APIC OK, S3 ARMED, Decompressing -> Run /init, panic 0,
resets 0, VM-entry failures 0. Clover 40/40, check_CR0=0, resets=0, gate 0, one [SELFTEST] entry,
and com1 312 -> **497 B with `StartImage -> 0`, `kernel boot scheduled at ReadyToBoot`, `done`**.
Artifact sha256 F9D1A6A635A5FE9FA1237CF25EDF3116E1B38A495F44B60465C4550B31B80CEF (167,296 B);
container `bochstest\lb_b.bin`; rebuild from the committed tree is byte-identical.

## NEW FINDINGS FROM BATCH B
1. **The thunk EXIT was broken (fixed here, unreachable before B1+B2)**: `VmxLeaveVm86RealMode`
   clears `GuestVm86Mode`, so the resume tail copied the stale VM86 `Orig*` back -> `VMENTER FAIL:
   Enter to x86-64 guest with RFLAGS.VM`. The post-`mov cr0` instruction is `jmp 0:strict dword 0`,
   valid only in COMPATIBILITY mode (CS stays 16-bit with LMA=1) - we were triple-faulting at RIP
   0x93; and the GDTR the stub installed with LGDT must be published for that far jump.
2. **`VMX_TSS_64` had implicit padding** (`UINT32` then `UINT64`): the I/O-map base landed at offset
   108 instead of 102 and RSP0 at 8 instead of 4 -> VME redirection read a zero map base and raised
   #GP ("failed to fetch VME redirection bitmap"). Now packed with STATIC_ASSERTs on 4/102/104.
3. **Descriptor-table emulation ignored the segment-override prefix and treated disp8 as unsigned**:
   the thunk's `2E: lgdt [bx-0x12]` read from DS+0x100 instead of CS+0x00, installing a garbage
   GDTR (base 0x669D66A9). Fixed -> base 0x98130 limit 0x47, `GDT[1]=0xCF92000000FFFF`.
4. **NOT FIXED - THE CURRENT TOP BLOCKER**: **string I/O** (`26 F3 66 6F` = REP OUTSD) at
   cs=0xF0000 rip=0x2C52 #GPs and is SKIPPED (800x/76 s). The port-I/O forwarding that exists for
   `E4-E7/EC-EF` needs the `6C-6F` forms - **this is what stops the Clover guest short of booting
   the kernel.**
5. Also not fixed: `HLT` (0xF4) in VM86 is always privileged and unhandled (the `F4 EB FD` idle loop
   burns ~260k skips in 76 s, bounded only by B3); the EFER VMWRITE failure (harmless, EFER rides
   the MSR-load list); `DumpExceptionFault` prints the HOST EFER in its `efer=` field (cosmetic twin
   of B1).

## BATCH C COMPLETE (ee47989, 3b9e605, 0e515d5) - CLOVER NOW LOADS AND STARTS THE KERNEL

**C1 string I/O (the blocker)**: `6C INSB`, `6D INSW|INSD`, `6E OUTSB`, `6F OUTSW|OUTSD`, with `66`,
`67` (32-bit SI/DI + ECX), `F2`/`F3` REP, DF, the segment override on the OUTS source (ES fixed for
INS), DX as the fixed port through the same A20/KBC guards + host forwarding as E4-EF, correct
CX/ECX + SI/DI updates. The prefix loop now consumes F2/F3 and records 66 - previously `26 F3 66 6F`
was not even decoded. Port helpers split unaligned OUTW/OUTL into byte cycles. The memory side uses
the VM86 identity PDPT. REP runs in 16 KiB chunks leaving RIP un-retired at the boundary.
**Skip count at cs=0xF0000 rip=0x2C52: 800 -> 0**, and >26,500 real ATA sector transfers in 76 s.
BIOS thunks 43 -> 678; com1 497 -> **977 B**.

**C2 HLT (premise CORRECTED)**: `GUEST_ACTIVITY_HLT` is ARCHITECTURALLY ILLEGAL from VM86 - VM entry
requires `SS.DPL == 0` for the HLT state (SDM 26.3.1.5) while the VM86 checks require every segment's
AR == 0xF3 (DPL 3). So HLT is emulated by parking in the closest legal state (RIP advanced, RFLAGS.VM
cleared, CS/SS promoted to ring-0 16-bit at the same base/limit, activity HLT) with
`VmxUnparkVm86Halt()` called on EVERY exit while parked. Overall skips now 0. CAVEAT: neither rig
executes a VM86 HLT (0 park hits) - code-verified only.

**C3+C4 interrupts**: acceptance = not STI/MOV-SS/SMI-blocked AND (`RFLAGS.IF` or `VIF`) for a VM86
guest, VIP refusing; the depth-8 ring now COALESCES a duplicate vector and drops the OLDEST (not the
just-ACKed newest), losses counted per CPU (`mIntrDropped`, surfaced as `intr-drop=N`). Delivery for
VM86 is emulated KVM-style (push FLAGS with IOPL=3 and IF<-VIF, CS, IP; enter via `IVT[n*4]`; clear
VIF/TF/RF). Window exits 1M -> 52; 1,813 external interrupts handled; 0 VM-entry failures; 0 gate
flood. CAVEAT: C4 itself unexercised - BIOS disk thunks run with VIF=0.

**C5**: `DumpExceptionFault` uses the guest EFER shadow (`efer=0x500` -> `0x0`).

### Rig results (same binary)
OVMF 40/40, x2APIC OK, S3 ARMED, Decompressing -> Run /init, panic 0, resets 0, VM-entry failures 0.
Clover 40/40, check_CR0=0, gate 0, VM86 skips 0 (was 800), one [SELFTEST] entry - but **1 reset**
(see blocker 1). Artifact sha256 2A8B7853705176925C7D8325139E6340FEDE64194E8D9F7DB5C7D4ADD6F0F113
(171,360 B); container `bochstest\lb_c.bin`; rebuild byte-identical.

### HOW FAR CLOVER GETS NOW (com1 977 B) - NEW GROUND
```
[SELFTEST] timer fired - booting kernel
[SELFTEST] ReadyToBoot: booting the injected kernel
[SELFTEST] bzImage: setup=0x5000 kernel=0x2112400 entry=0x100000 initrd=0x0
[SELFTEST] bzImage: low page allocation failed
[SELFTEST] kernel LoadImage -> 0x0000000000000000
[SELFTEST] kernel StartImage (does not return if the kernel boots)
```

## NEW BLOCKER 1 (TOP PRIORITY): Clover has 1 logical CPU but the kernel brings up CPU1
This rig detects only **1 logical CPU** (OVMF detects 2), so APs are not virtualized. After the kernel
starts, the guest performs x2APIC `INIT, INIT, SIPI` to CPU1; CPU1 takes `3rd (13) exception with no
resolution` and Bochs RESETS the machine (1 reset). Fix directions:
(a) virtualize the AP under Clover; (b) advertise ONLY the BSP in the rewritten MADT when only 1 vCPU
exists; (c) stop forwarding INIT/SIPI ICR writes to the real LAPIC (AP bring-up is already driven
sender-side).

## Other new findings
2. C4 unexercised (VIF=0 during BIOS disk thunks); a rig reaching `sti; hlt` INT 16h wait would test
   both C2 and C4.
3. After StartImage the kernel runs ~10 s with NO com1 output before SMP bring-up, while the same
   kernel prints normally under OVMF - check whether the LoadOptions cmdline
   (`earlyprintk=serial,ttyS0`) actually reaches the EFI stub on the Clover path.
4. `[SELFTEST] bzImage: low page allocation failed` - investigate; the kernel still loaded.

## BATCH D COMPLETE (9c7c042, 45ad77e, 8c325c4, ddad4f9) - CLOVER BOOTS THE KERNEL TO /init, 0 RESETS

**D1 (blocker) - truncated MADT to the virtualized CPUs.** Chosen candidate (a): the
rewrite already walks every processor entry and is the only CPU list the guest sees, so
advertising exactly the CPUs in the MP-services map is both minimal and sufficient. The MP
lookup + `VmxInitApicIdMap` moved *before* the entry-time rewrite; `Sse42HvMadtExposeX2Apic`
now filters type-0 entries through `VmxIsApicIdPresent` (new in Vmx.c), drops type-4 NMI
entries whose UID no longer has a processor (0xFF wildcard kept), and keeps the first entry
as a defensive fallback if the MADT APIC IDs do not match the map at all.
Clover: "detected 1 logical CPU(s)", "MADT built: 1 type-9" (was 2), "drop local APIC id
0x1", `MADT verify: 1 local x2APIC entries`; guest sends no INIT/SIPI to CPU1;
**resets 0 (was 1)**, "3rd (13) exception" 0, VM-entry failures 0. OVMF unchanged: 2 type-9,
2 CPUs.

**D2 - LMA is now derived, not stored.** `VmxDeriveGuestLma()` = EFER_LMA iff CR0.PG &
EFER.LME; `VmxSyncGuestLma()` re-derives the shadow from the CR0 the CPU will actually load
(`VMCS_GUEST_CR0`, not the read shadow - with shadow paging PG stays 1 while the guest sees
PG=0) and rewrites the VM-entry MSR-load list when it changed. Called on every EFER WRMSR,
on MOV-to-CR0, and as a safety net in `VmxPrepareGuestEntryMode` before choosing the IA-32e
entry control; VM86 keeps its explicit LME|LMA clears. Driver entry asserts all four PG/LME
combinations plus a stale LMA bit: **"LMA derive self-test OK"** on both rigs. The exact
guest transition (LME set while PG=1) is not reached by either boot - the AP SIPI path that
would do it is not taken - so D2 is code-verified + self-tested, not runtime-exercised.

**D3 - interpreter AP launch with PG=0.** `SipiEmulateAndLaunch` now builds
`GuestCr0 = (S.Cr0 | CR0_PE | CR0_PG | Cr0Fixed0) & Cr0Fixed1` and clears CD/NW afterwards,
matching `SipiSetupVm86Guest`; without UG the guest-state check enforces CR0_FIXED0 (Bochs:
`~guest.cr0 & CR0_FIXED0`; SDM 26.3.1.1), which the old `& Cr0Fixed1`-only expression could
never satisfy with PG=0. The wrong "fixed-0 applies to the host CR0" comment is gone.
Not exercised on either rig: 0 SIPI VM exits (the guest's INIT-SIPI-SIPI yields the INIT
exit only), so `SipiEmulateAndLaunch` never runs; `SipiRunSelfTest*` is behind
`PcdSse42HvVerbose` (FALSE in RELEASE).

**D4 - Clover's silent kernel: LoadOptions encoding, not the kernel.** The Clover rig boots
the bzImage through its EFI stub because the 0x10000/0x20000/0x30000 `AllocateAddress`
reservations fail, and the stub path passed the CHAR8 command line in
`LoadedImage->LoadOptions`; UEFI/Linux define LoadOptions as UCS-2, so the stub decoded pairs
of ASCII bytes and the kernel lost console=/earlycon=/earlyprintk= (10 s of silence).
The harness now converts the cmdline to a static CHAR16 buffer (`LoadOptionsSize =
(strlen+1)*2 = 0xFC` for the current line) and prints what it passed. The failing low page is
now named: **"low page allocation failed at 0x0000000000010000 status=0x800000000000000e"**
(EFI_NOT_FOUND, the boot_params page) - a benign fallback once the encoding is fixed, and the
reason the stub path is used at all. Clover kernel log: 86,791 B, "Linux version 6.10.14",
"Command line: console=ttyS0,... earlyprintk=serial,...", earlycon uart8250, reaches
"Run /init as init process" at 28.48 s and finishes the same lines OVMF does; panic 0.

### Rig results (same driver: out\Sse42HvDxe_RELEASE.efi, 173,248 B,
### sha256 86F2E1FE01BA8DC838DEE7DE1F2FA65FAF6C952D186E9C6D017EAB4F528BED3A;
### container bochstest\lb_d.bin, sha256 AD720C2FD7EF264523E4E8805952D62A90E0D56BD15CDF050426952A4E8AC2BD)
OVMF (new firmware out\OVMF.fd, new harness): 40/40 KAT, x2APIC self-test OK, S3 ARMED,
2 logical CPUs / 2 type-9 advertised, Decompressing -> Run /init, panic 0, resets 0,
VM-entry failures 0, gate 0, check_CR0 0. 104 s wall.
Clover (private clover_d.img built with the new SelfTest.efi): 40/40 KAT, check_CR0 0,
resets 0, VM-entry failures 0, gate 0, exactly one [SELFTEST] entry, kernel reaches /init,
panic 0. 151 s wall. (S3 is UNARMED on this rig - FACS/resume context missing - policy
removes \_S3; batch C's log already showed the same, contrary to the earlier summary line.)

### Workspace/build notes (not driver commits)
* `tools\build_ovmf.ps1` passed a literal `+` to build.py (`cmd /c "a" + "b"`); now builds
  one string in `$buildCmd` first.
* `edkenv\edk2\OvmfPkg\OvmfPkgX64.dsc` still set
  `PcdSse42HvDeferVmxonToExitBootServices`, removed from the .dec by 4e7f72f; the OVMF build
  could not start until that line was dropped.
* Private rig files: `bochstest\bc_d_ovmf.txt`, `bc_d_clover.txt`, `run_batch_d.ps1`,
  `d_build.ps1`, `clover_d.img`, `OVMF_d.fd`, `flash_d.fd`, `com1_d_*`, `com2_d_*`,
  `bochs_d_*.log`, `tools\make_clover_d.py`. Shared clover_bios.img/flash_st.fd/OVMF_st.fd
  and bc_*.txt untouched.
* The new OVMF.fd (out\OVMF.fd, sha256 AE47F10C5A3C903C2F6184243D45FDAAD67E1B168525CE032662D85C36F8F3F3)
  still embeds only SelfTest.efi plus the stock OVMF modules; the driver comes from
  lb_d.bin. Rebuild of the driver from the committed tree is byte-identical.

## *** BATCH D COMPLETE - THE CLOVER CHAIN NOW BOOTS LINUX TO /init ***
## (commits 9c7c042 D1, 45ad77e D2, 8c325c4 D3, ddad4f9 D4)

**D1 - MADT truncation (candidate (a))**. `Sse42HvMadtExposeX2Apic` now filters type-0 entries with
the new `VmxIsApicIdPresent` (MP-services APIC-ID map), drops type-4 NMIs whose UID lost its
processor (0xFF wildcard kept), and keeps the first entry as a fallback. The MP lookup +
`VmxInitApicIdMap` moved before the entry-time rewrite. Rejected (c) because OVMF DOES virtualize its
AP and its INIT/SIPI arrive as VM exits, so forwarding must stay there; rejected (b) as far larger
(Clover's MP services exposes only the BSP).
Clover evidence: `detected 1 logical CPU(s)`; `MADT: drop local APIC id 0x1 (uid 0x1) - not in the MP
CPU map`; `MADT built: 1 type-9, 0 type-0, length 0x52`; guest `ACPI: APIC 0x3FCE0000 000052`,
`smp: Brought up 1 node, 1 CPU`, `x2apic enabled`. **Resets 0 (was 1)**, `3rd (13) exception` 0.
**After StartImage the kernel prints 86,791 B and reaches `Run /init as init process` at 28.48 s.**

**D2 - LMA derived, not stored.** `VmxDeriveGuestLma(Cr0, Efer)` = `EFER_LMA` iff `CR0.PG &
EFER.LME`; `VmxSyncGuestLma()` re-derives from `VMCS_GUEST_CR0` (NOT the read shadow - with shadow
paging PG stays 1 while the guest sees PG=0) and rewrites the VM-entry MSR-load list on change. Runs
on every EFER WRMSR, on MOV-to-CR0, and as a safety net in `VmxPrepareGuestEntryMode`. Driver entry
self-test: `LMA derive self-test OK: PG&LME -> 1, PG=0 -> 0, LME=0 -> 0`.
**A subtlety worth keeping: the shadow must be derived from the CR0 the CPU will actually load, not
from the guest-visible read shadow.**

**D3 - PG=0 interpreter launch.** `SipiEmulateAndLaunch` now uses
`(S.Cr0 | CR0_PE | CR0_PG | Cr0Fixed0) & Cr0Fixed1` then clears CD/NW; the wrong "fixed-0 applies to
the host CR0" comment replaced with the SDM/Bochs rule. NOT exercised on either rig (no SIPI VM exit
on this CPU model) - code-verified against the sibling VM86 path.

**D4 - THE CLOVER SILENCE ROOT CAUSE: LoadOptions encoding.** On Clover the bzImage boots through
its **EFI stub** (the fixed low-page reservations fail), and the stub path passed the CHAR8 cmdline
in `LoadOptions` - but UEFI/Linux treat LoadOptions as **UCS-2**, so the stub decoded ASCII byte
pairs and the kernel lost `console=` / `earlycon=` / `earlyprintk=`. Fixed by converting to a static
CHAR16 buffer. Result: `Linux version 6.10.14`, the exact `Command line:`, `earlycon: uart8250`,
`/init`. The "low page allocation failed" line is now named (`0x10000 status=0x800000000000000e`
EFI_NOT_FOUND) and is a BENIGN fallback into the EFI-stub path; it was only harmful because of the
encoding bug.

### RIG RESULTS (same binary)
OVMF: 40/40 KAT, x2APIC self-test OK, S3 ARMED, 2 logical CPUs / 2 type-9 advertised, Decompressing
-> **Run /init**, panic 0, resets 0, VM-entry failures 0, gate 0, check_CR0 0.
**CLOVER: 40/40 KAT, check_CR0=0, resets 0, gate 0, exactly one [SELFTEST] entry, VM-entry failures
0, and the kernel reaches `/init` at 28.48 s (86,791 B), panic 0.**
Artifact `out\Sse42HvDxe_RELEASE.efi` 173,248 B sha256
86F2E1FE01BA8DC838DEE7DE1F2FA65FAF6C952D186E9C6D017EAB4F528BED3A; container `lb_d.bin` sha256
AD720C2F...; OVMF image `out\OVMF.fd` sha256 AE47F10C...; rebuilds byte-identical.

## REMAINING (Batches E/F)
1. **OVMF activates only 1 CPU** (`smp: Brought up 1 node, 1 CPU`) although 2 are advertised and
   virtualized: the SIPI delivered to the halted AP produces **no VM exit** (0 reason-4 exits), so
   `HandleSipi`/`SipiEmulateAndLaunch` never runs. This is the remaining SMP gap and the reason D2/D3
   are code-verified rather than runtime-exercised. Fix = wire `ApState` (currently no readers) into
   the SIPI launch path.
2. **Clover S3 is UNARMED** (`S3ResumeInit: Not Found`); batch C's own log shows the same, so an
   earlier "Clover S3 ARMED" summary was inaccurate, not a regression.
3. Workspace build fixes needed to rebuild the harness: `tools\build_ovmf.ps1` passed a literal `+`
   to build.py; `edkenv\edk2\OvmfPkg\OvmfPkgX64.dsc` still set
   `PcdSse42HvDeferVmxonToExitBootServices` (removed from the .dec by 4e7f72f). Both fixed.
4. The MADT truncation predicate is "exposed by MP services", not "VmxOn succeeded" - an AP whose
   launch failed later would still be advertised (the teardown sweep handles the leak). Not reachable
   on these rigs.
5. Still queued from the audit: N4 (ICR flood/race/xAPIC-MMIO), 5a (NMI in root), 5b (host FPU save),
   5c (per-CPU sample state), item 8 (per-CPU #GP arming), 11a (vendor string), 11b (0xE9 gating),
   11d (Vmx.h bit positions), N7, N8, N9 (document), plus C4's unexercised interrupt delivery.

## BATCH E (2026-11-27) - E3 landed; E1/E2 diagnosed but NOT enabled; WIP preserved in docs/BATCH_E_WIP_core.patch

Master is now `d5106d1` (ddad4f9 + `a1784a2` S3/Clover verdict + `d5106d1`
inert per-CPU-presence / INIT-kick scaffolding).  The complete E1+E2
implementation is preserved as `docs/BATCH_E_WIP_core.patch` (applies on top of
master; touches Msr.c, Vmx.c, VmxExit.c, VmxExitAsm.S, Sipi.c).  It is NOT in
master because enabling it regresses the OVMF boot (see E1 below).

### E1 - sender-side SIPI launch: mechanism proven end to end, AP still hangs

With the WIP applied and SSE42HV_SIPI_SENDER_LAUNCH=1 the AP is launched from
the ICR side: on the SIPI ICR write the BSP records the vector, the target is
claimed 1 -> 2 and kicked with an INIT (ApicSendInitIpi, real xAPIC ICR).  The
AP's HandleInit takes the 2 -> 3 transition and calls SipiEmulateAndLaunch.
The trace proves the whole path now works on this CPU class:

  AP1: SIPI/VM86: shadow paging ON at the PE transition ...
  AP1: CR4/CR3 accesses on the trampoline
  LMA derived from CR0.PG=1 EFER.LME=1: guest EFER 0x901 -> 0xD01   <- D2 fires
  LMA set while shadow paging was on: deferred CR3=0x9C000 committed
  AP1: CR3 access=0 value=<init_top_pgt> rip=0xFFFFFFFF...D855  (secondary_startup_64)
  AP1 RDMSR 0x1B / WRMSR 0x1B (x2APIC enable) / RDMSR 0x802 / WRMSR GS_BASE
  AP1 RDMSR 0xC0000080 (EFER)                       <- last exit before the hang

WBINVD in VM86, the CR0_FIXED0 requirement, the PG=0 shadow-paging illusion and
the deferred CR3 commit at LMA were all needed and are in the WIP patch; D2's
"LMA derived ..." line fires for the first time (D2 was previously only
self-tested) and D3's VM86 launch code runs (D3 was never exercised).

Remaining defect: after common_startup_64 the AP enters start_secondary with
IF=0 and never reaches the first syscall_init MSR write.  It deadlocks in the
guest's cpuhp_ap_sync_alive() (AP spins on ap_sync_state waiting for
SHOULD_ONLINE) while the control CPU never proceeds to set it - the BSP logs no
further exits (timer ticks/HALT/MWAIT would show in the exit heartbeat), so it
is spinning with interrupts disabled.  Consequence: with the kick enabled the
guest hangs at "Booting SMP configuration:" instead of printing "CPU1 failed to
report alive state" and continuing with one CPU as batch D did, i.e. enabling
it is a regression.  That is why SSE42HV_SIPI_SENDER_LAUNCH is 0 in master.
Next step: find why the BSP's cpuhp control thread does not advance the AP
(possible areas: the AP's IF=0 spin, our interrupt-window/injection state, or a
lost guest IPI during the handshake).

Also learned: VMRESUME failures were completely silent (the asm falls into a
root-mode hlt loop).  The WIP adds VmxResumeFailure() (call after vmresume) that
dumps instr_error + guest state; it immediately showed that Bochs refuses the
Monitor Trap Flag control (VM-entry instr_error 7) - MTF is advertised but not
usable as a single-step tracer on this Bochs.

### E2 - implemented in the WIP, reverted from master

The WIP contains: bounded IPI logging (first 8 detail lines + one summary per
512 ICR writes, counts by delivery class, no per-fixed-IPI line), 32-bit
ApState/ApLastSipiVector updated with Interlocked* and a MemoryFence before the
ICR write / INIT kick, `Present` (from MP services) replacing the "APIC ID != 0"
skip so the BSP (APIC ID 0) is tracked, and a documented xAPIC-MMIO verdict
(0xFEE00300 cannot be trapped on this CPU class - no APIC-access
virtualization, no EPT, MMIO is not an I/O port; the MADT rewrite makes the
guest use x2APIC MSRs only).  It is not in master because applying the WIP's
Msr.c (alone, and together with Vmx.c) makes the OVMF guest hang at SMP even
with the kick disabled; the exact hunk was not isolated before the session
ended.  Bisect next: Msr.c vs Vmx.c vs VmxExit.c.

### E3 - landed

Clover S3 is unarmed because LocateProtocol(gEfiS3SaveStateProtocolGuid)
returns EFI_NOT_FOUND: the CloverV2-5176 build has the PI S3 stack compiled out
(Clover.fdf/Clover.dsc list S3SaveStateDxe/SmmS3SaveState/S3Resume2Pei only as
comments) and the shipped CLOVERX64.efi contains no such GUID (byte scan).  No
alternative arming route exists on that firmware: nothing of ours can run
between the S3-resume reset and the OS wake vector (no PEI boot-script
executor; ReadyToBoot/self-installed protocol only affect normal boot).  The
reason is now logged once at DEBUG_INFO, visible in the Clover log:
"S3: no EFI_S3_SAVE_STATE_PROTOCOL (Not Found) - this firmware has no PI S3
boot-script stack ... S3 stays REFUSED, cannot be armed here ...".

### E4 - still not exercised

Neither rig reaches a VM86 `sti; hlt` INT 16h-style wait.  Clover's thunks are
BIOS disk/video calls (REP OUTSD to the ATA data port, no HLT); the AP SIPI
stub is not a GuestVm86Mode thunk (its VM86 run uses the direct-VMCS path), and
the rig has no keyboard input to reach INT 16h.  C4's IVT-style hardware
interrupt delivery remains code-verified only ("delivering vector ... via the
IVT" count 0 in both com2 logs).

### Rig results (same binary: out\Sse42HvDxe_RELEASE.efi, 173,664 B,
### sha256 533EE3157CB12C2C3E8BD5E6AFC85ED7B0262B9DE90D089315F14E1F13223CCD;
### container bochstest\lb_e.bin, sha256 A1E565C6AA808C525457DA658AA5ABC82DE37BEEF3D964A1166E0851C001837C)

OVMF (private OVMF_e.fd/flash_e.fd, sha256 AE47F10C5A3C903C2F6184243D45FDAAD67E1B168525CE032662D85C36F8F3F3):
40/40 KAT, x2APIC self-test OK, S3 ARMED, MADT 2 x2APIC/2 CPUs, Linux
Decompressing -> Run /init, panic 0, resets 0, VM-entry failures 0; guest
"smp: Brought up 1 node, 1 CPU" (E1 acceptance NOT met).

Clover (private clover_e.img, sha256 FD2FDE843D7C74C2686832CE270C72270A28191CB711E9292C17ABD423F1EFCA):
40/40 KAT, check_CR0 0, resets 0, no "gate descriptor is not valid", exactly one
[SELFTEST] entry, VM-entry failures 0, kernel reaches Run /init at 28.06 s.

Private artifacts only (bc_e_ovmf.txt/bc_e_clover.txt, com1_e_*/com2_e_*,
bochs_e_*.log, run_batch_e.ps1, e_build.ps1); shared rig files untouched.

### New findings to fold in
1. Bochs advertises the "true" VMX capability MSRs, so CR3-load/store exiting
   is allowed-0 only on real Penryn and is OFF here unless requested; the WIP
   requests it (needed by the AP trampoline's deferred CR3).  It was NOT the
   cause of the SMP hang (the safe build boots with it off).
2. VMRESUME failures were a silent halt; log them (WIP).
3. Bochs honors the MTF control bit in VMREAD but rejects it at VM entry.
4. VM86 needs WBINVD/INVD and RDMSR/WRMSR 0x1A0 emulation for the Linux AP
   trampoline (its first instructions are `cli; wbinvd`, then verify_cpu()).
5. CR0_FIXED0 has to be OR-ed into the VM86 launch CR0 (NE was missing); the
   SIPI VM86 path also must set GUEST_ACTIVITY_STATE=ACTIVE (it launches from
   an INIT exit while the AP is in the HLT activity state).

## BATCH E: E3 DONE; E1/E2 IMPLEMENTED BUT NOT ENABLED (they regress OVMF)

Master is `d5106d1` on `ddad4f9`: `a1784a2` (E3 verdict) + `d5106d1` (E1/E2 SCAFFOLDING only:
per-CPU `Present`/APIC-ID map published before the image copy, 32-bit `ApState`, `ApicSendInitIpi`,
documented `SSE42HV_SIPI_SENDER_LAUNCH 0`). **The full E1+E2 diff is preserved at
`docs/BATCH_E_WIP_core.patch` (76 KB: Msr.c, Vmx.c, VmxExit.c, VmxExitAsm.S, Sipi.c).**

### E1 - the mechanism WORKS, the AP then deadlocks in the GUEST (acceptance NOT met)
With the WIP and `SSE42HV_SIPI_SENDER_LAUNCH=1`: on the SIPI ICR write the BSP records the vector,
claims 1->2 with an interlocked CAS, forwards the SIPI and kicks the AP with an INIT. The AP's
`HandleInit` takes 2->3 and runs `SipiEmulateAndLaunch`. Evidence:
```
AP1: SIPI/VM86: shadow paging ON at the PE transition (guest PG=0, real CR3=identity)
LMA derived from CR0.PG=1 EFER.LME=1: guest EFER 0x901 -> 0xD01      <- D2 FIRES (first time ever)
LMA set while shadow paging was on: deferred CR3=0x9C000 committed
AP1: CR3 access ... secondary_startup_64 / RDMSR 0x1B / WRMSR 0x1B / RDMSR 0x802 / WRMSR GS_BASE
AP1 RDMSR 0xC0000080 (EFER)                                          <- last exit
```
So **D3's VM86 interpreter path now runs** (never exercised before) and **D2's LMA-derived line fires**
(previously self-test only).
New defects found and fixed INSIDE the WIP: VM86 needs WBINVD/INVD and RDMSR/WRMSR 0x1A0
(MISC_ENABLE) emulation (the Linux trampoline starts `cli; wbinvd`, then `verify_cpu()`); the VM86
launch CR0 must OR in `CR0_FIXED0` (NE was missing -> `InvalidGuestState`); the VM86 exit must set
`GUEST_ACTIVITY_STATE=ACTIVE` (it launches from an INIT exit while the AP is HLT); and the
trampoline's `mov cr3, trampoline_pgd` is a 4-level PML4 that must be DEFERRED while the guest
believes PG=0 and committed when LMA becomes 1.
**REMAINING BLOCKER (guest-side, not the hypervisor)**: after `common_startup_64` the AP enters
`start_secondary` with IF=0 and deadlocks in `cpuhp_ap_sync_alive()` (spins waiting for
`SHOULD_ONLINE`) while the BSP never advances it; the exit heartbeat stops, so the BSP is spinning
with interrupts disabled. With the kick ON, Linux hangs at `"Booting SMP configuration:"` instead of
timing out and continuing single-CPU -> a REGRESSION, hence the switch stays 0.

### E2 - implemented in the WIP, REVERTED from master
Rate bound: first 8 detail + one summary per 512 ICR writes, counters by delivery class.
Synchronisation: 32-bit `ApState`/`ApLastSipiVector` with `InterlockedCompareExchange32` +
`MemoryFence()` before the ICR write/kick; the 2->3 CAS is the double-launch guard. BSP tracking:
`Present` (from MP services) replaces the `ApicId == 0` skip. **xAPIC MMIO verdict: `0xFEE00300`
cannot be trapped on this CPU class** (no APIC-access virtualization, no EPT; MMIO is not an I/O
port) - documented; the MADT rewrite makes the guest MSR-only.
NOT on master because the WIP's `Msr.c` (alone and with `Vmx.c`) makes OVMF hang at SMP even with
the kick OFF; the responsible hunk was not isolated. **BISECT Msr.c vs Vmx.c vs VmxExit.c before
re-enabling.**

### E3 - DONE (definitive)
Clover is unarmed because `LocateProtocol(gEfiS3SaveStateProtocolGuid)` returns `EFI_NOT_FOUND`:
CloverV2-5176 compiles the PI S3 stack out (`Clover.fdf`/`.dsc` have `S3SaveStateDxe`, `SmmS3SaveState`,
`S3Resume2Pei` only as COMMENTS) and the shipped `CLOVERX64.efi` contains ZERO occurrences of that
GUID (byte scan). No alternative hook runs between the S3-resume reset and the OS wake vector. So
**S3 must stay REFUSED on Clover** - now logged once at `DEBUG_INFO` with that explanation and \_S3
removed.

### E4 - still not exercised
Neither rig reaches a `sti; hlt` INT 16h-style VM86 wait (Clover's thunks are disk/video, the AP SIPI
stub is not a `GuestVm86Mode` thunk, no keyboard input). C4's IVT delivery remains code-verified only
(count 0 in both logs).

### Rigs (same binary)
`out\Sse42HvDxe_RELEASE.efi` 173,664 B sha256
533EE3157CB12C2C3E8BD5E6AFC85ED7B0262B9DE90D089315F14E1F13223CCD; `lb_e.bin`.
OVMF: 40/40, x2APIC OK, S3 ARMED, 2 type-9/2 CPUs advertised, Run /init, panic 0, resets 0,
VM-entry failures 0; guest `smp: Brought up 1 node, 1 CPU` (E1 acceptance not met).
Clover: 40/40, check_CR0=0, resets 0, gate 0, one [SELFTEST] entry, VM-entry failures 0, kernel
reaches `Run /init` at 28.06 s.

### NEW FINDINGS
1. Bochs advertises the TRUE VMX capability MSRs, so CR3-load/store exiting is not forced (it is on
   real Penryn); the WIP requests it for the deferred trampoline CR3. Not the SMP-hang cause.
2. **`VMRESUME` failures were a completely SILENT root-mode halt**; the WIP adds `VmxResumeFailure()`
   (VM-instruction-error + guest state). It immediately showed Bochs REJECTS the Monitor Trap Flag at
   VM entry (`instr_error=7`) despite advertising it - MTF is unusable as a single-step tracer.
3. VM86 additionally needs WBINVD/INVD + MISC_ENABLE (0x1A0) RDMSR/WRMSR, `CR0_FIXED0` in the launch
   CR0, and `ACTIVITY_STATE=ACTIVE` for the INIT-kick launch.
4. The AP launch path itself is sound; the open defect is the guest-side cpuhp handshake / IF=0
   deadlock after `start_secondary`.

## BATCH F VERIFIED GOOD - the "Clover regression" was a TRUNCATED CAPTURE, not a bug

**The regression did NOT reproduce (0/4).** Re-running the Clover rig on the exact batch-F binary
(lb_f.bin payload is byte-identical to a fresh build of 11f4e01) gave `Run /init` four times
(com1 84,522 / 84,597 / 84,608 / 84,598 B).

**The 497 B capture was a ~13 s snapshot, proven BIT-EXACTLY**: re-running the same binary/image and
force-stopping at 13.1 s reproduced com1 = 497 B with the SAME sha256 (68DE8652...) as
`com1_f_clover.out`, the same mid-line com2 truncation, and the same single `exits=2000` heartbeats.
Milestone wall clock on a passing run: SELFTEST entry 6.9 s, done 8.1 s, **ReadyToBoot 61.9 s, timer
fired 62.8 s**, Linux 68.3 s, `/init` 104.5 s - i.e. the F capture ended **55 s of wall time before
the timer could first fire**. The emulator was killed; the guest was alive (com2 at the capture point
showed ~10 thunks/s and would have grown to megabytes). `clover_f.img.lock` was left behind, i.e.
bochs was force-killed and never exited cleanly.

**Both Batch F suspects audited clean at HEAD** (no bisect needed, premise false):
- `cce7dfe`: all four exception-bitmap writers audited - launch arms `#UD` only (readback 0x40);
  both VM86 entry paths OR in `#GP`; both leave paths clear it. Runtime proof `#GP` IS armed during
  thunks: `EXC#1..#5 vec=13(#GP) cs=0x9800` (impossible otherwise) + 571 thunks completing LGDT/LIDT
  virtualisation and OUTSD transfers. Nothing outside VM86 needs #GP (CR accesses are reason 28,
  MSRs 31/32).
- `f663ae7`: only rewrites root-IDT gate 2's offset + counters + one report line. Bitmap untouched,
  guest NMI path untouched, root-NMI count 0 in every run.
- The interrupt-acceptance/VIF test was last changed by `3b9e605` (batch C), not F, and behaves
  (reason-1 exits 17 -> 20,772, zero queue-full drops).

**VERIFICATION ON THE FINAL BINARY (both rigs green)**
Clover: `Run /init` at kernel t=25.98 s; SELFTEST entry 1; timer fired 1; panic 0; **resets 0,
`3rd (13) exception` 0, `check_CR0` 0, gate 0**; KAT 40 PASS; VM-entry failures 0; root NMI 0;
com1 84,598 B (pre-F baseline 86,791 B - parity).
OVMF: 40 KAT PASS, x2APIC self-test OK, S3 ARMED 2 CPUs, Decompressing -> Run /init, panic 0,
resets 0, VM-entry failures 0; 2 logical CPUs both VMXON'd.
Driver `out/Sse42HvDxe_RELEASE.efi` 174,144 B sha256
1F4AF837629984FEC630692BD0523AB82E7C0C8226521CC9387DF6880993BBC3; container `lb_r_head.bin` sha256
EAE83675...; Clover image `clover_r_master.img`; OVMF `OVMF_r.fd` sha256 0E0285AB...; all reproducible.

## NEW FINDINGS (process, worth fixing)
1. **The batch-F OVMF firmware was STALE**: `OVMF_f.fd` (sha AE47F1...) was the 16:14 image built
   BEFORE the batch-F driver existed; `tools\build_ovmf.ps1` did not refresh `out\OVMF.fd` even
   though GenFds rebuilt the FVs. Only deleting the old FD files regenerated it. Fix build_ovmf.ps1
   to force the FD refresh.
2. **The harness's 5 s "no ReadyToBoot" fallback NEVER fires on this Clover rig, even in a passing
   run**: ReadyToBoot arrives at 61.9 s and its 100 ms timer boots the kernel at 62.8 s; there is
   exactly one SetTimer and one `timer fired`. That fallback (added in 8da9f5c) is NOT a working
   safety net here - do not rely on it.
3. **Capture hygiene**: a short com1 cannot distinguish "killed" from "finished". ALWAYS record wall
   time + exit code beside each log and assert the run consumed its budget before concluding a stall
   from a short log. This cost one full false-regression report.

## BATCH G (2026-11-27 evening) - E2 FIXED AND LANDED (`f872765`); E1 STILL BLOCKED, SWITCH STAYS 0

Full write-up: docs/E1_E2_SMP_STATUS.md.  Short form:

* **E2 root cause found and fixed** in master `f872765` (Msr.c only, on top of `11f4e01`).
  The hang was ONE hunk: batch E moved the single `ApicMsrWrite()` call inside the
  `if (Msr == 0x830)` ICR branch, so TPR/EOI/SVR/LVT/timer/self-IPI writes still trapped but
  were never forwarded to the real LAPIC.  With x2APIC enabled the guest's first EOI is lost,
  it stops taking interrupts, the timer-driven CPU-up timeout can never fire and the boot
  stops dead at "Booting SMP configuration:".  The fix keeps the
  state-CAS -> MemoryFence -> ICR write -> INIT kick order and adds an `else` branch that
  forwards every non-ICR x2APIC MSR.  A/B on the OVMF rig (x2APIC forced so the path is
  reachable): buggy = stalled at `Booting SMP configuration:` with 41.6 s of silence;
  fixed = `CPU1 failed to report alive state` at 17.6 s then `/init`.
* **The batch-E E1 diagnosis was wrong**: the "AP deadlocks in cpuhp_ap_sync_alive with IF=0"
  hang was E2's dropped EOI writes, not the guest.  Do not re-open the guest-side theory without
  checking EOI forwarding first.
* **E1 cannot be enabled on this tree.**  (a) `b1c11fe` made Linux disable x2APIC on our unknown
  vendor (`x2apic: IRQ remapping doesn't support X2APIC mode`), so it sends INIT-SIPI through the
  untrappable xAPIC MMIO page and the sender-side hook never runs.  (b) Forcing the guest onto
  x2APIC (diagnostic vendor KVMKVMKVM) makes the hook fire (INIT/SIPI vector 0x99) and the AP
  launches through the WIP path, but it triple-faults in the 32-bit trampoline: `CR4 write
  value=0xF0 rip=0x9A02E` then `GUEST TRIPLE FAULT rip=0x9A036 cr4=0x20F0`, followed by
  `VM-entry failed; previous exit reason 28, this one 2`, and the platform reset-loops (3 boots
  per run, KAT 120/120).  The preserved WIP therefore does NOT reach `secondary_startup_64`
  here; batch E's trace came from a build that is not identical to `docs/BATCH_E_WIP_core.patch`.
  Remaining work starts at that CR4/CR3 trampoline step.
* **Verified on both rigs with the switch off** (driver `out\Sse42HvDxe_E2.efi` 174,592 B sha256
  CC69A065AC45751FE1A2C59AC48FBFCBFCAACC0C4B2C94B12C92A8D33C3EAAFC, container `lb_e2.bin` sha256
  5B83210824BC54887ED55C0D860093A59A5F8490D356F61B0754CB49CB78EB23):
  OVMF 87.2 s -> `/init`, 40 KAT, x2APIC OK, S3 ARMED, panic 0, resets 0, VM-entry failures 0,
  "smp: Brought up 1 node, 1 CPU".
  Clover 105.3 s -> `/init`, 40 KAT, one [SELFTEST] entry, check_CR0 0, resets 0, gate 0,
  VM-entry failures 0.
## BATCH E2 FIXED (f872765) - a dropped EOI was killing SMP; E1 still open

**E2 root cause (real bug)**: the E2 state-machine hunk moved the single shared forwarding call
`ApicMsrWrite (Msr, Value)` INSIDE the `if (Msr == 0x830)` ICR branch, so every OTHER x2APIC MSR write
- TPR 0x808, EOI 0x80B, SVR, LVR, LVT*, timer, self-IPI - still caused a WRMSR VM exit
(`MsrBitmapSetup` traps 0x800-0x8FF) but was **never forwarded to the real LAPIC**.
Mechanism: the guest's first EOI is dropped -> the in-service bit is never cleared -> no further
interrupts are delivered -> the timer-driven 10 s CPU-up timeout in `native_cpu_up()` can never
expire -> the boot stops dead at `Booting SMP configuration:` instead of printing `CPU1 failed to
report alive state` and continuing single-CPU. Not the `Present` map, not the CAS, not ordering -
a dropped write.
It looked unreproducible on HEAD because with our own CPUID vendor Linux leaves
`x2apic_available()` false and drives IPIs through the untrappable xAPIC MMIO page, so
`HandleMsrWrite(0x830)` never runs.
A/B proof (x2APIC forced so the path is reachable): buggy 97.4 s wall with a **41.6 s zero-output
stall** after `Booting SMP configuration:`; fixed 99.7 s, `/init`.
**Fix**: keep `state CAS -> MemoryFence -> ApicMsrWrite(ICR) -> INIT kick` and add an `else` that
forwards every non-ICR x2APIC MSR. Commit `f872765` (Msr.c only, +174/-19) also carries the intended
E2 content: rate-bounded IPI logging, 32-bit `ApState`/`ApLastSipiVector` under
`InterlockedCompareExchange32`, `Present` instead of `ApicId == 0`, accurate xAPIC-MMIO note.

## E1 REMAINS OPEN - 2 CPUs do NOT come up, the switch stays 0
Two INDEPENDENT reasons:
1. **The guest no longer uses x2APIC** (`b1c11fe` made Linux call `x2apic_disable()`), so INIT-SIPI
   goes out as an MMIO store to `0xFEE00300` -> straight to the physical LAPIC. With no APIC-access
   virtualization and no EPT, the sender-side hook never runs and `ApState`/`ApicSendInitIpi` have
   nothing driving them.
2. **When x2APIC is forced, the AP dies in the 32-bit trampoline**:
   `SIPI/VM86: CPU1 left VM86 at rip=0x1044 -> protected mode (CR0=0x80050033)`
   `AP1: CR4 access=0 value=0xF0 rip=0x9A02E`
   `*** GUEST TRIPLE FAULT *** rip=0x9A036 ... cr4=0x20F0`   (faulting insn `0F 22 D8` = `mov cr3,eax`)
   `VM-entry failed; previous exit reason 28, this one 2`
   Our triple-fault handler resets the platform, so a run reset-loops (3 boots) and never reaches
   `/init`. Reproduces with the E2 fix too, so it is independent of E2.
   **LEAD: `cr4=0x20F0` has BIT13 (VMXE) visible in the GUEST** - the guest must never see VMXE. That
   is very likely why `mov cr3` misbehaves, and it is the same class as the earlier "attempt to clear
   CR0.PE/PG in vmx mode" finding. Check the AP's CR4 guest/host mask + read shadow on the VM86 exit
   to protected mode (`VmxLeaveVm86RealMode`) and the `mov cr4` emulation.

### TWO CORRECTIONS to Batch E's earlier conclusions
- "The AP deadlocks in `cpuhp_ap_sync_alive()` with IF=0" was an ARTIFACT of E2's dropped EOI writes
  (the BSP had no interrupts, so the timeout never fired).
- The claimed trace into `secondary_startup_64` does NOT reproduce with the preserved
  `docs/BATCH_E_WIP_core.patch`; the AP faults EARLIER, at the trampoline's CR4.PAE/CR3 step.

### Verification on the final binary (switch 0, stock vendor) - BOTH RIGS GREEN
Driver `out/Sse42HvDxe_E2.efi` 174,592 B sha256
CC69A065AC45751FE1A2C59AC48FBFCBFCAACC0C4B2C94B12C92A8D33C3EAAFC; container `lb_e2.bin`;
rebuild byte-identical.
OVMF: 96.6 s wall (budget 200 s, `/init` at guest t=26.65 s), KAT 40/40, x2APIC OK, S3 ARMED,
2 type-9, panic 0, resets 0, VM-entry failures 0, root NMI 0; `Brought up 1 node, 1 CPU` +
`CPU1 failed to report alive state` (E1 acceptance NOT met).
Clover: 117.5 s wall, `/init` at t=26.17 s, KAT 40/40, one [SELFTEST] entry, check_CR0 0, resets 0,
gate 0, VM-entry failures 0, root NMI 0.

### NEW FINDINGS
1. `MsrBitmapSetup()` traps ALL of 0x800-0x8FF, so **every EOI is a VM exit**; losing one such write
   is silent and fatal. Check EOI forwarding FIRST before blaming the guest for an SMP hang.
2. The xAPIC-MMIO blind spot is REACHABLE in practice on this tree (the guest uses it for all IPIs).
3. In this rig the Clover markers `check_CR0`/`resetting`/`gate` are Bochs-log message COUNTS
   (0 = healthy), not values.
4. Detailed E1 status: `docs/E1_E2_SMP_STATUS.md`.

## SCOREBOARD AND PRIORITISED PENDING LIST (from smp-final)

| Requirement | State | Gap |
|---|---|---|
| OVMF works | **PASS** (1 CPU) - 40/40 KAT, x2APIC self-test OK, S3 ARMED, Decompressing -> Run /init, panic 0, resets 0, VM-entry failures 0 | none for 1 CPU |
| Clover works | **PASS** (1 CPU) - 40/40, one [SELFTEST] entry, check_CR0 0, resets 0, gate 0, /init | S3 (architecturally blocked) + SMP |
| SMP | **FAIL** - OVMF sees 2 CPUs/2 type-9 but brings up 1; Clover reports `detected 1 logical CPU(s)` and builds a 1-entry MADT | P0 + a Clover-specific AP start |
| S3 | **PARTIAL** - OVMF armed but NOT re-verified end-to-end at HEAD (test trigger off); Clover REFUSED by design | re-run the cycle; decide Clover S3 scope |

### P0 - SMP on OVMF (the only blocker for "SMP must work")
1. **Let the guest reach the x2APIC MSRs.** Today `b1c11fe` makes Linux print `x2apic: IRQ
   remapping doesn't support X2APIC mode` and drive the ICR through `0xFEE00300` (untrappable here),
   so the sender-side SIPI state machine never runs. FIX: make the platform honestly x2APIC-only -
   report `ARCH_CAP_XAPIC_DISABLE` in `IA32_ARCH_CAPABILITIES`, `LEGACY_XAPIC_DISABLED` in
   `IA32_XAPIC_DISABLE_STATUS`, and pre-set `APIC_BASE.x2APIC` in the per-CPU shadow at VMXON. Linux
   then keeps x2APIC ("Cannot disable locked x2apic"), which also matches our type-9-only MADT.
   ACCEPTANCE: `IPI: ICR=... mode=6 (SIPI)` lines reappear and the guest still boots to `/init`.
2. **Fix the AP trampoline fault.** With x2APIC forced, the AP launches through VM86 but dies at the
   protected-mode trampoline: `CR4 write value=0xF0 rip=0x9A02E` -> `GUEST TRIPLE FAULT rip=0x9A036
   cr4=0x20F0` -> `VM-entry failed; previous exit reason 28` -> a platform reset loop. WORK: log
   `VMCS_RO_INSTR_ERROR` on that path; dump CR0/CR4/EFER/CR3+PDPTEs; re-check the CR4 handler's
   host-owned merge (VMXE/OSXSAVE) and the `SipiVm86Guest` write-back suppression across the
   VM86->protected transition; determine whether the deferred-CR3/LMA commit can run before the first
   `mov cr3` exit. `cr4=0x20F0` has BIT13 (VMXE) visible in the GUEST - the guest must never see it.
   ACCEPTANCE: the AP reaches `secondary_startup_64` and the guest handshake completes (interrupts
   work now that E2 is fixed).
3. **Enable and land E1**: `SSE42HV_SIPI_SENDER_LAUNCH=1`, OVMF `smp: Brought up 2 CPUs`, resets 0,
   VM-entry failures 0, `/init`; then re-verify Clover unaffected.
4. **Contain AP faults**: an AP triple fault currently resets the whole platform. Production should
   log and park the AP, never reset the machine. (Independent robustness fix.)

### P1 - SMP on Clover (currently not even advertised)
5. **Start the AP ourselves**: Clover/SeaBIOS never starts AP1 and MP services reports 1 CPU. Reuse
   the machinery in `S3Resume.c` (park page + INIT-SIPI-SIPI + the VMXON stub below 64 KiB): at
   driver entry, if MP services reports <2 but the platform has 2 CPUs, INIT-SIPI AP1 into the stub,
   run `ApVmxEntry`, mark `Present`, then let the MADT advertise 2. ACCEPTANCE: Clover MADT 2 type-9,
   guest `smp: Brought up 2 CPUs`, `/init`, 0 resets, gate 0.

### P2 - S3
6. **Re-verify the OVMF S3 cycle at HEAD** (`PcdSse42HvTestTriggerS3=TRUE` test build): suspend ->
   resume -> re-arm -> guest continues, 0 resets. The historical pass is `docs/S3_CYCLE_PASS.md`.
7. **S3 with 2 CPUs** (after P0/P1): today `S3 ENTRY: parking 0 AP(s)`; the AP park flag + resume
   re-INIT path has never run with an AP present.
8. **Clover S3 needs a DECISION, not a fix** (E3 is definitive - the PI S3 stack is compiled out and
   the GUID is absent from CLOVERX64.efi): (a) re-scope Clover to "no S3, 1 CPU" (current,
   documented); (b) build a Clover with S3SaveStateDxe/S3Resume2Pei compiled in (firmware change,
   outside this driver); (c) drop Clover S3 from acceptance.

### P3 - tech debt
9. **Land the rest of the batch-E WIP deliberately**: `Sipi.c`/`Vmx.c`/`VmxExit.c` carry the VM86
   `WBINVD`/`INVD`/`MISC_ENABLE` emulation, the deferred-CR3-at-LMA commit, the bounded AP CR trace,
   the triple-fault instruction dump and `VmxResumeFailure()`. They are SAFE with the switch off
   (both rigs boot with them) and any future E1 debugging needs them. Land as a separate
   "diagnostics + VM86 fixes" commit verified on both rigs rather than leaving them only in
   `docs/BATCH_E_WIP_core.patch`.

WORK ORDER: P0.1 -> P0.2 -> P0.3 (+P0.4) -> P1.5 -> P2.6 -> P2.7 -> P2.8 decision -> P3.9.
`docs/E1_E2_SMP_STATUS.md` has the evidence for every item.

## x2APIC VERIFIED WITH THE HONEST VENDOR (ea1ca99); E1 stopping point found

### TASK 1 - x2APIC restored, honestly (commit ea1ca99)
**Which gate rejected it**: NOT `check_x2apic()` (that needs only `boot_cpu_has(X2APIC) &&
apic_is_x2apic_enabled()`, no hook). The rejection is in `try_to_enable_x2apic()`: with
`remap_mode != IRQ_REMAP_X2APIC_MODE` it requires `x86_init.hyper.x2apic_available()`, else
`x2apic_disable()`. **Only the KVM hypervisor driver installs that hook** - so our own honest vendor
string WAS the cause.
**And the BIOS-enabled path alone cannot work**: `x2apic_set_max_apicid(255)` is only called from the
hook path, so the x2APIC driver keeps `max_apic_id=UINT_MAX` and Linux 6.10's `setup_IO_APIC()`
`BUG_ON(mp_irqdomain_create())`s (measured `kernel BUG at arch/x86/kernel/apic/io_apic.c:2393`,
RAX=0xffffffed) because `x86_vector_select` refuses to parent an IO-APIC while `apic_id_valid(32768)`.
**CONCLUSION: Linux 6.10 has NO non-hypervisor x2APIC + IO-APIC configuration.**
**Fix** (at the OS handoff - `ReadyToBoot`, plus idempotent `ExitBootServices`):
- `IA32_APIC_BASE` reports bit 10 set and the lock is REAL (writes clearing x2APIC/APIC-enable are
  ignored; mirrored into the relocated VM-exit image via new `VmxHostSyncScalar()`);
- `IA32_ARCH_CAPABILITIES = ARCH_CAP_XAPIC_DISABLE`, `IA32_XAPIC_DISABLE_STATUS =
  LEGACY_XAPIC_DISABLED`, `CPUID.7.0:EDX[29]` set -> `x2apic_hw_locked()` true ->
  `x2apic_disable()` refuses ("Cannot disable locked x2apic");
- FADT `APIC_PHYSICAL` (bit 19) claimed -> physical x2APIC (ICR dest = physical APIC ID, matching the
  forwarding path);
- the x2APIC-only MADT OMITS the IO-APIC entry (required by the above).
**Evidence (OVMF guest)**: `x2apic: enabled by BIOS, switching to x2apic ops` (t=0.078),
`System requires x2apic physical mode`, `APIC: Switched APIC routing to: physical x2apic` (t=1.25),
`Cannot disable locked x2apic, id: 0` - **vendor remains `Sse42HvDxe`** (no KVMKVMKVM).

### TASK 2 - E1 NOT completed; the AP dies in `verify_cpu`
Sequence measured on HEAD with the kick ON (all E1 WIP REVERTED afterwards):
1. `HandleInit` never launched anything - the sender-side state machine was written by Msr.c but no
   code read `ApState`; `SipiEmulateAndLaunch` had only the SIPI-exit caller. Wired INIT (2->3) in.
2. First AP VM entry failed `basic=33 (InvalidGuestState)`: `VMENTER FAIL: VMCS guest invalid CR0` -
   `SipiSetupVm86Guest` OR'd only `PE|PG` and missed `CR0_FIXED0.NE`. Fixed.
3. Next: activity state HLT (set by HandleInit) with `SS.DPL=3` -> fixed with
   `GUEST_ACTIVITY_STATE=ACTIVE` + VM86 GDTR/IDTR.
4. The AP then executes the real Linux trampoline in VM86 (`cli` virtualized, `WBINVD` skipped) and
   **STOPS IN `verify_cpu` AT `cs=0x9800 rip=0x1054` ON `66 9C` (32-bit PUSHFD)**, then re-injects the
   #GP recursively (error 0xB0D from IVT delivery) until Bochs panics on a prefetch from 0xA0000.
   This VM86 path also needs the EFER.LME deferral (LMA was being derived from the forced real
   `CR0.PG`, so LME + the identity PAE PDPT briefly made the guest IA-32E with a 32-bit table).
**All E1 WIP was REVERTED** because those generic VMX changes hung the BSP at `Booting SMP
configuration` in the shipping build. `SSE42HV_SIPI_SENDER_LAUNCH` stays 0.
**Documented gap**: *the AP reaches the Linux 16-bit trampoline in VM86 and dies in `verify_cpu`'s
32-bit PUSHFD/POPFD; the CR4/CR3/EFER/LMA continuation is designed but not landed.*
NOTE: `66 9C` (PUSHFD) in VM86 is the SAME class as the `66 9D` POPFD sizing defect fixed in Batch A/`10a8bbe`
- check whether the PUSHFD handler has the identical prefix-skip sizing bug before anything else.

### VERIFICATION (same binary, both rigs green)
Driver `out\Sse42HvDxe_RELEASE.efi` 176,032 B sha256
3C9D2DE2F826F57D530F6733C61687057209431B6E637F10FABBC971BD425C52; container `lb_fix.bin`.
OVMF: 94.3 s wall (budget 200 s, harness exit 0), `/init` at guest t=27.08; 40 KAT PASS, x2APIC
self-test OK, S3 ARMED, MADT 2 type-9, Decompressing, panic 0, resets 0, 3rd (13) exception 0,
VM-entry failures 0, triple faults 0, root NMI 0; `Brought up 1 node, 1 CPU` + `CPU1 failed to report
alive state` (expected, switch 0); guest `x2apic: enabled by BIOS` / `physical x2apic`.
Clover: 107.2 s wall, `/init` at t=26.06; 40/40 KAT, one [SELFTEST] entry, check_CR0 0, resetting 0,
3rd (13) exception 0, gate 0, VM-entry failures 0, panic 0. **Clover never reaches ReadyToBoot, so the
x2APIC lock is OVMF-only by construction and Clover keeps its xAPIC path.**

### NEW FINDINGS
- Linux 6.10 cannot run x2APIC without either KVM's hook or dropping the IO-APIC; claiming x2APIC
  honestly therefore implies the x2APIC-only (no IO-APIC) platform.
- Additional AP-path defects (currently reverted/diagnostic-only): the missing
  HandleInit->SipiEmulateAndLaunch link; `CR0_FIXED0.NE` omission in the SIPI VM86 state; the HLT
  activity state on VM86 entry; the unhandled-#GP skip being gated on `GuestVm86Mode` instead of
  `RFLAGS.VM` (caused a measured `rip-sample tag=13 rip=0x1 hits=100000` loop); the EFER.LMA/CR3
  shadow-paging sequencing.

## E1 LANDED (be202c7): the AP runs the trampoline; Linux brings up 2 CPUs

Six commits on top of `ea1ca99` (branch `e1-final`), driver
`out\Sse42HvDxe_RELEASE.efi` 180,192 B sha256 `4150BBC614D6BBA1749C72730D1B99E78D6F1584E6CCCDABFE9ECB43549A5A67`,
container `bochstest\lb_u.bin` sha256 `9742187F724CE6ACC454601175C33DB8FE047283ABDAA90D3F08C96A4FC9E9D2`.
`SSE42HV_SIPI_SENDER_LAUNCH` is **1**.

* OVMF, same binary, twice: `smp: Brought up 1 node, 2 CPUs`, `/init` at guest
  12.2 s / 12.6 s, 40/40 KAT, x2APIC self-test OK, S3 ARMED, MADT 2 type-9,
  panic 0, resets 0, VM-entry failures 0, triple faults 0, root NMI 0,
  `CPU1 failed to report alive state` 0.  Wall 89.3 s / 100.1 s (budget 200 s,
  marker stop, harness exit -1).
* Clover, same binary: `/init`, 40/40 KAT, one `[SELFTEST] entry`, check_CR0 0,
  resets 0, gate 0, VM-entry failures 0.  Wall 116.1 s (budget 200 s).

Root causes of the old stopping point (both now fixed):

1. **CR3-load/store exiting was never requested.**  They are not mandatory here
   (IA32_VMX_PROCBASED_CTLS allows bits 15/16 = 0), and the readback now proves
   the hardware accepted them (bit15/16 = 1).  Without the load exit the AP's
   `mov cr3, trampoline_pgd` at 0x9A036 executed natively in 32-bit PAE, the CPU
   walked the long-mode PML4 as a PDPT and triple-faulted - the "Blocker 2"
   stop in E1_E2_SMP_STATUS.md, previously misread as a VM-entry rejection
   after the CR4 write.
2. **RDMSR 0x802 (x2APIC ID) read as 0.**  `ApicMsrRead()` synthesises 0x802/0x803
   but `ApicIsX2ApicMsr()` did not recognise them, so they took the generic MSR
   path.  Linux's secondary_startup_64 resolves the AP's CPU number from this
   read, so CPU1 adopted CPU0's per-CPU data and stack (and the BSP was
   corrupted: `Attempted to kill init! exitcode=0x4` panics).  After the fix the
   AP runs kernel code and reports alive.

Also fixed: the guest's SIPI ICR write is no longer forwarded to the physical
APIC while the sender-side launch owns the AP (a raw SIPI to a non-root CPU is
not modelled as an exit, so the AP also started natively and raced the launch -
the layout-sensitive `Booting SMP configuration` hang); AP triple faults are
contained (log + park the AP, never reset); the unhandled-#GP skip now covers a
SIPI-launched AP (per-CPU `SipiVm86Guest`, not RFLAGS.VM); VM86 `WBINVD`/`INVD`
and `IA32_MISC_ENABLE` are emulated.

**PUSHFD (`66 9C`) did NOT have the POPFD sizing bug.**  The handler already
sizes from `RawFirst` captured at the instruction start and advances from the
post-prefix RIP; the log shows 66 9C at 0x1054 -> 66 9D at 0x1063 -> 66 9C at
0x1065 -> RDMSR 0x1A0 at 0x10F1 and then the kernel, i.e. both instructions are
consumed whole.  The real recursion was the unhandled-#GP skip missing an AP in
VM86, which is what the `SipiVm86Guest` gate fixes.

Latent hazard, documented not fixed: with the switch OFF a guest SIPI to a
non-root AP is still forwarded, and whether that derails the BSP is
timing-sensitive (two otherwise-unrelated builds hung deterministically; the
same builds minus one VMREAD booted 3/3).  With the switch ON the physical SIPI
is suppressed, so the shipped path does not use it.

Details, defect-to-commit table and the full log excerpts:
`docs/E1_AP_BRINGUP_LANDED.md`.
## *** SMP WORKS - 2 CPUs BROUGHT UP (be202c7) ***
```
[    7.862727] smp: Brought up 1 node, 2 CPUs
[    7.864393] smpboot: Total of 2 processors activated (1599.67 BogoMIPS)
[   12.169366] Run /init as init process
```
`CPU1 failed to report alive state` = 0, panic 0, resets 0, VM-entry failures 0, triple faults 0.

### The `66 9C` hypothesis was WRONG (checked and disproved)
PUSHFD already sizes from `RawFirst` (the same capture `10a8bbe` added for POPFD) and advances
`RIP+1` from the post-prefix RIP. Proof from the AP's own trace: `rip=0x1054` (pushfd) -> `0x1063`
(pop/mov/xor/push) -> `0x1065` (popfd), i.e. both consumed WHOLE; a 2-byte push would have failed
`verify_cpu`'s `cmp ebx,eax`. What WAS real: an AP's unhandled #GP was not covered by the skip
(gated on `GuestVm86Mode`, which only marks BSP thunks) and got re-injected into the IVT - fixed with
a per-CPU `SipiVm86Guest` flag.

### The two real remaining root causes
1. **CR3-load/store exiting was never requested** (`f7d9df6`). Not mandatory on this CPU class, and
   the driver had been relying on a baseline it never asked for. Without it the AP's
   `mov cr3, trampoline_pgd` at 0x9A036 ran natively in 32-bit PAE, the CPU walked the long-mode
   PML4 as a PDPT and TRIPLE-FAULTED - that was the true "Blocker 2", previously misread as a VM-entry
   rejection after the CR4 write. Readback now shows `CR3-load bit15 = 1`.
2. **RDMSR 0x802 (x2APIC ID) read 0** (`5b94630`). `ApicMsrRead()` synthesises 0x802/0x803 but
   `ApicIsX2ApicMsr()` did not recognise them, so `secondary_startup_64` resolved the AP's CPU number
   from a zero read -> CPU1 adopted CPU0's per-CPU data and stack (the source of the
   `Attempted to kill init! exitcode=0x4` panics), then vanished right after its EFER RDMSR.
   **x2APIC ID/VERSION MSRs are a SEPARATE CLASS from the MMIO-mapped ones** - missing them silently
   corrupts SMP bring-up.

### Supporting E1 commits (each verified on both rigs with the switch off)
`0687261` (HandleInit->SipiEmulateAndLaunch, CR0_FIXED0.NE, ACTIVE activity state + GDTR/IDTR,
EFER.LMA/deferred-CR3, the VM86 PG=0 shadow hand-off, SipiVm86Guest resume/#GP, VmxResumeFailure);
`ad16490` (VM86 WBINVD/INVD + MISC_ENABLE, the trampoline's `cli; wbinvd`);
`cbcfcfe` (an AP triple fault is now LOGGED AND PARKED, never resets the platform);
`be202c7` (`SSE42HV_SIPI_SENDER_LAUNCH = 1`).

### Verification (same binary, both rigs)
Driver `out\Sse42HvDxe_RELEASE.efi` **180,192 B sha256
4150BBC614D6BBA1749C72730D1B99E78D6F1584E6CCCDABFE9ECB43549A5A67** (reproducible);
container `lb_u.bin`; `out\Sse42HvDxe_E1.efi` / `bochstest\lb_e1.bin` saved.
OVMF x2: 89.3 s / 100.1 s wall (budget 200 s, marker stop, harness exit 0), `/init` at 12.17 / 12.59 s,
**2 CPUs**, 40/40 KAT, x2APIC OK, S3 ARMED, 2 type-9, panic 0, resets 0, VM-entry 0, triple 0.
Clover x1: 116.1 s wall, `/init`, 40/40 KAT, one [SELFTEST] entry, check_CR0 0, resets 0, gate 0,
VM-entry 0.

### NEW FINDINGS
1. **CR3-load/store exiting is optional on this model** - never assume a capability baseline you did
   not request.
2. **A latent SMP-bringup hang with a raw SIPI to a non-root AP**: with the switch OFF, builds
   differing by a few dozen unrelated bytes flipped between 3/3 `/init` and 2/2 deterministic hangs at
   `Booting SMP configuration` (e.g. one extra VMREAD of RFLAGS in the #UD path). The switch-ON path
   SUPPRESSES the physical SIPI, so shipping does not use that race - but it explains the earlier
   "the WIP hang" attribution. **Do NOT re-forward the SIPI while the switch is 1.**
3. AP triple faults are contained (log + park) - a future AP failure is a documented one-CPU boot, not
   a reset loop.
Details: `docs/E1_AP_BRINGUP_LANDED.md`.

## CLOVER S3 REBUILD: NOT ACHIEVABLE HERE (two of my premises were wrong)

### My GUID was WRONG - correct value:
EFI_S3_SAVE_STATE_PROTOCOL = E857CAF6-C046-45DC-BE3F-EE0765FBA887 (MdePkg\MdePkg.dec:1274).
The one I quoted (E857CAF6-BA64-4C4D-B0F0-0D1F9A5A3A5A) has ZERO occurrences in EVERY binary scanned,
including OVMF. Using it would make even a perfect build look absent.

### CLOVERX64.efi is NOT the Clover firmware volume
It is the rEFIt boot-manager application (1,569,920 B). The firmware (DxeCore + FV) is LZMA-compressed
inside boot7 (450,048 B; old FV blob 242,185 B -> 2.75 MB). So "byte-scan CLOVERX64.efi for the GUID"
CANNOT work by construction - the correct artifact is the decompressed DUETEFIMAINFV64 or a runtime
check. Scans: CLOVERX64.efi 0, boot7 0 (compressed), the decompressed FV 0, the same FV after adding
S3SaveStateDxe 1, the built S3SaveStateDxe.efi 1, the image's Sse42HvDxe.efi (the consumer) 1.

### The build is structurally blocked
Clover 5176 is a 2015 EDK2 platform overlay. It needs the contemporary EDK2 fork
(IntelFrameworkModulePkg, DuetPkg, EdkCompatibilityPkg), its Python-2 BaseTools, and the
x86_64-clover-linux-gnu-gcc cross toolchain. NONE exist in this workspace (clover_master contains
only the ~1,400-file Clover overlay; the only EDK2 trees are 2026 snapshots).
Build attempt: build.py -p Clover\Clover.dsc -a X64 -t CLANGPDB -b RELEASE -> rc=14 in 0.9 s,
error 000E: File/directory not found ... UefiCpuPkg/Library/BaseUefiCpuLib/BaseUefiCpuLib.inf.
So boot7 / CLOVERX64.efi CANNOT be rebuilt here.

### Even with the protocol present, Clover could not RESUME on this rig
1. S3Resume2Pei (the boot-script consumer) is a PEIM; Clover's DUET loader (EfiLdr in boot6/boot7)
   loads DxeCore directly - there is NO PEI phase, so a PEIM is never dispatched.
2. BootScriptExecutorDxe is launched by that PEIM at resume and its DEPEX needs
   gEfiLockBoxProtocolGuid, which Clover does not provide.
3. SmmS3SaveState is inapplicable (Clover has no SMM).
4. Under Bochs/SeaBIOS the S3 wake re-enters the legacy BIOS with no PI boot-script executor.
This is a PLATFORM PORT, not a configuration toggle.

### What WAS produced (useful, reusable)
- Clover source edits in place: Clover.fdf:251 + Clover.dsc:428 S3SaveStateDxe.inf, WITH a required
  PcdLib|MdePkg/Library/DxePcdLib/DxePcdLib.inf override - Clover's global PcdLib is BasePcdLibNull,
  which makes PcdAcpiS3Enable read 0 and S3SaveStateDxe return EFI_UNSUPPORTED WITHOUT installing the
  protocol. Non-obvious trap.
- A standalone S3SaveStateDxe.efi (36,864 B, sha256 8cf1dbb8...) built with the modern EDK2 via a
  small S3MiniPkg + a PcdLib shim. Build trap: CLANGPDB/CLANGDWARF link with the module archive first
  and LTO drops ProcessModuleEntryPointList (a 768-byte stub); -fno-lto produces the real driver.
- tools\clover_s3_boot7.py can decompress the boot7 FV, append a valid FFS driver (GUID/checksums
  verified, FV round-trip verified), re-compress and patch the EFILDR table. boot7 layout: EFILDR image
  table at file 0x1e00, FV blob at 0xd388 (offset 0xb588, length 0x3b209), GenPage page tables from
  0x68000 with LIVE data at 0x67e00 (zeroing that caused a #PF loop in v1). Appending a driver this
  way did not make Clover start it, and v2 hung before DxeCore output.

### Rig result
Private rig (bc_w_clover.txt, clover_w.img -> clover_s3.img). Three runs: v1 202 resets + no COM output
(#PF loop); v2 220.4 s no resets, hang before DxeCore; s3c 22.4 s, Clover boots, KAT 40/40,
"S3: no EFI_S3_SAVE_STATE_PROTOCOL (Not Found)", no /init before the process died. NOT ARMED.
Shared clover_bios.img untouched.

### DECISION NEEDED (mine to state, the user's to make)
(a) re-scope Clover to "no S3, 1 CPU" (current, documented); (b) obtain the 2015 EDK2 fork +
Python-2 BaseTools + the Clover cross toolchain AND port an S3-capable PEI/boot-script executor
(a platform port - likely much larger than everything else in this remediation); (c) drop Clover S3
from acceptance. RECOMMENDATION: (a) or (c). S3 is verified working on OVMF, the rig with the full PI
S3 stack; Clover S3 would require inventing a PEI phase for DUET that the firmware deliberately lacks.

## CLOVER AP SELF-START LANDED AND GATED (58fa276); CLOVER STAYS 1 CPU BY DETECTION

One commit on top of 1a9d86b. Driver out\Sse42HvDxe_RELEASE.efi 186,272 B
sha256 AAB02B8C91BCD36B400FADBF9BCB4D0BC9515E61244C3EC99AB4A6CAA887A2B7;
container bochstest\lb_z.bin sha256 27F140BDEB3BCDD07C4367EE102AE5901A9E07C50C9A8B74A4DF0D7776D6830F.

WHAT LANDED
- DxeMain enumerates the firmware MADT's processors (Sse42HvMadtListProcessors)
  before any rewrite. CPUs EFI_MP_SERVICES does not expose are provisioned in
  the APIC-ID map before the image snapshot, then started after VmxInitialize
  with INIT-SIPI-SIPI. The MADT rewrite moved after the bring-up so only
  virtualized CPUs are advertised.
- S3Resume.c: Sse42HvApSelfStart uses one EfiReservedMemory page per AP in the
  first MiB (the 8-bit SIPI vector reaches vector << 12, so NOT only 64 KiB -
  the old S3 comment was too conservative and Clover has nothing free below
  64 KiB), a 16-bit stub that loads its own GDT + the private VMX-root IDT,
  enables PAE/LME/CR3/CR0 from the BSP, enters long mode and calls ApVmxEntry.
  The AP therefore runs the normal VmxInitializeForCpu -> VMXON -> VMLAUNCH
  path. A stub fault halts that AP via the private IDT (never resets).
- Safety gate: before advertising, ApSelfStartProbeInitWake sends the AP a probe
  INIT and waits for HandleInit on that CPU to bump the new per-CPU
  InitAckCount. Clover/Bochs FAILS this probe: a CPU parked in HLT in VMX
  non-root never processes a pending INIT (8 INIT kicks, 0 INIT exits). The
  driver then removes the CPU from the map/MADT, does NOT lock x2APIC, and the
  boot continues single-CPU exactly as batch D did, with a log line naming the
  reason. This is the deliberate stopping point - see docs/CLOVER_AP_SELFSTART.md for the
  two candidate wake mechanisms that would finish it.
- If a self-started AP is accepted, the x2APIC platform is locked at entry and
  the MADT keeps the IO-APIC as a DISABLED placeholder (address 0) whenever the
  ROM MP table has a usable IO-APIC, so acpi_ioapic=1 and Linux skips the MPS
  fallback (mpparse_get_smp_config) - otherwise the ROM MP table re-adds the
  IO-APIC and setup_IO_APIC BUG_ONs (measured). The MP table cannot be patched
  (ROM shadow, writes inhibited); its entry count is at offset 34.
- Msr.c KickMask is 64-bit: 32-bit "1u << Ap" wrapped for Ap >= 32 (Ap=33 ->
  bit 1) and added an INIT to APIC 0 for every kick.
- VmxExit: per-CPU InitAckCount + a bounded INIT-exit evidence line.

VERIFIED (same binary, both rigs)
- OVMF: 84.2 s wall, exit -1 (killed at marker), budget 240 s, marker stop;
  /init @12.44 s, 2 CPUs, KAT 40/40, x2APIC OK, S3 ARMED, MADT 2 type-9,
  panic 0, resets 0, VM-entry failures 0, triple faults 0.
- Clover: 107.4 s wall, exit -1 (killed at marker), budget 300 s, marker stop;
  /init @27.74 s, 1 CPU, KAT 40/40, one [SELFTEST] entry, check_CR0 0,
  resets 0, gate 0, VM-entry failures 0, triple faults 0, panic 0,
  MADT 1 type-9.
Details: docs/CLOVER_AP_SELFSTART.md. Private rig only (bc_z_*, run_z.ps1,
clover_z.img, OVMF_z.fd, lb_z.bin); PcdSse42HvTestTriggerS3 still FALSE.
## *** S3 WORKS END-TO-END ON CLOVER (legacy FACS wake chain) � commits 21e9aeb, 82af697 ***

Verdict: **`S3INIT: WAKE-OK`** - 117.1 s, 0 resets, 0 triple faults, 0 VM-entry failures.
```
[driver] S3 WAKE: stage 3 (C) entered, wake page 0x83000, vector 0x8F1D0
[driver] VM86 guest: vector 0x8F1D0 -> CS=8F1D base=0x8F1D0 rip=0x0, cr0=0x80000031 ...
[driver] VMLAUNCH -> VM86 guest at CS:IP = 8F1D:0000 (linear 0x8F1D0)
[driver] forward continuation - CR0.PE=1 at rip=0x11E9 (real 0xE0000031, shadow paging 1)
[driver] CR0.PE=0 -> back to VM86 at 8E00:11FD
[driver] forward continuation - CR0.PE=1 at rip=0x1044 (cr0 0x50033 -> real 0x80050033)
[guest ] ACPI: PM: Waking up from system sleep state S3
[guest ] PM: suspend exit
[guest ] S3INIT: WAKE-OK (suspend returned 0x3)
```
The vector the guest was entered at (`0x8F1D0`) is exactly what the OS had published into `FACS+0x0C` (`wake32=0x8F1D0`), and Bochs confirms `cpu reset: S3 resume, waking vector 0x00083000` (our stub).

### The bug that had hidden it
The 64-bit stage loaded the C entry into RAX and then wrote the `'K'` breadcrumb into **AL**, so it called `entry|0x4B` (0x3F07D6A2 -> 0x3F07D64B), landing inside `S3WakeChainSyncCopy` -> #GP/triple fault. Fixed by loading the entry AFTER the byte. Also: all stage breadcrumbs now poll `LSR.THRE` (unpolled bytes were being dropped by the UART).

### Also fixed at handoff
The tree did NOT build: the 32-bit stub stage used `movl S3WakeStubStack(%rip),%esp`, invalid in 32-bit mode. Fixed (the stack is loaded by the 64-bit stage). The previous agent's "it builds" had to be re-established from scratch - a good reminder to verify the handoff claim.

### Commits (both rig-verified)
- `21e9aeb` fix(acpi): re-apply the learned sleep state after the per-CPU context is zeroed - without it the SLP_EN trap never recognised S3 on Clover (OVMF 87.6 s green, Clover 113.0 s green).
- `82af697` feat(s3): legacy FACS wake chain - wake page/stub + stage-3 C + VM86 wake guest + forward continuation + F6 page tables + PCDs.
Tree clean at `82af697`; `PcdSse42HvTestTriggerS3` FALSE.
**Final artifact `out\Sse42HvDxe_RELEASE.efi` 203,296 B sha256
58D57D50EFFB1AD3E49E2D5817E5A2939D274A3BEE67FCC7E95BC5CC0154DB72.**
Digest: `docs\S3_WAKE_CHAIN_RESULT.md`.

### Baseline verification on the final artifact
OVMF: 89.2 s, `/init`, 2 CPUs, 40/40 KAT, x2APIC OK, S3 ARMED (PI), MADT 2 type-9, resets 0,
VM-entry failures 0, triple faults 0.
Clover: 108.5 s, `/init`, 1 CPU, 40/40, MADT 1 type-9, check_CR0 0, resets 0, gate 0,
VM-entry failures 0, panic 0, **S3 ARMED (wake chain)**.
PI S3 cycle re-verified with a test-only trigger build: suspend -> OVMF resume -> boot-script dispatch
-> `S3VmxReArm` -> 1/1 AP parked -> BSP re-launched -> firmware completes resume, 0 resets.
CAVEAT: the 2-CPU variant of the PI cycle hits the PRE-EXISTING AP1 park-stub
`prefetch: EIP [00010000] > CS.limit` Bochs panic (P2.7, untouched code); the 1-CPU build completes.

### N9/R4 - NARROWED, not widened (important)
The wake guest runs on its OWN 32-bit PAE PDPT: the first 2 MiB is user-accessible (IVT/BDA/EBDA + the
OS's real-mode blob/stack), **everything above is supervisor-only** - so guest-supplied real-mode code
**cannot** touch hypervisor memory while running on our tables. Once the OS installs its own CR3 and
runs CPL0 it can map anything (unavoidable without EPT).
R1/R6 materialised mildly: `EfiReservedMemoryType` is NOT preserved in the OS's e820 on this legacy rig,
so the wake page (0x83000) and the OS's realmode blob (0x8F1D0) share the low 1 MiB - they did not
collide, but a production legacy design must carve the wake page out of the OS memory map.
F1 confirmed: the wake BLOCK (never the FACS) is read after the reset.
The 16->64 direct far jump is illegal/invalid here; the 16->32->64 path (proven by the SIPI trampoline)
is required.

### Pre-existing, NOT the chain
With `clover_x_master.img` this binary layout hits a Clover/Linux EFI-runtime fault in
`efi_enter_virtual_mode` (a physical SetVariable pointer, KASLR-load-address dependent). It reproduces
with the wake chain compiled OUT and with the Vmx.c fix alone, and never occurs with
`clover_n_s3_master.img` (byte-identical first 1 MiB) - which was used for all Clover evidence.

## CLOVER 2 CPUs: WAIT_FOR_SIPI park + SIPI launch (2026-11-28, on top of 82af697)

Verdict: **Clover brings up 2 CPUs and still reaches /init**; OVMF unchanged.
Driver `out\Sse42HvDxe_RELEASE.efi` 204,768 B sha256
`9BF688F725C46186FA8392251020D1EA5AE61F142D04AEE9AA824DE91711EC54` (reproducible);
container `bochstest\lb_q.bin` sha256 `7F78378E...`.  Full design + evidence:
`docs\CLOVER_AP_SELFSTART_WAIT_SIPI.md`.

THE ACTUAL FAILURE (measured with an env-gated diagnostic Bochs, BX_INIT_DIAG):
the old probe INIT *did* reach the HLT-parked AP and *did* produce a reason-3
exit.  The AP then #UD'd in `VmxAsmHostEntry`'s XMM spill because the
self-start stub had set only CR4.PAE on the AP: host-state CR4 was 0x2020 (no
OSFXSR/OSXMMEXCPT) and `movdqu %xmm1,0xa0(%r11)` is #UD there.  The private
VMX-root IDT turned that into a silent cli/hlt, the AP sat in VMX root with INIT
masked, and the remaining probe INITs were dropped *as a consequence*.  Real
hardware would do the same, so this was a design defect, not an emulator one.

THE REDESIGN:
- The self-start stub loads CR4 (BSP's | PAE) as well as CR0/CR3, so the AP
  enters VMX in the BSP's environment (OSFXSR/OSXMMEXCPT/PGE).
- The AP is launched straight into the WAIT_FOR_SIPI guest activity state
  (`VmxSetupVmcsGuest`: SelfStarted + raw IA32_VMX_MISC bit 8), so it executes
  no guest instruction and only a SIPI can leave the state.  A part with bit 8=0
  keeps the ACTIVE+HLT park and the INIT kick.
- Handshake: the AP publishes `SelfStartPhase` before VMLAUNCH; the BSP waits
  for it (bounded) and then probes with a real SIPI at the stub vector.  The AP's
  HandleSipi acks (`SipiAckCount`), re-parks in WAIT_FOR_SIPI and clears the
  flag; no ack in 8 bounded attempts -> the CPU is dropped from the MP map and
  the MADT (safety gate unchanged in spirit, now SIPI-based).
- The launch is a SIPI: with the guest on xAPIC (Clover's actual configuration)
  the OS's INIT-SIPI-SIPI reaches the real LAPIC and the first SIPI is the
  reason-4 exit that runs SipiEmulateAndLaunch; with an x2APIC guest the trapped
  ICR write kicks with `ApicSendSipi(ApicId, vector)` instead of the old INIT
  kick, and an INIT aimed only at parked CPUs is withheld (the park already is
  the post-INIT state).  HandleInit keeps WAIT_FOR_SIPI if an INIT does arrive.
- Clover keeps xAPIC + its IO-APIC (the entry-time x2APIC lock was REMOVED for
  this case): locking x2APIC drops the IO-APIC from the MADT and this guest then
  falls back to the LAPIC timer and hangs at "PM: RTC time" in a timer storm
  (measured: 450k exits / 100k WRMSRs, no progress).  xAPIC+IO-APIC boots.

EVIDENCE (guest): `smp: Brought up 1 node, 2 CPUs`, `Total of 2 processors
activated (800.12 BogoMIPS)`, `Run /init` at 15.8-15.9 s guest, MADT 2 type-9,
40/40 KAT, check_CR0 0, resets 0, gate 0, VM-entry failures 0, triple faults 0.
Exit heartbeat during boot: reason 4 = 2 (probe + OS SIPI), reason 3 = 1.
Diag trace: `deliver_SIPI cpu1 vector=84 activity=3 in_vmx_guest=1 ->
VMexit reason=4` then `host-state ... cr4=0x2628` (OSFXSR now set) and
`deliver_SIPI cpu1 vector=8f -> VMexit reason=4` for the OS launch.

RIGS: Clover 100.9 / 101.9 / 102.4 / 121.3 / 122.9 s (budget 200 s, marker stop) - all
2 CPUs + /init; OVMF 81.5 / 81.6 / 82.4 s (budget 130/200 s, marker stop) - 2 CPUs,
40/40, x2APIC OK, S3 ARMED, 2 type-9, resets 0.  PI S3 cycle (test build,
PcdSse42HvTestTriggerS3=TRUE + direct trigger): suspend -> resume -> re-arm
"1/1 AP(s) parked" -> "BSP re-launched" -> OVMF resume PPI, then the
PRE-EXISTING AP1 park-stub prefetch panic (P2.7, untouched code, as documented
for 2-CPU PI cycles before this change).
Private rig only: `run_q.ps1`, `bc_q_clover.txt`/`bc_q_ovmf.txt`,
`clover_q.img`, `OVMF_q.fd`/`flash_q.fd`, `lb_q.bin`/`lb_s3t_q.bin`,
`com1_q_*`/`com2_q_*`/`bochs_q_*`/`run_q_*`, `qdiag\` (diagnostic Bochs
+ the stock binary backup).  The shared `obj-release\bochs.exe` was restored
byte-for-byte (sha `899EC09D...`) and its sources carry no diagnostics.

NEW FINDINGS:
1. A VMX guest's first exit needs its CR4 environment in the host state: the
   trampoline's movdqu XMM spill is #UD without CR4.OSFXSR.
2. Bochs *drops* deliver_INIT at delivery time when INIT is masked (no latch),
   while an INIT delivered in non-root/HLT is latched and wakes the CPU.
3. WAIT_FOR_SIPI is the right park for a self-started AP, and Bochs models its
   SIPI wake correctly (synchronous reason-4 exit).
4. A legacy platform locked to x2APIC without an IO-APIC replacement is not
   bootable for this guest (timer storm at "PM: RTC time").
## *** CLOVER SMP DONE - 2 CPUs BROUGHT UP (commit 8159539) ***

```
[ 7.594] .... node  #0, CPUs:      #1
[ 8.006] smp: Brought up 1 node, 2 CPUs
[ 8.008] smpboot: Total of 2 processors activated (800.12 BogoMIPS)
[15.819] Run /init as init process
```
MADT 2 type-9; heartbeat 4=2 reason-4 exits (probe + OS SIPI), 3=1; 0 VM-entry failures,
0 triple faults, 0 resets, check_CR0 0, gate 0.

### The user's instinct was RIGHT: this was a DESIGN defect, not an emulator one
Neither "masked" nor "never woken". The FIRST probe INIT WAS delivered (latched, woke the AP,
a real reason-3 exit). The AP then **#UD'd at 0x3f083086 = `movdqu %xmm1,0xa0(%r11)`** in
`VmxAsmHostEntry`'s XMM spill, because the self-start stub had set only `CR4.PAE` on the AP
(host CR4 = 0x2020, **no OSFXSR/OSXMMEXCPT**). The #UD went to the private VMX-root IDT -> silent
`cli/hlt` -> the AP sat in VMX root with INIT masked -> the remaining probes were dropped as a
CONSEQUENCE. **Real hardware does exactly the same: `movdqu` with OSFXSR=0 is #UD.**

### The fix
- The stub now loads **CR4** (the BSP's, | PAE) as well as CR0/CR3, so the AP enters VMX in the
  BSP's environment. **A VMX guest's first exit needs its CR4 environment in the VMCS host state.**
- `GUEST_ACTIVITY_STATE = WAIT_FOR_SIPI` when raw `IA32_VMX_MISC` bit 8 allows it, so VMLAUNCH
  suspends the AP and **no guest instruction executes**. **A part with bit 8=0 keeps the old
  ACTIVE+HLT/INIT-kick fallback** - important for real hardware.
- The race handshake is bounded and sleepless: `SelfStartPhase=1` published after
  `VmxInitializeForCpu` and immediately before VMLAUNCH.
- The gate is now `ApSelfStartProbeSipiWake`: it sends a REAL SIPI at the stub vector; the AP's
  `HandleSipi` bumps `SipiAckCount`, re-parks and clears the flag. A pass proves VMXON + VM entry
  + reason-4 exit + handler end to end. No ack in 8 bounded attempts drops the CPU from the MP map
  and the MADT, so we still never advertise a CPU we cannot start.
- The launch is a SIPI (for an x2APIC guest the trapped ICR write kicks with `ApicSendSipi`).

### Per-state transitions
root/unstarted -> INIT resets (stub bring-up); WAIT_FOR_SIPI+probe -> SIPI acks and re-parks;
WAIT_FOR_SIPI (OS) -> SIPI launches, INIT keeps the park; running -> INIT ignored / SIPI no-op.

### New findings
1. A VMX guest's first exit needs its CR4 environment in the VMCS host state (`movdqu` XMM spill
   is #UD without OSFXSR/OSXMMEXCPT).
2. Bochs **drops** `deliver_INIT` at delivery time when INIT is masked (no latch), while an INIT in
   non-root/HLT is latched and wakes the CPU - both visible in one baseline run.
3. WAIT_FOR_SIPI is the correct park for a self-started AP; HLT cannot be woken by INIT once parked.
4. **A legacy platform locked to x2APIC without an IO-APIC replacement is NOT bootable for this
   guest** (LAPIC-timer storm at `PM: RTC time`: 450k exits / 100k WRMSRs, no progress). Clover
   keeps xAPIC + the firmware IO-APIC; the entry-time x2APIC lock was removed for this case.

### Verification (final artifact)
Driver `out\Sse42HvDxe_RELEASE.efi` 204,768 B **sha256
9BF688F725C46186FA8392251020D1EA5AE61F142D04AEE9AA824DE91711EC54** (two clean rebuilds identical);
container `lb_q.bin`; repo clean at `8159539`.
Clover: 2 CPUs, `/init`, 40/40 KAT, MADT 2 type-9, resets 0, VM-entry 0 (five runs).
OVMF: 2 CPUs, `/init`, 40/40, x2APIC OK, S3 ARMED, 2 type-9, resets 0 (three runs).
OVMF S3 test build: the PI cycle works (suspend -> resume -> `1/1 AP parked` -> BSP re-launched ->
OVMF resume PPI) and then hits the **pre-existing** AP1 park-stub prefetch panic (P2.7, untouched).
CAVEAT: two OVMF runs without `/init` were HOST-CONTENTION artifacts of a concurrent Bochs/EDK2
build - the same binary reached `/init` in the quiet runs. Do not run rigs during a build.

## CLOVER x2APIC: THE "TIMER STORM" IS A HUNG GUEST, NOT A FORWARDING DEFECT; KVM-COMPAT PCD GIVES x2APIC + IO-APIC (2026-11-28, branch x2apic-kvm)

Commits efad597 (diagnostics + entry-time lock test PCD) and d22cbc8 (KVM-compat
shim + APERF/MPERF hidden).  Full write-up: `docs\X2APIC_KVM_COMPAT.md`.
Artifact `out\Sse42HvDxe_RELEASE.efi` 207,584 B sha256 38F6FD197CE36698B4F5F33A15B1AD18D1B484A903EF48E9FAAC6547F749B184
(container `bochstest\lb_prod.bin` sha256 652552ACA9B7E3E9EA331040617408D9F429B64D07577E295BDDFC8832FC9244); all three new
PCDs default FALSE.

TASK A - ROOT CAUSE OF THE x2APIC-ONLY "LAPIC TIMER STORM"
- Measured (new PcdSse42HvApicTrace): 226k exits = RDMSR 50% + ext-int 25% + WRMSR 25%, nothing else.
  The hammered MSRs are EOI 0x80B (1 WRMSR per interrupt, from `apic_eoi()`) and the
  APERF/MPERF pair 0xE8/0xE7 (1 RDMSR each per interrupt, from `arch_scale_freq_tick()`).
  LVT timer / initial count / divide config are written 5/5/3 times in the whole run:
  the guest is NOT re-arming a timer.
- The timer interrupt DOES reach the guest: vector 0xEC count == EOI count (42,116),
  TPR gate 0, ISR/IRR sane, EOI ordering correct; the real LAPIC shows
  LVTT=0x200EC (periodic, vector 0xEC), TDCR=3 (div 16), TMICT=0x30B9, ticking at ~1 kHz.
- What is really happening: the guest STOPS at one instruction.  The hottest interrupted
  RIP is one address (0xFFFFFFFFA0554A5B) for 20,332 of 44,181 interrupts, i.e. the guest
  spins there (ACPI/PM init, right after "PM: RTC time") and the healthy 1 kHz tick of a
  hung guest is what produced the historical "450k exits / 100k WRMSRs, no progress".
- Two REAL defects found and fixed: (1) CPUID.06H:ECX[0..1] (APERF/MPERF) was forwarded
  from the host although this driver synthesises those MSRs as 0 and a Wolfdale has none -
  every tick cost 2 extra RDMSR exits; masking it took RDMSR from ~50% of exits to 0.2%
  (commit d22cbc8).  (2) Nothing else: TPR, EOI, SVR, ICR, LVT timer/LINT/error, initial
  count, divide config and the self-IPI are all forwarded or deliberately synthesised, with
  no silent drops.
- Residual, documented not fixed: the x2APIC-only platform still cannot boot this guest
  because without an IO-APIC the LAPIC timer is the only tick source and the guest hangs in
  its ACPI/PM init.  Next step: resolve 0xFFFFFFFFA0554A5B with nokaslr/kallsyms and check
  the cluster-mode IPI path (`ApicMsrRead(0x80D)` synthesises LDR; DFR 0x80E is unhandled).

TASK B - KVM-COMPAT SHIM BEHIND PcdSse42HvKvmCompat (default OFF)
- The exact gate: `arch/x86/kernel/apic/apic.c: try_to_enable_x2apic()` calls
  `x86_init.hyper.x2apic_available()` when remap_mode != IRQ_REMAP_X2APIC_MODE; the only
  driver installing it is KVM (`kvm.c: .init.x2apic_available = kvm_para_available`), and
  `kvm_para_available()` is `kvm_cpuid_base() != 0` - a pure "KVMKVMKVM" signature scan.
  NO KVM feature bit is involved; the shim claims the vendor and still advertises a ZERO
  feature word at 0x40000001, so kvmclock/steal/PV-EOI/async-PF/PV-IPI/TLB/spinlocks cannot
  activate.
- Clover with the PCD ON (run k2, 165.9 s wall, marker stop, budget 270 s): "x2apic enabled",
  "APIC: Switched APIC routing to: physical x2apic", IOAPIC[0] retained, "ACPI: Using IOAPIC
  for interrupt routing", 2 CPUs, /init @15.57 s, 40/40 KAT, x2APIC self-test OK, S3 ARMED,
  MADT 2 type-9, resets 0, gate 0.  No paravirt engaged: kvm-clock 0, "KVM setup" 0,
  steal_time 0, PV EOI 0, async_pf 0, pvclock 0 (the only effect is pv_info.name = "KVM").
- This is the combination the user asked for: the trappable (MSR) APIC AND a booting guest.

VERIFICATION (same committed binary, private xa rigs; wall/exit/budget in run_xa_*.meta.txt)
- OVMF p1: 128.0 s wall, exit -1 (marker stop), 220 s budget; /init @11.8 s, 2 CPUs, 40/40
  KAT, x2APIC self-test OK, S3 ARMED, MADT 2 type-9, "x2apic: enabled by BIOS" /
  "physical x2apic", resets 0, gate 0.
- Clover p1 (PCDs off = production): 181.6 s wall, exit -1 (marker stop), 200 s budget;
  /init @36.4 s, 2 CPUs, 40/40 KAT, x2APIC OK, S3 ARMED, MADT 2 type-9, resets 0, gate 0.
  (Wall times inflated by host contention from a parallel agent's source work.)
## S3 TEST TRIGGER + x2APIC CLUSTER IPIs (commit 79bbac6, 2026-11-29)

Verdict: both Linux-side defects closed; OVMF and Clover green with the
production PCDs; the Clover legacy S3 cycle is proven again (S3INIT: WAKE-OK);
the x2APIC-only platform no longer loses IPIs but still does not reach /init.

Full write-up and rig table: docs/S3_TRIGGER_AND_CLUSTER_IPI.md.
Artifact out/Sse42HvDxe_RELEASE.efi 276,096 B sha256
56D8DC8C630AFBA7C6E08DE651EB9436BF3BBE735756BF4903D3A24ABCD2239E
(container bochstest/lb_rr2.bin D22E46AB..., kernel tail 8A9E1D7B...).

TASK A - WHY THE 40 ms S3 TEST TRIGGER NEVER FIRED
- Not the timer: EDK2 queues TPL_CALLBACK timer notifies per TPL, FIFO, and
  dispatches them only on a TPL unwind.  The harness arms its 100 ms
  kernel-boot timer from its own ReadyToBoot notification and that timer calls
  ExitBootServices.  The driver's ReadyToBoot callback body measures 168 ms on
  the rig (new TSC trace), so arming the 40 ms trigger at its END created it
  after the boot timer was already due and queued: the kernel booted and the
  trigger was lost.  Fix: arm at the START of the same callback
  (S3TestTriggerArm) + trace the callback entry and the TSC deltas.  PI cycle
  proven again: trigger armed -> fired 181 ms later -> S3 ENTRY -> 1/1 AP parked
  -> BSP VMX off -> Bochs "suspend to ram" -> reset / S3 resume -> boot-script
  dispatch -> 1/1 AP parked -> BSP re-launched -> S3BootScriptDone -> PPI
  88C9D306.  0 VM-entry failures / triple faults / platform resets.
- Clover never signals ReadyToBoot (no "ReadyToBoot: callback entered" line),
  so the PCD is documented as an OVMF/PI trigger only; the deterministic legacy
  trigger is the S3 test initrd writing "mem" to /sys/power/state.
- 1-CPU Clover cycle (bc_p_clover1.txt, 134.7 s, marker stop): S3 IO OUT
  0x2401 -> S3 wake block/stub 0x84000 published -> BSP VMX off -> real sleep
  OUT -> Bochs "S3 resume ... waking vector 0x00084000" -> stage 3 C -> VM86
  wake guest -> three CR0.PE transitions -> "Waking up from system sleep state
  S3" / "PM: suspend exit" / "S3INIT: WAKE-OK (suspend returned 0x3)".
- 2-CPU Clover: the BSP half is proven but "S3 entry: 0/1 AP(s) parked" - the
  wake chain never allocates park slots (only S3ResumeInit, the PI path, does),
  so S3PerformArmedSleep skips every AP and the guest cannot bring CPU1 back
  after the wake.  Pre-existing gap in the legacy 2-CPU path; the documented
  WAKE-OK was 1 CPU.

TASK B - x2APIC CLUSTER IPIs
- Spin named: 0xFFFFFFFFA0554A5B with the hot EOI RIP 0xFFFFFFFFA04652BD
  (= native_apic_msr_eoi+0xd wrmsr) gives slide 0x1F400000 ->
  0xffffffff81154A5B = smp_call_function_many_cond+0x1eb (the `pause` of
  csd_lock_wait).  A lost IPI, not a register that reads back wrong.
- Cause: Clover's FADT claims cluster destinations, so Linux runs
  "cluster x2apic" and sends logical ICR destinations.  The driver pushed the
  32-bit destination into the real xAPIC's 8-bit LDR field; Bochs resets the
  real LDR to 0 on every INIT (the OS's INIT-SIPI-SIPI does that to every AP)
  and an x2APIC guest can never restore it (LDR is read-only) - so the logical
  IPI matched no APIC and was dropped.
- Fix: model LDR (derived from the APIC ID) and DFR (0xFFFFFFFF) as read-only
  per-CPU state, decode every ICR destination against it (physical, cluster
  logical, shorthand, broadcast) and re-issue one PHYSICAL xAPIC IPI per
  matching vCPU; unmatched destinations are dropped and counted.  Msr.c's
  INIT/SIPI state machine uses the same decoder.
- x2APIC-only rerun (ForceX2Apic TRUE + ApicTrace TRUE, 260 s budget):
  "cluster x2apic", 2 CPUs, KAT 51/51, 0 resets/faults; icr=404 writes ->
  ipi phys=400 drop=0; the old hang is gone (guest runs to 370 s guest time).
  It still does not reach /init: with the IO-APIC removed Linux falls back to
  the 8259/PIC and the incoming ExtINT interrupts are not delivered to the
  guest, so libata times out on every command (guest ends in mwait_idle).
  PcdSse42HvForceX2ApicPlatform stays FALSE.

RIGS (private; wall / exit / budget beside every log)
- OVMF rr2: 84.1 s, exit -1 marker stop, budget 240 s; /init, 2 CPUs, KAT
  51/51, x2apic enabled by BIOS + physical x2apic, S3 ARMED, 2 type-9, resets
  0, VM-entry failures 0, triple faults 0, panic 0.
- Clover rr2: 115.1 s, exit -1 marker stop, budget 260 s; /init, 2 CPUs, KAT
  51/51, S3 ARMED (wake chain), 2 type-9, check_CR0 0, gate 0, resets 0,
  VM-entry failures 0, panic 0, boot-services repair fired.
- Flakes seen (rerun green, same binary): one documented OVMF reason-1/32
  livelock, and two Clover stalls just before free_initmem with no VM exits at
  all (emulator spinning, guest silent).

## S3 FOLLOW-UPS - PARK SLOTS, MADT CHECKSUM, x2APIC-ONLY PIC (commits 5b7ce31, b635f38, 2026-11-29)

Full write-up: docs/S3_PARK_AND_MADT_FOLLOWUPS.md.  Artifact
out/Sse42HvDxe_RELEASE.efi 277,888 B sha256
727B0ADCDC488BBD0BB816246CB4E3D5D2F063F930B5CE1121184DA2BBBB62FE
(containers lb_fin1.bin EDA332DF..., lb_s3fin1.bin 50238D99..., kernel tail
8A9E1D7B...).  Both rigs green, 1-CPU S3 WAKE-OK still proven.

TASK 2 (MADT CHECKSUM) - CLOSED
- AcpiChecksum() included the STALE checksum byte in the sum, so every rebuilt
  MADT summed to -old_checksum.  It was never x2APIC-only-specific: the green
  Clover baseline printed "Incorrect checksum in table [APIC] - 0xE7, should
  be 0x32" all along.  The XSDT/RSDT repoint had the same bug.
- Fix: exclude header offset 9 from the sum; FADT flag patch uses the same
  helper; every mutation logs "ACPI checksum: <table> len=... stored=.. sum=0x00".
  Measured on the entry-time rewrite (Clover locked and unlocked) and the
  ReadyToBoot rewrite (OVMF); the guest warning is gone everywhere.

TASK 1 (CLOVER 2-CPU S3 PARK) - PARK HALF CLOSED, GUEST RESUME STILL BLOCKED
- S3BuildParkSlots() is now shared by the PI and wake-chain arming paths; the
  park page is allocated below 1 MiB (SIPI vector<<12 reaches the first MiB;
  Clover has nothing free below 64 KiB).  Measured: "S3 park: page 0x82000,
  1 AP slot(s)", "S3 ENTRY: parking 1 AP(s)" -> "S3 entry: 1/1 AP(s) parked".
- The park stub now rebuilds the whole VMX environment from the cold reset
  (FEATURE_CONTROL lock, CR4 PAE|VMXE|SSE, CR3=host PML4, EFER.LME, CR0 PG|PE,
  then VMXON/VMLAUNCH in 16-bit compat mode), because the S3 resume resets
  every CPU.
- S3ReArmApsForOs() (shared with the PI wake path) rebuilds the cold-boot
  launch state (stale ApState==3 made the OS's SIPI a no-op), SIPIs each AP to
  its park slot and waits for the flag: "S3 WAKE: 1/1 AP(s) parked under the
  hypervisor".
- The 2-CPU guest resume still does not reach WAKE-OK, and the park state is
  NOT the blocker: with the AP parked (this build) and never parked (79bbac6)
  the BSP stops after the lapic_resume APIC_BASE write, no INIT/SIPI exit is
  ever seen on CPU1 (the OS never reaches do_boot_cpu), the BSP idles in
  mwait, and the console never resumes.  1-CPU on the same driver/container:
  S3INIT: WAKE-OK (suspend returned 3).  Next step is a debugger walk of the
  cpuhp/1 / do_boot_cpu state on the BSP after that APIC_BASE write.

TASK 3 (x2APIC-ONLY PIC/ExtINT) - SCOPED, DOCUMENTED, PCD STAYS FALSE
- Not a LINT0/ExtINT delivery problem in this rig: the 8259 INT is wired to
  the BSP INTR pin in Bochs, arrives as an ordinary external-interrupt exit and
  is already injected.  Guest 8259 writes (0x20/0x21/0xA0/0xA1) are passthrough.
- Real blocker: the disabled IO-APIC placeholder (needed to keep the ROM MP
  table's real IO-APIC from BUG_ONing setup_IO_APIC) leaves acpi_ioapic=1, so
  Linux never does request_irq(2, "cascade"); IRQ2 stays masked in the master
  8259 and every slave IRQ (8-15, incl. IDE 14/15) is blocked.  Master-PIC
  IRQs work, which is why the console lives and only the disk times out.
- Options: (1) ship as-is [chosen], (2) neutralise the MP table and drop the
  placeholder so acpi_ioapic=0, (3) a hypervisor 8259 cascade/ICW shim,
  (4) keep the IO-APIC via the KVM-compat hook (already the booting answer).
  Option 2 is the smallest correct one if this platform must ever boot; doing
  it now touches firmware tables + interrupt topology for a default-FALSE PCD.

RIGS (private; wall / exit / budget beside every log)
- OVMF fin1: 91.2 s, exit -1 marker stop, 240 s budget; /init, 2 CPUs, KAT
  51/51, x2apic enabled by BIOS + physical x2apic, S3 ARMED, MADT 2 type-9,
  checksum sums 0x00, resets 0, VM-entry failures 0, panic 0.
- Clover fin1: 110.1 s, exit -1 marker stop, 260 s; /init, 2 CPUs, KAT 51/51,
  S3 ARMED (wake chain), MADT 2 type-9, sums 0x00, check_CR0 0, gate 0,
  resets 0, panic 0, boot-services repair fired.
- Clover 1 CPU S3 fin1: 127.4 s, exit -1 marker stop, 240 s; S3INIT: WAKE-OK
  (suspend returned 3), KAT 51/51, S3 ARMED, resets 0, gate 0.
- Clover 2 CPU S3 fin1: park proven (1/1 at entry, 1/1 after the wake), guest
  resume stalls (no WAKE-OK) - documented above.
- Clover x2APIC-only x2fin: 260.4 s, exit -1 budget exhausted; 2 CPUs, KAT
  51/51, cluster x2apic, MADT sums 0x00, no /init (ATA/PIC, task 3).
## S3 PARK MACHINERY REPAIRED; 2-CPU RESUME STILL BLOCKED AT THE AP ONLINE WAIT (commit 58f87c3, 2026-11-29)

Full write-up: docs/S3_PARK_AND_MADT_FOLLOWUPS.md section "Round 2".  Artifact
out/Sse42HvDxe_RELEASE.efi 278,656 B sha256
EA5AAB5D41A5E8729AA31151E98A631527CC342F97A8CAB01F869408D39DB5C4
(containers lb_apfix4.bin 93BE51E2..., lb_apfix4_prod.bin EE217682...).  Tree
clean at 58f87c3, edkenv synced, both production rigs and the 1-CPU S3 cycle
green.

WHAT WAS ACTUALLY WRONG (all measured: five defects, one behavioural)
- The park stub never executed its own code: PARK_SLOT_* put the parameter block
  at 0x40 while the template was 87 B, so the pointer patches landed inside the
  instruction stream.  Slot is now 512 B, code 0x00-0xFF, params 0x100+, all
  pinned by ". = S3ParkStubTemplate + N" (the build fails if the stub grows);
  the build logs "stub 398 B (slot 512 B, code<0x100, params 0x100, flag 0x110,
  guest 0x120)".
- SlotCr4 stripped CR4.VMXE (VMXON #GP at CR4=0x620) -> kept.
- The stub ran VMXON/VMPTRLD/VMLAUNCH in 16-bit compatibility mode; Bochs
  rejects every VMX instruction in long-compat mode with #UD (it triple-faulted
  and RESET THE MACHINE 37 us after the park SIPI) -> lgdt + a 32-bit far jump
  into a 64-bit code segment first.
- IA32_FEATURE_CONTROL was written unconditionally; Bochs keeps it locked across
  a software reset, so the write was a #GP loop -> conditional on the lock bit.
- The park VMCS guest CR4 had VMXE cleared (fixed-1 in CR4_FIXED0) ->
  "VMENTER FAIL: VMCS guest invalid CR4"; the guest CR4 keeps VMXE and only
  CR4_READ_SHADOW hides it.
- BEHAVIOURAL: the park left the AP in the HLT activity state, so the OS's
  post-resume SIPI produced no VM exit; the OS's INIT reset CPU1 ("cpu software
  reset") and the SIPI started it NATIVELY -> real POPCNT in __bitmap_weight
  -> #UD -> "Attempted to kill the idle task" panic.  The park now enters in
  WAIT_FOR_SIPI (IA32_VMX_MISC bit 8), like the cold-boot self-start, with the
  stub publishing the flag and ONE re-arm SIPI; the OS's SIPI now produces the
  reason-4 exit -> "CPU1: SIPI real-mode emulation at phys 0x8F000" -> CPU1
  boots the kernel UNDER the hypervisor (POPCNT emulated, no panic).

WHERE IT STOPS NOW (symbol-resolved)
- BSP: ffffffff81088547 cpuhp_bringup_ap+0x57  call wait_for_completion
  (&per_cpu(cpudata,cpu)->done, per_cpu offset 0x1c620 + 0x40) - the "AP reached
  CPUHP_AP_ONLINE_IDLE" wait, no timeout.  No VM exits on either CPU afterwards.
- CPU1: stops before set_cpu_online() (the call that completes ->done); the only
  blocking candidates between notify_cpu_starting and set_cpu_online are
  check_tsc_sync_target (ffffffff8105dbb0) and calibrate_delay
  (ffffffff81001c80).  Its last logged guest activity is in identify_cpu
  (RDMSR 0x1a0) at Bochs t=14.6719 s, then silence.
- NEXT (refined, from the disassembly): CPU1 is almost certainly spinning in
  check_tsc_sync_target (0xffffffff8105dc3b..46: "lock incl start_count" then a
  pause loop until start_count == 2, no timeout).  That function first does
  smp_call_function_single(bsp, check_tsc_sync_source, wait=0) at
  0xffffffff8105dc1d; check_tsc_sync_source, which must run on the BSP, is what
  increments start_count 1 -> 2 (0xffffffff8105d789).  So the deadlock is: BSP
  blocked in wait_for_completion(cpudata->done) + AP blocked in the start_count
  spin because the call-function IPI (vector 0xfb) was never delivered/executed
  on the BSP - which also explains the total absence of VM exits afterwards (the
  AP's spin is pause-based and PAUSE exiting does not exist on this CPU model).
  Confirm by (1) logging every external-interrupt exit vector on CPU0 after the
  wake, bounded to ~32 lines - if 0xfb never appears the IPI path is the defect
  (CPU1's LAPIC enable/ID after the reset, the untrapped xAPIC ICR write, our
  injection decision for 0xfb); (2) sampling CPU1 VMCS_GUEST_RIP/RSP from the
  exit path (every 64th exit, 32 lines) - a RIP near 0xffffffff8105dc3b proves
  the TSC-sync spin; (3) a nokaslr debugger run with linear breakpoints on
  check_tsc_sync_source (0xffffffff8105d740) and set_cpu_online
  (0xffffffff81089570), noting that a -debugger session measured ~30x slower
  than a normal run.

RIGS (private; wall / exit / budget beside every log)
- OVMF apfix4: 128.1 s, exit -1 marker stop, 240 s; /init, 2 CPUs, KAT 51/51,
  x2apic enabled by BIOS + physical x2apic, S3 ARMED, MADT 2 type-9 sum 0x00,
  check_CR0 0, gate 0, resets 0.
- Clover apfix4: 154.8 s, exit -1 marker stop, 260 s; /init, 2 CPUs, KAT 51/51,
  S3 ARMED (wake chain), MADT 2 type-9 sum 0x00, check_CR0 0, gate 0, resets 0.
- Clover 1 CPU S3 apfix4_1cpu: 167.9 s, exit -1 marker stop, 260 s; S3INIT:
  WAKE-OK (suspend returned 3), KAT 51/51, check_CR0 0, gate 0, resets 0.
- Clover 2 CPU S3 apfix4: 263.3 s, exit -1 stall window, 320 s; park proven
  (1/1 at entry and after the wake), AP launched through the hypervisor, resume
  blocked at cpuhp_bringup_ap+0x57 (above).

## *** 2-CPU S3 RESUME COMPLETES (38f61bb) - the last known defect is fixed ***

```
[   14.602896] Enabling non-boot CPUs ...
[   14.607456] smpboot: Booting Node 0 Processor 1 APIC 0x1
[   14.709792] CPU1 is up
S3INIT: WAKE-OK (suspend returned 0x0000000000000003)
S3INIT: ALIVE after resume - this process is executing again
```

### Root cause: one ACKed interrupt that was never delivered, masking the timer
NOT a LAPIC-timer defect. On an external-interrupt VM exit the CPU has **already ACKed the vector
from the real LAPIC** (IRR->ISR). When the guest cannot take it at that instant (IF=0 or an
STI/MOV-SS shadow) the driver queues it and arms interrupt-window exiting - **but a halted CPU never
evaluates the window exit**: Bochs `handleWaitForEvent()` re-evaluates LAPIC/NMI/INIT/preemption-timer
events from HLT/MWAIT but NOT `BX_EVENT_VMX_INTERRUPT_WINDOW_EXITING`. So if the guest executes
HLT/MWAIT before the window opens, the vector is never delivered, its EOI never runs, the LAPIC
**ISR bit 0xEC stays set**, `PPR` becomes `0xE0`, and every later timer interrupt (class 0xE) is
refused with no IRR->ISR transition - **no VM exit at all**.
Measured (Bochs `apic0=report`):
```
acknowledge_int() returning vector 0xec        <- ACK, ISR 0xEC set
(no "Wrote 0x0 to EOI" ever)
lapic(0): not delivering int 0xEC because processor priority is 0xE0
... then no VM exits at all
```
After the S3 wake the BSP is exactly in that path: `cpuhp_bp_sync_alive()` -> 1 ms busy-poll ->
`usleep_range_state()` -> schedule -> idle -> MWAIT/HLT.
**A/B proof**: fix compiled out -> COM1 stops at `Booting Node 0 Processor 1 APIC 0x1`; fix active ->
resume completes, and the fixed build's exit histogram shows reason-36 (MWAIT) exits the control
never has.

### The fix (VmxExit.c, +206/-1)
Arm HLT/MWAIT exiting **only while the ACKed-interrupt queue is non-empty** (masked with the
TRUE-controls allowed-1 set) and disarm when it drains; on a HLT/MWAIT exit with a queued vector,
inject it and leave RIP on the halt so the guest re-executes it; if the vector is not deliverable yet
(shadow/IF=0), retire the halt and keep running so the window exit delivers it; `HandleHlt` also
clears stale STI/MOV-SS shadow bits before writing the HLT activity state (a latent "invalid guest
state" this exposed with Linux's `sti; hlt`).

### Verification (four acceptance runs, all green, KAT 67/67)
Clover 2-CPU S3: WAKE-OK + `CPU1 is up` + ALIVE (133.0 s). Clover 1-CPU S3: WAKE-OK + ALIVE (149.2 s).
OVMF 2-CPU production: `/init`, 2 CPUs, `x2apic: enabled by BIOS` + `physical x2apic`, `S3 ARMED`,
MADT 2 type-9 (102.4 s). Clover 2-CPU production: `/init`, 2 CPUs, `S3 ARMED (wake chain)`,
MADT 2 type-9 (136.4 s). Every run: check_CR0 0, gate 0, resets 0, VM-entry failures 0, triple
faults 0, panic 0.
Artifacts from the clean tree at `38f61bb`:
- production `out\Sse42HvDxe_RELEASE.efi` 265,664 B **B68D4C17A81AC36CF6FDF3B3DB9FB7A55E63CEA6C8AD40F40CB934DB0871439A**;
- Linux rig (LinuxDropIoApic=TRUE) 265,664 B **2EDB3E827D5E4E5BBC71FFC7C95A8B0A95C84744A22F53069429B783A2F1093B**.
Previous baselines (`523B9F79�`, `A0EE9FDB�`) were reproduced first. All PCDs unchanged (FALSE);
only the fix + one bounded `HLT/MWAIT: delivered queued vector` diagnostic. Write-up:
`docs\S3_BSP_TIMER_WAKE_FIX.md`.

### NOTE the general lesson
The bug was **ours**: we ACK an interrupt from the LAPIC, then rely on a mechanism
(interrupt-window exiting) that a halted guest can never reach. Any future ACK-then-queue path must
have a wake mechanism that works while the guest is halted.
