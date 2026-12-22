# TinyCore kernel boot under the hypervisor: status

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## What was built (all reusable)

* `tools/tc_iso_container.py` - parses the ISO9660 tree with no external tools,
  extracts `boot/vmlinuz64` + `boot/corepure64.gz`, and packages them with the
  driver into one container: `'SSE4' | hv | kernel | initrd`.
* Bochs injection delivers that container into a buffer the loader app allocates
  at a fixed low address (0x20000000) - a 26 MB payload must not straddle the
  top of RAM.
* `SelfTest.efi` now: parses the container, loads and starts the hypervisor
  driver, publishes the initrd on a `LINUX_EFI_INITRD_MEDIA_GUID` LoadFile2
  instance, sets the kernel command line, and boots the kernel from a
  ReadyToBoot callback (`console=ttyS0,115200n8 earlyprintk=serial`).

## How far it gets

```
[SELFTEST] container: hv=0x24560 kernel=0x726200 initrd=0x1186fee
[SELFTEST] driver LoadImage -> 0x0
[Sse42Hv] VMXON deferred to ExitBootServices ...
[SELFTEST] driver StartImage -> 0x0
[SELFTEST] kernel boot scheduled at ReadyToBoot
[SELFTEST] ReadyToBoot: booting the injected kernel
[SELFTEST] kernel LoadImage -> 0x0            (image at 0x3E339000, 0x76A000 bytes)
InstallProtocolInterface: 09576E91 ... (device path)
InstallProtocolInterface: 4006C0C1 ... (LoadFile2)
[SELFTEST] kernel StartImage (does not return if the kernel boots)
ASSERT_EFI_ERROR (Status = Not Found)
ASSERT [ReportStatusCodeRouterRuntimeDxe] ReportStatusCodeRouterRuntimeDxe.c(358)
```

So: container parsed, driver loaded, kernel PE image loaded at its preferred
base, initrd protocols published, `StartImage` entered the kernel's EFI stub.

## Where it stops

The assert is in the status-code router's **virtual-address-change** callback:

```c
Status = EfiConvertList (0, &mCallbackListHead);
ASSERT_EFI_ERROR (Status);          // Status = EFI_NOT_FOUND
```

That callback runs on `SetVirtualAddressMap`, which the Linux stub calls
**after** `ExitBootServices` - i.e. exactly when our deferred-VMXON callback has
armed the hypervisor and launched the BSP as a guest.  No kernel output appears,
which fits: the stub does EBS -> SetVirtualAddressMap -> (only then) prints.

Two candidate causes, and one experiment separates them:

1. **The hypervisor is implicated.**  Our ExitBootServices callback allocates and
   relocates memory (VmxInitialize, host arena, park slots) while the stub has
   already captured its memory map; the subsequent conversion can then fail.
2. **The OVMF/stub path is broken independent of us.**  OVMF is not normally
   booted this way in Bochs.

**Experiment**: boot the same injected kernel with the hypervisor *present but
never armed* (set `PcdSse42HvDeferVmxonToExitBootServices` semantics aside by
skipping the EBS arming, or simply load the driver without arming).  If it
asserts identically, the fault is in the firmware/stub path and not in Sse42Hv;
if it boots, the arming callback is the trigger.

## Notes for whoever picks this up

* The kernel image itself is fine: PE header, `HdrS` boot protocol, `SizeOfImage`
  0x76A000, and DxeCore loaded it at 0x3E339000 and marked it
  `ProtectUefiImageCommon`.
* `PcdSse42HvTestVmxonAtReadyToBoot` is TRUE in the current DSC, but the log
  shows no `TEST: invoking ...` line, so this build armed only at
  ExitBootServices (the DSC value did not take effect - worth checking before
  the next run).
* Removing `StatusCodeHandlerRuntimeDxe` from the FDF did **not** change the
  assert (the router converts its own list regardless).
