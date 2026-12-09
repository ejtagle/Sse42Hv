/** @file
  Host harness for hw/bios/vtx_rom_analyse.c.

  Two jobs, and nothing else:

    analyse     run the analyser over a ROM image (and optionally an F-segment
                dump) and print the whole result as `key=value` lines, which
                tools/bios/test_vtx_analyser.py asserts on;
    dump-parts  walk the AMIBIOS8 part chain and write every decoded part, so
                the test can prove the C LH5 decoder byte-identical to
                tools/bios/lh5.py part by part.

  This file is a test tool, not firmware: it uses stdio and malloc, which the
  analyser itself never does.  The analyser is compiled from the same source the
  firmware will compile.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

//
// MSVC's CRT marks fopen deprecated; this harness is a host test tool, and the
// POSIX build must stay warning-clean too, so the warning is turned off for the
// one CRT that has it.  The define has to come before the first include.
//
#if defined (_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS 1
#pragma warning (disable: 4996)
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vtx_rom_analyse.h"

#define CLI_DECODE_BYTES  (1024u * 1024u)

static unsigned char *
ReadFile (
  const char  *Path,
  size_t      *Size
  )
{
  FILE          *Handle;
  unsigned char *Data;
  long          Length;

  Handle = fopen (Path, "rb");
  if (Handle == NULL) {
    return NULL;
  }
  if ((fseek (Handle, 0, SEEK_END) != 0) || ((Length = ftell (Handle)) < 0)) {
    fclose (Handle);
    return NULL;
  }
  if (fseek (Handle, 0, SEEK_SET) != 0) {
    fclose (Handle);
    return NULL;
  }
  Data = (unsigned char *)malloc ((size_t)Length + 1);
  if (Data == NULL) {
    fclose (Handle);
    return NULL;
  }
  if (fread (Data, 1, (size_t)Length, Handle) != (size_t)Length) {
    free (Data);
    fclose (Handle);
    return NULL;
  }
  fclose (Handle);
  *Size = (size_t)Length;
  return Data;
}


static void
PrintAnalysis (
  const VTX_ROM_ANALYSIS  *Result
  )
{
  unsigned int  Index;

  printf ("version=%u\n", (unsigned)Result->Version);
  printf ("core=%s\n", VtxCoreName (Result->Core));
  printf ("target=%d\n", (int)Result->Target);
  printf ("refused=%d\n", (int)Result->Refused);
  printf ("refusal=%d\n", (int)Result->Refusal);
  printf ("reason=%s\n", Result->Reason);
  printf ("reason_detail=%s\n", Result->ReasonDetail);
  printf ("vendor=%s\n", Result->Vendor);
  printf ("bios_version=%s\n", Result->BiosVersion);

  printf ("ami_abc_rom_offset=%u\n", (unsigned)Result->AmiAbcRomOffset);
  printf ("ami_abc_version=0x%04X\n", (unsigned)Result->AmiAbcVersion);
  printf ("ami_part_count=%u\n", (unsigned)Result->AmiPartCount);
  printf ("ami_parts_decoded=%u\n", (unsigned)Result->AmiPartsDecoded);
  printf ("ami_parts_rejected=%u\n", (unsigned)Result->AmiPartsRejected);
  printf ("ami_slab_rom_offset=%u\n", (unsigned)Result->AmiSlabPartRomOffset);
  printf ("ami_slab_size=%u\n", (unsigned)Result->AmiSlabSize);
  printf ("ami_post_cseg_decoded=%u\n", (unsigned)Result->AmiPostCsegDecoded);
  printf ("ami_post_cseg_size=%u\n", (unsigned)Result->AmiPostCsegSize);
  printf ("ami_run_cseg_decoded=%u\n", (unsigned)Result->AmiRunCsegDecoded);

  printf ("setup_token=0x%04X\n", (unsigned)Result->SetupToken);
  printf ("setup_reader=0x%08X\n", (unsigned)Result->SetupReaderAddress);
  printf ("field_width=%u\n", (unsigned)Result->FieldWidth);
  printf ("bank=%s\n", VtxBankName (Result->Bank));
  printf ("cmos_index=%u\n", (unsigned)Result->CmosIndex);
  printf ("cmos_mask=0x%04X\n", (unsigned)Result->CmosMask);
  printf ("cmos_bit=%u\n", (unsigned)Result->CmosBit);
  printf ("writer_count=%u\n", (unsigned)Result->WriterCount);
  for (Index = 0; Index < Result->WriterCount && Index < VTX_MAX_WRITERS; Index++) {
    printf ("writer_%u_site=%u\n", Index, (unsigned)Result->WriterSites[Index]);
    printf ("writer_%u_token_site=%u\n", Index, (unsigned)Result->TokenSites[Index]);
  }
  printf ("cross_check_token=0x%04X\n", (unsigned)Result->CrossCheckToken);
  printf ("cross_check_site=%u\n", (unsigned)Result->CrossCheckSite);

  //
  // The AMD SVM target: VM_CR (MSR 0xC0010114), its setup gate, and the
  // predicted value.  NO_GATE is a positive answer, not a refusal.
  //
  printf ("svm_writer_count=%u\n", (unsigned)Result->SvmWriterCount);
  for (Index = 0; Index < Result->SvmWriterCount && Index < VTX_MAX_WRITERS; Index++) {
    printf ("svm_writer_%u_site=%u\n", Index, (unsigned)Result->SvmWriterSites[Index]);
    printf ("svm_writer_%u_wrmsr=%u\n", Index, (unsigned)Result->SvmWrmsrSites[Index]);
  }
  printf ("svm_read_sites=%u\n", (unsigned)Result->SvmReadSites);
  printf ("svm_cr_value_expected=0x%X\n", (unsigned)Result->SvmCrValueExpected);
  printf ("svm_cr_value_other=0x%X\n", (unsigned)Result->SvmCrValueOther);
  printf ("svm_cr_value_has_other=%d\n", (int)Result->SvmCrValueHasOther);
  printf ("svm_cpuid_check=%d\n", (int)Result->SvmCpuidCheck);
  printf ("svm_cpuid_site=%u\n", (unsigned)Result->SvmCpuidSite);
  printf ("svm_cpuid_other_check=%d\n", (int)Result->SvmCpuidOtherCheck);
  printf ("svm_cpuid_other_site=%u\n", (unsigned)Result->SvmCpuidOtherSite);
  printf ("svm_gate_source=%s\n", VtxAmdGateName (Result->SvmGateSource));
  printf ("svm_gate_site=%u\n", (unsigned)Result->SvmGateSite);
  printf ("svm_gate_value=%u\n", (unsigned)Result->SvmGateValue);
  printf ("svm_no_gate=%d\n", (int)Result->SvmNoGate);

  printf ("checksum_kind=%s\n", VtxChecksumName (Result->ChecksumKind));
  printf ("checksum_count=%u\n", (unsigned)Result->ChecksumCount);
  for (Index = 0; Index < Result->ChecksumCount && Index < VTX_MAX_CHECKSUMS; Index++) {
    const VTX_CHECKSUM *Sum = &Result->Checksums[Index];

    printf ("checksum_%u_kind=%s\n", Index, VtxChecksumName (Sum->Kind));
    printf ("checksum_%u_storage_hi=%u\n", Index, (unsigned)Sum->StorageHi);
    printf ("checksum_%u_storage_lo=%u\n", Index, (unsigned)Sum->StorageLo);
    printf ("checksum_%u_start=%u\n", Index, (unsigned)Sum->Start);
    printf ("checksum_%u_end=%u\n", Index, (unsigned)Sum->End);
    printf ("checksum_%u_last_summed=%u\n", Index, (unsigned)Sum->LastSummed);
    printf ("checksum_%u_bytes_summed=%u\n", Index, (unsigned)Sum->BytesSummed);
    printf ("checksum_%u_covers_target=%u\n", Index, (int)Sum->CoversTarget);
    printf ("checksum_%u_site=%u\n", Index, (unsigned)Sum->Site);
    printf ("checksum_%u_exclusion_count=%u\n", Index, (unsigned)Sum->ExclusionCount);
  }
  printf ("checksum_site_0=%u\n", (unsigned)Result->ChecksumSites[0]);
  printf ("checksum_site_1=%u\n", (unsigned)Result->ChecksumSites[1]);
  printf ("coverage_start=%u\n", (unsigned)Result->CoverageStart);
  printf ("coverage_end=%u\n", (unsigned)Result->CoverageEnd);
  printf ("coverage_covers_target=%d\n", (int)Result->CoverageCoversTarget);

  printf ("award_member_count=%u\n", (unsigned)Result->AwardMemberCount);
  printf ("award_system_bios_rom_offset=%u\n", (unsigned)Result->AwardSystemBiosRomOffset);
  printf ("award_system_bios_size=%u\n", (unsigned)Result->AwardSystemBiosSize);
  printf ("award_checksum_rom_offset=%u\n", (unsigned)Result->AwardChecksumRomOffset);
  printf ("award_status=0x%04X\n", (unsigned)Result->AwardStatus);
  printf ("award_bios_default=%u\n", (unsigned)Result->AwardBiosDefault);
  printf ("award_setup_default=%u\n", (unsigned)Result->AwardSetupDefault);
  printf ("award_record_fseg_offset=%u\n", (unsigned)Result->AwardRecordFsegOffset);
  printf ("award_label_fseg_offset=%u\n", (unsigned)Result->AwardLabelFsegOffset);
  printf ("award_item_source=%u\n", (unsigned)Result->AwardItemSource);
  printf ("award_item_module_offset=%u\n", (unsigned)Result->AwardItemModuleOffset);
  printf ("award_label_module_offset=%u\n", (unsigned)Result->AwardLabelModuleOffset);
  printf ("award_item_min=%u\n", (unsigned)Result->AwardItemMin);
  printf ("award_item_max=%u\n", (unsigned)Result->AwardItemMax);
  printf ("award_defaults_outside_options=%d\n", (int)Result->AwardDefaultsOutsideOptions);

  printf ("tc_image_size=%u\n", (unsigned)Result->TcImageSize);
  printf ("tc_bcpsys_offset=%u\n", (unsigned)Result->TcBcpsysOffset);
  printf ("tc_module_count=%u\n", (unsigned)Result->TcModuleCount);
  printf ("tc_modules_decoded=%u\n", (unsigned)Result->TcModulesDecoded);
  printf ("tc_lzint_modules=%u\n", (unsigned)Result->TcLzintModules);
  printf ("tc_string_module_offset=%u\n", (unsigned)Result->TcStringModuleOffset);
  printf ("tc_template_module_offset=%u\n", (unsigned)Result->TcTemplateModuleOffset);
  printf ("tc_item_template_offset=%u\n", (unsigned)Result->TcItemTemplateOffset);
  printf ("tc_item_string_call=%u\n", (unsigned)Result->TcItemStringCall);
  printf ("tc_item_title_offset=%u\n", (unsigned)Result->TcItemTitleOffset);
  printf ("tc_item_token=0x%04X\n", (unsigned)Result->TcItemToken);
  printf ("tc_item_option_enabled=%u\n", (unsigned)Result->TcItemOptionEnabled);
  printf ("tc_consumer_module_offset=%u\n", (unsigned)Result->TcConsumerModuleOffset);
  printf ("tc_consumer_site=%u\n", (unsigned)Result->TcConsumerSite);
  printf ("tc_gate_msr=0x%08X\n", (unsigned)Result->TcGateMsr);
  printf ("tc_vmcr_writer_site=%u\n", (unsigned)Result->TcVmCrWriterSite);
  printf ("tc_vmcr_writer_module=%u\n", (unsigned)Result->TcVmCrWriterModule);
  printf ("tc_item_found=%d\n", (int)Result->TcItemFound);
  printf ("tc_vmcr_writer_found=%d\n", (int)Result->TcVmCrWriterFound);

  //
  // The setup-item bit map and the hidden/absent classification.
  //
  printf ("map_verdict=%s\n", VtxMapVerdictName (Result->MapVerdict));
  printf ("map_claims=%u\n", (unsigned)Result->MapClaimCount);
  printf ("map_claims_seen=%u\n", (unsigned)Result->MapClaimsSeen);
  printf ("map_call_sites=%u\n", (unsigned)Result->MapCallSites);
  printf ("map_complete=%d\n", (int)Result->MapComplete);
  printf ("map_truncated=%d\n", (int)Result->MapTruncated);
  printf ("map_collision_count=%u\n", (unsigned)Result->MapCollisionCount);
  printf ("map_collision_token=0x%04X\n", (unsigned)Result->MapCollisionToken);
  printf ("map_collision_bank=%s\n", VtxBankName (Result->MapCollisionBank));
  printf ("map_collision_index=%u\n", (unsigned)Result->MapCollisionIndex);
  printf ("map_collision_mask=0x%04X\n", (unsigned)Result->MapCollisionMask);
  printf ("map_collision_site=%u\n", (unsigned)Result->MapCollisionSite);
  printf ("presence=%s\n", VtxPresenceName (Result->Presence));

  //
  // Provenance: derived, or a labelled revision transfer.  The wording is the
  // one VtxProvenanceWording composes, i.e. exactly what the offer/menu shows.
  //
  printf ("provenance=%s\n", VtxProvenanceName (Result->Provenance));
  printf ("inferred=%d\n", (int)Result->Inferred);
  printf ("inferred_bank=%s\n", VtxBankName (Result->InferredBank));
  printf ("inferred_index=%u\n", (unsigned)Result->InferredIndex);
  printf ("inferred_bit=%u\n", (unsigned)Result->InferredBit);
  printf ("inferred_mask=0x%04X\n", (unsigned)Result->InferredMask);
  printf ("inferred_field_width=%u\n", (unsigned)Result->InferredFieldWidth);
  printf ("inferred_agrees_with_own_token=%d\n", (int)Result->InferredAgreesWithOwnToken);
  printf ("inferred_source_version=%s\n", Result->InferredSourceVersion);
  {
    unsigned int  At;

    printf ("inferred_source_sha256=");
    for (At = 0; At < 32; At++) {
      printf ("%02X", (unsigned)Result->InferredSourceSha256[At]);
    }
    printf ("\n");
  }
  {
    char  Wording[320];

    VtxProvenanceWording (Result, Wording, sizeof (Wording));
    printf ("wording=%s\n", Wording);
  }

  printf ("evidence_count=%u\n", (unsigned)Result->EvidenceCount);
  for (Index = 0; Index < Result->EvidenceCount; Index++) {
    const VTX_EVIDENCE *Item = &Result->Evidence[Index];

    printf ("evidence_%u_fact=%s\n", Index, Item->Fact);
    printf ("evidence_%u_rom=%u\n", Index, (unsigned)Item->RomOffset);
    printf ("evidence_%u_part=%u\n", Index, (unsigned)Item->PartRomOffset);
    printf ("evidence_%u_decoded=%u\n", Index, (unsigned)Item->DecodedOffset);
    printf ("evidence_%u_value=%u\n", Index, (unsigned)Item->Value);
    printf ("evidence_%u_aux=%u\n", Index, (unsigned)Item->Aux);
  }
}

static int
CommandAnalyse (
  const char  *RomPath,
  const char  *FSegPath
  )
{
  unsigned char     *Rom;
  size_t            RomSize;
  unsigned char     *FSeg;
  size_t            FSegSize;
  VTX_WORKSPACE     Work;
  VTX_ROM_ANALYSIS  Result;
  int               Ok;

  Rom = ReadFile (RomPath, &RomSize);
  if (Rom == NULL) {
    fprintf (stderr, "cannot read %s\n", RomPath);
    return 2;
  }
  FSeg     = NULL;
  FSegSize = 0;
  if (FSegPath != NULL) {
    FSeg = ReadFile (FSegPath, &FSegSize);
    if (FSeg == NULL) {
      fprintf (stderr, "cannot read %s\n", FSegPath);
      free (Rom);
      return 2;
    }
  }
  memset (&Work, 0, sizeof (Work));
  Work.DecodeBuffer = (UINT8 *)malloc (CLI_DECODE_BYTES);
  Work.DecodeSize   = CLI_DECODE_BYTES;
  if (Work.DecodeBuffer == NULL) {
    fprintf (stderr, "out of memory\n");
    free (Rom);
    free (FSeg);
    return 2;
  }

  Ok = (int)VtxRomAnalyse ((const UINT8 *)Rom, (UINTN)RomSize,
                           (const UINT8 *)FSeg, (UINTN)FSegSize,
                           &Work, &Result);
  printf ("rom=%s\n", RomPath);
  printf ("rom_size=%u\n", (unsigned)RomSize);
  printf ("fseg=%s\n", (FSegPath == NULL) ? "-" : FSegPath);
  printf ("fseg_size=%u\n", (unsigned)FSegSize);
  PrintAnalysis (&Result);
  printf ("verdict=%s\n", Ok ? "ANSWER" : "REFUSED");

  free (Work.DecodeBuffer);
  free (Rom);
  free (FSeg);
  return 0;
}

static int
CommandDumpParts (
  const char  *RomPath,
  const char  *OutDir
  )
{
  unsigned char  *Rom;
  size_t         RomSize;
  VTX_AMI_PART   Parts[VTX_MAX_PARTS];
  UINT32         PartCount;
  VTX_WORKSPACE  Work;
  UINT32         Index;
  int            Failures;

  Rom = ReadFile (RomPath, &RomSize);
  if (Rom == NULL) {
    fprintf (stderr, "cannot read %s\n", RomPath);
    return 2;
  }
  memset (&Work, 0, sizeof (Work));
  Work.DecodeBuffer = (UINT8 *)malloc (CLI_DECODE_BYTES);
  Work.DecodeSize   = CLI_DECODE_BYTES;
  if (Work.DecodeBuffer == NULL) {
    fprintf (stderr, "out of memory\n");
    free (Rom);
    return 2;
  }
  if (!VtxAmiPartWalk ((const UINT8 *)Rom, (UINT32)RomSize, Parts, VTX_MAX_PARTS, &PartCount)) {
    printf ("walk=0\n");
    free (Work.DecodeBuffer);
    free (Rom);
    return 0;
  }
  printf ("walk=1\npart_count=%u\n", (unsigned)PartCount);

  Failures = 0;
  for (Index = 0; Index < PartCount; Index++) {
    const UINT8  *Data;
    UINT32       DataSize;
    UINT32       Consumed;
    char         Path[1024];
    FILE         *Handle;
    int          Written;

    DataSize = 0;
    Consumed = 0;
    Written  = 0;
    Data     = NULL;
    if (VtxAmiPartDecode ((const UINT8 *)Rom, (UINT32)RomSize, &Parts[Index], &Work,
                          &Data, &DataSize, &Consumed))
    {
      snprintf (Path, sizeof (Path), "%s/part_%02u_id%02X.bin", OutDir,
                (unsigned)Index, (unsigned)Parts[Index].PartId);
      Handle = fopen (Path, "wb");
      if (Handle != NULL) {
        Written = (fwrite (Data, 1, DataSize, Handle) == DataSize) ? 1 : 0;
        fclose (Handle);
      }
    }
    if (!Written) {
      Failures++;
    }
    printf ("part=%u offset=%u id=0x%02X stored=%d packed=%u exp=%u decoded=%u consumed=%u ok=%d file=%s\n",
            (unsigned)Index, (unsigned)Parts[Index].Offset, (unsigned)Parts[Index].PartId,
            (int)Parts[Index].Stored,
            (unsigned)Parts[Index].PayloadSize, (unsigned)Parts[Index].ExpSize,
            (unsigned)DataSize, (unsigned)Consumed, Written,
            Written ? Path : "-");
  }
  printf ("failures=%d\n", Failures);
  free (Work.DecodeBuffer);
  free (Rom);
  return 0;
}

static int
CommandBitmap (
  const char  *RomPath
  )
{
  unsigned char     *Rom;
  size_t            RomSize;
  VTX_WORKSPACE     Work;
  VTX_ROM_ANALYSIS  Result;
  UINT32            Index;

  Rom = ReadFile (RomPath, &RomSize);
  if (Rom == NULL) {
    fprintf (stderr, "cannot read %s\n", RomPath);
    return 2;
  }
  memset (&Work, 0, sizeof (Work));
  Work.DecodeBuffer = (UINT8 *)malloc (CLI_DECODE_BYTES);
  Work.DecodeSize   = CLI_DECODE_BYTES;
  if (Work.DecodeBuffer == NULL) {
    fprintf (stderr, "out of memory\n");
    free (Rom);
    return 2;
  }
  (void)VtxRomAnalyse ((const UINT8 *)Rom, (UINTN)RomSize, NULL, 0, &Work, &Result);

  printf ("rom=%s\n", RomPath);
  printf ("core=%s\n", VtxCoreName (Result.Core));
  printf ("map_verdict=%s\n", VtxMapVerdictName (Result.MapVerdict));
  printf ("map_claims=%u\n", (unsigned)Result.MapClaimCount);
  printf ("map_claims_seen=%u\n", (unsigned)Result.MapClaimsSeen);
  printf ("map_call_sites=%u\n", (unsigned)Result.MapCallSites);
  printf ("map_complete=%d\n", (int)Result.MapComplete);
  printf ("map_truncated=%d\n", (int)Result.MapTruncated);
  printf ("target_bank=%s\n", VtxBankName (Result.Bank));
  printf ("target_index=%u\n", (unsigned)Result.CmosIndex);
  printf ("target_bit=%u\n", (unsigned)Result.CmosBit);
  printf ("target_mask=0x%04X\n", (unsigned)Result.CmosMask);
  printf ("target=%d\n", (int)Result.Target);
  printf ("svm_gate_source=%s\n", VtxAmdGateName (Result.SvmGateSource));
  printf ("svm_gate_site=%u\n", (unsigned)Result.SvmGateSite);
  printf ("svm_gate_value=%u\n", (unsigned)Result.SvmGateValue);
  printf ("svm_cr_value_expected=0x%X\n", (unsigned)Result.SvmCrValueExpected);
  printf ("svm_no_gate=%d\n", (int)Result.SvmNoGate);
  printf ("presence=%s\n", VtxPresenceName (Result.Presence));
  printf ("claim_count=%u\n", (unsigned)Result.MapClaimCount);
  for (Index = 0; Index < Result.MapClaimCount; Index++) {
    const VTX_SETUP_CLAIM *Claim = &Result.MapClaims[Index];

    printf ("claim_%u_token=0x%04X\n", (unsigned)Index, (unsigned)Claim->Token);
    printf ("claim_%u_source=%u\n", (unsigned)Index, (unsigned)Claim->Source);
    printf ("claim_%u_index=%u\n", (unsigned)Index,
            (unsigned)(Claim->StartBit / 8u));
    printf ("claim_%u_bit=%u\n", (unsigned)Index, (unsigned)(Claim->StartBit % 8u));
    printf ("claim_%u_width=%u\n", (unsigned)Index, (unsigned)Claim->Width);
    printf ("claim_%u_site=%u\n", (unsigned)Index, (unsigned)Claim->Site);
  }

  free (Work.DecodeBuffer);
  free (Rom);
  return 0;
}

static int
ParseHexBytes (
  const char  *Text,
  unsigned char *Out,
  size_t      OutSize
  )
{
  size_t        At;
  unsigned int  Value;

  if (strlen (Text) != (OutSize * 2)) {
    return 0;
  }
  for (At = 0; At < OutSize; At++) {
    if (sscanf (Text + (At * 2), "%2x", &Value) != 1) {
      return 0;
    }
    Out[At] = (unsigned char)Value;
  }
  return 1;
}

/**
  Analyse a refused image, then label a revision transfer into it.

  The transfer is a separate command on purpose: the analysis itself never
  invents a bit, and this command can only succeed on a refused result (the
  analyser's VtxResultMarkInferred enforces it).  Exit codes:
    0  the inference was applied; the printed result carries inferred_*
    1  the analysis answered (or already carries an inference): nothing applied
    2  bad arguments or unreadable file
**/
static int
CommandTransfer (
  int          argc,
  char         **argv
  )
{
  const char        *RomPath;
  const char        *SourceVersion;
  const char        *SourceSha;
  unsigned char     *Rom;
  size_t            RomSize;
  VTX_WORKSPACE     Work;
  VTX_ROM_ANALYSIS  Result;
  VTX_CMOS_BANK     Bank;
  unsigned int      Index;
  unsigned int      Mask;
  unsigned char     Sha[32];
  int               Ok;

  RomPath       = NULL;
  SourceVersion = NULL;
  SourceSha     = NULL;
  Bank          = VTX_BANK_NONE;
  Index         = 0;
  Mask          = 0;
  for (Ok = 3; Ok < argc; Ok++) {
    if ((strcmp (argv[Ok], "--source-sha") == 0) && ((Ok + 1) < argc)) {
      SourceSha = argv[++Ok];
    } else if ((strcmp (argv[Ok], "--source-version") == 0) && ((Ok + 1) < argc)) {
      SourceVersion = argv[++Ok];
    } else if ((strcmp (argv[Ok], "--bank") == 0) && ((Ok + 1) < argc)) {
      Ok++;
      Bank = (strcmp (argv[Ok], "extended") == 0) ? VTX_BANK_EXTENDED :
             ((strcmp (argv[Ok], "standard") == 0) ? VTX_BANK_STANDARD : VTX_BANK_NONE);
    } else if ((strcmp (argv[Ok], "--index") == 0) && ((Ok + 1) < argc)) {
      Index = (unsigned int)strtoul (argv[++Ok], NULL, 0);
    } else if ((strcmp (argv[Ok], "--mask") == 0) && ((Ok + 1) < argc)) {
      Mask = (unsigned int)strtoul (argv[++Ok], NULL, 0);
    } else {
      return 2;
    }
  }
  RomPath = argv[2];
  if ((SourceSha == NULL) || (Bank == VTX_BANK_NONE) || (Mask == 0) ||
      (!ParseHexBytes (SourceSha, Sha, 32)))
  {
    fprintf (stderr, "transfer needs --source-sha <64 hex> --bank standard|extended "
                     "--index <n> --mask <hex> [--source-version <text>]\n");
    return 2;
  }

  Rom = ReadFile (RomPath, &RomSize);
  if (Rom == NULL) {
    fprintf (stderr, "cannot read %s\n", RomPath);
    return 2;
  }
  memset (&Work, 0, sizeof (Work));
  Work.DecodeBuffer = (UINT8 *)malloc (CLI_DECODE_BYTES);
  Work.DecodeSize   = CLI_DECODE_BYTES;
  if (Work.DecodeBuffer == NULL) {
    fprintf (stderr, "out of memory\n");
    free (Rom);
    return 2;
  }

  Ok = (int)VtxRomAnalyse ((const UINT8 *)Rom, (UINTN)RomSize, NULL, 0, &Work, &Result);
  printf ("rom=%s\n", RomPath);
  printf ("analysis_verdict=%s\n", Ok ? "ANSWER" : "REFUSED");
  if (!VtxResultMarkInferred (&Result, SourceVersion, Sha, Bank, (UINT8)Index,
                              (UINT16)Mask))
  {
    printf ("transfer_applied=0\n");
    PrintAnalysis (&Result);
    free (Work.DecodeBuffer);
    free (Rom);
    return 1;
  }
  printf ("transfer_applied=1\n");
  //
  // A second inference must be impossible: one source per result, and the first
  // one is already a labelled inference.  Printing the answer lets the fixture
  // assert the rule instead of trusting the comment.
  //
  printf ("second_transfer_applied=%d\n",
          (int)VtxResultMarkInferred (&Result, "SECOND", Sha, VTX_BANK_STANDARD, 1, 0x0002));
  PrintAnalysis (&Result);
  printf ("verdict=INFERRED\n");
  free (Work.DecodeBuffer);
  free (Rom);
  return 0;
}

static int
CommandScan (
  const char  *RomPath,
  const char  *FSegPath
  )
{
  unsigned char     *Rom;
  size_t            RomSize;
  unsigned char     *FSeg;
  size_t            FSegSize;
  VTX_WORKSPACE     Work;
  VTX_ROM_ANALYSIS  Result;
  VTX_ROM_REGION    Regions[VTX_MAX_CORES];
  UINT32            CoreCount;
  UINT32            Index;
  int               Ok;
  int               ExitCode;

  Rom = ReadFile (RomPath, &RomSize);
  if (Rom == NULL) {
    fprintf (stderr, "cannot read %s\n", RomPath);
    return 2;
  }
  FSeg     = NULL;
  FSegSize = 0;
  if (FSegPath != NULL) {
    FSeg = ReadFile (FSegPath, &FSegSize);
    if (FSeg == NULL) {
      fprintf (stderr, "cannot read %s\n", FSegPath);
      free (Rom);
      return 2;
    }
  }
  memset (&Work, 0, sizeof (Work));
  Work.DecodeBuffer = (UINT8 *)malloc (CLI_DECODE_BYTES);
  Work.DecodeSize   = CLI_DECODE_BYTES;
  if (Work.DecodeBuffer == NULL) {
    fprintf (stderr, "out of memory\n");
    free (Rom);
    free (FSeg);
    return 2;
  }

  CoreCount = VtxRomScan ((const UINT8 *)Rom, (UINT32)RomSize, Regions, VTX_MAX_CORES);
  printf ("file=%s\n", RomPath);
  printf ("file_size=%u\n", (unsigned)RomSize);
  printf ("cores=%u\n", (unsigned)CoreCount);
  ExitCode = 0;

  if (CoreCount == 0) {
    //
    // No core signature validated.  Keep the one-image behaviour: analyse the
    // whole file, which refuses with the named reason.  This is a refusal, not
    // a claim that the file contains no firmware.
    //
    Ok = (int)VtxRomAnalyse ((const UINT8 *)Rom, (UINTN)RomSize,
                             (const UINT8 *)FSeg, (UINTN)FSegSize,
                             &Work, &Result);
    printf ("core_index=0\n");
    printf ("core_offset=0\n");
    printf ("core_size=%u\n", (unsigned)RomSize);
    printf ("core_route=whole-file fallback (no validated core signature)\n");
    PrintAnalysis (&Result);
    printf ("core_verdict=%s\n", Ok ? "ANSWER" : "REFUSED");
    ExitCode = Ok ? 0 : 1;
  } else {
    for (Index = 0; Index < CoreCount; Index++) {
      Ok = (int)VtxRomAnalyse ((const UINT8 *)Rom + Regions[Index].Offset,
                               (UINTN)Regions[Index].Size,
                               (const UINT8 *)FSeg, (UINTN)FSegSize,
                               &Work, &Result);
      printf ("core_index=%u\n", (unsigned)Index);
      printf ("core_offset=%u\n", (unsigned)Regions[Index].Offset);
      printf ("core_size=%u\n", (unsigned)Regions[Index].Size);
      printf ("core_signature=%u\n", (unsigned)Regions[Index].Signature);
      printf ("core_route=%s\n", Regions[Index].Route);
      PrintAnalysis (&Result);
      printf ("core_verdict=%s\n", Ok ? "ANSWER" : "REFUSED");
      if (!Ok) {
        ExitCode = 1;
      }
    }
  }

  free (Work.DecodeBuffer);
  free (Rom);
  free (FSeg);
  return ExitCode;
}

int
main (
  int   argc,
  char  **argv
  )
{
  if (argc < 3) {
    fprintf (stderr,
             "usage: %s analyse <rom> [--fseg <fseg.bin>]\n"
             "       %s scan <rom> [--fseg <fseg.bin>]\n"
             "       %s bitmap <rom>\n"
             "       %s transfer <rom> --source-sha <64 hex> --bank standard|extended"
             " --index <n> --mask <hex> [--source-version <text>]\n"
             "       %s dump-parts <rom> <outdir>\n",
             argv[0], argv[0], argv[0], argv[0], argv[0]);
    return 2;
  }
  if (strcmp (argv[1], "analyse") == 0) {
    const char  *FSegPath;

    FSegPath = NULL;
    if ((argc >= 5) && (strcmp (argv[3], "--fseg") == 0)) {
      FSegPath = argv[4];
    }
    return CommandAnalyse (argv[2], FSegPath);
  }
  if (strcmp (argv[1], "bitmap") == 0) {
    return CommandBitmap (argv[2]);
  }
  if (strcmp (argv[1], "transfer") == 0) {
    return CommandTransfer (argc, argv);
  }
  if (strcmp (argv[1], "scan") == 0) {
    const char  *FSegPath;

    FSegPath = NULL;
    if ((argc >= 5) && (strcmp (argv[3], "--fseg") == 0)) {
      FSegPath = argv[4];
    }
    return CommandScan (argv[2], FSegPath);
  }
  if (strcmp (argv[1], "dump-parts") == 0) {
    if (argc < 4) {
      fprintf (stderr, "dump-parts needs a ROM and an output directory\n");
      return 2;
    }
    return CommandDumpParts (argv[2], argv[3]);
  }
  fprintf (stderr, "unknown command %s\n", argv[1]);
  return 2;
}
