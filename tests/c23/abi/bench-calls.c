/* Compile twice, once with -DBENCH_HOST, with no LTO. The timing includes
   the complete cross-object call (and any nested callback), not just entry. */
#ifdef BENCH_HOST
#define _POSIX_C_SOURCE 200809L
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
typedef long (*cb9)(long,long,long,long,long,long,long,long,long);
extern long stack_sum(long,long,long,long,long,long,long,long,long);
extern long indirect_sum(cb9,long,long,long,long,long,long,long,long,long);
extern long var_sum(long,long,long,long,long,long,long,long,long,...);
static uint64_t stamp(void) {
  struct timespec t;
  if (clock_gettime(CLOCK_MONOTONIC, &t)) abort();
  return (uint64_t)t.tv_sec*1000000000+t.tv_nsec;
}
int main(void) {
  enum { n=250000 };
  for(int mode=0;mode<3;++mode) {
    uint64_t digest=0, start=stamp();
    for(long i=0;i<n;++i) {
      if(mode==0) digest+=stack_sum(i,2,3,4,5,6,7,8,9);
      if(mode==1) digest+=indirect_sum(stack_sum,i,2,3,4,5,6,7,8,9);
      if(mode==2) digest+=var_sum(i,2,3,4,5,6,7,8,9,10L,11L);
    }
    uint64_t dt=stamp()-start, t=(uint64_t)n*(n-1)/2;
    uint64_t want=mode==0?t+284ULL*n:mode==1?9*t+156ULL*n:t+505ULL*n;
    if(digest!=want) return 1;
    printf("%d %.3f %" PRIu64 "\n",mode,(double)dt/n,digest);
  }
  return 0;
}
#else
#include <stdarg.h>
typedef long (*cb9)(long,long,long,long,long,long,long,long,long);
long stack_sum(long a,long b,long c,long d,long e,long f,long g,long h,long i) {
  return a+2*b+3*c+4*d+5*e+6*f+7*g+8*h+9*i;
}
long indirect_sum(cb9 f,long a,long b,long c,long d,long e,long g,long h,long i,long j) {
  return f(j,i,h,g,e,d,c,b,a);
}
long var_sum(long a,long b,long c,long d,long e,long f,long g,long h,long i,...) {
  va_list ap; va_start(ap,i);
  long x=va_arg(ap,long), y=va_arg(ap,long);
  va_end(ap);
  return a+2*b+3*c+4*d+5*e+6*f+7*g+8*h+9*i+10*x+11*y;
}
#endif
