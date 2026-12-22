/* Benchmark for reflection registry lookups and codec work.
 *
 * Registers n functions with distinct code addresses and moderately long
 * names, then times q address lookups (hits and misses) and one
 * encode/decode round trip. The address index makes lookups independent of
 * n; encoding trusts the cached name hash.
 *
 *   bench_air_reflect [n] [q]
 *
 * 20000 funcs, 20000 queries: address lookup hits 0.13 s -> 0.0003 s and
 * misses 0.27 s -> 0.0003 s with the O(1) index; encode 1.22 ms -> 0.60 ms
 * after trusting cached name hashes; decode 2.5 ms -> 3.4 ms because the
 * address index is built once when a registry is decoded. */
#include "air/reflect.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static double now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

int main(int argc, char **argv) {
  unsigned n = argc > 1 ? (unsigned)atoi(argv[1]) : 20000;
  unsigned q = argc > 2 ? (unsigned)atoi(argv[2]) : 20000;
  AirReflectRegistry reg;
  air_reflect_init(&reg);
  char name[64];
  for (unsigned i = 0; i < n; ++i) {
    snprintf(name, sizeof name, "function_with_a_long_name_%u", i);
    if (!air_reflect_add_func(&reg, name, 0, NULL, 0, 0x400000u + (uint64_t)i * 16u,
                              AIR_REFLECT_ABI_KIND_SYSV_AMD64, 0))
      return 1;
  }

  volatile uint64_t sink = 0;
  double t0 = now();
  for (unsigned k = 0; k < q; ++k) {
    uint64_t addr = 0x400000u + (uint64_t)((k * 2654435761u) % n) * 16u;
    const AirReflectFunc *f = air_reflect_find_func_by_addr(&reg, addr);
    sink += f ? f->addr : 0;
  }
  double t1 = now();
  for (unsigned k = 0; k < q; ++k) {
    const AirReflectFunc *f = air_reflect_find_func_by_addr(&reg, 0x800000u + (uint64_t)k * 16u);
    sink += f ? 1 : 0;
  }
  double t2 = now();

  uint8_t *buf = NULL;
  size_t len = 0;
  double t3 = now();
  if (!air_reflect_encode_section(&reg, &buf, &len)) return 1;
  double t4 = now();
  AirReflectRegistry back;
  int ok = air_reflect_decode_section(&back, buf, len);
  double t5 = now();
  printf("n=%u q=%u: hit %.4f s, miss %.4f s, encode %.6f s (%zu B), decode %.6f s%s (sink=%llu)\n",
         n, q, t1 - t0, t2 - t1, t4 - t3, len, t5 - t4, ok ? "" : " FAILED",
         (unsigned long long)sink);
  if (ok) air_reflect_free(&back);
  free(buf);
  air_reflect_free(&reg);
  return ok ? 0 : 1;
}
