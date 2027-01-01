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

/* Compare/scan baseline (scalar/*.c, public names renamed). */
size_t air_scalar_strlen(const char *s);
int air_scalar_strcmp(const char *a, const char *b);
int air_scalar_strncmp(const char *a, const char *b, size_t n);
void *air_scalar_memchr(const void *s, int c, size_t n);

/* Per-ISA paths; unavailable stubs are compiled when the ISA is illegal. */
void *air_memcpy_sse2(void *dst, const void *src, size_t n);
void *air_memset_sse2(void *dst, int c, size_t n);
int air_mem_sse2_available(void);

void *air_memcpy_avx2(void *dst, const void *src, size_t n);
void *air_memset_avx2(void *dst, int c, size_t n);
int air_mem_avx2_available(void);

size_t air_strlen_sse2(const char *s);
void *air_memchr_sse2(const void *s, int c, size_t n);
int air_memcmp_sse2(const void *a, const void *b, size_t n);
size_t air_strlen_avx2(const char *s);
void *air_memchr_avx2(const void *s, int c, size_t n);
int air_memcmp_avx2(const void *a, const void *b, size_t n);

/* Cosmopolitan-derived SWAR path (ISC, see scalar/cosmo). */
void *air_cosmo_memmove(void *dst, const void *src, size_t n);
void *air_cosmo_memcpy(void *dst, const void *src, size_t n);
int air_cosmo_available(void);
/* Return 1 after an eligible streaming copy. Zero means no memory touched;
 * callers must then use their normal temporal/overlap-safe path. */
int air_cosmo_try_nt_move(void *dst, const void *src, size_t n,
                          size_t threshold);

/* Public dispatcher API. */
void *air_memcpy(void *dst, const void *src, size_t n);
void *air_memmove(void *dst, const void *src, size_t n);
void *air_memset(void *dst, int c, size_t n);
int air_memcmp(const void *a, const void *b, size_t n);
size_t air_strlen(const char *s);
int air_strcmp(const char *a, const char *b);
int air_strncmp(const char *a, const char *b, size_t n);
void *air_memchr(const void *s, int c, size_t n);
