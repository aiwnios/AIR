#!/usr/bin/env python3
"""Exercise Clang's alternative public SSE/AVX spellings, independently of native GCC."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile
SRC=r'''
#include <immintrin.h>
#include <string.h>
typedef unsigned U;typedef unsigned long long L;
int main(void){
 union{__m64 v;L q;}a,b,c;a.q=0x80000002ffffffffull;b.q=5;
 c.v=_mm_add_si64(a.v,b.v);if(c.q!=a.q+b.q)return 1;c.v=_mm_sub_si64(b.v,a.v);if(c.q!=b.q-a.q)return 2;
 for(U t=0;t<256;t++){U v[16],idx[16],ip[16];float fs[16],fo[16];double ds[8],d[8],tab[24],dest[24];L ltab[24],ldest[24],lb[8];U k=t,k16=t*257;
  for(U i=0;i<16;i++){v[i]=(t+1)*(i%2?7u:-3u)+i;idx[i]=((i*3)+5+t)&15;ip[i]=i<8?2*i:0xffffffffu;fs[i]=(int)v[i];}
  for(U i=0;i<24;i++){tab[i]=i*7.0-t;ltab[i]=((L)(t+9)<<34)+i;dest[i]=-1000;ldest[i]=0;}
  for(U i=0;i<8;i++)ds[i]=(int)v[i]+0.5;
  __m512i x=_mm512_loadu_si512(v),ix=_mm512_loadu_si512(idx),ipx=_mm512_loadu_si512(ip);
  __m512 f=_mm512_loadu_ps(fs);__m512d df=_mm512_loadu_pd(ds);
  @CONVERT@
  @BITS@
  __m512i perm=_mm512_permutevar_epi32(ix,x);U po[16];_mm512_storeu_si512(po,perm);
  for(U i=0;i<16;i++)if(po[i]!=v[idx[i]])return 15;
  perm=_mm512_mask_permutevar_epi32(x,k16,ix,x);_mm512_storeu_si512(po,perm);
  for(U i=0;i<16;i++)if(po[i]!=(k16&(1u<<i)?v[idx[i]]:v[i]))return 16;
  @MEM@
 }
 return 0;
}'''
def code():
    conv=[]
    for suffix,ctype,X in [('epi32','(int)v[i]','x'),('epu32','v[i]','x'),('ps','fs[i]','f')]:
        for mask in (False,True):
            n='_mm512_'+('mask_' if mask else '')+'cvt'+suffix+'lo_pd'
            conv+=['_mm512_storeu_pd(d,'+n+'('+('df,k,' if mask else '')+X+'));',
                   'for(U i=0;i<8;i++)if(d[i]!='+(f'((k&(1u<<i))?(double){ctype}:ds[i])' if mask else '(double)'+ctype)+')return 10;']
    for mask in (False,True):
        n='_mm512_'+('mask_' if mask else '')+'cvtpd_pslo'
        conv+=['_mm512_storeu_ps(fo,'+n+'('+('f,k,' if mask else '')+'df));',
               'for(U i=0;i<16;i++)if(fo[i]!=(i>=8?0:' + ('(k&(1u<<i)?(float)ds[i]:fs[i])' if mask else '(float)ds[i]')+'))return 11;']
    bits=[]
    for w in (128,256):
        pre='_mm256' if w==256 else '_mm';vtype=f'__m{w}i'
        for op in ('and','andnot'):
            for elem in (32,64):
                bits+=['{'+vtype+' l,r,o;U q[8];__builtin_memcpy(&l,v,sizeof l);__builtin_memcpy(&r,idx,sizeof r);o='+pre+'_'+op+'_epi'+str(elem)+'(l,r);__builtin_memcpy(q,&o,sizeof o);',
                   'for(U i=0;i<'+str(w//32)+';i++)if(q[i]!=(('+('~' if op=='andnot' else '')+'v[i])&idx[i]))return 13;}']
    mem=[]
    for typ,base,mname,out,buf,dst,filler in [('pd','tab','_mm512_storeu_pd','d','df','dest','-1000'),('epi64','ltab','_mm512_storeu_si512','lb','x','ldest','0')]:
        init='ds[i]' if typ=='pd' else '((L)v[2*i]|((L)v[2*i+1]<<32))'
        for mask in (False,True):
            n='_mm512_'+('mask_' if mask else '')+'i32lo'
            mem+=[mname+'('+out+','+n+'gather_'+typ+'('+((buf+',k,') if mask else '')+'ipx,'+base+',8));',
                  'for(U i=0;i<8;i++)if('+out+'[i]!='+(f'(k&(1u<<i)?{base}[2*i]:{init})' if mask else base+'[2*i]')+')return 17;',
                  'for(U i=0;i<24;i++)'+dst+'[i]='+filler+';',
                  n+'scatter_'+typ+'('+dst+','+('k,' if mask else '')+'ipx,'+buf+',8);',
                  'for(U i=0;i<8;i++)if('+dst+'[2*i]!='+(f'(k&(1u<<i)?{init}:{filler})' if mask else init)+'||'+dst+'[2*i+1]!='+filler+')return 18;']
    return SRC.replace('@CONVERT@','\n'.join(conv)).replace('@BITS@','\n'.join(bits)).replace('@MEM@','\n'.join(mem))
def main():
 with tempfile.TemporaryDirectory() as td:
  d=Path(td);s=d/'test.c';o=d/'test.o';exe=d/'test'
  for cc in sys.argv[1:]:
   s.write_text(code())
   sp.run([cc,'-O2','-mavx512f','-mavx512vl','-c',s,'-o',o],check=True)
   sp.run(['cc',o,'-o',exe],check=True)
   if 'avx512vl' in Path('/proc/cpuinfo').read_text():sp.run([exe],check=True);print(cc,'28 alternate interfaces × 256 test vectors with scalar oracle',flush=True)
   else:print(cc,'28 alternate spellings compiled, not executed',flush=True)
   s.write_text('#include <pmmintrin.h>\nvoid f(void*p,unsigned a,unsigned b){_mm_monitor(p,a,b);_mm_mwait(a,b);}\n')
   sp.run([cc,'-O2','-msse3','-c',s,'-o',o],check=True)
   asm=sp.check_output(['objdump','-dr',o],text=True)
   if not all(s in asm for s in ('monitor','mwait')):raise RuntimeError('missing native monitor/wait')
   print(cc,'monitor/mwait: assemble/disassemble only; never executed',flush=True)
if __name__=='__main__':main()
