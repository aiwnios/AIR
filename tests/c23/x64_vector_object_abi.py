#!/usr/bin/env python3
"""Real cross-TU vector object accesses, SysV register exhaustion and variadics."""
import platform
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

AIR = Path(sys.argv[1]).resolve()
REFS = sys.argv[2:] or [cc for cc in ('gcc', 'clang') if shutil.which(cc)]
if platform.system() != 'Linux' or platform.machine() != 'x86_64' or not REFS:
    sys.exit(77)
# An AVX2 build must not execute on a host without AVX2.
if 'avx2' not in Path('/proc/cpuinfo').read_text().split():
    sys.exit(77)

decl = r'''
#include <immintrin.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdarg.h>
typedef struct UBox { unsigned char c; __m128i_u x; __m256i_u y; } UBox;
_Static_assert(_Alignof(__m128i_u)==1 && sizeof(__m128i_u)==16, "XMM memory type");
_Static_assert(_Alignof(__m256i_u)==1 && sizeof(__m256i_u)==32, "YMM memory type");
_Static_assert(_Alignof(__m128_u)==1 && _Alignof(__m128d_u)==1, "XMM float aliases");
_Static_assert(_Alignof(__m256_u)==1 && _Alignof(__m256d_u)==1, "YMM float aliases");
_Static_assert(_Alignof(__m128i)==16 && _Alignof(__m256i)==32, "register types");
_Static_assert(offsetof(UBox,x)==1 && offsetof(UBox,y)==17 && sizeof(UBox)==49, "packed-by-type");
void object_copy(unsigned char *, const unsigned char *);
uint32_t aliases(uint32_t *, __m128i_u *, __m256i_u *, __m128i, __m256i);
__m256i ninth(__m256i,__m256i,__m256i,__m256i,__m256i,__m256i,__m256i,__m256i,__m256i);
int variadic(int, ...);
'''
callee = r'''
void object_copy(unsigned char *dst, const unsigned char *src){
  *(__m128i_u *)dst = *(const __m128i_u *)src;
  *(__m256i_u *)(dst+16) = *(const __m256i_u *)(src+16);
}
uint32_t aliases(uint32_t *p,__m128i_u *x,__m256i_u *y,__m128i a,__m256i b){
  *p=17; *x=a;
  uint32_t i=*p;
  *y=b;
  return i^*p;
}
__m256i ninth(__m256i a,__m256i b,__m256i c,__m256i d,__m256i e,__m256i f,__m256i g,__m256i h,__m256i i){
  return _mm256_xor_si256(_mm256_xor_si256(a,h),i);
}
int variadic(int seed, ...){
  va_list ap; va_start(ap,seed);
  int bad=0;
  for(unsigned n=0;n<10;n++){
    __m128i a=va_arg(ap,__m128i);
    __m256i b=va_arg(ap,__m256i);
    unsigned long long xa[2],xb[4]; memcpy(xa,&a,16);memcpy(xb,&b,32);
    for(unsigned j=0;j<2;j++) if(xa[j]!=(unsigned long long)(seed+j))bad++;
    for(unsigned j=0;j<4;j++) if(xb[j]!=(unsigned long long)(seed+10+j))bad++;
  }
  if(va_arg(ap,int)!=918273)bad++;
  va_end(ap);return bad;
}
'''
caller = r'''
int main(void){
  unsigned char src[96],dst[96];
  for(int n=0;n<96;n++)src[n]=(unsigned char)(n*57+3);
  for(unsigned i=0;i<32;i++)for(unsigned j=0;j<32;j++){
    memset(dst,0xaa,96);object_copy(dst+i,src+j);
    for(unsigned k=0;k<96;k++)
      if(dst[k]!=(unsigned char)(k>=i&&k<i+48?src[j+k-i]:0xaa))return 1;
  }
  uint32_t mem[16],aa[4]={1,2,3,4},bb[8]={5,6,7,8,9,10,11,12};
  __m128i a; __m256i b;memcpy(&a,aa,16);memcpy(&b,bb,32);
  if(aliases(mem+2,(__m128i_u *)(mem+1),(__m256i_u *)mem,a,b)!=5u)return 2;
  for(unsigned z=1;z<=8;z++){
    unsigned long long s[4]={z,z+1,z+2,z+3},t[4]={z+10,z+11,z+12,z+13};
    memcpy(&a,s,16);memcpy(&b,t,32);
    __m256i p,q;memcpy(&p,s,32);q=ninth(p,b,b,b,b,b,b,b,p);
    if(memcmp(&q,&b,32))return 3;
    if(variadic(z,a,b,a,b,a,b,a,b,a,b,a,b,a,b,a,b,a,b,a,b,918273))return 4;
  }
  return 0;
}
'''
def run(cmd, d):
    sp.run(cmd, cwd=d, check=True, timeout=60)

with tempfile.TemporaryDirectory() as d:
    p=Path(d)
    for name,body in [('callee',callee),('caller',caller)]:
        (p/(name+'.c')).write_text(decl+body)
    n=0
    for ti in ('-O0','-O2','-O3'):
        for i,cc in enumerate([str(AIR),*REFS]):
            for side in ('callee','caller'):
                run([cc,ti,'-mavx2','-fstrict-aliasing','-fno-lto','-c',side+'.c','-o',f'{i}-{side}.o'],d)
        for i in range(len(REFS)+1):
            for j in range(len(REFS)+1):
                run([REFS[0],f'{i}-callee.o',f'{j}-caller.o','-o','case'],d)
                run([str(p/'case')],d)
                n+=1
    print(f'{n} mixed-compiler executions passed (exact lane, overlap and vararg checks).')
