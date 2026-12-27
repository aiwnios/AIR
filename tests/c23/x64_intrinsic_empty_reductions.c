/* Compile the same file separately with AIRcc, GCC and Clang at -O2 -mavx512f.
 * Zero is supplied through volatile storage: don't fold away the reduction.
 * sNaN payloads in all inactive lanes must neither affect results nor raise IE. */
#include <immintrin.h>
extern int printf(const char *,...);
static volatile unsigned short zero;
int main(void) {
  unsigned u[16],f[2],mx; unsigned long long v[8],d[2];
  __m512 x; __m512d y; float f0,f1; double d0,d1;
  for(unsigned i=0;i<16;++i) u[i]=0x7f800001u+i;
  for(unsigned i=0;i<8;++i) v[i]=0x7ff0000000000001ull+i;
  __builtin_memcpy(&x,u,64); __builtin_memcpy(&y,v,64);
  unsigned mask=zero;
  f0=_mm512_mask_reduce_min_ps(mask,x);f1=_mm512_mask_reduce_max_ps(mask,x);
  d0=_mm512_mask_reduce_min_pd(mask,y);d1=_mm512_mask_reduce_max_pd(mask,y);
  __builtin_memcpy(&f[0],&f0,4);__builtin_memcpy(&f[1],&f1,4);
  __builtin_memcpy(&d[0],&d0,8);__builtin_memcpy(&d[1],&d1,8);
  __asm__ volatile ("stmxcsr %0":"=m"(mx));
  printf("min_ps=%08x max_ps=%08x min_pd=%016llx max_pd=%016llx flags=%02x\n",f[0],f[1],d[0],d[1],mx&63u);
  return !(f[0]==0x7f800000u&&f[1]==0xff800000u&&d[0]==0x7ff0000000000000ull&&d[1]==0xfff0000000000000ull&&(mx&63u)==0);
}
