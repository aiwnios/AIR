#!/usr/bin/env python3
"""Mix native ELF ms_abi definitions, pointers and callers across compilers."""
from pathlib import Path
import tempfile, os, sys, subprocess as sp
air,*refs=sys.argv[1:]
if not refs:raise SystemExit(77)
air=str(Path(air).resolve())
header=r'''
#include <immintrin.h>
#include <string.h>
#define M __attribute__((ms_abi,noinline))
typedef __m128i __attribute__((ms_abi)) Fn(unsigned long long,__m128i,__m256i,unsigned long long,__m512i,__m128i,__m256i,unsigned long long);
extern M __m128i f(unsigned long long,__m128i,__m256i,unsigned long long,__m512i,__m128i,__m256i,unsigned long long);
extern Fn *volatile callback;
extern M unsigned cf(__m128i,__m256i,__m512i);
'''
callee=r'''
M __m128i f(unsigned long long p,__m128i a,__m256i b,unsigned long long q,__m512i c,__m128i d,__m256i e,unsigned long long r){
  unsigned char x[16],y[32],z[64],w[16],u[32];__m128i out;
  __builtin_memcpy(x,&a,16);__builtin_memcpy(y,&b,32);__builtin_memcpy(z,&c,64);__builtin_memcpy(w,&d,16);__builtin_memcpy(u,&e,32);
  for(unsigned i=0;i<16;i++)x[i]^=y[i+16]^z[i+48]^w[i]^u[31-i]^(unsigned char)(p+3*q+5*r+i);
  __builtin_memcpy(&out,x,16);return out;
}
Fn *volatile callback=f;
'''
caller=r'''
int main(void){
  unsigned char bytes[224];for(unsigned i=0;i<sizeof bytes;i++)bytes[i]=(unsigned char)(97*i+11);
  for(unsigned off=0;off<16;off++){
    __m128i a,d;__m256i b,e;__m512i c;unsigned char z[16];
    __builtin_memcpy(&a,bytes+off,16);__builtin_memcpy(&b,bytes+off+1,32);
    __builtin_memcpy(&c,bytes+off+3,64);__builtin_memcpy(&d,bytes+off+7,16);__builtin_memcpy(&e,bytes+off+17,32);
    /* Microsoft x64 permits the callee to overwrite the by-reference
       argument copies. The C caller's originals must be unchanged. */
    if(cf(a,b,c))return 2;
    if(__builtin_memcmp(&a,bytes+off,16)||__builtin_memcmp(&b,bytes+off+1,32)||__builtin_memcmp(&c,bytes+off+3,64))return 3;
    for(unsigned j=0;j<2;j++){
      unsigned long long p=193+off,q=117-off,r=77+j;
      __m128i o=j?callback(p,a,b,q,c,d,e,r):f(p,a,b,q,c,d,e,r);__builtin_memcpy(z,&o,16);
      for(unsigned i=0;i<16;i++)if(z[i]!=(unsigned char)(bytes[off+i]^bytes[off+1+i+16]^bytes[off+3+i+48]^bytes[off+7+i]^bytes[off+17+31-i]^(unsigned char)(p+3*q+5*r+i)))return 1;
    }
  }return 0;
}
'''
host='avx512f' in Path('/proc/cpuinfo').read_text().split()
with tempfile.TemporaryDirectory() as d:
    os.chdir(d)
    for n,s in [('caller',caller),('callee',callee)]:Path(n+'.c').write_text(header+s)
    Path('cf.s').write_text('''.text
.globl cf
cf:
 movq %rcx,%rax
 orq %rdx,%rax
 orq %r8,%rax
 andl $15,%eax
 movb $0x97,15(%rcx)
 movb $0x92,31(%rdx)
 movb $0x86,63(%r8)
 ret
.section .note.GNU-stack,"",@progbits
''')
    sp.run([refs[0],'-c','cf.s','-o','cf.o'],check=True)
    count=0
    for level in ('-O0','-O2','-O3'):
        for i,cc in enumerate([air]+refs):
            for side in ('caller','callee'):
                sp.run([cc,level,'-mavx512f','-fno-lto','-c',side+'.c','-o',f'{side}{i}.o'],check=True)
        for i in range(len(refs)+1):
            for j in range(len(refs)+1):
                sp.run([refs[0],f'caller{i}.o',f'callee{j}.o','cf.o','-o','test'],check=True)
                if host:
                    p=sp.run(['./test'])
                    if p.returncode:raise SystemExit(f'{level}, caller {i}, callee {j}: {p.returncode}')
                    count+=1
    print(f'{count} real x86-64 ELF ms_abi cross-compiler runs; no Windows execution claimed.')
