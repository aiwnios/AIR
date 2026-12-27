#!/usr/bin/env python3
"""Exercise public aliases at their GNU minimum ISA, not just preprocessing."""
from pathlib import Path
import argparse,sys,re,subprocess as sp,tempfile
import x64_intrinsic_form_oracle as base
import x64_rounding_instruction_oracle as rounding_ref
sys.path.insert(0,str(base.root/'tools'));import gen_x86_intrinsic_aliases as gen
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--air',required=True);p.add_argument('--ref',required=True);p.add_argument('--compile-only',action='store_true');p.add_argument('--feature');p.add_argument('--instruction-oracle',action='store_true',help='Use independent masked VSQRT for Clang 19 spurious FP exceptions');p.add_argument('--filter',default='.');a=p.parse_args()
 clang='clang' in base.run([a.ref,'--version']).lower();cpu=set(Path('/proc/cpuinfo').read_text().split());ok=skip=0;bad=[]
 with tempfile.TemporaryDirectory() as td:
  d=Path(td)
  for n,rt,ts,fs,params,t,terms in gen.shapes():
   if a.feature and a.feature not in fs or not re.search(a.filter,n):continue
   if not a.compile_only and any({'sse4.1':'sse4_1','avx512fp16':'avx512_fp16'}.get(f,f) not in cpu for f in fs):skip+=1;continue
   try:
    # First fetch eight lanes per test input independently. Using memcpy
    # avoids assuming that an unaligned byte buffer is a pointer to a vector.
    # An immediate remains a literal, never a dynamic value for these APIs.
    hdr='#include <immintrin.h>\n';f='';ops=[];flags=['-m'+v for v in fs]
    for j,(ty,par) in enumerate(zip(ts,params)):
     literal=ty in ('int','unsigned') and (par in ('R','D') and 'round' in n or re.search(r'cvt_roundps_ph',n) and j==len(ts)-1)
     if literal:ops+=['4'];continue
     f+=f'{ty} x{j};__builtin_memcpy(&x{j},p+{128+64*j},sizeof x{j});';ops+=['x'+str(j)]
    normal=f'{rt} result={n}('+','.join(ops)+');__builtin_memcpy(p,&result,sizeof result);'
    src=d/'f.c';template=hdr+'static __attribute__((noinline)) void apply(unsigned char*p){'+f+'@BODY@}\nunsigned FN(int k,unsigned char*p,unsigned csr){unsigned out;__asm__ volatile ("ldmxcsr %0"::"m"(csr):"memory");apply(p);__asm__ volatile ("stmxcsr %0":"=m"(out)::"memory");return out;}'
    for cc,label in [(a.air,'ac'),(a.ref,'oracle')]:
     custom=rounding_ref.body(t,rt,4) if label=='oracle' and a.instruction_oracle and '_sqrt_round_' in t else None
     src.write_text(template.replace('@BODY@',custom+'__builtin_memcpy(p,&r,sizeof r);' if custom else normal))
     base.run([cc,'-O2',*flags,*(['-ffp-model=strict'] if cc==a.ref and clang else []),'-DFN='+label,'-c',str(src),'-o',str(d/(label+'.o'))])
    if not a.compile_only:
     pre='static const char*const which[]={"'+n+'"};static const int strict_payload=1;static const unsigned arity[]={0},width[]={'+str(base.width(rt))+'},check[]={'+str(base.width(rt))+'},fptype[][8]={{0}};\n'
     (d/'h.c').write_text(pre+base.harness);base.run([a.ref,str(d/'h.c'),str(d/'ac.o'),str(d/'oracle.o'),'-o',str(d/'run')]);base.run([str(d/'run')])
    ok+=1
   except Exception as e:bad.append(n);print('FAIL',n,e,flush=True)
 print(f'{ok}/{ok+len(bad)} aliases; {skip} hardware-ineligible; '+('compile/assemble only' if a.compile_only else f'{ok*48} hardware observations'),flush=True)
 if bad:raise SystemExit(1)
if __name__=='__main__':main()
