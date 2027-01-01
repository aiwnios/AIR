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
#include "../../mem_impl.h"

#if defined(__x86_64__) && defined(__SSE2__)
typedef long long xmm_t __attribute__((__vector_size__(16), __aligned__(1)));
typedef long long xmm_a __attribute__((__vector_size__(16), __aligned__(16)));
#define RELEGATED
#include "memmove.inc"

void *air_cosmo_memmove(void *dst, const void *src, size_t n) {
  return __memmove(dst, src, n, 0);
}
void *air_cosmo_memcpy(void *dst, const void *src, size_t n) {
  return __memmove(dst, src, n, 0);
}
/* Only disjoint ranges may use the streaming stores. Subtraction avoids
 * forming an out-of-range end pointer or overflowing an address sum.
 * Small transfers cannot satisfy the aligned two-vector loop's contract. */
int air_cosmo_try_nt_move(void *dst, const void *src, size_t n,
                          size_t threshold) {
  uintptr_t d = (uintptr_t)dst, s = (uintptr_t)src;
  if (!threshold || n < threshold || n < 128) return 0;
  if ((d > s ? d - s : s - d) < n) return 0;
  __memmove(dst, src, n, 1);
  return 1;
}
int air_cosmo_available(void) { return 1; }
#else
int air_cosmo_available(void) { return 0; }
int air_cosmo_try_nt_move(void *dst, const void *src, size_t n,
                          size_t threshold) {
  (void)dst; (void)src; (void)n; (void)threshold;
  return 0;
}
void *air_cosmo_memcpy(void *dst, const void *src, size_t n) {
  return air_cosmo_memmove(dst, src, n);
}
void *air_cosmo_memmove(void *dst, const void *src, size_t n) {
  unsigned char *d = dst; const unsigned char *s = src;
  if ((uintptr_t)d < (uintptr_t)s || (uintptr_t)d - (uintptr_t)s >= n) {
    while (n--) *d++ = *s++;
  } else {
    while (n--) d[n] = s[n];
  }
  return dst;
}
#endif
