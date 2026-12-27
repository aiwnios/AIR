#!/usr/bin/env python3
"""Exhaustive 8-bit and boundary/random 16/32/64-bit KTEST/KORTEST oracles."""
import argparse,subprocess as sp,tempfile,re
from pathlib import Path
root=Path(__file__).resolve().parents[2]
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--air',required=True);p.add_argument('--ref',default='gcc');a=p.parse_args()
 h=(root/'c23/frontend/include/airx86masktests.h').read_text();names=re.findall(r'^#define (_(?:kortest|ktest|mm512_kortest)\w*)\(',h,re.M)
 with tempfile.TemporaryDirectory() as td:
  d=Path(td);s='#include <immintrin.h>\nunsigned FN(int i,unsigned long long a,unsigned long long b,unsigned char *p){switch(i){\n';spec=[]
  for i,name in enumerate(names):
   k=re.search(r'(kortest|ktest)([cz]?)',name);w=re.search(r'mask(\d+)',name);w=w[1] if w else '16';s+=f'case {i}: return {name}(a,b'+('' if k[2] else ',p')+');\n';spec.append('{'+','.join([w,str(int(k[1]=='kortest')),str({'':0,'c':1,'z':2}[k[2]])])+'}')
  (d/'f.c').write_text(s+'}return 99;}')
  for cc,fn in [(a.air,'ac'),(a.ref,'oracle')]:sp.run([cc,'-O2','-mavx512f','-mavx512dq','-mavx512bw','-DFN='+fn,'-c',d/'f.c','-o',d/(fn+'.o')],check=True)
  c="""#include <stdint.h>
#include <stdio.h>
extern unsigned ac(int,unsigned long long,unsigned long long,unsigned char*),oracle(int,unsigned long long,unsigned long long,unsigned char*);
static uint64_t next(uint64_t *s){*s^=*s<<13;*s^=*s>>7;return *s^=*s<<17;}
int main(void){ const unsigned desc[][3]={DESC}; unsigned long cases=0;
for(unsigned i=0;i<sizeof desc/sizeof *desc;i++){unsigned n=desc[i][0];uint64_t mask=~(uint64_t)0>>(64-n),seed=0x9ceb11947647bd35ull;
for(unsigned j=0;j<(n==8?65536:8192);j++){uint64_t a=next(&seed)&mask,b=next(&seed)&mask;
 if(n==8){a=j&255;b=j>>8;}else switch(j%8){case 0:b=a;break;case 1:b=(~a)&mask;break;case 2:a=0;break;case 3:b=mask;break;case 4:b=0;break;case 5:a=mask;break;}
 unsigned _or=desc[i][1],k=desc[i][2],z=_or?(a|b)==0:(a&b)==0,c=_or?(a|b)==mask:((~a)&b)==0,w=k==1?c:z;
 unsigned char x[]={0xd1,0x55,0xd2},y[]={0xd1,0x55,0xd2};
 unsigned v=ac(i,a,b,x+1),u=oracle(i,a,b,y+1);
 if(v!=w||u!=w||x[1]!=(k?0x55:c)||y[1]!=x[1]||x[0]!=0xd1||x[2]!=0xd2||y[0]!=0xd1||y[2]!=0xd2){printf("bad form %u input %u\\n",i,j);return 1;}cases++;}}
 printf("%zu mask flags, %lu cases match scalar model and compiler, byte-store canaries intact\\n",sizeof desc/sizeof *desc,cases);}
""".replace('DESC',','.join(spec))
  (d/'h.c').write_text(c);sp.run([a.ref,d/'h.c',d/'ac.o',d/'oracle.o','-o',d/'h'],check=True);sp.run([d/'h'],check=True)
if __name__=='__main__':main()
