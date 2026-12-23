/* AVX2 memory primitives for AIR. Original implementation; musl and glibc
 * were read as behavioural references only. */
#include "../mem_impl.h"

#if defined(__x86_64__) && defined(__SSE2__) && \
    (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define AIR_AVX2 __attribute__((target("avx2")))

int air_mem_avx2_available(void) { return 1; }

AIR_AVX2 void *air_memcpy_avx2(void *d, const void *s, size_t n) {
  unsigned char *dst = (unsigned char *)d;
  const unsigned char *src = (const unsigned char *)s;
  size_t head = (32 - ((uintptr_t)dst & 31)) & 31;
  if (head > n) head = n;
  for (size_t i = 0; i < head; ++i) dst[i] = src[i];
  dst += head; src += head; n -= head;
  while (n >= 32) {
    _mm256_store_si256((__m256i *)dst,
                      _mm256_loadu_si256((const __m256i *)src));
    dst += 32; src += 32; n -= 32;
  }
  for (size_t i = 0; i < n; ++i) dst[i] = src[i];
  __asm__ __volatile__("vzeroupper" ::: "ymm0", "ymm1", "memory");
  return d;
}

AIR_AVX2 void *air_memset_avx2(void *d, int c, size_t n) {
  unsigned char *dst = (unsigned char *)d;
  unsigned char byte = (unsigned char)c;
  size_t head = (32 - ((uintptr_t)dst & 31)) & 31;
  if (head > n) head = n;
  for (size_t i = 0; i < head; ++i) dst[i] = byte;
  dst += head; n -= head;
  __m256i y = _mm256_set1_epi8((char)byte);
  while (n >= 32) {
    _mm256_store_si256((__m256i *)dst, y);
    dst += 32; n -= 32;
  }
  while (n--) *dst++ = byte;
  __asm__ __volatile__("vzeroupper" ::: "ymm0", "memory");
  return d;
}

#else

int air_mem_avx2_available(void) { return 0; }
void *air_memcpy_avx2(void *d, const void *s, size_t n) { (void)s; (void)n; return d; }
void *air_memset_avx2(void *d, int c, size_t n) { (void)c; (void)n; return d; }

#endif
