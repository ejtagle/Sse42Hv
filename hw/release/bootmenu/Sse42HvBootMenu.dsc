## @file
#  Platform description for the two UEFI applications of the USB boot image:
#  the boot manager (shipped as \EFI\BOOT\BOOTX64.EFI) and the test-only
#  payload the release probe uses to prove that a menu selection really is
#  LoadImage()d and StartImage()d from the enumerated path.
#
#  This is a module-set DSC, not a firmware platform: the applications are
#  built as standalone .efi files and placed on the FAT32 volume by
#  hw/release/mk_bootusb.py.  DUET's own firmware volume comes from the
#  committed Efildr20 (hw/blobs/duet/fv) built from hw/duet/patches.
#
#  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

[Defines]
  PLATFORM_NAME                  = Sse42HvBootUsb
  PLATFORM_GUID                  = 3D9B1C7E-2A54-4F60-9B13-7C4E5A2D8F31
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x00010005
  OUTPUT_DIRECTORY               = Build/Sse42HvBootUsb
  SUPPORTED_ARCHITECTURES        = X64
  BUILD_TARGETS                  = DEBUG|RELEASE
  SKUID_IDENTIFIER               = DEFAULT

[LibraryClasses]
  UefiApplicationEntryPoint|MdePkg/Library/UefiApplicationEntryPoint/UefiApplicationEntryPoint.inf
  UefiBootServicesTableLib|MdePkg/Library/UefiBootServicesTableLib/UefiBootServicesTableLib.inf
  #
  # The [V] enable-virtualization flow cold-resets after the write.
  #
  UefiRuntimeServicesTableLib|MdePkg/Library/UefiRuntimeServicesTableLib/UefiRuntimeServicesTableLib.inf
  BaseLib|MdePkg/Library/BaseLib/BaseLib.inf
  BaseMemoryLib|MdePkg/Library/BaseMemoryLib/BaseMemoryLib.inf
  PrintLib|MdePkg/Library/BasePrintLib/BasePrintLib.inf
  MemoryAllocationLib|MdePkg/Library/UefiMemoryAllocationLib/UefiMemoryAllocationLib.inf
  DevicePathLib|MdePkg/Library/UefiDevicePathLib/UefiDevicePathLib.inf
  IoLib|MdePkg/Library/BaseIoLibIntrinsic/BaseIoLibIntrinsic.inf
  SynchronizationLib|MdePkg/Library/BaseSynchronizationLib/BaseSynchronizationLib.inf
  TimerLib|MdePkg/Library/BaseTimerLibNullTemplate/BaseTimerLibNullTemplate.inf
  PcdLib|MdePkg/Library/BasePcdLibNull/BasePcdLibNull.inf
  DebugLib|MdePkg/Library/BaseDebugLibNull/BaseDebugLibNull.inf
  RegisterFilterLib|MdePkg/Library/RegisterFilterLibNull/RegisterFilterLibNull.inf
  StackCheckLib|MdePkg/Library/StackCheckLibNull/StackCheckLibNull.inf

[Components]
  Sse42Hv/BootMenu/Sse42HvBootMenu.inf
  #
  # Test-only: the release probe copies this to \EFI\grub\grubx64.efi in a
  # throw-away copy of the image to exercise the menu's select -> LoadImage ->
  # StartImage path.  It is never part of the released image.
  #
  Sse42Hv/BootMenu/Sse42HvProbePayload.inf

[BuildOptions]
  #
  # ISA PIN (2026-12-07 ISA audit, docs/ISA_BASELINE.md).  This application
  # runs on the same Wolfdale/Penryn target as the driver - and after the
  # driver's VMLAUNCH it runs as the hypervisor's guest, where AVX/BMI are
  # not emulated.  EDK II's X64 CLANGPDB toolchain passes no -march at all,
  # so pin the AMD64 baseline here the same way Sse42HvDxe.dsc does.
  #
  GCC:*_*_X64_CC_FLAGS     = -march=x86-64 -mtune=generic -mno-avx -mno-avx2 -mno-bmi -mno-bmi2 -mno-sse4.2 -mno-popcnt -mno-movbe -mno-aes -mno-pclmul -mno-fma -mno-f16c -mno-xsave -mno-rdrnd -mno-rdseed
  CLANGPDB:*_*_X64_CC_FLAGS = -march=x86-64 -mtune=generic -mno-avx -mno-avx2 -mno-bmi -mno-bmi2 -mno-sse4.2 -mno-popcnt -mno-movbe -mno-aes -mno-pclmul -mno-fma -mno-f16c -mno-xsave -mno-rdrnd -mno-rdseed
  #
  # The splash picks the largest validated VBE mode up to 1024x768.  To prove
  # the same layout at 800x600 (see hw/release/README.md, "Banner/splash
  # captures"), uncomment the next line, build to a different -OutDir, capture,
  # and then restore this file.  The shipped build uses the default cap.
  #
  # CLANGPDB:*_*_X64_CC_FLAGS = -DSSE42HV_BOOTMENU_MAX_WIDTH=800u -DSSE42HV_BOOTMENU_MAX_HEIGHT=600u
