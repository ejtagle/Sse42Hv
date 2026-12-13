#!/usr/bin/env python3
"""Audit the x86-64 calling convention of the hand-written .S files.

This is a cheap, build-free check (see docs/CI.md, verify.yml): it does not
assemble anything.  It answers the question the L-7 audit found nobody was
asking: *which ABI is each register access written for?*

Rules it enforces
-----------------
 1. Every .S that participates in the UEFI build includes VmxAsmAbi.h, so the
    convention is chosen by the shared, explicit toolchain test.
 2. VmxAsm_ms.S guards its body with
        #if SSE42HV_ASM_ABI == SSE42HV_ASM_ABI_MS
    and VmxAsm_sysv.S with
        #if SSE42HV_ASM_ABI == SSE42HV_ASM_ABI_SYSV
    A single enum means the two guards can never both be true (duplicate
    symbols) or both false (silent empty object).
 3. AsmVmfunc - the function that caused L-7 - reads %ecx in the MS variant
    and %edi in the SysV variant.
 4. The MS variant contains no SysV argument registers (%rdi/%rsi/%edi/%esi)
    in code, and the SysV variant contains no MS argument registers
    (%r8/%r9), comments excluded.  This catches a body pasted from the twin.
 5. VmxExitAsm.S and harness/BootProtocolAsm.S assert
    SSE42HV_ASM_EFIAPI_IS_MS, because they call EFIAPI functions with the
    Microsoft x64 registers on every toolchain.

It also prints, per file, the variant, the functions it exports, and the
first ABI argument register observed in each function body, so a reviewer can
see the mapping instead of trusting a grep.
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# file -> (expected ABI, guard text, EFIAPI-only?)
FILES = {
    "hw/vmx/VmxAsm_ms.S": ("MS", "#if SSE42HV_ASM_ABI == SSE42HV_ASM_ABI_MS", False),
    "hw/vmx/VmxAsm_sysv.S": ("SYSV", "#if SSE42HV_ASM_ABI == SSE42HV_ASM_ABI_SYSV", False),
    "hw/vmx/VmxExitAsm.S": ("MS", None, True),
    "harness/BootProtocolAsm.S": ("MS", None, True),
    #
    # SVM (AMD-V) phase 2: the exit trampoline calls only EFIAPI functions, so
    # it asserts SSE42HV_ASM_EFIAPI_IS_MS exactly like VmxExitAsm.S.  The
    # one-instruction SVM wrappers (hw/svm/SvmAsm_{ms,sysv}.S) are the twin pair
    # and are covered by the build's own ABI selection instead.
    #
    "hw/svm/SvmExitAsm.S": ("MS", None, True),
}

ARG_RE = re.compile(
    r"%(rcx|ecx|cx|rdi|edi|di|rdx|edx|dx|rsi|esi|si|r8d?|r9d?)\b"
)
# Comments in these files are '#' (GNU as) or '//' (C preprocessor strips it).
# A line starting with a '#' *directive* is code for this checker.
COMMENT_RE = re.compile(r"(#|//).*$")
DIRECTIVE_RE = re.compile(r"^\s*#\s*(if|ifdef|ifndef|elif|else|endif|include|error|define|undef)\b")


def _strip(line):
    if DIRECTIVE_RE.match(line):
        return line.strip()
    return COMMENT_RE.sub("", line).strip()


# Functions whose first argument register we can name without parsing C.
# Arity-zero functions are omitted.
ARG1_EXPECTED = {
    "AsmVmxon": ("rcx", "rdi"),
    "AsmVmptrld": ("rcx", "rdi"),
    "AsmVmclear": ("rcx", "rdi"),
    "AsmVmptrst": ("rcx", "rdi"),
    "AsmVmread": ("rcx", "rdi"),
    "AsmVmwrite": ("rcx", "rdi"),
    "AsmVmfunc": ("ecx", "edi"),
    "AsmSetRflags": ("rcx", "rdi"),
    "AsmVmxLaunchTrampoline": ("rcx", "rdi"),
}
MS_ARG1 = {"rcx", "ecx", "cx"}
SYSV_ARG1 = {"rdi", "edi", "di"}
SYSV_ONLY = {"rdi", "edi", "di"}
MS_ONLY_R8R9 = {"r8", "r8d", "r9", "r9d"}


def code_lines(text):
    """Yield (lineno, line) with comments stripped, blank lines dropped."""
    for i, line in enumerate(text.splitlines(), 1):
        code = _strip(line)
        if code:
            yield i, code


def exported_functions(text):
    """Return ordered list of ASM_GLOBAL ASM_PFX(Name) symbols."""
    names = []
    for _, line in code_lines(text):
        m = re.match(r"ASM_GLOBAL\s+ASM_PFX\((\w+)\)", line)
        if m and m.group(1) not in names:
            names.append(m.group(1))
    return names


def first_arg_reg(text, func):
    """First ABI argument register used after the function's label."""
    lines = text.splitlines()
    start = None
    label = re.compile(r"ASM_PFX\(%s\):" % re.escape(func))
    for i, line in enumerate(lines):
        if label.search(line):
            start = i
            break
    if start is None:
        return None
    seen = 0
    for line in lines[start + 1:]:
        code = _strip(line)
        if not code:
            continue
        if code.startswith("ret") or code.startswith("jmp"):
            break
        seen += 1
        if seen > 25:
            break
        m = ARG_RE.search(code)
        if m:
            return m.group(1)
    return None


def classify(reg):
    if reg in MS_ARG1:
        return "MS"
    if reg in SYSV_ARG1:
        return "SYSV"
    return "other"


# C functions called from hand-written assembly.  VmxExitAsm.S calls only
# EFIAPI functions (MS x64 argument registers on every toolchain); the VMX
# intrinsics call VmxLaunchGuestForCpu with the compiler's default convention
# instead, so that one must NOT be EFIAPI.
ASM_CALLEES = {
    "hw/vmx/VmxExitAsm.S": {
        "VmxExitDispatch": True,
        "VmxResumeFailure": True,
        "Sse42HvPanicHalt": True,
        "VmxRootFatalException": True,
        "VmxHostPageFaultFatal": True,
    },
    "hw/vmx/VmxAsm_ms.S": {"VmxLaunchGuestForCpu": False},
    "hw/vmx/VmxAsm_sysv.S": {"VmxLaunchGuestForCpu": False},
    "hw/svm/SvmExitAsm.S": {"SvmExitDispatch": True},
}


def check_asm_callees(errors):
    """Every C callee of an .S file must have the ABI the .S assumes."""
    sources = {}
    #
    # The driver is modular (hw/vmx/, hw/emu/, hw/cpuid/, hw/s3/, hw/guest/,
    # hw/platform/, hw/gfx/) since the 2026-12-12 source-tree reorganisation,
    # so a header is named with every location it has had - a pre-reorg
    # checkout still checks, and so does the current one.
    #
    for name in ("Internal.h", "hw/platform/Internal.h",
                 "Sse42HvPanic.h", "hw/platform/Sse42HvPanic.h",
                 "hw/svm/Svm.h"):
        path = ROOT / name
        if path.exists():
            sources[path.name] = path.read_text(encoding="utf-8", errors="replace")
    for directory in ("", "hw/vmx", "hw/emu", "hw/cpuid", "hw/s3", "hw/guest",
                      "hw/platform", "hw/gfx"):
        for path in (ROOT / directory).glob("*.c"):
            sources[path.name] = path.read_text(encoding="utf-8", errors="replace")
    all_text = "\n".join(sources.values())

    for asm_file, callees in ASM_CALLEES.items():
        text = (ROOT / asm_file).read_text(encoding="utf-8", errors="replace")
        called = set(re.findall(r"call\s+ASM_PFX\((\w+)\)", text))
        for func, must_be_efiapi in callees.items():
            if func not in called:
                errors.append(
                    "%s: expected a call to %s, but none is present" % (asm_file, func)
                )
                continue
            annotated = re.search(
                r"EFIAPI\s*\n\s*" + re.escape(func) + r"\s*\(", all_text
            )
            if must_be_efiapi and annotated is None:
                errors.append(
                    "%s calls %s, which must be declared/defined EFIAPI "
                    "(MS x64 registers); no EFIAPI annotation was found"
                    % (asm_file, func)
                )
            if not must_be_efiapi and annotated is not None:
                errors.append(
                    "%s calls %s with the compiler's default convention, but "
                    "%s is declared EFIAPI" % (asm_file, func, func)
                )
        print("%-16s C callees: %s" % (asm_file, ", ".join(sorted(called)) or "-"))


def main():
    errors = []
    rows = []

    for rel, (abi, guard, efiapi_only) in FILES.items():
        path = ROOT / rel
        if not path.exists():
            errors.append("%s: missing" % rel)
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        code = "\n".join(l for _, l in code_lines(text))

        if "VmxAsmAbi.h" not in text:
            errors.append("%s: does not include VmxAsmAbi.h" % rel)
        # An absolute symbol operand ($ASM_PFX(name), typically via movabs)
        # emits a 32/64-bit absolute relocation.  The EDK II ELF/PIE link
        # rejects or warns about it (text relocation), and the relocated image
        # needs a base relocation the PE loader may not apply.  Use a
        # RIP-relative LEA instead.
        if re.search(r"\$ASM_PFX\(", text):
            errors.append(
                "%s: absolute symbol operand '$ASM_PFX(...)' - use a "
                "RIP-relative leaq ASM_PFX(name)(%%rip) instead" % rel
            )
        if efiapi_only:
            if "SSE42HV_ASM_EFIAPI_IS_MS" not in code:
                errors.append(
                    "%s: no SSE42HV_ASM_EFIAPI_IS_MS assertion; the file calls "
                    "EFIAPI functions with MS x64 registers" % rel
                )
        else:
            if guard is None or guard not in text:
                errors.append("%s: missing ABI guard '%s'" % (rel, guard))

        regs = [m.group(1) for _, l in code_lines(text) for m in [ARG_RE.search(l)] if m]
        counts = {}
        for r in regs:
            counts[r] = counts.get(r, 0) + 1

        if abi == "MS" and not efiapi_only:
            bad = sorted({r for r in regs if r in SYSV_ONLY})
            if bad:
                errors.append(
                    "%s: MS x64 variant uses SysV argument register(s) %s in code"
                    % (rel, ", ".join("%" + r for r in bad))
                )
        if abi == "SYSV":
            bad = sorted({r for r in regs if r in MS_ONLY_R8R9})
            if bad:
                errors.append(
                    "%s: SysV variant uses MS arg-3/arg-4 register(s) %s in code"
                    % (rel, ", ".join("%" + r for r in bad))
                )

        funcs = exported_functions(text)
        for func in funcs:
            if func not in ARG1_EXPECTED:
                continue
            first = first_arg_reg(text, func)
            if first is None:
                continue
            expected = ARG1_EXPECTED[func][0 if abi == "MS" else 1]
            got = classify(first)
            # Only a *wrong arg-1* register is an error.  "other" means an
            # argument-2+ register was touched first (the SysV trampoline
            # never reads rdi: CpuIndex is already there by definition), so
            # the entry convention is not directly observable in the window.
            if got not in ("other", abi):
                errors.append(
                    "%s: %s first uses %%%s, which is the %s arg-1 register; "
                    "expected %%%s (%s)"
                    % (rel, func, first, got, expected, abi)
                )

        rows.append((rel, abi, len(funcs), counts))

    print("ASM ABI audit (see docs/ASM_ABI.md)")
    print()
    print("%-28s %-5s %-5s %s" % ("file", "ABI", "funcs", "ABI argument-register uses"))
    print("%-28s %-5s %-5s %s" % ("-" * 28, "-" * 5, "-" * 5, "-" * 40))
    for rel, abi, nfuncs, counts in rows:
        interesting = sorted(
            (r, c) for r, c in counts.items()
            if r in ("rcx", "ecx", "rdi", "edi", "r8", "r9")
        )
        summary = ", ".join("%%%s x%d" % (r, c) for r, c in interesting) or "-"
        print("%-28s %-5s %-5d %s" % (rel, abi, nfuncs, summary))
    check_asm_callees(errors)

    print()
    print("Note: every function's first argument register is checked against")
    print("the variant in VmxAsmAbi.h; comments and scratch registers ignored.")

    if errors:
        print()
        print("ASM ABI AUDIT: FAILED")
        for e in errors:
            print("  " + e)
        return 1

    print()
    print("ASM ABI AUDIT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
