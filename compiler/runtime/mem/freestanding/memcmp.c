/*-*- mode:c;indent-tabs-mode:nil;c-basic-offset:2;tab-width:8;coding:utf-8 -*-│
│ vi: set et ft=c ts=2 sts=2 sw=2 fenc=utf-8                               :vi │
╞══════════════════════════════════════════════════════════════════════════════╡
│ Copyright 2025 Justine Alexandra Roberts Tunney                              │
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
/* Adapted from Cosmopolitan libc/intrin/memcmp.c (see README).
   The amd64 ABI supplies SSE2. Only load a whole lane if it is in range. */
#include <stddef.h>
#include <emmintrin.h>
int memcmp(const void *pa,const void *pb,size_t n){
  const unsigned char *a=pa,*b=pb;
  if(a==b||!n)return 0;
  if(*a!=*b)return (int)*a-(int)*b;
  while(n>=16){
    __m128i x=_mm_loadu_si128((const __m128i_u*)a);
    __m128i y=_mm_loadu_si128((const __m128i_u*)b);
    unsigned mismatches=0xffffu^(unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(x,y));
    if(mismatches){unsigned i=(unsigned)__builtin_ctz(mismatches);return (int)a[i]-(int)b[i];}
    a+=16;b+=16;n-=16;
  }
  while(n--){if(*a!=*b)return (int)*a-(int)*b;++a;++b;}
  return 0;
}
