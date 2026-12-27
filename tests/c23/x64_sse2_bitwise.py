#!/usr/bin/env python3
"""SSE2 full-width bitwise operators and the byte-mask idiom used by strchr."""
from pathlib import Path
import platform
import re
import subprocess as sp
import sys
import tempfile

UNIT = r'''
typedef signed char B __attribute__((vector_size(16),aligned(1)));
typedef unsigned long long Q __attribute__((vector_size(16),aligned(1)));
__attribute__((noinline)) B vac(B a,B b){return a&b;}
__attribute__((noinline)) B vor(B a,B b){return a|b;}
__attribute__((noinline)) B vxr(B a,B b){return a^b;}
__attribute__((noinline)) Q vandq(Q a,Q b){return a&b;}
__attribute__((noinline)) unsigned stop(B a,B needle){B z={0};return __builtin_ia32_pmovmskb128((a==z)|(a==needle));}
__attribute__((noinline)) void store_or(B *out,const B *a,const B *b){*out=*a|*b;}
'''
HOST = r'''
typedef signed char B __attribute__((vector_size(16),aligned(1)));
typedef unsigned long long Q __attribute__((vector_size(16),aligned(1)));
extern B vac(B,B),vor(B,B),vxr(B,B);
extern Q vandq(Q,Q);
extern unsigned stop(B,B);
extern void store_or(B*,const B*,const B*);
int main(void){
  B a,b,n;
  for(unsigned seed=0;seed<256;++seed){
    unsigned mask=0;
    for(int i=0;i<16;++i){
      a[i]=(signed char)(i*19+seed);
      b[i]=(signed char)(((i*67)^seed)+i);
      n[i]=(signed char)(seed*3);
      if(!a[i]||a[i]==n[i])mask|=1u<<i;
    }
    B x=vac(a,b), y=vor(a,b), z=vxr(a,b);
    if(stop(a,n)!=mask)return 2;
    for(int i=0;i<16;++i)
      if((unsigned char)x[i]!=(unsigned char)(a[i]&b[i]) ||
         (unsigned char)y[i]!=(unsigned char)(a[i]|b[i]) ||
         (unsigned char)z[i]!=(unsigned char)(a[i]^b[i]))return 3;
    char bytes[49]={0};
    B *p=(B*)(bytes+1), *q=(B*)(bytes+17), *r=(B*)(bytes+33);
    *p=a;*q=b;store_or(r,p,q);
    for(int i=0;i<16;++i)if((*r)[i]!=y[i])return 4;
  }
  Q qa={0x19a77a17fae2179ULL,0xdeadbeef0baa1234ULL};
  Q qb={0x098fe3faebb99e8ULL,0x874238738f7540e8ULL};
  Q r=vandq(qa,qb);
  return r[0]!=(qa[0]&qb[0])||r[1]!=(qa[1]&qb[1]);
}
'''


def main():
    if sys.platform != 'linux' or platform.machine() not in ('x86_64','amd64'):
        return 77
    air, gcc = (str(Path(x).resolve()) for x in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix='air-sse2-bitwise-') as name:
        w=Path(name)
        (w/'unit.c').write_text(UNIT)
        (w/'host.c').write_text(HOST)
        def run(*cmd,**kw): return sp.run(cmd,cwd=w,check=True,timeout=30,**kw)
        for opt in ('-O0','-O2'):
            for id,cc in (('a',air),('g',gcc)):
                for src in ('unit','host'):
                    run(cc,'-std=gnu11',opt,'-c',src+'.c','-o',id+src+'.o')
            for obj,host in (('a','g'),('g','a')):
                run(gcc,obj+'unit.o',host+'host.o','-o','program')
                run(w/'program')
        asm=sp.check_output(('objdump','-dr','aunit.o'),cwd=w,text=True)
        for op in ('pand','por','pxor','pcmpeqb','pmovmskb'):
            assert re.search(r'\b'+op+r'\b',asm),asm
        bad=sp.run((air,'-std=gnu11','-mno-sse2','-c','unit.c','-o','bad.o'),cwd=w,
                   capture_output=True,text=True,timeout=30)
        assert bad.returncode and 'native vector_size requires 8/16 bytes with SSE' in bad.stderr and not (w/'bad.o').exists(),bad.stderr
    return 0

if __name__=='__main__':
    sys.exit(main())
