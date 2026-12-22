/* Memory primitive entry points. The dispatcher is the only production
 * caller; tests may call an ISA entry directly when the host supports it. */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* musl baseline (scalar/*.c, compiled with the public name renamed). */
void *air_scalar_memcpy(void *dst, const void *src, size_t n);
void *air_scalar_memmove(void *dst, const void *src, size_t n);
void *air_scalar_memset(void *dst, int c, size_t n);
int air_scalar_memcmp(const void *a, const void *b, size_t n);

/* Per-ISA paths; unavailable stubs are compiled when the ISA is illegal. */
void *air_memcpy_sse2(void *dst, const void *src, size_t n);
void *air_memset_sse2(void *dst, int c, size_t n);
int air_mem_sse2_available(void);

void *air_memcpy_avx2(void *dst, const void *src, size_t n);
void *air_memset_avx2(void *dst, int c, size_t n);
int air_mem_avx2_available(void);

/* Public dispatcher API. */
void *air_memcpy(void *dst, const void *src, size_t n);
void *air_memmove(void *dst, const void *src, size_t n);
void *air_memset(void *dst, int c, size_t n);
int air_memcmp(const void *a, const void *b, size_t n);
