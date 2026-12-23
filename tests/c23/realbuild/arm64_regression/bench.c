/* Deterministic workload driver for the AArch64 compiler corpus.
 * Each corpus compiles this file with exactly one -DB_* selector. stdout is
 * the comparison surface, so only fixed-width integers and hex are printed. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { \
  if (!(x)) { fprintf(stderr, "failed at %d: %s\n", __LINE__, #x); exit(2); } \
} while (0)

static void fill(unsigned char *p, size_t n) {
  uint32_t s = 1001;
  for (size_t i = 0; i < n; ++i) {
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    p[i] = (unsigned char)(s >> 24);
  }
}

static int loops(int argc, char **argv) {
  int n = argc > 1 ? atoi(argv[1]) : 4;
  CHECK(n > 0);
  return n;
}

#if defined(B_ZLIB)
#include "zlib.h"
int main(int argc, char **argv) {
  const int n = 1 << 20, cap = n + 100000;
  unsigned char *s = malloc(n), *c = malloc(cap), *d = malloc(n);
  CHECK(s && c && d);
  fill(s, n);
  uint64_t h = 0;
  unsigned long z = 0;
  for (int i = 0; i < loops(argc, argv); ++i) {
    unsigned long dlen = n;
    z = cap;
    CHECK(compress2(c, &z, s, n, 6) == 0);
    CHECK(uncompress(d, &dlen, c, z) == 0 && dlen == n && memcmp(d, s, n) == 0);
    for (unsigned long j = 0; j < z; ++j) h = (h ^ c[j]) * 1099511628211ULL;
  }
  printf("%lu %016llx\n", z, (unsigned long long)h);
  return 0;
}
#elif defined(B_JSON)
#include "cJSON.h"
int main(int argc, char **argv) {
  size_t cap = 4 << 20;
  char *s = malloc(cap);
  CHECK(s);
  int z = sprintf(s, "[");
  for (int i = 0; i < 32000; ++i)
    z += sprintf(s + z, "%s{\"id\":%d,\"name\":\"sample-%d\",\"v\":[1,%d,3],\"ok\":true}",
                 i ? "," : "", i, i % 19, i % 31);
  sprintf(s + z, "]");
  long long sum = 0;
  for (int j = 0; j < loops(argc, argv); ++j) {
    cJSON *v = cJSON_Parse(s);
    CHECK(v);
    cJSON *row;
    cJSON_ArrayForEach(row, v) {
      cJSON *id = cJSON_GetObjectItemCaseSensitive(row, "id");
      CHECK(id);
      sum += id->valueint;
    }
    cJSON_Delete(v);
  }
  printf("%lld\n", sum);
  return 0;
}
#elif defined(B_XXHASH)
#include "xxhash.h"
int main(int argc, char **argv) {
  size_t n = 4u << 20;
  unsigned char *s = malloc(n);
  CHECK(s);
  fill(s, n);
  uint64_t a = 0;
  for (int i = 0; i < loops(argc, argv) * 8; ++i)
    a ^= XXH3_64bits_withSeed(s + i % 53, n - 53, a + i);
  printf("%016llx\n", (unsigned long long)a);
  return 0;
}
#else
#error "select one corpus driver with -DB_ZLIB, -DB_JSON or -DB_XXHASH"
#endif
