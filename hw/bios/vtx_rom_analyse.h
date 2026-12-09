/** @file
  VT-x / AMD-V auto-enable, milestone 1: derive the CMOS bit that gates the
  firmware's virtualization lock from a ROM image, and nothing else.

  WHAT THIS MODULE IS
  -------------------
  Given a flash image in memory it answers one question:

      "which CMOS byte/bit does this firmware read to decide whether to enable
       virtualization, and which checksum covers that byte?"

  ...or it refuses, with a named reason.  It never writes anything, never reads
  a device, and never looks at a database: every fact it returns was derived
  from the bytes it was given, and every fact carries the offset it came from.

  Two targets share the answer shape:

    * Intel VT-x: the BIOS locks IA32_FEATURE_CONTROL (MSR 0x3A); the result is
      VTX_TARGET_AMI_CMOS or VTX_TARGET_AWARD_CMOS.
    * AMD SVM: the gate is VM_CR (MSR 0xC0010114), bit 4 SVMDIS and bit 3 LOCK.
      A BIOS that disables AMD-V sets both; a BIOS that never writes VM_CR is
      the positive NO_GATE answer, because software can set EFER.SVME itself.
      The result is VTX_TARGET_AMD_SVM.

  The AMI token arithmetic, the Award item records, the CMOS checksum locator,
  the bank route and the setup-item map are properties of the image, so both
  targets reuse them.  The AMD gate reader is new: a token read, a direct
  `mov ax,(mask << 8) | index; call <CMOS helper>`, an inline
  `mov al,index; out 0x70; in 0x71; bt`, or an Award item-record selector
  (`mov si,<record offset>; call <item getter>`).

  IMPLEMENTED AS VERSION 4.  See docs/AMD_SVM_ROM_ANALYSIS.md for the real
  K8/K10 images and docs/VTX_ROM_ANALYSER.md for the Intel milestone.

  It exists because the ROM tells the truth: the AMI POST gate loads a 16-bit
  setup token right before it calls the setup reader, and the Award/Phoenix
  F-segment carries the expanded setup-item records with their cmosIndex and
  cmosMask in plain sight.  Both are facts about THIS image, so no per-version
  table is needed and none is used - hw/bios/known-boards.json is a test-only
  cross-check, never an input here.

  THE CORES, AND WHY THEY ARE NOT SYMMETRIC
  ---------------------------------------------
  AMI AMIBIOS8 keeps the MSR-0x3A writer in the SLAB part, which is LH5
  compressed in the flash image.  Reaching it therefore needs an LH5 decoder
  in C; this file carries one (a from-scratch port of tools/bios/lh5.py,
  validated byte-for-byte against it, see tools/bios/test_vtx_analyser.py).

  Award/Phoenix 6.00PG keeps the 25-byte ItemAward records in `_ITEM.BIN`
  (member type 0x40B5) or embedded in the F-segment half of the 0x5000 System
  BIOS member, following that image's page table.  Both layouts are decoded
  from the ROM itself; the label reference is an `(index, group)` selector into
  `_EN_CODE.BIN`, not a relocated pointer, which is why no expander is needed.
  A live F-segment dump supplied by the caller is still preferred when present.

  Phoenix/TrustedCore is the third container (version 5): the WinPhlash .WPH is
  a 1 MiB flash image plus the flasher's PE payload, the image has a BCP module
  chain (BCPSEGMENT/BCPSYS, Prev-linked headers, LZINT payloads), and the setup
  item is a TEMPLAT code chain with an NVRAM token.  The measured HP images do
  not write VM_CR, so this core's evidence-rich answer is usually a named
  refusal; see docs/TRUSTEDCORE_VTX_ANALYSIS.md.

  A FILE IS NOT A CORE
  --------------------
  A 4 MiB flash may hold one 4 MiB AMI image, or two 1 MiB images from
  different vendors.  VtxRomScan() bounds the firmware cores inside a file
  (AMIBIOSC headers, Award *MRB* markers, Award -lh5- tables), and the caller
  analyses each slice with VtxRomAnalyse() and reports one verdict per core.

  WHERE IT RUNS
  -------------
  The module is freestanding C: no libc, no allocation, no recursion, no
  floating point.  The caller supplies two buffers (see VTX_WORKSPACE) and the
  image.  The same source is compiled by the host test with VTX_HOST_BUILD and
  by the firmware with <Uefi.h>.  VtxReadRom() - the code that actually reads
  the flash at runtime - lives in vtx_rom_read.c and is not part of this
  module's host build; see its header for why.

  WHAT IT DOES NOT DO (milestone 1)
  ---------------------------------
  No CMOS read, no CMOS write, no flash write, no reset.  Those are milestone
  2 and every one of them is gated on this module's answer plus a verify-
  before-write check on the live CMOS (docs/CMOS_TOGGLE_DESIGN.md section 4).

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef VTX_ROM_ANALYSE_H_
#define VTX_ROM_ANALYSE_H_

#include "vtx_types.h"

//
// Version of the answer this module produces.  Bumped when a field changes
// meaning, so a caller that logs it can tell two runs apart.
//
//   3  the setup-item bit map (MapClaims/MapVerdict/MapCollision*/Presence) and
//      the labelled revision-transfer fields (Provenance/Inferred*).
//   4  the AMD SVM target (VM_CR/MSR 0xC0010114): Svm* fields, the AMD gate
//      sources, and the NO_GATE positive answer.
//   5  the Phoenix/TrustedCore core: the BCP module chain, the LZINT decoder's
//      space-filled dictionary, the TEMPLAT/STRINGS setup item, and the Tc*
//      fields that name the MSR the item's consumer writes.
//
#define VTX_ROM_ANALYSIS_VERSION  5u

//
// The largest number of ROM parts the AMIBIOS8 chain walk will follow.  The
// measured images have 21 or 22 links (one of them the known false entry at
// 0xB9308, see docs/ASUS_AMI_MSR3A_VTX_TRACE.md section 14.3); 64 is room to
// grow without letting a corrupt chain spin.
//
#define VTX_MAX_PARTS             64u

//
// The largest number of SLAB blocks the container parse will accept.  The
// measured images have 42; the bound keeps a corrupt header from overrunning
// the span array.
//
#define VTX_MAX_BLOCKS            128u

//
// The largest exclusion table read from a decoded SLAB.  The length is read
// from the image, never assumed: the ASUS controls happen to carry 76 entries,
// but the measured corpus tables run from 32 to 84 entries and each image's
// derived byte is covered by its own table.  This bound only keeps a corrupt
// table from overrunning the array.
//
#define VTX_MAX_EXCLUSIONS        128u

//
// Diversity bounds.  A writer set larger than this, or a checksum set larger
// than 2, is not a shape this module knows and is refused rather than
// truncated.
//
#define VTX_MAX_WRITERS           4u
#define VTX_MAX_CHECKSUMS         2u
#define VTX_MAX_EVIDENCE          64u
#define VTX_MAX_EXCLUSION_BYTES   256u

//
// The setup-item bit map.  A claim is one item the image's own code or record
// table declares, reduced to the CMOS bits it occupies.  The measured corpus
// declares 107-168 AMI questions per image (the whole token inventory read
// through the writer's own setup reader) and fewer than 100 Award records in
// `_ITEM.BIN`; 256 is room to grow.  A map that would exceed the bound is
// reported as truncated and never yields a "free" verdict, because a truncated
// map cannot prove absence.
//
#define VTX_MAX_MAP_CLAIMS        256u

//
// The page ranges of one Award embedded table (the F-segment page table at
// F000:0x1F85D names them; the measured tables have up to 20 non-empty rows).
// The map only covers the ranges the image names, so a table with more ranges
// than this is reported as truncated rather than silently half-read.
//
#define VTX_MAX_AWARD_RANGES      40u

//
// Where an answer came from.  DERIVED is the only provenance this module ever
// produces by itself: it means every field came out of the bytes it was given
// and passed every gate.  INFERRED_FROM_REVISION is applied by the caller
// (VtxResultMarkInferred) when a *later* image of the same board derives a bit
// that this image's own map leaves unclaimed and this image carries no VT item
// at all.  It is deliberately a different enum value AND a different result
// field set, so no consumer can print an inferred bit as a derived one by
// accident: an inferred result keeps Refused = TRUE and Target = NONE.
//
typedef enum {
  VTX_PROVENANCE_DERIVED = 0,
  VTX_PROVENANCE_INFERRED_FROM_REVISION
} VTX_PROVENANCE;

/**
  The collision check's answer for the derived bit.

  UNKNOWN   the map could not be built, or is incomplete, so nothing is proved.
  FREE      every setup item the image declares was mapped, and none of them
            claims the derived bit.
  COLLIDES  another item claims the derived bit: a strong signal that the
            token->CMOS arithmetic is wrong for this image.
**/
typedef enum {
  VTX_MAP_UNKNOWN = 0,
  VTX_MAP_FREE,
  VTX_MAP_COLLIDES
} VTX_MAP_VERDICT;

/**
  Hidden versus absent.

  VISIBLE  the image's own string table carries the VT-x item title.
  HIDDEN   the image's code reads a setup token for the MSR-0x3A gate and its
           bit is unclaimed by every other item, but no item title exists.  The
           F9/x `Intel(R) Virtualization Technology` item is present in the
           firmware and simply not shown.
  ABSENT   the image never reads a setup token for that gate: there is no item
           to hide.
  UNKNOWN  no map, or the bit is claimed by an unidentified item.
**/
typedef enum {
  VTX_ITEM_UNKNOWN = 0,
  VTX_ITEM_VISIBLE,
  VTX_ITEM_HIDDEN,
  VTX_ITEM_ABSENT
} VTX_ITEM_PRESENCE;

/**
  What kind of thing declared one map claim.
**/
typedef enum {
  VTX_CLAIM_AMI_TOKEN = 0,   ///< a `mov ax,<token>`; `lcall <setup reader>` site
  VTX_CLAIM_AWARD_RECORD,    ///< a 25-byte ItemAward record in the table
  VTX_CLAIM_AMD_CMOS         ///< an AMD direct-CMOS read (`out 0x70/0x72` + bit test)
} VTX_CLAIM_SOURCE;

/**
  How the AMD SVM gate reads the setup item.

  The mechanism differs from Intel's MSR 0x3A in two ways, and both are measured
  in the real K8/K10 corpus:

    TOKEN       the writer reads a 16-bit AMI setup token through the image's
                own setup reader (`mov ax,<token>; lcall <reader>`) and consumes
                the byte - the same arithmetic the Intel path uses;
    CMOS_IMM    a BIOS reads the item directly, with the byte in AL and the mask
                in AH: `mov ax,(mask << 8) | index; call <CMOS helper>`;
    CMOS_INLINE the read is inline: `mov al,<index>; out 0x70; in al,0x71;
                bt ax,<bit>` (or `test al,<mask>`);
    AWARD_RECORD
                a BIOS loads the **byte offset of a 25-byte Award
                `sysbiosMenuStruct` record** into SI (`mov si,<imm16>`) and
                calls the setup engine's item getter.  This is the fourth
                measured shape and it is a *record lookup*, not token
                arithmetic: the getter reads `cmosIndex` at record +8 and
                `cmosMask` at +9, reads the 16-bit CMOS word at that index and
                returns `(word & mask) >> lowest_set_bit(mask)`; when
                `status & 8` (ITEMDISABLE) it returns `biosDefaultIdx` at
                +0x13 instead of the CMOS value.

  CMOS_IMM, CMOS_INLINE and AWARD_RECORD are not token reads, so there is no
  token arithmetic to prove; the byte and mask are the instruction's own
  immediates (CMOS_IMM), or the record's own fields (AWARD_RECORD).  The
  checksum locator and the setup-item map still run unchanged, because those
  are properties of the image, not of the gate.
**/
typedef enum {
  VTX_AMD_GATE_NONE = 0,
  VTX_AMD_GATE_TOKEN,
  VTX_AMD_GATE_CMOS_IMM,
  VTX_AMD_GATE_CMOS_INLINE,
  VTX_AMD_GATE_AWARD_RECORD
} VTX_AMD_GATE_SOURCE;

/**
  One setup item, reduced to the CMOS bits it claims.

  StartBit is the logical bit address (CmosIndex * 8 + bit) over the flat
  0x000..0x7FF byte space the two banks cover, so two claims overlap exactly
  when their [StartBit, StartBit + Width) intervals intersect - including a
  wide field that spans two bytes.  Token is the AMI setup question number, or
  0 for an Award record; Site is the decoded-SLAB offset of the `mov ax,<token>`
  (AMI) or the record offset inside the module that carries the table (Award).
**/
typedef struct {
  UINT16  Token;
  UINT16  StartBit;
  UINT8   Width;
  UINT8   Source;
  UINT32  Site;
} VTX_SETUP_CLAIM;

//
// The largest number of independent firmware cores a single file may carry.
// A file is not a board image: a 4 MiB flash can hold one 4 MiB AMI image, or
// two 1 MiB images from different vendors.  Each region is analysed on its own
// and yields its own verdict.
//
#define VTX_MAX_CORES             8u

//
// LH5 (LZHUFF5) table sizes, from the codec ("-lh5-", LHA):
//   DICBIT 13, MAXMATCH 256, THRESHOLD 3, NP 14, NT 19, NC 510.
// 510+128+4096+256+1024+1024 UINT16 = 14 076 bytes of scratch.  It lives in
// the caller's workspace so the decode path allocates nothing and recurses
// nowhere.
//
#define VTX_LH5_C_LEN     510u
#define VTX_LH5_PT_LEN    0x80u
#define VTX_LH5_C_TABLE   4096u
#define VTX_LH5_PT_TABLE  256u
#define VTX_LH5_TREE      1024u
#define VTX_LH5_NC        510u
#define VTX_LH5_NP        14u
#define VTX_LH5_NT        19u
#define VTX_LH5_MAXMATCH  256u
#define VTX_LH5_THRESHOLD 3u
#define VTX_LH5_DICSIZ    0x1000u

#define VTX_OFFSET_NONE   0xFFFFFFFFu

/**
  The LH5 decoder's scratch.  Opaque to callers; keep it inside VTX_WORKSPACE.
**/
typedef struct {
  CONST UINT8  *Src;
  UINT32       SrcLen;
  UINT32       Pos;
  UINT16       BitBuf;
  UINT8        SubBitBuf;
  UINT8        BitCount;
  UINT16       CLen[VTX_LH5_C_LEN];
  UINT16       PtLen[VTX_LH5_PT_LEN];
  UINT16       CTable[VTX_LH5_C_TABLE];
  UINT16       PtTable[VTX_LH5_PT_TABLE];
  UINT16       Left[VTX_LH5_TREE];
  UINT16       Right[VTX_LH5_TREE];
} VTX_LH5_STATE;

/**
  Caller-supplied scratch for one analysis.

  DecodeBuffer must be at least as large as the largest part the image
  declares in its ExpSize field (384 095 bytes for the measured 1 MiB ASUS
  images; a caller that wants a fixed size should provide 512 KiB).  When a
  needed part is larger the analysis refuses with VTX_REFUSED_WORKSPACE_SMALL
  instead of producing a partial decode.

  Lh5 is written and read only by the decoder; the caller must not touch it.
**/
typedef struct {
  UINT8  *DecodeBuffer;
  UINTN   DecodeSize;
  VTX_LH5_STATE  Lh5;
} VTX_WORKSPACE;

/**
  Which firmware core produced the answer.
**/
typedef enum {
  VTX_CORE_UNKNOWN = 0,
  VTX_CORE_AMI95,                  ///< AMIBIOS8 / AMI95 part chain ("AMIBIOSC")
  VTX_CORE_PHOENIX_AWARD_600PG,    ///< Award 6.00PG container with the Phoenix banner
  VTX_CORE_PHOENIX_TRUSTEDCORE     ///< Phoenix FirstBIOS/TrustedCore BCP module chain
} VTX_CORE;

/**
  What the analysis found, if it found anything.
**/
typedef enum {
  VTX_TARGET_NONE = 0,
  VTX_TARGET_AMI_CMOS,
  VTX_TARGET_AWARD_CMOS,
  VTX_TARGET_AMD_SVM             ///< the gate is VM_CR (MSR 0xC0010114), not MSR 0x3A
} VTX_TARGET;

/**
  Which CMOS bank the derived index lives in.

  The bank is not decoration: a logical byte >= 0x80 is reached through ports
  0x72/0x73 as index-0x80, and the ROM's own reader proves that split (it
  compares the logical byte with 0x80 and subtracts it).  A module that
  ignored the bank would set the wrong bit on this board.
**/
typedef enum {
  VTX_BANK_NONE = 0,
  VTX_BANK_STANDARD,               ///< logical 0x00..0x7F, ports 0x70/0x71
  VTX_BANK_EXTENDED                ///< logical 0x80..0xFF, ports 0x72/0x73
} VTX_CMOS_BANK;

/**
  Where the Award item record was read from.

  The F-segment dump is the runtime truth and is preferred when the caller has
  one.  Since 6.00PG keeps the 25-byte records inside an LH5 member that POST
  expands, the same records can also be recovered from the ROM alone.  Two
  layouts carry them:

    * `_ITEM.BIN` (type 0x40B5) holds the records as its whole payload - the
      Dell 713D1P53/713D1S50 layout;
    * Gigabyte embeds the records in the **F-segment half of the 0x5000 System
      BIOS member** and points at them with the page table at F000:0x1F85D;
      there is no 0x40B5 member at all.

  Both are ROM routes, but they are distinct evidence and the caller reports
  which one answered.
**/
typedef enum {
  VTX_AWARD_ITEM_NONE = 0,
  VTX_AWARD_ITEM_FSEG,             ///< a caller-supplied expanded F-segment dump
  VTX_AWARD_ITEM_ROM,              ///< the decompressed _ITEM.BIN member itself
  VTX_AWARD_ITEM_ROM_EMBEDDED      ///< 0x5000 F-segment half via its page table
} VTX_AWARD_ITEM_SOURCE;

/**
  A checksum that covers setup bytes, as the image itself computes it.
**/
typedef enum {
  VTX_CHECKSUM_NONE = 0,
  VTX_CHECKSUM_AMI_3E3F,           ///< 0x3E/0x3F: sum of 0x37..bound minus a table
  VTX_CHECKSUM_AMI_2E2F,           ///< 0x2E/0x2F: sum of 0x10..0x2D
  VTX_CHECKSUM_AWARD_CMOS          ///< Award loop: window and storage read from its own immediates
} VTX_CHECKSUM_KIND;

/**
  One derived checksum, with the bytes it is stored in and the range it covers.

  Start/End are LOGICAL CMOS byte indices, inclusive.  Storage is big-endian:
  StorageHi holds bits 15:8 and StorageLo bits 7:0, for every checksum in this
  family (proved from the writers' own mov/call sequences).
**/
typedef struct {
  VTX_CHECKSUM_KIND Kind;
  UINT8             StorageHi;
  UINT8             StorageLo;
  UINT8             Start;
  UINT8             End;
  UINT8             LastSummed;     ///< last byte actually summed after exclusions
  UINT16            BytesSummed;    ///< how many bytes enter the sum
  BOOLEAN           CoversTarget;   ///< TRUE when the derived byte is inside the sum
  UINT32            Site;           ///< see the field comment in VTX_ROM_ANALYSIS
  UINT16            ExclusionCount;
  UINT8             Exclusions[VTX_MAX_EXCLUSION_BYTES];
} VTX_CHECKSUM;

/**
  A refusal reason.  The numeric code is what tests assert on; the string is
  what a log shows.  VTX_OK is the only non-refusal.
**/
typedef enum {
  VTX_OK = 0,
  VTX_REFUSED_ROM_TOO_SMALL,
  VTX_REFUSED_UNKNOWN_CORE,
  VTX_REFUSED_WORKSPACE_SMALL,
  VTX_REFUSED_AMI_NO_ABC,
  VTX_REFUSED_AMI_BAD_CHAIN,
  VTX_REFUSED_AMI_LH5_FAILED,
  VTX_REFUSED_AMI_NO_SLAB,
  VTX_REFUSED_AMI_NO_POST_CSEG,
  VTX_REFUSED_AMI_NO_WRITER,
  VTX_REFUSED_AMI_AMBIGUOUS_WRITER,
  VTX_REFUSED_AMI_WRITER_SHAPE,
  VTX_REFUSED_AMI_NO_CROSS_CHECK,
  VTX_REFUSED_AMI_NO_DECODER,
  VTX_REFUSED_AMI_NO_BANK_ROUTE,
  VTX_REFUSED_AMI_NO_CHECKSUM,
  VTX_REFUSED_AMI_CHECKSUM_NOT_COVER,
  VTX_REFUSED_AMI_NO_ITEM_STRING,
  VTX_REFUSED_AWARD_NOT_AWARD,
  VTX_REFUSED_AWARD_NO_SYSTEM_BIOS,
  VTX_REFUSED_AWARD_NO_CHECKSUM,       ///< no CMOS-indexed sum loop exists at all
  VTX_REFUSED_AWARD_CHECKSUM_SHAPE,    ///< a sum loop exists but this module cannot read its shape
  VTX_REFUSED_AWARD_NEEDS_FSEG,
  VTX_REFUSED_AWARD_NO_ITEM,
  VTX_REFUSED_AWARD_AMBIGUOUS_ITEM,
  VTX_REFUSED_AWARD_ITEM_OUTSIDE,
  VTX_REFUSED_AMI_MAP_COLLIDES,        ///< another setup item claims the derived bit
  VTX_REFUSED_AMD_NO_VM_CR_WRITER,     ///< VM_CR is read but never written, and no SVM CPUID test
  VTX_REFUSED_AMD_NO_SVM_CPUID,        ///< no CPUID.80000001H:ECX[2] test proves CPU capability
  VTX_REFUSED_AMD_GATE_SHAPE,          ///< a VM_CR writer exists but no setup-item gate is in its shape
  VTX_REFUSED_AMD_RECORD_SHAPE,        ///< an award-record gate: the operand is not a proven item record, or the image's item getter is absent
  VTX_REFUSED_AMD_AMBIGUOUS_WRITER,    ///< two VM_CR writers disagree on the gate bit
  VTX_REFUSED_AMD_NO_ITEM_STRING,      ///< the AMD item title is absent from the image's strings
  VTX_REFUSED_AMD_CHECKSUM_NOT_COVER,  ///< the gate byte is inside the image's exclusion table
  VTX_REFUSED_AMD_MAP_COLLIDES,        ///< another setup item claims the AMD gate bit
  VTX_REFUSED_TC_NOT_PHOENIX,          ///< no BCPSEGMENT/BCPSYS structure: not TrustedCore
  VTX_REFUSED_TC_NO_CHAIN,             ///< BCPSYS names no walkable module chain
  VTX_REFUSED_TC_BAD_MODULE,           ///< a module header or payload is outside the image
  VTX_REFUSED_TC_COMPRESSION,          ///< a module uses a codec this module does not decode
  VTX_REFUSED_TC_LZINT_FAILED,         ///< an LZINT (packed=5) module did not decode
  VTX_REFUSED_TC_NO_ITEM,              ///< no virtualization item in the TEMPLAT records
  VTX_REFUSED_TC_ITEM_NO_CONSUMER,     ///< the item's token is never read by any module
  VTX_REFUSED_TC_GATE_NOT_VM_CR,       ///< the token's consumer writes an MSR that is not VM_CR
  VTX_REFUSED_TC_GATE_SHAPE,           ///< a VM_CR access exists but no setup-token gate is in its shape
  VTX_REFUSED_TC_TOKEN_UNRESOLVED,     ///< a token-gated VM_CR writer exists, but no token->CMOS map
  VTX_REFUSAL_MAX
} VTX_REFUSAL;

/**
  One derived fact, with the exact byte it came from.

  Three offset spaces are kept apart on purpose, because collapsing them is
  how "the analyser found it" turns into "the analyser found something":

    RomOffset      offset in the ROM image the caller passed in, or
                   VTX_OFFSET_NONE when the fact is not a literal ROM byte
                   (all AMI code lives LH5-compressed);
    PartRomOffset  offset in the ROM image of the payload of the part the fact
                   was decoded from, or VTX_OFFSET_NONE;
    DecodedOffset  offset inside that decoded part, or VTX_OFFSET_NONE.

  So an AMI fact always satisfies: it is at DecodedOffset of the part whose
  payload starts at PartRomOffset.  An Award fact found in the raw image uses
  RomOffset; an Award fact found in a decoded member uses PartRomOffset +
  DecodedOffset.
**/
typedef struct {
  CONST CHAR8  *Fact;              ///< static text naming the fact
  UINT32       RomOffset;
  UINT32       PartRomOffset;
  UINT32       DecodedOffset;
  UINT32       Value;
  UINT32       Aux;
} VTX_EVIDENCE;

/**
  The answer, or the reason there is none.
**/
typedef struct {
  UINT32       Version;
  VTX_TARGET   Target;
  VTX_CORE     Core;
  CHAR8        Vendor[24];
  CHAR8        BiosVersion[40];

  //
  // --- AMI container (VTX_CORE_AMI95) ---
  //
  UINT32       AmiAbcRomOffset;    ///< "AMIBIOSC" header offset in the image
  UINT16       AmiAbcVersion;      ///< the four ASCII version digits, e.g. 0x3038 for "0800"
  UINT16       AmiPartCount;
  UINT16       AmiPartsDecoded;
  UINT16       AmiPartsRejected;   ///< LH5 failures that did not stop the analysis
  UINT32       AmiSlabPartRomOffset;  ///< ROM offset of the SLAB part's payload
  UINT32       AmiSlabSize;           ///< decoded SLAB length
  UINT32       AmiPostCsegDecoded;    ///< decoded-SLAB offset of the POST_CSEG block
  UINT32       AmiPostCsegSize;
  UINT32       AmiRunCsegDecoded;     ///< decoded-SLAB offset of the RUN_CSEG block

  //
  // --- the answer ---
  //
  UINT16       SetupToken;         ///< the imm16 the gate loads (AMI token, or the award-record offset)
  UINT8        FieldWidth;         ///< token width in bits (0 means 16)
  VTX_CMOS_BANK Bank;
  UINT8        CmosIndex;          ///< port index inside the bank
  UINT16       CmosMask;
  UINT8        CmosBit;            ///< lowest bit of CmosMask
  UINT32       WriterCount;
  UINT32       WriterSites[VTX_MAX_WRITERS];   ///< decoded-SLAB offsets (AMI)
  UINT32       TokenSites[VTX_MAX_WRITERS];    ///< decoded-SLAB offsets (AMI)
  UINT32       SetupReaderAddress; ///< (segment << 16) | offset of the lcall target
  UINT16       CrossCheckToken;    ///< the second, different-width token
  UINT32       CrossCheckSite;     ///< decoded-SLAB offset of its mov ax,<token>

  //
  // --- the AMD SVM target (VTX_TARGET_AMD_SVM) ---
  //
  // The gate is VM_CR, MSR 0xC0010114: bit 4 SVMDIS (1 = SVM disabled), bit 3
  // LOCK (1 = SVMDIS cannot change until reset).  The BIOS's job is only not to
  // lock SVMDIS; EFER.SVME is set later by software.
  //
  // SvmCrValueExpected is the value the writer produces on the path that sets
  // SVMDIS (0x18 = SVMDIS+LOCK, "locked off"; 0x08 = LOCK only, "lock-only";
  // 0x10 = SVMDIS only; 0x00 = neither bit touched).  It is reconstructed from
  // the manipulated immediates, not read from the MSR: the reset value of the
  // bits the writer does not touch is assumed zero, which is the documented
  // reset state.  SvmCrValueOther is the value on the other branch of a
  // conditional writer (0x08 for M3A32's enable path, 0x00 when the gate skips
  // the writer entirely); SvmCrValueHasOther says whether that branch exists.
  //
  // SvmNoGate is the distinct positive answer: the image has an SVM capability
  // test (CPUID.80000001H:ECX[2]), carries AMD identity (the literal
  // `AuthenticAMD` vendor string, or the image's own decoded AMD item title),
  // and never writes VM_CR at all, so software can set EFER.SVME with no CMOS
  // change.  It is a non-refused result with no CMOS bit; it is not the same
  // thing as "the analyser found nothing".
  //
  UINT32       SvmWriterCount;
  UINT32       SvmWriterSites[VTX_MAX_WRITERS];   ///< decoded-SLAB (AMI) or decoded-member (Award) offsets
  UINT32       SvmWrmsrSites[VTX_MAX_WRITERS];    ///< the wrmsr each site reaches, in the same offset space
  UINT32       SvmReadSites;       ///< VM_CR accesses that never write
  UINT32       SvmCrValueExpected;
  UINT32       SvmCrValueOther;
  BOOLEAN      SvmCrValueHasOther;
  BOOLEAN      SvmCpuidCheck;      ///< an architectural CPUID.80000001H:ECX[2] test exists
  UINT32       SvmCpuidSite;
  BOOLEAN      SvmCpuidOtherCheck; ///< a CPUID.80000008H feature test precedes the gate
  UINT32       SvmCpuidOtherSite;
  VTX_AMD_GATE_SOURCE SvmGateSource;
  UINT32       SvmGateSite;        ///< the mov ax,<imm16> or mov al,<imm8> of the gate
  UINT8        SvmGateValue;       ///< the gate-bit value that selects the SVMDIS-setting path
  BOOLEAN      SvmNoGate;          ///< positive NO_GATE answer; Target is AMD_SVM, not refused

  //
  // --- checksums ---
  //
  UINT8        ChecksumCount;
  VTX_CHECKSUM Checksums[VTX_MAX_CHECKSUMS];
  VTX_CHECKSUM_KIND ChecksumKind;  ///< the one that covers the target
  UINT32       ChecksumSites[2];   ///< same space as Checksums[].Site
  UINT8        CoverageStart;
  UINT8        CoverageEnd;
  BOOLEAN      CoverageCoversTarget;

  //
  // --- Award item (VTX_CORE_PHOENIX_AWARD_600PG, F-segment route) ---
  //
  UINT32       AwardMemberCount;       ///< LHA members the table walk accepted
  UINT32       AwardSystemBiosRomOffset; ///< ROM offset of the 0x5000 payload
  UINT32       AwardSystemBiosSize;    ///< its decoded size
  UINT32       AwardChecksumRomOffset; ///< ROM offset of the 0x2E/0x2F loop
  UINT16       AwardStatus;            ///< ItemAward.status (bit 0x8000 = hidden in awdbedit's model)
  UINT8        AwardBiosDefault;
  UINT8        AwardSetupDefault;
  UINT32       AwardRecordFsegOffset;  ///< record offset in the answering image (dump or decoded _ITEM.BIN)
  UINT32       AwardLabelFsegOffset;   ///< label string offset in the answering image

  //
  // --- Award item, ROM route (no F-segment dump needed) ---
  //
  VTX_AWARD_ITEM_SOURCE AwardItemSource; ///< which route answered (FSEG is preferred)
  UINT32       AwardItemModuleOffset;  ///< ROM route: record offset in the answering module (F-segment offset for the embedded layout)
  UINT32       AwardLabelModuleOffset; ///< ROM route: label string offset inside decoded _EN_CODE.BIN
  UINT16       AwardItemMin;           ///< ROM route: itemMinIndex (first option index)
  UINT16       AwardItemMax;           ///< ROM route: itemMaxIndex (last option index)
  BOOLEAN      AwardDefaultsOutsideOptions; ///< the record's default indices are not option indices; selector identity stands

  //
  // --- Phoenix/TrustedCore (VTX_CORE_PHOENIX_TRUSTEDCORE) ---
  //
  // The image is the flash half of a WinPhlash `.WPH` file (a 1 MiB Phoenix
  // image followed by the Windows flasher's PE payload).  Inside it, the BCP
  // module chain starts at BCPSYS+0x77 and each module's Prev field links to
  // the previous one; each payload is either raw (isPacked=0) or LZINT
  // (isPacked=5, LHA -lh5- with an 8 KiB dictionary pre-filled with spaces).
  //
  // The setup item is a Phoenix TEMPLAT "code chain", not an AMI token and not
  // an Award 25-byte record: `[mode][len][item-string call][description call]
  // [jump table][token][option calls]`.  The item string is resolved through
  // the STRINGS module's 2-byte pointer table (header 0x1C).  The token is an
  // NVRAM token; the code that reads it is the gate.  These fields name that
  // chain and the MSR the consumer actually writes.
  //
  UINT32       TcImageSize;            ///< the flash image inside the file (power-of-two prefix)
  UINT32       TcBcpsysOffset;         ///< ROM offset of the "BCPSYS" name
  UINT32       TcModuleCount;          ///< modules the Prev chain walked
  UINT32       TcModulesDecoded;       ///< modules copied/LZINT-decoded
  UINT32       TcLzintModules;         ///< modules decoded with isPacked=5
  UINT32       TcStringModuleOffset;   ///< ROM offset of the STRPACK module's header
  UINT32       TcTemplateModuleOffset; ///< ROM offset of the TEMPLAT module's header
  UINT32       TcItemTemplateOffset;   ///< decoded TEMPLAT offset of the code-chain record
  UINT32       TcItemStringCall;       ///< the record's item-string call (trimmed STRINGS offset)
  UINT32       TcItemTitleOffset;      ///< decoded STRINGS offset of the title text
  UINT16       TcItemToken;            ///< the record's NVRAM token
  UINT16       TcItemOptionEnabled;    ///< the "Enabled" option string call (evidence)
  UINT32       TcConsumerModuleOffset; ///< ROM offset of the module holding the token read
  UINT32       TcConsumerSite;         ///< decoded offset of the `mov ax,<token>` in that module
  UINT32       TcGateMsr;              ///< the MSR the token's consumer writes (0 if unknown)
  UINT32       TcVmCrWriterSite;       ///< decoded offset of a literal VM_CR access, or NONE
  UINT32       TcVmCrWriterModule;     ///< ROM offset of the module holding it, or NONE
  BOOLEAN      TcItemFound;            ///< a virtualization item was decoded from TEMPLAT/STRINGS
  BOOLEAN      TcVmCrWriterFound;      ///< a literal `mov ecx,0xC0010114` exists in the decoded image

  //
  // --- the setup-item bit map, and the collision check it enables ---
  //
  // The map enumerates every setup item the image itself declares and reduces
  // each to the CMOS bits it claims:
  //
  //   * AMI: every `mov ax,<token>` followed by `lcall <the writer's own setup
  //     reader>` anywhere in the decoded SLAB.  The same reader entry the
  //     MSR-0x3A writer calls is the one function whose argument is proved to
  //     be a setup question (the writer decodes the returned byte), so every
  //     call to it is a setup-item read.  The token->CMOS arithmetic is the
  //     image's own (AmiCheckDecoder proves it before this map is built).
  //   * Award: every 25-byte ItemAward record in the module that carries the
  //     table, its cmosIndex at +8 and cmosMask at +9.
  //
  // MapVerdict answers the fifth check: does any item *other than the derived
  // one* claim the derived bit?  FREE corroborates the derivation; COLLIDES
  // refuses (VTX_REFUSED_AMI_MAP_COLLIDES) when the image would otherwise
  // answer, and is recorded-not-applied when an earlier gate already refused.
  //
  UINT32       MapClaimCount;      ///< distinct claims stored in MapClaims
  UINT32       MapClaimsSeen;      ///< items examined (>= MapClaimCount; the verdict's basis)
  UINT32       MapCallSites;       ///< AMI: call sites the scan examined
  BOOLEAN      MapComplete;        ///< the enumeration covered the whole table/module
  BOOLEAN      MapTruncated;       ///< the enumeration may have missed items; FREE is never reported
  VTX_MAP_VERDICT MapVerdict;
  UINT32       MapCollisionCount;  ///< items that claim the derived bit
  UINT16       MapCollisionToken;  ///< the first such AMI token (0 when Award)
  VTX_CMOS_BANK MapCollisionBank;  ///< the claimant's bank
  UINT8        MapCollisionIndex;  ///< its CMOS index inside that bank
  UINT16       MapCollisionMask;   ///< its mask at that byte
  UINT32       MapCollisionSite;   ///< its call site / record offset
  VTX_ITEM_PRESENCE Presence;      ///< hidden versus absent (see the enum)
  UINT16       MapGateStartBit;    ///< AMD direct gate: the item being derived, as a bit address
  UINT8        MapGateWidth;
  BOOLEAN      MapGateKnown;       ///< the AMD gate has been added as a self claim
  VTX_SETUP_CLAIM MapClaims[VTX_MAX_MAP_CLAIMS];

  //
  // --- inferred_from_revision: labelled speculation, NEVER an answer ---
  //
  // Filled only by VtxResultMarkInferred(), which refuses to touch anything but
  // a refused result with no target.  An inferred result therefore still has
  // Refused = TRUE and Target = VTX_TARGET_NONE, and the bit lives here, not in
  // CmosIndex/CmosMask - so a consumer that keys on Target cannot mistake it for
  // a derived answer.  InferredSourceSha256 is the raw 32-byte digest of the
  // later image whose *derived* (gated) bit was transferred.
  //
  VTX_PROVENANCE Provenance;
  BOOLEAN      Inferred;
  VTX_CMOS_BANK InferredBank;
  UINT8        InferredIndex;
  UINT16       InferredMask;
  UINT8        InferredBit;
  UINT8        InferredFieldWidth;
  BOOLEAN      InferredAgreesWithOwnToken; ///< this image's own writer decodes to the same bit
  CHAR8        InferredSourceVersion[40];  ///< the source image's BIOS version/label, verbatim
  UINT8        InferredSourceSha256[32];   ///< the source image's SHA-256 (raw)

  //
  // --- provenance and verdict ---
  //
  UINT32       EvidenceCount;
  VTX_EVIDENCE Evidence[VTX_MAX_EVIDENCE];
  BOOLEAN      Refused;
  VTX_REFUSAL  Refusal;
  CONST CHAR8  *Reason;            ///< static text; never NULL
  CHAR8        ReasonDetail[96];   ///< optional dynamic detail; always NUL-terminated
} VTX_ROM_ANALYSIS;

/**
  One firmware core region inside a file.

  Offset/Size are file-relative and name the slice the analyser must be given.
  Core is predicted from the container signature; the analysis of the slice is
  what proves it.  A file that carries an Award image followed by an AMI image
  yields two regions and therefore two verdicts.
**/
typedef struct {
  UINT32       Offset;         ///< file offset of the core image
  UINT32       Size;           ///< its length in bytes
  VTX_CORE     Core;           ///< predicted core (AMI95 or Phoenix-Award)
  UINT32       Signature;      ///< file offset of the ABC header or *MRB* marker
  CONST CHAR8  *Route;         ///< static text naming the signature that found it
} VTX_ROM_REGION;

/**
  Scan a file for embedded firmware cores.

  The signatures are structural, not names and not fixed offsets:

    * `AMIBIOSC` headers, with the region bounded by the flash size class that
      contains the header and whose part chain walks inside the slice;
    * `*MRB*` end markers, with the region bounded by the size class that ends
      at the marker;
    * an Award `-lh5-` member table, used to confirm the region an occurrence
      belongs to (the end marker is still required: a bare table is not a
      complete Award image).

  Every size class that contains a signature is tried; a 4 MiB AMI image whose
  ABC header sits at 0x3CFFEA is one 4 MiB core, not a 1 MiB core plus three
  unknown MiB, because the smaller window fails the part-chain walk.

  @param[in]  File       The container.  Never written.
  @param[in]  FileSize   Its size.
  @param[out] Regions    Receives up to Capacity regions, in file order.
  @param[in]  Capacity   Size of Regions (VTX_MAX_CORES is the bound).
  @retval The number of regions found (0 when no core signature validates).
**/
UINT32
VtxRomScan (
  IN  CONST UINT8     *File,
  IN  UINT32          FileSize,
  OUT VTX_ROM_REGION  *Regions,
  IN  UINT32          Capacity
  );

/**
  Analyse one ROM image.

  @param[in]  Rom          The image.  Never written.
  @param[in]  RomSize      Its size in bytes.
  @param[in]  FSegment     Optional live F-segment dump (0xF0000..0xFFFFF), or
                           NULL when the caller has none.  Only the Award core
                           consumes it; passing it for an AMI image is harmless.
  @param[in]  FSegmentSize Its size (at most 64 KiB; a larger buffer is read as
                           the first 64 KiB).
  @param[in]  Work         Caller scratch; see VTX_WORKSPACE.
  @param[out] Result       Filled in on every path, including refusals.

  @retval TRUE   Result->Refused is FALSE and Target names the derived bit.
  @retval FALSE  Result->Refused is TRUE and Result->Reason says why.
**/
BOOLEAN
VtxRomAnalyse (
  IN  CONST UINT8   *Rom,
  IN  UINTN         RomSize,
  IN  CONST UINT8   *FSegment OPTIONAL,
  IN  UINTN         FSegmentSize,
  IN  VTX_WORKSPACE *Work,
  OUT VTX_ROM_ANALYSIS *Result
  );

/**
  One AMIBIOS8 part, as the chain describes it.

  Exposed because the host test harness has to decode every part of an image to
  prove the C LH5 decoder byte-identical to tools/bios/lh5.py, and it must do so
  through the same walk and the same decoder the analyser uses - a second
  implementation in the test would prove nothing.
**/
typedef struct {
  UINT32   Offset;        ///< part header, ROM offset
  UINT32   DataOffset;    ///< payload, ROM offset
  UINT32   PayloadSize;   ///< bytes of payload in the image
  UINT32   ExpSize;       ///< decoded size (compressed parts)
  UINT8    PartId;
  BOOLEAN  Stored;        ///< payload is verbatim (IsComprs bit 7, or a CIM-X id)
} VTX_AMI_PART;

/**
  Walk the AMIBIOS8 part chain of an image.

  @param[out] PartCount  Number of parts stored in Parts.
  @retval FALSE  no "AMIBIOSC" header, or the chain leaves the image or loops.
**/
BOOLEAN
VtxAmiPartWalk (
  IN  CONST UINT8   *Rom,
  IN  UINT32        RomSize,
  OUT VTX_AMI_PART  *Parts,
  IN  UINT32        Capacity,
  OUT UINT32        *PartCount
  );

/**
  Decode one part.

  A stored part is returned as a view into Rom (no copy, nothing to free).  A
  compressed part is LH5-decoded into Work->DecodeBuffer, which must be at least
  as large as the part's ExpSize.

  @param[out] Data       Decoded bytes.
  @param[out] DataSize   Their length (== ExpSize for compressed parts).
  @param[out] Consumed   Packed bytes the decoder read (compressed parts only).
  @retval FALSE  the payload leaves the image, does not fit the buffer, or the
                 LH5 stream is not valid.
**/
BOOLEAN
VtxAmiPartDecode (
  IN  CONST UINT8        *Rom,
  IN  UINT32             RomSize,
  IN  CONST VTX_AMI_PART *Part,
  IN  VTX_WORKSPACE      *Work,
  OUT CONST UINT8        **Data,
  OUT UINT32             *DataSize,
  OUT UINT32             *Consumed
  );

/**
  The static name of a refusal code (never NULL, always ASCII).
**/
CONST CHAR8 *
VtxRefusalName (
  IN VTX_REFUSAL Refusal
  );

/**
  The static name of a core (never NULL).
**/
CONST CHAR8 *
VtxCoreName (
  IN VTX_CORE Core
  );

/**
  The static name of a checksum kind (never NULL).
**/
CONST CHAR8 *
VtxChecksumName (
  IN VTX_CHECKSUM_KIND Kind
  );

/**
  The static name of a CMOS bank (never NULL).
**/
CONST CHAR8 *
VtxBankName (
  IN VTX_CMOS_BANK Bank
  );

/**
  The static name of a map verdict (never NULL): "unknown", "free", "collides".
**/
CONST CHAR8 *
VtxMapVerdictName (
  IN VTX_MAP_VERDICT Verdict
  );

/**
  The static name of an item-presence classification (never NULL):
  "unknown", "visible", "hidden", "absent".
**/
CONST CHAR8 *
VtxPresenceName (
  IN VTX_ITEM_PRESENCE Presence
  );

/**
  The static name of an answer's provenance (never NULL):
  "derived", "inferred_from_revision".
**/
CONST CHAR8 *
VtxProvenanceName (
  IN VTX_PROVENANCE Provenance
  );

/**
  The static name of an AMD gate source (never NULL):
  "none", "token", "cmos-imm", "cmos-inline", "award-record".
**/
CONST CHAR8 *
VtxAmdGateName (
  IN VTX_AMD_GATE_SOURCE Source
  );

/**
  The user-visible sentence for an answer's provenance.

  The boot menu and the offer print this text verbatim, so there is exactly one
  owner of the wording: an inferred bit announces itself as inferred, names the
  later BIOS it came from, and says it was not derived from this image.  A
  derived bit says it came from this image.  Nothing else may compose that
  sentence.

  @param[in]  Result   Any result; Provenance, the bit and (for an inferred
                       answer) InferredSourceVersion are read.
  @param[out] Buffer   Receives the NUL-terminated ASCII sentence, truncated.
  @param[in]  Size     Its size in bytes.
**/
VOID
VtxProvenanceWording (
  IN  CONST VTX_ROM_ANALYSIS  *Result,
  OUT CHAR8                   *Buffer,
  IN  UINTN                   Size
  );

/**
  Label a refused result as a revision-transfer inference.

  This is the only way an inferred bit can enter a result, and it is deliberately
  narrow: it succeeds only when the result already refused (Refused = TRUE) and
  carries no target (Target = VTX_TARGET_NONE).  So an inferred bit can never
  replace, or be mistaken for, a derived answer - the derivation gates still
  decide the answer, and the inference is a separate, labelled field set.  It
  also refuses to overwrite an existing inference (one source per result).

  The caller (the revision-transfer tool) has already established all three
  conditions: the *newer* image's bit is derived and passes the full gate; the
  same bit is unclaimed in this image's own map; and this image carries no VT
  item (Presence is HIDDEN or ABSENT).

  @param[in,out] Result        A refused result from VtxRomAnalyse().
  @param[in]     SourceVersion The later image's BIOS version/label (may be "").
  @param[in]     SourceSha256  Its 32-byte SHA-256 digest.
  @param[in]     Bank          The transferred bit's bank.
  @param[in]     Index         Its CMOS index inside that bank.
  @param[in]     Mask          Its mask at that index.

  @retval TRUE   the result now carries a labelled inference.
  @retval FALSE  the result answers, or already carries one - nothing written.
**/
BOOLEAN
VtxResultMarkInferred (
  IN OUT VTX_ROM_ANALYSIS  *Result,
  IN CONST CHAR8           *SourceVersion,
  IN CONST UINT8           *SourceSha256,
  IN VTX_CMOS_BANK         Bank,
  IN UINT8                 Index,
  IN UINT16                Mask
  );

#endif // VTX_ROM_ANALYSE_H_
