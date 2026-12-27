#!/usr/bin/env python3
"""Assemble both compilers' uncommon opcodes and inspect op, widths, predicates,
VSIB scale and 4-register group alignment. This is not a hardware execution test.
"""
import argparse,collections,re,subprocess as sp,sys,tempfile
from pathlib import Path
import x64_intrinsic_form_oracle as base
sys.path.insert(0,str(base.root/'tools'));import gen_x86_intrinsic_rare as gen
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--air',required=True);p.add_argument('--ref',required=True);a=p.parse_args()
 clang='clang' in base.run([a.ref,'--version']).lower();groups=collections.defaultdict(list);checked=skip=0
 for n,fs,ret,ts in gen.shapes():groups[fs].append((n,ret,ts))
 with tempfile.TemporaryDirectory() as td:
  d=Path(td)
  for fs,entries in groups.items():
   if clang and fs[0] in ('avx5124fmaps','avx5124vnniw','avx512pf'):skip+=len(entries);continue
   src=['#include <immintrin.h>'];expected=[]
   for n,rt,ts in entries:
    pf='avx512pf' in fs;v2='avx512vp2intersect' in fs;masked='_mask' in n;zero='_maskz' in n
    for sc,hint in ([(s,h) for s in (1,2,4,8) for h in (2,3)] if pf else [(0,0)]):
     name='entry'+str(len(expected));ts2=ts[:-2] if pf else ts
     fargs=','.join(t+' x'+str(i) for i,t in enumerate(ts2));call=','.join('x'+str(i) for i in range(len(ts2)))+(f',{sc},{hint}' if pf else '')
     src.append(f'{rt} {name}({fargs}){{'+('return ' if rt!='void' else '')+n+'('+call+');}')
     if pf:
      op='v'+('gather' if 'gather' in n else 'scatter')+'pf'+('1' if hint==2 else '0')+('d' if 'i32' in n else 'q')+n[-2:]
      width='ymm' if 'i32' in n and n.endswith('pd') else 'zmm';expected.append((op,width,sc,'pred',False))
     elif v2:expected.append(('vp2intersect'+('d' if n.endswith('32') else 'q'),{'__m128i':'xmm','__m256i':'ymm','__m512i':'zmm'}[ts[0]],0,'pair',False))
     else:
      op=('v'+n.split('_')[-2]+n[-2:]) if fs[0]=='avx5124fmaps' else 'vp'+n.split('_')[-2]
      expected.append((op,'xmm' if n.endswith('ss') else 'zmm',0,'group',zero))
   srcfile=d/'ops.c';srcfile.write_text('\n'.join(src));flags=['-m'+f for f in fs]
   for cc in (a.air,a.ref):
    obj=d/'ops.o';base.run([cc,'-O2',*flags,'-c',str(srcfile),'-o',str(obj)])
    dump=base.run(['objdump','-dr','--no-show-raw-insn',str(obj)])
    for i,(op,width,sc,kind,zero) in enumerate(expected):
     m=re.search(r'<entry'+str(i)+r'>:\n(.+?)(?:\n\n|\Z)',dump,re.S);assert m,(fs,i,dump)
     inst=re.search(r'\b'+op+r'\s+([^\n]+)',m[1]);assert inst,(cc,fs,i,op,m[1]);args=inst[1]
     assert re.search('%'+width+r'\d+',args),(cc,i,op,width,args)
     if kind=='pred':
      assert re.search(r'\(%.+,%'+width+r'\d+(?:,'+str(sc)+r')?\)\{%k[1-7]\}',args),(cc,i,op,sc,args)
      if sc!=1:assert ','+str(sc)+')' in args,(cc,i,sc,args)
     elif kind=='pair':
      assert len(re.findall('%'+width+r'\d+',args))==2 and re.search(r',%k[0246]$',args),(cc,i,args)
     else:
      r=re.search(r'\(.*?\),%'+width+r'(\d+),%'+width+r'(\d+)',args)
      assert r and int(r[1])%4==0,(cc,i,args)
      assert ('{z}' in args)==zero,(cc,i,args)
   if 'avx512pf' in fs:
    for s,h in [(0,'2'),(3,'3'),(16,'3'),('x','3'),(4,'0'),(8,'7'),(2,'x')]:
     srcfile.write_text(f'#include <immintrin.h>\nvoid f(__m512i i,void*p,int x){{_mm512_prefetch_i64gather_pd(i,p,{s},{h});}}')
     for cc in (a.air,a.ref):
      q=sp.run([cc,'-O2',*flags,'-c',str(srcfile),'-o',str(d/'no.o')],capture_output=True)
      assert q.returncode,(cc,s,h)
   checked+=len(expected)
 print(f'{checked} instantiated functions assembled/disassembled in both compilers; {skip} reference-unsupported APIs skipped; no execution')
if __name__=='__main__':main()
