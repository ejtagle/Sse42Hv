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

#if CI_LAUNCHER_AP_START && CI_LAUNCHER_AP_PROOF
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
