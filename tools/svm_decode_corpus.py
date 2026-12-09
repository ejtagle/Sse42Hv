#!/usr/bin/env python3
"""Generate the SVM instruction-length decoder test corpus and its C table.

Every entry is assembled with NASM 3.02 (`-f bin`), so the expected length is
the assembler's own statement of the encoding, not a hand count.  The generated
header is what the driver's in-guest self-test consumes (hw/svm/SvmDecodeTests.h).
"""
import os, subprocess, sys, tempfile

NASM = os.environ.get('NASM', r'C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\tools\nasm-3.02\nasm.exe')

# (name, bits, asm)
CORPUS = [
    # --- the intercept class this decoder exists for -----------------------
    ("cpuid",            32, "cpuid"),
    ("wrmsr",            32, "wrmsr"),
    ("rdmsr",            32, "rdmsr"),
    ("rdtsc",            32, "rdtsc"),
    ("rdpmc",            32, "rdpmc"),
    ("rdtscp",           32, "rdtscp"),
    ("invd",             32, "invd"),
    ("wbinvd",           32, "wbinvd"),
    ("ud2",              32, "ud2"),
    ("pause",            32, "pause"),
    ("hlt",              32, "hlt"),
    ("iretd",            32, "iretd"),
    ("cli",              32, "cli"),
    ("sti",              32, "sti"),
    ("mov_cr0_eax",      32, "mov eax, cr0"),
    ("mov_cr3_eax",      32, "mov cr3, eax"),
    ("mov_eax_dr1",      32, "mov eax, dr1"),
    ("mov_dr3_eax",      32, "mov dr3, eax"),
    ("invlpg_eax",       32, "invlpg [eax]"),
    ("lgdt_disp32",      32, "lgdt [0x12345678]"),
    ("lidt_disp32",      32, "lidt [0x12345678]"),
    ("smsw_ax",          32, "smsw ax"),
    ("monitor",          32, "monitor"),
    ("mwait",            32, "mwait"),
    ("xgetbv",           32, "xgetbv"),
    ("in_al_80",         32, "in al, 0x80"),
    ("in_al_dx",         32, "in al, dx"),
    ("out_dx_ax",        32, "out dx, ax"),
    ("insb",             32, "insb"),
    ("outsd",            32, "outsd"),
    ("rep_movsd",        32, "rep movsd"),
    ("movsb",            32, "movsb"),
    ("syscall",          32, "syscall"),
    ("sysret",           32, "sysret"),
    # --- the emulator's own encodings, for cross-checking the length rules --
    ("popcnt_eax_ecx",   32, "popcnt eax, ecx"),
    ("popcnt_eax_mem",   32, "popcnt eax, [0x12345678]"),
    ("crc32_eax_edx",    32, "crc32 eax, edx"),
    ("crc32_eax_dl",     32, "crc32 eax, dl"),
    ("crc32_eax_mem",    32, "crc32 eax, [0x12345678]"),
    # --- common one-byte forms and operand-size edges ----------------------
    ("mov_eax_imm32",    32, "mov eax, 0x12345678"),
    ("mov_al_imm8",      32, "mov al, 0x12"),
    ("mov_eax_moffs32",  32, "mov eax, [0x12345678]"),
    ("mov_moffs32_eax",  32, "mov [0x12345678], eax"),
    ("add_eax_imm32",    32, "add eax, 0x12345678"),
    ("add_al_imm8",      32, "add al, 0x12"),
    ("add_ax_imm16",     32, "o16 add ax, 0x1234"),
    ("test_rm32_imm32",  32, "test dword [eax], 0x12345678"),
    ("test_rm8_imm8",    32, "test byte [eax], 0x12"),
    ("test_eax_imm32",   32, "test eax, 0x12345678"),
    ("test_eax_ecx",     32, "test eax, ecx"),
    ("enter",            32, "enter 0x1234, 0x56"),
    ("push_imm32",       32, "push 0x12345678"),
    ("imul_r_rm_imm32",  32, "imul eax, ecx, 0x12345678"),
    ("imul_r_rm_imm8",   32, "imul eax, ecx, 0x7f"),
    ("jmp_rel32",        32, "jmp 0x12345678"),
    ("call_rel32",       32, "call 0x12345678"),
    ("jcc_rel8",         32, "jne 0x7f"),
    ("ret",              32, "ret"),
    ("ret_imm16",        32, "ret 0x10"),
    ("lea_sib_disp32",   32, "lea eax, [ebx+ecx*8+0x12345678]"),
    ("mov_sib",          32, "mov eax, [ebx+esi*2]"),
    ("mov_sib_disp8",    32, "mov [eax+ecx*4+0x10], ebx"),
    ("shld_imm8",        32, "shld eax, ecx, 3"),
    ("pshufd",           32, "pshufd xmm0, xmm1, 3"),
    ("movd_eax_xmm0",    32, "movd eax, xmm0"),
    ("movaps",           32, "movaps xmm0, [eax]"),
    ("addps",            32, "addps xmm0, [eax]"),
    ("fld_m32",          32, "fld dword [eax]"),
    ("nop",              32, "nop"),
    ("nop_0f1f",         32, "nop dword [eax]"),
    ("bswap_eax",        32, "bswap eax"),
    ("cmpxchg_mem",      32, "cmpxchg [eax], ecx"),
    ("xadd_mem",         32, "xadd [eax], ecx"),
    ("bt_reg",           32, "bt eax, ecx"),
    ("bsf_reg",          32, "bsf eax, ecx"),
    ("sete_al",          32, "sete al"),
    ("cmove",            32, "cmove eax, ecx"),
    ("movzx_byte",       32, "movzx eax, byte [eax]"),
    ("fxsave",           32, "fxsave [eax]"),
    ("clflush",          32, "clflush [eax]"),
    ("xchg_eax_ecx",     32, "xchg eax, ecx"),
    ("int_80",           32, "int 0x80"),
    # --- 64-bit forms ------------------------------------------------------
    ("64_mov_eax_moffs", 64, "mov eax, [0x12345678]"),
    ("64_mov_rax_moffs", 64, "mov rax, [0x12345678]"),
    ("64_popcnt_rax_rcx",64, "popcnt rax, rcx"),
    ("64_mov_rax_cr3",   64, "mov rax, cr3"),
    ("64_swapgs",        64, "swapgs"),
    ("64_syscall",       64, "syscall"),
    ("64_invlpg",        64, "invlpg [rax]"),
    ("64_jmp_rel32",     64, "jmp 0x12345678"),
    ("64_mov_rax_imm64", 64, "mov rax, 0x123456789abcdef0"),
    # --- 16-bit forms ------------------------------------------------------
    ("16_add_ax_imm16",  16, "add ax, 0x1234"),
    ("16_mov_ax_moffs16",16, "mov ax, [0x1234]"),
    ("16_jmp_rel16",     16, "jmp 0x1234"),
    ("16_int_80",        16, "int 0x80"),
    ("16_mov_eax_moffs", 16, "o32 a32 mov eax, [0x12345678]"),
    ("16_iret",          16, "iret"),
]

# (name, bits, asm, expected status string)  -- encodings the decoder must
# refuse rather than guess a length for.
NEGATIVE = [
    ("64_vex_c4",   64, "c4 e2 79 58 c0"),   # VEX-encoded vaddps: out of scope
    ("unknown_0f",  32, "0f 0c"),            # reserved 0F opcode
    ("too_long",    32, "66 " * 15 + "90"),  # 15 prefixes + opcode = 16 bytes
]

def assemble(bits, text, outdir, name):
    asm = os.path.join(outdir, name + ".asm")
    binf = os.path.join(outdir, name + ".bin")
    with open(asm, "w") as f:
        f.write("bits %d\n%s\n" % (bits, text))
    r = subprocess.run([NASM, "-f", "bin", "-o", binf, asm],
                       capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit("nasm failed for %s: %s" % (name, r.stderr))
    with open(binf, "rb") as f:
        return f.read()

def c_array(bs):
    return ", ".join("0x%02X" % b for b in bs)

def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "."
    hdr = os.path.join(out, "SvmDecodeTests.h")
    tmpd = os.path.join(out, 'corpus')
    os.makedirs(tmpd, exist_ok=True)
    rows = []
    for name, bits, text in CORPUS:
        bs = assemble(bits, text, tmpd, name)
        rows.append((name, bits, bs))
        print("%-20s bits=%-2d len=%2d  %s" % (name, bits, len(bs), bs.hex()))
    negs = []
    for name, bits, text in NEGATIVE:
        bs = bytes.fromhex(text) if all(c in "0123456789abcdef " for c in text.lower()) else assemble(bits, text, tmpd, name)
        negs.append((name, bits, bs))
        print("%-20s bits=%-2d len=%2d  %s  (negative)" % (name, bits, len(bs), bs.hex()))

    with open(hdr, "w") as f:
        f.write("/** @file\n")
        f.write("  GENERATED by tools/svm_decode_corpus.py - do not edit.\n\n")
        f.write("  Real encodings assembled with NASM 3.02 (`nasm -f bin`), so each\n")
        f.write("  expected length is the assembler's statement of the encoding.  The\n")
        f.write("  SVM decoder self-test decodes these exact byte streams.\n")
        f.write("**/\n\n")
        f.write("#ifndef __SSE42HV_SVM_DECODE_TESTS_H__\n")
        f.write("#define __SSE42HV_SVM_DECODE_TESTS_H__\n\n")
        f.write("typedef struct {\n")
        f.write("  CONST CHAR8  *Name;\n")
        f.write("  UINT8         Mode;      ///< X86_DECODE_MODE_16 / _32 / _64\n")
        f.write("  UINT8         Length;    ///< expected length\n")
        f.write("  UINT8         Bytes[15];\n")
        f.write("  BOOLEAN       Supported; ///< FALSE: the decoder must fail closed\n")
        f.write("} SVM_DECODE_TEST_CASE;\n\n")
        f.write("STATIC CONST SVM_DECODE_TEST_CASE mSvmDecodeTests[] = {\n")
        for name, bits, bs in rows:
            mode = {16: 1, 32: 2, 64: 0}[bits]
            padded = list(bs) + [0] * (15 - len(bs))
            f.write('  { "%s", %d, %d, { %s }, TRUE },\n'
                    % (name, mode, len(bs), c_array(padded)))
        for name, bits, bs in negs:
            mode = {16: 1, 32: 2, 64: 0}[bits]
            padded = list(bs[:15]) + [0] * (15 - min(len(bs), 15))
            f.write('  { "%s", %d, 0, { %s }, FALSE },\n'
                    % (name, mode, c_array(padded)))
        f.write("};\n\n")
        f.write("#define SVM_DECODE_TEST_COUNT  "
                "(sizeof (mSvmDecodeTests) / sizeof (mSvmDecodeTests[0]))\n\n")
        f.write("#endif // __SSE42HV_SVM_DECODE_TESTS_H__\n")
    print("\nwrote", hdr)

if __name__ == "__main__":
    main()




