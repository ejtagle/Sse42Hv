/** @file
  Guest linear-address translation primitives.

  This module deliberately separates the architectural page-table walk from
  the VMX-root physical-memory accessor.  The walker is testable with a
  synthetic physical-memory reader and does not assume that a guest linear
  address is a host pointer.

  Copyright (c) 2024, Z.ai. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#ifndef __SSE42HV_GUEST_MEMORY_H__
#define __SSE42HV_GUEST_MEMORY_H__

#include <Uefi.h>

typedef enum {
  GuestMemRead = 0,
  GuestMemWrite,
  GuestMemExecute
} GUEST_MEMORY_ACCESS;

typedef struct {
  UINT64  Cr0;
  UINT64  Cr3;
  UINT64  Cr4;
  UINT64  Efer;
  UINT8   PhysicalAddressBits;
  UINT8   Cpl;
} GUEST_PAGING_STATE;

typedef
EFI_STATUS
(EFIAPI *GUEST_PHYSICAL_READ)(
  IN  VOID   *Context,
  IN  UINT64  PhysicalAddress,
  OUT VOID   *Buffer,
  IN  UINTN   Length
  );

typedef
EFI_STATUS
(EFIAPI *GUEST_PHYSICAL_WRITE)(
  IN  VOID   *Context,
  IN  UINT64  PhysicalAddress,
  IN  CONST VOID *Buffer,
  IN  UINTN   Length
  );

typedef
EFI_STATUS
(EFIAPI *GUEST_PHYSICAL_OR64)(
  IN  VOID   *Context,
  IN  UINT64  PhysicalAddress,
  IN  UINT64  Bits
  );

/**
  Walk a four-level IA-32e guest page table.

  On success, returns the guest physical address. On a guest page fault,
  returns EFI_NO_MAPPING and supplies the architecturally formatted #PF error
  code. This function does not inject the exception and does not access host
  virtual memory directly.

  The implementation targets the advertised Wolfdale-compatible guest CPU:
  LA57, PCID, SMEP, SMAP, PKU and 1-GiB pages must not be advertised.  2-MiB
  pages are supported.  A/D bits are updated through the supplied atomic-OR
  callback, matching hardware page-walk behavior.
**/
EFI_STATUS
GuestMemoryWalk4Level (
  IN  CONST GUEST_PAGING_STATE *State,
  IN  UINT64                    LinearAddress,
  IN  GUEST_MEMORY_ACCESS       Access,
  IN  GUEST_PHYSICAL_READ       ReadPhysical,
  IN  GUEST_PHYSICAL_OR64       AtomicOrPhysical64,
  IN  VOID                     *Context,
  OUT UINT64                   *GuestPhysicalAddress,
  OUT UINT32                   *PageFaultError
  );

/**
  Read guest linear memory, translating every page independently.

  The caller supplies physical-memory callbacks that are valid in VMX root.
  The operation stops at the first translation or physical-access failure.
  PageFaultError is meaningful only when EFI_NO_MAPPING is returned.
**/
EFI_STATUS
GuestMemoryReadLinear (
  IN  CONST GUEST_PAGING_STATE *State,
  IN  UINT64                    LinearAddress,
  OUT VOID                     *Buffer,
  IN  UINTN                     Length,
  IN  GUEST_PHYSICAL_READ       ReadPhysical,
  IN  GUEST_PHYSICAL_OR64       AtomicOrPhysical64,
  IN  VOID                     *Context,
  OUT UINT32                   *PageFaultError
  );

/**
  Write guest linear memory, translating every page independently.
  PageFaultError is meaningful only when EFI_NO_MAPPING is returned.
**/
EFI_STATUS
GuestMemoryWriteLinear (
  IN  CONST GUEST_PAGING_STATE *State,
  IN  UINT64                    LinearAddress,
  IN  CONST VOID               *Buffer,
  IN  UINTN                     Length,
  IN  GUEST_PHYSICAL_READ       ReadPhysical,
  IN  GUEST_PHYSICAL_WRITE      WritePhysical,
  IN  GUEST_PHYSICAL_OR64       AtomicOrPhysical64,
  IN  VOID                     *Context,
  OUT UINT32                   *PageFaultError
  );

EFI_STATUS
GuestMemoryReadLinearEx (
  IN  CONST GUEST_PAGING_STATE *State, IN UINT64 LinearAddress,
  OUT VOID *Buffer, IN UINTN Length, IN GUEST_PHYSICAL_READ ReadPhysical,
  IN GUEST_PHYSICAL_OR64 AtomicOrPhysical64, IN VOID *Context,
  OUT UINT32 *PageFaultError, OUT UINT64 *FaultLinearAddress
  );
EFI_STATUS
GuestMemoryFetchLinearEx (
  IN CONST GUEST_PAGING_STATE *State, IN UINT64 LinearAddress, OUT VOID *Buffer,
  IN UINTN Length, IN GUEST_PHYSICAL_READ ReadPhysical,
  IN GUEST_PHYSICAL_OR64 AtomicOrPhysical64, IN VOID *Context,
  OUT UINT32 *PageFaultError, OUT UINT64 *FaultLinearAddress
  );
EFI_STATUS
GuestMemoryWriteLinearEx (
  IN  CONST GUEST_PAGING_STATE *State, IN UINT64 LinearAddress,
  IN CONST VOID *Buffer, IN UINTN Length, IN GUEST_PHYSICAL_READ ReadPhysical,
  IN GUEST_PHYSICAL_WRITE WritePhysical, IN GUEST_PHYSICAL_OR64 AtomicOrPhysical64,
  IN VOID *Context, OUT UINT32 *PageFaultError, OUT UINT64 *FaultLinearAddress
  );


#endif
