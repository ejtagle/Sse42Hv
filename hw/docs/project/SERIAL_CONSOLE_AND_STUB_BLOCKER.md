# Kernel console: enabled on the firmware side; the kernel still never runs

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## What your suggestion produced

`console=ttyS1,...` would land on COM2; this rig captures COM1, so the line now
is:

```
console=ttyS0,115200n8 console=tty0 ignore_loglevel
earlycon=uart8250,io,0x3f8 earlyprintk=serial,ttyS0,115200
```

More importantly, the reason no guest output had *ever* appeared: OVMF's
`ConOut` had no serial device.  `PciSioSerialDxe` fails on this ISA-only
platform ("Create SIO child serial device - Device Error"), so only GOP was in
`ConOut` and the EFI stub's messages went to a graphics screen that VGA text
dumping cannot see (the dump came back blank).

Added `MdeModulePkg/Universal/SerialDxe/SerialDxe.inf` to the FDF and DSC.
Now:

```
Loading driver at ... SerialDxe.efi
PciSioSerial: Create SIO child serial device - Success
Terminal - Mode 0, Column = 80, Row = 25
```

`ConOut` has a serial terminal, so anything the stub or a kernel prints through
the firmware console now reaches the log.

## What that revealed

With the hypervisor the guest still never reaches kernel code.  Between
`kernel StartImage` and the failure the log is a loop of firmware work:

```
CPUID leaf=0x1 sub=0x1 rip=0x3F0E4005
CPUID leaf=0x0 sub=0x0 rip=0x3F0E4005
RDMSR 0x1B (APIC_BASE) -> 0xFEE00800
... repeated ...
VM-entry failed; previous exit reason 10, this one 2
```

RIP `0x3F0E4005` is OVMF code, not kernel code: the guest is inside firmware
services when it dies.  So there is no kernel output to see - not because the
console is wrong, but because the kernel never starts.

Without the hypervisor (baseline) the stub dies first, in `SetVirtualAddressMap`:

```
ASSERT [ReportStatusCodeRouterRuntimeDxe](358)
```

## Hypotheses ruled out this turn

| hypothesis | test | result |
|---|---|---|
| kernel does not support Wolfdale (no SSE4.2/POPCNT) | searched every run for `#UD on unhandled insn` | none - the kernel never executed an instruction we failed to emulate |
| our OVMF PCDs (memory bins, status-code handler) | restored both | same assert |
| OVMF image protection on the buffer-loaded image | `PcdImageProtectionPolicy|0` | same assert (and `SetUefiImageMemoryAttributes` disappeared, so the PCD did take effect) |
| console only being GOP | added SerialDxe | fixed - but nothing to print yet |

## The fork, unchanged and now well supported

The stub's `SetVirtualAddressMap` fails in this loading configuration, so the
kernel cannot start through it.  Two ways out:

1. **Load the image the way QEMU does**: publish it behind a device path
   (a tiny read-only file protocol over the injected buffer, or fw_cfg like
   `QemuKernelLoaderFs`) and `LoadImage(DevicePath)` instead of a source buffer.
2. **Skip the EFI stub**: boot through the 32-bit boot protocol (`boot_params`,
   protected-mode entry, initrd in the zero page) after our own
   `ExitBootServices`.

Option 2 removes the dependency on firmware behaviour entirely, and it is the
one I would take.  Until the baseline boots, hypervisor runs cannot be
interpreted.

## Side finding worth keeping

`Sse42HvRequestPlatformReset()` (8042 reset on triple fault) works - the machine
rebooted.  But Bochs' warm reboot lands in an OVMF PEI assert
(`PlatformPei MemDetect.c(1348): (MtrrSettings.MtrrDefType & 0x400) == 0`), so a
rebooted rig is not usable for a second observation.  Capture logs from the
first boot.
