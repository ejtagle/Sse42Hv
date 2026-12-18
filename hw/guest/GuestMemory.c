/** @file
  Guest page-table walker: IA-32e four-level paging and legacy PAE paging.

  This is the architectural translation layer only. The caller supplies
  physical-memory callbacks; in particular, this code never casts a guest
  linear address to a host pointer. The VMX-root physical mapper must provide
  a stable identity mapping before this walker is connected to live exits.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/
#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include "GuestMemory.h"

#define CR0_WP       BIT16
#define CR4_PAE      BIT5
#define EFER_LMA     BIT10
#define PTE_P        BIT0
#define PTE_RW       BIT1
#define PTE_US       BIT2
#define PTE_A        BIT5
#define PTE_D        BIT6
#define PTE_PS       BIT7
#define PTE_NX       BIT63
#define PTE_ADDR_MASK 0x000FFFFFFFFFF000ULL
//
// Bits 62:52 of a paging-structure entry are available to software and this
// walker must not fault on them.  For bits 62:59 specifically the SDM (Vol. 3A
// 4.5, paging-structure entry format) says they "determine the protection key
// ... if CR4.PKE = 1" and are IGNORED otherwise: they are not a reserved-bit
// condition, and hardware raises no #PF(RSVD) for them while PKE is clear
// (AMD APM: "Ignored if memory protection keys are disabled").  This platform
// never advertises PKU/OSPKE and CR4_FIXED1 rejects CR4.PKE, so PKE is always
// 0 here; a protection-key (PKRU) check would only be needed if a guest could
// set PKE, and the only alternative - treating 62:59 as reserved when PKE=0 -
// would invent spurious #PF(RSVD)s.  Linux stores its software PTE flags in
// this range (_PAGE_SOFT_DIRTY = bit 55, _PAGE_SOFTW4/5 = bits 57/58), so
// 58:52 in particular must stay available.  This walker used to reject the
// whole range as reserved, which turned every emulated memory access to such a
// page into a spurious #PF(RSVD).  Measured on the Clover 1-CPU S3 rig:
// `Oops: Bad pagetable: 0009` in copy_fpstate_to_sigframe()'s XSAVE to the
// user signal frame - an XSAVE the guest only performs because CPUID now
// advertises it.
//
#define PTE_AVAILABLE_MASK 0x7FF0000000000000ULL
#define PFEC_PRESENT BIT0
#define PFEC_WRITE   BIT1
#define PFEC_USER    BIT2
#define PFEC_RSVD    BIT3
#define PFEC_INSTR   BIT4
#define GUEST_PAGE_SIZE 0x1000ULL

//
// A concurrent guest update of a paging-structure entry makes the walk restart
// from the top: every address and permission decision must come from one
// consistent set of entries (V41/B).  A guest that rewrites its tables this
// often is pathological, so the retry budget is small; the fallback walk below
// still translates correctly but leaves A/D alone rather than mixing entries.
//
#define GUEST_WALK_RETRIES  8

//
// Legacy-PAE CR3: the PDPT base is bits 31:5 of the 32-bit CR3 (SDM Vol. 3A
// 4.4, "CR3 with PAE paging").  It is NOT page-aligned: a guest may place its
// 32-byte PDPT at 0x1020, 0x17E0 or 0x1FE0 inside a page.  Masking CR3 with a
// page-frame mask (bits 51:12) and then ANDing ~0x1F cannot recover bits 11:5;
// that made every such PDPT resolve to the page base and the walk fault on a
// valid table (V41/A).
//
#define PAE_CR3_PDPT_MASK  0xFFFFFFE0u

//
// Reserved bits in a legacy-PAE PDPTE (SDM Vol. 3A Table 4-8): bits 2:1 and
// 8:5 are reserved, and so are bits 63:MAXPHYADDR (which includes the XD bit -
// a PDPTE has no NX function).  The page-frame check below covers
// MAXPHYADDR-1:12; this mask covers the flag bytes and 63:MAXPHYADDR.
//
#define PDPTE_RESERVED_LOW   0x1E6ULL
#define PDPTE_RESERVED_HIGH  0xFFFFFFF000000000ULL   // 63:36 on this platform

STATIC
UINT64
PhysicalMask (
  IN UINT8 Bits
  )
{
  if (Bits < 32 || Bits > 52) {
    Bits = 36; // Wolfdale physical-address width.
  }
  return (((1ULL << Bits) - 1) & PTE_ADDR_MASK);
}

STATIC
EFI_STATUS
ReadEntry (
  IN GUEST_PHYSICAL_READ ReadPhysical,
  IN VOID               *Context,
  IN UINT64              Address,
  OUT UINT64            *Entry
  )
{
  if ((Address & 7) != 0 || Entry == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  return ReadPhysical (Context, Address, Entry, sizeof (*Entry));
}

STATIC
EFI_STATUS
UpdateEntryBits (
  IN     GUEST_PHYSICAL_READ  ReadPhysical,
  IN     GUEST_PHYSICAL_OR64  AtomicOrPhysical64,
  IN     VOID                *Context,
  IN     UINT64               Address,
  IN OUT UINT64              *Entry,
  IN     UINT64               Bits,
  OUT    BOOLEAN             *Restart
  )
{
  EFI_STATUS  Status;
  UINT64      Observed = 0;
  BOOLEAN     Applied = FALSE;

  *Restart = FALSE;
  if ((*Entry & Bits) == Bits) {
    return EFI_SUCCESS;
  }
  //
  // Page-table A/D updates must be atomic AND conditional.  Another vCPU may
  // replace the entry concurrently; an unconditional OR would then set A/D on
  // the replacement and, worse, the re-read that used to follow it handed the
  // replacement's frame back to a walk whose permission decisions came from
  // the original entry (V41/B).  The callback compares against the validated
  // value, so a replacement is reported instead of being folded into the walk:
  // the caller restarts and re-validates everything.
  //
  Status = AtomicOrPhysical64 (Context, Address, *Entry, Bits,
                               &Observed, &Applied);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  *Entry = Observed;
  if (!Applied) {
    //
    // The entry changed under us.  Do not use any of its fields: restart.
    //
    *Restart = TRUE;
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
PageFault (
  IN UINT32 Error,
  OUT UINT32 *PageFaultError
  )
{
  if (PageFaultError != NULL) {
    *PageFaultError = Error;
  }
  return EFI_NO_MAPPING;
}

/**
  Legacy PAE (32-bit) guest page-table walk: CR3 -> 4-entry PDPT -> PD -> PT.

  Used when the guest is not in IA-32e mode but has CR4.PAE set - a VM86 thunk
  (whose 32-bit CR3 is a PDPT) or a 32-bit PAE loader.  The four-level walk
  would misread that `CR3` as a PML4, which is why fault diagnostics could not
  decode a VM86 instruction.

  A legacy PAE PDPTE is 8 bytes, the table is 32-byte aligned, and bits 2:1 and
  8:5 are reserved (no R/W or U/S bits there; A/D/G are not maintained in a
  PDPTE either), so permissions come from the PDE and PTE.  PS is valid only in
  a PDE (2-MiB page).  Bits 63:MAXPHYADDR are reserved as well: a PDPTE has no
  NX function even when EFER.NXE is set (SDM Vol. 3A Table 4-8).  V41/H.

  UpdateAd selects whether the walk maintains the hardware A/D bits: TRUE for
  a real translation (the CPU would have set them), FALSE for the write
  preflight in GuestMemoryTransferLinear, which must not leave accessed/dirty
  bits behind when a later page of the same transfer faults.

  Restart is set when a concurrent guest update invalidated an entry the walk
  had already validated: the caller re-runs the whole walk, so address and
  permission decisions always come from one consistent entry set (V41/B).
**/
STATIC
EFI_STATUS
GuestMemoryWalkPae (
  IN  CONST GUEST_PAGING_STATE *State,
  IN  UINT64                    LinearAddress,
  IN  GUEST_MEMORY_ACCESS       Access,
  IN  BOOLEAN                   UpdateAd,
  IN  GUEST_PHYSICAL_READ       ReadPhysical,
  IN  GUEST_PHYSICAL_OR64       AtomicOrPhysical64,
  IN  VOID                     *Context,
  OUT UINT64                   *GuestPhysicalAddress,
  OUT UINT32                   *PageFaultError,
  OUT BOOLEAN                  *Restart
  )
{
  UINT64 Entry[3];
  UINT64 EntryAddress[3];
  UINT64 PhysicalMaskBits;
  UINT64 Address;
  UINT64 PageSize;
  UINT64 LeafAddress;
  UINTN  Level;
  BOOLEAN Writable;
  BOOLEAN User;
  BOOLEAN Nx;
  BOOLEAN IsWrite;
  BOOLEAN IsUser;
  BOOLEAN IsExecute;
  UINT32 Pf;
  EFI_STATUS Status;

  *PageFaultError = 0;
  *GuestPhysicalAddress = 0;
  *Restart = FALSE;

  IsWrite   = (Access == GuestMemWrite);
  IsExecute = (Access == GuestMemExecute);
  IsUser    = (State->Cpl == 3);
  Pf = (IsWrite ? PFEC_WRITE : 0) |
       (IsUser ? PFEC_USER : 0) |
       (IsExecute ? PFEC_INSTR : 0);

  PhysicalMaskBits = PhysicalMask (State->PhysicalAddressBits);

  //
  // V41/A: the PDPT base is bits 31:5 of the 32-bit CR3 - NOT a page frame.
  // A guest may (and VM86 thunks do) place the 32-byte table at 0x1020/0x17E0/
  // 0x1FE0 inside a page; masking with the page-frame mask first threw those
  // bits away and the final &~0x1F could not recover them.
  //
  EntryAddress[0] = (UINT64)((UINT32)State->Cr3 & PAE_CR3_PDPT_MASK) +
                    (((LinearAddress >> 30) & 3) * 8);
  EntryAddress[1] = 0;
  EntryAddress[2] = 0;
  Writable = TRUE;
  User = TRUE;
  Nx = FALSE;

  for (Level = 0; Level < 3; ++Level) {
    UINT64 ReservedAddressBits;

    Status = ReadEntry (ReadPhysical, Context, EntryAddress[Level], &Entry[Level]);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    if ((Entry[Level] & PTE_P) == 0) {
      return PageFault (Pf, PageFaultError);
    }

    //
    // Only the physical-address field can be reserved here.  Bits 62:52 are
    // available (see PTE_AVAILABLE_MASK); NX is reserved only while EFER.NXE
    // is clear.
    //
    ReservedAddressBits = (Entry[Level] & PTE_ADDR_MASK) & ~PhysicalMaskBits;
    if (ReservedAddressBits != 0 ||
        (((State->Efer & BIT11) == 0) && ((Entry[Level] & PTE_NX) != 0))) {
      return PageFault (Pf | PFEC_PRESENT | PFEC_RSVD, PageFaultError);
    }

    if (Level == 0) {
      //
      // Legacy PAE PDPTE, SDM Vol. 3A Table 4-8: bits 2:1 and 8:5 are reserved
      // (this covers PS, A, D and G - a PDPTE maintains none of them), and
      // bits 63:MAXPHYADDR are reserved, including the XD bit.  The old check
      // accepted bit 5 (A) and bit 63 with EFER.NXE=1, so a present PDPTE that
      // hardware rejects was walked as if valid (V41/H).
      //
      if ((Entry[Level] & (PDPTE_RESERVED_LOW | PDPTE_RESERVED_HIGH)) != 0) {
        return PageFault (Pf | PFEC_PRESENT | PFEC_RSVD, PageFaultError);
      }
    } else {
      Writable = Writable && ((Entry[Level] & PTE_RW) != 0);
      User     = User && ((Entry[Level] & PTE_US) != 0);
      Nx       = Nx || ((Entry[Level] & PTE_NX) != 0);
    }

    if (Level == 1 && (Entry[Level] & PTE_PS) != 0) {
      // 2-MiB PDE: bits 20:13 are reserved, bit 12 is PAT.
      if ((Entry[Level] & 0x001FE000ULL) != 0) {
        return PageFault (Pf | PFEC_PRESENT | PFEC_RSVD, PageFaultError);
      }
      PageSize    = 0x200000ULL;
      LeafAddress = EntryAddress[1];
      goto Leaf;
    }
    if (Level == 2) {
      PageSize    = GUEST_PAGE_SIZE;
      LeafAddress = EntryAddress[2];
      goto Leaf;
    }

    //
    // Not a leaf: a directory entry that this translation really walked, so
    // A may be set on it.  Never touch the PDPTE.  In a legacy PAE PDPTE bit
    // 5 (A) is reserved - Bochs's reserved mask is 0x1E6, covering bits 5-8
    // as well as 2:1 - so setting A through the walk poisons Pdpt32Phys and
    // the next VM entry fails the PDPTR check.  The CPU maintains A on its
    // own.
    //
    // The LEAF's A (and, for a write, D) is deliberately not set here: it is
    // written only after every permission check below has passed.  Setting it
    // first claimed an access that then faulted (V30-A).
    //
    if (Level != 0 && UpdateAd) {
      Status = UpdateEntryBits (ReadPhysical, AtomicOrPhysical64, Context,
                                EntryAddress[Level], &Entry[Level], PTE_A,
                                Restart);
      if (EFI_ERROR (Status)) {
        return Status;
      }
      if (*Restart) {
        return EFI_SUCCESS;         // the entry was replaced: re-walk
      }
    }

    Address = Entry[Level] & PhysicalMaskBits;
    if (Level == 0) {
      EntryAddress[1] = Address + (((LinearAddress >> 21) & 0x1FF) * 8);
    } else {
      EntryAddress[2] = Address + (((LinearAddress >> 12) & 0x1FF) * 8);
    }
  }

  return EFI_DEVICE_ERROR;

Leaf:
  if (IsUser && !User) {
    return PageFault (Pf | PFEC_PRESENT, PageFaultError);
  }
  if (IsWrite && !Writable && (IsUser || (State->Cr0 & CR0_WP) != 0)) {
    return PageFault (Pf | PFEC_PRESENT, PageFaultError);
  }
  if (IsExecute && Nx) {
    return PageFault (Pf | PFEC_PRESENT, PageFaultError);
  }
  //
  // The leaf is reached only when the translation succeeds, so this is where
  // hardware would set A - and D too for a write (SDM Vol. 3A 4.8).  A
  // faulting translation must not claim the access (V30-A).
  //
  if (UpdateAd) {
    Status = UpdateEntryBits (ReadPhysical, AtomicOrPhysical64, Context,
                              LeafAddress, &Entry[Level],
                              PTE_A | (IsWrite ? PTE_D : 0), Restart);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    if (*Restart) {
      return EFI_SUCCESS;           // the leaf was replaced: re-walk
    }
  }
  *GuestPhysicalAddress = (Entry[Level] & PhysicalMaskBits & ~(PageSize - 1)) |
                          (LinearAddress & (PageSize - 1));
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
GuestMemoryWalkOnce (
  IN  CONST GUEST_PAGING_STATE *State,
  IN  UINT64                    LinearAddress,
  IN  GUEST_MEMORY_ACCESS       Access,
  IN  BOOLEAN                   UpdateAd,
  IN  GUEST_PHYSICAL_READ       ReadPhysical,
  IN  GUEST_PHYSICAL_OR64       AtomicOrPhysical64,
  IN  VOID                     *Context,
  OUT UINT64                   *GuestPhysicalAddress,
  OUT UINT32                   *PageFaultError,
  OUT BOOLEAN                  *Restart
  )
{
  UINT64 Entry[4];
  UINT64 EntryAddress[4];
  UINT64 PhysicalMaskBits;
  UINT64 Address;
  UINT64 PageSize;
  UINT64 LeafAddress;
  UINTN  Level;
  BOOLEAN Writable;
  BOOLEAN User;
  BOOLEAN Nx;
  BOOLEAN IsWrite;
  BOOLEAN IsUser;
  BOOLEAN IsExecute;
  UINT32 Pf;
  EFI_STATUS Status;

  if (State == NULL || ReadPhysical == NULL || AtomicOrPhysical64 == NULL ||
      GuestPhysicalAddress == NULL || PageFaultError == NULL || Restart == NULL ||
      Access > GuestMemExecute) {
    return EFI_INVALID_PARAMETER;
  }
  *PageFaultError = 0;
  *GuestPhysicalAddress = 0;
  *Restart = FALSE;

  IsWrite = (Access == GuestMemWrite);
  IsExecute = (Access == GuestMemExecute);
  IsUser = (State->Cpl == 3);
  Pf = (IsWrite ? PFEC_WRITE : 0) |
       (IsUser ? PFEC_USER : 0) |
       (IsExecute ? PFEC_INSTR : 0);

  if ((State->Efer & EFER_LMA) == 0) {
    //
    // Not IA-32e.  A VM86 thunk (or a 32-bit loader) with PAE has its CR3 read
    // as a 4-entry PDPT; walking it as a PML4 is exactly the bug that hid the
    // faulting instruction.  Non-PAE 32-bit paging is still not modelled.
    //
    if ((State->Cr4 & CR4_PAE) != 0) {
      return GuestMemoryWalkPae (State, LinearAddress, Access, UpdateAd,
                                 ReadPhysical, AtomicOrPhysical64, Context,
                                 GuestPhysicalAddress, PageFaultError, Restart);
    }
    return EFI_UNSUPPORTED;
  }

  // Long-mode canonicality: bits 63:48 must replicate bit 47.
  if (((LinearAddress >> 48) != 0 && (LinearAddress >> 48) != 0xFFFF) ||
      (((LinearAddress >> 47) & 1) != ((LinearAddress >> 48) & 1))) {
    // Non-canonical linear addresses in 64-bit mode raise #GP(0), not #PF.
    return EFI_INVALID_PARAMETER;
  }
  if ((State->Cr4 & CR4_PAE) == 0) {
    return EFI_UNSUPPORTED;
  }

  PhysicalMaskBits = PhysicalMask (State->PhysicalAddressBits);
  Address = State->Cr3 & PhysicalMaskBits;
  EntryAddress[0] = Address + (((LinearAddress >> 39) & 0x1FF) * 8);
  EntryAddress[1] = 0;
  EntryAddress[2] = 0;
  EntryAddress[3] = 0;
  Writable = TRUE;
  User = TRUE;
  Nx = FALSE;

  for (Level = 0; Level < 4; ++Level) {
    UINT64 ReservedAddressBits;
    Status = ReadEntry (ReadPhysical, Context, EntryAddress[Level], &Entry[Level]);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    if ((Entry[Level] & PTE_P) == 0) {
      return PageFault (Pf, PageFaultError);
    }

    // Bits above MAXPHYADDR in an address field are reserved. NX is
    // reserved when EFER.NXE is clear (bit 11 of EFER).
    //
    // Only the physical-address field can be reserved here.  Bits 62:52 are
    // available (see PTE_AVAILABLE_MASK); NX is reserved only while EFER.NXE
    // is clear.
    //
    ReservedAddressBits = (Entry[Level] & PTE_ADDR_MASK) & ~PhysicalMaskBits;
    if (ReservedAddressBits != 0 ||
        (((State->Efer & BIT11) == 0) && ((Entry[Level] & PTE_NX) != 0))) {
      return PageFault (Pf | PFEC_PRESENT | PFEC_RSVD, PageFaultError);
    }

    Writable = Writable && ((Entry[Level] & PTE_RW) != 0);
    User = User && ((Entry[Level] & PTE_US) != 0);
    Nx = Nx || ((Entry[Level] & PTE_NX) != 0);

    if ((Level == 0 || Level == 1) && (Entry[Level] & PTE_PS) != 0) {
      // PML4E.PS is reserved. Wolfdale does not advertise 1-GiB pages,
      // so PDPTE.PS is reserved as well.
      return PageFault (Pf | PFEC_PRESENT | PFEC_RSVD, PageFaultError);
    }
    if (Level == 2 && (Entry[Level] & PTE_PS) != 0) {
      // 2-MiB PDE. Bits 20:13 are reserved; bit 12 is PAT.
      //
      // 2-MiB PDE. Bits 20:13 are reserved when PAT is not used in
      // the large-page address encoding; bit 12 is the PAT bit.
      if ((Entry[Level] & 0x001FE000ULL) != 0) {
        return PageFault (Pf | PFEC_PRESENT | PFEC_RSVD, PageFaultError);
      }
      PageSize = 0x200000ULL;
      LeafAddress = EntryAddress[Level];
      goto Leaf;
    }
    if (Level == 3) {
      PageSize = 0x1000ULL;
      LeafAddress = EntryAddress[Level];
      goto Leaf;
    }

    //
    // A directory entry of a translation that is still succeeding: A may be
    // set on it.  The LEAF is handled at the Leaf label, after the permission
    // checks, so a faulting translation never claims an access (V30-A).
    //
    if (UpdateAd) {
      Status = UpdateEntryBits (ReadPhysical, AtomicOrPhysical64, Context,
                                EntryAddress[Level], &Entry[Level], PTE_A,
                                Restart);
      if (EFI_ERROR (Status)) {
        return Status;
      }
      if (*Restart) {
        return EFI_SUCCESS;         // the entry was replaced: re-walk
      }
    }

    Address = Entry[Level] & PhysicalMaskBits;
    switch (Level) {
      case 0: EntryAddress[1] = Address + (((LinearAddress >> 30) & 0x1FF) * 8); break;
      case 1: EntryAddress[2] = Address + (((LinearAddress >> 21) & 0x1FF) * 8); break;
      case 2: EntryAddress[3] = Address + (((LinearAddress >> 12) & 0x1FF) * 8); break;
    }
  }

  return EFI_DEVICE_ERROR;

Leaf:
  // Effective permissions are the intersection of every paging level.
  if (IsUser && !User) {
    return PageFault (Pf | PFEC_PRESENT, PageFaultError);
  }
  if (IsWrite && !Writable && (IsUser || (State->Cr0 & CR0_WP) != 0)) {
    return PageFault (Pf | PFEC_PRESENT, PageFaultError);
  }
  if (IsExecute && Nx) {
    return PageFault (Pf | PFEC_PRESENT, PageFaultError);
  }
  //
  // The leaf is reached only when the translation succeeds, so this is where
  // hardware would set A - and D too for a write (SDM Vol. 3A 4.8).  A
  // faulting translation must not claim the access (V30-A).
  //
  if (UpdateAd) {
    Status = UpdateEntryBits (ReadPhysical, AtomicOrPhysical64, Context,
                              LeafAddress, &Entry[Level],
                              PTE_A | (IsWrite ? PTE_D : 0), Restart);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    if (*Restart) {
      return EFI_SUCCESS;           // the leaf was replaced: re-walk
    }
  }
  *GuestPhysicalAddress = (Entry[Level] & PhysicalMaskBits & ~(PageSize - 1)) |
                          (LinearAddress & (PageSize - 1));
  return EFI_SUCCESS;
}

/**
  Architectural retry wrapper: run the walk against one consistent set of
  paging-structure entries.  A concurrent guest update detected by the A/D
  compare-and-exchange makes the walk restart from CR3; only after the retry
  budget is exhausted does the last attempt run without A/D writes (the
  translation is still validated from fresh entries, it just does not claim
  the access).  V41/B.
**/
STATIC
EFI_STATUS
GuestMemoryWalk4LevelEx (
  IN  CONST GUEST_PAGING_STATE *State,
  IN  UINT64                    LinearAddress,
  IN  GUEST_MEMORY_ACCESS       Access,
  IN  BOOLEAN                   UpdateAd,
  IN  GUEST_PHYSICAL_READ       ReadPhysical,
  IN  GUEST_PHYSICAL_OR64       AtomicOrPhysical64,
  IN  VOID                     *Context,
  OUT UINT64                   *GuestPhysicalAddress,
  OUT UINT32                   *PageFaultError
  )
{
  UINTN       Attempt;
  BOOLEAN     Restart;
  EFI_STATUS  Status;

  for (Attempt = 0; Attempt < GUEST_WALK_RETRIES; Attempt++) {
    Restart = FALSE;
    Status = GuestMemoryWalkOnce (State, LinearAddress, Access, UpdateAd,
               ReadPhysical, AtomicOrPhysical64, Context,
               GuestPhysicalAddress, PageFaultError, &Restart);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    if (!Restart) {
      return EFI_SUCCESS;
    }
  }
  //
  // A guest that rewrites the entry under every attempt cannot be given a
  // consistent A/D update.  Translate from fresh entries without claiming the
  // access rather than spinning forever in VMX root.
  //
  Restart = FALSE;
  return GuestMemoryWalkOnce (State, LinearAddress, Access, FALSE,
           ReadPhysical, AtomicOrPhysical64, Context,
           GuestPhysicalAddress, PageFaultError, &Restart);
}

/**
  Architectural translation entry point (4-level or legacy PAE, chosen from
  CR4.PAE/EFER.LMA).  A/D bits are maintained exactly as the CPU would set
  them: A on the directory entries the walk really used, and A (plus D for a
  write) on the leaf only once every permission check has passed.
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
  )
{
  return GuestMemoryWalk4LevelEx (State, LinearAddress, Access, TRUE,
                                  ReadPhysical, AtomicOrPhysical64, Context,
                                  GuestPhysicalAddress, PageFaultError);
}


/**
  Transfer guest linear memory in page-bounded chunks.

  Keeping this loop here ensures that callers cannot accidentally assume
  that a multi-byte operand is physically contiguous across a 4-KiB page
  boundary. The physical callbacks are the only code allowed to touch the
  VMX-root mapping of guest physical memory.
**/
STATIC
EFI_STATUS
GuestMemoryTransferLinear (
  IN  CONST GUEST_PAGING_STATE *State,
  IN  UINT64                    LinearAddress,
  IN  VOID                     *Buffer,
  IN  UINTN                     Length,
  IN  GUEST_MEMORY_ACCESS       Access,
  IN  GUEST_PHYSICAL_READ       ReadPhysical,
  IN  GUEST_PHYSICAL_WRITE      WritePhysical,
  IN  GUEST_PHYSICAL_OR64       AtomicOrPhysical64,
  IN  VOID                     *Context,
  OUT UINT32                   *PageFaultError,
  OUT UINT64                   *FaultLinearAddress
  )
{
  UINT8       *Bytes;
  UINTN        Remaining;
  UINTN        Chunk;
  UINT64       CurrentLinear;
  UINT64       Physical;
  EFI_STATUS   Status;
  UINT32       PfError;

  if (State == NULL || Buffer == NULL || Length == 0 ||
      ReadPhysical == NULL || AtomicOrPhysical64 == NULL ||
      (Access > GuestMemExecute) ||
      (Access == GuestMemWrite && WritePhysical == NULL) || PageFaultError == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *PageFaultError = 0;
  if (FaultLinearAddress != NULL) *FaultLinearAddress = LinearAddress;
  if ((UINT64)(Length - 1) > ~(UINT64)0 - LinearAddress) {
    return EFI_INVALID_PARAMETER;
  }

  // Preflight all pages for a write before committing any data bytes. This
  // prevents a cross-page store from modifying page N and then faulting on
  // page N+1 because its translation/permissions are invalid. The guest is
  // stopped on this vCPU during the emulation; concurrent page-table edits
  // by another guest CPU remain an inherent race, as with hardware walks.
  //
  // The preflight walks with UpdateAd = FALSE: it proves only that every page
  // WOULD translate.  If a later page faults, nothing was accessed, so no
  // leaf A/D bit may be left behind on the pages the preflight walked
  // (V30-A; directory bits on a probe are equally meaningless).  The commit
  // loop below performs the real walk and sets A/D on the pages it actually
  // transfers.
  //
  if (Access == GuestMemWrite) {
    Remaining = Length;
    CurrentLinear = LinearAddress;
    while (Remaining != 0) {
      Status = GuestMemoryWalk4LevelEx (State, CurrentLinear, Access, FALSE,
                 ReadPhysical, AtomicOrPhysical64, Context, &Physical, &PfError);
      if (EFI_ERROR (Status)) {
        if (Status == EFI_NO_MAPPING) {
          *PageFaultError = PfError;
          if (FaultLinearAddress != NULL) *FaultLinearAddress = CurrentLinear;
        }
        return Status;
      }
      Chunk = (UINTN)(GUEST_PAGE_SIZE - (CurrentLinear & (GUEST_PAGE_SIZE - 1)));
      if (Chunk > Remaining) Chunk = Remaining;
      Remaining -= Chunk;
      CurrentLinear += Chunk;
    }
  }

  Bytes = (UINT8 *)Buffer;
  Remaining = Length;
  CurrentLinear = LinearAddress;
  while (Remaining != 0) {
    Status = GuestMemoryWalk4Level (State, CurrentLinear, Access,
               ReadPhysical, AtomicOrPhysical64, Context, &Physical, &PfError);
    if (EFI_ERROR (Status)) {
      if (Status == EFI_NO_MAPPING) {
        *PageFaultError = PfError;
        if (FaultLinearAddress != NULL) *FaultLinearAddress = CurrentLinear;
        //
        // Diagnostic (WinPE AMD-V, run 50216898425): the POPCNT operand
        // [rdx+0x10] at MmGetControlAreaPartition+0x68 fails the walk while
        // the dispatcher's own read of the code page succeeds.  Print the
        // failing linear, the PFEC bits and the paging state the walker used.
        //
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] GMEM: NO_MAPPING lin=0x%Lx pf=0x%x cr3=0x%Lx cr4=0x%Lx "
                "cpl=%u efer=0x%Lx bits=%u\n",
                (UINT64)CurrentLinear, (UINT32)PfError, State->Cr3, State->Cr4,
                (UINT32)State->Cpl, State->Efer,
                (UINT32)State->PhysicalAddressBits));
      }
      return Status;
    }

    Chunk = (UINTN)(GUEST_PAGE_SIZE - (CurrentLinear & (GUEST_PAGE_SIZE - 1)));
    if (Chunk > Remaining) Chunk = Remaining;
    if (Access == GuestMemWrite) {
      Status = WritePhysical (Context, Physical, Bytes, Chunk);
    } else {
      Status = ReadPhysical (Context, Physical, Bytes, Chunk);
    }
    if (EFI_ERROR (Status)) return Status;

    Bytes += Chunk;
    Remaining -= Chunk;
    CurrentLinear += Chunk;
  }
  return EFI_SUCCESS;
}

EFI_STATUS
GuestMemoryReadLinearEx (
  IN  CONST GUEST_PAGING_STATE *State,
  IN  UINT64                    LinearAddress,
  OUT VOID                     *Buffer,
  IN  UINTN                     Length,
  IN  GUEST_PHYSICAL_READ       ReadPhysical,
  IN  GUEST_PHYSICAL_OR64       AtomicOrPhysical64,
  IN  VOID                     *Context,
  OUT UINT32                   *PageFaultError,
  OUT UINT64                   *FaultLinearAddress
  )
{
  return GuestMemoryTransferLinear (
           State, LinearAddress, Buffer, Length, GuestMemRead,
           ReadPhysical, NULL, AtomicOrPhysical64, Context, PageFaultError, FaultLinearAddress);
}

EFI_STATUS
GuestMemoryFetchLinearEx (
  IN CONST GUEST_PAGING_STATE *State, IN UINT64 LinearAddress, OUT VOID *Buffer,
  IN UINTN Length, IN GUEST_PHYSICAL_READ ReadPhysical,
  IN GUEST_PHYSICAL_OR64 AtomicOrPhysical64, IN VOID *Context,
  OUT UINT32 *PageFaultError, OUT UINT64 *FaultLinearAddress
  )
{
  return GuestMemoryTransferLinear (State, LinearAddress, Buffer, Length, GuestMemExecute,
                                    ReadPhysical, NULL, AtomicOrPhysical64, Context,
                                    PageFaultError, FaultLinearAddress);
}

EFI_STATUS
GuestMemoryWriteLinearEx (
  IN  CONST GUEST_PAGING_STATE *State,
  IN  UINT64                    LinearAddress,
  IN  CONST VOID               *Buffer,
  IN  UINTN                     Length,
  IN  GUEST_PHYSICAL_READ       ReadPhysical,
  IN  GUEST_PHYSICAL_WRITE      WritePhysical,
  IN  GUEST_PHYSICAL_OR64       AtomicOrPhysical64,
  IN  VOID                     *Context,
  OUT UINT32                   *PageFaultError,
  OUT UINT64                   *FaultLinearAddress
  )
{
  return GuestMemoryTransferLinear (
           State, LinearAddress, (VOID *)Buffer, Length, GuestMemWrite,
           ReadPhysical, WritePhysical, AtomicOrPhysical64, Context, PageFaultError, FaultLinearAddress);
}


EFI_STATUS
GuestMemoryReadLinear (
  IN CONST GUEST_PAGING_STATE *State, IN UINT64 LinearAddress, OUT VOID *Buffer,
  IN UINTN Length, IN GUEST_PHYSICAL_READ ReadPhysical,
  IN GUEST_PHYSICAL_OR64 AtomicOrPhysical64, IN VOID *Context,
  OUT UINT32 *PageFaultError
  )
{
  return GuestMemoryReadLinearEx (State, LinearAddress, Buffer, Length, ReadPhysical,
                                  AtomicOrPhysical64, Context, PageFaultError, NULL);
}

EFI_STATUS
GuestMemoryWriteLinear (
  IN CONST GUEST_PAGING_STATE *State, IN UINT64 LinearAddress, IN CONST VOID *Buffer,
  IN UINTN Length, IN GUEST_PHYSICAL_READ ReadPhysical, IN GUEST_PHYSICAL_WRITE WritePhysical,
  IN GUEST_PHYSICAL_OR64 AtomicOrPhysical64, IN VOID *Context, OUT UINT32 *PageFaultError
  )
{
  return GuestMemoryWriteLinearEx (State, LinearAddress, Buffer, Length, ReadPhysical,
                                   WritePhysical, AtomicOrPhysical64, Context, PageFaultError, NULL);
}
