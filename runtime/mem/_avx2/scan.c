/* AVX2 compare/scan paths. Original AIR implementation; musl/glibc read as
 * behavioural references only. */
#include "../mem_impl.h"

#if defined(__x86_64__) && defined(__SSE2__) && \
    (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define AIR_AVX2 __attribute__((target("avx2")))
#define AIR_VZERO() __asm__ __volatile__("vzeroupper" ::: "ymm0", "ymm1", "memory")

AIR_AVX2 size_t air_strlen_avx2(const char *s) {
  const char *p = s;
  while ((uintptr_t)p & 31) {
    if (!*p) return (size_t)(p - s);
    p++;
  }
  __m256i zero = _mm256_setzero_si256();
  for (;; p += 32) {
    __m256i x = _mm256_load_si256((const __m256i *)p);
    unsigned m = (unsigned)_mm256_movemask_epi8(_mm256_cmpeq_epi8(x, zero));
    if (m) {
      size_t r = (size_t)(p - s) + (unsigned)__builtin_ctz(m);
      AIR_VZERO();
      return r;
    }
  }
}

AIR_AVX2 void *air_memchr_avx2(const void *src, int c, size_t n) {
  const unsigned char *s = (const unsigned char *)src;
  /* Match the SSE2 path: the unaligned prefix is read in order,
   * and the remaining aligned loads cannot cross a page boundary. */
  while (n && ((uintptr_t)s & 31)) {
    if (*s == (unsigned char)c) { AIR_VZERO(); return (void *)s; }
    s++; n--;
  }
  __m256i needle = _mm256_set1_epi8((char)c);
  while (n >= 32) {
    __m256i x = _mm256_load_si256((const __m256i *)s);
    unsigned m = (unsigned)_mm256_movemask_epi8(_mm256_cmpeq_epi8(x, needle));
    if (m) {
      void *r = (void *)(s + __builtin_ctz(m));
      AIR_VZERO();
      return r;
    }
    s += 32; n -= 32;
  }
  while (n--) {
    if (*s == (unsigned char)c) { AIR_VZERO(); return (void *)s; }
    s++;
  }
  AIR_VZERO();
  return 0;
}

AIR_AVX2 int air_memcmp_avx2(const void *pa, const void *pb, size_t n) {
  const unsigned char *a = (const unsigned char *)pa;
  const unsigned char *b = (const unsigned char *)pb;
  while (n >= 32) {
    __m256i x = _mm256_loadu_si256((const __m256i *)a);
    __m256i y = _mm256_loadu_si256((const __m256i *)b);
    unsigned m = (unsigned)_mm256_movemask_epi8(_mm256_cmpeq_epi8(x, y));
    if (m != 0xffffffffu) {
      unsigned off = (unsigned)__builtin_ctz(~m);
      int r = (int)a[off] - (int)b[off];
      AIR_VZERO();
      return r;
    }
    a += 32; b += 32; n -= 32;
  }
  int r = 0;
  while (n--) {
    if (*a != *b) { r = (int)*a - (int)*b; break; }
    a++; b++;
  }
  AIR_VZERO();
  return r;
}

#else

size_t air_strlen_avx2(const char *s) { return air_scalar_strlen(s); }
void *air_memchr_avx2(const void *s, int c, size_t n) { return air_scalar_memchr(s, c, n); }
int air_memcmp_avx2(const void *a, const void *b, size_t n) { return air_scalar_memcmp(a, b, n); }

#endif
