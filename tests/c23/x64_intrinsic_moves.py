#!/usr/bin/env python3
"""Check page-end exact accesses, disabled lanes, paired pointers, NT and canaries."""
from pathlib import Path
import argparse,sys,subprocess as sp,tempfile
import x64_intrinsic_form_oracle as base
sys.path.insert(0,str(base.root/'tools'));import gen_x86_intrinsic_moves as gen
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--air',required=True);p.add_argument('--ref',required=True);p.add_argument('--compile-only',action='store_true');p.add_argument('--half',action='store_true');a=p.parse_args()
 with tempfile.TemporaryDirectory() as td:
  d=Path(td);ok=cases=0
  for i,(n,fs,w,kind,k,z,t) in enumerate(gen.shapes()):
   if ('avx512fp16' in fs)!=a.half:continue
   ld=kind.startswith('load') or kind in ('lddqu','ntload')
   arg={'loadmask':'k,(void*)p' if z else 'v,k,(void*)p','storemask':'(void*)p,k,v','loadhalf':'(void*)q,(void*)p','storehalf':'(void*)q,(void*)p,v'}.get(kind,'(void*)p' if ld else '(void*)p,v')
   body=(t+' r='+n+'('+arg+');__builtin_memcpy(out,&r,sizeof r);' if ld else n+'('+arg+');')
   src=d/'w.c';src.write_text(f'#include <immintrin.h>\nvoid FN(unsigned char*p,unsigned char*q,unsigned char*out,unsigned char*in,unsigned char k){{{t} v;__builtin_memcpy(&v,in,sizeof v);'+body+'}')
   for cc,label in [(a.air,'ac'),(a.ref,'oracle')]:
    base.run([cc,'-O2',*['-m'+v for v in fs],'-DFN='+label,'-c',str(src),'-o',str(d/(label+'.o'))])
   if a.compile_only:ok+=1;continue
   src=d/'h.c'
   src.write_text(r'''
#include <sys/mman.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
extern void ac(unsigned char*,unsigned char*,unsigned char*,unsigned char*,unsigned char);
extern void oracle(unsigned char*,unsigned char*,unsigned char*,unsigned char*,unsigned char);
int main(void){size_t page=sysconf(_SC_PAGESIZE);unsigned char *m[3];
for(int j=0;j<3;j++){m[j]=mmap(0,4*page,3,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);if(m[j]==MAP_FAILED||mprotect(m[j]+page,page,PROT_NONE)||mprotect(m[j]+3*page,page,PROT_NONE))return 2;}
unsigned char in[64],out[3][96];
for(int off=0;off<16;off++)for(int km=0;km<256;km++){if(ALIGNED && off!=0)continue;
for(int j=0;j<3;j++){for(int k=0;k<256;k++){m[j][page-256+k]=k*77+13+km;m[j][3*page-256+k]=k*53+29-km;}memset(out[j],0xc3,96);}
for(int k=0;k<64;k++)in[k]=k*29+km+off;
const size_t dist=(MASK && !(km&1) && (off==0||off==1))?0:BYTES+off;
unsigned char *v=m[2]+page-dist,*hi=m[2]+3*page-16-off;
if(LOAD){memset(out[2]+8,0,WIDTH);if(!MASK||(km&1))memcpy(out[2]+8,v,BYTES);else if(!ZERO)memcpy(out[2]+8,in,BYTES);if(HALF)memcpy(out[2]+8+16,hi,16);}
else if(!MASK||(km&1)){memcpy(v,in,BYTES);if(HALF)memcpy(hi,in+16,16);}
for(int j=0;j<2;j++){(j?oracle:ac)(m[j]+page-dist,m[j]+3*page-16-off,out[j]+8,in,km);__asm__ volatile ("sfence":::"memory");
if(memcmp(out[j],out[2],96)||memcmp(m[j]+page-256,m[2]+page-256,256)||memcmp(m[j]+3*page-256,m[2]+3*page-256,256)){
printf("FAIL %s off %d mask %d side %d\n",NAME,off,km,j);return 1;}}}
return 0;}
'''.replace('ALIGNED',str(int(kind in ('ntstore','ntload') or n.endswith(('_load_ph','_store_ph'))))).replace('MASK',str(int(kind.endswith('mask')))).replace('HALF',str(int(kind.endswith('half')))).replace('LOAD',str(int(ld))).replace('ZERO',str(int(z))).replace('BYTES',str(k)).replace('WIDTH',str(w//8)).replace('NAME','"'+n+'"'))
   base.run([a.ref,'-O2',str(src),str(d/'ac.o'),str(d/'oracle.o'),'-o',str(d/'run')]);base.run([str(d/'run')]);ok+=1;cases+=256*(1 if kind in ('ntstore','ntload') or n.endswith(('_load_ph','_store_ph')) else 16)
  print(f'{ok} memory APIs, '+('compiled/assembled only' if a.compile_only else f'{cases} cases match scalar byte model + {a.ref}'))
if __name__=='__main__':main()
