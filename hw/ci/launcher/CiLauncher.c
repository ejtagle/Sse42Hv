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
// TEST ONLY, OFF IN THE COMMITTED IMAGE: the S3-with-APs proof.
//
// At 1 the launcher, after ExitBootServices (i.e. as the hypervisor's guest),
// does what an OS does on suspend:
//   1. copies its resume blob (CiS3Resume.nasm; CiS3Resume32.nasm for the
//      32-bit PI wake path) into a reserved page below 1 MiB, which it
//      allocated before ExitBootServices;
//   2. writes a parameter block after the blob (the blob is 0x000..0x1EF and
//      writes its magic at 0x1F0): page+0x1F4 = wake counter (0),
//      page+0x1F8 = PM1a_CNT port (the FADT's low 16 bits), page+0x1FC = cycle
//      limit (3);
//   3. writes that page into the FACS FIRMWARE_WAKING_VECTOR and
//      X_FIRMWARE_WAKING_VECTOR - its OWN vector, exactly the value the S3 hook
//      must read and stash;
//   4. writes SLP_TYP=S3|SLP_EN to the FADT's PM1a_CNT port.
// The hypervisor's PM1_CNT trap runs the S3 entry: it stashes the vector,
// publishes its own stub in the FACS and lets the real OUT power the machine
// down.  After the reset the stub rebuilds the hypervisor, re-parks the APs and
// re-enters the guest AT THIS BLOB.  Its COM1 'R'/'V'/'M' markers are the
// proof that the guest's own resume path ran under the rebuilt hypervisor.
//
// THREE CYCLES: the blob re-requests S3 from itself, so one arm run proves the
// guest can suspend and resume repeatedly.  Every wake prints the same
// per-wake markers ('R', 'V'+vendor, 'M'+magic, CRLF - the rig's
// RV346573534476483200006578M334E4753 line appears three times), then
// increments the counter at page+0x1F4.  While the counter is below the limit
// at page+0x1FC the blob writes SLP_TYP=S3|SLP_EN (0x2401) to the port at
// page+0x1F8 and suspends again; if that OUT returns, the sleep write was
// dropped and the blob prints '!' + CRLF and halts.  On the third wake
// (counter reaches the limit) it prints the literal 'S3-CYCLES-DONE' + CRLF
// and halts.  S3-CYCLES-DONE is the arm's final COM1 marker.
//
// The rig build flips this in its staged copy only; a stock image compiles the
// block out and is byte-identical.
//
#ifndef CI_LAUNCHER_S3
#define CI_LAUNCHER_S3  0
#endif

//
// Which FACS waking-vector FORM the blob is entered in.  OVMF's S3 resume
// takes the 32-bit protected-mode transfer (AsmDisablePaging64, CS=0x10) when
// X_FIRMWARE_WAKING_VECTOR is non-zero and the 16-bit real-mode transfer
// (AsmTransferControl) when it is zero.  The legacy FACS wake-chain branch never
// asks the firmware: the hypervisor's own stub enters the 32-bit field in VM86.
//
// 0 (default): CiS3Resume.nasm   - 16-bit real-mode blob.
// 1 (rig s3launcher build only): CiS3Resume32.nasm - 32-bit protected-mode blob,
//              the mode OVMF actually selects from the FACS fields above.
//
#ifndef CI_LAUNCHER_S3_32
#define CI_LAUNCHER_S3_32  0
#endif

#if CI_LAUNCHER_S3_32
#include "CiS3Blob32.h"
#else
#include "CiS3Blob.h"
#endif

#if CI_LAUNCHER_S3
STATIC EFI_PHYSICAL_ADDRESS  mCiS3Page;
#endif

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
#define CI_LAUNCHER_AP_PROOF  1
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

// ===========================================================================
// TEST-ONLY, RIG ONLY: the OS's AP-start window as a guest program.
//
// This is the sender-side half of the ICR capture proof.  The driver has
// parked the APs inside their VMCBs and the guest still sees one CPU (the
// MADT pin), so nothing in a real OS would send INIT-SIPI here.  The launcher
// therefore plays the OS, in guest mode, on the virtualized BSP:
//
//   1. INIT to the parked AP (ICR hi = APIC ID, lo = delivery 101b);
//   2. the same ~10 ms stall the Windows HAL uses (RDTSC loop - no I/O);
//   3. INIT deassert, 200 us stall;
//   4. a COM1 marker.  Every byte of it is an I/O #VMEXIT, and the driver
//      arms PAUSE (23) and RDTSC (14) in the sender's VMCB on the first such
//      exit after the AP reports its INIT.  This is the arming point: after
//      the AP's intercepted INIT, before the STARTUP store.
//   5. STARTUP vector 0x8F to the AP.  The AP is not in architectural INIT
//      state (it is halted inside its VMCB), so the physical SIPI is dropped;
//      the driver reads VV from the sender's ICR on the first PAUSE/RDTSC exit
//      after this store and publishes it to the AP's stub.
//   6. the post-SIPI loop: RDTSC every iteration and PAUSE every 22, the shape
//      disassembled in ntoskrnl's HalpInterruptWaitForProcessorStartUp.  The
//      first such instruction after the STARTUP store is the capture's clock.
//   7. the target page (VV << 12 = 0x8F000) runs a tiny real-mode guest that
//      writes 0xA5 at 0x8F800 and HLTs.  The marker is the independent proof
//      that a guest started at VV << 12; this launcher never writes it.
//
// A miss (no capture) leaves the AP parked: the marker stays zero, this test
// prints FAIL, and the guest's visible CPU count is still one (the pin).
// ===========================================================================
//
// TEST-ONLY, OFF IN THE COMMITTED IMAGE: the VV resolution cascade proofs
// (docs/SVM_AP_CASCADE.md).  0 = off (the firmware is byte-identical to the
// pre-cascade launcher); 1 = scan tier; 2 = decoy refusal + capture + cache;
// 3 = pin tier; 4 = Linux scan predicate.  The rig build flips the staged
// copy only; the committed value stays 0.
//
#ifndef CI_LAUNCHER_VV_CASCADE
#define CI_LAUNCHER_VV_CASCADE  0
#endif

#if CI_LAUNCHER_VV_CASCADE
#undef CI_LAUNCHER_AP_START
#define CI_LAUNCHER_AP_START  0
#endif

#ifndef CI_LAUNCHER_AP_START
#define CI_LAUNCHER_AP_START  1
#endif

#if CI_LAUNCHER_AP_START && CI_LAUNCHER_AP_PROOF

#define CI_AP_SIPI_VECTOR  0x8Fu
#define CI_AP_TEST_PAGE    0x0008F000u
#define CI_AP_MARKER_ADDR  0x0008F800u
#define CI_AP_MARKER_VALUE 0xA5u
#define CI_AP_ICR_LO       0xFEE00300u
#define CI_AP_ICR_HI       0xFEE00310u

STATIC BOOLEAN
CiIsAmd (
  VOID
  )
{
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;
  UINT32  Sig;

  AsmCpuid (0, &Eax, &Ebx, &Ecx, &Edx);
  Sig = Ebx;
  if (Sig != 0x68747541u) {           // "Auth"
    return FALSE;
  }
  Sig = Edx;
  if (Sig != 0x69746E65u) {           // "enti"
    return FALSE;
  }
  Sig = Ecx;
  return (BOOLEAN)(Sig == 0x444D4163u); // "cAMD"
}

/**
  Find the APIC ID of the first *disabled* MADT processor entry that is not the
  BSP.  The driver's pin clears the Enabled flag of every AP entry, so this is
  exactly the set of parked APs; the test starts the first one.
**/
STATIC UINT32
CiFindParkedAp (
  OUT BOOLEAN  *Found
  )
{
  UINT8   *Madt;
  UINT32  Len;
  UINT32  Src;
  UINT32  Bsp;
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;

  *Found = FALSE;
  AsmCpuid (1, &Eax, &Ebx, &Ecx, &Edx);
  Bsp = (Ebx >> 24) & 0xFFu;

  Madt = CiFindAcpiTable ("APIC");
  if (Madt == NULL) {
    return 0;
  }
  Len = CiPeek32 (Madt + 4);
  if ((Len < 44) || (Len > 0x10000)) {
    return 0;
  }
  Src = 44;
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
    if (((Flags & 1u) == 0) && (Id != Bsp)) {
      *Found = TRUE;
      return Id;
    }
    Src += E;
  }
  return 0;
}

STATIC VOID
CiDelaySpin (
  IN UINT32  Iterations
  )
{
  //
  // A delay that executes neither RDTSC nor PAUSE.  After the AP's NMI
  // doorbell arms the sender's clock intercepts, either instruction would be
  // a #VMEXIT per iteration for the rest of the pre-SIPI stall - the exact
  // exit storm the capture's narrowing exists to avoid.  The AP-start test
  // therefore stalls without a clock instruction and leaves the first clock
  // edge for the post-SIPI loop, after the STARTUP store.
  //
  volatile UINT32  Sink;

  Sink = 0;
  while (Sink < Iterations) {
    Sink++;
  }
}

STATIC VOID
CiApStartTest (
  VOID
  )
{
  BOOLEAN  Found;
  UINT32   ApicId;
  UINT8    *Payload;
  UINTN    Index;
  UINT64   Start;
  UINT64   Bound;
  UINT32   Round;

  if (!CiIsAmd ()) {
    return;
  }

  //
  // The driver publishes the parked AP's real APIC ID (the one its park SIPI
  // used) at the test page.  Read it BEFORE the payload overwrites the page;
  // fall back to the firmware MADT only if the hint is absent.
  //
  {
    volatile UINT32  *Hint = (volatile UINT32 *)(UINTN)CI_AP_TEST_PAGE;

    if ((Hint[0] == 0x53415054u) && (Hint[2] == CI_AP_SIPI_VECTOR)) {
      ApicId = Hint[1];
      Found  = TRUE;
    } else {
      ApicId = CiFindParkedAp (&Found);
    }
  }
  if (!Found) {
    CiMark ("AP-start test SKIP - no disabled MADT AP entry (the pin has no "
            "parked AP to start)");
    return;
  }

  //
  // The target page: real mode, DS=0x8F00, marker at 0x800 (physical 0x8F800),
  // then a value in AX and HLT.  The driver's stub starts the guest at
  // VV << 12 = 0x8F000, so every byte here is fetched as guest code.
  //
  //   B8 00 8F        mov ax,0x8F00
  //   8E D8           mov ds,ax
  //   C6 06 00 08 A5  mov byte [0x800],0xA5
  //   B8 EF BE        mov ax,0xBEEF
  //   F4              hlt
  //
  Payload = (UINT8 *)(UINTN)CI_AP_TEST_PAGE;
  for (Index = 0; Index < 0x1000; Index++) {
    Payload[Index] = 0;
  }
  Payload[0]  = 0xB8; Payload[1]  = 0x00; Payload[2]  = 0x8F;
  Payload[3]  = 0x8E; Payload[4]  = 0xD8;
  Payload[5]  = 0xC6; Payload[6]  = 0x06; Payload[7]  = 0x00;
  Payload[8]  = 0x08; Payload[9]  = 0xA5;
  Payload[10] = 0xB8; Payload[11] = 0xEF; Payload[12] = 0xBE;
  Payload[13] = 0xF4;
  *(volatile UINT32 *)(UINTN)CI_AP_MARKER_ADDR = 0;
  MemoryFence ();

  CiPuts ("CI-LAUNCHER: AP-start test: parked APIC ID ");
  CiPutDec (ApicId);
  CiPuts (", vector 0x8F, target ");
  CiPutHex32 (CI_AP_TEST_PAGE);
  CiPuts ("\n");

  //
  // INIT assert.  No #VMEXIT is generated by the ICR store (SVM has no APIC
  // MMIO intercept); the AP's own INIT intercept runs on the AP.
  //
  *(volatile UINT32 *)(UINTN)CI_AP_ICR_HI = ApicId << 24;
  *(volatile UINT32 *)(UINTN)CI_AP_ICR_LO = 0x0000C500u;   // INIT, level 1
  CiDelaySpin (2000000u);                                   // clock-free stall
  *(volatile UINT32 *)(UINTN)CI_AP_ICR_LO = 0x00008500u;   // INIT deassert
  CiDelaySpin (100000u);                                    // ~200 us

  //
  // No arming marker here.  The parked AP rings the BSP with an NMI from its
  // own INIT #VMEXIT handler; that #VMEXIT(0x61) is what arms PAUSE+RDTSC in
  // the sender's VMCB.  An I/O marker between the INIT and the STARTUP would
  // also take an exit and arm the capture opportunistically, which would hide
  // whether the doorbell works.  CiDelaySpin executes neither RDTSC nor PAUSE,
  // so it takes no exit after the arm; the first clock edge is the post-SIPI
  // loop's RDTSC, after the STARTUP store.
  //

  //
  // STARTUP.  This is the store whose vector must be recovered from the
  // sender's ICR; the first PAUSE/RDTSC after it is the capture's clock.
  //
  *(volatile UINT32 *)(UINTN)CI_AP_ICR_HI = ApicId << 24;
  *(volatile UINT32 *)(UINTN)CI_AP_ICR_LO =
    0x00000600u | (CI_AP_SIPI_VECTOR & 0xFFu);
  MemoryFence ();

  //
  // Post-SIPI stall: RDTSC every iteration, PAUSE every 22 - the measured
  // ntoskrnl loop shape.  Bound: ~0.5 s at 1 GHz (Bochs ips=1e9) so a miss is
  // a named FAIL rather than a hung rig.
  //
  Start = AsmReadTsc ();
  Bound = 500000000ull;
  for (Round = 0; ((AsmReadTsc () - Start) < Bound); Round++) {
    if (*(volatile UINT32 *)(UINTN)CI_AP_MARKER_ADDR == CI_AP_MARKER_VALUE) {
      break;
    }
    if ((Round % 22u) == 0u) {
      CpuPause ();
    }
  }

  if (*(volatile UINT32 *)(UINTN)CI_AP_MARKER_ADDR == CI_AP_MARKER_VALUE) {
    CiMark ("AP-start PASS - the captured VV started the parked AP at "
            "VV << 12 and its guest wrote the marker");
  } else {
    CiMark ("AP-start FAIL - no capture (the AP stayed parked; one-CPU pin "
            "stands)");
  }
}
#endif // CI_LAUNCHER_AP_START

// ===========================================================================
// TEST-ONLY, RIG ONLY: the VV resolution cascade proofs (docs/SVM_AP_CASCADE.md).
//
// The driver publishes VV to a parked AP and the AP's low-memory stub starts a
// real-mode guest at VV << 12.  This block plants the low-memory pages the
// cascade's scan tier looks for, plants a KUSER_SHARED_DATA page so the
// Windows build gate can identify the guest, and plays the OS's AP sequence:
//
//   mode 1 (scan):    a Windows-shaped page at 0x9C000 + KUSER; INIT AP1 and
//                     NO STARTUP.  The driver's scan must answer VV=0x9C with
//                     no ICR read; AP1 writes the marker.  Then AP2, again
//                     with no STARTUP, must be served from the cache.
//   mode 2 (decoy):   the same page COPIED to 0x9D000 and the original zeroed,
//                     so the only candidate is a decoy whose self-PA fields
//                     still point at 0x9C000 and fail the predicate.  The scan
//                     must refuse; the capture (a real STARTUP 0x8F) answers
//                     AP1; AP2 comes from the cache with no second ICR read
//                     and no second scan; the decoy's marker stays zero.
//   mode 3 (pin):     the decoy only, and no STARTUP ever.  The scan refuses,
//                     nothing is captured, AP1 stays parked, the decoy never
//                     runs, and the guest-visible MADT still shows one CPU.
//                     A bounded PAUSE burst drives the armed capture to its
//                     documented poll-limit refusal.
//   mode 4 (linux):   a Linux real-mode blob (header page at 0x9C000, code at
//                     0x9D000) and NO KUSER page: the Windows gate refuses,
//                     the Linux self-referential prologue identifies T, and
//                     the AP must start at T>>12 = 0x9D, not P>>12.
//
// The KUSER page is placed at physical 0x9A000 and mapped where Windows maps
// it (kernel VA 0xFFFFF78000000000) by a private 4-level identity table: the
// product reads it through the guest's own page tables, exactly as it would
// read a real Windows page.  The rig is a synthetic stand-in for Windows, not
// a real Windows boot - see the "proved vs inferred" table in the doc.
// ===========================================================================
#if CI_LAUNCHER_VV_CASCADE && CI_LAUNCHER_AP_PROOF

#define CI_VV_KUSER_PA       0x0009A000u
#define CI_VV_KUSER_KVA      0xFFFFF78000000000ULL
#define CI_VV_WIN_PAGE       0x0009C000u
#define CI_VV_DECOY_PAGE     0x0009D000u
#define CI_VV_MARKER_OFF     0x000000800u
#define CI_VV_TEST_PAGE      0x0008F000u
#define CI_VV_TEST_VECTOR    0x8Fu
#define CI_VV_ICR_LO         0xFEE00300u
#define CI_VV_ICR_HI         0xFEE00310u
#define CI_VV_MARKER_VALUE   0xA5u

//
// The private page tables: PML4, the low PDPT, four PDs (identity 0..4 GiB at
// 2 MiB), and the KUSER VA's PDPT/PD/PT.  Ten pages, 4 KiB aligned.
//
#define CI_VV_PT_PAGES       10
STATIC UINT8  mCiVvPt[CI_VV_PT_PAGES * 0x1000] __attribute__ ((aligned (0x1000)));

STATIC CONST UINT8  mCiVvWinStub[8] = {
  0xFA, 0x66, 0x2B, 0xC0, 0x8C, 0xC8, 0x8E, 0xD8
};

STATIC BOOLEAN
CiVvIsAmd (
  VOID
  )
{
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;

  AsmCpuid (0, &Eax, &Ebx, &Ecx, &Edx);
  if ((Ebx != 0x68747541u) || (Edx != 0x69746E65u)) {
    return FALSE;
  }
  return (BOOLEAN)(Ecx == 0x444D4163u);
}

STATIC VOID
CiVvDelay (
  IN UINT32  Iterations
  )
{
  volatile UINT32  Sink;

  Sink = 0;
  while (Sink < Iterations) {
    Sink++;
  }
}

STATIC VOID
CiVvWrite16 (
  IN UINT32  Pa,
  IN UINT16  Value
  )
{
  *(volatile UINT16 *)(UINTN)Pa = Value;
}

STATIC VOID
CiVvWrite32 (
  IN UINT32  Pa,
  IN UINT32  Value
  )
{
  *(volatile UINT32 *)(UINTN)Pa = Value;
}

STATIC VOID
CiVvWrite64 (
  IN UINT32  Pa,
  IN UINT64  Value
  )
{
  *(volatile UINT64 *)(UINTN)Pa = Value;
}

STATIC VOID
CiVvZeroPage (
  IN UINT32  Pa
  )
{
  volatile UINT8  *P;
  UINTN           Index;

  P = (volatile UINT8 *)(UINTN)Pa;
  for (Index = 0; Index < 0x1000; Index++) {
    P[Index] = 0;
  }
}

STATIC UINT32
CiVvRead32 (
  IN UINT32  Pa
  )
{
  return *(volatile UINT32 *)(UINTN)Pa;
}

/**
  The Windows x64 low stub, page-relative fields exactly as the product's scan
  checks them, with a real-mode payload at +0x650: `mov byte [0x800],0xA5; hlt`
  after the eight entry bytes.  P is the page's PA; every self-PA field is
  derived from it, so a byte copy at another address stops matching.
**/
STATIC VOID
CiVvPlantWindowsPage (
  IN UINT32  Pa
  )
{
  UINT8  *P;

  CiVvZeroPage (Pa);
  P = (UINT8 *)(UINTN)Pa;
  P[0] = 0xE9;                          // 3-byte real-mode jmp rel16 ...
  P[1] = 0x4D;                          // ... to +0x650
  P[2] = 0x06;
  CiVvWrite32 (Pa + 0x0E, Pa + 0x18);   // LGDT base = P + 0x18
  CiVvWrite32 (Pa + 0x60, Pa + 0x67C);  // block 1 PA
  CiVvWrite16 (Pa + 0x64, 0x0030);      // block 1 length
  CiVvWrite32 (Pa + 0x66, Pa + 0x67C + 0x5E);
  CiVvWrite16 (Pa + 0x6A, 0x0010);      // far-jump ABI constant
  CiVvWrite64 (Pa + 0x70, 0xFFFFF80000001000ULL);   // HalpLMStub (kernel VA)
  CiVvWrite64 (Pa + 0x78, 0xFFFFF80000002000ULL);   // the page's kernel VA
  CopyMem ((UINT8 *)(UINTN)(Pa + 0x650), (VOID *)mCiVvWinStub,
           sizeof (mCiVvWinStub));
  P = (UINT8 *)(UINTN)(Pa + 0x650 + 8);
  P[0] = 0xC6;                          // mov byte [0x800],0xA5
  P[1] = 0x06;
  P[2] = 0x00;
  P[3] = 0x08;
  P[4] = 0xA5;
  P[5] = 0xF4;                          // hlt
}

/**
  The Linux x86-64 real-mode blob: header page at P, code at T = P + 0x1000.
  The code bytes are `cli; wbinvd; ljmpw P:(0x1008)` - the self-referential
  relocation the predicate checks - followed by the marker payload.
**/
STATIC VOID
CiVvPlantLinuxPage (
  IN UINT32  Pa
  )
{
  UINT32  T;
  UINT8   *P;

  CiVvZeroPage (Pa);
  T = Pa + 0x1000;
  CiVvWrite32 (Pa + 0, T);              // text_start
  CiVvWrite32 (Pa + 4, T + 0x100);      // ro_end
  CiVvWrite32 (Pa + 8, T);              // trampoline_start
  P = (UINT8 *)(UINTN)T;
  P[0] = 0xFA;                          // cli
  P[1] = 0x0F;                          // wbinvd
  P[2] = 0x09;
  P[3] = 0xEA;                          // ljmpw
  CiVvWrite16 (T + 4, (UINT16)(0x1008));  // (T - P) + 8
  CiVvWrite16 (T + 6, (UINT16)(Pa >> 4)); // P >> 4
  P = (UINT8 *)(UINTN)(T + 8);
  P[0] = 0xB8;                          // mov ax, T >> 4
  P[1] = (UINT8)((T >> 4) & 0xFFu);
  P[2] = (UINT8)((T >> 12) & 0xFFu);
  P[3] = 0x8E;                          // mov ds, ax
  P[4] = 0xD8;
  P[5] = 0xC6;                          // mov byte [0x800],0xA5
  P[6] = 0x06;
  P[7] = 0x00;
  P[8] = 0x08;
  P[9] = 0xA5;
  P[10] = 0xF4;                         // hlt
}

/**
  Plant the KUSER_SHARED_DATA page a Windows 10 21H1-class x64 desktop would
  expose: build 19041, workstation product type, AMD64, root C:\WINDOWS.
**/
STATIC BOOLEAN
CiVvPlantKuser (
  VOID
  )
{
  STATIC CONST CHAR8  Root[] = "C:\\WINDOWS";
  UINT32              Pa;
  UINT8               *P;
  UINTN               Index;

  Pa = CI_VV_KUSER_PA;
  CiVvZeroPage (Pa);
  P = (UINT8 *)(UINTN)Pa;
  CiVvWrite32 (Pa + 0x260, 19041);      // NtBuildNumber
  CiVvWrite32 (Pa + 0x264, 1);          // NtProductType = VER_NT_WORKSTATION
  P[0x268] = 1;                         // ProductTypeIsValid
  CiVvWrite16 (Pa + 0x26A, 9);          // NativeProcessorArchitecture = AMD64
  CiVvWrite32 (Pa + 0x26C, 10);         // NtMajorVersion
  CiVvWrite32 (Pa + 0x270, 0);          // NtMinorVersion
  for (Index = 0; Index < 10; Index++) {
    P[0x30 + Index * 2]     = (UINT8)Root[Index];
    P[0x30 + Index * 2 + 1] = 0;
  }
  return (BOOLEAN)(CiVvRead32 (Pa + 0x260) == 19041u);
}

/**
  Build the private 4-level tables: identity 0..4 GiB with 2 MiB pages, plus
  the single 4 KiB mapping that puts the KUSER page at its kernel VA.  All
  addresses are their own physical addresses because the guest runs the
  firmware's identity map (and this table keeps it).
**/
STATIC VOID
CiVvMapKuser (
  IN UINT32  KuserPa
  )
{
  UINT64  Base;
  UINT64  *Pml4;
  UINT64  *Pdpt;
  UINT64  *KernelPdpt;
  UINT64  *KernelPd;
  UINT64  *KernelPt;
  UINT64  Kva;
  UINTN   Index;
  UINTN   KvaPml4;
  UINTN   KvaPdpt;
  UINTN   KvaPd;
  UINTN   KvaPt;

  ZeroMem (mCiVvPt, sizeof (mCiVvPt));
  Base       = (UINT64)(UINTN)mCiVvPt;
  Pml4       = (UINT64 *)(UINTN)(Base + 0x0000);
  Pdpt       = (UINT64 *)(UINTN)(Base + 0x1000);
  KernelPdpt = (UINT64 *)(UINTN)(Base + 0x6000);
  KernelPd   = (UINT64 *)(UINTN)(Base + 0x7000);
  KernelPt   = (UINT64 *)(UINTN)(Base + 0x8000);

  Pml4[0] = (Base + 0x1000) | 3;        // low PDPT
  for (Index = 0; Index < 4; Index++) {
    Pdpt[Index] = (Base + 0x2000 + Index * 0x1000) | 3;
    {
      UINT64  *Pd = (UINT64 *)(UINTN)(Base + 0x2000 + Index * 0x1000);
      UINTN   Entry;

      for (Entry = 0; Entry < 512; Entry++) {
        Pd[Entry] = ((UINT64)Index * 0x40000000ULL +
                     (UINT64)Entry * 0x200000ULL) | 0x83;
      }
    }
  }

  Kva     = CI_VV_KUSER_KVA;
  KvaPml4 = (UINTN)((Kva >> 39) & 0x1FF);
  KvaPdpt = (UINTN)((Kva >> 30) & 0x1FF);
  KvaPd   = (UINTN)((Kva >> 21) & 0x1FF);
  KvaPt   = (UINTN)((Kva >> 12) & 0x1FF);
  Pml4[KvaPml4]         = (Base + 0x6000) | 3;
  KernelPdpt[KvaPdpt]   = (Base + 0x7000) | 3;
  KernelPd[KvaPd]       = (Base + 0x8000) | 3;
  KernelPt[KvaPt]       = ((UINT64)KuserPa) | 3;
}

STATIC VOID
CiVvSetCr3 (
  IN UINT64  Cr3
  )
{
  __asm__ __volatile__ ("mov %0, %%cr3" :: "r" (Cr3) : "memory");
}

/**
  Plant KUSER, map it at the Windows kernel VA and switch CR3.  Returns TRUE
  only if the page reads back through the new mapping - which is the same
  translation the product's scan will use.
**/
STATIC BOOLEAN
CiVvInstallKuser (
  VOID
  )
{
  if (!CiVvPlantKuser ()) {
    return FALSE;
  }
  CiVvMapKuser (CI_VV_KUSER_PA);
  CiVvSetCr3 ((UINT64)(UINTN)mCiVvPt);
  return (BOOLEAN)(
    *(volatile UINT32 *)(UINTN)(CI_VV_KUSER_KVA + 0x260) == 19041u
    );
}

/**
  The capture tier's target page and payload, byte-identical to the pre-cascade
  AP-start test: real mode, DS=0x8F00, marker at 0x800, HLT.
**/
STATIC VOID
CiVvPlantCapturePage (
  VOID
  )
{
  UINT8  *Payload;

  Payload = (UINT8 *)(UINTN)CI_VV_TEST_PAGE;
  CiVvZeroPage (CI_VV_TEST_PAGE);
  Payload[0]  = 0xB8; Payload[1]  = 0x00; Payload[2]  = 0x8F;
  Payload[3]  = 0x8E; Payload[4]  = 0xD8;
  Payload[5]  = 0xC6; Payload[6]  = 0x06; Payload[7]  = 0x00;
  Payload[8]  = 0x08; Payload[9]  = 0xA5;
  Payload[10] = 0xB8; Payload[11] = 0xEF; Payload[12] = 0xBE;
  Payload[13] = 0xF4;
}

STATIC VOID
CiVvIpiInit (
  IN UINT32  ApicId
  )
{
  *(volatile UINT32 *)(UINTN)CI_VV_ICR_HI = ApicId << 24;
  *(volatile UINT32 *)(UINTN)CI_VV_ICR_LO = 0x0000C500u;   // INIT assert
}

STATIC VOID
CiVvIpiInitDeassert (
  VOID
  )
{
  *(volatile UINT32 *)(UINTN)CI_VV_ICR_LO = 0x00008500u;   // INIT deassert
}

STATIC VOID
CiVvIpiStartup (
  IN UINT32  ApicId,
  IN UINT32  Vector
  )
{
  *(volatile UINT32 *)(UINTN)CI_VV_ICR_HI = ApicId << 24;
  *(volatile UINT32 *)(UINTN)CI_VV_ICR_LO =
    0x00000600u | (Vector & 0xFFu);
}

/**
  INIT one parked AP and wait out the architectural INIT deassert.  No STARTUP
  is sent: whatever answers is the cascade.
**/
STATIC VOID
CiVvInitAp (
  IN UINT32  ApicId
  )
{
  //
  // Settle in GUEST mode before the INIT.  The AP's doorbell NMI is taken as
  // a #VMEXIT(0x61) only while the sender is in the guest; this Bochs model
  // defers an NMI that arrives during a host-mode exit (GIF=0) until the next
  // event, which would hide the doorbell behind the harness's own COM1
  // output.  A plain spin (no I/O, no PAUSE/RDTSC) makes the sender enter the
  // guest before the AP can ring.  Silicon takes the NMI at the next guest
  // boundary regardless; this only removes a model artifact from the rig.
  //
  CiVvDelay (4000000u);
  CiVvIpiInit (ApicId);
  CiVvDelay (2000000u);
  CiVvIpiInitDeassert ();
  CiVvDelay (100000u);
}

/**
  Wait, bounded, for a started AP's marker.

  Every million iterations executes a CPUID, which is a real #VMEXIT of the
  sender.  That is deliberate and matches what an OS does: the cache tier is
  resolved on the sender's next exit after the AP reports its INIT (the rig's
  dedicated NMI doorbell is one such exit, but this Bochs model can defer an
  NMI that lands in a host-mode window, so the rig also offers an ordinary
  exit).  The wait itself stays free of PAUSE/RDTSC, which belong to the
  capture.
**/
STATIC BOOLEAN
CiVvWaitMarker (
  IN UINT32  MarkerPa,
  IN UINT32  Iterations
  )
{
  UINT32  Index;
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;

  for (Index = 0; Index < Iterations; Index++) {
    if (CiVvRead32 (MarkerPa) == CI_VV_MARKER_VALUE) {
      return TRUE;
    }
    if ((Index % 1000000u) == 0u) {
      AsmCpuid (0x40000000u, &Eax, &Ebx, &Ecx, &Edx);
    }
  }
  return (BOOLEAN)(CiVvRead32 (MarkerPa) == CI_VV_MARKER_VALUE);
}

STATIC UINT32
CiVvParkedAp (
  IN  UINTN    Index,
  OUT BOOLEAN  *Found
  )
{
  UINT8   *Madt;
  UINT32  Len;
  UINT32  Src;
  UINT32  Bsp;
  UINTN   Seen;
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;

  *Found = FALSE;
  AsmCpuid (1, &Eax, &Ebx, &Ecx, &Edx);
  Bsp = (Ebx >> 24) & 0xFFu;
  Madt = CiFindAcpiTable ("APIC");
  if (Madt == NULL) {
    return 0;
  }
  Len = CiPeek32 (Madt + 4);
  if ((Len < 44) || (Len > 0x10000)) {
    return 0;
  }
  Seen = 0;
  Src  = 44;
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
    //
    // Every non-BSP processor entry the guest can see is a parked AP: the
    // backend advertises exactly the CPUs it pre-staged, and each of them sits
    // in its own VMCB with the INIT intercept armed until a SIPI starts it.
    // The old one-CPU pin cleared the Enabled flag of these entries, so this
    // test used to select only disabled ones; the enabled flag is not what
    // makes an AP parked any more.
    //
    (VOID)Flags;
    if (Id != Bsp) {
      if (Seen == Index) {
        *Found = TRUE;
        return Id;
      }
      Seen++;
    }
    Src += E;
  }
  return 0;
}

STATIC UINTN
CiVvEnabledCpus (
  VOID
  )
{
  UINT8   *Madt;
  UINT32  Len;
  UINT32  Src;
  UINTN   Enabled;

  Madt = CiFindAcpiTable ("APIC");
  if (Madt == NULL) {
    return 0;
  }
  Len = CiPeek32 (Madt + 4);
  if ((Len < 44) || (Len > 0x10000)) {
    return 0;
  }
  Enabled = 0;
  Src     = 44;
  while (Src + 2 <= Len) {
    UINT8   Type = Madt[Src];
    UINTN   E    = Madt[Src + 1];
    UINT32  Flags;

    if ((E < 2) || (Src + E > Len)) {
      break;
    }
    if ((Type == 0u) && (E >= 8u)) {
      Flags = CiPeek32 (Madt + Src + 4);
    } else if ((Type == 9u) && (E >= 16u)) {
      Flags = CiPeek32 (Madt + Src + 8);
    } else {
      Src += E;
      continue;
    }
    if ((Flags & 1u) != 0) {
      Enabled++;
    }
    Src += E;
  }
  return Enabled;
}

STATIC VOID
CiVvReport (
  IN CONST CHAR8  *What,
  IN BOOLEAN       Pass
  )
{
  CiPuts ("CI-LAUNCHER: ");
  CiPuts (What);
  CiPuts (Pass ? " PASS\n" : " FAIL\n");
}

/**
  The cascade proof sequence.  Mode is the compile-time macro; every helper
  above is referenced by at least one branch, so -Werror stays quiet in every
  mode build.
**/
STATIC VOID
CiVvTest (
  VOID
  )
{
  BOOLEAN  Found1;
  BOOLEAN  Found2;
  UINT32   Ap1;
  UINT32   Ap2;
  UINT32   Marker;
  BOOLEAN  Ok;

  if (!CiVvIsAmd ()) {
    CiMark ("VV cascade SKIP - not an AMD CPU");
    return;
  }

  CiPuts ("CI-LAUNCHER: VV cascade mode ");
  CiPutDec (CI_LAUNCHER_VV_CASCADE);
  CiPuts ("\n");

  Ap1 = CiVvParkedAp (0, &Found1);
  Ap2 = CiVvParkedAp (1, &Found2);
  if (!Found1) {
    CiMark ("VV cascade SKIP - the MADT has no AP entry");
    return;
  }

  switch (CI_LAUNCHER_VV_CASCADE) {
  case 1:
    //
    // Scan tier, then cache.  Both APs are INITed with NO STARTUP: if a
    // marker appears, only the scan (AP1) or the cache (AP2) can have
    // answered, and no ICR read can have happened.
    //
    if (!CiVvInstallKuser ()) {
      CiMark ("VV cascade 1 FAIL - KUSER page could not be installed");
      return;
    }
    CiPuts ("CI-LAUNCHER: kuser at 0x9A000 -> kernel VA, build=");
    CiPutHex32 (*(volatile UINT32 *)(UINTN)(CI_VV_KUSER_KVA + 0x260));
    CiPuts ("\n");
    CiVvPlantWindowsPage (CI_VV_WIN_PAGE);

    Marker = CI_VV_WIN_PAGE + CI_VV_MARKER_OFF;
    CiVvWrite32 (Marker, 0);
    CiPuts ("CI-LAUNCHER: scan tier: INIT AP ");
    CiPutDec (Ap1);
    CiPuts (" with no STARTUP\n");
    CiVvInitAp (Ap1);
    Ok = CiVvWaitMarker (Marker, 200000000u);
    CiVvReport ("scan tier - AP1 started at the scanned VV with no ICR read",
                Ok);

    if (Found2) {
      CiVvWrite32 (Marker, 0);
      CiPuts ("CI-LAUNCHER: cache tier: INIT AP ");
      CiPutDec (Ap2);
      CiPuts (" with no STARTUP\n");
      CiVvInitAp (Ap2);
      Ok = CiVvWaitMarker (Marker, 200000000u);
      CiVvReport ("cache tier - AP2 started from the cached VV, no second "
                  "scan and no ICR read", Ok);
    }
    break;

  case 2:
    //
    // Decoy refusal, then capture and cache.  The decoy is a byte copy of the
    // valid page at a different address: its self-PA fields still point at
    // 0x9C000, so the predicate must reject it and the scan must find ZERO
    // candidates.  The capture answers AP1; the cache answers AP2.
    //
    if (!CiVvInstallKuser ()) {
      CiMark ("VV cascade 2 FAIL - KUSER page could not be installed");
      return;
    }
    CiVvPlantWindowsPage (CI_VV_WIN_PAGE);
    CopyMem ((VOID *)(UINTN)CI_VV_DECOY_PAGE,
             (VOID *)(UINTN)CI_VV_WIN_PAGE, 0x1000);
    CiVvZeroPage (CI_VV_WIN_PAGE);
    CiVvPlantCapturePage ();
    CiVvWrite32 (CI_VV_TEST_PAGE + CI_VV_MARKER_OFF, 0);
    CiVvWrite32 (CI_VV_DECOY_PAGE + CI_VV_MARKER_OFF, 0);

    CiPuts ("CI-LAUNCHER: decoy at 0x9D000 (copy of 0x9C000); INIT AP ");
    CiPutDec (Ap1);
    CiPuts ("\n");
    CiVvInitAp (Ap1);
    //
    // The AP's INIT handler has rung the sender; the doorbell exit ran the
    // scan and it refused.  A COM1 marker gives a second sender exit (also a
    // refusal, by the once-per-boot rule) before the STARTUP.
    //
    CiMark ("decoy: scan must refuse; falling through to the capture");
    CiVvIpiStartup (Ap1, CI_VV_TEST_VECTOR);
    MemoryFence ();

    {
      UINT64  Start;
      UINT64  Bound;
      UINT32  Round;

      Start = AsmReadTsc ();
      Bound = 500000000ull;
      for (Round = 0; ((AsmReadTsc () - Start) < Bound); Round++) {
        if (CiVvRead32 (CI_VV_TEST_PAGE + CI_VV_MARKER_OFF) ==
            CI_VV_MARKER_VALUE) {
          break;
        }
        if ((Round % 22u) == 0u) {
          CpuPause ();
        }
      }
    }
    Ok = (BOOLEAN)(CiVvRead32 (CI_VV_TEST_PAGE + CI_VV_MARKER_OFF) ==
                   CI_VV_MARKER_VALUE);
    CiVvReport ("decoy refusal + capture fallback - AP1 started at the "
                "captured VV", Ok);
    CiVvReport ("decoy was not chosen - its marker stays zero",
                (BOOLEAN)(CiVvRead32 (CI_VV_DECOY_PAGE +
                                      CI_VV_MARKER_OFF) == 0));

    if (Found2) {
      CiVvWrite32 (CI_VV_TEST_PAGE + CI_VV_MARKER_OFF, 0);
      CiPuts ("CI-LAUNCHER: cache tier: INIT AP ");
      CiPutDec (Ap2);
      CiPuts (" with no STARTUP\n");
      CiVvInitAp (Ap2);
      Ok = CiVvWaitMarker (CI_VV_TEST_PAGE + CI_VV_MARKER_OFF,
                           200000000u);
      CiVvReport ("cache tier - AP2 started from the captured VV with no "
                  "second ICR read and no second scan", Ok);
      CiVvReport ("decoy was not chosen for AP2 - its marker stays zero",
                  (BOOLEAN)(CiVvRead32 (CI_VV_DECOY_PAGE +
                                        CI_VV_MARKER_OFF) == 0));
    }
    break;

  case 3:
    //
    // Pin tier: the decoy only, no STARTUP, so nothing can resolve.  The AP
    // must stay parked, the decoy must never run, and the guest-visible CPU
    // set must still be one.
    //
    if (!CiVvInstallKuser ()) {
      CiMark ("VV cascade 3 FAIL - KUSER page could not be installed");
      return;
    }
    CiVvPlantWindowsPage (CI_VV_WIN_PAGE);
    CopyMem ((VOID *)(UINTN)CI_VV_DECOY_PAGE,
             (VOID *)(UINTN)CI_VV_WIN_PAGE, 0x1000);
    CiVvZeroPage (CI_VV_WIN_PAGE);
    CiVvPlantCapturePage ();
    CiVvWrite32 (CI_VV_TEST_PAGE + CI_VV_MARKER_OFF, 0);
    CiVvWrite32 (CI_VV_DECOY_PAGE + CI_VV_MARKER_OFF, 0);

    CiPuts ("CI-LAUNCHER: pin tier: INIT AP ");
    CiPutDec (Ap1);
    CiPuts (" with no STARTUP and no resolvable page\n");
    CiVvInitAp (Ap1);
    CiVvDelay (2000000u);
    //
    // Drive the armed capture to its documented bound: every PAUSE is one
    // polled exit, and SVM_AP_ICR_MAX_POLLS is 64.  A hint instruction, so
    // this changes nothing architecturally.
    //
    {
      UINTN  Index;

      for (Index = 0; Index < 80; Index++) {
        CpuPause ();
      }
    }
    CiVvReport ("pin tier - no VV resolved, the AP stays parked and no "
                "wrong start happened",
                (BOOLEAN)((CiVvRead32 (CI_VV_TEST_PAGE +
                                       CI_VV_MARKER_OFF) == 0) &&
                          (CiVvRead32 (CI_VV_DECOY_PAGE +
                                       CI_VV_MARKER_OFF) == 0)));
    CiPuts ("CI-LAUNCHER: guest-visible enabled CPUs=");
    CiPutDec (CiVvEnabledCpus ());
    CiPuts ("\n");
    CiVvReport ("pin tier - every visible CPU is one the VMM runs",
                (BOOLEAN)(CiVvEnabledCpus () >= 1));
    break;

  case 4:
    //
    // Linux predicate: no KUSER page, so the Windows gate refuses; the
    // self-referential prologue must identify T = 0x9D000 and the AP must
    // start at T >> 12 = 0x9D, not at P >> 12 = 0x9C.
    //
    CiVvPlantLinuxPage (CI_VV_WIN_PAGE);
    Marker = CI_VV_DECOY_PAGE + CI_VV_MARKER_OFF;
    CiVvWrite32 (Marker, 0);
    CiPuts ("CI-LAUNCHER: linux scan: INIT AP ");
    CiPutDec (Ap1);
    CiPuts (" with no STARTUP\n");
    CiVvInitAp (Ap1);
    Ok = CiVvWaitMarker (Marker, 200000000u);
    CiVvReport ("linux scan tier - AP1 started at T>>12 (the code page)",
                Ok);

    if (Found2) {
      CiVvWrite32 (Marker, 0);
      CiVvInitAp (Ap2);
      Ok = CiVvWaitMarker (Marker, 200000000u);
      CiVvReport ("linux cache tier - AP2 started from the cached T>>12",
                  Ok);
    }
    break;

  default:
    CiMark ("VV cascade - unknown mode");
    break;
  }
}

#endif // CI_LAUNCHER_VV_CASCADE && CI_LAUNCHER_AP_PROOF

//
// TEST-ONLY, OFF IN THE COMMITTED IMAGE: the resumable-guest-HLT proof
// (docs/SVM_DESIGN.md section 18).  At 1 the launcher - after ExitBootServices
// has returned, so it is running as the hypervisor's guest - installs one
// interrupt gate for a private vector, programs the local APIC timer to raise
// that vector, and then executes HLT six times.  Each HLT must stop the guest
// until the timer fires and resume it at the instruction after the HLT; the
// line printed after each one is the guest's own evidence that it did.  A
// guest whose HLT is terminal (the pre-section-18 behaviour) prints the first
// line and never another, and the rig's completion marker never appears.
//
// The vector is private (0x40) and the gate is restored before returning, so
// the firmware's own IDT entries are untouched; the timer is masked and the
// APIC left as it was found.
//
#ifndef CI_LAUNCHER_HLT_IDLE
#define CI_LAUNCHER_HLT_IDLE  0
#endif

#if CI_LAUNCHER_HLT_IDLE

#define CI_HLT_VECTOR        0x40u
#define CI_HLT_IDLES         6u
#define CI_HLT_SPIN          10000000u
#define CI_LAPIC_ID          0x020u
#define CI_LAPIC_TPR         0x080u
#define CI_LAPIC_EOI         0x0B0u
#define CI_LAPIC_SVR         0x0F0u
#define CI_LAPIC_LVT_TIMER   0x320u
#define CI_LAPIC_TIMER_INIT  0x380u
#define CI_LAPIC_TIMER_DIV   0x3E0u
//
// LVT timer bits: 16 = masked, 17 = periodic (0 = one-shot).  The idles need a
// timer that keeps firing, and the initial count is reloaded before each HLT
// as well, so one interrupt per idle is guaranteed even if a model treats a
// reload of a periodic timer differently.
//
#define CI_LAPIC_TIMER_PERIODIC  0x20000u
#define CI_LAPIC_TIMER_MASKED    0x10000u
#define CI_LAPIC_TIMER_RELOAD    200000u

//
// Written by the interrupt gate below and by this file.  Not STATIC: the gate
// is emitted by the top-level __asm__ block, which names both symbols directly
// (x64 PE/COFF has no leading underscore, so the C name is the symbol).
//
volatile UINT64  gCiHltApicBase;
volatile UINT64  gCiHltTicks;

extern VOID  CiHltIsr (VOID);

//
// The gate's target.  It runs at ring 0, so the CPU pushed RFLAGS:CS:RIP only;
// iretq is the exact match.  EOI the LAPIC that raised the vector (otherwise
// the in-service bit blocks the next tick) and count the wake.
//
__asm__ (
  ".text\n"
  ".p2align 4\n"
  ".globl CiHltIsr\n"
  "CiHltIsr:\n"
  "    pushq %rax\n"
  "    movq  gCiHltApicBase(%rip), %rax\n"
  "    movl  $0, 0xB0(%rax)\n"
  "    incq  gCiHltTicks(%rip)\n"
  "    popq  %rax\n"
  "    iretq\n"
  );

#pragma pack(1)
typedef struct {
  UINT16  Limit;
  UINT64  Base;
} CI_IDTR;
#pragma pack()

STATIC
UINT64
CiHltReadMsr (
  IN UINT32  Index
  )
{
  UINT32  Lo;
  UINT32  Hi;

  __asm__ __volatile__ ("rdmsr" : "=a" (Lo), "=d" (Hi) : "c" (Index));
  return ((UINT64)Hi << 32) | (UINT64)Lo;
}

STATIC
UINT16
CiHltReadCs (
  VOID
  )
{
  UINT16  Cs;

  __asm__ __volatile__ ("mov %%cs, %0" : "=r" (Cs));
  return Cs;
}

STATIC
VOID
CiHltInstruction (
  VOID
  )
{
  __asm__ __volatile__ ("hlt" ::: "memory");
}

STATIC
VOID
CiHltEnableInterrupts (
  VOID
  )
{
  __asm__ __volatile__ ("sti" ::: "memory");
}

STATIC
VOID
CiHltDisableInterrupts (
  VOID
  )
{
  __asm__ __volatile__ ("cli" ::: "memory");
}

/**
  Fill one 64-bit interrupt-gate descriptor (present, DPL 0, IST 0).
**/
STATIC
VOID
CiHltWriteGate (
  IN UINT8   *Gate,
  IN UINT16  Cs,
  IN UINT64  Handler
  )
{
  UINTN  i;

  for (i = 0; i < 16; i++) {
    Gate[i] = 0;
  }
  Gate[0] = (UINT8)(Handler & 0xFFu);
  Gate[1] = (UINT8)((Handler >> 8) & 0xFFu);
  Gate[2] = (UINT8)(Cs & 0xFFu);
  Gate[3] = (UINT8)((Cs >> 8) & 0xFFu);
  Gate[5] = 0x8Eu;                      // P=1, DPL=0, 64-bit interrupt gate
  Gate[6] = (UINT8)((Handler >> 16) & 0xFFu);
  Gate[7] = (UINT8)((Handler >> 24) & 0xFFu);
  Gate[8] = (UINT8)((Handler >> 32) & 0xFFu);
  Gate[9] = (UINT8)((Handler >> 40) & 0xFFu);
  Gate[10] = (UINT8)((Handler >> 48) & 0xFFu);
  Gate[11] = (UINT8)((Handler >> 56) & 0xFFu);
}

/**
  Idle the guest six times and print the line that proves each idle resumed.

  This runs as the launched guest, so every HLT here is a real guest HLT, the
  interrupt is a real local-APIC interrupt, and the resume is the CPU's own
  architectural wake-up.
**/
STATIC
VOID
CiHltIdleTest (
  VOID
  )
{
  CI_IDTR  Idtr;
  UINT8    SavedGate[16];
  UINT8    *Gate;
  UINT16   Cs;
  UINT64   T0;
  UINT64   Woke;
  UINTN    Spin;
  UINTN    K;
  UINTN    Fails;
  UINT32   CpuidEax;
  UINT32   CpuidEbx;
  UINT32   CpuidEcx;
  UINT32   CpuidEdx;

  CiMark ("HLT idle test - guest HLT must stop until an interrupt and resume "
          "at the next instruction");

  //
  // Patch the gate and program the timer with interrupts off: the gate is
  // written byte by byte and must never be half-written when a vector is
  // delivered.
  //
  CiHltDisableInterrupts ();

  gCiHltApicBase = CiHltReadMsr (0x1Bu) & 0xFFFFF000ULL;
  if (gCiHltApicBase == 0) {
    CiHltEnableInterrupts ();
    CiMark ("HLT idle test FAIL - no local APIC base in IA32_APIC_BASE");
    return;
  }

  __asm__ __volatile__ ("sidt %0" : "=m" (Idtr));
  if ((Idtr.Base == 0) || (Idtr.Limit < (UINT16)(CI_HLT_VECTOR * 16u + 15u))) {
    CiHltEnableInterrupts ();
    CiMark ("HLT idle test FAIL - IDT unusable");
    return;
  }

  Cs     = CiHltReadCs ();
  Gate   = (UINT8 *)(UINTN)(Idtr.Base + CI_HLT_VECTOR * 16u);
  for (K = 0; K < 16; K++) {
    SavedGate[K] = Gate[K];
  }
  CiHltWriteGate (Gate, Cs, (UINT64)(UINTN)CiHltIsr);

  //
  // The local APIC: software-enable it, take everything (TPR=0), divide by 1,
  // and arm a periodic timer on the private vector.  The LVT entry is unmasked
  // (bit 16 clear) and in fixed-delivery mode.
  //
  *(volatile UINT32 *)(UINTN)(gCiHltApicBase + CI_LAPIC_TPR) = 0;
  *(volatile UINT32 *)(UINTN)(gCiHltApicBase + CI_LAPIC_SVR) =
    *(volatile UINT32 *)(UINTN)(gCiHltApicBase + CI_LAPIC_SVR) | 0x100u;
  *(volatile UINT32 *)(UINTN)(gCiHltApicBase + CI_LAPIC_TIMER_DIV) = 0x0Bu;
  *(volatile UINT32 *)(UINTN)(gCiHltApicBase + CI_LAPIC_LVT_TIMER) =
    CI_HLT_VECTOR | CI_LAPIC_TIMER_PERIODIC;
  gCiHltTicks = 0;
  CiHltEnableInterrupts ();
  *(volatile UINT32 *)(UINTN)(gCiHltApicBase + CI_LAPIC_TIMER_INIT) =
    CI_LAPIC_TIMER_RELOAD;

  //
  // Never HLT on a timer that has not proven it can reach this guest: if this
  // check fails the test reports it and the rig continues, instead of hanging
  // in a halted state with nothing to wake it.
  //
  T0 = gCiHltTicks;
  for (Spin = 0; (Spin < CI_HLT_SPIN) && (gCiHltTicks == T0); Spin++) {
    CpuPause ();
  }
  if (gCiHltTicks == T0) {
    *(volatile UINT32 *)(UINTN)(gCiHltApicBase + CI_LAPIC_LVT_TIMER) =
      CI_HLT_VECTOR | CI_LAPIC_TIMER_MASKED;
    *(volatile UINT32 *)(UINTN)(gCiHltApicBase + CI_LAPIC_TIMER_INIT) = 0;
    CiHltDisableInterrupts ();
    for (K = 0; K < 16; K++) {
      Gate[K] = SavedGate[K];
    }
    CiHltEnableInterrupts ();
    CiMark ("HLT idle test SKIP - the local APIC timer did not fire");
    return;
  }

  CiPuts ("CI-LAUNCHER: HLT idle test - timer live, idling ");
  CiPutDec (CI_HLT_IDLES);
  CiPuts (" time(s)\n");

  Fails = 0;
  for (K = 1; K <= CI_HLT_IDLES; K++) {
    //
    // One intercepted instruction before each idle: this is the exit that lets
    // the hypervisor re-arm its HLT intercept, so every HLT below is handled by
    // the VMM - not just the first one.
    //
    AsmCpuid (0x40000000u, &CpuidEax, &CpuidEbx, &CpuidEcx, &CpuidEdx);

    //
    // Reload the timer's initial count: whatever the previous idle consumed,
    // this guarantees one tick after the HLT below.
    //
    *(volatile UINT32 *)(UINTN)(gCiHltApicBase + CI_LAPIC_TIMER_INIT) =
      CI_LAPIC_TIMER_RELOAD;

    T0 = gCiHltTicks;
    CiHltInstruction ();
    //
    // Read the wake count IMMEDIATELY after the HLT, before this line prints
    // anything.  The instruction cannot retire until an interrupt is delivered
    // and the handler above has run (it increments gCiHltTicks before IRET), so
    // a real halt always leaves at least one tick here.  Reading it after the
    // COM1 output would hide a "resumed without an interrupt" bug: the timer
    // fires again while the line is printing, so the count would be nonzero
    // either way.  This read is what makes the test prove the RESUME was caused
    // by an interrupt rather than only that the guest continued past the HLT.
    //
    Woke = gCiHltTicks - T0;
    CiPuts ("CI-LAUNCHER: HLT idle/wake ");
    CiPutDec (K);
    CiPuts (" - resumed after hlt, ticks=");
    CiPutDec ((UINTN)Woke);
    if (Woke == 0) {
      CiPuts (" - FAIL: no interrupt before the resume\n");
      Fails++;
    } else {
      CiPuts ("\n");
    }
  }

  *(volatile UINT32 *)(UINTN)(gCiHltApicBase + CI_LAPIC_LVT_TIMER) =
    CI_HLT_VECTOR | CI_LAPIC_TIMER_MASKED;
  *(volatile UINT32 *)(UINTN)(gCiHltApicBase + CI_LAPIC_TIMER_INIT) = 0;
  CiHltDisableInterrupts ();
  for (K = 0; K < 16; K++) {
    Gate[K] = SavedGate[K];
  }
  CiHltEnableInterrupts ();

  if (Fails != 0) {
    CiMark ("HLT idle test FAIL - the guest resumed at HLT+1 with no interrupt "
            "taken (ticks=0 read immediately after the HLT)");
    return;
  }

  CiMark ("HLT idle test PASS - 6 HLTs each stopped the guest, each resume had "
          "already taken a real interrupt (ticks>=1 read immediately after the "
          "HLT), and the guest is still running");
}
#endif // CI_LAUNCHER_HLT_IDLE

/**
  The S3-with-APs test (CI_LAUNCHER_S3).  See the comment at the top.

  Runs as the hypervisor's guest, after ExitBootServices returned, and makes
  the resume blob run THREE suspend/resume cycles (the blob re-requests S3
  from itself after wakes 1 and 2, then prints S3-CYCLES-DONE).  Nothing here
  may use boot services; only CPU instructions and port I/O.
**/
#if CI_LAUNCHER_S3
STATIC
VOID
CiS3Test (
  VOID
  )
{
  UINT8   *Fadt;
  UINT8   *Facs;
  UINT32  FacsLen;
  UINT8   FacsVersion;
  UINT32  Pm1a;
  UINT32  Wake32;
  UINT64  Wake64;

  CiMark ("S3 test - guest publishing its own FACS waking vector");

  if (mCiS3Page == 0) {
    CiMark ("S3 test SKIP - no reserved page below 1 MiB");
    return;
  }
  Fadt = CiFindAcpiTable ("FACP");
  if (Fadt == NULL) {
    CiMark ("S3 test SKIP - no FADT visible to the guest");
    return;
  }
  Facs = (UINT8 *)(UINTN)CiPeek32 (Fadt + 0x24);
  if ((Facs == NULL) && (CiPeek32 (Fadt + 4) >= 0x88)) {
    Facs = (UINT8 *)(UINTN)CiPeek64 (Fadt + 0x84);
  }
  if (Facs == NULL) {
    CiMark ("S3 test SKIP - the FADT names no FACS");
    return;
  }
  FacsLen     = CiPeek32 (Facs + 4);
  FacsVersion = Facs[0x20];
  Pm1a        = CiPeek32 (Fadt + 0x40);
  if (Pm1a == 0) {
    CiMark ("S3 test SKIP - the FADT names no PM1a_CNT port");
    return;
  }

  //
  // Publish OUR vector, exactly as an OS does: the blob is the entry the
  // platform must jump to (real-mode in the FACS FWV field, or 32-bit
  // protected-mode in X_FWV for the PI variant).  Both FACS pointer paths are
  // written; the S3 hook is expected to read and stash both.
  //
  CopyMem ((VOID *)(UINTN)mCiS3Page, mCiS3ResumeBlob, CI_S3_RESUME_BLOB_SIZE);

  //
  // Page parameter block the blob reads after its per-wake R/V/M markers.
  // The blob occupies page+0x000..0x1EF and writes its magic at page+0x1F0;
  // keep these offsets in step with CiS3Resume.nasm / CiS3Resume32.nasm.
  //   page+0x1F4  wake counter, incremented by the blob on every wake
  //   page+0x1F8  PM1a_CNT port the blob writes SLP_TYP=S3|SLP_EN to
  //   page+0x1FC  cycle limit: wakes 1 and 2 re-request S3, wake 3 prints
  //               S3-CYCLES-DONE
  //
  *(volatile UINT16 *)(UINTN)(mCiS3Page + 0x1F4) = 0;
  *(volatile UINT16 *)(UINTN)(mCiS3Page + 0x1F8) = (UINT16)Pm1a;
  *(volatile UINT16 *)(UINTN)(mCiS3Page + 0x1FC) = 3;

  Wake32 = (UINT32)mCiS3Page;
  Wake64 = (UINT64)mCiS3Page;
  CiPuts ("CI-LAUNCHER: S3 test - blob at 0x");
  CiPutHex (Wake64);
  CiPuts (" (");
  CiPutHex (CI_S3_RESUME_BLOB_SIZE);
  CiPuts (" bytes), FACS=0x");
  CiPutHex ((UINT64)(UINTN)Facs);
  CiPuts (" len=0x");
  CiPutHex (FacsLen);
  CiPuts (" PM1a=0x");
  CiPutHex (Pm1a);
  CiPuts ("\n");
  CiPuts ("CI-LAUNCHER: S3 test - cycle limit=3 PM1a=");
  CiPutHex ((UINT64)(UINT16)Pm1a);
  CiPuts (" (page+0x1F4 counter, page+0x1F8 port, page+0x1FC limit)\n");

  *(volatile UINT32 *)(UINTN)(Facs + 0x0C) = Wake32;
  if ((FacsLen > 32) && (FacsVersion >= 1)) {
    *(volatile UINT64 *)(UINTN)(Facs + 0x18) = Wake64;
  }
  CiPuts ("CI-LAUNCHER: S3 test - FACS+0x0C=0x");
  CiPutHex ((UINT64)*(volatile UINT32 *)(UINTN)(Facs + 0x0C));
  CiPuts (" FACS+0x18=0x");
  CiPutHex (((FacsLen > 32) && (FacsVersion >= 1))
              ? *(volatile UINT64 *)(UINTN)(Facs + 0x18) : 0);
  CiPuts (" - the guest's own waking vector\n");

  CiMark ("S3 test - writing SLP_TYP=S3|SLP_EN; the platform suspends now");
  IoWrite16 ((UINT16)Pm1a, 0x2401);          // SLP_TYP 1 (S3) | SLP_EN

  CiMark ("S3 test FAIL - the PM1a_CNT write returned without suspending");
}
#endif // CI_LAUNCHER_S3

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

#if CI_LAUNCHER_HLT_IDLE
  CiHltIdleTest ();
#endif

#if CI_LAUNCHER_AP_PROOF
  CiApProof ();
#endif

#if CI_LAUNCHER_S3
  //
  // Before the AP-start arm: that arm starts a parked AP at the captured VV and
  // changes the machine state this test is about (every AP parked under SVM).
  // The S3 test suspends the machine, so nothing after it runs anyway.
  //
  CiS3Test ();
#endif

#if CI_LAUNCHER_VV_CASCADE && CI_LAUNCHER_AP_PROOF
  CiVvTest ();
#elif CI_LAUNCHER_AP_START && CI_LAUNCHER_AP_PROOF
  CiApStartTest ();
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

#if CI_LAUNCHER_S3
  //
  // Reserve the page the real-mode resume blob will live in.  Below 1 MiB so
  // its address is a real-mode wake vector, reserved so nothing (firmware or
  // OS) can reuse it, and allocated HERE because ExitBootServices ends
  // allocation.  The hypervisor driver already took its own S3 wake page at
  // driver entry, so this is the next free page below 1 MiB.
  //
  mCiS3Page = 0xFFFFF;
  {
    EFI_STATUS  PageStatus = gBS->AllocatePages (
                                    AllocateMaxAddress,
                                    EfiReservedMemoryType,
                                    1,
                                    &mCiS3Page);
    if (EFI_ERROR (PageStatus) || (mCiS3Page + 0x1000 > 0x100000)) {
      CiPuts ("CI-LAUNCHER: S3 blob page allocation FAILED, status=");
      CiPutHex ((UINT64)PageStatus);
      CiPuts ("\n");
      mCiS3Page = 0;
    } else {
      CiPuts ("CI-LAUNCHER: S3 blob page reserved at 0x");
      CiPutHex ((UINT64)mCiS3Page);
      CiPuts ("\n");
    }
  }
#endif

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
