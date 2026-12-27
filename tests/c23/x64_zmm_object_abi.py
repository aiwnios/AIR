#!/usr/bin/env python3
"""Exercise ZMM return/parameter registers, stack overflow area and va_arg."""
import os
import platform
import subprocess as sp
import sys
import tempfile
from pathlib import Path

air, *refs = sys.argv[1:]
if not refs or platform.system() != 'Linux' or platform.machine() != 'x86_64': sys.exit(77)
host = 'avx512f' in Path('/proc/cpuinfo').read_text().split()
header = r"""
#include <immintrin.h>
#include <stdarg.h>
#include <string.h>
#include <stddef.h>
_Static_assert(sizeof(__m512i)==64 && _Alignof(__m512i)==64, "zmm object");
_Static_assert(sizeof(__m512_u)==64 && _Alignof(__m512_u)==1, "unaligned float");
_Static_assert(sizeof(__m512i_u)==64 && _Alignof(__m512i_u)==1, "unaligned int");
_Static_assert(sizeof(__m512d_u)==64 && _Alignof(__m512d_u)==1, "unaligned double");
_Static_assert(_Generic((__mmask8)0,unsigned char:1,default:0), "k8 type");
_Static_assert(_Generic((__mmask16)0,unsigned short:1,default:0), "k16 type");
_Static_assert(_Generic((__mmask32)0,unsigned int:1,default:0), "k32 type");
_Static_assert(_Generic((__mmask64)0,unsigned long long:1,default:0), "k64 type");
typedef struct {__m512i x;} wrapped;
typedef union {__m512i x;__m256i y;} overlay;
typedef union {__m512i x;unsigned long long gp;} memclass;
struct U {unsigned char lead; __m512i_u data; unsigned char guard;};
_Static_assert(offsetof(struct U,data)==1 && sizeof(struct U)==66, "offset");
__m512i native(__m512i,__m512i);
__m512i indirect_ret(__m512i (*)(__m512i,__m512i), __m512i,__m512i);
wrapped through(wrapped, overlay, memclass);
__m512i many(__m512i,__m512i,__m512i,__m512i,__m512i,__m512i,__m512i,__m512i,__m512i,__m512i);
int check_va(int,...);
void misalign(unsigned char*,const unsigned char*);
"""
callee = r"""
void misalign(unsigned char*d,const unsigned char*s){*(__m512i_u*)d=*(const __m512i_u*)s;}
__m512i native(__m512i x,__m512i y){
  __asm__("vpxorq %1,%0,%0":"+x"(x):"x"(y));return x;
}
__m512i indirect_ret(__m512i (*fn)(__m512i,__m512i),__m512i x,__m512i y){return fn(x,y);}
wrapped through(wrapped a,overlay b,memclass m){
  wrapped r;r.x=native(native(a.x,b.x),m.x);return r;
}
__m512i many(__m512i a,__m512i b,__m512i c,__m512i d,__m512i e,__m512i f,__m512i g,__m512i h,__m512i i,__m512i j){
 return native(native(native(native(a,b),native(c,d)),native(native(e,f),native(g,h))),native(i,j));
}
int check_va(int n,...){
 va_list ap;va_start(ap,n);
 for(int i=0;i<n;i++){
   __m512i x=va_arg(ap,__m512i);unsigned char q[64];memcpy(q,&x,64);
   for(int j=0;j<64;j++)if(q[j]!=(unsigned char)(31*i+13*j+7))return 1;
   if(va_arg(ap,unsigned)!=(unsigned)(2*i+1))return 2;
 }
 int sentinel=va_arg(ap,int);va_end(ap);return sentinel!=3337;
}
"""
caller = r"""
int main(void){
 unsigned char bytes[10][64],x[64],r[64],src[128],dst[128];__m512i a[10],got;
 for(unsigned i=0;i<10;i++)for(unsigned j=0;j<64;j++)bytes[i][j]=(unsigned char)(31*i+13*j+7);
 for(unsigned i=0;i<10;i++)memcpy(a+i,bytes[i],64);
 got=many(a[0],a[1],a[2],a[3],a[4],a[5],a[6],a[7],a[8],a[9]);memcpy(r,&got,64);
 for(unsigned j=0;j<64;j++){x[j]=0;for(unsigned i=0;i<10;i++)x[j]^=bytes[i][j];}
 if(memcmp(r,x,64))return 1;
 got=indirect_ret(native,a[3],a[7]);memcpy(r,&got,64);
 for(unsigned j=0;j<64;j++)if(r[j]!=(unsigned char)(bytes[3][j]^bytes[7][j]))return 2;
 wrapped w={a[7]};overlay o;memclass m;o.x=a[8];m.x=a[9];
 w=through(w,o,m);memcpy(r,&w.x,64);
 for(unsigned j=0;j<64;j++)if(r[j]!=(unsigned char)(bytes[7][j]^bytes[8][j]^bytes[9][j]))return 3;
 if(check_va(5,a[0],1u,a[1],3u,a[2],5u,a[3],7u,a[4],9u,3337))return 4;
 for(unsigned j=0;j<128;j++)src[j]=(unsigned char)(17*j+11);
 for(unsigned i=0;i<64;i++)for(unsigned j=0;j<64;j++){
   memset(dst,0xaa,128);misalign(dst+i,src+j);
   for(unsigned k=0;k<128;k++)if(dst[k]!=(unsigned char)(k>=i&&k<i+64?src[j+k-i]:0xaa))return 5;
 }
 return 0;
}
"""
with tempfile.TemporaryDirectory() as work:
    os.chdir(work)
    for name, body in [('caller',caller),('callee',callee)]:
        Path(name+'.c').write_text(header+body)
    n=0
    for level in ['-O0','-O2','-O3']:
        for k,cc in enumerate([air]+refs):
            for side in ['caller','callee']:
                sp.run([cc,level,'-mavx512f','-fstrict-aliasing','-fno-lto','-c',side+'.c','-o',f'{side}{k}.o'],check=True)
        for k in range(1+len(refs)):
            for m in range(1+len(refs)):
                sp.run([refs[0],f'caller{k}.o',f'callee{m}.o','-o','case'],check=True)
                if host:
                    run=sp.run(['./case'])
                    if run.returncode:raise SystemExit(f'{level} caller {k} callee {m}: result {run.returncode}')
                    n+=1
    print(f'{n} SysV hardware executions, AVX512F present: {host}')
