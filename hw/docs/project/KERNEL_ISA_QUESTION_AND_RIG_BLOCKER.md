# "Does the kernel support Wolfdale?" - and what is actually blocking the rig

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## The Wolfdale question

Evidence says no, the CPU is not the problem here:

* Every kernel run was searched for `#UD on unhandled insn` (the driver logs one
  line when the emulator cannot decode an instruction it trapped).  **Zero
  hits** in all of them - the kernel never executed an instruction we failed to
  emulate.
* The CPUID we present adapts to the guest: SSE4.1/SSE4.2/POPCNT are advertised
  and emulated (KAT-tested), while AVX/XSAVE/OSXSAVE/AESNI/PCLMULQDQ/RDRAND are
  hidden, so a kernel built for x86-64-v2 is satisfied and one built for v3 falls
  back instead of executing AVX.
* The image itself carries no x86-64-v2/v3 marker strings; it is a plain
  x86-64 UKI-style binary.

So a Wolfdale (Penryn) guest is a *supported* configuration for this kernel as
far as the code we can observe tells us.  If it were not, the failure signature
would be an unhandled-instruction log followed by a #UD storm, and we see none.

## What is actually blocking: the EFI stub's SetVirtualAddressMap

With **no hypervisor at all** (`hv_size = 0`), the kernel's EFI stub dies before
it runs a single line of kernel code:

```
[SELFTEST] kernel StartImage (does not return if the kernel boots)
ASSERT_EFI_ERROR (Status = Not Found)
ASSERT [ReportStatusCodeRouterRuntimeDxe] ReportStatusCodeRouterRuntimeDxe.c(358)
```

That callback runs on `SetVirtualAddressMap`: one of the firmware's own
`EfiConvertFunctionPointer` / `EfiConvertList` calls reports `EFI_NOT_FOUND`,
i.e. an address it is asked to convert is not in the memory map the stub passed.

Restoring stock OVMF settings did **not** help:

* `PcdPeiMemoryBinsEnable` back to `TRUE`;
* `StatusCodeHandler/RuntimeDxe` restored to the FDF and DSC;
* the status-code router (which we briefly removed, breaking BDS) is present.

Same assert.  So this is an OVMF/Linux-stub interaction in this specific loading
configuration, not our PCDs.

## The one structural difference from the configuration that works in QEMU

In QEMU, OVMF's `QemuKernelLoaderFsDxe` publishes the kernel as a **device path**
and BDS starts it from there.  Our loader calls
`LoadImage (FALSE, gImageHandle, NULL, Buffer, Size, &Handle)` - a **source
buffer**, no device path.  The log shows DxeCore then applies
`ProtectUefiImageCommon` to the image, and the stub's later pointer conversion is
exactly the thing that fails.  That asymmetry is the leading suspect.

## Two ways out, neither small

1. **Load the kernel the way QEMU does**: give the image a device path (a minimal
   read-only file protocol over the injected buffer, or via fw_cfg like
   `QemuKernelLoaderFs`) and `LoadImage(DevicePath)` instead of a source buffer.
   Then the firmware treats it like any other boot image, which is the path that
   is known to work.
2. **Bypass the EFI stub entirely**: enter the kernel through the **32-bit boot
   protocol** (`boot_params`, protected-mode entry, initrd address in the zero
   page).  No `SetVirtualAddressMap`, no stub - but it means writing a small
   boot-protocol loader (page tables off, flat GDT, jump to `startup_32`) and
   calling ExitBootServices ourselves.

Option 1 is closer to "make the rig behave like QEMU"; option 2 is closer to what
a bootloader does and is immune to firmware quirks.

Both need to happen *before* any further hypervisor comparison: until the
baseline boots, a hypervisor run cannot be interpreted.
