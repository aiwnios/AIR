/* Compare/scan size sweep: air dispatcher vs the scalar musl baseline. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../runtime/mem/mem_impl.h"

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
  return t.tv_sec + 1e-9 * t.tv_nsec;
}

int main(void) {
  static const size_t sizes[] = {0,1,4,16,17,32,33,64,128,256,1024,4096,
                                 65536,262144,1048576};
  unsigned char *a, *b, *m;
  if (posix_memalign((void **)&a, 64, (1u << 20) + 128) ||
      posix_memalign((void **)&b, 64, (1u << 20) + 128) ||
      posix_memalign((void **)&m, 64, (1u << 20) + 128)) return 2;
  for (size_t i = 0; i < (1u << 20) + 128; ++i) {
    a[i] = b[i] = (unsigned char)(i * 17u + 3u);
    m[i] = 0xaa; /* 0x55 is never present */
  }
  printf("  size align  memcmp s/a GB/s   memchr s/a GB/s   strlen s/a GB/s\n");
  for (unsigned al = 0; al < 2; ++al) {
    unsigned char *x = a + al, *y = b + al;
    for (unsigned k = 0; k < sizeof sizes / sizeof *sizes; ++k) {
      size_t n = sizes[k];
      unsigned reps = n ? (unsigned)((32u << 20) / n) : 1;
      if (reps < 1) reps = 1;
      if (reps > 200000) reps = 200000;
      double cmp_s = 1e30, cmp_a = 1e30, ch_s = 1e30, ch_a = 1e30, ln_s = 1e30, ln_a = 1e30;
      for (unsigned round = 0; round < 3; ++round) {
        double t0, t1;
        t0 = now(); for (unsigned r = 0; r < reps; ++r) if (air_scalar_memcmp(x, y, n)) return 1; t1 = now();
        if (t1 - t0 < cmp_s) cmp_s = t1 - t0;
        t0 = now(); for (unsigned r = 0; r < reps; ++r) if (air_memcmp(x, y, n)) return 1; t1 = now();
        if (t1 - t0 < cmp_a) cmp_a = t1 - t0;
        t0 = now(); for (unsigned r = 0; r < reps; ++r) if (air_scalar_memchr(m + al, 0x55, n)) return 1; t1 = now();
        if (t1 - t0 < ch_s) ch_s = t1 - t0;
        t0 = now(); for (unsigned r = 0; r < reps; ++r) if (air_memchr(m + al, 0x55, n)) return 1; t1 = now();
        if (t1 - t0 < ch_a) ch_a = t1 - t0;
        /* strlen on a non-NUL prefix of length n (one extra byte is NUL). */
        unsigned char *str = m + al;
        char saved = (char)str[n]; str[n] = 0;
        t0 = now(); for (unsigned r = 0; r < reps; ++r) if (air_scalar_strlen((char *)str) != n) return 1; t1 = now();
        if (t1 - t0 < ln_s) ln_s = t1 - t0;
        t0 = now(); for (unsigned r = 0; r < reps; ++r) if (air_strlen((char *)str) != n) return 1; t1 = now();
        if (t1 - t0 < ln_a) ln_a = t1 - t0;
        str[n] = saved;
      }
      double bytes = (double)n * reps;
      printf("%7zu %5s %8.2f/%-8.2f %8.2f/%-8.2f %8.2f/%-8.2f\n", n,
             al ? "+1" : "0", bytes / cmp_s / 1e9, bytes / cmp_a / 1e9,
             bytes / ch_s / 1e9, bytes / ch_a / 1e9,
             bytes / ln_s / 1e9, bytes / ln_a / 1e9);
    }
  }
  free(a); free(b); free(m);
  puts("scan primitives passed");
  return 0;
}
