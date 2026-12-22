# Decisive baseline: the kernel fails the same way with NO hypervisor

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## What was run

`hv_size = 0` in the container - the loader boots LifeboatLinux's EFI stub with
**no driver loaded at all**:

```
[SELFTEST] container: hv=0x0000000000000000 kernel=0x0000000002124400 initrd=0x0
[SELFTEST] kernel boot scheduled at ReadyToBoot
[SELFTEST] kernel boot deferred to a timer callback
[SELFTEST] ReadyToBoot: booting the injected kernel
[SELFTEST] kernel LoadImage -> 0x0
[SELFTEST] kernel StartImage (does not return if the kernel boots)
ASSERT_EFI_ERROR (Status = Not Found)
ASSERT [ReportStatusCodeRouterRuntimeDxe] ReportStatusCodeRouterRuntimeDxe.c(358)
```

## What it means

The assert is in the status-code router's **virtual-address-change** callback
(`EfiConvertList` / `EfiConvertFunctionPointer` returning `EFI_NOT_FOUND`), fired
by the Linux EFI stub's `SetVirtualAddressMap` call.

It happens with **no hypervisor present**.  Therefore:

* the `VM-entry failed; previous exit reason 10, this one 2` we chased earlier is
  a *different* failure, and the earlier assumption that the stub's
  `SetVirtualAddressMap` was interacting with our VMX arming is **wrong**;
* this rig cannot currently boot any kernel at all, hypervisor or not - so no
  kernel result from this rig means anything until it is fixed.

This is exactly why the baseline was worth running: two days of "the kernel
triple-faults under our hypervisor" were really "the kernel never started here".

## Attempted fix and why it failed

Removing `ReportStatusCodeRouterRuntimeDxe` (debug infrastructure, the source of
the assert) from the FDF/DSC made the firmware non-bootable:

```
Bds Arch Protocol not present!!
ASSERT [DxeCore] DxeMain.c(585)
```

so the router cannot simply be dropped.  It has been restored, and OVMF builds
again.  (Note: `StatusCodeHandler/RuntimeDxe` is still absent from the OVMF build
- removed during an earlier attempt - which is a deviation from stock OVMF.)

## Suspects for the real cause, in order

1. **Deviations from stock OVMF in this build**: `PcdPeiMemoryBinsEnable|FALSE`
   (added for the S3 work), the missing `StatusCodeHandler/RuntimeDxe`,
   `DEBUG_ON_SERIAL_PORT`, and the S3-related PCDs.  Any of these can change the
   memory map that `SetVirtualAddressMap` is validated against.
2. **Image protection**: the log shows `ProtectUefiImageCommon` around the kernel
   image load; OVMF's DXE image protection sets section attributes and may
   interact with the stub's VA conversion.
3. The kernel stub itself (LifeboatLinux is a third-party image).

## Next experiments, cheapest first

1. Rebuild OVMF **as close to stock as possible** (default PCDs, plus the loader)
   and re-run the baseline.  If the kernel boots, bisect which deviation broke
   it - `PcdPeiMemoryBinsEnable` is the first candidate.
2. If stock still fails, try a different kernel image (a distro bzImage via the
   same loader) to separate "our OVMF" from "this image".
3. Only after the baseline boots does a hypervisor comparison mean anything.
