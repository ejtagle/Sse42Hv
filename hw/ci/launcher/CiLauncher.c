/** @file
  CI-only launcher for the OVMF rig (see docs/CI.md).

  This is NOT part of the product and is never built into a shipped image.  It
  exists so the rig can exercise the driver's ExitBootServices handoff without
  a proprietary OS payload:

    1. OVMF dispatches Sse42HvDxe (Depex: CPU arch protocol) and the driver
       runs its KAT, VMX bring-up, MADT work and S3 policy pass.
    2. OVMF dispatches this driver (Depex: gSse42HvProtocolGuid, which the
       hypervisor driver installs).  Its entry point only registers a
       ReadyToBoot notification and returns, so the firmware still runs its
       normal BDS/ReadyToBoot path - including the driver's own ReadyToBoot
       callback, which finalises the ACPI tables and the S3 policy.
    3. The ReadyToBoot callback does NOT wait for a timer tick.  It drains the
       notifications still queued behind it, then calls ExitBootServices
       itself:

         EDK II queues ReadyToBoot notifications LIFO (CoreSignalEvent inserts
         at the head, CoreNotifySignalList walks newest-first) and dispatches
         them FIFO at TPL_CALLBACK.  This notification is registered after the
         driver's, so it runs FIRST and the driver's callback is still pending.
         ExitBootServices must not run before that callback (it finalises the
         ACPI/S3 state the deferred launch gate checks).  Raising to
         TPL_HIGH_LEVEL and restoring to TPL_APPLICATION synchronously
         dispatches every notification queued above TPL_APPLICATION - the
         driver's included - and leaves the TPL where GetMemoryMap/
         ExitBootServices are called from.

       The previous design armed a 10 ms timer and exited from the timer
       notification instead.  It never fired on this rig: after ReadyToBoot,
       BDS ends in PlatformBootManagerUnableToBoot()'s gBS->WaitForEvent() key
       loop with no further TPL unwind, so the TPL_CALLBACK timer notification
       stayed queued for the whole 240 s run.  Nothing here depends on a tick
       any more, which is also why there is no fallback path to get wrong.

    4. ExitBootServices enters the driver's wrapper, which VMLAUNCHes the BSP;
       the firmware implementation then retires boot services.  From that
       point on this code is a *guest*: it uses CPU instructions and COM1 port
       I/O only - no boot services, no protocol calls, no allocations - and it
       never returns to BDS, because boot services are gone.

  Everything is bounded and the final state is a halt, so the workflow kills
  Bochs after the completion marker appears.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Guid/EventGroup.h>
#include <Guid/Acpi.h>

#define CI_COM1_BASE  0x3F8

//
// TEST-ONLY, OFF IN THE COMMITTED IMAGE: the OS-AP feature-consistency proof
// (docs/SVM_DESIGN.md section 16).  At 1 the launcher, after ExitBootServices
// has returned and it is running as the hypervisor's guest, reads the
// guest-visible MADT and executes POPCNT/CRC32C - instructions a real K8 #UDs
// and this hypervisor emulates - then prints both results.  With 1 CPU visible
// and that CPU virtualized, the two facts together are the proof.  The rig
// build flips the staged copy only (rebuild-driver.ps1-style edit); a stock
// image compiles the block out and is byte-identical.
//
#ifndef CI_LAUNCHER_AP_PROOF
#define CI_LAUNCHER_AP_PROOF  0
#endif

STATIC EFI_HANDLE  mImageHandle = NULL;

/**
  Write one byte to COM1, polling LSR.THRE with a bounded spin.

  Safe before and after ExitBootServices: it is port I/O only, which is what
  the hypervisor is there to virtualise.  A missing UART cannot hang the rig.
**/
STATIC
VOID
CiPutC (
  IN CHAR8  C
  )
{
  UINTN  Spin;

  for (Spin = 0; Spin < 100000; Spin++) {
    if ((IoRead8 (CI_COM1_BASE + 5) & 0x20) != 0) {
      break;
    }
  }

  IoWrite8 (CI_COM1_BASE, (UINT8)C);
}

STATIC
VOID
CiPuts (
  IN CONST CHAR8  *S
  )
{
  while (*S != '\0') {
    if (*S == '\n') {
      CiPutC ('\r');
    }
    CiPutC (*S++);
  }
}

STATIC
VOID
CiPutHex (
  IN UINT64  Value
  )
{
  STATIC CONST CHAR8  Hex[] = "0123456789ABCDEF";
  UINTN               Index;

  CiPuts ("0x");
  for (Index = 0; Index < 16; Index++) {
    CiPutC (Hex[(Value >> ((15 - Index) * 4)) & 0xF]);
  }
}

/**
  A line the workflow greps for.  The "CI-LAUNCHER:" prefix makes it
  impossible to confuse with driver or firmware output.
**/
STATIC
VOID
CiMark (
  IN CONST CHAR8  *What
  )
{
  CiPuts ("CI-LAUNCHER: ");
  CiPuts (What);
  CiPuts ("\n");
}

/**
  Leave boot services, retrying the GetMemoryMap/ExitBootServices pair when
  the firmware reports that the map key changed (the UEFI-required loop).
**/
STATIC
EFI_STATUS
CiExitBootServices (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       MapSize;
  UINTN       MapKey;
  UINTN       DescriptorSize;
  UINT32      DescriptorVersion;
  UINTN       Attempt;
  VOID        *Map;

  Map = NULL;

  for (Attempt = 0; Attempt < 16; Attempt++) {
    MapSize = 0;
    Status  = gBS->GetMemoryMap (
                     &MapSize,
                     Map,
                     &MapKey,
                     &DescriptorSize,
                     &DescriptorVersion
                     );
    if (Status == EFI_BUFFER_TOO_SMALL) {
      MapSize += 8 * DescriptorSize;
      if (Map != NULL) {
        FreePool (Map);
      }

      Map = AllocatePool (MapSize);
      if (Map == NULL) {
        return EFI_OUT_OF_RESOURCES;
      }

      Status = gBS->GetMemoryMap (
                      &MapSize,
                      Map,
                      &MapKey,
                      &DescriptorSize,
                      &DescriptorVersion
                      );
    }

    if (EFI_ERROR (Status)) {
      if (Map != NULL) {
        FreePool (Map);
      }

      return Status;
    }

    Status = gBS->ExitBootServices (mImageHandle, MapKey);
    if (!EFI_ERROR (Status)) {
      return EFI_SUCCESS;
    }
  }

  if (Map != NULL) {
    FreePool (Map);
  }

  return Status;
}

#if CI_LAUNCHER_AP_PROOF

STATIC UINT32
CiPeek32 (
  IN CONST UINT8  *P
  )
{
  return (UINT32)P[0] | ((UINT32)P[1] << 8) | ((UINT32)P[2] << 16) |
         ((UINT32)P[3] << 24);
}

STATIC UINT64
CiPeek64 (
  IN CONST UINT8  *P
  )
{
  return (UINT64)CiPeek32 (P) | ((UINT64)CiPeek32 (P + 4) << 32);
}

STATIC BOOLEAN
CiSig4 (
  IN CONST UINT8  *P,
  IN CONST CHAR8  *S
  )
{
  return (BOOLEAN)((P[0] == (UINT8)S[0]) && (P[1] == (UINT8)S[1]) &&
                   (P[2] == (UINT8)S[2]) && (P[3] == (UINT8)S[3]));
}

STATIC VOID
CiPutDec (
  IN UINT64  V
  )
{
  CHAR8  Buf[21];
  UINTN  Pos = sizeof (Buf);

  Buf[--Pos] = '\0';
  do {
    Buf[--Pos] = (CHAR8)('0' + (V % 10));
    V /= 10;
  } while (V != 0);
  CiPuts (&Buf[Pos]);
}

STATIC VOID
CiPutHex32 (
  IN UINT32  V
  )
{
  STATIC CONST CHAR8  Hex[] = "0123456789ABCDEF";
  UINTN               Index;

  CiPuts ("0x");
  for (Index = 0; Index < 8; Index++) {
    CiPutC (Hex[(V >> ((7 - Index) * 4)) & 0xF]);
  }
}

STATIC UINT8 *
CiFindRsdp (
  VOID
  )
{
  UINTN  i;

  if ((gST == NULL) || (gST->ConfigurationTable == NULL)) {
    return NULL;
  }
  for (i = 0; i < gST->NumberOfTableEntries; i++) {
    if ((CompareGuid (&gST->ConfigurationTable[i].VendorGuid,
                      &gEfiAcpi20TableGuid) ||
         CompareGuid (&gST->ConfigurationTable[i].VendorGuid,
                      &gEfiAcpi10TableGuid)) &&
        CiSig4 ((CONST UINT8 *)gST->ConfigurationTable[i].VendorTable,
                "RSD ")) {
      return (UINT8 *)gST->ConfigurationTable[i].VendorTable;
    }
  }
  return NULL;
}

STATIC UINT8 *
CiFindAcpiTable (
  IN CONST CHAR8  *Sig
  )
{
  UINT8   *Rsdp;
  UINT8   *Sdt;
  UINT32  Len;
  UINTN   EntrySize;
  UINTN   Count;
  UINTN   i;

  Rsdp = CiFindRsdp ();
  if (Rsdp == NULL) {
    return NULL;
  }
  if (Rsdp[15] >= 2) {
    Sdt       = (UINT8 *)(UINTN)CiPeek64 (Rsdp + 24);
    EntrySize = 8;
  } else {
    Sdt       = (UINT8 *)(UINTN)CiPeek32 (Rsdp + 16);
    EntrySize = 4;
  }
  if ((Sdt == NULL) || !(CiSig4 (Sdt, "RSDT") || CiSig4 (Sdt, "XSDT"))) {
    return NULL;
  }
  Len = CiPeek32 (Sdt + 4);
  if ((Len < 36) || (Len > 0x10000)) {
    return NULL;
  }
  Count = (Len - 36) / EntrySize;
  for (i = 0; i < Count; i++) {
    UINT8  *T;

    T = (UINT8 *)(UINTN)((EntrySize == 8) ?
                         CiPeek64 (Sdt + 36 + i * 8) :
                         CiPeek32 (Sdt + 36 + i * 4));
    if ((T != NULL) && CiSig4 (T, Sig)) {
      return T;
    }
  }
  return NULL;
}

//
// The instructions a real K8 (this rig's turion64_tyler) does not implement.
// Both are #UD on the physical CPU; the SVM backend's #UD intercept hands them
// to the emulator, so a guest that executes them and gets the architectural
// answer has necessarily been emulated.  Clang emits the actual SSE4.2 opcodes.
//
STATIC UINT32
CiPopcnt (
  IN UINT32  V
  )
{
  UINT32  R;

  __asm__ __volatile__ ("popcnt %1, %0" : "=r" (R) : "r" (V));
  return R;
}

STATIC UINT32
CiCrc32c (
  IN UINT32  Seed,
  IN UINT32  V
  )
{
  UINT32  R = Seed;

  __asm__ __volatile__ ("crc32 %1, %0" : "+r" (R) : "r" (V));
  return R;
}

/**
  The OS-facing feature-consistency proof.  Runs *after* ExitBootServices has
  returned, i.e. as the hypervisor's guest, on the only CPU the guest was told
  it has:

    1. read the guest-visible ACPI MADT and count its Enabled processors;
    2. read the guest-visible CPUID.1H:ECX[20] (SSE4.2);
    3. execute POPCNT and CRC32C and compare with the architectural answers.

  A guest that sees one CPU, is told SSE4.2 is absent, and still gets 13 and
  0x92A950E4 from those instructions did not execute them natively: they were
  intercepted and emulated on that CPU.  That is the property the fallback
  buys - no CPU the OS can run lacks the emulation.
**/
STATIC VOID
CiApProof (
  VOID
  )
{
  UINT8   *Madt;
  UINT32  Len;
  UINT32  Src;
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;
  UINT32  Bsp;
  UINT32  Ids[8];
  UINT32  EnabledFlags[8];
  UINTN   IdCount;
  UINTN   Enabled;
  UINTN   Entries;
  UINTN   NonBsp;
  UINTN   i;
  UINT32  Pop;
  UINT32  Crc;
  UINT32  Sse42;

  AsmCpuid (1, &Eax, &Ebx, &Ecx, &Edx);
  Bsp    = (Ebx >> 24) & 0xFFu;
  Sse42  = (Ecx >> 20) & 1u;
  Pop    = CiPopcnt (0x12345678u);
  Crc    = CiCrc32c (0x9ABCDEF0u, 0x11223344u);

  Madt = CiFindAcpiTable ("APIC");
  if (Madt == NULL) {
    CiMark ("AP proof FAIL - no MADT visible to the guest");
    return;
  }
  Len = CiPeek32 (Madt + 4);
  if ((Len < 44) || (Len > 0x10000)) {
    CiMark ("AP proof FAIL - MADT length implausible");
    return;
  }

  IdCount  = 0;
  Enabled  = 0;
  Entries  = 0;
  NonBsp   = 0;
  Src      = 44;
  while (Src + 2 <= Len) {
    UINT8   Type = Madt[Src];
    UINTN   E    = Madt[Src + 1];
    UINT32  Id;
    UINT32  Flags;

    if ((E < 2) || (Src + E > Len)) {
      break;
    }
    if ((Type == 0u) && (E >= 8u)) {
      Id    = Madt[Src + 3];
      Flags = CiPeek32 (Madt + Src + 4);
    } else if ((Type == 9u) && (E >= 16u)) {
      Id    = CiPeek32 (Madt + Src + 4);
      Flags = CiPeek32 (Madt + Src + 8);
    } else {
      Src += E;
      continue;
    }

    Entries++;
    if ((Flags & 1u) != 0) {
      Enabled++;
      if (Id != Bsp) {
        NonBsp++;
      }
    }
    if (IdCount < 8) {
      Ids[IdCount]          = Id;
      EnabledFlags[IdCount] = Flags & 1u;
      IdCount++;
    }
    Src += E;
  }

  CiPuts ("CI-LAUNCHER: guest MADT: enabled=");
  CiPutDec (Enabled);
  CiPuts (" of ");
  CiPutDec (Entries);
  CiPuts (" processor entr(ies), bsp_id=");
  CiPutDec (Bsp);
  CiPuts (" ids=");
  for (i = 0; i < IdCount; i++) {
    CiPutDec (Ids[i]);
    CiPuts (EnabledFlags[i] != 0 ? "E" : "D");
    if ((i + 1) < IdCount) {
      CiPuts (",");
    }
  }
  CiPuts ("\n");

  CiPuts ("CI-LAUNCHER: guest CPUID.1H:ECX=");
  CiPutHex32 (Ecx);
  CiPuts (" SSE4.2=");
  CiPutDec (Sse42);
  CiPuts ("\n");

  CiPuts ("CI-LAUNCHER: guest SSE4.2 popcnt(0x12345678)=");
  CiPutDec (Pop);
  CiPuts (" crc32c(0x9ABCDEF0,0x11223344)=");
  CiPutHex32 (Crc);
  CiPuts ("\n");

  if ((Enabled == 1) && (NonBsp == 0) && (Sse42 == 0) &&
      (Pop == 13u) && (Crc == 0x92A950E4u)) {
    CiMark ("AP proof PASS - guest sees 1 CPU (the virtualized BSP) and the "
            "SSE4.2 instructions it executed on that CPU were emulated");
  } else {
    CiMark ("AP proof FAIL - see the MADT/CPUID/instruction lines above");
  }
}

#endif // CI_LAUNCHER_AP_PROOF

/**
  The handoff itself: the OS-loader-equivalent point.  Called from the
  ReadyToBoot notification after every notification queued behind it has been
  dispatched, so the driver's own ReadyToBoot callback has finalised the
  ACPI/S3 state the deferred launch gate checks.  This function never returns.
**/
STATIC
VOID
CiHandoff (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT32      Eax;
  UINT32      Ebx;
  UINT32      Ecx;
  UINT32      Edx;
  UINTN       Round;

  CiMark ("ReadyToBoot - calling ExitBootServices (this triggers VMLAUNCH)");

  Status = CiExitBootServices ();
  if (EFI_ERROR (Status)) {
    CiPuts ("CI-LAUNCHER: ExitBootServices FAILED, status=");
    CiPutHex ((UINT64)Status);
    CiPuts ("\n");
    CiMark ("FAIL exit-boot-services");
    CpuDeadLoop ();
  }

  //
  // If this line is reached, the driver's ExitBootServices wrapper returned
  // without a hard failure.  The wrapper logs whether VMLAUNCH succeeded; the
  // workflow checks that line and the markers below.
  //
  CiMark ("ExitBootServices returned");

  //
  // Bounded "guest workload".  Each CPUID is a VM exit that the driver has to
  // emulate; leaf 0x40000000 is the hypervisor-vendor leaf this driver adds.
  // The exact EBX/ECX/EDX values (Sse42HvDxe) prove the guest is really
  // running under the hypervisor rather than on bare metal after a failed
  // VMLAUNCH.
  //
  for (Round = 0; Round < 8; Round++) {
    AsmCpuid (0x40000000, &Eax, &Ebx, &Ecx, &Edx);
    if (Round == 0) {
      CiPuts ("CI-LAUNCHER: guest CPUID.40000000H eax=");
      CiPutHex ((UINT64)Eax);
      CiPuts (" ebx=");
      CiPutHex ((UINT64)Ebx);
      CiPuts (" ecx=");
      CiPutHex ((UINT64)Ecx);
      CiPuts (" edx=");
      CiPutHex ((UINT64)Edx);
      CiPuts ("\n");
    }

    AsmCpuid (0x00000000, &Eax, &Ebx, &Ecx, &Edx);
    (VOID)AsmReadTsc ();
  }

#if CI_LAUNCHER_AP_PROOF
  CiApProof ();
#endif

  CiMark ("guest workload done - halting");

  //
  // No more output and no boot services.  The workflow kills Bochs once it has
  // read the line above; an infinite loop here is the guest's final state.
  //
  CpuDeadLoop ();
}

/**
  ReadyToBoot notification.  Dispatch everything still queued behind this
  notification, then hand off directly - no timer, no dependence on a tick
  arriving after BDS stops unwinding the TPL.

  The raise/restore is what replaces the old "wait for the timer" ordering:
  this notification runs before the driver's (LIFO registration order), so the
  driver's ACPI/S3 callback is still in the TPL_CALLBACK queue.  Restoring to
  TPL_APPLICATION runs it (and every other pending notification above
  TPL_APPLICATION) synchronously and leaves the TPL at the level
  ExitBootServices is called from.
**/
STATIC
VOID
EFIAPI
CiReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  CiMark ("ReadyToBoot - draining the notification queue, then handing off");

  (VOID)gBS->RaiseTPL (TPL_HIGH_LEVEL);
  gBS->RestoreTPL (TPL_APPLICATION);

  //
  // Terminal: the launcher never returns to BDS after ExitBootServices.
  //
  CiHandoff ();
}

/**
  Entry point.  Runs as a DXE driver after Sse42HvDxe installed its protocol.
  It only arms the ReadyToBoot notification and returns; the work happens at
  ReadyToBoot, in the same phase an OS loader would call ExitBootServices.

  @param[in] ImageHandle  Standard UEFI image handle.
  @param[in] SystemTable  Standard UEFI system table (unused).

  @retval EFI_SUCCESS  The notification is armed.
  @retval other        CreateEventEx failed; the workflow will miss markers.
**/
EFI_STATUS
EFIAPI
CiLauncherEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  EFI_EVENT   Event;

  mImageHandle = ImageHandle;

  CiMark ("DXE driver entry reached (driver protocol is installed)");

  Event  = NULL;
  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  CiReadyToBoot,
                  NULL,
                  &gEfiEventReadyToBootGuid,
                  &Event
                  );
  if (EFI_ERROR (Status)) {
    CiPuts ("CI-LAUNCHER: CreateEventEx(ReadyToBoot) FAILED, status=");
    CiPutHex ((UINT64)Status);
    CiPuts ("\n");
    CiMark ("FAIL ready-to-boot-hook");
    return Status;
  }

  CiMark ("ReadyToBoot notification armed");
  return EFI_SUCCESS;
}
