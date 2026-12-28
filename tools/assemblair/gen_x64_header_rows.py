#!/usr/bin/env python3
"""Offline catalog builder: pip install iced-x86==1.21.0. No assembler at runtime.
Keep only mnemonics used in AIR's checked-in x86 intrinsic headers, admitting
only operand roles the shared encoder can construct and verify independently.
The checked-in output, not this Python dependency, is used by normal builds.
"""
import argparse
from importlib.metadata import version
from pathlib import Path
import re
from iced_x86 import (Code, EncodingKind, Mnemonic, OpCodeInfo, OpCodeOperandKind,
                      OpCodeTableKind, TupleType, MemorySizeExt)
HERE=Path(__file__).resolve().parent
HEADERS=HERE.parents[1]/"c23/frontend/include"
OUT=HERE/"x64_header_rows.inc"
def enum(m): return {getattr(m,n):n for n in dir(m) if n.isupper()}
MN,OP,TUP=map(enum,(Mnemonic,OpCodeOperandKind,TupleType))
def names():
    names=set()
    for p in HEADERS.glob("*.h"):
        for asm in re.findall(r'__asm__\s*(?:volatile\s*)?\(\s*"([^"]+)"',p.read_text()):
            names.update(a.split()[0].lower() for a in asm.split(";") if a.split())
    return names
def generate():
    assert version("iced-x86")=="1.21.0"
    used=names() | {"ldmxcsr","stmxcsr"} # public wrapper runtime MXCSR controls
    isa_names={x.lower() for x in MN.values()}
    rows=[]
    for code in sorted(enum(Code)):
        i=OpCodeInfo(code)
        name=MN[i.mnemonic].lower()
        suffixes=set("lqxyz") if re.match(r"v?(?:cvt|fpclass)",name) else set()
        aliases=[name]+[name+s for s in sorted(suffixes) if name+s in used and name+s not in isa_names]
        # GNU conversion suffixes describe both source and destination sizes.
        # Only expose the exact MOVSX/MOVZX form; never introduce a generic
        # implicit conversion between mismatched register classes.
        if name in ("movsx","movzx") and i.operand_size==32:
            source=i.op_kind(1)
            if source in (OpCodeOperandKind.R8_OR_MEM,OpCodeOperandKind.R16_OR_MEM):
                aliases=["mov"+name[3]+("b" if source==OpCodeOperandKind.R8_OR_MEM else "w")+"l"]
        if name=="setb":aliases.append("setc")
        if name=="sete":aliases.append("setz")
        prednames=[]
        if re.fullmatch(r"v?cmp(?:ps|pd|ss|sd)",name):
            prednames=[(name[:-2]+pred+name[-2:],n) for n,pred in enumerate(
                ("eq","lt","le","unord","neq","nlt","nle","ord"))]
        if (all(n not in used for n in aliases) and all(n not in used for n,_ in prednames)) or not i.mode64 or not i.is_instruction or i.encoding>2 or i.op_code_len!=1: continue
        if i.is_rm_group: continue
        op=[OP[x] for x in i.op_kinds()]
        if op and op[0]=="SEG_RDI": op=op[1:] # implicit destination address
        if (name not in ("movnti","movsx","movzx","ldmxcsr","stmxcsr") and not name.startswith("set") and not any(x.startswith(("XMM","YMM","ZMM","MM_","KP1_","XMMP3_","ZMMP3_","MEM_VSIB")) for x in op)) or not 1<=len(op)<=4: continue
        kinds=[]; reg=rm=vv=imm=-1
        for n,k in enumerate(op):
            if k=="IMM8": kinds.append(8);imm=n;continue
            if k.startswith("MEM_VSIB"):
                kinds.append({"X":33,"Y":34,"Z":35}[k[-1]]);rm=n;continue
            if k=="MEM": kinds.append(16);rm=n;continue
            if k=="KP1_REG":k="K_REG"
            if k in ("XMMP3_VVVV","ZMMP3_VVVV"):k=k.replace("P3_","_")
            if k in ("XMM_IS4","YMM_IS4"):kinds.append(37 if k[0]=="X" else 38);imm=n;continue
            m=re.fullmatch(r"(XMM|YMM|ZMM|MM|K|R32|R64|R16|R8)_(REG|OR_MEM|RM|VVVV)",k)
            if not m: break
            base={"XMM":1,"YMM":2,"ZMM":3,"K":4,"R32":5,"R64":6,"R16":7,"R8":9,"MM":10}[m[1]]
            kinds.append(base+(16 if m[2]=="OR_MEM" else 0))
            if m[2]=="REG": reg=n
            elif m[2]=="VVVV": vv=n
            else: rm=n
        if len(kinds)!=len(op) or rm<0 or (reg<0 and not i.is_group and not name.startswith("set")):continue
        family=i.encoding
        table={OpCodeTableKind.T0F:1,OpCodeTableKind.T0F38:2,OpCodeTableKind.T0F3A:3,
               OpCodeTableKind.MAP5:5,OpCodeTableKind.MAP6:6}.get(i.table)
        if table is None:continue
        if i.encoding==0 and table>3:continue
        pp=max(i.mandatory_prefix-1,0); mandatory=(0,102,243,242)[pp] if not family else 0
        size=MemorySizeExt.size(i.memory_size)
        tup=int(re.match(r"N(\d+)",TUP[i.tuple_type])[1]) if family==2 else 1
        broadcast=MemorySizeExt.element_size(i.broadcast_memory_size) if i.can_broadcast else 0
        ctl=(i.can_use_op_mask_register | i.can_use_zeroing_masking<<1 |
             i.require_op_mask_register<<2 | i.can_use_rounding_control<<3 |
             i.can_suppress_all_exceptions<<4 | i.requires_unique_dest_reg_num<<5 | i.requires_unique_reg_nums<<6)
        l=0 if i.is_lig else i.l
        w=0 if i.is_wig else i.w
        # Legacy operand-size64 requests REX.W (e.g. CVTSI2SS r/m64).
        width=8 if not family and i.operand_size==64 else 0
        fields=(width,i.op_code,table,mandatory,w,l if family else 0,pp,-1,
                reg,rm,i.group_index if i.is_group else -1,-1,vv,imm,int(imm>=0),family,tup)
        kinds+=(4-len(kinds))*[0]
        for nm in aliases:
            if nm not in used:continue
            shape=kinds[:]
            if nm!=name and name not in ("movsx","movzx") and not name.startswith("set"):
                suff=nm[-1]
                if name=="vcvtneps2bf16" and family!=2:continue # EVEX GAS suffix, not AVX-NE-CONVERT
                if suff in "xyz":
                    if (not shape[rm]&16 or size!={"x":16,"y":32,"z":64}[suff]):continue
                    if name!="vcvtneps2bf16":shape[rm]=16 # Explicit GAS source memory-size qualifier
                elif not any((k&15)=={"l":5,"q":6}[suff] for k in shape):continue
            rows.append((nm,len(op),tuple(shape),size,broadcast,ctl,fields))
            if name in ("blendvps","blendvpd","pblendvb"):
                # GAS also spells the implicit input XMM0 explicitly.
                shape[len(op)]=11
                rows.append((nm,len(op)+1,tuple(shape),size,broadcast,ctl,fields))
        if imm>=0 and imm==len(op)-1:
            for nm,predicate in prednames:
                if nm not in used:continue
                fs=list(fields);fs[7]=predicate;fs[13]=-1;fs[14]=0
                # A fixed trailing predicate is still after ModRM/displacement,
                # not an integer opcode extension.
                fs[7]=-1
                ks=kinds[:];ks[imm]=0
                rows.append((nm,len(op)-1,tuple(ks),size,broadcast,ctl,tuple(fs)+(predicate+1,)))

    fixed={"monitor":0xc8010f,"mwait":0xc9010f,"vzeroall":0x77fcc5,"vzeroupper":0x77f8c5}
    for nm in fixed:
        assert nm in used
        rows.append((nm,0,(0,0,0,0),0,0,0,(0,)*17))
    rows=sorted(set(rows),key=lambda r:(r[0],r[-1][15],
               # GAS chooses the dedicated m64 <-> XMM MOVQ forms instead of
               # semantically equivalent MOVD/Q-with-REX.W forms.
               (r[0] in ("movq","vmovq") and (r[-1][0]==8 or r[-1][4])),
               r[-1][1],r))
    def arr(v):return "{"+",".join(map(str,v))+"}"
    comment="/* Generated by gen_x64_header_rows.py from iced-x86 1.21.0 metadata.\n * Copyright (C) 2018-present iced project and contributors; see specs/iced-x86/LICENSE.txt. */\n"
    return comment+"\n".join('{"%s",%s,%s,%s,%s,%s,%s},'%(n,c,arr(k),z,b,ctl,arr(f[:17])+","+str(f[17] if len(f)>17 else 0)+","+hex(fixed.get(n,0))) for n,c,k,z,b,ctl,f in rows)+"\n"
if __name__=="__main__":
    p=argparse.ArgumentParser();p.add_argument("--check",action="store_true");args=p.parse_args()
    generated=generate()
    if args.check: raise SystemExit(OUT.read_text()!=generated)
    OUT.write_text(generated)
