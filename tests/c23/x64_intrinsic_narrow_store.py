#!/usr/bin/env python3
"""Check fault suppression, truncation and signed/unsigned saturation."""
import argparse,sys,tempfile
from collections import defaultdict
from pathlib import Path
import x64_intrinsic_form_oracle as base
sys.path.insert(0,str(base.root/'tools'))
import gen_x86_intrinsic_narrow_store as gen
main=r"""
#include <sys/mman.h>
#include <unistd.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
extern void ac(int,void*,const void*,uint64_t), oracle(int,void*,const void*,uint64_t);
int main(void){
 int ps=getpagesize();char *a=mmap(0,ps*2,3,MAP_PRIVATE|MAP_ANONYMOUS,-1,0),*b=mmap(0,ps*2,3,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
 if(a==MAP_FAILED||b==MAP_FAILED||mprotect(a+ps,ps,PROT_NONE)||mprotect(b+ps,ps,PROT_NONE))return 77;
 unsigned char in[64],expect[160];unsigned cases=0;
 for(unsigned c=0;c<sizeof(sh)/sizeof(*sh);c++){
 unsigned n=sh[c][0]/sh[c][1],ib=sh[c][1]/8,ob=sh[c][2]/8,sg=sh[c][3];
 uint64_t dm=(1ull<<sh[c][2])-1, im=UINT64_MAX>>(64-sh[c][1]),sign=im/2+1;
 uint64_t vals[]={0,1,dm,dm+1,dm/2,dm/2+1,dm/2+2,im,im-1,sign,sign-1,sign+1,im-dm/2,im-dm/2-1,0x55aa55aa55aa55aaull,0xe15476d108721ac3ull};
 for(int shift=0;shift<16;shift++)for(int mode=0;mode<7;mode++)for(unsigned of=0;of<8;of++){
 for(unsigned j=0;j<n;j++){uint64_t v=vals[(j+shift)%16];memcpy(in+j*ib,&v,ib);}
 uint64_t mask=mode==0?0:mode==1?UINT64_MAX:mode==2?0x55555555:mode==3?0xaaaaaaaa:mode==4?1ull<<(n-1):mode==5?(1ull<<(n/2))-1:0;
 unsigned off=mode==6?160:mode==5?160-ob*(n/2):16+of;
 for(unsigned j=0;j<160;j++)a[ps-160+j]=b[ps-160+j]=expect[j]=(unsigned char)(77*j+4);
 for(unsigned j=0;j<n;j++)if(mask>>j&1){
 uint64_t v=0;memcpy(&v,in+j*ib,ib);
 if(sg==2){if(v>dm)v=dm;}else if(sg==1){if(v&sign){if((im-v)>dm/2)v=dm/2+1;}else if(v>dm/2)v=dm/2;}
 memcpy(expect+off+j*ob,&v,ob);}
 ac(c,a+ps-160+off,in,mask);oracle(c,b+ps-160+off,in,mask);
 if(memcmp(a+ps-160,expect,160)||memcmp(b+ps-160,expect,160)){fprintf(stderr,"%s shift=%d mode=%d off=%u\n",names[c],shift,mode,of);return 1;}cases++;
 }}
 printf("%u\n",cases);return 0;
}"""
def run():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--air',required=True);p.add_argument('--ref',required=True);o=p.parse_args()
 groups=defaultdict(list);cpu=set(Path('/proc/cpuinfo').read_text().split());skip=0
 for v in gen.shapes():
  if any(f not in cpu for f in v[-1]):skip+=1;continue
  groups[v[-1]].append(v)
 if not groups:raise SystemExit(77)
 n=cases=0
 with tempfile.TemporaryDirectory() as td:
  d=Path(td)
  for fs,es in groups.items():
   for tag,cc in [('ac',o.air),('oracle',o.ref)]:
    s=['#include <immintrin.h>',f'void {tag}(int c,void*p,const void*in,unsigned long long k){{switch(c){{']
    for i,(name,w,_,_,_,_,_) in enumerate(es):s+=[f'case {i}:{{__m{w}i v;__builtin_memcpy(&v,in,sizeof v);{name}(p,k,v);return;}}']
    src=d/(tag+'.c');src.write_text('\n'.join(s+['}}']))
    base.run([cc,'-O2',*['-m'+f for f in fs],'-c',str(src),'-o',str(d/(tag+'.o'))])
   info='static const unsigned sh[][4]={'+','.join('{%d,%d,%d,%d}'%(w,b,o,{'':0,'s':1,'us':2}[s]) for _,w,s,b,o,_,_ in es)+'};\nstatic const char*names[]={'+','.join('"'+e[0]+'"' for e in es)+'};\n'
   (d/'run.c').write_text(info+main)
   base.run([o.ref,str(d/'run.c'),str(d/'ac.o'),str(d/'oracle.o'),'-o',str(d/'run')]);cases+=int(base.run([str(d/'run')]));n+=len(es)
 print(f'{n} APIs, {cases} protected-page/canary/saturation cases, {skip} hardware-ineligible')
if __name__=='__main__':run()
