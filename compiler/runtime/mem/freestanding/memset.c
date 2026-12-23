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
/* Adapted from Cosmopolitan libc/intrin/memset.c. Capture the caller's
   low byte; the head/tail stores may overlap but are always inside [p,p+n).
   Do not assume a process-wide cache-size policy for a freestanding client. */
#include <stddef.h>
#include <stdint.h>
#include <emmintrin.h>
void *memset(void *dst,int c,size_t n){
  unsigned char *p=dst,byte=(unsigned char)c;
  if(n<=16){
    uint64_t word=(uint64_t)byte*UINT64_C(0x0101010101010101);
    if(n>=8){__builtin_memcpy(p,&word,8);__builtin_memcpy(p+n-8,&word,8);}
    else if(n>=4){__builtin_memcpy(p,&word,4);__builtin_memcpy(p+n-4,&word,4);}
    else if(n>=2){__builtin_memcpy(p,&word,2);__builtin_memcpy(p+n-2,&word,2);}
    else if(n)p[0]=byte;
  }else{
    __m128i v=_mm_set1_epi8((char)byte);
    while(n>32){n-=32;_mm_storeu_si128((__m128i_u*)(p+n),v);
                        _mm_storeu_si128((__m128i_u*)(p+n+16),v);}
    _mm_storeu_si128((__m128i_u*)p,v);
    if(n>16)_mm_storeu_si128((__m128i_u*)(p+n-16),v);
  }
  return dst;
}
