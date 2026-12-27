#!/usr/bin/env python3
"""In-process, whole-result oracle for vector/mask values live across asm and C calls.

Usage: python3 x64_intrinsic_call_clobbers.py /path/to/aircc gcc clang.
The out-of-line SysV asm callee destroys ALL caller-saved vector/mask registers
and the entire input array. Re-reading the input after the call cannot pass.
"""
import pathlib
import subprocess as sp
import sys
import tempfile

N = 8
WORDS = N * (4 + 8 + 16) * 2
OUT = N * (4 + 8 + 16) + N

def source():
    lines = ['#include <immintrin.h>', 'extern void smash(unsigned*);',
             'void kernel(unsigned *p,unsigned *o,unsigned seed){']
    for i in range(N):
        base = 56 * i
        lines.append(f'__mmask16 k{i}=_kxor_mask16((unsigned short)(p[{base}]+seed),'
                     f'(unsigned short)(p[{base+3}]>>9));')
        for d,w,t in [('x',4,'__m128i'),('y',8,'__m256i'),('z',16,'__m512i')]:
            lines.append(f'{t} {d}a{i},{d}b{i}; __builtin_memcpy(&{d}a{i},p+{base},{w*4}); '
                         f'__builtin_memcpy(&{d}b{i},p+{base+w},{w*4});')
            expr = {'x':f'_mm_add_epi32(xa{i},xb{i})',
                    'y':f'_mm256_xor_si256(ya{i},yb{i})',
                    'z':f'_mm512_mask_add_epi32(za{i},k{i},za{i},zb{i})'}[d]
            lines.append(f'{t} {d}{i}={expr};')
            base += 2*w
    lines.append('smash(p);')
    for i in range(N):
        j=(i+1)%N
        lines += [f'__m128i xo{i}=_mm_xor_si128(x{i},x{j});',
                  f'__m256i yo{i}=_mm256_sub_epi32(y{j},y{i});',
                  f'__m512i zo{i}=_mm512_maskz_ternarylogic_epi32(k{j},z{i},z{j},z{(i+2)%N},0x96);',
                  f'__builtin_memcpy(o+{28*i},&xo{i},16);',
                  f'__builtin_memcpy(o+{28*i+4},&yo{i},32);',
                  f'__builtin_memcpy(o+{28*i+12},&zo{i},64);',
                  f'o[{28*N+i}]=k{i};']
    return '\n'.join(lines+['}'])

def assembly():
    # AVX512F admits VPXORD and KXORW without requiring AVX512BW.
    lines=['.text','.globl smash','.type smash,@function','smash:']
    lines+= [f'vpxord %zmm{i},%zmm{i},%zmm{i}' for i in range(32)]
    lines+= [f'kxorw %k{i},%k{i},%k{i}' for i in range(8)]
    return '\n'.join(lines+[f'mov ${WORDS*4},%ecx','xor %eax,%eax','rep stosb','ret',
                              '.size smash,.-smash','.section .note.GNU-stack,"",@progbits',''])

HARNESS = r"""
#include <stdio.h>
#include <string.h>
#include <stdint.h>
void kernel(unsigned*,unsigned*,unsigned);
static unsigned r=1;
static unsigned sample(void){r=r*1664525u+1013904223u;return r^(r>>13);}
int main(void){
  unsigned p[448],orig[448],out[234],expect[232],x[8][4],y[8][8],z[8][16],k[8];
  unsigned origcsr,csr,after;
  __asm__ volatile ("stmxcsr %0":"=m"(origcsr));
  for(unsigned t=0;t<512;t++){
    unsigned seed=sample();
    for(unsigned a=0;a<448;a++)p[a]=sample();
    memcpy(orig,p,sizeof(p));memset(out,0xa5,sizeof(out));
    for(unsigned i=0;i<8;i++){
      const unsigned *a=orig+56*i;
      k[i]=((a[0]+seed)^(a[3]>>9))&65535u;
      for(unsigned j=0;j<4;j++)x[i][j]=a[j]+a[4+j];
      for(unsigned j=0;j<8;j++)y[i][j]=a[8+j]^a[16+j];
      for(unsigned j=0;j<16;j++)z[i][j]=a[24+j]+((k[i]>>j)&1?a[40+j]:0);
    }
    for(unsigned i=0;i<8;i++){
      unsigned n=(i+1)&7;
      expect[224+i]=k[i];
      for(unsigned j=0;j<4;j++)expect[28*i+j]=x[i][j]^x[n][j];
      for(unsigned j=0;j<8;j++)expect[28*i+4+j]=y[n][j]-y[i][j];
      for(unsigned j=0;j<16;j++)expect[28*i+12+j]=((k[n]>>j)&1)?(z[i][j]^z[n][j]^z[(i+2)&7][j]):0;
    }
    /* Seed sticky flags too: integer SIMD must not alter any status/control. */
    csr=(origcsr&~0x603fu)|((t&3)<<13)|((t>>2)&63)|0x1f80;
    __asm__ volatile ("ldmxcsr %0"::"m"(csr):"memory");
    kernel(p,out+1,seed);
    __asm__ volatile ("stmxcsr %0":"=m"(after)::"memory");
    if(after!=csr||out[0]!=0xa5a5a5a5||out[233]!=0xa5a5a5a5){return 1;}
    for(unsigned a=0;a<448;a++)if(p[a])return 2;
    for(unsigned a=0;a<232;a++)if(out[a+1]!=expect[a]){
      printf("trial=%u word=%u got=%08x want=%08x\n",t,a,out[a+1],expect[a]);return 3;
    }
  }
  __asm__ volatile ("ldmxcsr %0"::"m"(origcsr):"memory");
  puts("512 trials, 118784 result words, canaries, input destruction and MXCSR exact");
}
"""

def run(*a, cwd):
    return sp.check_output(a,cwd=cwd,text=True)

def main():
    cc=sys.argv[1:]
    if not cc: raise SystemExit(__doc__)
    supported='avx512f' in pathlib.Path('/proc/cpuinfo').read_text()
    with tempfile.TemporaryDirectory() as dd:
        d=pathlib.Path(dd)
        (d/'kernel.c').write_text(source());(d/'smash.S').write_text(assembly())
        (d/'check.c').write_text(HARNESS)
        run('cc','-c','smash.S','-o','smash.o',cwd=d)
        run('cc','-O1','-fno-tree-vectorize','-c','check.c','-o','check.o',cwd=d)
        for compiler in cc:
            for opt in ('-O2','-O3'):
                run(compiler,opt,'-mavx512f','-c','kernel.c','-o','kernel.o',cwd=d)
                asm=run('objdump','-dr','kernel.o',cwd=d)
                for token in ('smash','%zmm','%ymm','%xmm','%k','vpternlogd'):
                    if token not in asm: raise RuntimeError(f'{compiler} {opt}: missing {token}')
                run('cc','kernel.o','check.o','smash.o','-o','check',cwd=d)
                print(compiler,opt, run('./check',cwd=d).strip() if supported else 'assembly checked only',flush=True)
if __name__=='__main__': main()
