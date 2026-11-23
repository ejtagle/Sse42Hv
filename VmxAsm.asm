;/// @file
;  MSVC-flavoured (NASM-syntax) stub for the GAS VMX intrinsics.
;
;  The GAS sources come in two ABI flavours, selected at compile time so each
;  file emits code only for its own convention:
;     VmxAsm_ms.S    Microsoft x64 (rcx, rdx, r8, r9)  - MSVC/clang-cl/windows
;     VmxAsm_sysv.S  System V AMD64 (rdi, rsi, rdx, rcx) - GCC/clang linux
;  Both are listed in the INF; exactly one produces symbols.  This NASM file
;  stays a deliberate trap stub so an MSVC (NASM-based) build still links; if
;  MSVC support is ever needed, port VmxAsm_ms.S here - same conventions, only
;  the syntax differs.
;/
;/  This file is included in the INF [Sources] so that an MSVC build of
;/  the package does not fail with "no source file matches VmxAsm.asm",
;/  but the only tested build is GCC5 + VmxAsm.S.  This stub just emits
;/  the same symbols as weak aliases that resolve to the GCC version;
;/  if you actually need MSVC support, port VmxAsm.S to NASM here.
;/

SECTION .text

global _AsmVmxon
_AsmVmxon:
    ; not implemented for MSVC; intentionally traps.
    int 3
    ret

global _AsmVmxoff
_AsmVmxoff:
    int 3
    ret

global _AsmVmptrld
_AsmVmptrld:
    int 3
    ret

global _AsmVmclear
_AsmVmclear:
    int 3
    ret

global _AsmVmptrst
_AsmVmptrst:
    int 3
    ret

global _AsmVmread
_AsmVmread:
    int 3
    ret

global _AsmVmwrite
_AsmVmwrite:
    int 3
    ret

global _AsmVmlaunch
_AsmVmlaunch:
    int 3
    ret

global _AsmVmresume
_AsmVmresume:
    int 3
    ret

global _AsmVmfunc
_AsmVmfunc:
    int 3
    ret

global _AsmGetRflags
_AsmGetRflags:
    int 3
    ret

global _AsmSetRflags
_AsmSetRflags:
    int 3
    ret

global _AsmWriteCr4
_AsmWriteCr4:
    int 3
    ret

global _AsmReadCr4
_AsmReadCr4:
    int 3
    ret

global _AsmWriteCr0
_AsmWriteCr0:
    int 3
    ret

global _AsmReadCr0
_AsmReadCr0:
    int 3
    ret

end
