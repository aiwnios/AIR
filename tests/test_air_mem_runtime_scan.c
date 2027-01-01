/* The runtime entry points (not the generated AIR_MEMCHR instruction). */
#include "air/cpu.h"
#include "../runtime/mem/mem_impl.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

static void check(int ok) { if (!ok) abort(); }

typedef void *(*Scan)(const void *, int, size_t);

static unsigned cases(Scan scan, unsigned char *end) {
  unsigned count=0;
  check(!scan(end, 0, 0));
  for (size_t span=1; span<=128; ++span) {
    unsigned char *p=end-span;
    for (size_t i=0; i<span; ++i) p[i]=0x71;
    check(!scan(p, 0x155, span)); count++;
    for (size_t hit=0; hit<span; ++hit) {
      p[hit]=0x55;
      if (hit+1<span) p[hit+1]=0x55;
      check(scan(p, 0x155, span)==p+hit); count++;
      /* n may exceed the readable prefix if the search ends before it. */
      check(scan(p, 0x155, 2*4096)==p+hit); count++;
      check(scan(p, 0x155, hit)==NULL); count++;
      p[hit]=0x71;
      if (hit+1<span) p[hit+1]=0x71;
    }
  }
  return count;
}

int main(void) {
  size_t page=(size_t)sysconf(_SC_PAGESIZE);
  check(page>=128);
  unsigned char *p=mmap(NULL, 2*page, PROT_READ|PROT_WRITE,
                         MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
  check(p!=MAP_FAILED);
  check(mprotect(p+page,page,PROT_NONE)==0);
  unsigned features=air_cpu_features(), count=0;
  count+=cases(air_scalar_memchr,p+page);
  air_cpu_features_override(0);
  count+=cases(air_memchr,p+page);
  if ((features&AIR_CPU_SSE2) && air_mem_sse2_available()) {
    count+=cases(air_memchr_sse2,p+page);
    air_cpu_features_override(AIR_CPU_SSE2);
    count+=cases(air_memchr,p+page);
  }
  if ((features&AIR_CPU_AVX2) && air_mem_avx2_available()) {
    count+=cases(air_memchr_avx2,p+page);
    air_cpu_features_override(features);
    count+=cases(air_memchr,p+page);
  }
  air_cpu_features_reset();
  check(munmap(p,2*page)==0);
  printf("runtime memchr: %u bounded and early-hit cases\n",count);
  return 0;
}
