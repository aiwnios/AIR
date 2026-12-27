#!/usr/bin/env python3
"""Compare typed reductions, including zero masks and MXCSR, to x86 CPU oracles."""
import argparse,sys,subprocess as sp,tempfile
from pathlib import Path
import x64_intrinsic_form_oracle as base
sys.path.insert(0,str(base.root/'tools'));import gen_x86_intrinsic_reductions as gen
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--air',required=True);p.add_argument('--ref',required=True);p.add_argument('--compile-only',action='store_true');p.add_argument('--half',action='store_true');p.add_argument('--intel-tree',action='store_true',help='Independent scalar instructions in the documented order for FP reductions, with GNU empty-mask identity');a=p.parse_args();bad=[];ok=0;clang='clang' in base.run([a.ref,'--version']).lower()
 with tempfile.TemporaryDirectory() as td:
  d=Path(td)
  for n,fs,ret,w,mask,op,t,types in gen.shapes():
   if ('avx512fp16' in fs)!=a.half:continue
   try:
    for label,cc in [('ac',a.air),('oracle',a.ref)]:
     src=d/'f.c';body=base.wrappers([(n,ret,types,fs)],label)
     if a.intel_tree and label=='oracle' and t in ('ps','pd'):
      fp='double' if t=='pd' else 'float';b=8 if t=='pd' else 4;length=w//(8*b)
      r=f'{fp} a[{length}];__builtin_memcpy(a,&x{int(mask)},sizeof a);'
      if mask:r+=f'for(int j=0;j<{length};j++)if(!((x0>>j)&1)) a[j]='+{'min':'__builtin_inf()','max':'-__builtin_inf()','mul':'1','add':'0'}[op]+';'
      # Independent reference uses a scalar in-out register, not copies of
      # the candidate's typed memory/register wrapper.
      r+=f'for(int h={length//2};h;h/=2)for(int j=0;j<h;j++) __asm__ volatile ("{op}{("sd" if b==8 else "ss")} %1,%0":"+x"(a[j]):"x"(a[j+h])); {fp} r=a[0];'
      j=body.index(ret+' r='+n+'(');end=body.index(';',j);body=body[:j]+r+body[end+1:]
     src.write_text(body);ff=['-m'+f for f in fs];ff+=['-mavx512vl','-mavx512bw'] if label=='oracle' and clang and fs==('avx2',) else []
     base.run([cc,'-O2',*ff,'-c',str(src),'-o',str(d/(label+'.o'))])
    if not a.compile_only:
     pre='static const char*const which[]={"'+n+'"};static const int strict_payload=1;static const unsigned arity[]={'+str(len(types))+'},width[]={'+str(base.width(ret))+'},check[]={'+str(base.width(ret))+'},fptype[][8]={{'+','.join('1' if tt=='__m512' else '2' if tt=='__m512d' else '0' for tt in types)+'}};\n'
     (d/'h.c').write_text(pre+base.harness);base.run([a.ref,str(d/'h.c'),str(d/'ac.o'),str(d/'oracle.o'),'-o',str(d/'run')]);base.run([str(d/'run')])
    ok+=1
   except Exception as e:bad.append(n);print('FAIL',n,e,flush=True)
 print(f'{ok}/{ok+len(bad)} reductions; '+('compile/assemble only' if a.compile_only else f'{ok*48} hardware observations'),flush=True)
 if bad:raise SystemExit(1)
if __name__=='__main__':main()
