/** @file
  Machine-readable manifest of every emulated instruction FORM and the KAT
  vector that covers it.

  Why this file exists
  --------------------
  Coverage used to be a property of the KAT author's memory: MOVBE was emulated
  for 16/32/64-bit operands while only the 32-bit form had a vector; RDRAND and
  RDSEED wrote 16/32/64-bit destinations while only EAX was tested; the AES and
  PCLMULQDQ handlers accepted an m128 memory operand that no vector executed.
  A vector that names an instruction but exercises one of its operand forms is
  worse than a missing test: it reports green for the forms it never ran.

  This table is the audit made structural.  One row per (instruction, operand
  form) the emulator implements, naming the KAT label that must execute it.
  Two checks consume it:

    * EmulatorKAT.c's KatFormCoverage() runs LAST in the boot battery and
      requires every label in this table to have actually PASSED in this run.
      A form whose vector was deleted, skipped or failed fails the battery by
      name, on the board, with no serial port required.

    * tools/kat_form_coverage.py (verify.yml) cross-checks this table against
      the emulator's own dispatch: every handler called by EmulateOne(), every
      opcode each handler matches, and every form it can encode must appear
      here, and every row here must name a KAT that is defined, registered and
      whose instruction bytes really encode the declared form.  Adding an
      instruction or an opcode to the emulator without adding a vector fails
      the gate.

  A label may cover several rows of the SAME instruction (the table-driven
  vectors do: one POPCNT/SSE4.1 KAT replays a whole encoding table).  Sharing a
  label across different instructions is allowed only for the labels in
  KAT_FORM_COMPOSITE_LABELS below, which are vectors that deliberately execute
  more than one opcode.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef EMULATOR_KAT_FORMS_H_
#define EMULATOR_KAT_FORMS_H_

typedef struct {
  CONST CHAR8  *Instruction;   // mnemonic the emulator implements
  CONST CHAR8  *Form;          // operand/width form, as the audit table names it
  CONST CHAR8  *Kat;           // KAT_PASS label that must pass at boot
  CONST CHAR8  *InsnArray;     // mKatInsn_<InsnArray> holds the encoding
} EMULATOR_KAT_FORM_ENTRY;

//
// Labels that legitimately execute more than one instruction: their KAT body
// drives several opcodes and verifies each (XSAVE_LEGACY_FDP drives XSAVE,
// XSAVE64, XRSTOR and XRSTOR64).  Everything else must have one vector row.
//
#define KAT_FORM_COMPOSITE_LABELS  "XSAVE_LEGACY_FDP"

STATIC CONST EMULATOR_KAT_FORM_ENTRY  mKatForms[] = {
  //
  // MOVBE - memory operand only (Mod=3 is #UD).  Widths 16/32/64, load and
  // store.  The 32-bit pair predates the audit; the 16/64-bit pairs are v61.
  //
  { "MOVBE", "r16, m16 (load)",       "MOVBE_LOAD16",  "MOVBE_load16"  },
  { "MOVBE", "m16, r16 (store)",      "MOVBE_STORE16", "MOVBE_store16" },
  { "MOVBE", "r32, m32 (load)",       "MOVBE_load32",  "MOVBE_load32"  },
  { "MOVBE", "m32, r32 (store)",      "MOVBE_store32", "MOVBE_store32" },
  { "MOVBE", "r64, m64 (load)",       "MOVBE_LOAD64",  "MOVBE_load64"  },
  { "MOVBE", "m64, r64 (store)",      "MOVBE_STORE64", "MOVBE_store64" },

  //
  // RDRAND / RDSEED - 16/32/64-bit destination, Mod=3 only.
  //
  { "RDRAND", "r32", "RDRAND_EAX_behavioral", "RDRAND_EAX_behavioral" },
  { "RDRAND", "r16", "RDRAND_r16",            "RDRAND_r16"            },
  { "RDRAND", "r64", "RDRAND_r64",            "RDRAND_r64"            },
  { "RDSEED", "r32", "RDSEED_EAX_behavioral", "RDSEED_EAX_behavioral" },
  { "RDSEED", "r16", "RDSEED_r16",            "RDSEED_r16"            },
  { "RDSEED", "r64", "RDSEED_r64",            "RDSEED_r64"            },

  //
  // CRC32 - source widths 8/16/32/64, register and memory, and the REX.W
  // destination width for the byte source.
  //
  { "CRC32", "r32, r/m8 (register)",  "CRC32_byte_A",          "CRC32_byte_A"          },
  { "CRC32", "r32, r/m8 (memory)",    "CRC32_BYTE_MEM",        "CRC32_BYTE_MEM"        },
  { "CRC32", "r64, r/m8 (register)",  "CRC32_R64_BYTE_REG",    "CRC32_R64_BYTE_REG"    },
  { "CRC32", "r64, r/m8 (memory)",    "CRC32_R64_BYTE_MEM",    "CRC32_R64_BYTE_MEM"    },
  { "CRC32", "r32, r/m16 (register)", "CRC32_word",            "CRC32_word"            },
  { "CRC32", "r32, r/m16 (memory)",   "CRC32_WORD_MEM",        "CRC32_WORD_MEM"        },
  { "CRC32", "r32, r/m32 (register)", "CRC32_dword",           "CRC32_dword"           },
  { "CRC32", "r32, r/m32 (memory)",   "CRC32_DWORD_MEM",       "CRC32_DWORD_MEM"       },
  { "CRC32", "r64, r/m64 (register)", "CRC32_R64_REG",         "CRC32_R64_REG"         },
  { "CRC32", "r64, r/m64 (memory)",   "CRC32_R64_MEM",         "CRC32_R64_MEM"         },

  //
  // AES-NI - register and m128 forms, plus the Type-4 alignment fault.
  //
  { "AESENC",          "xmm, xmm",  "AESENC_KAT",     "AESENC_KAT"     },
  { "AESENC",          "xmm, m128", "AESENC_MEM",     "AESENC_MEM"     },
  { "AESENCLAST",      "xmm, xmm",  "AESENCLAST_KAT", "AESENCLAST_KAT" },
  { "AESENCLAST",      "xmm, m128", "AESENCLAST_MEM", "AESENCLAST_MEM" },
  { "AESDEC",          "xmm, xmm",  "AESDEC_KAT",     "AESDEC_KAT"     },
  { "AESDEC",          "xmm, m128", "AESDEC_MEM",     "AESDEC_MEM"     },
  { "AESDECLAST",      "xmm, xmm",  "AESDECLAST_KAT", "AESDECLAST_KAT" },
  { "AESDECLAST",      "xmm, m128", "AESDECLAST_MEM", "AESDECLAST_MEM" },
  { "AESIMC",          "xmm, xmm",  "AESIMC_KAT",     "AESIMC_KAT"     },
  { "AESIMC",          "xmm, m128", "AESIMC_MEM",     "AESIMC_MEM"     },
  { "AESKEYGENASSIST", "xmm, xmm",  "AESKEYGENASSIST_rcon01", "AESKEYGENASSIST_rcon01" },
  { "AESKEYGENASSIST", "xmm, m128", "AESKEYGENASSIST_MEM",    "AESKEYGENASSIST_MEM"    },
  { "AESENC",          "xmm, m128 (unaligned, #GP)", "AESENC_M128_ALIGN", "AESENC_M128_ALIGN" },
  { "PCLMULQDQ",       "xmm, xmm",  "PCLMULQDQ_carry", "PCLMULQDQ_carry" },
  { "PCLMULQDQ",       "xmm, m128", "PCLMULQDQ_MEM",   "PCLMULQDQ_MEM"   },
  { "PCLMULQDQ",       "xmm, m128 (unaligned, #GP)", "PCLMULQDQ_M128_ALIGN", "PCLMULQDQ_M128_ALIGN" },

  //
  // The SSE4.1/SSE4.2 opcodes implemented outside the 43-opcode table.
  //
  { "PCMPEQQ",  "xmm, xmm",             "PCMPEQQ_eq_lane0_neq_lane1", "PCMPEQQ_eq_lane0_neq_lane1" },
  { "PCMPEQQ",  "xmm, m128 (16-bit [bx])", "PCMPEQQ_MEM16_VM86",      "PCMPEQQ_MEM16_VM86"         },
  { "PCMPGTQ",  "xmm, xmm",             "PCMPGTQ_signed",             "PCMPGTQ_signed"             },
  { "PCMPGTQ",  "xmm, m128",            "PCMPGTQ_MEM",                "PCMPGTQ_MEM"                },
  { "PTEST",    "xmm, xmm",             "PTEST_partial_overlap",      "PTEST_partial_overlap"      },
  { "PTEST",    "xmm, m128",            "PTEST_MEM",                  "PTEST_MEM"                  },
  { "PMULLD",   "xmm, xmm",             "PMULLD_basic",               "PMULLD_basic"               },
  { "PMULLD",   "xmm, m128",            "PMULLD_MEM",                 "PMULLD_MEM"                 },
  { "PBLENDW",  "xmm, xmm, imm8",       "PBLENDW_imm55",              "PBLENDW_imm55"              },
  { "PBLENDW",  "xmm, m128, imm8",      "PBLENDW_MEM",                "PBLENDW_MEM"                },
  { "PINSRD",   "xmm, r32, imm8",       "PINSRD_lane1",               "PINSRD_lane1"               },
  { "PINSRD",   "xmm, m32, imm8",       "PINSRD_MEM",                 "PINSRD_MEM"                 },
  { "PINSRQ",   "xmm, r64, imm8",       "PINSRQ_lane1",               "PINSRQ_lane1"               },
  { "PINSRQ",   "xmm, m64, imm8",       "PINSRQ_MEM",                 "PINSRQ_MEM"                 },
  { "PEXTRD",   "r32, xmm, imm8",       "PEXTRD_lane2",               "PEXTRD_lane2"               },
  { "PEXTRD",   "m32, xmm, imm8",       "PEXTRD_MEM",                 "PEXTRD_MEM"                 },
  { "PEXTRQ",   "r64, xmm, imm8",       "PEXTRQ_lane1",               "PEXTRQ_lane1"               },
  { "PEXTRQ",   "m64, xmm, imm8",       "PEXTRQ_MEM",                 "PEXTRQ_MEM"                 },
  { "PCMPISTRI", "xmm, xmm, imm8",      "PCMPISTRI_equal_any",        "PCMPISTRI_equal_any"        },
  { "PCMPISTRI", "xmm, m128, imm8",     "PCMPISTRI_MEM_RAX",          "PCMPISTRI_MEM_RAX"          },
  { "PCMPISTRM", "xmm, m128, imm8",     "PCMPISTRM_MEM",              "PCMPISTRM_MEM"              },
  { "PCMPESTRI", "xmm, m128, imm8",     "PCMPESTRI_MEM",              "PCMPESTRI_MEM"              },
  { "PCMPESTRM", "xmm, m128, imm8",     "PCMPESTRM_MEM",              "PCMPESTRM_MEM"              },

  //
  // XSAVE family.
  //
  { "XSAVE",    "m576, REX.W=0",       "XSAVE_LEGACY_FDP",     "XSAVE_RBX"     },
  { "XSAVE",    "m576, REX.W=1",       "XSAVE_LEGACY_FDP",     "XSAVE64_RBX"   },
  { "XSAVEOPT", "m576, REX.W=0",       "XSAVEOPT",             "XSAVEOPT_RBX"  },
  { "XSAVEOPT", "m576, REX.W=1",       "XSAVEOPT64",           "XSAVEOPT64_RBX"},
  { "XRSTOR",   "m576, REX.W=0",       "XSAVE_LEGACY_FDP",     "XRSTOR_RBX"    },
  { "XRSTOR",   "m576, REX.W=1",       "XSAVE_LEGACY_FDP",     "XRSTOR64_RBX"  },
  { "XGETBV",   "XCR0 -> EDX:EAX",     "XGETBV_CPL",           "XGETBV"        },
  { "XSETBV",   "EDX:EAX -> XCR0",     "XSAVE_XSETBV_CPL3",    "XSETBV"        },
  //
  // The Mod=3 encodings.  0F AE E0 (XSAVE with a register operand) is
  // unassigned: #UD on Haswell.  0F AE E8 / F0 are LFENCE / MFENCE, not
  // XRSTOR / XSAVEOPT, and must not be claimed (hardware probe, v61).
  //
  { "XSAVE",    "Mod=3 (unassigned, #UD)", "XSAVE_REG_OPERAND_UD", "XSAVE_REG_OPERAND_UD" },
  { "XRSTOR",   "Mod=3 (LFENCE encoding)", "XRSTOR_REG_OPERAND_NOT_LFENCE", "XRSTOR_REG_OPERAND_UD" },
  { "XSAVEOPT", "Mod=3 (MFENCE encoding)", "XSAVEOPT_REG_OPERAND_NOT_MFENCE", "XSAVEOPT_REG_OPERAND_UD" },
};

#define EMULATOR_KAT_FORM_COUNT  \
  (sizeof (mKatForms) / sizeof (mKatForms[0]))

#endif // EMULATOR_KAT_FORMS_H_
