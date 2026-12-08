#!/usr/bin/env python3
"""Recursive-descent disassembly of the PE32 module (fixes: seed from .text start,
   harvest E8 rel32 targets by linear sweep, then walk)."""
import struct, sys, collections, pickle
import capstone

from rompath import ROM  # noqa: E402  (see rompath.py)
d = open(ROM,'rb').read()
MOD = 0xC1000
e_lfanew = struct.unpack_from('<I', d, MOD+0x3C)[0]
P = MOD + e_lfanew
nsec, = struct.unpack_from('<H', d, P+6)
optsz, = struct.unpack_from('<H', d, P+20)
O = P+24
entry, = struct.unpack_from('<I', d, O+8)
S = O+optsz
secs=[]
for i in range(nsec):
    name = d[S+40*i:S+40*i+8].rstrip(b'\0').decode('latin1')
    vsz, va, rsz, rptr = struct.unpack_from('<IIII', d, S+40*i+8)
    secs.append((name,vsz,va,rsz,rptr))
tv = [s for s in secs if s[0]=='.text'][0]
code_va, code_rsz, code_rptr = tv[2], tv[3], tv[4]
code_off = MOD + code_rptr
code = d[code_off:code_off+code_rsz]
print("entry RVA=0x%X   .text RVA=0x%X size=0x%X file=0x%06X..0x%06X" % (entry, code_va, code_rsz, code_off, code_off+code_rsz))

md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)

# 1) linear sweep to harvest call targets
seeds = {code_va, code_va+0x0, entry}
sweep_hits = 0
for off in range(0, len(code)-5):
    if code[off] == 0xE8:
        rel = struct.unpack_from('<i', code, off+1)[0]
        t = code_va + off + 5 + rel
        if code_va <= t < code_va+code_rsz:
            seeds.add(t); sweep_hits += 1
print("harvested %d call targets from linear sweep" % sweep_hits)

# 2) recursive descent
funcs = {}
seen = set()
work = list(seeds)
while work:
    f = work.pop()
    if f in seen: continue
    seen.add(f)
    instrs=[]
    pc = f
    while True:
        off = pc - code_va
        if off < 0 or off >= len(code)-15: break
        got = list(md.disasm(code[off:off+15], pc, count=1))
        if not got:
            break
        ins = got[0]
        instrs.append((ins.address, ins.mnemonic, ins.op_str, ins.size))
        nxt = ins.address + ins.size
        if ins.mnemonic in ('ret','retf','iretd','iret','hlt'):
            break
        if ins.mnemonic == 'jmp':
            t = None
            if ins.op_str.startswith('0x'):
                try: t = int(ins.op_str,16)
                except ValueError: t=None
            if t is not None and code_va <= t < code_va+code_rsz:
                work.append(t)
                break
            break
        if ins.mnemonic == 'call' and ins.op_str.startswith('0x'):
            try: t=int(ins.op_str,16)
            except ValueError: t=None
            if t is not None and code_va <= t < code_va+code_rsz:
                work.append(t)
        pc = nxt
        if len(instrs) > 6000: break
    funcs[f] = instrs

total = sum(len(v) for v in funcs.values())
print("functions: %d   instructions: %d" % (len(funcs), total))

# 3) emit listing
with open('pe_text.asm','w', encoding='ascii') as fh:
    for f in sorted(funcs):
        fh.write("\n; -------- func RVA 0x%05X  (file 0x%06X) --------\n" % (f, code_off + (f-code_va)))
        for a,m,o,s in funcs[f]:
            fh.write("  %05X  %-8s %s\n" % (a, m, o))
print("wrote pe_text.asm")

# 4) candidates
print()
print("=== decompressor candidates (shift+movzx+branch density) ===")
cands=[]
for f,ins in funcs.items():
    mn=[i[1] for i in ins]
    if len(ins)<20: continue
    nsh  = sum(1 for m in mn if m in ('shl','shr','sar','shld','shrd'))
    nbt  = sum(1 for m in mn if m in ('movzx','movsx'))
    nlp  = sum(1 for m in mn if m.startswith('j') or m=='loop')
    nld  = sum(1 for m in mn if m in ('lodsb','lodsw','lodsd','movsb','movsd','stosb','stosd'))
    cands.append((nsh*2+nbt+nld, f, len(ins), nsh,nbt,nlp,nld))
cands.sort(reverse=True)
for sc,f,n,nsh,nbt,nlp,nld in cands[:20]:
    print("  RVA 0x%05X file %06X  %4d insns  sh=%d movzx=%d jcc=%d ld/st=%d" % (f, code_off+(f-code_va), n,nsh,nbt,nlp,nld))

pickle.dump({'funcs':funcs,'code_va':code_va,'code_off':code_off,'secs':secs}, open('pe_funcs.pkl','wb'))
