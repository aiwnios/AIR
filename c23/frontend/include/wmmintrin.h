#ifndef __AIR_WMMINTRIN_H
#define __AIR_WMMINTRIN_H
#include <emmintrin.h>

/* Permissions belong to the calling function, not to the preprocessor
   environment at the point where this header happens to be included. */
#define _mm_aesenc_si128(A,K)       __builtin_ia32_aesenc128((__m128i)(A),(__m128i)(K))
#define _mm_aesenclast_si128(A,K)   __builtin_ia32_aesenclast128((__m128i)(A),(__m128i)(K))
#define _mm_aesdec_si128(A,K)       __builtin_ia32_aesdec128((__m128i)(A),(__m128i)(K))
#define _mm_aesdeclast_si128(A,K)   __builtin_ia32_aesdeclast128((__m128i)(A),(__m128i)(K))
#define _mm_aesimc_si128(A)         __builtin_ia32_aesimc128((__m128i)(A))
#define _mm_aeskeygenassist_si128(A,I) __builtin_ia32_aeskeygenassist128((__m128i)(A),(I))
#define _mm_clmulepi64_si128(A,B,I) __builtin_ia32_pclmulqdq128((__m128i)(A),(__m128i)(B),(I))
#endif
