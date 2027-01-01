/* ISA dispatcher for the freestanding memory primitives. */
#include "mem_impl.h"

#include <stdint.h>

#include "air/cpu.h"
#include "air/mem_policy.h"

static void air_copy_backward(unsigned char *dst, const unsigned char *src,
                              size_t n) {
  size_t i = n;
  while (i >= 8) {
    i -= 8;
    uint64_t w;
    __builtin_memcpy(&w, src + i, 8);
    __builtin_memcpy(dst + i, &w, 8);
  }
  while (i) {
    --i;
    dst[i] = src[i];
  }
}

void *air_memcpy(void *d, const void *s, size_t n) {
  if (!n) return d;
  if (n >= AIR_MEM_BULK_RUNTIME_MIN) {
    unsigned char *dst = (unsigned char *)d;
    const unsigned char *src = (const unsigned char *)s;
    void *out = d;
    __asm__ __volatile__("rep movsb" : "+D"(dst), "+S"(src), "+c"(n)
                         : : "memory");
    return out;
  }
  /* Small sizes: musl's SWAR baseline beats vector setup. Medium sizes use
   * 16-byte chunks; 32-byte chunks only pay off from 256 bytes. */
  if (n < 64) return air_scalar_memcpy(d, s, n);
  unsigned features = air_cpu_features();
  if (n >= 256 && (features & AIR_CPU_AVX2) && air_mem_avx2_available())
    return air_memcpy_avx2(d, s, n);
  if ((features & AIR_CPU_SSE2) && air_mem_sse2_available())
    return air_memcpy_sse2(d, s, n);
  return air_scalar_memcpy(d, s, n);
}

void *air_memmove(void *d, const void *s, size_t n) {
  unsigned char *dst = (unsigned char *)d;
  const unsigned char *src = (const unsigned char *)s;
  if (dst == src || !n) return d;
  if ((uintptr_t)dst < (uintptr_t)src || (uintptr_t)dst >= (uintptr_t)src + n)
    return air_memcpy(d, s, n);
  if (air_cosmo_available()) return air_cosmo_memmove(d, s, n);
  air_copy_backward(dst, src, n);
  return d;
}

void *air_memmove_with_policy(void *d, const void *s, size_t n,
                              AirMemTransferPolicy policy) {
  if (air_cosmo_try_nt_move(d, s, n, policy.non_temporal_min)) return d;
  return air_memmove(d, s, n);
}

void *air_memset(void *d, int c, size_t n) {
  if (!n) return d;
  if (n >= AIR_MEM_BULK_RUNTIME_MIN) {
    unsigned char *dst = (unsigned char *)d;
    size_t count = n;
    void *out = d;
    __asm__ __volatile__("rep stosb" : "+D"(dst), "+c"(count)
                         : "a"((unsigned)(unsigned char)c) : "memory");
    return out;
  }
  if (n < 64) return air_scalar_memset(d, c, n);
  unsigned features = air_cpu_features();
  if (n >= 256 && (features & AIR_CPU_AVX2) && air_mem_avx2_available())
    return air_memset_avx2(d, c, n);
  if ((features & AIR_CPU_SSE2) && air_mem_sse2_available())
    return air_memset_sse2(d, c, n);
  return air_scalar_memset(d, c, n);
}

int air_memcmp(const void *a, const void *b, size_t n) {
  if (n < 64) return air_scalar_memcmp(a, b, n);
  unsigned features = air_cpu_features();
  if ((features & AIR_CPU_AVX2) && air_mem_avx2_available())
    return air_memcmp_avx2(a, b, n);
  if ((features & AIR_CPU_SSE2) && air_mem_sse2_available())
    return air_memcmp_sse2(a, b, n);
  return air_scalar_memcmp(a, b, n);
}

size_t air_strlen(const char *s) {
  unsigned features = air_cpu_features();
  if ((features & AIR_CPU_AVX2) && air_mem_avx2_available())
    return air_strlen_avx2(s);
  if ((features & AIR_CPU_SSE2) && air_mem_sse2_available())
    return air_strlen_sse2(s);
  return air_scalar_strlen(s);
}

void *air_memchr(const void *s, int c, size_t n) {
  if (n < 64) return air_scalar_memchr(s, c, n);
  unsigned features = air_cpu_features();
  if ((features & AIR_CPU_AVX2) && air_mem_avx2_available())
    return air_memchr_avx2(s, c, n);
  if ((features & AIR_CPU_SSE2) && air_mem_sse2_available())
    return air_memchr_sse2(s, c, n);
  return air_scalar_memchr(s, c, n);
}

int air_strcmp(const char *a, const char *b) { return air_scalar_strcmp(a, b); }
int air_strncmp(const char *a, const char *b, size_t n) {
  return air_scalar_strncmp(a, b, n);
}

/* Optional standard spellings for a no-libc link. */
#ifdef AIR_FREESTANDING_STD_SYMBOLS
void *memcpy(void *d, const void *s, size_t n) { return air_memcpy(d, s, n); }
void *memmove(void *d, const void *s, size_t n) { return air_memmove(d, s, n); }
void *memset(void *d, int c, size_t n) { return air_memset(d, c, n); }
int memcmp(const void *a, const void *b, size_t n) { return air_memcmp(a, b, n); }
#endif
