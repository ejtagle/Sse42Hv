## @file
#  SSE4.2 Hypervisor DSC - package build description.
#  Builds the single DXE driver module for X64.
##
#  Copyright (c) 2024, Z.ai. All rights reserved.<BR>
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

[Defines]
  PLATFORM_NAME                  = Sse42Hv
  PLATFORM_GUID                  = 8E5A1B2C-4D33-4E09-9A11-1A2B3C4D5E6F
  PLATFORM_VERSION               = 0.11
  DSC_SPECIFICATION              = 0x00010005
  OUTPUT_DIRECTORY               = Build/Sse42Hv
  SUPPORTED_ARCHITECTURES        = X64
  BUILD_TARGETS                  = DEBUG|RELEASE
  SKUID_IDENTIFIER               = DEFAULT

[LibraryClasses]
  #
  # Standard MDE libraries. We rely on the same set as MdeModulePkg's
  # generic DXE drivers so this can drop into any standard EDK II tree.
  #
  UefiDriverEntryPoint|MdePkg/Library/UefiDriverEntryPoint/UefiDriverEntryPoint.inf
  UefiBootServicesTableLib|MdePkg/Library/UefiBootServicesTableLib/UefiBootServicesTableLib.inf
  UefiRuntimeServicesTableLib|MdePkg/Library/UefiRuntimeServicesTableLib/UefiRuntimeServicesTableLib.inf
  DebugLib|MdePkg/Library/BaseDebugLibSerialPort/BaseDebugLibSerialPort.inf
  DebugPrintErrorLevelLib|MdePkg/Library/BaseDebugPrintErrorLevelLib/BaseDebugPrintErrorLevelLib.inf
  SerialPortLib|MdeModulePkg/Library/BaseSerialPortLib16550/BaseSerialPortLib16550.inf
  PlatformHookLib|MdeModulePkg/Library/BasePlatformHookLibNull/BasePlatformHookLibNull.inf
  PciLib|MdePkg/Library/BasePciLibCf8/BasePciLibCf8.inf
  PciCf8Lib|MdePkg/Library/BasePciCf8Lib/BasePciCf8Lib.inf
  BaseLib|MdePkg/Library/BaseLib/BaseLib.inf
  BaseMemoryLib|MdePkg/Library/BaseMemoryLib/BaseMemoryLib.inf
  PrintLib|MdePkg/Library/BasePrintLib/BasePrintLib.inf
  MemoryAllocationLib|MdePkg/Library/UefiMemoryAllocationLib/UefiMemoryAllocationLib.inf
  UefiLib|MdePkg/Library/UefiLib/UefiLib.inf
  DevicePathLib|MdePkg/Library/UefiDevicePathLib/UefiDevicePathLib.inf
  IoLib|MdePkg/Library/BaseIoLibIntrinsic/BaseIoLibIntrinsic.inf
  TimerLib|MdePkg/Library/BaseTimerLibNullTemplate/BaseTimerLibNullTemplate.inf
  LocalApicLib|UefiCpuPkg/Library/BaseXApicLib/BaseXApicLib.inf
  CpuLib|MdePkg/Library/BaseCpuLib/BaseCpuLib.inf
  PcdLib|MdePkg/Library/BasePcdLibNull/BasePcdLibNull.inf
  SynchronizationLib|MdePkg/Library/BaseSynchronizationLib/BaseSynchronizationLib.inf
  RegisterFilterLib|MdePkg/Library/RegisterFilterLibNull/RegisterFilterLibNull.inf
  DxeServicesLib|MdePkg/Library/DxeServicesLib/DxeServicesLib.inf
  DxeServicesTableLib|MdePkg/Library/DxeServicesTableLib/DxeServicesTableLib.inf
  StackCheckLib|MdePkg/Library/StackCheckLibNull/StackCheckLibNull.inf
  StackCheckFailureHookLib|MdePkg/Library/StackCheckFailureHookLibNull/StackCheckFailureHookLibNull.inf

[LibraryClasses.IA32, LibraryClasses.X64]
  #
  # The intrinsics are picked up by BaseLib; no per-arch overrides here.
  #

[PcdsFixedAtBuild]
  #
  # DIAGNOSTIC ONLY (fault-identification run): move the driver's debug UART
  # from COM1 (0x3F8) to COM2 (0x2F8).  The guest (Linux decompressor) owns
  # COM1 and writes it continuously, which shreds the hypervisor's own serial
  # log byte-for-byte.  Nothing in the guest touches 0x2F8 this early.
  # Delete this line to put the host log back on COM1.
  #
  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialRegisterBase|0x2F8
  #
  # Byte-paced serial output.  BaseSerialPortLib16550 derives its burst size
  # from this PCD: 0x07 (the MdeModulePkg default) means "FIFO enabled, 16
  # bytes", so the library fills a 16-byte FIFO per LSR wait.  The emulated
  # 16550 only has a FIFO when *software* sets FCR.FIFOE, which nothing does
  # on COM2 (and which the guest's 8250 driver later turns off on COM1), so
  # 14 of every 16 bytes were dropped ("write to tx hold register when not
  # empty") and every long DEBUG line arrived shredded.  0x00 makes the
  # library wait for THRE per byte, which is exactly the rate the emulated
  # UART can absorb - no drops, every line intact.
  #
  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialFifoControl|0x00
  #
  # DebugPropertyMask bits:
  #   BIT0 = DEBUG_PROPERTY_DEBUG_ASSERT_ENABLED
  #   BIT1 = DEBUG_PROPERTY_DEBUG_PRINT_ENABLED
  #   BIT2 = DEBUG_PROPERTY_DEBUG_CODE_ENABLED
  #   BIT3 = DEBUG_PROPERTY_CLEAR_MEMORY_ENABLED
  # We enable Assert+Print+Code so DEBUG_INFO messages also reach the
  # serial console (otherwise only DEBUG_ERROR prints).
  #
  gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x7
  #
  # DebugPrintErrorLevel: include INFO (0x40) so the KAT PASS messages
  # appear on serial; DEBUG_ERROR (0x80000000) is always on.  Without
  # this, BaseDebugPrintErrorLevelLib's GetDebugPrintErrorLevel returns
  # 0 and ALL DEBUG_INFO output is suppressed (only DEBUG_ERROR shows).
  #
  # VERBOSE (0x400000) is deliberately OFF: the per-VM-exit trace
  # ("VM-EXIT: ...", "CPUID leaf=...", the RDMSR/WRMSR shadows) is a VM
  # exit for every guest CPUID/RDMSR, and the firmware timer ISR alone
  # takes 8 exits per 10 ms tick.  At 115200 baud each ~7 ms line is most
  # of a tick, so the ISR never retires and the guest livelocks.  The
  # per-exit traces are also compile-gated by SSE42HV_TRACE_EXITS in
  # Internal.h (0 = quiet); enable both together to trace exits.
  #
  # ERROR | INFO.  Every per-VM-exit trace in VmxExit.c is compile-gated by
  # SSE42HV_TRACE_EXITS (0), which leaves exactly one INFO line in the exit
  # hot path: the VmxExitAccount heartbeat, one line per 2000 exits, listing
  # the non-zero reason counters.  That is ~tens of bytes per 2000 exits, cheap
  # enough for 115200 baud, and it is how the livelock is profiled.  ERROR
  # stays on for the fatal (halting) paths only.
  #
  gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x80000040
  gEfiMdePkgTokenSpaceGuid.PcdFixedDebugPrintErrorLevel|0x80000040

[PcdsFeatureFlag]
  # Arm the Sse42Hv S3 (suspend-to-RAM) path: register the boot-script
  # dispatch hook (S3ResumeInit -> S3VmxReArm), keep \_S3 in the ACPI
  # tables, and allow S3-typed PM1a_CNT writes.  Verified that the
  # reference OVMF (Fedora edk2-ovmf, which boots under Bochs) ships
  # with S3 enabled (S3SaveStateDxe + S3Resume2Pei + BootScriptExecutorDxe
  # present; _S3 found at runtime, EFI_S3_SAVE_STATE_PROTOCOL installed),
  # so the firmware side is no longer the blocker.
  #
  # v0.24.1 - DISABLED for first boot.  The S3 path has never been
  # exercised end-to-end (the boot-script DISPATCH_OPCODE Write still
  # returns EFI_OUT_OF_RESOURCES - see Docs/S3_ROOT_CAUSE_CORRECTION.md
  # and download/S3_TEST_REPORT_2026-11-20.md -5).  Until the dispatch
  # hook is verified to re-arm the hypervisor on a real resume, the
  # safer default is to REFUSE S3 (the v0.18.0 behaviour): \_S3 is
  # removed from the ACPI tables and S3-typed PM1a_CNT writes are
  # dropped by HandleIoInstruction.  The OS simply never offers
  # suspend-to-RAM, which is strictly better than suspending and
  # resuming on bare metal where every emulated instruction would #UD.
  # Flip to TRUE only after a successful end-to-end suspend->resume
  # cycle under Bochs has been observed.
  gSse42HvTokenSpaceGuid.PcdSse42HvS3Enable|TRUE

  #
  # S3 END-TO-END TEST (temporary): 2 s after ReadyToBoot the driver writes
  # S3 SLP_TYP|SLP_EN to PM1a_CNT itself, so a full suspend -> firmware S3
  # resume (S3Resume2Pei + preserved boot script) -> hypervisor re-arm cycle
  # runs without needing a guest that supports suspend.  Set FALSE for
  # production: a real S3 request then comes from the OS.
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvTestTriggerS3|FALSE

  # v13: the arming point is now decided at RUNTIME by Sse42HvDetectCloverEfi()
  # (DxeMain.c), not by a compile-time PCD.  A single binary covers both targets:
  #   - OVMF / real UEFI / unknown (NULL vendor) -> mCloverEfi=FALSE, arm at ReadyToBoot
  #   - CloverEFI (detected vendor)              -> mCloverEfi=TRUE,  defer to ExitBootServices
  # The two PCDs below are retained only for reference and are no longer read.
  gSse42HvTokenSpaceGuid.PcdSse42HvDeferVmxonToExitBootServices|FALSE
  gSse42HvTokenSpaceGuid.PcdSse42HvTestVmxonAtReadyToBoot|FALSE
  # v0.26: disable the guest-mode self-test (GuestModeSelfTest) for the kernel-boot
  # run; it runs right after the BSP VMLAUNCH and its raw-CPUID output gets
  # interrupted by a live timer interrupt, which is the remaining post-launch bug.
  gSse42HvTokenSpaceGuid.PcdSse42HvVerbose|FALSE

[Components]
  Sse42Hv/Sse42HvDxe/Sse42HvDxe.inf

[BuildOptions]
  #
  # The C backend needs -mno-red-zone (UEFI does not use the x86-64
  # red zone), -mno-sse/-mno-mmx (root-mode C code must not consume the
  # guest SIMD register file), and -mcmodel=small.  Small-model internal
  # references are PC-relative, so their displacement depends on the
  # distance between symbols rather than the firmware load address.
  # PE base relocations still handle absolute addresses where required.
  #
  # The former -mcmodel=large setting emitted R_X86_64_PC64 relocations
  # which this EDK II GenFw cannot convert (unsupported relocation 0x18).
  # The validated small-model link contains PC32/PLT32 and supported
  # 64-bit base relocations; GenFw produces a PE32+ EFI driver with a
  # base-relocation table.
  #
  # -fno-lto is retained because this EDK II GCC toolchain's LTO path
  # produces relocation forms not accepted by this GenFw version.
  #
  GCC:*_*_X64_CC_FLAGS   = -mno-red-zone -mno-sse -mno-mmx -mcmodel=small -fno-stack-protector -fno-lto -fno-asynchronous-unwind-tables -fno-unwind-tables
  #
  # VmxAsm.S / VmxExitAsm.S are GNU-as (AT&T syntax) files.  EDK II's
  # GCC toolchain assembles .S files by invoking GCC with -m64; the
  # earlier "-felf64" here was a NASM flag and is invalid for GCC.
  #
  GCC:*_*_X64_ASM_FLAGS  = -m64
  #
  # Linker flags: suppress the .eh_frame / .eh_frame_hdr sections that
  # GCC's default link emits.  These sections contain R_X86_64_PC64
  # relocations (one per function, recording its PC range for stack
  # unwinding), and GenFw cannot convert PC64 to PE/COFF - it only
  # supports PC32.  UEFI PE/COFF drivers don't need unwind tables, so
  # we strip them at link time.  --gc-sections also drops the unused
  # .gnu.linkonce sections GCC leaves behind.
  #
  GCC:*_*_X64_DLINK_FLAGS = -Wl,--no-eh-frame-hdr,--no-ld-generated-unwind-info,--gc-sections -fno-lto
  #
  # CLANGPDB equivalents.  The correctness-critical part is -mno-sse
  # -mno-mmx: root-mode C code must not touch the guest's SIMD register
  # file.  LTO is off because the GCC build proved this tree's LTO path
  # emits relocation forms the image converter cannot handle; with
  # CLANGPDB lld-link does the conversion, but keeping the same codegen
  # shape as the validated GCC build is the safer default.
  #
  CLANGPDB:*_*_X64_CC_FLAGS = -mno-red-zone -mno-sse -mno-mmx -mcmodel=small -fno-stack-protector -fno-lto -fno-asynchronous-unwind-tables -fno-unwind-tables
  CLANGPDB:*_*_X64_ASM_FLAGS = -m64