/* SSE2 compare/scan paths. Original AIR implementation; musl/glibc read as
 * behavioural references only. */
#include "../mem_impl.h"

#if defined(__x86_64__) && defined(__SSE2__) && \
    (defined(__GNUC__) || defined(__clang__))
#include <emmintrin.h>

size_t air_strlen_sse2(const char *s) {
  const char *p = s;
  while ((uintptr_t)p & 15) { /* aligned loads never cross a page */
    if (!*p) return (size_t)(p - s);
    p++;
  }
  __m128i zero = _mm_setzero_si128();
  for (;; p += 16) {
    __m128i x = _mm_load_si128((const __m128i *)p);
    unsigned m = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(x, zero));
    if (m) return (size_t)(p - s) + (unsigned)__builtin_ctz(m);
  }
}

void *air_memchr_sse2(const void *src, int c, size_t n) {
  const unsigned char *s = (const unsigned char *)src;
  /* A match ends the permitted scan even when n extends beyond the
   * readable object. Consume the unaligned prefix in order; an aligned
   * vector load cannot span a page boundary. */
  while (n && ((uintptr_t)s & 15)) {
    if (*s == (unsigned char)c) return (void *)s;
    s++; n--;
  }
  __m128i needle = _mm_set1_epi8((char)c);
  while (n >= 16) {
    __m128i x = _mm_load_si128((const __m128i *)s);
    unsigned m = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(x, needle));
    if (m) return (void *)(s + __builtin_ctz(m));
    s += 16; n -= 16;
  }
  while (n--) {
    if (*s == (unsigned char)c) return (void *)s;
    s++;
  }
  return 0;
}

int air_memcmp_sse2(const void *pa, const void *pb, size_t n) {
  const unsigned char *a = (const unsigned char *)pa;
  const unsigned char *b = (const unsigned char *)pb;
  while (n >= 16) {
    __m128i x = _mm_loadu_si128((const __m128i *)a);
    __m128i y = _mm_loadu_si128((const __m128i *)b);
    unsigned m = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(x, y));
    if (m != 0xffffu) {
      unsigned off = (unsigned)__builtin_ctz(~m & 0xffffu);
      return (int)a[off] - (int)b[off];
    }
    a += 16; b += 16; n -= 16;
  }
  while (n--) {
    if (*a != *b) return (int)*a - (int)*b;
    a++; b++;
  }
  return 0;
}

#else

size_t air_strlen_sse2(const char *s) { return air_scalar_strlen(s); }
void *air_memchr_sse2(const void *s, int c, size_t n) { return air_scalar_memchr(s, c, n); }
int air_memcmp_sse2(const void *a, const void *b, size_t n) { return air_scalar_memcmp(a, b, n); }

#endif
