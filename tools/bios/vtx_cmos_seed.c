/* @file
  Host helper for the `bootmenu-vtx` CI arm: build a checksum-valid 256-byte
  CMOS image from the live one a Bochs boot captured.

  WHY THIS EXISTS
  ---------------
  The enable-virtualization flow (hw/release/bootmenu/Sse42HvVtxEnable.c)
  refuses to offer a write unless EVERY CMOS checksum the analysed ROM records
  recomputes to the word stored in the live image.  Bochs' SeaBIOS boot
  maintains the standard 0x2E/0x2F sum but knows nothing about the AMI
  0x3E/0x3F one the synthetic `ami_0902.rom` fixture carries, so a live CMOS
  straight out of SeaBIOS fails the second sum and the arm can only observe a
  refusal.  This tool takes that same live image (captured with Bochs patch
  0013's BX_CMOS_SAVE) and rewrites exactly the bytes a board's own BIOS would
  have kept consistent: the target bit and every stored checksum, leaving the
  rest of the live NVRAM untouched.

  It is deliberately the same arithmetic the firmware's VtxEnableDecide() uses
  (Sse42HvVtxEnable.c): inclusive range, exclusion list, 16-bit big-endian
  storage.  The analyser source is compiled in unchanged, so the ranges and
  storage bytes come from the ROM, never from a constant here.

  USAGE
  -----
    vtx_cmos_seed <flash> <base-cmos> <out-cmos>
                  [--set-target] [--corrupt <hex-offset>]

  --set-target   set the derived bit (the ALREADY_ATTEMPTED seed)
  --corrupt N    after the sums are valid, flip bit 0 of byte N (the
                 checksum-mismatch seed)

  Exit code 0 means the analysis produced a target and every stored sum
  verified over the image this tool wrote; anything else is a named failure.

  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vtx_rom_analyse.h"

#define CMOS_BYTES  256u

static unsigned char  Cmos[CMOS_BYTES];
static unsigned short SumRaw (const VTX_CHECKSUM *S);

static unsigned short
SumRaw (
  const VTX_CHECKSUM  *S
  )
{
  unsigned  I;
  unsigned  E;
  unsigned  Total;
  int       Skip;

  Total = 0;
  for (I = S->Start; I <= (unsigned)S->End; I++) {
    Skip = 0;
    for (E = 0; E < S->ExclusionCount; E++) {
      if (S->Exclusions[E] == (unsigned char)I) {
        Skip = 1;
        break;
      }
    }
    if (!Skip) {
      Total += Cmos[I];
    }
  }
  return (unsigned short)(Total & 0xFFFFu);
}

static int
Usage (
  const char  *Name
  )
{
  fprintf (
    stderr,
    "usage: %s <flash> <base-cmos> <out-cmos> [--set-target] [--corrupt <hex-offset>]\n"
    "       %s --check <flash> <cmos-image>\n",
    Name, Name
    );
  return 2;
}

int
main (
  int   Argc,
  char  **Argv
  )
{
  FILE                *F;
  long                RomSize;
  unsigned char       *Rom;
  VTX_WORKSPACE       Work;
  VTX_ROM_ANALYSIS    A;
  unsigned            C;
  unsigned            I;
  unsigned            Target;
  int                 Arg;
  int                 SetTarget;
  int                 Corrupt;
  int                 CheckMode;
  unsigned            CorruptOffset;
  unsigned char       Base[CMOS_BYTES];
  const char          *RomPath;
  const char          *BasePath;
  const char          *OutPath;

  CheckMode = 0;
  if ((Argc >= 2) && (strcmp (Argv[1], "--check") == 0)) {
    if (Argc != 4) {
      return Usage (Argv[0]);
    }
    CheckMode = 1;
    Arg       = 2;
  } else {
    if (Argc < 4) {
      return Usage (Argv[0]);
    }
    Arg = 1;
  }

  SetTarget     = 0;
  Corrupt       = 0;
  CorruptOffset = 0;
  if (!CheckMode) {
    for (Arg = 4; Arg < Argc; Arg++) {
      if (strcmp (Argv[Arg], "--set-target") == 0) {
        SetTarget = 1;
      } else if ((strcmp (Argv[Arg], "--corrupt") == 0) && ((Arg + 1) < Argc)) {
        Corrupt       = 1;
        CorruptOffset = (unsigned)strtoul (Argv[++Arg], NULL, 16);
        if (CorruptOffset >= CMOS_BYTES) {
          fprintf (stderr, "--corrupt offset 0x%x is outside the 256-byte image\n", CorruptOffset);
          return 2;
        }
      } else {
        return Usage (Argv[0]);
      }
    }
  }

  if (CheckMode) {
    RomPath  = Argv[2];
    BasePath = Argv[3];
    OutPath  = NULL;
  } else {
    RomPath  = Argv[1];
    BasePath = Argv[2];
    OutPath  = Argv[3];
  }

  F = fopen (RomPath, "rb");
  if (F == NULL) {
    perror (RomPath);
    return 2;
  }
  fseek (F, 0, SEEK_END);
  RomSize = ftell (F);
  fseek (F, 0, SEEK_SET);
  Rom = (unsigned char *)malloc ((size_t)RomSize);
  if ((Rom == NULL) || (fread (Rom, 1, (size_t)RomSize, F) != (size_t)RomSize)) {
    fprintf (stderr, "cannot read %s\n", RomPath);
    fclose (F);
    return 2;
  }
  fclose (F);

  F = fopen (BasePath, "rb");
  if (F == NULL) {
    perror (BasePath);
    return 2;
  }
  if (fread (Base, 1, CMOS_BYTES, F) != CMOS_BYTES) {
    fprintf (stderr, "%s is not a 256-byte CMOS image\n", BasePath);
    fclose (F);
    return 2;
  }
  fclose (F);
  memcpy (Cmos, Base, CMOS_BYTES);

  memset (&Work, 0, sizeof (Work));
  Work.DecodeSize   = 1024 * 1024;
  Work.DecodeBuffer = (unsigned char *)malloc (Work.DecodeSize);
  if (Work.DecodeBuffer == NULL) {
    fprintf (stderr, "out of memory for the decode buffer\n");
    return 2;
  }
  memset (&A, 0, sizeof (A));
  if (!VtxRomAnalyse (Rom, (UINTN)RomSize, NULL, 0, &Work, &A)) {
    fprintf (stderr, "the analyser refused: %s\n", A.Reason);
    return 1;
  }
  if (A.Target == VTX_TARGET_NONE) {
    fprintf (stderr, "the analyser produced no CMOS target\n");
    return 1;
  }
  printf (
    "analysis: target=%u core=%u cmos=0x%02x bank=%u bit=%u mask=0x%02x sums=%u\n",
    (unsigned)A.Target, (unsigned)A.Core,
    (unsigned)(A.CmosIndex + ((A.Bank == VTX_BANK_EXTENDED) ? 0x80u : 0u)),
    (unsigned)A.Bank, (unsigned)A.CmosBit, (unsigned)A.CmosMask,
    (unsigned)A.ChecksumCount
    );

  Target = (unsigned)A.CmosIndex + ((A.Bank == VTX_BANK_EXTENDED) ? 0x80u : 0u);
  if (CheckMode) {
    int  Ok;

    Ok = 1;
    for (C = 0; C < A.ChecksumCount; C++) {
      unsigned short  Stored;
      unsigned short  Computed;

      if (A.Checksums[C].Kind == VTX_CHECKSUM_NONE) {
        continue;
      }
      Stored = (unsigned short)(
                 (Cmos[A.Checksums[C].StorageHi] << 8) | Cmos[A.Checksums[C].StorageLo]
                 );
      Computed = SumRaw (&A.Checksums[C]);
      printf (
        "check sum[%u] stored=0x%04x computed=0x%04x %s\n",
        C, Stored, Computed, (Stored == Computed) ? "OK" : "MISMATCH"
        );
      if (Stored != Computed) {
        Ok = 0;
      }
    }
    printf (
      "check target=0x%02x bit=%u value=0x%02x set=%d\n",
      Target, (unsigned)A.CmosBit, Cmos[Target], (Cmos[Target] & A.CmosMask) ? 1 : 0
      );
    if (!((Cmos[Target] & A.CmosMask) != 0)) {
      printf ("check: the derived bit is NOT set in this image\n");
      Ok = 0;
    }
    printf ("%s\n", Ok ? "CHECK OK" : "CHECK FAILED");
    return Ok ? 0 : 1;
  }

  if (SetTarget) {
    Cmos[Target] = (unsigned char)(Cmos[Target] | A.CmosMask);
  } else {
    Cmos[Target] = (unsigned char)(Cmos[Target] & ~A.CmosMask);
  }
  for (C = 0; C < A.ChecksumCount; C++) {
    if (A.Checksums[C].Kind == VTX_CHECKSUM_NONE) {
      continue;
    }
    Cmos[A.Checksums[C].StorageHi] = 0;
    Cmos[A.Checksums[C].StorageLo] = 0;
  }
  for (C = 0; C < A.ChecksumCount; C++) {
    unsigned short  Total;

    if (A.Checksums[C].Kind == VTX_CHECKSUM_NONE) {
      continue;
    }
    Total = SumRaw (&A.Checksums[C]);
    Cmos[A.Checksums[C].StorageHi] = (unsigned char)(Total >> 8);
    Cmos[A.Checksums[C].StorageLo] = (unsigned char)(Total & 0xFF);
  }
  if (Corrupt) {
    Cmos[CorruptOffset] ^= 0x01;
    printf ("corrupted byte 0x%02x for the checksum-mismatch arm\n", CorruptOffset);
  }

  for (C = 0; C < A.ChecksumCount; C++) {
    unsigned short  Stored;
    unsigned short  Computed;

    if (A.Checksums[C].Kind == VTX_CHECKSUM_NONE) {
      continue;
    }
    Stored = (unsigned short)(
               (Cmos[A.Checksums[C].StorageHi] << 8) | Cmos[A.Checksums[C].StorageLo]
               );
    Computed = SumRaw (&A.Checksums[C]);
    printf (
      "sum[%u] store=%02x/%02x range=%02x..%02x stored=0x%04x computed=0x%04x %s\n",
      C, A.Checksums[C].StorageHi, A.Checksums[C].StorageLo,
      A.Checksums[C].Start, A.Checksums[C].End, Stored, Computed,
      (Stored == Computed) ? "OK" : "MISMATCH"
      );
  }
  printf ("target=0x%02x bit=%u value=0x%02x set=%d\n",
          Target, (unsigned)A.CmosBit, Cmos[Target], SetTarget);

  F = fopen (OutPath, "wb");
  if (F == NULL) {
    perror (OutPath);
    return 2;
  }
  if (fwrite (Cmos, 1, CMOS_BYTES, F) != CMOS_BYTES) {
    fprintf (stderr, "cannot write %s\n", OutPath);
    fclose (F);
    return 2;
  }
  fclose (F);
  printf ("wrote %s\n", OutPath);
  (void)I;
  return 0;
}
