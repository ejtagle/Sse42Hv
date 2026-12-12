## @file
#  SSE4.2 Hypervisor DSC - package build description.
#  Builds the single DXE driver module for X64.
##
#  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.<BR>
#  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com><BR>
#  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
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
  #
  # Bounded 16550 library: a debug print must never be able to hang the
  # hypervisor.  The stock library spins forever on TEMT/THRE and trusts the
  # firmware's line-control/divisor state.  Ours programs the UART itself
  # (8N1, divisor, IER=0, FIFOs enabled+cleared, LSR read), bounds the wait
  # with a TSC deadline plus a spin cap, records the LSR snapshot and timeout
  # count, emits one diagnostic line on the first timeout, and permanently
  # disables output after 8 consecutive timeouts.  Bochs port 0xE9 gets 'T'
  # (first timeout) and 'X' (disabled) so a wedged UART is visible even when
  # the UART cannot carry the diagnostic itself.
  #
  SerialPortLib|Sse42Hv/Sse42HvSerialLib/Sse42HvSerialLib.inf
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
  # DEBUG TRANSPORT (2026-12-02): 0 = the 16550 above (default, works on real
  # hardware), 1 = the guest-physical memory ring drained by a host-side Bochs
  # hook.  Ring mode needs BOTH this and a non-zero PcdSse42HvDebugRingBase;
  # with a zero base the driver keeps using the UART.  Rig builds select the
  # ring; a product image must leave this at 0 - see the DEC for why.
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvDebugTransport|0

  #
  # Preferred physical block for the ring: 0x1000 header page + 0x10000 data
  # (power of two).  This is a HINT, not a requirement: the driver reserves the
  # block itself (this address, then a short candidate list, then anywhere) as
  # EfiReservedMemoryType and announces the real address to the Bochs hook on
  # ports 0x4E0..0x4EC.  0 = let the driver choose immediately.  Only
  # meaningful when PcdSse42HvDebugTransport == 1.
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvDebugRingBase|0

  gSse42HvTokenSpaceGuid.PcdSse42HvDebugRingSize|0x11000

  #
  # EXIT-PATH BENCHMARK (measurement builds only).  Count = 0 disables the
  # storm, and the code is compiled out unless the BuildOptions line at the
  # bottom of this file passes -DSSE42HV_EXIT_BENCH=1, so the shipped image is
  # unaffected.  Mode 0 = register-form PCMPISTRI (ntoskrnl's bytes),
  # mode 1 = memory form (adds the data-operand page walk).
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvExitBenchCount|0

  gSse42HvTokenSpaceGuid.PcdSse42HvExitBenchMode|0
  #
  # Hardware-profile console hold (ms); see the DEC.  Only consulted when
  # PcdSse42HvHwConsole is TRUE.  -Profile hw sets 15000 after a clean boot
  # has been demonstrated (test S3 last).
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvHwConsoleHoldMs|0

  #
  # Panic-path test (FixedAtBuild; 1 forces HandleTripleFault once in a private
  # panic-proof build, 0 in every shipped profile).
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvPanicTest|0
  #
  # FIFO control.  This applied to BaseSerialPortLib16550, which derived its
  # burst size from it: 0x07 meant "FIFO enabled, 16 bytes" and filled a
  # whole FIFO per LSR wait, so on the emulated 16550 (whose FIFO exists only
  # when software sets FCR.FIFOE) most of a burst was dropped.  The bounded
  # library no longer bursts: it waits for THRE|TEMT and writes exactly one
  # byte at a time, so the FIFO can never be more than one byte deep and the
  # PCD value cannot change pacing.  Only BIT5 (FIFO64) is still honoured;
  # the library always enables and clears the FIFOs itself.
  #
  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialFifoControl|0x00
  #
  # DebugPropertyMask bits:
  #   BIT0 = DEBUG_PROPERTY_DEBUG_ASSERT_ENABLED
  #   BIT1 = DEBUG_PROPERTY_DEBUG_PRINT_ENABLED
  #   BIT2 = DEBUG_PROPERTY_DEBUG_CODE_ENABLED
  #   BIT3 = DEBUG_PROPERTY_CLEAR_MEMORY_ENABLED
  #
  # V34 (second audit): BIT0 is DISABLED for the shipped image.  Library
  # ASSERT()s are compiled into a RELEASE CLANGPDB build on this tree
  # (measured: "ASSERT [" is present in Sse42HvDxe_v33prod.efi), and
  # BaseDebugLibSerialPort's DebugAssert ends in CpuDeadLoop().  An ASSERT
  # reached from VmxExitDispatch therefore stops a vCPU - or the BSP - inside
  # VMX root with interrupts disabled and no output the guest can ever report:
  # "a CPU silently disappeared", the exact symptom class this release is
  # chasing.  With BIT0 clear DebugAssert returns immediately.
  #
  # V35 CORRECTION: the v34 value was 0x4, which also clears BIT1
  # (DEBUG_PRINT_ENABLED) - MdePkg's DebugLib.h defines ASSERT=0x01,
  # PRINT=0x02, CODE=0x04 and compiles DEBUG() as
  # "if (DebugPrintEnabled ()) _DEBUGLIB_DEBUG (...)".  0x4 therefore silenced
  # EVERY DEBUG() line in the prod/lin/x2 images: measured on the same rig, the
  # 0x4 build prints nothing on COM2 while the 0x7 build prints 126 KAT lines,
  # so v34's "no AP parked / no triple fault in the Windows arms" was taken on
  # a build that could not print them.  0x6 keeps print + code with ASSERT off;
  # diagnostic builds that WANT assert-and-stop set 0x7 explicitly
  # (tools\build_v34.ps1 -Profile diag does), so the debug value is not lost -
  # it is just not shipping.
  #
  gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x6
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
  #
  # V32/A2: ERROR only.  Verified bit semantics (MdePkg/Include/Library/
  # DebugLib.h): DEBUG_INFO = 0x00000040, DEBUG_WARN = 0x00000002,
  # DEBUG_ERROR = 0x80000000.  The old value 0x80000040 therefore enabled
  # ERROR **and INFO** (not WARN) - which is why DEBUG_WARN lines never
  # appeared and every DEBUG_INFO line in the exit path did.
  #
  # A shipped build must not print from the VM-exit hot path: one ~100
  # character line at 115200 baud with IF=0 costs ~8.7 ms inside VMX root,
  # during which every pending interrupt waits.  The periodic exit heartbeat
  # and the CR3 trace are now behind PcdSse42HvExitStats /
  # PcdSse42HvHotPathTrace (both FALSE), and ERROR-only removes the remaining
  # INFO chatter.  KAT failures are DEBUG_ERROR, so a bad emulator still
  # refuses to launch and says why; the PASS counts are visible in a
  # diagnostic build (PcdDebugPrintErrorLevel 0x80000040 + the two trace
  # PCDs TRUE).
  #
  gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x80000000
  gEfiMdePkgTokenSpaceGuid.PcdFixedDebugPrintErrorLevel|0x80000000
  #
  # TEST-ONLY CPU-gate fault injection: 0 = production.  The build helper
  # patches this in a private DSC copy to force the family, model, IA-32e
  # and NMI-degrade branches; see the DEC and docs/CPU_COMPATIBILITY.md.
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvCpuGateFault|0

[PcdsFeatureFlag]
  # Arm the Sse42Hv S3 (suspend-to-RAM) path: register the boot-script
  # dispatch hook (S3ResumeInit -> S3VmxReArm), keep \_S3 in the ACPI
  # tables, and allow S3-typed PM1a_CNT writes.  Verified that the
  # reference OVMF (Fedora edk2-ovmf, which boots under Bochs) ships
  # with S3 enabled (S3SaveStateDxe + S3Resume2Pei + BootScriptExecutorDxe
  # present; _S3 found at runtime, EFI_S3_SAVE_STATE_PROTOCOL installed),
  # so the firmware side is no longer the blocker.
  #
  # V38A (audit P2-4): the SHIPPED default is FALSE, matching
  # Sse42HvDxe.dec.  This line previously said TRUE, i.e. the shipped image
  # contradicted both the DEC and this file's own "real-hardware S3 is
  # unproven" reasoning: a real Penryn/Wolfdale with IA32_VMX_MISC bit 8 = 0
  # cannot re-launch a parked AP, so a 2-vCPU sleep would resume with the BSP
  # only and the OS would wait forever.  The 1-CPU end-to-end cycle remains
  # available to the rigs through PcdSse42HvS3TestArm (below) and to a
  # dedicated test build through tools\build_v38a.ps1 -Profile s3test.
  # 2026-12-01 - READ docs/S3_REAL_HARDWARE_UNVALIDATED.md BEFORE CHANGING.
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvS3Enable|FALSE

  #
  # Multi-vCPU S3 TEST ARM (separate from PcdSse42HvS3Enable above, which is
  # deliberately NOT repurposed): a platform with more than one vCPU arms S3
  # only when this is TRUE.  FALSE here is the shipped default: a multi-core
  # machine must not sleep into an unvalidated real-hardware resume by
  # accident, so the driver refuses the arm, removes \_S3 and drops the SLP_EN
  # write instead.  Rig builds set this TRUE so the Clover 2-CPU S3 cycle keeps
  # running where we can run it (the V45 fix made that cycle green: "CPU1 is
  # up" + WAKE-OK, docs/V45_S3_WAKE_AP_AND_X2APIC.md §1.6).  Real-hardware
  # multi-vCPU resume is UNVALIDATED either way -
  # docs/S3_REAL_HARDWARE_UNVALIDATED.md (H-2).
  # Never ship a build with this TRUE.
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvS3TestArm|FALSE

  #
  # Release-profile DEBUG transport switch (see the DEC).  TRUE here so the
  # rigs and every ordinary build keep the bounded 16550 writer.  The
  # hardware profile (tools\build_hw.ps1 -Profile hw) rewrites this to FALSE:
  # SerialPortWrite becomes a no-op before any port I/O, while
  # PcdDebugPropertyMask stays 0x6 and every KAT/refusal/POST decision is
  # byte-identical.  Do not "simplify" this by lowering PcdDebugPropertyMask.
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvSerialLog|TRUE

  #
  # Hardware-profile ConOut milestones (see the DEC).  FALSE in every rig
  # profile; only -Profile hw sets it TRUE.  The hold below is a bounded
  # gBS->Stall so the lines can be photographed before the next boot stage
  # redraws the screen.
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvHwConsole|FALSE

  #
  # Hardware-profile panic path (see the DEC).  The screen is ON by default (a
  # dead machine that says where it died is the point); the platform reset is
  # OFF by default (a reboot destroys the evidence).  The test switch is a
  # FixedAtBuild PCD and lives in that section above.
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvPanicScreen|TRUE
  gSse42HvTokenSpaceGuid.PcdSse42HvPanicReset|FALSE

  #
  # Launch point (2026-12-06).  FALSE (default) = defer the BSP launch to the
  # OS loader's ExitBootServices (v57-ebs; allocation-free EBS path, works on
  # firmware whose real-mode thunks do their own protected-mode switch).
  # TRUE = launch at driver entry (experimental; the VM86 HLT no-op fix is in,
  # but the DUET+CSM SeaBIOS INT 13h handler then performs LIDT/LGDT/mov cr0 and
  # the VM86 thunk model treats that as the thunk exit - it does not complete
  # bootmgfw on that firmware).  The EBS wrapper is installed in both modes.
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvLaunchAtEntry|FALSE
  gSse42HvTokenSpaceGuid.PcdSse42HvThunkNestedPm|FALSE
  #
  # Graphics-mode panic screen.  On by default: it is last-resort code and the
  # text screen is still painted first.  The active framebuffer probe is the
  # only part that writes to a base it did not just query, so it stays off.
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvPanicGfx|TRUE
  gSse42HvTokenSpaceGuid.PcdSse42HvPanicGfxProbe|FALSE

  #
  # S3 wake-vector announce ports (0x4FA..0x4FD).  FALSE in the shipped image
  # (v46): those legacy ports are unassigned on real hardware and only the Bochs
  # rig reads the wake vector from them.  The private s3test build flips this
  # TRUE in its own DSC copy; production never touches the ports.
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvS3WakeChainPorts|FALSE

  #
  # RIG ONLY: force the FACS wake-chain resume branch even when the firmware
  # publishes EFI_S3_SAVE_STATE_PROTOCOL.  FALSE everywhere a shipped image is
  # built - the resume mechanism is chosen from the firmware's capabilities.
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvS3ForceWakeChain|FALSE

  #
  # S3 END-TO-END TEST (temporary): 2 s after ReadyToBoot the driver writes
  # S3 SLP_TYP|SLP_EN to PM1a_CNT itself, so a full suspend -> firmware S3
  # resume (S3Resume2Pei + preserved boot script) -> hypervisor re-arm cycle
  # runs without needing a guest that supports suspend.  Set FALSE for
  # production: a real S3 request then comes from the OS.
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvTestTriggerS3|FALSE

  # v0.26: disable the guest-mode self-test (GuestModeSelfTest) for the kernel-boot
  # run; it runs right after the BSP VMLAUNCH and its raw-CPUID output gets
  # interrupted by a live timer interrupt, which is the remaining post-launch bug.
  gSse42HvTokenSpaceGuid.PcdSse42HvVerbose|FALSE

  #
  # KVM compatibility shim: report the KVM vendor signature (and zero KVM
  # feature bits) so a Linux guest takes the hypervisor x2APIC path while
  # keeping its IO-APIC.  FALSE (default) keeps this hypervisor's own vendor
  # and the honest "no x2APIC without IO-APIC replacement" platform.  See
  # docs/X2APIC_KVM_COMPAT.md.
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvKvmCompat|FALSE
  gSse42HvTokenSpaceGuid.PcdSse42HvHideSse41|FALSE

  #
  # Linux-only workaround for the MADT IO-APIC entry in the x2APIC profile
  # (see the DEC).  FALSE (default) keeps the IO-APIC once x2APIC is locked:
  # that is the Windows-correct platform (x2APIC physical + IO-APIC without
  # interrupt remapping is supported by Windows when all APIC IDs are < 255 and
  # FADT.APIC_PHYSICAL is set; the IO-APIC carries the ACPI SCI, IRQ0/8 and
  # legacy SATA).  Linux 6.10 BUG_ONs on that pair, so a build that selects the
  # x2APIC profile (PcdSse42HvForceX2ApicPlatform=TRUE) for Linux must set this
  # as well.  The default xAPIC profile needs no Linux workaround at all - the
  # PCD is inert there - so the Linux verification rigs build with the
  # committed defaults.
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvLinuxDropIoApic|FALSE

  # Diagnostic x2APIC MSR / external-interrupt accounting (storm forensics).
  gSse42HvTokenSpaceGuid.PcdSse42HvApicTrace|FALSE

  #
  # V32/A2: VM-exit path statistics and hot-path trace.  FALSE (default): no
  # periodic serial output from the exit path in a shipped build.  TRUE only
  # for a diagnostic image (pair with PcdDebugPrintErrorLevel 0x80000040).
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvExitStats|FALSE
  gSse42HvTokenSpaceGuid.PcdSse42HvHotPathTrace|FALSE

  #
  # V37: per-exit diagnostics, FALSE in the shipped image (see the DEC).  The
  # diagnostic profiles set these TRUE; the GPR bracket is 25.5 us/exit and the
  # flight recorder + rip sampler + write-back check 9.8 us/exit on the measured
  # emulated-PCMPISTRI exit, and none of it changes guest state.
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvGprBracket|FALSE
  gSse42HvTokenSpaceGuid.PcdSse42HvExitDiag|FALSE

  # TEST ONLY: lock the x2APIC-only platform at driver entry (see the DEC).
  gSse42HvTokenSpaceGuid.PcdSse42HvForceX2ApicPlatform|FALSE

  #
  # VM86 thunk unhandled-#GP policy (v23 V23-3).  FALSE (default): skip the
  # unemulated instruction, log it (bounded) and resume - the v20 behaviour,
  # and the only safe default for Windows, whose CloverEFI boot drives BIOS
  # display/RTC/disk thunks as VM86 guests.  TRUE: halt with a full dump, for
  # bring-up/debugging only.
  #
  gSse42HvTokenSpaceGuid.PcdSse42HvVm86GpHalt|FALSE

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
  # ISA PIN (2026-12-07 ISA audit, docs/ISA_BASELINE.md).  EDK II's X64
  # toolchain definitions pass -target x86_64-pc-windows-msvc/-m64 and NO
  # -march/-mtune (contrast IA32, which pins -march=i586): the effective
  # baseline is whatever the installed compiler defaults to.  Upstream clang
  # defaults to x86-64 today, but the IA32 precedent and the CI-built Linux
  # guest (compiled for x86-64-v3 by a default target, then #UD on BMI2) show
  # that this cannot be left implicit.  Pin the AMD64 baseline explicitly
  # and name every extension the admitted parts lack.
  #
  # x86-64 -- not core2/penryn: the driver's own root-mode code must also run
  # on 65 nm Core 2 (no SSE4.1) and on the admitted NetBurst family (no
  # SSSE3), see README.md section 6.  SSE4.1/SSE4.2/POPCNT/MOVBE/XSAVE/AVX/
  # BMI are guest-visible emulation, never compiler targets.
  #
  # tools/isa_guard.py checks the built PE images against this policy in CI.
  #
  GCC:*_*_X64_CC_FLAGS   = -mno-red-zone -mno-sse -mno-mmx -mcmodel=small -fno-stack-protector -fno-lto -fno-asynchronous-unwind-tables -fno-unwind-tables -march=x86-64 -mtune=generic -mno-avx -mno-avx2 -mno-bmi -mno-bmi2 -mno-sse4.2 -mno-popcnt -mno-movbe -mno-aes -mno-pclmul -mno-fma -mno-f16c -mno-xsave -mno-rdrnd -mno-rdseed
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
  # The ISA pin must stay on this line, for the same duplicate-key reason as
  # the benchmark gate below.  -march=x86-64 is the AMD64 baseline; every
  # -mno-* names an extension the admitted CPUs lack (docs/ISA_BASELINE.md).
  #
  CLANGPDB:*_*_X64_CC_FLAGS = -mno-red-zone -mno-sse -mno-mmx -mcmodel=small -fno-stack-protector -fno-lto -fno-asynchronous-unwind-tables -fno-unwind-tables -DSSE42HV_EXIT_BENCH=0 -march=x86-64 -mtune=generic -mno-avx -mno-avx2 -mno-bmi -mno-bmi2 -mno-sse4.2 -mno-popcnt -mno-movbe -mno-aes -mno-pclmul -mno-fma -mno-f16c -mno-xsave -mno-rdrnd -mno-rdseed
  CLANGPDB:*_*_X64_ASM_FLAGS = -m64
  #
  # EXIT-PATH BENCHMARK GATE (2026-12-02).  0 in the shipped tree: every
  # VmxBench hook (VmxBench.h) compiles to nothing, so the measurement does
  # not exist in a product image.  tools\build_v35.ps1 -Profile bench rewrites
  # this line to 1, which compiles in the PCMPISTRI storm, the per-primitive
  # counters and the CAL marker loops.  Keep this the ONLY place the gate is
  # set, so "is this image instrumented?" is answerable from the build script.
  #
  # V41/P2: the gate lives ON the same CC_FLAGS line as the -mno-sse -mno-mmx
  # pair.  It used to be a SECOND CLANGPDB:*_*_X64_CC_FLAGS line: EDK II
  # appends duplicate keys today, so both survived, but a toolchain or build
  # script that treats the key as a map silently drops the first line - and the
  # first line is the one carrying the correctness flags.  One line, no
  # ambiguity.
