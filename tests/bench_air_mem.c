/* Size sweep for the freestanding memory primitives.
 * Usage: bench_air_mem [scalar|air]   (default: both) */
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

static uint64_t run_copy(int air, void *dst, const void *src, size_t n,
                         unsigned reps) {
  uint64_t sink = 0;
  for (unsigned r = 0; r < reps; ++r) {
    void *out = air == 2 ? air_cosmo_memcpy(dst, src, n)
               : air == 1 ? air_memcpy(dst, src, n)
                          : air_scalar_memcpy(dst, src, n);
    sink += (uintptr_t)out;
  }
  return sink;
}

static uint64_t run_set(int air, void *dst, int c, size_t n, unsigned reps) {
  uint64_t sink = 0;
  for (unsigned r = 0; r < reps; ++r) {
    void *out = air ? air_memset(dst, c, n) : air_scalar_memset(dst, c, n);
    sink += (uintptr_t)out;
  }
  return sink;
}

int main(int argc, char **argv) {
  int do_scalar = 1, do_air = 1, cosmo = 0;
  if (argc > 1 && !strcmp(argv[1], "scalar")) do_air = 0;
  if (argc > 1 && !strcmp(argv[1], "air")) do_scalar = 0;
  if (argc > 1 && !strcmp(argv[1], "cosmo")) { do_scalar = 1; do_air = 1; cosmo = 2; }
  static const size_t sizes[] = {0,1,4,7,15,16,17,31,32,33,63,64,128,256,
                                 1024,4096,65536,262144,1048576};
  unsigned char *base, *src;
  if (posix_memalign((void **)&base, 64, (1u << 20) + 128) ||
      posix_memalign((void **)&src, 64, (1u << 20) + 128)) return 2;
  for (size_t i = 0; i < (1u << 20) + 128; ++i) src[i] = (unsigned char)(i * 131u + 7u);
  printf("  size align   scalar GB/s   air GB/s   speedup\n");
  for (unsigned al = 0; al < 2; ++al) {
    unsigned char *dst = base + al;
    const unsigned char *in = src + al;
    for (unsigned k = 0; k < sizeof sizes / sizeof *sizes; ++k) {
      size_t n = sizes[k];
      unsigned reps = n ? (unsigned)((32u << 20) / n) : 1;
      if (reps < 1) reps = 1;
      if (reps > 200000) reps = 200000;
      double ts = 0, ta = 0;
      for (unsigned round = 0; round < 3; ++round) {
        double t0 = now();
        uint64_t s1 = run_copy(0, dst, in, n, reps);
        double t1 = now();
        uint64_t s2 = do_air ? run_copy(cosmo ? 2 : 1, dst, in, n, reps) : 0;
        double t2 = now();
        (void)s1; (void)s2;
        if (!round || t1 - t0 < ts) ts = t1 - t0;
        if (do_air && (!round || t2 - t1 < ta)) ta = t2 - t1;
      }
      if (n && memcmp(dst, in, n)) { fprintf(stderr, "copy mismatch at %zu\n", n); return 1; }
      double gbs_s = n ? (double)n * reps / ts / 1e9 : 0;
      double gbs_a = n ? (double)n * reps / ta / 1e9 : 0;
      printf("%7zu %5s %11.2f %10.2f %8.2fx\n", n, al ? "+1" : "0",
             gbs_s, gbs_a, do_air ? gbs_s / gbs_a : 0.0);
    }
  }
  /* Overlap and set checks. */
  unsigned char ov[512], ref[512];
  for (unsigned i = 0; i < sizeof ov; ++i) ov[i] = ref[i] = (unsigned char)i;
  memmove(ref + 3, ref, 200);
  air_memmove(ov + 3, ov, 200);
  if (memcmp(ov, ref, sizeof ov)) { fprintf(stderr, "memmove forward overlap mismatch\n"); return 1; }
  for (unsigned i = 0; i < sizeof ov; ++i) ov[i] = ref[i] = (unsigned char)i;
  memmove(ref, ref + 5, 200);
  air_memmove(ov, ov + 5, 200);
  if (memcmp(ov, ref, sizeof ov)) { fprintf(stderr, "memmove backward overlap mismatch\n"); return 1; }
  memset(ref, 0x5a, sizeof ref);
  air_memset(ov, 0x5a, sizeof ov);
  if (memcmp(ov, ref, sizeof ov)) { fprintf(stderr, "memset mismatch\n"); return 1; }
  free(base); free(src);
  puts("mem primitives passed");
  return 0;
}
