#!/usr/bin/env python3
"""Check lane order, once-only caller argument evaluation and undefined lanes."""
from pathlib import Path
import argparse,sys,tempfile
import x64_intrinsic_form_oracle as base
sys.path.insert(0,str(base.root/'tools'));import gen_x86_intrinsic_constructors as gen
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--air',required=True);p.add_argument('--ref',required=True);p.add_argument('--half',action='store_true');p.add_argument('--compile-only',action='store_true');a=p.parse_args();errors=[];ok=0
 with tempfile.TemporaryDirectory() as td:
  d=Path(td)
  for n,fs,ret,kind,ty,count,width in gen.shapes():
   if ('avx512fp16' in fs)!=a.half:continue
   try:
    # Each input counter is independent; do not assume an order of
    # evaluation among different arguments.
    pre='#include <immintrin.h>\n';f='';ops=[]
    for i in range(count):
     f+=f'{ty} v{i};__builtin_memcpy(&v{i},src+sizeof v{i}*{i},sizeof v{i});';ops+=[f'(seen[{i}]++,v{i})']
    f+=f'{ret} r={n}('+','.join(ops)+');__builtin_memcpy(dst,&r,sizeof r);'
    src=d/'f.c';src.write_text(pre+'void FN(unsigned char*dst,unsigned char*src,unsigned char*seen){'+f+'}')
    for cc,label in [(a.air,'ac'),(a.ref,'oracle')]:
     # Clang's corresponding unspecified-512 integer spelling is epi32;
     # it does not publish the GNU si512 synonym. No result bits are promised.
     alias=['-D_mm512_undefined_si512=_mm512_undefined_epi32'] if cc==a.ref and 'clang' in str(cc) and n=='_mm512_undefined_si512' else []
     base.run([cc,*alias,'-O2',*['-m'+v for v in fs],'-DFN='+label,'-c',str(src),'-o',str(d/(label+'.o'))])
    if not a.compile_only:
     model='memcpy(expected,src,W);' if kind in ('cast','setr') else 'for(int i=0;i<C;i++)memcpy(expected+i*(W/C),src+(C-1-i)*(W/C),W/C);' if kind=='set' else ''
     checkw=0 if kind=='undef' else width
     h='#include <stdio.h>\n#include <string.h>\nextern void ac(unsigned char*,unsigned char*,unsigned char*),oracle(unsigned char*,unsigned char*,unsigned char*);\n'
     h+=f'int main(void){{enum{{W={width},C={count}}};unsigned char raw[200],a[100],b[100],seen[70],other[70],expected[100];for(int it=0;it<32;it++){{for(int j=0;j<200;j++)raw[j]=j*19+it*53;unsigned char*src=raw+(it&15);memset(a,0x55,100);memset(b,0x55,100);memset(seen,0,70);memset(other,0,70);ac(a+3,src,seen);oracle(b+3,src,other);'+model+f'if(memcmp(a+3,expected,{checkw})||memcmp(b+3,expected,{checkw})||memcmp(a,b,3)||memcmp(a+3+W,b+3+W,100-3-W))return 1;for(int j=0;j<70;j++)if(seen[j]!=(j<C)||other[j]!=(j<C))return 2;}}return 0;}}'
     (d/'h.c').write_text(h);base.run([a.ref,str(d/'h.c'),str(d/'ac.o'),str(d/'oracle.o'),'-o',str(d/'run')]);base.run([str(d/'run')])
    ok+=1
   except Exception as e:errors.append(n);print('FAIL',n,e,flush=True)
 print(f'{ok}/{ok+len(errors)} constructors/casts, '+('compile/assemble only' if a.compile_only else f'{ok*32} checks; unspecified bytes not compared'),flush=True)
 if errors:raise SystemExit(1)
if __name__=='__main__':main()
