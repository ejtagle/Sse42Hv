#!/usr/bin/env python3
"""Recursive-descent 16-bit disassembly of the 0xB0000 module; enumerate every
   rdmsr/wrmsr with the MSR number in ECX."""
import struct, collections, pickle
import capstone

from rompath import ROM  # noqa: E402  (see rompath.py)
d = open(ROM,'rb').read()
BASE = 0xB0000
END  = 0xB8000          # code part (0xB8000+ is a compressed blob)
code = d[BASE:END]
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_16)
md.detail = False

# seeds: module entry + all E9 rel16 entries of the table at 0xB0100
seeds = {0x60, 0x7B, 0x100}
n = 0
o = 0x100
while BASE+o < BASE+0x200 and d[BASE+o] == 0xE9:
    rel = struct.unpack_from('<h', d, BASE+o+1)[0]
    seeds.add((o + 3 + rel) & 0xFFFF)
    o += 3; n += 1
print("jump-table entries at 0xB0100: %d (targets seeded)" % n)
# also harvest all E8/E9 rel16 targets inside the code by linear sweep
for off in range(0, len(code)-3):
    if code[off] in (0xE8, 0xE9):
        rel = struct.unpack_from('<h', code, off+1)[0]
        t = (off + 3 + rel) & 0xFFFF
        if 0x60 <= t < len(code): seeds.add(t)
print("seeds total: %d" % len(seeds))

funcs = {}
seen = set()
work = list(seeds)
while work:
    f = work.pop()
    if f in seen: continue
    seen.add(f)
    ins_list = []
    pc = f
    while True:
        got = list(md.disasm(code[pc:pc+16], pc, count=1))
        if not got: break
        ins = got[0]
        ins_list.append((pc, ins.mnemonic, ins.op_str, ins.size))
        nxt = pc + ins.size
        if ins.mnemonic in ('ret','retf','iret','iretd','hlt','cbw'):
            if ins.mnemonic != 'cbw': break
        if ins.mnemonic == 'jmp':
            op = ins.op_str
            if op.startswith('0x'):
                try: t=int(op,16)
                except ValueError: t=None
                if t is not None and 0x60 <= t < len(code):
                    work.append(t); break
            break
        if ins.mnemonic in ('call','jmp') and ins.op_str.startswith('0x'):
            try: t=int(ins.op_str,16)
            except ValueError: t=None
            if t is not None and 0x60 <= t < len(code): work.append(t)
        pc = nxt
        if len(ins_list) > 4000: break
    funcs[f] = ins_list
print("functions: %d, instructions: %d" % (len(funcs), sum(len(v) for v in funcs.values())))

# ---- MSR audit on the disassembled instruction stream ----
print()
print("=== every rdmsr/wrmsr found in the disassembly, with the ECX value ===")
sites = []
for f in sorted(funcs):
    lst = funcs[f]
    last_ecx = None
    for i,(pc,m,op,sz) in enumerate(lst):
        if m in ('mov','xor','or','and','add','lea'):
            # track ecx / cx loads
            if op.startswith('ecx, 0x'):
                last_ecx = int(op.split('0x')[1],16)
            elif op.startswith('ecx, ') and op != 'ecx, 0x':
                last_ecx = 'reg/mem: '+op
            elif op.startswith('cx, 0x'):
                last_ecx = int(op.split('0x')[1],16)
            elif op.startswith('ecx, ecx'):
                pass
        if m in ('rdmsr','wrmsr'):
            sites.append((pc, m, last_ecx, f))
        if m in ('call','ret','retf','jmp'):
            if m == 'call': pass
print("  total MSR accesses: %d" % len(sites))
cnt = collections.Counter(s[2] for s in sites)
for k,v in sorted(cnt.items(), key=lambda kv:(str(type(kv[0])), kv[0] if isinstance(kv[0],int) else 0)):
    if isinstance(k,int):
        print("    MSR 0x%03X  x%d" % (k,v))
    else:
        print("    %-28s x%d" % (k,v))
print()
print("  any 0x3A?  ", [s for s in sites if s[2]==0x3A])
print()
print("=== full site list ===")
for pc,m,ecx,f in sites:
    print("   0B%04X  %-5s  ecx=%s   (func 0B%04X)" % (BASE-0xB0000+pc, m, hex(ecx) if isinstance(ecx,int) else ecx, BASE-0xB0000+f))

pickle.dump({'funcs':funcs}, open('bmod_funcs.pkl','wb'))
