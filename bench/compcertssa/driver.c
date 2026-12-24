#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define N 65536u
#define DEFAULT_REPS 4096u
#define DECL(P)                                                                                    \
  void P##map_add(unsigned *, const unsigned *, const unsigned *, unsigned long);                  \
  void P##map_mix(unsigned *, const unsigned *, const unsigned *, unsigned long);                  \
  unsigned P##reduce_sum(const unsigned *, unsigned long);                                         \
  unsigned P##reduce_dot(const unsigned *, const unsigned *, unsigned long);                       \
  unsigned P##byte_count(const unsigned char *, unsigned long, int);                               \
  unsigned P##recur(const unsigned *, unsigned long);                                              \
  unsigned P##branch_fold(const unsigned *, unsigned long);
DECL()
DECL(oracle_)
static unsigned a[N + 16], b[N + 16], out[N + 16], ref[N + 16];
static unsigned char narrow[N + 16];
static unsigned rng = 12345;
static unsigned next(void) {
  rng ^= rng << 13;
  rng ^= rng >> 17;
  rng ^= rng << 5;
  return rng;
}
static void init(void) {
  for (unsigned i = 0; i < N + 16; ++i) {
    a[i] = next();
    unsigned x = next();
    b[i] = x ^ (next() >> 11);
    narrow[i] = (unsigned char)(next() >> 16);
  }
}
static const unsigned lengths[] = {0,  1,  2,  3,  7,  8,   15,   16,   17,
                                   31, 32, 63, 64, 65, 257, 1023, 4096, N};
static const int keys[] = {-1, 0, 1, 7, 127, 128, 255, 256, 257, 2147483647};
static int checks(void) {
  unsigned count = 0;
  for (unsigned off = 0; off < 8; off++)
    for (unsigned j = 0; j < sizeof(lengths) / sizeof(lengths[0]); j++) {
      unsigned n = lengths[j];
      memset(out, 0xa5, sizeof(out));
      memset(ref, 0xa5, sizeof(ref));
      map_add(out + off, a + off, b + off, n);
      oracle_map_add(ref + off, a + off, b + off, n);
      if (memcmp(out, ref, sizeof(out)))
        return 1;
      count++;
      map_mix(out + off, a + off, b + off, n);
      oracle_map_mix(ref + off, a + off, b + off, n);
      if (memcmp(out, ref, sizeof(out)))
        return 2;
      count++;
      if (reduce_sum(a + off, n) != oracle_reduce_sum(a + off, n))
        return 3;
      count++;
      if (reduce_dot(a + off, b + off, n) != oracle_reduce_dot(a + off, b + off, n))
        return 4;
      count++;
      for (unsigned k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
        if (byte_count(narrow + off, n, keys[k]) != oracle_byte_count(narrow + off, n, keys[k]))
          return 5;
        count++;
      }
      if (recur(a + off, n) != oracle_recur(a + off, n))
        return 6;
      count++;
      if (branch_fold(a + off, n) != oracle_branch_fold(a + off, n))
        return 7;
      count++;
    }
  printf("%u correct oracle comparisons\n", count);
  return 0;
}
static double seconds(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}
static int timing(unsigned k, unsigned reps) {
  unsigned sum = 0;
  double t = seconds();
  for (unsigned r = 0; r < reps; ++r)
    switch (k) {
    case 0:
      map_add(out, a, b, N);
      sum += out[r % N];
      break;
    case 1:
      map_mix(out, a, b, N);
      sum += out[r % N];
      break;
    case 2:
      sum += reduce_sum(a, N);
      break;
    case 3:
      sum += reduce_dot(a, b, N);
      break;
    case 4:
      sum += byte_count(narrow, N, (int)(r % 256));
      break;
    case 5:
      sum += recur(a, N);
      break;
    case 6:
      sum += branch_fold(a, N);
      break;
    default:
      return 20;
    }
  double elapsed = seconds() - t;
  printf("kernel=%u elapsed=%.9f checksum=%u\n", k, elapsed, sum);
  return 0;
}
int main(int argc, char **argv) {
  if (sizeof(unsigned) != 4 || sizeof(unsigned long) != 8) {
    fputs("This benchmark requires an LP64 target with 32-bit unsigned int.\n", stderr);
    return 2;
  }
  init();
  if (argc == 1)
    return checks();
  if (argc > 3)
    return 2;
  char *end;
  unsigned long kernel = strtoul(argv[1], &end, 10);
  if (!argv[1][0] || *end || kernel > 6)
    return 2;
  unsigned long reps = DEFAULT_REPS;
  if (argc == 3) {
    reps = strtoul(argv[2], &end, 10);
    if (!argv[2][0] || *end || !reps || reps > 1000000)
      return 2;
  }
  return timing((unsigned)kernel, (unsigned)reps);
}
