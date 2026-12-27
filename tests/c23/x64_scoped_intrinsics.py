#!/usr/bin/env python3
"""Check feature permissions at the call site, independently of including immintrin.h."""
import pathlib, subprocess as sp, sys, tempfile
SOURCE = r'''
#include <immintrin.h>
#ifdef __AVX__
#error leaked AVX from intrinsic headers
#endif
__attribute__((target("avx2"))) void alu(int *p) {
 __m256i a,b;__builtin_memcpy(&a,p,32); __builtin_memcpy(&b,p+8,32);
 __m256i c=_mm256_add_epi32(a,b);__builtin_memcpy(p,&c,32);
}
__attribute__((target("avx512f,avx512bw"))) void wide(unsigned char*p){
 __m512i a,b; __builtin_memcpy(&a,p,64); __builtin_memcpy(&b,p+64,64);
 __m512i c=_mm512_maskz_add_epi8(0x5555555555555555ull,a,b);
 __builtin_memcpy(p,&c,64);
}
#pragma GCC push_options
#pragma GCC target("avx512f,avx512vl")
#if !defined(__AVX512VL__) || !defined(__AVX2__)
#error missing implied macro in pragma
#endif
void tern(int *p){__m128i a,b;__builtin_memcpy(&a,p,16);__builtin_memcpy(&b,p+4,16);
  __m128i c=_mm_ternarylogic_epi32(a,b,a,0x96);__builtin_memcpy(p,&c,16);}
#pragma GCC pop_options
#ifdef __AVX2__
#error pragma leaked AVX2
#endif
int baseline(int q){return q+7;}

'''
HOST = r'''
extern void alu(int *),wide(unsigned char *),tern(int *);
extern int baseline(int);
int main(void){
 int a[8],b[16];unsigned char c[128];
 if(baseline(5)!=12)return 1;
 if(__builtin_cpu_supports("avx2")){
   for(int i=0;i<16;++i)b[i]=3*i+5;
   alu(b);for(int i=0;i<8;i++)if(b[i]!=6*i+34)return 2;
 }
 if(__builtin_cpu_supports("avx512f")&&__builtin_cpu_supports("avx512bw")){
   for(int i=0;i<128;++i)c[i]=i;
   wide(c);for(int i=0;i<64;i++)if(c[i]!=(i%2?0:(2*i+64)&255))return 3;
 }
 if(__builtin_cpu_supports("avx512f")&&__builtin_cpu_supports("avx512vl")){
   for(int i=0;i<8;++i)a[i]=3*i+5;
   tern(a);for(int i=0;i<4;i++)if(a[i]!=a[i+4])return 4;
 }
 return 0;
}
'''
def main():
 air,host=sys.argv[1:]
 with tempfile.TemporaryDirectory() as td:
  w=pathlib.Path(td)
  def compile(src,flags=(),ok=True):
   (w/'unit.c').write_text(src)
   r=sp.run([air,'-O2','-Wall','-Werror',*flags,'-c',str(w/'unit.c'),'-o',str(w/'unit.o')],input=src,text=True,capture_output=True)
   if ok and r.returncode:raise AssertionError(r.stderr)
   if not ok and (not r.returncode or not any(k in r.stderr for k in ('target','wide vector ABI','AVX'))):raise AssertionError(r.stderr)
  compile(SOURCE)
  (w/'host.c').write_text(HOST)
  sp.run([host,'-O2',str(w/'host.c'),str(w/'unit.o'),'-o',str(w/'exe')],check=True)
  sp.run([str(w/'exe')],check=True)
  asm=sp.check_output(['objdump','-dr',str(w/'unit.o')],text=True)
  for token in ('vpaddd','vpaddb','vpternlog','%ymm','%zmm'):assert token in asm,(token,asm)
  hd='#include <immintrin.h>\n'
  alu='void f(int*p){__m256i a;__builtin_memcpy(&a,p,32);a=_mm256_add_epi32(a,a);__builtin_memcpy(p,&a,32);}'
  perm='void f(float*p){__m256 a;__builtin_memcpy(&a,p,32);a=_mm256_permute2f128_ps(a,a,0);__builtin_memcpy(p,&a,32);}'
  wide='void f(unsigned char*p){__m512i a;__builtin_memcpy(&a,p,64);a=_mm512_maskz_add_epi8(1,a,a);__builtin_memcpy(p,&a,64);}'
  compile(hd+alu,ok=False);compile(hd+perm,ok=False)
  compile(hd+wide,['-mavx512f'],ok=False)
  compile(hd+'__attribute__((target("no-avx512bw"))) '+wide,['-mavx512bw'],ok=False)
  compile(hd+'__attribute__((target("no-avx512f"))) '+alu,['-mavx512f'])
  compile(hd+'__m256 f(__m256 a){return a;}',ok=False)
  compile(hd+'extern __attribute__((target("avx"))) void h(__m256);void f(float*p){__m256 a;__builtin_memcpy(&a,p,32);h(a);}',ok=False)
  compile(hd+'__attribute__((target("avx"))) __m256 f(__m256 a){return a;}')
 print('scoped baseline, AVX2, AVX512BW/VL run on supported hardware; 8 additional feature and ABI boundaries checked')
if __name__=='__main__':main()
