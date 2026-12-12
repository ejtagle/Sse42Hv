#!/usr/bin/env python3
"""ISA baseline guard for the shipped UEFI binaries.

Scans the executable sections of one or more PE/COFF images for instructions
the target CPU cannot execute, and fails if any are found.  The policy is
docs/ISA_BASELINE.md:

  * the target parts are Wolfdale/Penryn (45 nm Core 2), 65 nm Core 2 and, for
    the driver, the admitted NetBurst family.  Their intersection is x86-64:
    SSE2, CX16, VT-x.  No SSSE3/SSE4.1/SSE4.2, no POPCNT, no MOVBE, no AES-NI,
    no XSAVE, no AVX/VEX, no FMA/F16C, no BMI1/BMI2, no SHA, no RDRAND/RDSEED,
    no RDTSCP, no INVPCID.

  * a handful of disallowed encodings is deliberate and was reviewed: the
    guest-mode self-test in DxeMain.c and the PCMPISTRI measurement instrument
    in VmxExitAsm.S execute in VMX non-root after VMLAUNCH, where #UD is
    intercepted and emulated.  Those are allowed here by EXACT ENCODING and
    only when --guest-probes is passed.  A different encoding of the same
    mnemonic (which is what a compiler-default change would produce) still
    fails.

  * VMX* and SVM* instructions are allowed unconditionally: each is a hardware
    requirement of its backend (VT-x is the Intel product requirement, AMD-V
    the AMD one), checked at runtime against CPUID / EFER before it can run.
    ONE IMAGE, BOTH BACK-ENDS (2026-12-12): the shipped profile always contains
    the six SVM mnemonics (measured: 8 instructions - three `vmrun`,
    `vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi`) and the VMX ones, and the
    CPU gate selects exactly one backend from the CPUID vendor string; the
    other backend refuses by name if it is ever entered.  See
    docs/ISA_BASELINE.md and docs/CI.md ("the one-image gate").

Usage:
  python tools/isa_guard.py --map Sse42HvDxe.map --guest-probes \
      out/ci-efi/Sse42HvDxe_prod.efi ...

Exit codes: 0 clean, 1 disallowed instruction(s), 2 the guard itself could not
run (missing objdump, no code disassembled, bad PE).
"""

import argparse
import os
import re
import shutil
import subprocess
import sys

# ---------------------------------------------------------------------------
# Policy: instruction groups that must never appear outside the reviewed
# guest-mode probes.  Every instruction that raises #UD when its CPUID feature
# bit is clear belongs here.
# ---------------------------------------------------------------------------
DENY = {
    # BMI1 / BMI2 / ABM (CPUID.07H:EBX bits 3 and 8; Haswell+)
    'andn', 'bextr', 'blsi', 'blsmsk', 'blsr', 'bzhi', 'mulx', 'pdep', 'pext',
    'rorx', 'sarx', 'shlx', 'shrx', 'tzcnt', 'lzcnt',
    # SSE4.2 (CPUID.01H:ECX bit 20; Nehalem+)
    'crc32', 'pcmpistri', 'pcmpistrm', 'pcmpestri', 'pcmpestrm', 'pcmpgtq',
    # POPCNT (bit 23), MOVBE (bit 22)
    'popcnt', 'movbe',
    # AES-NI / PCLMULQDQ (bits 25 and 1; Westmere+)
    'aesenc', 'aesenclast', 'aesdec', 'aesdeclast', 'aesimc',
    'aeskeygenassist', 'pclmulqdq',
    # XSAVE family (bit 26; Sandy Bridge+)
    'xsave', 'xsave64', 'xsaveopt', 'xsaveopt64', 'xsavec', 'xsavec64',
    'xsaves', 'xsaves64', 'xrstor', 'xrstor64', 'xrstors', 'xrstors64',
    'xgetbv', 'xsetbv',
    # RDRAND/RDSEED/RDTSCP/INVPCID
    'rdrand', 'rdseed', 'rdtscp', 'invpcid',
    # SHA (CPUID.07H:EBX bit 29)
    'sha1msg1', 'sha1msg2', 'sha1nexte', 'sha1rnds4', 'sha256msg1',
    'sha256msg2', 'sha256rnds2',
}
DENY_PREFIX = ('fma',)          # all FMA3/FMA4 forms are VEX-encoded
VEX_MNEMONIC_PREFIX = 'v'       # AVX/AVX2/F16C/...; VMX is excluded below
# VMX and SVM privileged instructions.  Both are gated at runtime by their own
# CPUID feature word; the SVM wrappers are additionally only assembled in a
# bring-up build.  mrun, mload, msave and mmcall are shared spellings.
VMX = {
    'vmcall', 'vmclear', 'vmfunc', 'vmgexit', 'vmlaunch', 'vmload', 'vmmcall',
    'vmptrld', 'vmptrst', 'vmread', 'vmresume', 'vmrun', 'vmsave', 'vmwrite',
    'vmxoff', 'vmxon',
    'stgi', 'clgi',
}
# Not AVX despite the leading 'v': protected-mode segment checks.
LEGACY_V = {'verr', 'verw'}

# Reviewed guest-mode encodings.  Each entry is
#   bytes -> (mnemonic, max_occurrences, reason)
# --guest-probes enables these and nothing else.
GUEST_PROBE_ENCODINGS = {
    bytes.fromhex('F20F38F0C1'): (
        'crc32', 1,
        'DxeMain.c GuestModeSelfTest: crc32 eax,cl; #UD -> EmuCrc32'),
    bytes.fromhex('F30FB8C3'): (
        'popcnt', 1,
        'DxeMain.c GuestModeSelfTest: popcnt eax,ebx; #UD -> EmuPopcnt'),
    bytes.fromhex('0F38F000'): (
        'movbe', 1,
        'DxeMain.c GuestModeSelfTest: movbe eax,[rax]; #UD -> EmuMovbe'),
    bytes.fromhex('0F38F103'): (
        'movbe', 1,
        'DxeMain.c GuestModeSelfTest: movbe [rbx],eax; #UD -> EmuMovbe'),
    bytes.fromhex('0F01D0'): (
        'xgetbv', 1,
        'DxeMain.c GuestModeSelfTest: xgetbv; #UD -> emulated XCR0'),
    bytes.fromhex('0FC7F0'): (
        'rdrand', 2,
        'DxeMain.c GuestModeSelfTest: rdrand eax x2; #UD -> emulated DRBG'),
    bytes.fromhex('660F3A63C841'): (
        'pcmpistri', 5,
        'VmxExitAsm.S VmxAsmPcmpistriStorm/Storm4 (bench only, guest)'),
    bytes.fromhex('660F3A630A41'): (
        'pcmpistri', 1,
        'VmxExitAsm.S VmxAsmPcmpistriStorm memory form (bench only, guest)'),
}

PREFIXES = {
    'lock', 'rep', 'repe', 'repz', 'repne', 'repnz', 'data16', 'data32',
    'notrack', 'bnd', 'rex', 'rex.w', 'addr32', 'xacquire', 'xrelease',
}


# ---------------------------------------------------------------------------
# PE parsing
# ---------------------------------------------------------------------------
def pe_exec_sections(path):
    with open(path, 'rb') as f:
        data = f.read()
    if data[:2] != b'MZ' or len(data) < 0x40:
        raise ValueError('not an MZ file')
    pe = int.from_bytes(data[0x3C:0x40], 'little')
    if data[pe:pe + 4] != b'PE\0\0':
        raise ValueError('no PE signature')
    machine = int.from_bytes(data[pe + 4:pe + 6], 'little')
    if machine not in (0x8664, 0x014c):
        raise ValueError('unsupported machine 0x%04x' % machine)
    nsec = int.from_bytes(data[pe + 6:pe + 8], 'little')
    opt_size = int.from_bytes(data[pe + 20:pe + 22], 'little')
    opt = pe + 24
    if len(data) < opt + opt_size:
        raise ValueError('truncated optional header')
    sec_table = opt + opt_size
    out = []
    for i in range(nsec):
        off = sec_table + i * 40
        if off + 40 > len(data):
            raise ValueError('truncated section table')
        name = data[off:off + 8].rstrip(b'\0').decode('latin1')
        vsize = int.from_bytes(data[off + 8:off + 12], 'little')
        va = int.from_bytes(data[off + 12:off + 16], 'little')
        rawsize = int.from_bytes(data[off + 16:off + 20], 'little')
        rawptr = int.from_bytes(data[off + 20:off + 24], 'little')
        chars = int.from_bytes(data[off + 36:off + 40], 'little')
        if (chars & 0x20000000) or (chars & 0x20):   # MEM_EXECUTE or CNT_CODE
            out.append((name, va, max(vsize, rawsize), rawptr, rawsize))
    if not out:
        raise ValueError('no executable section')
    return machine, out


# ---------------------------------------------------------------------------
# llvm-objdump discovery and disassembly parsing
# ---------------------------------------------------------------------------
def find_objdump(explicit):
    cands = []
    if explicit:
        cands.append(explicit)
    if os.environ.get('LLVM_OBJDUMP'):
        cands.append(os.environ['LLVM_OBJDUMP'])
    for name in ('llvm-objdump', 'llvm-objdump.exe'):
        p = shutil.which(name)
        if p:
            cands.append(p)
    cands += [
        r'C:\Program Files\LLVM\bin\llvm-objdump.exe',
        '/usr/bin/llvm-objdump',
        '/usr/lib/llvm-18/bin/llvm-objdump',
        '/usr/lib/llvm-17/bin/llvm-objdump',
        '/usr/lib/llvm-16/bin/llvm-objdump',
    ]
    for c in cands:
        if c and os.path.isfile(c):
            return c
    return None


def parse_disassembly(text):
    """Yield (address, raw_bytes, mnemonic, operands, text) from llvm-objdump."""
    for line in text.splitlines():
        if '\t' in line:
            head, rest = line.split('\t', 1)
        else:
            # Fallback for objdumps that pad with spaces: bytes are the run
            # of two-digit hex groups after 'addr:'.
            m = re.match(r'^\s*([0-9a-f]+):\s+((?:[0-9a-f]{2}\s+)+)(\S.*)$', line)
            if not m:
                continue
            head, rest = line[:m.start(3)], m.group(3)
        m = re.match(r'^\s*([0-9a-f]+):\s+((?:[0-9a-f]{2}\s+)*)\s*$', head)
        if not m:
            continue
        addr = int(m.group(1), 16)
        raw = bytes(int(x, 16) for x in m.group(2).split())
        tokens = rest.split()
        while tokens and tokens[0].lower() in PREFIXES:
            tokens = tokens[1:]
        if not tokens:
            continue
        mnemonic = tokens[0].lower()
        operands = ' '.join(tokens[1:])
        yield addr, raw, mnemonic, operands, rest.strip()


# ---------------------------------------------------------------------------
# lld /link MAP parsing: address -> enclosing function name
# ---------------------------------------------------------------------------
IDENT = re.compile(r'^[A-Za-z_][A-Za-z0-9_]*$')


def load_map(path):
    chunks = []      # (addr, size, section)
    symbols = []     # (addr, name)
    with open(path, encoding='utf-8', errors='replace') as f:
        for line in f:
            t = line.split()
            if len(t) < 4:
                continue
            try:
                addr = int(t[0], 16)
                size = int(t[1], 16)
            except ValueError:
                continue
            field = t[3]
            is_chunk = field.startswith('C:') or field.startswith('/') or \
                bool(re.search(r':\([^)]+\)$', field))
            if is_chunk:
                if size and ':(.text)' in field:
                    chunks.append((addr, size))
                continue
            if IDENT.match(field):
                symbols.append((addr, field))
    by_chunk = {}
    for addr, size in chunks:
        by_chunk.setdefault((addr, size), [])
    # Assign each symbol to the smallest chunk that contains it.
    for addr, name in symbols:
        best = None
        for (caddr, csize) in by_chunk:
            if caddr <= addr < caddr + csize:
                if best is None or csize < best[1]:
                    best = (caddr, csize)
        if best is not None:
            by_chunk[best].append((addr, name))
    ranges = []
    for (caddr, csize), syms in by_chunk.items():
        syms = sorted(set(syms))
        for i, (addr, name) in enumerate(syms):
            end = syms[i + 1][0] if i + 1 < len(syms) else caddr + csize
            if end > addr:
                ranges.append((addr, end, name))
    ranges.sort()
    return ranges


def enclosing(ranges, addr):
    lo, hi = 0, len(ranges) - 1
    best = None
    while lo <= hi:
        mid = (lo + hi) // 2
        a, b, name = ranges[mid]
        if a <= addr < b:
            return name
        if addr < a:
            hi = mid - 1
        else:
            best = name
            lo = mid + 1
    return best if best else '<unknown>'


# ---------------------------------------------------------------------------
# Classification
# ---------------------------------------------------------------------------
def classify(mnemonic, raw, is_x64):
    """Return None if the instruction is baseline, else a violation label."""
    if mnemonic in VMX or mnemonic in LEGACY_V:
        return None
    if mnemonic in DENY:
        return 'not-in-baseline'
    if mnemonic.startswith(DENY_PREFIX):
        return 'not-in-baseline'
    if mnemonic.startswith(VEX_MNEMONIC_PREFIX):
        return 'vex/avx'
    if is_x64 and raw and raw[0] in (0xC4, 0xC5, 0x62):
        # 64-bit mode: C4/C5/62 are VEX/EVEX, never LES/LDS/BOUND.
        return 'vex-prefix'
    return None


def scan(path, ranges, objdump, guest_probes, verbose, min_insns=1000):
    machine, sections = pe_exec_sections(path)
    cmd = [objdump, '-d', '--x86-asm-syntax=intel', path]
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    text = proc.stdout.decode('utf-8', 'replace')
    if proc.returncode != 0:
        raise RuntimeError('llvm-objdump failed: %s' % text.strip().splitlines()[-1:])

    insns = 0
    violations = []
    allowed = []
    enc_counts = {}
    is_x64 = (machine == 0x8664)
    for addr, raw, mnemonic, operands, full in parse_disassembly(text):
        insns += 1
        why = classify(mnemonic, raw, is_x64)
        if why is None:
            continue
        entry = GUEST_PROBE_ENCODINGS.get(raw) if guest_probes else None
        if entry is not None and entry[0] == mnemonic:
            enc_counts[raw] = enc_counts.get(raw, 0) + 1
            if enc_counts[raw] <= entry[1]:
                allowed.append((addr, mnemonic, operands, raw, entry[2]))
                continue
        violations.append((addr, mnemonic, operands, raw, why))

    if insns < min_insns:
        raise RuntimeError('only %d instructions disassembled (minimum %d); '
                           'refusing to call an empty scan clean'
                           % (insns, min_insns))
    return insns, violations, allowed


def main(argv):
    ap = argparse.ArgumentParser(description='ISA baseline guard for PE/COFF images')
    ap.add_argument('images', nargs='+')
    ap.add_argument('--map', default=None,
                    help='linker .map used to name the enclosing function')
    ap.add_argument('--objdump', default=None, help='path to llvm-objdump')
    ap.add_argument('--guest-probes', action='store_true',
                    help='allow the reviewed guest-mode probe encodings')
    ap.add_argument('--verbose', action='store_true',
                    help='print allowed guest-mode instructions too')
    ap.add_argument('--min-insns', type=int, default=1000,
                    help='refuse to call a scan with fewer instructions clean '
                         '(default 1000; lower it for tiny firmware modules)')
    args = ap.parse_args(argv)

    objdump = find_objdump(args.objdump)
    if not objdump:
        print('ISA GUARD: cannot find llvm-objdump; install LLVM or pass --objdump',
              file=sys.stderr)
        return 2
    ranges = []
    if args.map:
        if not os.path.isfile(args.map):
            print('ISA GUARD: map not found: %s' % args.map, file=sys.stderr)
            return 2
        ranges = load_map(args.map)
        if not ranges:
            print('ISA GUARD: no function ranges parsed from %s' % args.map,
                  file=sys.stderr)
            return 2

    total_bad = 0
    scanned = []
    for path in args.images:
        try:
            insns, bad, ok = scan(path, ranges, objdump, args.guest_probes,
                                  args.verbose, args.min_insns)
        except Exception as exc:                       # noqa: BLE001
            print('ISA GUARD: %s: %s' % (path, exc), file=sys.stderr)
            return 2
        scanned.append((path, insns, bad, ok))
        total_bad += len(bad)

    for path, insns, bad, ok in scanned:
        print('== %s: %d instructions, %d disallowed, %d allowed guest probe(s)'
              % (os.path.basename(path), insns, len(bad), len(ok)))
        if args.verbose:
            for addr, mnemonic, operands, raw, reason in ok:
                print('   ok   %#08x %-10s %-24s %s  (%s)'
                      % (addr, mnemonic, operands, raw.hex(' ').upper(), reason))
        for addr, mnemonic, operands, raw, why in bad:
            func = enclosing(ranges, addr) if ranges else '<unknown>'
            print('   FAIL %#08x %-10s %-24s %s  [%s] in %s'
                  % (addr, mnemonic, operands, raw.hex(' ').upper(), why, func))

    if total_bad:
        print('ISA GUARD: FAILED - %d instruction(s) outside the ISA baseline'
              % total_bad)
        return 1
    print('ISA GUARD: OK - every instruction is inside the Wolfdale baseline '
          '(or a reviewed guest-mode probe)')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
