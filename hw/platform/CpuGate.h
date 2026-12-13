/** @file
  Host-CPU gate helpers: CPUID.1 signature decode and family/model policy.

  These helpers are deliberately free of UEFI/MdePkg dependencies beyond the
  base integer types, and are shared by:

    * DxeMain.c's runtime gate (ShouldRunHere), which decides whether this
      driver can install on the host CPU at all; and
    * EmulatorKAT.c's in-guest KAT, which must exercise exactly the same
      decode/policy code rather than a copy of it.

  The decode follows Intel SDM Vol. 2A, CPUID.01H:EAX:

    DisplayFamily = BaseFamily, except BaseFamily == 0xF, where it is
                    BaseFamily + ExtendedFamily
    DisplayModel  = BaseModel, except BaseFamily == 6 or 0xF, where it is
                    (ExtendedModel << 4) | BaseModel

  The previous DxeMain implementation added the *extended model* nibble to
  the family (and ignored the extended-family field entirely), so it could
  not represent NetBurst correctly: family 0xF decoded as family 0.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef __CPU_GATE_H__
#define __CPU_GATE_H__

//
// Families this driver is willing to run on.  Both are 64-bit-capable VMX
// families; whether a particular part actually has VT-x, 64-bit VMX guests,
// and the controls the driver needs is verified separately at runtime from
// CPUID/MSR capability bits - never assumed from the family/model.
//
#define SSE42HV_CPU_FAMILY_CORE          6u      ///< Core / Core 2 / Nehalem / ...
#define SSE42HV_CPU_FAMILY_NETBURST      0xFu   ///< Pentium 4 / Pentium D / NetBurst Xeon

//
// Family-6 parts at model 0x25 and above (Sandy Bridge onward) have SSE4.2 in
// hardware, so the driver has nothing to emulate.  Family-0xF parts are
// accepted through model 6 (Presler / Cedar Mill / Dempsey); earlier models
// (Willamette/Northwood) have no VT-x and are rejected later by the CPUID.VMX
// check, not by the model range.
//
#define SSE42HV_CPU_CORE_MAX_MODEL       0x25u
#define SSE42HV_CPU_NETBURST_MAX_MODEL   0x6u

typedef enum {
  Sse42HvCpuAccept = 0,             ///< Family/model is in scope; verify VMX caps.
  Sse42HvCpuSkipHasSse42,           ///< CPUID advertises SSE4.2: driver not needed.
  Sse42HvCpuSkipModel,              ///< Family-6 model >= 0x25: SSE4.2 by definition.
  Sse42HvCpuRejectFamily,           ///< Not family 6 or 0xF.
  Sse42HvCpuRejectModel             ///< Family 0xF model > 6.
} SSE42HV_CPU_GATE_VERDICT;

/**
  Decode CPUID.01H:EAX into the architectural display family/model/stepping.

  @param[in]  Eax       CPUID.01H:EAX.
  @param[out] Family    Display family (base + extended family for 0xF).
  @param[out] Model     Display model (extended model for family 6/0xF).
  @param[out] Stepping  Base stepping.
**/
STATIC
inline
VOID
Sse42HvDecodeCpuidSignature (
  IN  UINT32  Eax,
  OUT UINT32  *Family,
  OUT UINT32  *Model,
  OUT UINT32  *Stepping
  )
{
  UINT32  BaseFamily;
  UINT32  BaseModel;
  UINT32  ExtFamily;
  UINT32  ExtModel;

  BaseFamily = (Eax >> 8) & 0xF;
  BaseModel  = (Eax >> 4) & 0xF;
  ExtFamily  = (Eax >> 20) & 0xFF;
  ExtModel   = (Eax >> 16) & 0xF;

  *Stepping = Eax & 0xF;

  if (BaseFamily == SSE42HV_CPU_FAMILY_NETBURST) {
    *Family = BaseFamily + ExtFamily;
    *Model  = (ExtModel << 4) | BaseModel;
  } else {
    *Family = BaseFamily;
    *Model  = (BaseFamily == SSE42HV_CPU_FAMILY_CORE)
                ? ((ExtModel << 4) | BaseModel)
                : BaseModel;
  }
}

/**
  Apply the family/model acceptance policy.  This is the *only* place the
  policy lives, so the KAT proves the behaviour the runtime gate uses.

  @param[in] Family    Display family from Sse42HvDecodeCpuidSignature().
  @param[in] Model     Display model from Sse42HvDecodeCpuidSignature().
  @param[in] HasSse42  TRUE if CPUID.01H:ECX.SSE4.2 is set.

  @return The gate verdict.
**/
STATIC
inline
SSE42HV_CPU_GATE_VERDICT
Sse42HvClassifyCpu (
  IN UINT32   Family,
  IN UINT32   Model,
  IN BOOLEAN  HasSse42
  )
{
  //
  // The driver exists to emulate SSE4.2.  A CPU that already has it does not
  // need (and must not get) the hypervisor, no matter which family it is.
  //
  if (HasSse42) {
    return Sse42HvCpuSkipHasSse42;
  }

  if (Family == SSE42HV_CPU_FAMILY_CORE) {
    if (Model >= SSE42HV_CPU_CORE_MAX_MODEL) {
      return Sse42HvCpuSkipModel;
    }
    return Sse42HvCpuAccept;
  }

  if (Family == SSE42HV_CPU_FAMILY_NETBURST) {
    if (Model > SSE42HV_CPU_NETBURST_MAX_MODEL) {
      return Sse42HvCpuRejectModel;
    }
    return Sse42HvCpuAccept;
  }

  return Sse42HvCpuRejectFamily;
}

/**
  Human-readable class name for the boot log.  Short, because it is read off
  a serial console by someone diagnosing a machine they cannot attach to.

  @param[in] Family  Display family.
  @param[in] Model   Display model.

  @return Constant ASCII string (never NULL).
**/
STATIC
inline
CONST CHAR8 *
Sse42HvCpuClassName (
  IN UINT32  Family,
  IN UINT32  Model
  )
{
  if (Family == SSE42HV_CPU_FAMILY_CORE) {
    switch (Model) {
      case 0x0E: return "Core 2 Merom";
      case 0x0F: return "Core 2 Merom/Conroe";
      case 0x16: return "Core 2 Merom+/Penryn";
      case 0x17: return "Core 2 Penryn/Wolfdale";
      case 0x1A: return "Core i7 Nehalem";
      case 0x1C: return "Atom Bonnell";
      case 0x1D: return "Core 2 Penryn Xeon";
      default:   return "Core-class";
    }
  }
  if (Family == SSE42HV_CPU_FAMILY_NETBURST) {
    switch (Model) {
      case 0x0: return "NetBurst Willamette";
      case 0x1: return "NetBurst Foster";
      case 0x2: return "NetBurst Northwood";
      case 0x3: return "NetBurst Prescott";
      case 0x4: return "NetBurst Prescott-2M/Smithfield/Nocona";
      case 0x6: return "NetBurst Presler/Cedar Mill/Dempsey";
      default:  return "NetBurst";
    }
  }
  return "unknown";
}

#endif // __CPU_GATE_H__
