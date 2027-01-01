/* Streaming-copy eligibility and exact finite-range/snapshot semantics. */
#define _GNU_SOURCE
#include "../runtime/mem/mem_impl.h"
#include "air/cpu.h"
#include "air/mem_policy.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
static void initialize(unsigned char *p, size_t n) {
  uint32_t x = 0x7d926a53;
  for (size_t i = 0; i < n; ++i) {
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    p[i] = (unsigned char)x;
  }
}
static size_t page;
static unsigned char *guarded(size_t n) {
  unsigned char *p = mmap(0, n + 2 * page, PROT_NONE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(p != MAP_FAILED);
  CHECK(mprotect(p + page, n, PROT_READ | PROT_WRITE) == 0);
  return p + page;
}
int main(void) {
  if (!air_cosmo_available()) return 0;
  page = (size_t)sysconf(_SC_PAGESIZE);
  CHECK(page >= 1024);
  unsigned char *a = guarded(page), *b = guarded(page);
  initialize(a, page);
  unsigned char *src = a, *dst = b;
  size_t cases = 0;
  for (unsigned order = 0; order < 2; ++order) {
    CHECK(mprotect(src, page, PROT_READ) == 0);
    for (size_t n = 0; n <= 1024; ++n) {
      for (unsigned al = 0; al < 17; ++al) {
        size_t so = al == 16 ? page - n : al;
        size_t doff = al == 16 ? 0 : page - n - al;
        memset(dst, 0xa5, page);
        int hit = air_cosmo_try_nt_move(dst + doff, src + so, n, 128);
        CHECK(hit == (n >= 128));
        if (hit) CHECK(memcmp(dst + doff, src + so, n) == 0);
        for (size_t i = 0; i < page; ++i)
          if (!hit || i < doff || i >= doff + n) CHECK(dst[i] == 0xa5);
        ++cases;
        /* The opt-in dispatcher handles admission and fallback, without
         * changing the default memmove ABI. */
        memset(dst, 0xa5, page);
        AirMemTransferPolicy policy = { .non_temporal_min = 128 };
        CHECK(air_memmove_with_policy(dst + doff, src + so, n, policy) == dst + doff);
        CHECK(!memcmp(dst + doff, src + so, n));
        for (size_t i = 0; i < page; ++i)
          if (i < doff || i >= doff + n) CHECK(dst[i] == 0xa5);
        ++cases;
      }
    }
    CHECK(mprotect(src, page, PROT_READ | PROT_WRITE) == 0);
    src = b; dst = a; initialize(src, page);
  }
  unsigned char *ref = malloc(page);
  CHECK(ref);
  for (size_t n = 128; n <= 1024; n += 7) {
    for (size_t off = 0; off < 256; ++off) {
      if (off >= n) break;
      for (unsigned reverse = 0; reverse < 2; ++reverse) {
        initialize(a, page); memcpy(ref, a, page);
        size_t d = reverse ? off : 0, s = reverse ? 0 : off;
        CHECK(!air_cosmo_try_nt_move(a + d, a + s, n, 128));
        CHECK(memcmp(a, ref, page) == 0);
        memmove(ref + d, ref + s, n);
        CHECK(air_cosmo_memmove(a + d, a + s, n) == a + d);
        CHECK(memcmp(a, ref, page) == 0);
        ++cases;
        initialize(a, page);
        AirMemTransferPolicy policy = { .non_temporal_min = 128 };
        CHECK(air_memmove_with_policy(a + d, a + s, n, policy) == a + d);
        CHECK(memcmp(a, ref, page) == 0);
        ++cases;
      }
    }
  }
  free(ref);
  CHECK(!air_cosmo_try_nt_move(a, b, 1024, 0));
  CHECK(!air_cosmo_try_nt_move(a, b, 1024, 1025));
  CHECK(munmap(a - page, 3 * page) == 0);
  CHECK(munmap(b - page, 3 * page) == 0);
  size_t l3 = air_cpu_l3_bytes();
  size_t threshold = l3 / 2;
  /* Avoid unsupported or exceptionally large resource use on other hosts. */
  if (threshold >= page && threshold <= (64u << 20)) {
    size_t cap = (threshold + page * 2 - 1) / page * page;
    a = guarded(cap); b = guarded(cap);
    initialize(a, cap);
    CHECK(mprotect(a, cap, PROT_READ) == 0);
    for (int delta = -1; delta <= 1; ++delta) {
      size_t n = threshold + delta;
      size_t off = cap - n;
      memset(b, 0xa5, cap);
      int hit = air_cosmo_try_nt_move(b + off, a + off, n, threshold);
      CHECK(hit == (delta >= 0));
      if (hit) CHECK(!memcmp(b + off, a + off, n));
      for (size_t i = 0; i < (hit ? off : cap); ++i) CHECK(b[i] == 0xa5);
      ++cases;
      memset(b, 0xa5, cap);
      AirMemTransferPolicy policy = { .non_temporal_min = threshold };
      CHECK(air_memmove_with_policy(b + off, a + off, n, policy) == b + off);
      CHECK(!memcmp(b + off, a + off, n));
      for (size_t i = 0; i < off; ++i) CHECK(b[i] == 0xa5);
      ++cases;
    }
    CHECK(munmap(a - page, cap + 2 * page) == 0);
    CHECK(munmap(b - page, cap + 2 * page) == 0);
  }
  printf("%zu streaming/snapshot checks; current L3 %zu bytes\n", cases, l3);
  return 0;
}
