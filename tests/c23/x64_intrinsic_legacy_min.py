#!/usr/bin/env python3
"""Run legacy SSE-only intrinsics and reject VEX/EVEX instructions in AIR objects."""
import argparse,sys,re,tempfile
from pathlib import Path
from collections import defaultdict
import x64_intrinsic_form_oracle as base
sys.path.insert(0,str(base.root/'tools'))
import gen_x86_legacy_min_isa as gen
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--air',required=True);p.add_argument('--ref',required=True);a=p.parse_args()
 groups=defaultdict(list)
 for fs,_,n,k,op,t in gen.shapes():
  typ={'ps':'__m128','pd':'__m128d','i':'__m128i'}[t]
  for i in range(16 if k=='imm' else 1):
   groups[fs].append((n,k,typ,i))
 count=0;total=0
 with tempfile.TemporaryDirectory() as td:
  d=Path(td)
  for fs,es in groups.items():
   for tag,cc in [('ac',a.air),('oracle',a.ref)]:
    s=['#include <immintrin.h>']
    for i,(n,k,ty,imm) in enumerate(es):
     stmt=f'static __attribute__((noinline)) void w{i}(unsigned char*p){{'
     num=3 if k=='blend' else 2 if k in ('bin','ptest') else 1
     for j in range(num):
      stmt+=f'_Alignas(64) {ty} x{j};__builtin_memcpy(&x{j},p+{128*(j+1)},16);'
     args=','.join('x'+str(j) for j in range(num))
     if k=='pointer':args='(void*)&x0'
     if k=='imm':args+=','+str(imm)
     t='int' if k=='ptest' else ty;s+=[stmt+f'{t} r={n}({args});__builtin_memcpy(p,&r,sizeof r);}}']
    s+=['unsigned '+tag+'(int c,unsigned char*p,unsigned csr){unsigned out;__asm__ volatile ("ldmxcsr %0"::"m"(csr):"memory");switch(c){']
    s += [f'case {i}:w{i}(p);break;' for i in range(len(es))]
    s+=['}__asm__ volatile ("stmxcsr %0":"=m"(out)::"memory");return out;}']
    src=d/(tag+'.c');src.write_text('\n'.join(s));base.run([cc,'-O2','-m'+fs,'-mno-avx','-c',str(src),'-o',str(d/(tag+'.o'))])
   dis=base.run(['objdump','-drw','--no-show-raw-insn',str(d/'ac.o')])
   if re.search(r'^\s*[0-9a-f]+:\s+v[a-z][a-z0-9]+\b',dis,re.M):raise ValueError('legacy-only object contains VEX/EVEX mnemonic')
   h='static const char*which[]={'+','.join('"'+n+'['+str(i)+']"' for n,k,t,i in es)+'};\nstatic const int strict_payload=1;\n'
   for key,vals in [('width',[4 if k=='ptest' else 16 for n,k,t,i in es]),('check',[4 if k=='ptest' else 16 for n,k,t,i in es]),('arity',[3 if k=='blend' else 2 if k in ('bin','ptest') else 1 for n,k,t,i in es])]:
    h+='static const unsigned '+key+'[]={'+','.join(map(str,vals))+'};\n'
   h+='static const unsigned fptype[][8]={'+','.join('{'+','.join([str({'__m128':1,'__m128d':2,'__m128i':0}[t])]*3)+'}' for n,k,t,i in es)+'};\n'
   (d/'run.c').write_text(h+base.harness);base.run([a.ref,str(d/'run.c'),str(d/'ac.o'),str(d/'oracle.o'),'-o',str(d/'run')]);base.run([str(d/'run')])
   count+=len({n for n,_,_,_ in es});total+=len(es)*48
 print(f'{count} APIs at minimum SSE3/SSSE3/SSE4 feature; {total} exact bytes + MXCSR; no VEX/EVEX mnemonics')
if __name__=='__main__':main()
