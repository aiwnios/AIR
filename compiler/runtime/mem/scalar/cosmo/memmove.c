/*-*- mode:c;indent-tabs-mode:nil;c-basic-offset:2;tab-width:8;coding:utf-8 -*-│
│ vi: set et ft=c ts=2 sts=2 sw=2 fenc=utf-8                               :vi │
╞══════════════════════════════════════════════════════════════════════════════╡
│ Copyright 2021 Justine Alexandra Roberts Tunney                              │
│                                                                              │
│ Permission to use, copy, modify, and/or distribute this software for         │
│ any purpose with or without fee is hereby granted, provided that the         │
│ above copyright notice and this permission notice appear in all copies.      │
│                                                                              │
│ THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL                │
│ WARRANTIES WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED                │
│ WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE             │
│ AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL         │
│ DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR        │
│ PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER               │
│ TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR             │
│ PERFORMANCE OF THIS SOFTWARE.                                                │
╚─────────────────────────────────────────────────────────────────────────────*/
/* Adapted from Cosmopolitan libc memmove.c/memmove.inc (ISC). The AVX
 * multiversion wrapper and libc headers are not imported; only the portable
 * SWAR core is used. */
#include <stddef.h>
#include <stdint.h>

#if defined(__x86_64__) && defined(__SSE2__)
typedef long long xmm_t __attribute__((__vector_size__(16), __aligned__(1)));
typedef long long xmm_a __attribute__((__vector_size__(16), __aligned__(16)));
#define RELEGATED
/* Cosmopolitan tunes this from the CPU cache size; zero takes the simple
 * (non-cache-blocked) path, which is always correct. */
static const size_t kHalfCache3 = 0;
#include "memmove.inc"

void *air_cosmo_memmove(void *dst, const void *src, size_t n) {
  return __memmove(dst, src, n);
}
void *air_cosmo_memcpy(void *dst, const void *src, size_t n) {
  return __memmove(dst, src, n);
}
int air_cosmo_available(void) { return 1; }
#else
int air_cosmo_available(void) { return 0; }
void *air_cosmo_memcpy(void *dst, const void *src, size_t n) {
  return air_cosmo_memmove(dst, src, n);
}
void *air_cosmo_memmove(void *dst, const void *src, size_t n) {
  unsigned char *d = dst; const unsigned char *s = src;
  if ((uintptr_t)d < (uintptr_t)s || (uintptr_t)d >= (uintptr_t)s + n) {
    while (n--) *d++ = *s++;
  } else {
    while (n--) d[n] = s[n];
  }
  return dst;
}
#endif
