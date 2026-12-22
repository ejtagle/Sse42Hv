# Plan: emulate CloverEFI's real-mode thunks with VM86 on the BSP

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## The problem this removes

Today the driver cannot arm VMX before the OS takes over on CloverEFI, because
CloverEFI still makes **real-mode BIOS and disk calls** while it is a UEFI
application.  Entering VMX non-root makes those thunks VM-fail (Wolfdale has no
Unrestricted Guest, so a guest with CR0.PE=0 is illegal), which is why the driver
defers VMXON to ExitBootServices.  Every bare-metal regression we have chased
comes from that deferral: if the EBS notification is not dispatched, or something
preempts the arming, the OS boots on bare metal and Windows crashes on the missing
POPCNT/SSE4.2 (Linux survives, which is why it hides the bug).

If the real-mode thunks themselves are virtualised, the deferral disappears and
VMX can be armed at ReadyToBoot on CloverEFI exactly as it already is on OVMF.

## What already exists (do not reinvent)

| piece | where | state |
|---|---|---|
| VM86 guest-state builder | `SipiSetupVm86Guest`, `Sipi.c:5191` | working (AP SIPI path) |
| VM86 privileged-instruction handler | `VmxExit.c:87-407` (`CLI/STI`, `IN/OUT`, `HLT`, `LGDT/LIDT`, `MOV CR0`, `MOV CR4`) | working for the stub |
| leave-VM86 path (`MOV CR0` with PE=1) | `VmxExit.c:302-360` | working |
| CR0 write handler | `HandleCrAccess`, `VmxExit.c:1300-1400` | merges guest CR0, forces PE\|PG in the real state |
| shadow paging (real PG=1, guest sees PG=0, identity CR3) | `VmxExit.c:1336-1384`, `SSE42HV_SHADOW_PAGING=1` | ON |
| identity PML4 | `gVmxHostBlock.Pml4Phys` | in use |

So the mechanism is the AP path generalised to the BSP.  `docs/VM86_INSTEAD_OF_SIPI_INTERPRETER.md`
already says: *"the same mechanism covers any real-mode thunk, which is also what
a firmware-style boot path needs"*.

## The one missing transition

`HandleCrAccess` already sees the guest clear PE.  It currently keeps the real
state at `PE=1|PG=1` and only reports `PE=0` in the read shadow - so the guest's
*next* instruction (the `jmp far 0:xxxx` into the real-mode stub) still executes
in **long mode** and faults.  That is why the thunk cannot work today.

Add, when `NewCr0` clears PE and shadow paging is active:

1. keep real `PE=1`, `PG=1` (CR0_FIXED0), CR3 = identity PML4;
2. clear `EFER.LME` so LMA=0 - **VM86 requires LMA=0**, and PG=1 is legal there;
3. set `RFLAGS.VM=1`;
4. rewrite CS/SS/DS/ES (and FS/GS) as flat 16-bit DPL-3 segments, base 0,
   limit 0xFFFF, 16-bit code/data AR - the same shape `SipiSetupVm86Guest` builds;
5. save the long-mode selectors/EFER so the return path can restore them;
6. resume at the far jump, which now decodes as a real-mode `CS:IP`.

The return needs no new mechanism: the stub sets `PE=1` via `MOV CR0`, which the
existing leave-VM86 handler already catches; extend it to restore `EFER.LME`,
the saved selectors and the read shadow.

## The real work: I/O must be forwarded, not skipped

`VmxExit.c:168-176` currently **discards** VM86 `IN`/`OUT`
(`"no I/O in the stub"`).  That is correct for the SIPI stub and **wrong for
BIOS calls**: the whole point of `INT 10h`/`INT 13h` is to touch VGA and disk
ports.  So:

* replace the skip with a real forward (the same `IoRead`/`IoWrite` path the
  guest I/O handler already uses for normal protected-mode I/O);
* keep the skip only for the SIPI-stub CPU (`gVmxContext[i].SipiVector` set), so
  the AP path does not regress;
* `INT n` should be left to hardware: enable `CR4.VME` (Penryn has it) so the CPU
  walks the V86 IVT itself and virtualises `CLI/STI` via VIF - fewer exits, no
  emulation of the BIOS entry/iret path.

## Design of the switch

Two GUEST_STATE shapes selected per transition, not per run:

* **long mode** (normal UEFI execution) - unchanged;
* **VM86** (inside a thunk) - `LMA=0`, `RFLAGS.VM=1`, flat 16-bit segments,
  `PE=1`, `PG=1` identity.

Track it per CPU in `gVmxContext[]` (`GuestVm86Mode` + the saved long-mode
selectors/EFER).  Gate the whole feature on a PCD
(`PcdSse42HvVm86RealModeThunks`, default off) so the current boot path is
untouched until it is proven.

## Validation gates (in order)

1. **Reach**: a BSP `CR0.PE=0` write traps and the next exit is a VM86 `IN`/`OUT`
   - proves the transition, independent of the BIOS.
2. **Forward**: an `INT 10h` payload sees its documented VGA register write land
   on the real port (log the port+value, compare with the stub's intent).
3. **Return**: the stub's `MOV CR0` with `PE=1` restores long mode and the UEFI
   caller continues; EFER/selectors/read shadow match the pre-thunk snapshot.
4. **Arm early**: with the PCD on, move the arming back to the top of the driver
   entry / first ReadyToBoot (no EBS deferral) and confirm
   `arming VMX` + `VmxLaunchGuestForCpu ENTER` + a nonzero `VM-EXIT` count while
   CloverEFI is still making thunks.
5. **Regression**: OVMF + LifeboatLinux still reaches `/init`, and the AP SIPI
   path still launches (2 CPUs).

## Risk notes

* `EFER.LME` is a VM-entry-controlled field; every transition must keep the
  guest-state consistency checks satisfied (LME=0 with PG=1 is legal, LME=0 with
  LMA=1 is not).
* The BIOS handlers may nest `INT`s; VME handles that, hand-rolled emulation does
  not.  Prefer VME wherever the CPU allows it.
* Segment base/limit rewriting must not leak into the read shadow the UEFI caller
  sees after the thunk returns.
* This does not make Windows' own 16-bit code work - it only covers the firmware's
  thunks, which is the scope that removes the EBS deferral.
