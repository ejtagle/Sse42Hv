# Clover EFI runtime panic: root cause and fix (commit `34ce8b9`)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Status: **Clover is genuinely green** (2 CPUs, `/init`, 51/51 KAT, S3 ARMED,
0 resets / VM-entry failures / check_CR0 / gate faults); OVMF unchanged.

## Symptom

On Clover only, from `7a00efe` onwards, the guest panics at t≈7 s:

```
efi_enter_virtual_mode -> efi_delete_dummy_variable -> virt_efi_set_variable_nb -> __efi_call
BUG: unable to handle page fault for address: 000000003fd47878   (not-present, supervisor read)
RAX: 000000003fd47860  ...  RIP: 0010:0xfffffffeffc57263
Kernel panic - not syncing: Attempted to kill the idle task!
```

## What `0x3FD47860` actually is

A full EFI memory-map dump from the driver at entry (temporary diagnostic, not
in the final commit) gives:

```
MAP gST=0x3FB5DF18 gBS=0x3FD47860 gRT=0x3FB5DE18 ST.RT=0x3FB5DE18
#26 t=4(BootData) pa=0x3FD3B000 np=0x1  at=0x8
#27 t=3(BootCode) pa=0x3FD3C000 np=0x10 at=0x8   <-- contains 0x3FD47860
#28 t=4(BootData) pa=0x3FD4C000 np=0x1  at=0x8
#29 t=3(BootCode) pa=0x3FD4D000 np=0x3  at=0x8
#20 t=5(RtCode)   pa=0x3F95E000 np=0x100 ...     <-- crash RIP maps here
CRASH-RIP va=0xFFFFFFFEFFC57263 -> pa=0x3FA57263 in #20 (RtCode)
CRASH-PTR pa=0x3FD47860 in #27 (BootCode)
Q 3FD47860: 42 4F 4F 54 53 45 52 56   "BOOTSERV" = EFI_BOOT_SERVICES.Hdr
            0000017800020046          Revision 2.70, HeaderSize 0x78
            0000000092621E5E          CRC32
            000000003FD3C8C0          RaiseTPL      <-- [gBS+0x18] = CR2
            000000003FD3CBD1          RestoreTPL
```

So `0x3FD47860` is **the EFI boot-services table (`gBS`)**, not a runtime
region; it is typed `EfiBootServicesCode`, and the crash instruction is the
firmware runtime code's `call [gBS+0x18]` (`RaiseTPL`).  The runtime call
*target* (`SetVariable` = `0x3FA5A865`) is in a proper `EfiRuntimeServicesCode`
descriptor and is mapped correctly.

## Why the firmware calls a boot service at runtime

The executing code is `AcquireLockOnlyAtBootTime` from `UefiRuntimeLib`
inlined into the variable driver:

```
mov byte [0x3FA5C2D0], 1     ; EBS notification: mEfiAtRuntime = TRUE
cmp byte [0x3FA5C2D0], 0     ; AcquireLockOnlyAtBootTime: if (EfiAtRuntime()) skip
jne  skip
mov  rax, [gBS]              ; 0x3FD47860
mov  rcx, [rcx]              ; Lock->Tpl
call [rax+0x18]              ; gBS->RaiseTPL
```

`mEfiAtRuntime` is set by the **ExitBootServices notification**, which this
firmware never delivers (the driver's own ExitBootServices event never fires on
Clover either).  In addition, DxeCore's `CoreExitBootServices` does
`ZeroMem (gBS, sizeof (EFI_BOOT_SERVICES)); gBS = NULL;`.  So the firmware's
runtime driver reads a table that the firmware has just zeroed.

Linux, after `SetVirtualAddressMap`, frees and **unmaps** boot-services memory
(`efi_free_boot_services -> efi_unmap_pages`); the `gBS` entry read faults
(`CR2 = 0x3FD47878`).  If the page is preserved, the call instead jumps to the
zeroed `RaiseTPL` slot (`RIP = 0`).

## Why 760e57a was green (the defect was masked, not absent)

`760e57a` has no CPUID.80000008H pass-through, so the guest measures
`x86_phys_bits == 0`, `phys_addr_valid()` rejects every address, and Linux
cannot remap its late EFI memmap:

```
[ 6.025] ioremap: invalid physical address 3fff0034
[ 8.426] ioremap: invalid physical address 119a000
[ 8.430] efi: Could not map the memory map!
[ 8.432] efi: Failed to remap late EFI memory map     <-- goto err, runtime disabled
```

The guest then boots with **EFI runtime services switched off** and never calls
`SetVariable`.  `7a00efe` only removed that accidental masking; it is not the
cause and is not reverted.

Guest-side A/B (same container kernel in both):

| run | efi_reserve_boot_services | memblock_free_late | 0x3FD frees | EFI runtime |
|---|---|---|---|---|
| `7a00efe` (panic) | 26 | 12 | 5 | reaches SVAM, then #PF |
| HEAD + fix | 28 | **0** | **0** | completes, `/init` |

## The fix (commit `34ce8b9`)

Both halves are map/typing-layer fixes, gated on `gST->FirmwareVendor ==
"CLOVER"`; OVMF is untouched.

1. **`GetMemoryMap` wrapper (DxeMain.c).** Every `EfiBootServicesCode`/`Data`
   descriptor is returned with `EFI_MEMORY_RUNTIME`.  That is the UEFI contract
   for memory the firmware needs at runtime and exactly what Linux honours: it
   keeps such regions reserved and mapped 1:1 instead of freeing/unmapping them.
   It cannot be done with `gDS->SetMemorySpaceAttributes`: `CoreGetMemoryMap`
   derives the runtime bit from the memory *type* and clears it for boot
   services (`SetEfiMemoryDescriptorType`).  Type, address, map key and
   allocation state are unchanged, so `ExitBootServices`' map-key check is
   unaffected.

2. **Boot-services table repair (VmxExit.c).** A copy of the table is saved into
   the relocated image at entry; the VM-exit path (VMX root, root page tables,
   direct physical write) puts it back the first time the guest's table
   signature is no longer `"BOOTSERV"`, i.e. the instant the firmware has
   zeroed it.  The runtime drivers then find `RaiseTPL`/`RestoreTPL` where they
   expect them, and the table page is mapped because of (1).

No address is special-cased: the wrapper works on descriptor *types* and the
repair uses the `gBS` pointer the driver already has.  The wake page
(`0x83000`, `EfiReservedMemoryType`) and the S3 wake chain are unaffected;
`S3 ARMED` still prints on both rigs.

## Verification (private `run_rm.ps1` rig; wall/exit beside every log)

Final artifact `out\Sse42HvDxe_RELEASE.efi` 274,048 B
sha256 `073A03D1A1CABA4FB2B2CB0B629DB9CE37BFC88DC1FD96A40639A1E7D1A82B30`;
container `bochstest\lb_rm4.bin` sha256
`65A9117C52842757A4EE5F4FD298648A649C763E1B282BE65090E72097F3B5C8`
(kernel tail = same 34,698,240 B kernel as `lb_lv15.bin`, sha256
`8A9E1D7BB6AFBED8F836CAF12EB8BB5B304DD7F83767B8F8E746BE364FA7760B`).

| run | wall / exit | result |
|---|---|---|
| Clover `rm4` | 118.5 s / -1 (marker stop) | 2 CPUs @7.47 s, `/init` @35.8 s, 51/51 KAT, no panic |
| Clover `rm4b` | 111.5 s / -1 (marker stop) | 2 CPUs @7.50 s, `/init` @14.5 s, 51/51 KAT, no panic |
| OVMF `rm4` | 83.3 s / -1 (marker stop) | 2 CPUs @8.18 s, `/init` @12.15 s, 51/51, x2apic enabled by BIOS / physical x2apic, S3 ARMED, 2 type-9 |

`check_CR0`, gate-descriptor, reset, VM-entry-failure and triple-fault markers:
0 in both final logs.  `rm4` (first Clover run) showed one transient 21 s RCU
stall between 13.7 s and 34.7 s; it did **not** reproduce in `rm4b` (same
binary), the pattern of the known host-contention artefacts on this rig.
Pre-fix references on the same rig: HEAD `rm1` panicked at 6.95 s (CR2 =
0x3FD47878), HEAD + map fix only `rm2` panicked at 6.86 s (RIP = 0).

## Caveats / residual

- Clover's runtime services are still not spec-correct: the firmware never sets
  `EfiAtRuntime`, so its runtime drivers still call boot services.  The fix
  keeps those services alive; a runtime call that needs *memory* boot services
  (`AllocatePool`, `GetMemoryMap`) would now enter them with the DXE core's
  memory map terminated and is expected to fail cleanly rather than fault.
- A full Clover S3 cycle remains unobtainable on this rig (the 40 ms
  `PcdSse42HvTestTriggerS3` notify never runs — separate known issue).  The
  wake page placement, FACS caching and `S3 ARMED` are unchanged and were
  re-verified on both rigs.
- The map change keeps ~10.7 MB of boot-services memory reserved by the OS.
- **Windows:** the same defect is firmware-wide, not Linux-specific.  Any OS
  that calls an EFI runtime service after `ExitBootServices` (Windows does for
  boot configuration, firmware update, crash dump) would read the zeroed `gBS`
  and jump to NULL on this firmware.  The fix lives in the firmware's map and
  its boot-services table, so Windows gets the same repair with no
  OS-specific code.
