#!/usr/bin/env python3
"""Parse the PE32 module at 0xC1000 (identical twin at 0xE002C) and do
   recursive-descent disassembly with capstone."""
import struct, sys, collections
import capstone

from rompath import ROM  # noqa: E402  (see rompath.py)
d = open(ROM,'rb').read()

MOD = 0xC1000          # module start (MZ)
MOD2 = 0xE002C         # identical twin

# ---- parse PE ----
e_lfanew = struct.unpack_from('<I', d, MOD+0x3C)[0]
print("MZ @ %06X  e_lfanew=0x%X -> PE @ %06X" % (MOD, e_lfanew, MOD+e_lfanew))
P = MOD + e_lfanew
assert d[P:P+4] == b'PE\0\0'
machine, nsec = struct.unpack_from('<HH', d, P+4)
ts, ptrsym, nsym, optsz, chars = struct.unpack_from('<IIIHH', d, P+8)
print("  Machine=0x%04X  Sections=%d  SizeOfOptionalHeader=0x%X  Characteristics=0x%04X" % (machine, nsec, optsz, chars))
O = P + 24
magic, = struct.unpack_from('<H', d, O)
print("  OptionalHeader Magic=0x%04X (%s)" % (magic, 'PE32' if magic==0x10b else 'PE32+'))
sizeOfCode, sizeOfInitData, sizeOfUninit, entry, baseOfCode, baseOfData = struct.unpack_from('<IIIIII', d, O+4)
imageBase, sectAlign, fileAlign = struct.unpack_from('<III', d, O+28)
sizeOfImage, sizeOfHeaders = struct.unpack_from('<II', d, O+56)
print("  SizeOfCode=0x%X SizeOfInitData=0x%X EntryPoint(RVA)=0x%X BaseOfCode=0x%X BaseOfData=0x%X" % (sizeOfCode,sizeOfInitData,entry,baseOfCode,baseOfData))
print("  ImageBase=0x%X SectionAlign=0x%X FileAlign=0x%X SizeOfImage=0x%X SizeOfHeaders=0x%X" % (imageBase,sectAlign,fileAlign,sizeOfImage,sizeOfHeaders))
ndir, = struct.unpack_from('<I', d, O+92)
print("  NumberOfRvaAndSizes=%d" % ndir)
DIRNAMES=['Export','Import','Resource','Exception','Security','Reloc','Debug','Arch','GlobalPtr','TLS','LoadConfig','BoundImport','IAT','DelayImport','CLR','Reserved']
for i in range(min(ndir,16)):
    rva,sz = struct.unpack_from('<II', d, O+96+8*i)
    if rva or sz: print("    Dir[%d] %-12s RVA=0x%X size=0x%X" % (i,DIRNAMES[i],rva,sz))
S = O + optsz
secs=[]
for i in range(nsec):
    name = d[S+40*i:S+40*i+8].rstrip(b'\0').decode('latin1')
    vsz, va, rsz, rptr = struct.unpack_from('<IIII', d, S+40*i+8)
    ch, = struct.unpack_from('<I', d, S+40*i+36)
    secs.append((name,vsz,va,rsz,rptr,ch))
    print("  Section %-8s VSZ=0x%-6X VA=0x%-6X RawSize=0x%-6X RawPtr=0x%-6X Ch=0x%08X" % (name,vsz,va,rsz,rptr,ch))
    print("            -> file 0x%06X .. 0x%06X" % (MOD+rptr, MOD+rptr+rsz))

def rva2file(rva):
    for name,vsz,va,rsz,rptr,ch in secs:
        if va <= rva < va+max(vsz,rsz):
            return MOD + rptr + (rva-va)
    if rva < sizeOfHeaders: return MOD + rva
    return None

text = None
for name,vsz,va,rsz,rptr,ch in secs:
    if name=='.text': text=(va, rsz, rptr)
print()
print("=== code region: RVA 0x%X size 0x%X file 0x%06X ===" % (text[0], text[1], MOD+text[2]))

# ---- recursive descent ----
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
md.detail = False
base_rva, code_sz, code_ptr = text
code_off = MOD + code_ptr
code = d[code_off:code_off+code_sz]
code_va = base_rva          # RVA of code[0]

targets = set([entry])
seen = set()
funcs = {}
work = [entry]
insns = {}
while work:
    f = work.pop()
    if f in seen: continue
    seen.add(f)
    instrs=[]
    pc = f
    while True:
        off = pc - code_va
        if off < 0 or off >= len(code)-16: break
        got = list(md.disasm(code[off:off+15], pc, count=1))
        if not got: 
            pc += 1; instrs.append((pc,None,None,None)); 
            continue
        ins = got[0]
        instrs.append((ins.address, ins.mnemonic, ins.op_str, ins.bytes))
        nxt = ins.address + ins.size
        if ins.mnemonic in ('ret','retf','iretd','iret','hlt','jmp') and not ins.op_str.startswith('0x'):
            pc = nxt; break
        if ins.mnemonic == 'jmp' and ins.op_str.startswith('0x'):
            t = int(ins.op_str,16)
            if t < code_va or t >= code_va+code_sz: pc = nxt; break
        if ins.mnemonic == 'call' and ins.op_str.startswith('0x'):
            t = int(ins.op_str,16)
            if code_va <= t < code_va+code_sz: targets.add(t)
        # unconditional terminator
        if ins.mnemonic in ('ret','retf','iretd','iret','hlt'):
            pc = nxt; break
        pc = nxt
        if len(instrs) > 4000: break
    funcs[f] = instrs
    for t in list(targets):
        if t not in seen: work.append(t)

print("=== functions discovered: %d, total instructions %d ===" % (len(funcs), sum(len(v) for v in funcs.values())))

# ---- find decompressor candidates ----
print()
print("=== candidate functions: contain shift + byte-load + loop ===")
cands=[]
for f,ins in funcs.items():
    mn = [i[1] for i in ins]
    nsh = sum(1 for m in mn if m in ('shl','shr','sar','shld','shrd','rol','ror'))
    nbt = sum(1 for m in mn if m in ('movzx','movsx','movsxd'))
    nlp = sum(1 for m in mn if m in ('loop','jne','jnz','jae','jb','jnc','jc','jl','jns','js','jbe','ja'))
    nst = sum(1 for m in mn if m in ('stosb','stosd','movsb','movsd','mov'))
    if len(ins)>=15 and nsh>=3 and nbt>=2 and nlp>=2:
        cands.append((nsh+nbt, f, len(ins), nsh,nbt,nlp))
cands.sort(reverse=True)
for sc,f,n,nsh,nbt,nlp in cands[:25]:
    print("  fn RVA 0x%05X (file %06X)  %4d insns  shift=%d movzx=%d jcc=%d" % (f, MOD+text[2]+(f-code_va), n, nsh,nbt,nlp))

import pickle
pickle.dump({'funcs':{k:[(a,m,o,b) for a,m,o,b in v] for k,v in funcs.items()},
             'code_va':code_va,'code_off':code_off,'entry':entry,'secs':secs,'MOD':MOD},
            open('pe_funcs.pkl','wb'))
print()
print("saved pe_funcs.pkl")
