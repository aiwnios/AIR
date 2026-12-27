/* Public Clang alternate spellings that GCC 14 omits from its corresponding
 * SSE/AVX headers. Keep one native implementation for the same operation. */
#ifndef __AIR_X86_CLANG_COMPAT_H
#define __AIR_X86_CLANG_COMPAT_H
#define _mm512_permutevar_epi32 _mm512_permutexvar_epi32
#define _mm512_mask_permutevar_epi32 _mm512_mask_permutexvar_epi32
#define _mm_and_epi32(a,b) __extension__ ({ (void)__builtin_air_x86_require(512); _mm_and_si128((a),(b)); })
#define _mm_and_epi64(a,b) __extension__ ({ (void)__builtin_air_x86_require(512); _mm_and_si128((a),(b)); })
#define _mm_andnot_epi32(a,b) __extension__ ({ (void)__builtin_air_x86_require(512); _mm_andnot_si128((a),(b)); })
#define _mm_andnot_epi64(a,b) __extension__ ({ (void)__builtin_air_x86_require(512); _mm_andnot_si128((a),(b)); })
#define _mm256_and_epi32(a,b) __extension__ ({ (void)__builtin_air_x86_require(512); _mm256_and_si256((a),(b)); })
#define _mm256_and_epi64(a,b) __extension__ ({ (void)__builtin_air_x86_require(512); _mm256_and_si256((a),(b)); })
#define _mm256_andnot_epi32(a,b) __extension__ ({ (void)__builtin_air_x86_require(512); _mm256_andnot_si256((a),(b)); })
#define _mm256_andnot_epi64(a,b) __extension__ ({ (void)__builtin_air_x86_require(512); _mm256_andnot_si256((a),(b)); })
#define _mm512_cvtepi32lo_pd(x) _mm512_cvtepi32_pd(_mm512_castsi512_si256(x))
#define _mm512_mask_cvtepi32lo_pd(w,k,x) _mm512_mask_cvtepi32_pd((w),(k),_mm512_castsi512_si256(x))
#define _mm512_cvtepu32lo_pd(x) _mm512_cvtepu32_pd(_mm512_castsi512_si256(x))
#define _mm512_mask_cvtepu32lo_pd(w,k,x) _mm512_mask_cvtepu32_pd((w),(k),_mm512_castsi512_si256(x))
#define _mm512_cvtpslo_pd(x) _mm512_cvtps_pd(_mm512_castps512_ps256(x))
#define _mm512_mask_cvtpslo_pd(w,k,x) _mm512_mask_cvtps_pd((w),(k),_mm512_castps512_ps256(x))
#define _mm512_cvtpd_pslo(x) _mm512_zextps256_ps512(_mm512_cvtpd_ps(x))
#define _mm512_mask_cvtpd_pslo(w,k,x) _mm512_zextps256_ps512(_mm512_mask_cvtpd_ps(_mm512_castps512_ps256(w),(k),(x)))
#define _mm512_i32logather_pd(i,p,s) _mm512_i32gather_pd(_mm512_castsi512_si256(i),(p),(s))
#define _mm512_mask_i32logather_pd(w,k,i,p,s) _mm512_mask_i32gather_pd((w),(k),_mm512_castsi512_si256(i),(p),(s))
#define _mm512_i32loscatter_pd(p,i,x,s) _mm512_i32scatter_pd((p),_mm512_castsi512_si256(i),(x),(s))
#define _mm512_mask_i32loscatter_pd(p,k,i,x,s) _mm512_mask_i32scatter_pd((p),(k),_mm512_castsi512_si256(i),(x),(s))
#define _mm512_i32logather_epi64(i,p,s) _mm512_i32gather_epi64(_mm512_castsi512_si256(i),(p),(s))
#define _mm512_mask_i32logather_epi64(w,k,i,p,s) _mm512_mask_i32gather_epi64((w),(k),_mm512_castsi512_si256(i),(p),(s))
#define _mm512_i32loscatter_epi64(p,i,x,s) _mm512_i32scatter_epi64((p),_mm512_castsi512_si256(i),(x),(s))
#define _mm512_mask_i32loscatter_epi64(p,k,i,x,s) _mm512_mask_i32scatter_epi64((p),(k),_mm512_castsi512_si256(i),(x),(s))
/* The Clang SSE3 leaf exposes the architectural monitor/wait spellings.
 * Execution depends on the CPU and OS state; do not invoke them as a probe. */
#define _mm_monitor(p,e,h) __extension__ ({ (void)__builtin_air_x86_require(2); __asm__ volatile ("monitor"::"a"((const void*)(p)),"c"((unsigned)(e)),"d"((unsigned)(h)):"memory"); })
#define _mm_mwait(e,h) __extension__ ({ (void)__builtin_air_x86_require(2); __asm__ volatile ("mwait"::"a"((unsigned)(h)),"c"((unsigned)(e)):"memory"); })
#endif
