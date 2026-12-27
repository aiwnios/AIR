#!/usr/bin/env python3
"""Verify masked/non-temporal stores, nonfaulting hints, and both AVX zero instructions."""
from pathlib import Path
import argparse,subprocess as sp,tempfile
subject=r'''
#include <immintrin.h>
static int eval;
static char *addr(char *p){++eval;return p;}
int transfer(unsigned char*p,const unsigned char*a,const unsigned char*m,int mode) {
  __m64 v,k;__builtin_memcpy(&v,a,8);__builtin_memcpy(&k,m,8);eval=0;
  if(mode)_mm_stream_pi((__m64*)addr((char*)p),v);
  else _mm_maskmove_si64(v,k,addr((char*)p));
  _mm_sfence();_mm_empty();return eval;
}
/* A native x86-64 SSE2 implementation need not enter MMX mode. An
 * intervening EMMS would destroy caller x87 state just as surely as MMX. */
unsigned x87_tags(unsigned char *dst,int mode){
  _Alignas(16) unsigned char save[512];__m64 a,k;
  unsigned long long v=0x1103557799bbddeeULL,m=~0ULL;
  __builtin_memcpy(&a,&v,8);__builtin_memcpy(&k,&m,8);
  __asm__ volatile ("fninit; fld1" ::: "memory");
  if(mode)_mm_stream_pi((__m64*)dst,a);else _mm_maskmove_si64(a,k,(char*)dst);
  __asm__ volatile ("sfence; fxsave %0; fninit" : "=m"(save) :: "memory");
  return save[4];
}
void hint(char*p) {
 _mm_prefetch(p,_MM_HINT_NTA);_mm_prefetch(p,_MM_HINT_T0);
 _mm_prefetch(p,_MM_HINT_T1);_mm_prefetch(p,_MM_HINT_T2);
 _mm_prefetch(p,_MM_HINT_ET0);_mm_prefetch(p,_MM_HINT_ET1);
}
#define INIT __asm__ volatile ("vpcmpeqd %%ymm0,%%ymm0,%%ymm0; vmovdqa %%ymm0,%%ymm15" ::: "xmm0","xmm15")
#define READ __asm__ volatile ("vmovdqu %%ymm0,(%0); vmovdqu %%ymm15,32(%0)"::"r"(out):"memory")
void cleared(unsigned char*out,int upper){if(upper){INIT;_mm256_zeroupper();READ;}else{INIT;_mm256_zeroall();READ;}}
'''
harness=r'''
#include <sys/mman.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
unsigned x87_tags(unsigned char*,int);
int transfer(unsigned char*,const unsigned char*,const unsigned char*,int);void hint(char*);void cleared(unsigned char*,int);
int main(void){int p=sysconf(_SC_PAGESIZE);unsigned char *v=mmap(0,p*3,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);if(v==MAP_FAILED||mprotect(v+p,p,PROT_READ|PROT_WRITE))return 2;
 unsigned char a[8],m[8],ref[64],r[64];for(int i=0;i<8;i++)a[i]=2*i+1;
 for(int k=0;k<256;k++)for(int off=0;off<=16;off++){unsigned char *b=v+2*p-64;memset(b,94,64);memset(ref,94,64);
   for(int i=0;i<8;i++){m[i]=k&(1<<i)?0xd2:0x7f;if(m[i]&128)ref[40+off+i]=a[i];}
   if(transfer(b+40+off,a,m,0)!=1||memcmp(ref,b,64))return 3;}
 if(transfer(v+p,a,m,1)!=1||memcmp(v+p,a,8))return 4;
 unsigned st0=x87_tags(v+p,0),st1=x87_tags(v+p,1);
 printf("x87 tags after masked/stream %02x/%02x\n",st0,st1);
#ifdef CHECK_X87
 if(st0!=0x80||st1!=0x80)return 8;
#endif
 hint((char*)v);for(int upper=0;upper<=1;upper++){cleared(r,upper);for(int i=0;i<64;i++)if(r[i]!=(upper&&(i%32)<16?255:0)){printf("wrong zero mode=%d byte=%d value=%d\n",upper,i,r[i]);return 6;}}
 puts("4352 masked store cases, NT-store and protected-address hints; all 128 register bytes correct");}
'''
def main():
 p=argparse.ArgumentParser();p.add_argument('--cc',required=True);p.add_argument('--include');p.add_argument('--check-x87',action='store_true');a=p.parse_args()
 with tempfile.TemporaryDirectory() as d:
  d=Path(d);(d/'f.c').write_text(subject);(d/'h.c').write_text(harness)
  sp.run([a.cc,*(['-I'+a.include] if a.include else []),'-O2','-mavx2','-c',d/'f.c','-o',d/'f.o'],check=True)
  sp.run(['gcc',*(['-DCHECK_X87'] if a.check_x87 else []),d/'h.c',d/'f.o','-o',d/'a'],check=True);sp.run([d/'a'],check=True)
if __name__=='__main__':main()
