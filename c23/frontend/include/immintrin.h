#ifndef __AIR_IMMINTRIN_H
#define __AIR_IMMINTRIN_H
#include <wmmintrin.h>
#include <airx86publicctl.h>
#if defined(__AVX2__) && !defined(__AIR_LEGACY_AVX2_INT_INTRINSICS)
/* Use the register-SSA path when AVX2 is enabled on the translation unit.
   Keep the target-attributed legacy wrappers for non-AVX2 consumers. */
#define __AIR_NATIVE_AVX2_INT_INTRINSICS 1
#ifndef __AIR_LEGACY_AVX2_SHUFFLES
#define __AIR_NATIVE_AVX2_SHUFFLES 1
#endif
#endif
#if !defined(__AVX512FP16__) || !defined(__AVX512BF16__)
#define __AIR_SAVED_TYPES 1
#pragma GCC push_options
#pragma GCC target("avx512fp16,avx512bf16")
#endif
#if defined(__SSE4_1__)
#define _MM_FROUND_TO_NEAREST_INT 0
#define _MM_FROUND_TO_NEG_INF 1
#define _MM_FROUND_TO_POS_INF 2
#define _MM_FROUND_TO_ZERO 3
#define _MM_FROUND_CUR_DIRECTION 4
#define _MM_FROUND_RAISE_EXC 0
#define _MM_FROUND_NO_EXC 8
#endif
#if defined(__AVX512FP16__)
typedef _Float16 __m128h __attribute__((__vector_size__(16),__may_alias__));
typedef _Float16 __m128h_u __attribute__((__vector_size__(16),__may_alias__,__aligned__(1)));
typedef _Float16 __m256h __attribute__((__vector_size__(32),__may_alias__));
typedef _Float16 __m256h_u __attribute__((__vector_size__(32),__may_alias__,__aligned__(1)));
typedef _Float16 __m512h __attribute__((__vector_size__(64),__may_alias__));
typedef _Float16 __m512h_u __attribute__((__vector_size__(64),__may_alias__,__aligned__(1)));
#endif
#if defined(__AVX512BF16__)
typedef __bf16 __m128bh __attribute__((__vector_size__(16),__may_alias__));
typedef __bf16 __m256bh __attribute__((__vector_size__(32),__may_alias__));
typedef __bf16 __m512bh __attribute__((__vector_size__(64),__may_alias__));
#endif
#if defined(__AVX512F__)
typedef float __m512 __attribute__((__vector_size__(64),__may_alias__));
typedef double __m512d __attribute__((__vector_size__(64),__may_alias__));
typedef long long __m512i __attribute__((__vector_size__(64),__may_alias__));
typedef float __m512_u __attribute__((__vector_size__(64),__may_alias__,__aligned__(1)));
typedef double __m512d_u __attribute__((__vector_size__(64),__may_alias__,__aligned__(1)));
typedef long long __m512i_u __attribute__((__vector_size__(64),__may_alias__,__aligned__(1)));
typedef unsigned char __mmask8;
typedef unsigned short __mmask16;
typedef unsigned int __mmask32;
typedef unsigned long long __mmask64;
#endif
#ifdef __AIR_SAVED_TYPES
#pragma GCC pop_options
#undef __AIR_SAVED_TYPES
#endif
/* Opmask transfers are typed scalar values and exact-width memory accesses.
 * Let the native scalar allocator eliminate redundant copies; an intrinsic
 * still requires the correct AVX-512 feature in the calling function. */
#define _cvtu32_mask8(x) __extension__ ({ (void)__builtin_air_x86_require(2048); (__mmask8)(unsigned int)(x); })
#define _cvtmask8_u32(x) __extension__ ({ (void)__builtin_air_x86_require(2048); (unsigned int)(__mmask8)(x); })
#define _load_mask8(p) __extension__ ({ (void)__builtin_air_x86_require(2048); __mmask8 __air_m; __builtin_memcpy(&__air_m,(p),sizeof __air_m); __air_m; })
#define _store_mask8(p,v) __extension__ ({ (void)__builtin_air_x86_require(2048); __mmask8 __air_m=(v); __builtin_memcpy((p),&__air_m,sizeof __air_m); (void)0; })
#define _cvtu32_mask16(x) __extension__ ({ (void)__builtin_air_x86_require(128); (__mmask16)(unsigned int)(x); })
#define _cvtmask16_u32(x) __extension__ ({ (void)__builtin_air_x86_require(128); (unsigned int)(__mmask16)(x); })
#define _load_mask16(p) __extension__ ({ (void)__builtin_air_x86_require(128); __mmask16 __air_m; __builtin_memcpy(&__air_m,(p),sizeof __air_m); __air_m; })
#define _store_mask16(p,v) __extension__ ({ (void)__builtin_air_x86_require(128); __mmask16 __air_m=(v); __builtin_memcpy((p),&__air_m,sizeof __air_m); (void)0; })
#define _cvtu32_mask32(x) __extension__ ({ (void)__builtin_air_x86_require(256); (__mmask32)(unsigned int)(x); })
#define _cvtmask32_u32(x) __extension__ ({ (void)__builtin_air_x86_require(256); (unsigned int)(__mmask32)(x); })
#define _load_mask32(p) __extension__ ({ (void)__builtin_air_x86_require(256); __mmask32 __air_m; __builtin_memcpy(&__air_m,(p),sizeof __air_m); __air_m; })
#define _store_mask32(p,v) __extension__ ({ (void)__builtin_air_x86_require(256); __mmask32 __air_m=(v); __builtin_memcpy((p),&__air_m,sizeof __air_m); (void)0; })
#define _cvtu64_mask64(x) __extension__ ({ (void)__builtin_air_x86_require(256); (__mmask64)(unsigned long long)(x); })
#define _cvtmask64_u64(x) __extension__ ({ (void)__builtin_air_x86_require(256); (unsigned long long)(__mmask64)(x); })
#define _load_mask64(p) __extension__ ({ (void)__builtin_air_x86_require(256); __mmask64 __air_m; __builtin_memcpy(&__air_m,(p),sizeof __air_m); __air_m; })
#define _store_mask64(p,v) __extension__ ({ (void)__builtin_air_x86_require(256); __mmask64 __air_m=(v); __builtin_memcpy((p),&__air_m,sizeof __air_m); (void)0; })
#include <airx86clangcompat.h>
/* Keep implementation targets independent of unrelated TU options. AVX2
 * builds retain their typed AIR forms; pure AVX builds use VEX-only forms. */
#pragma GCC push_options
#if defined(__AVX2__)
#pragma GCC target("no-sse3,avx2")
#else
#pragma GCC target("no-sse3,avx")
#endif
#if defined(__AVX__)
typedef float __m256 __attribute__((__vector_size__(32),__may_alias__));
typedef float __m256_u __attribute__((__vector_size__(32),__may_alias__,__aligned__(1)));
typedef double __m256d __attribute__((__vector_size__(32),__may_alias__));
typedef double __m256d_u __attribute__((__vector_size__(32),__may_alias__,__aligned__(1)));
typedef long long __m256i __attribute__((__vector_size__(32),__may_alias__));
typedef long long __m256i_u __attribute__((__vector_size__(32),__may_alias__,__aligned__(1)));
#define _CMP_EQ_OQ 0
#define _CMP_LT_OS 1
#define _CMP_LE_OS 2
#define _CMP_UNORD_Q 3
#define _CMP_NEQ_UQ 4
#define _CMP_NLT_US 5
#define _CMP_NLE_US 6
#define _CMP_ORD_Q 7
#define _CMP_EQ_UQ 8
#define _CMP_NGE_US 9
#define _CMP_NGT_US 10
#define _CMP_FALSE_OQ 11
#define _CMP_NEQ_OQ 12
#define _CMP_GE_OS 13
#define _CMP_GT_OS 14
#define _CMP_TRUE_UQ 15
#define _CMP_EQ_OS 16
#define _CMP_LT_OQ 17
#define _CMP_LE_OQ 18
#define _CMP_UNORD_S 19
#define _CMP_NEQ_US 20
#define _CMP_NLT_UQ 21
#define _CMP_NLE_UQ 22
#define _CMP_ORD_S 23
#define _CMP_EQ_US 24
#define _CMP_NGE_UQ 25
#define _CMP_NGT_UQ 26
#define _CMP_FALSE_OS 27
#define _CMP_NEQ_OS 28
#define _CMP_GE_OQ 29
#define _CMP_GT_OQ 30
#define _CMP_TRUE_US 31
__AIR_X86_I __m256 _mm256_set_ps(float e7, float e6, float e5, float e4, float e3, float e2, float e1, float e0) { return (__m256)(__m256){e0,e1,e2,e3,e4,e5,e6,e7}; }
__AIR_X86_I __m256 _mm256_setr_ps(float e0, float e1, float e2, float e3, float e4, float e5, float e6, float e7) { return (__m256)(__m256){e0,e1,e2,e3,e4,e5,e6,e7}; }
#if defined(__AVX2__)
__AIR_X86_I __m256 _mm256_setzero_ps(void) { return __builtin_air_vec_splat(32, 0.0f); }
__AIR_X86_I __m256 _mm256_set1_ps(float a) { return __builtin_air_vec_splat(32, a); }
__AIR_X86_I __m256 _mm256_add_ps(__m256 a, __m256 b) { return __builtin_air_vec_add(a, b); }
__AIR_X86_I __m256 _mm256_sub_ps(__m256 a, __m256 b) { return __builtin_air_vec_sub(a, b); }
__AIR_X86_I __m256 _mm256_mul_ps(__m256 a, __m256 b) { return __builtin_air_vec_mul(a, b); }
__AIR_X86_I __m256 _mm256_div_ps(__m256 a, __m256 b) { return __builtin_air_vec_div(a, b); }
__AIR_X86_I __m256 _mm256_min_ps(__m256 a, __m256 b) { return __builtin_air_vec_min(a, b); }
__AIR_X86_I __m256 _mm256_max_ps(__m256 a, __m256 b) { return __builtin_air_vec_max(a, b); }
__AIR_X86_I __m256 _mm256_and_ps(__m256 a, __m256 b) { return __builtin_air_vec_and(a, b); }
__AIR_X86_I __m256 _mm256_andnot_ps(__m256 a, __m256 b) { return __builtin_air_vec_andnot(a, b); }
__AIR_X86_I __m256 _mm256_or_ps(__m256 a, __m256 b) { return __builtin_air_vec_or(a, b); }
__AIR_X86_I __m256 _mm256_xor_ps(__m256 a, __m256 b) { return __builtin_air_vec_xor(a, b); }
__AIR_X86_I __m256 _mm256_unpacklo_ps(__m256 a, __m256 b) { return __builtin_air_vec_unpacklo(a, b); }
__AIR_X86_I __m256 _mm256_unpackhi_ps(__m256 a, __m256 b) { return __builtin_air_vec_unpackhi(a, b); }
#else
__AIR_X86_I __m256 _mm256_setzero_ps(void) { return (__m256){0}; }
__AIR_X86_I __m256 _mm256_set1_ps(float a) { return (__m256)(__m256){a,a,a,a,a,a,a,a}; }
__AIR_X86_I __m256 _mm256_add_ps(__m256 a, __m256 b) { __asm__("vaddps %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256 _mm256_sub_ps(__m256 a, __m256 b) { __asm__("vsubps %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256 _mm256_mul_ps(__m256 a, __m256 b) { __asm__("vmulps %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256 _mm256_div_ps(__m256 a, __m256 b) { __asm__("vdivps %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256 _mm256_min_ps(__m256 a, __m256 b) { __asm__("vminps %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256 _mm256_max_ps(__m256 a, __m256 b) { __asm__("vmaxps %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256 _mm256_and_ps(__m256 a, __m256 b) { __asm__("vandps %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256 _mm256_andnot_ps(__m256 a, __m256 b) { __asm__("vandnps %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256 _mm256_or_ps(__m256 a, __m256 b) { __asm__("vorps %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256 _mm256_xor_ps(__m256 a, __m256 b) { __asm__("vxorps %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256 _mm256_unpacklo_ps(__m256 a, __m256 b) { __asm__("vunpcklps %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256 _mm256_unpackhi_ps(__m256 a, __m256 b) { __asm__("vunpckhps %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
__AIR_X86_I __m128 _mm_hadd_ps(__m128 a, __m128 b) { __asm__("vhaddps %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_hsub_ps(__m128 a, __m128 b) { __asm__("vhsubps %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_addsub_ps(__m128 a, __m128 b) { __asm__("vaddsubps %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_movehdup_ps(__m128 a) { __m128 r; __asm__("vmovshdup %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128 _mm_moveldup_ps(__m128 a) { __m128 r; __asm__("vmovsldup %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128 _mm_blendv_ps(__m128 a, __m128 b, __m128 mask) { __asm__("vblendvps %2,%1,%0,%0" : "+x"(a) : "m"(b),"x"(mask)); return a; }
__AIR_X86_I int _mm_testc_ps(__m128 a, __m128 b) { unsigned char r; __asm__("vtestps %2,%1; setc %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_testz_ps(__m128 a, __m128 b) { unsigned char r; __asm__("vtestps %2,%1; setz %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_testnzc_ps(__m128 a, __m128 b) { unsigned char r; __asm__("vtestps %2,%1; seta %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I __m128 _mm_maskload_ps(float const* p, __m128i m) { __m128 a; __asm__("vmaskmovps (%1),%2,%0" : "=x"(a) : "r"(p),"x"(m) : "memory"); return a; }
__AIR_X86_I void _mm_maskstore_ps(float* p, __m128i m, __m128 a) { __asm__ __volatile__("vmaskmovps %2,%1,(%0)" :: "r"(p),"x"(m),"x"(a) : "memory"); }
#define _mm_round_ps(A,I) ({ (void)__builtin_air_x86_require(32); __m128 __air_a=(A); __asm__("vroundps %1,%0,%0" : "+x"(__air_a) : "i"(I)); __air_a; })
#define _mm_cmp_ps(A,B,I) ({ (void)__builtin_air_x86_require(32); __m128 __air_a=(A), __air_b=(B); __asm__("vcmpps %2,%1,%0,%0" : "+x"(__air_a) : "x"(__air_b),"i"(I)); __air_a; })
__AIR_X86_I __m128 _mm_permutevar_ps(__m128 a, __m128i idx) { __asm__("vpermilps %1,%0,%0" : "+x"(a) : "x"(idx));return a; }
__AIR_X86_I __m256 _mm256_hadd_ps(__m256 a, __m256 b) { __asm__("vhaddps %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256 _mm256_hsub_ps(__m256 a, __m256 b) { __asm__("vhsubps %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256 _mm256_addsub_ps(__m256 a, __m256 b) { __asm__("vaddsubps %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256 _mm256_movehdup_ps(__m256 a) { __m256 r; __asm__("vmovshdup %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256 _mm256_moveldup_ps(__m256 a) { __m256 r; __asm__("vmovsldup %1,%0" : "=x"(r) : "x"(a)); return r; }
#if defined(__AVX2__)
__AIR_X86_I __m256 _mm256_blendv_ps(__m256 a, __m256 b, __m256 mask) { return __builtin_air_vec_blendv(a, b, mask); }
#else
__AIR_X86_I __m256 _mm256_blendv_ps(__m256 a, __m256 b, __m256 mask) { __asm__("vblendvps %2,%1,%0,%0" : "+x"(a) : "m"(b),"x"(mask)); return a; }
#endif
__AIR_X86_I int _mm256_testc_ps(__m256 a, __m256 b) { unsigned char r; __asm__("vtestps %2,%1; setc %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm256_testz_ps(__m256 a, __m256 b) { unsigned char r; __asm__("vtestps %2,%1; setz %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm256_testnzc_ps(__m256 a, __m256 b) { unsigned char r; __asm__("vtestps %2,%1; seta %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I __m256 _mm256_maskload_ps(float const* p, __m256i m) { __m256 a; __asm__("vmaskmovps (%1),%2,%0" : "=x"(a) : "r"(p),"x"(m) : "memory"); return a; }
__AIR_X86_I void _mm256_maskstore_ps(float* p, __m256i m, __m256 a) { __asm__ __volatile__("vmaskmovps %2,%1,(%0)" :: "r"(p),"x"(m),"x"(a) : "memory"); }
#define _mm256_round_ps(A,I) ({ (void)__builtin_air_x86_require(32); __m256 __air_a=(A); __asm__("vroundps %1,%0,%0" : "+x"(__air_a) : "i"(I)); __air_a; })
#if defined(__AVX2__)
#define _mm256_cmp_ps(A,B,I) __builtin_air_vec_cmp((A), (B), (I))
#else
#define _mm256_cmp_ps(A,B,I) ({ (void)__builtin_air_x86_require(32); __m256 __air_a=(A), __air_b=(B); __asm__("vcmpps %2,%1,%0,%0" : "+x"(__air_a) : "x"(__air_b),"i"(I)); __air_a; })
#endif
__AIR_X86_I __m256 _mm256_permutevar_ps(__m256 a, __m256i idx) { __asm__("vpermilps %1,%0,%0" : "+x"(a) : "x"(idx));return a; }
__AIR_X86_I __m256 _mm256_rcp_ps(__m256 a) { __m256 r; __asm__("vrcpps %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256 _mm256_rsqrt_ps(__m256 a) { __m256 r; __asm__("vrsqrtps %1,%0" : "=x"(r) : "x"(a)); return r; }
#if defined(__AVX2__)
__AIR_X86_I __m256 _mm256_sqrt_ps(__m256 a) { return __builtin_air_vec_sqrt(a); }
__AIR_X86_I __m256 _mm256_load_ps(float const* p) { return __builtin_air_vec_load(1, 32, p); }
__AIR_X86_I __m256 _mm256_loadu_ps(float const* p) { return __builtin_air_vec_load(0, 32, p); }
__AIR_X86_I void _mm256_store_ps(float* p, __m256 a) { __builtin_air_vec_store(1, p, a); }
__AIR_X86_I void _mm256_storeu_ps(float* p, __m256 a) { __builtin_air_vec_store(0, p, a); }
#else
__AIR_X86_I __m256 _mm256_sqrt_ps(__m256 a) { __m256 r; __asm__("vsqrtps %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256 _mm256_load_ps(float const* p) { __m256 r; __asm__("vmovaps (%1),%0" : "=x"(r) : "r"(p) : "memory"); return r; }
__AIR_X86_I __m256 _mm256_loadu_ps(float const* p) { __m256 r; __asm__("vmovups (%1),%0" : "=x"(r) : "r"(p) : "memory"); return r; }
__AIR_X86_I void _mm256_store_ps(float* p, __m256 a) { __asm__ __volatile__("vmovaps %1,(%0)" :: "r"(p),"x"(a) : "memory"); }
__AIR_X86_I void _mm256_storeu_ps(float* p, __m256 a) { __asm__ __volatile__("vmovups %1,(%0)" :: "r"(p),"x"(a) : "memory"); }
#endif
__AIR_X86_I void _mm256_stream_ps(float* p, __m256 a) { __asm__ __volatile__("vmovntps %1,(%0)" :: "r"(p),"x"(a) : "memory"); }
__AIR_X86_I int _mm256_movemask_ps(__m256 a) { int r; __asm__("vmovmskps %1,%k0" : "=r"(r) : "x"(a)); return r; }
#if defined(__AVX2__)
#define _mm256_shuffle_ps(A,B,I) __builtin_air_vec_shuffle((A), (B), (I))
#define _mm256_permute2f128_ps(A,B,I) __builtin_air_vec_permute2f128((A), (B), (I))
#else
#define _mm256_shuffle_ps(A,B,I) ({ (void)__builtin_air_x86_require(32); __m256 __air_a=(A), __air_b=(B); __asm__("vshufps %2,%1,%0,%0" : "+x"(__air_a) : "x"(__air_b),"i"(I)); __air_a; })
#define _mm256_permute2f128_ps(A,B,I) ({ (void)__builtin_air_x86_require(32); __m256 __air_a=(A), __air_b=(B); __asm__("vperm2f128 %2,%1,%0,%0" : "+x"(__air_a) : "x"(__air_b),"i"(I)); __air_a; })
#endif
__AIR_X86_I __m256 _mm256_broadcast_ps(__m128 const* p) { __m256 r; __asm__("vbroadcastf128 (%1),%0" : "=x"(r) : "r"(p) : "memory"); return r; }
__AIR_X86_I __m256 _mm256_broadcast_ss(float const* p) { __m256 r; __asm__("vbroadcastss (%1),%0" : "=x"(r) : "r"(p) : "memory"); return r; }
__AIR_X86_I __m128 _mm256_castps256_ps128(__m256 a) { __m128 r; __builtin_memcpy(&r,&a,16);return r; }
__AIR_X86_I __m256 _mm256_castps128_ps256(__m128 a) { __m256 r={0}; __builtin_memcpy(&r,&a,16);return r; }
#define _mm256_extractf128_ps(A,I) ({ (void)__builtin_air_x86_require(32); __m256 __air_a=(A); __m128 __air_r; __asm__("vextractf128 %2,%1,%0": "=x"(__air_r): "x"(__air_a),"i"(I)); __air_r; })
#define _mm256_insertf128_ps(A,B,I) ({ (void)__builtin_air_x86_require(32); __m256 __air_a=(A); __m128 __air_b=(B); __asm__("vinsertf128 %2,%1,%0,%0": "+x"(__air_a): "x"(__air_b),"i"(I)); __air_a; })
__AIR_X86_I __m256d _mm256_castps_pd(__m256 a) { return (__m256d)a; }
__AIR_X86_I __m256i _mm256_castps_si256(__m256 a) { return (__m256i)a; }
__AIR_X86_I __m256d _mm256_set_pd(double e3, double e2, double e1, double e0) { return (__m256d)(__m256d){e0,e1,e2,e3}; }
__AIR_X86_I __m256d _mm256_setr_pd(double e0, double e1, double e2, double e3) { return (__m256d)(__m256d){e0,e1,e2,e3}; }
#if defined(__AVX2__)
__AIR_X86_I __m256d _mm256_setzero_pd(void) { return __builtin_air_vec_splat(32, 0.0); }
__AIR_X86_I __m256d _mm256_set1_pd(double a) { return __builtin_air_vec_splat(32, a); }
__AIR_X86_I __m256d _mm256_add_pd(__m256d a, __m256d b) { return __builtin_air_vec_add(a, b); }
__AIR_X86_I __m256d _mm256_sub_pd(__m256d a, __m256d b) { return __builtin_air_vec_sub(a, b); }
__AIR_X86_I __m256d _mm256_mul_pd(__m256d a, __m256d b) { return __builtin_air_vec_mul(a, b); }
__AIR_X86_I __m256d _mm256_div_pd(__m256d a, __m256d b) { return __builtin_air_vec_div(a, b); }
__AIR_X86_I __m256d _mm256_min_pd(__m256d a, __m256d b) { return __builtin_air_vec_min(a, b); }
__AIR_X86_I __m256d _mm256_max_pd(__m256d a, __m256d b) { return __builtin_air_vec_max(a, b); }
__AIR_X86_I __m256d _mm256_and_pd(__m256d a, __m256d b) { return __builtin_air_vec_and(a, b); }
__AIR_X86_I __m256d _mm256_andnot_pd(__m256d a, __m256d b) { return __builtin_air_vec_andnot(a, b); }
__AIR_X86_I __m256d _mm256_or_pd(__m256d a, __m256d b) { return __builtin_air_vec_or(a, b); }
__AIR_X86_I __m256d _mm256_xor_pd(__m256d a, __m256d b) { return __builtin_air_vec_xor(a, b); }
__AIR_X86_I __m256d _mm256_unpacklo_pd(__m256d a, __m256d b) { return __builtin_air_vec_unpacklo(a, b); }
__AIR_X86_I __m256d _mm256_unpackhi_pd(__m256d a, __m256d b) { return __builtin_air_vec_unpackhi(a, b); }
#else
__AIR_X86_I __m256d _mm256_setzero_pd(void) { return (__m256d){0}; }
__AIR_X86_I __m256d _mm256_set1_pd(double a) { return (__m256d)(__m256d){a,a,a,a}; }
__AIR_X86_I __m256d _mm256_add_pd(__m256d a, __m256d b) { __asm__("vaddpd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256d _mm256_sub_pd(__m256d a, __m256d b) { __asm__("vsubpd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256d _mm256_mul_pd(__m256d a, __m256d b) { __asm__("vmulpd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256d _mm256_div_pd(__m256d a, __m256d b) { __asm__("vdivpd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256d _mm256_min_pd(__m256d a, __m256d b) { __asm__("vminpd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256d _mm256_max_pd(__m256d a, __m256d b) { __asm__("vmaxpd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256d _mm256_and_pd(__m256d a, __m256d b) { __asm__("vandpd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256d _mm256_andnot_pd(__m256d a, __m256d b) { __asm__("vandnpd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256d _mm256_or_pd(__m256d a, __m256d b) { __asm__("vorpd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256d _mm256_xor_pd(__m256d a, __m256d b) { __asm__("vxorpd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256d _mm256_unpacklo_pd(__m256d a, __m256d b) { __asm__("vunpcklpd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256d _mm256_unpackhi_pd(__m256d a, __m256d b) { __asm__("vunpckhpd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
__AIR_X86_I __m128d _mm_hadd_pd(__m128d a, __m128d b) { __asm__("vhaddpd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_hsub_pd(__m128d a, __m128d b) { __asm__("vhsubpd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_addsub_pd(__m128d a, __m128d b) { __asm__("vaddsubpd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_movedup_pd(__m128d a) { __m128d r; __asm__("vmovddup %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128d _mm_blendv_pd(__m128d a, __m128d b, __m128d mask) { __asm__("vblendvpd %2,%1,%0,%0" : "+x"(a) : "m"(b),"x"(mask)); return a; }
__AIR_X86_I int _mm_testc_pd(__m128d a, __m128d b) { unsigned char r; __asm__("vtestpd %2,%1; setc %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_testz_pd(__m128d a, __m128d b) { unsigned char r; __asm__("vtestpd %2,%1; setz %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_testnzc_pd(__m128d a, __m128d b) { unsigned char r; __asm__("vtestpd %2,%1; seta %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I __m128d _mm_maskload_pd(double const* p, __m128i m) { __m128d a; __asm__("vmaskmovpd (%1),%2,%0" : "=x"(a) : "r"(p),"x"(m) : "memory"); return a; }
__AIR_X86_I void _mm_maskstore_pd(double* p, __m128i m, __m128d a) { __asm__ __volatile__("vmaskmovpd %2,%1,(%0)" :: "r"(p),"x"(m),"x"(a) : "memory"); }
#define _mm_round_pd(A,I) ({ (void)__builtin_air_x86_require(32); __m128d __air_a=(A); __asm__("vroundpd %1,%0,%0" : "+x"(__air_a) : "i"(I)); __air_a; })
#define _mm_cmp_pd(A,B,I) ({ (void)__builtin_air_x86_require(32); __m128d __air_a=(A), __air_b=(B); __asm__("vcmppd %2,%1,%0,%0" : "+x"(__air_a) : "x"(__air_b),"i"(I)); __air_a; })
__AIR_X86_I __m128d _mm_permutevar_pd(__m128d a, __m128i idx) { __asm__("vpermilpd %1,%0,%0" : "+x"(a) : "x"(idx));return a; }
__AIR_X86_I __m256d _mm256_hadd_pd(__m256d a, __m256d b) { __asm__("vhaddpd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256d _mm256_hsub_pd(__m256d a, __m256d b) { __asm__("vhsubpd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256d _mm256_addsub_pd(__m256d a, __m256d b) { __asm__("vaddsubpd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256d _mm256_movedup_pd(__m256d a) { __m256d r; __asm__("vmovddup %1,%0" : "=x"(r) : "x"(a)); return r; }
#if defined(__AVX2__)
__AIR_X86_I __m256d _mm256_blendv_pd(__m256d a, __m256d b, __m256d mask) { return __builtin_air_vec_blendv(a, b, mask); }
#else
__AIR_X86_I __m256d _mm256_blendv_pd(__m256d a, __m256d b, __m256d mask) { __asm__("vblendvpd %2,%1,%0,%0" : "+x"(a) : "m"(b),"x"(mask)); return a; }
#endif
__AIR_X86_I int _mm256_testc_pd(__m256d a, __m256d b) { unsigned char r; __asm__("vtestpd %2,%1; setc %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm256_testz_pd(__m256d a, __m256d b) { unsigned char r; __asm__("vtestpd %2,%1; setz %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm256_testnzc_pd(__m256d a, __m256d b) { unsigned char r; __asm__("vtestpd %2,%1; seta %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I __m256d _mm256_maskload_pd(double const* p, __m256i m) { __m256d a; __asm__("vmaskmovpd (%1),%2,%0" : "=x"(a) : "r"(p),"x"(m) : "memory"); return a; }
__AIR_X86_I void _mm256_maskstore_pd(double* p, __m256i m, __m256d a) { __asm__ __volatile__("vmaskmovpd %2,%1,(%0)" :: "r"(p),"x"(m),"x"(a) : "memory"); }
#define _mm256_round_pd(A,I) ({ (void)__builtin_air_x86_require(32); __m256d __air_a=(A); __asm__("vroundpd %1,%0,%0" : "+x"(__air_a) : "i"(I)); __air_a; })
#if defined(__AVX2__)
#define _mm256_cmp_pd(A,B,I) __builtin_air_vec_cmp((A), (B), (I))
#else
#define _mm256_cmp_pd(A,B,I) ({ (void)__builtin_air_x86_require(32); __m256d __air_a=(A), __air_b=(B); __asm__("vcmppd %2,%1,%0,%0" : "+x"(__air_a) : "x"(__air_b),"i"(I)); __air_a; })
#endif
__AIR_X86_I __m256d _mm256_permutevar_pd(__m256d a, __m256i idx) { __asm__("vpermilpd %1,%0,%0" : "+x"(a) : "x"(idx));return a; }
#if defined(__AVX2__)
__AIR_X86_I __m256d _mm256_sqrt_pd(__m256d a) { return __builtin_air_vec_sqrt(a); }
__AIR_X86_I __m256d _mm256_load_pd(double const* p) { return __builtin_air_vec_load(1, 32, p); }
__AIR_X86_I __m256d _mm256_loadu_pd(double const* p) { return __builtin_air_vec_load(0, 32, p); }
__AIR_X86_I void _mm256_store_pd(double* p, __m256d a) { __builtin_air_vec_store(1, p, a); }
__AIR_X86_I void _mm256_storeu_pd(double* p, __m256d a) { __builtin_air_vec_store(0, p, a); }
#else
__AIR_X86_I __m256d _mm256_sqrt_pd(__m256d a) { __m256d r; __asm__("vsqrtpd %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256d _mm256_load_pd(double const* p) { __m256d r; __asm__("vmovapd (%1),%0" : "=x"(r) : "r"(p) : "memory"); return r; }
__AIR_X86_I __m256d _mm256_loadu_pd(double const* p) { __m256d r; __asm__("vmovupd (%1),%0" : "=x"(r) : "r"(p) : "memory"); return r; }
__AIR_X86_I void _mm256_store_pd(double* p, __m256d a) { __asm__ __volatile__("vmovapd %1,(%0)" :: "r"(p),"x"(a) : "memory"); }
__AIR_X86_I void _mm256_storeu_pd(double* p, __m256d a) { __asm__ __volatile__("vmovupd %1,(%0)" :: "r"(p),"x"(a) : "memory"); }
#endif
__AIR_X86_I void _mm256_stream_pd(double* p, __m256d a) { __asm__ __volatile__("vmovntpd %1,(%0)" :: "r"(p),"x"(a) : "memory"); }
__AIR_X86_I int _mm256_movemask_pd(__m256d a) { int r; __asm__("vmovmskpd %1,%k0" : "=r"(r) : "x"(a)); return r; }
#if defined(__AVX2__)
#define _mm256_shuffle_pd(A,B,I) __builtin_air_vec_shuffle((A), (B), (I))
#define _mm256_permute2f128_pd(A,B,I) __builtin_air_vec_permute2f128((A), (B), (I))
#else
#define _mm256_shuffle_pd(A,B,I) ({ (void)__builtin_air_x86_require(32); __m256d __air_a=(A), __air_b=(B); __asm__("vshufpd %2,%1,%0,%0" : "+x"(__air_a) : "x"(__air_b),"i"(I)); __air_a; })
#define _mm256_permute2f128_pd(A,B,I) ({ (void)__builtin_air_x86_require(32); __m256d __air_a=(A), __air_b=(B); __asm__("vperm2f128 %2,%1,%0,%0" : "+x"(__air_a) : "x"(__air_b),"i"(I)); __air_a; })
#endif
__AIR_X86_I __m256d _mm256_broadcast_pd(__m128d const* p) { __m256d r; __asm__("vbroadcastf128 (%1),%0" : "=x"(r) : "r"(p) : "memory"); return r; }
__AIR_X86_I __m256d _mm256_broadcast_sd(double const* p) { __m256d r; __asm__("vbroadcastsd (%1),%0" : "=x"(r) : "r"(p) : "memory"); return r; }
__AIR_X86_I __m128d _mm256_castpd256_pd128(__m256d a) { __m128d r; __builtin_memcpy(&r,&a,16);return r; }
__AIR_X86_I __m256d _mm256_castpd128_pd256(__m128d a) { __m256d r={0}; __builtin_memcpy(&r,&a,16);return r; }
#define _mm256_extractf128_pd(A,I) ({ (void)__builtin_air_x86_require(32); __m256d __air_a=(A); __m128d __air_r; __asm__("vextractf128 %2,%1,%0": "=x"(__air_r): "x"(__air_a),"i"(I)); __air_r; })
#define _mm256_insertf128_pd(A,B,I) ({ (void)__builtin_air_x86_require(32); __m256d __air_a=(A); __m128d __air_b=(B); __asm__("vinsertf128 %2,%1,%0,%0": "+x"(__air_a): "x"(__air_b),"i"(I)); __air_a; })
__AIR_X86_I __m256 _mm256_castpd_ps(__m256d a) { return (__m256)a; }
__AIR_X86_I __m256i _mm256_castpd_si256(__m256d a) { return (__m256i)a; }
#if defined(__AVX2__)
__AIR_X86_I __m256i _mm256_setzero_si256(void) { return (__m256i)__builtin_air_vec_splat(32, 0LL); }
__AIR_X86_I __m256i _mm256_load_si256(__m256i const* p) { return __builtin_air_vec_load(1, 32, p); }
__AIR_X86_I __m256i _mm256_loadu_si256(__m256i_u const* p) { return __builtin_air_vec_load(0, 32, p); }
__AIR_X86_I void _mm256_store_si256(__m256i* p, __m256i a) { __builtin_air_vec_store(1, p, a); }
__AIR_X86_I void _mm256_storeu_si256(__m256i_u* p, __m256i a) { __builtin_air_vec_store(0, p, a); }
#else
__AIR_X86_I __m256i _mm256_setzero_si256(void) { return (__m256i){0}; }
__AIR_X86_I __m256i _mm256_load_si256(__m256i const* p) { __m256i r; __asm__("vmovdqa (%1),%0" : "=x"(r) : "r"(p) : "memory"); return r; }
__AIR_X86_I __m256i _mm256_loadu_si256(__m256i_u const* p) { __m256i r; __asm__("vmovdqu (%1),%0" : "=x"(r) : "r"(p) : "memory"); return r; }
__AIR_X86_I void _mm256_store_si256(__m256i* p, __m256i a) { __asm__ __volatile__("vmovdqa %1,(%0)" :: "r"(p),"x"(a) : "memory"); }
__AIR_X86_I void _mm256_storeu_si256(__m256i_u* p, __m256i a) { __asm__ __volatile__("vmovdqu %1,(%0)" :: "r"(p),"x"(a) : "memory"); }
#endif
__AIR_X86_I void _mm256_stream_si256(__m256i* p, __m256i a) { __asm__ __volatile__("vmovntdq %1,(%0)" :: "r"(p),"x"(a) : "memory"); }
__AIR_X86_I __m128i _mm256_castsi256_si128(__m256i a) { __m128i r; __builtin_memcpy(&r,&a,16);return r; }
__AIR_X86_I __m256i _mm256_castsi128_si256(__m128i a) { __m256i r={0}; __builtin_memcpy(&r,&a,16);return r; }
#define _mm256_extractf128_si256(A,I) ({ (void)__builtin_air_x86_require(32); __m256i __air_a=(A); __m128i __air_r; __asm__("vextractf128 %2,%1,%0": "=x"(__air_r): "x"(__air_a),"i"(I)); __air_r; })
#define _mm256_insertf128_si256(A,B,I) ({ (void)__builtin_air_x86_require(32); __m256i __air_a=(A); __m128i __air_b=(B); __asm__("vinsertf128 %2,%1,%0,%0": "+x"(__air_a): "x"(__air_b),"i"(I)); __air_a; })
__AIR_X86_I __m256 _mm256_castsi256_ps(__m256i a) { return (__m256)a; }
__AIR_X86_I __m256d _mm256_castsi256_pd(__m256i a) { return (__m256d)a; }
__AIR_X86_I __m256d _mm256_cvtepi32_pd(__m128i x) { __m256d r; __asm__("vcvtdq2pd %1,%0" : "=x"(r) : "x"(x));return r; }
__AIR_X86_I __m256 _mm256_cvtepi32_ps(__m256i x) { __m256 r; __asm__("vcvtdq2ps %1,%0" : "=x"(r) : "x"(x));return r; }
__AIR_X86_I __m128i _mm256_cvtpd_epi32(__m256d x) { __m128i r; __asm__("vcvtpd2dq %1,%0" : "=x"(r) : "x"(x));return r; }
__AIR_X86_I __m128i _mm256_cvttpd_epi32(__m256d x) { __m128i r; __asm__("vcvttpd2dq %1,%0" : "=x"(r) : "x"(x));return r; }
__AIR_X86_I __m128 _mm256_cvtpd_ps(__m256d x) { __m128 r; __asm__("vcvtpd2ps %1,%0" : "=x"(r) : "x"(x));return r; }
__AIR_X86_I __m256i _mm256_cvtps_epi32(__m256 x) { __m256i r; __asm__("vcvtps2dq %1,%0" : "=x"(r) : "x"(x));return r; }
__AIR_X86_I __m256i _mm256_cvttps_epi32(__m256 x) { __m256i r; __asm__("vcvttps2dq %1,%0" : "=x"(r) : "x"(x));return r; }
__AIR_X86_I __m256d _mm256_cvtps_pd(__m128 x) { __m256d r; __asm__("vcvtps2pd %1,%0" : "=x"(r) : "x"(x));return r; }
typedef char __air_v32i8 __attribute__((__vector_size__(32)));
__AIR_X86_I __m256i _mm256_set_epi8(char e31, char e30, char e29, char e28, char e27, char e26, char e25, char e24, char e23, char e22, char e21, char e20, char e19, char e18, char e17, char e16, char e15, char e14, char e13, char e12, char e11, char e10, char e9, char e8, char e7, char e6, char e5, char e4, char e3, char e2, char e1, char e0) { return (__m256i)(__air_v32i8){e0,e1,e2,e3,e4,e5,e6,e7,e8,e9,e10,e11,e12,e13,e14,e15,e16,e17,e18,e19,e20,e21,e22,e23,e24,e25,e26,e27,e28,e29,e30,e31}; }
__AIR_X86_I __m256i _mm256_setr_epi8(char e0, char e1, char e2, char e3, char e4, char e5, char e6, char e7, char e8, char e9, char e10, char e11, char e12, char e13, char e14, char e15, char e16, char e17, char e18, char e19, char e20, char e21, char e22, char e23, char e24, char e25, char e26, char e27, char e28, char e29, char e30, char e31) { return (__m256i)(__air_v32i8){e0,e1,e2,e3,e4,e5,e6,e7,e8,e9,e10,e11,e12,e13,e14,e15,e16,e17,e18,e19,e20,e21,e22,e23,e24,e25,e26,e27,e28,e29,e30,e31}; }
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_set1_epi8(char a) { return (__m256i)__builtin_air_vec_splat(32, a); }
#else
__AIR_X86_I __m256i _mm256_set1_epi8(char a) { return (__m256i)(__air_v32i8){a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a}; }
#endif
typedef short __air_v16i16 __attribute__((__vector_size__(32)));
__AIR_X86_I __m256i _mm256_set_epi16(short e15, short e14, short e13, short e12, short e11, short e10, short e9, short e8, short e7, short e6, short e5, short e4, short e3, short e2, short e1, short e0) { return (__m256i)(__air_v16i16){e0,e1,e2,e3,e4,e5,e6,e7,e8,e9,e10,e11,e12,e13,e14,e15}; }
__AIR_X86_I __m256i _mm256_setr_epi16(short e0, short e1, short e2, short e3, short e4, short e5, short e6, short e7, short e8, short e9, short e10, short e11, short e12, short e13, short e14, short e15) { return (__m256i)(__air_v16i16){e0,e1,e2,e3,e4,e5,e6,e7,e8,e9,e10,e11,e12,e13,e14,e15}; }
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_set1_epi16(short a) { return (__m256i)__builtin_air_vec_splat(32, a); }
#else
__AIR_X86_I __m256i _mm256_set1_epi16(short a) { return (__m256i)(__air_v16i16){a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a}; }
#endif
typedef int __air_v8i32 __attribute__((__vector_size__(32)));
__AIR_X86_I __m256i _mm256_set_epi32(int e7, int e6, int e5, int e4, int e3, int e2, int e1, int e0) { return (__m256i)(__air_v8i32){e0,e1,e2,e3,e4,e5,e6,e7}; }
__AIR_X86_I __m256i _mm256_setr_epi32(int e0, int e1, int e2, int e3, int e4, int e5, int e6, int e7) { return (__m256i)(__air_v8i32){e0,e1,e2,e3,e4,e5,e6,e7}; }
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_set1_epi32(int a) { return (__m256i)__builtin_air_vec_splat(32, a); }
#else
__AIR_X86_I __m256i _mm256_set1_epi32(int a) { return (__m256i)(__air_v8i32){a,a,a,a,a,a,a,a}; }
#endif
typedef long long __air_v4i64 __attribute__((__vector_size__(32)));
__AIR_X86_I __m256i _mm256_set_epi64x(long long e3, long long e2, long long e1, long long e0) { return (__m256i)(__air_v4i64){e0,e1,e2,e3}; }
__AIR_X86_I __m256i _mm256_setr_epi64x(long long e0, long long e1, long long e2, long long e3) { return (__m256i)(__air_v4i64){e0,e1,e2,e3}; }
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_set1_epi64x(long long a) { return (__m256i)__builtin_air_vec_splat(32, a); }
#else
__AIR_X86_I __m256i _mm256_set1_epi64x(long long a) { return (__m256i)(__air_v4i64){a,a,a,a}; }
#endif
#ifdef __AIR_NATIVE_AVX2_SHUFFLES
/* Function-like macros keep the original functions addressable. Each
   input occurs once, with the same lane conversion as the inline wrapper. */
#define _mm256_set_epi8(v31,v30,v29,v28,v27,v26,v25,v24,v23,v22,v21,v20,v19,v18,v17,v16,v15,v14,v13,v12,v11,v10,v9,v8,v7,v6,v5,v4,v3,v2,v1,v0) \
  ((__m256i)__builtin_air_vec_pack_lanes((__air_v32i8){(v0),(v1),(v2),(v3),(v4),(v5),(v6),(v7),(v8),(v9),(v10),(v11),(v12),(v13),(v14),(v15),(v16),(v17),(v18),(v19),(v20),(v21),(v22),(v23),(v24),(v25),(v26),(v27),(v28),(v29),(v30),(v31)}))
#define _mm256_setr_epi8(v0,v1,v2,v3,v4,v5,v6,v7,v8,v9,v10,v11,v12,v13,v14,v15,v16,v17,v18,v19,v20,v21,v22,v23,v24,v25,v26,v27,v28,v29,v30,v31) \
  ((__m256i)__builtin_air_vec_pack_lanes((__air_v32i8){(v0),(v1),(v2),(v3),(v4),(v5),(v6),(v7),(v8),(v9),(v10),(v11),(v12),(v13),(v14),(v15),(v16),(v17),(v18),(v19),(v20),(v21),(v22),(v23),(v24),(v25),(v26),(v27),(v28),(v29),(v30),(v31)}))
#define _mm256_set_epi16(v15,v14,v13,v12,v11,v10,v9,v8,v7,v6,v5,v4,v3,v2,v1,v0) \
  ((__m256i)__builtin_air_vec_pack_lanes((__air_v16i16){(v0),(v1),(v2),(v3),(v4),(v5),(v6),(v7),(v8),(v9),(v10),(v11),(v12),(v13),(v14),(v15)}))
#define _mm256_setr_epi16(v0,v1,v2,v3,v4,v5,v6,v7,v8,v9,v10,v11,v12,v13,v14,v15) \
  ((__m256i)__builtin_air_vec_pack_lanes((__air_v16i16){(v0),(v1),(v2),(v3),(v4),(v5),(v6),(v7),(v8),(v9),(v10),(v11),(v12),(v13),(v14),(v15)}))
#define _mm256_set_epi32(v7,v6,v5,v4,v3,v2,v1,v0) \
  ((__m256i)__builtin_air_vec_pack_lanes((__air_v8i32){(v0),(v1),(v2),(v3),(v4),(v5),(v6),(v7)}))
#define _mm256_setr_epi32(v0,v1,v2,v3,v4,v5,v6,v7) \
  ((__m256i)__builtin_air_vec_pack_lanes((__air_v8i32){(v0),(v1),(v2),(v3),(v4),(v5),(v6),(v7)}))
#define _mm256_set_epi64x(v3,v2,v1,v0) \
  ((__m256i)__builtin_air_vec_pack_lanes((__air_v4i64){(v0),(v1),(v2),(v3)}))
#define _mm256_setr_epi64x(v0,v1,v2,v3) \
  ((__m256i)__builtin_air_vec_pack_lanes((__air_v4i64){(v0),(v1),(v2),(v3)}))
#endif
__AIR_X86_I __m128 _mm_broadcast_ss(float const* p) { __m128 r; __asm__("vbroadcastss (%1),%0" : "=x"(r) : "r"(p) : "memory"); return r; }
__AIR_X86_I __m128d _mm_loaddup_pd(double const* p) { return _mm_load1_pd(p); }
__AIR_X86_I __m128i _mm_lddqu_si128(__m128i const* p) { __m128i r; __asm__("vlddqu (%1),%0" : "=x"(r) : "r"(p) : "memory"); return r; }
__AIR_X86_I __m128 _mm_ceil_ss(__m128 a, __m128 b) { __asm__("vroundss $2,%1,%0,%0": "+x"(a): "x"(b)); return a; }
__AIR_X86_I __m128 _mm_floor_ss(__m128 a, __m128 b) { __asm__("vroundss $1,%1,%0,%0": "+x"(a): "x"(b)); return a; }
__AIR_X86_I __m128d _mm_ceil_sd(__m128d a, __m128d b) { __asm__("vroundsd $2,%1,%0,%0": "+x"(a): "x"(b)); return a; }
__AIR_X86_I __m128d _mm_floor_sd(__m128d a, __m128d b) { __asm__("vroundsd $1,%1,%0,%0": "+x"(a): "x"(b)); return a; }
__AIR_X86_I int _mm_testc_si128(__m128i a, __m128i b) { unsigned char r; __asm__("vptest %2,%1; setc %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_testz_si128(__m128i a, __m128i b) { unsigned char r; __asm__("vptest %2,%1; setz %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_testnzc_si128(__m128i a, __m128i b) { unsigned char r; __asm__("vptest %2,%1; seta %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm256_testc_si256(__m256i a, __m256i b) { unsigned char r; __asm__("vptest %2,%1; setc %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm256_testz_si256(__m256i a, __m256i b) { unsigned char r; __asm__("vptest %2,%1; setz %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm256_testnzc_si256(__m256i a, __m256i b) { unsigned char r; __asm__("vptest %2,%1; seta %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_test_all_ones(__m128i a) { return _mm_testc_si128(a,_mm_set1_epi32(-1)); }
#define _mm_test_all_zeros _mm_testz_si128
#define _mm_test_mix_ones_zeros _mm_testnzc_si128
#pragma GCC push_options
#pragma GCC target("no-sse3,avx2")
#if defined(__AVX2__)
#define _SIDD_UBYTE_OPS 0
#define _SIDD_UWORD_OPS 1
#define _SIDD_SBYTE_OPS 2
#define _SIDD_SWORD_OPS 3
#define _SIDD_CMP_EQUAL_ANY 0
#define _SIDD_CMP_RANGES 4
#define _SIDD_CMP_EQUAL_EACH 8
#define _SIDD_CMP_EQUAL_ORDERED 12
#define _SIDD_POSITIVE_POLARITY 0
#define _SIDD_NEGATIVE_POLARITY 16
#define _SIDD_MASKED_POSITIVE_POLARITY 32
#define _SIDD_MASKED_NEGATIVE_POLARITY 48
#define _SIDD_LEAST_SIGNIFICANT 0
#define _SIDD_MOST_SIGNIFICANT 64
#define _SIDD_BIT_MASK 0
#define _SIDD_UNIT_MASK 64
__AIR_X86_I __m128i _mm_abs_epi8(__m128i a) { __m128i r; __asm__("vpabsb %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_min_epi8(__m128i a, __m128i b) { __asm__("vpminsb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_max_epi8(__m128i a, __m128i b) { __asm__("vpmaxsb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_sign_epi8(__m128i a, __m128i b) { __asm__("vpsignb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_cvtepi8_epi16(__m128i a) { __m128i r; __asm__("vpmovsxbw %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_cvtepu8_epi16(__m128i a) { __m128i r; __asm__("vpmovzxbw %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_cvtepi8_epi32(__m128i a) { __m128i r; __asm__("vpmovsxbd %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_cvtepu8_epi32(__m128i a) { __m128i r; __asm__("vpmovzxbd %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_cvtepi8_epi64(__m128i a) { __m128i r; __asm__("vpmovsxbq %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_cvtepu8_epi64(__m128i a) { __m128i r; __asm__("vpmovzxbq %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_broadcastb_epi8(__m128i a) { __m128i r; __asm__("vpbroadcastb %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_abs_epi16(__m128i a) { __m128i r; __asm__("vpabsw %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_min_epu16(__m128i a, __m128i b) { __asm__("vpminuw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_max_epu16(__m128i a, __m128i b) { __asm__("vpmaxuw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_sign_epi16(__m128i a, __m128i b) { __asm__("vpsignw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_cvtepi16_epi32(__m128i a) { __m128i r; __asm__("vpmovsxwd %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_cvtepu16_epi32(__m128i a) { __m128i r; __asm__("vpmovzxwd %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_cvtepi16_epi64(__m128i a) { __m128i r; __asm__("vpmovsxwq %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_cvtepu16_epi64(__m128i a) { __m128i r; __asm__("vpmovzxwq %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_hadd_epi16(__m128i a, __m128i b) { __asm__("vphaddw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_hsub_epi16(__m128i a, __m128i b) { __asm__("vphsubw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_hadds_epi16(__m128i a, __m128i b) { __asm__("vphaddsw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_hsubs_epi16(__m128i a, __m128i b) { __asm__("vphsubsw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_broadcastw_epi16(__m128i a) { __m128i r; __asm__("vpbroadcastw %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_abs_epi32(__m128i a) { __m128i r; __asm__("vpabsd %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_min_epi32(__m128i a, __m128i b) { __asm__("vpminsd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_max_epi32(__m128i a, __m128i b) { __asm__("vpmaxsd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_min_epu32(__m128i a, __m128i b) { __asm__("vpminud %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_max_epu32(__m128i a, __m128i b) { __asm__("vpmaxud %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_sign_epi32(__m128i a, __m128i b) { __asm__("vpsignd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_cvtepi32_epi64(__m128i a) { __m128i r; __asm__("vpmovsxdq %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_cvtepu32_epi64(__m128i a) { __m128i r; __asm__("vpmovzxdq %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_hadd_epi32(__m128i a, __m128i b) { __asm__("vphaddd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_hsub_epi32(__m128i a, __m128i b) { __asm__("vphsubd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_broadcastd_epi32(__m128i a) { __m128i r; __asm__("vpbroadcastd %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_maskload_epi32(int const* p, __m128i m) { __m128i a; __asm__("vpmaskmovd (%1),%2,%0" : "=x"(a) : "r"(p),"x"(m) : "memory"); return a; }
__AIR_X86_I void _mm_maskstore_epi32(int* p, __m128i m, __m128i a) { __asm__ __volatile__("vpmaskmovd %2,%1,(%0)" :: "r"(p),"x"(m),"x"(a) : "memory"); }
__AIR_X86_I __m128i _mm_cmpeq_epi64(__m128i a, __m128i b) { __asm__("vpcmpeqq %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_cmpgt_epi64(__m128i a, __m128i b) { __asm__("vpcmpgtq %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_broadcastq_epi64(__m128i a) { __m128i r; __asm__("vpbroadcastq %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_maskload_epi64(long long const* p, __m128i m) { __m128i a; __asm__("vpmaskmovq (%1),%2,%0" : "=x"(a) : "r"(p),"x"(m) : "memory"); return a; }
__AIR_X86_I void _mm_maskstore_epi64(long long* p, __m128i m, __m128i a) { __asm__ __volatile__("vpmaskmovq %2,%1,(%0)" :: "r"(p),"x"(m),"x"(a) : "memory"); }
__AIR_X86_I __m128i _mm_maddubs_epi16(__m128i a, __m128i b) { __asm__("vpmaddubsw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_mulhrs_epi16(__m128i a, __m128i b) { __asm__("vpmulhrsw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_mullo_epi32(__m128i a, __m128i b) { __asm__("vpmulld %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_mul_epi32(__m128i a, __m128i b) { __asm__("vpmuldq %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_packus_epi32(__m128i a, __m128i b) { __asm__("vpackusdw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_shuffle_epi8(__m128i a, __m128i b) { __asm__("vpshufb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_srav_epi32(__m128i a, __m128i b) { __asm__("vpsravd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_blendv_epi8(__m128i a, __m128i b, __m128i mask) { __asm__("vpblendvb %2,%1,%0,%0" : "+x"(a) : "m"(b),"x"(mask)); return a; }
__AIR_X86_I __m128i _mm_stream_load_si128(__m128i const* p) { __m128i r; __asm__("vmovntdqa (%1),%0" : "=x"(r) : "r"(p) : "memory"); return r; }
__AIR_X86_I __m128 _mm_broadcastss_ps(__m128 a) { __m128 r; __asm__("vbroadcastss %1,%0" : "=x"(r) : "x"(a)); return r; }
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_and_si256(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_and(a, b); }
#else
__AIR_X86_I __m256i _mm256_and_si256(__m256i a, __m256i b) { __asm__("vpand %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_andnot_si256(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_andnot(a, b); }
#else
__AIR_X86_I __m256i _mm256_andnot_si256(__m256i a, __m256i b) { __asm__("vpandn %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_or_si256(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_or(a, b); }
#else
__AIR_X86_I __m256i _mm256_or_si256(__m256i a, __m256i b) { __asm__("vpor %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_xor_si256(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_xor(a, b); }
#else
__AIR_X86_I __m256i _mm256_xor_si256(__m256i a, __m256i b) { __asm__("vpxor %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I int _mm256_movemask_epi8(__m256i a) { return __builtin_air_vec_movemask8(a); }
#else
__AIR_X86_I int _mm256_movemask_epi8(__m256i a) { int r; __asm__("vpmovmskb %1,%k0" : "=r"(r) : "x"(a)); return r; }
#endif
__AIR_X86_I __m256i _mm256_abs_epi8(__m256i a) { __m256i r; __asm__("vpabsb %1,%0" : "=x"(r) : "x"(a)); return r; }
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_cmpeq_epi8(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_ieq((__air_v32i8)a, (__air_v32i8)b); }
#else
__AIR_X86_I __m256i _mm256_cmpeq_epi8(__m256i a, __m256i b) { __asm__("vpcmpeqb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_cmpgt_epi8(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_isgt((__air_v32i8)a, (__air_v32i8)b); }
#else
__AIR_X86_I __m256i _mm256_cmpgt_epi8(__m256i a, __m256i b) { __asm__("vpcmpgtb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_add_epi8(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_iadd((__air_v32i8)a, (__air_v32i8)b); }
#else
__AIR_X86_I __m256i _mm256_add_epi8(__m256i a, __m256i b) { __asm__("vpaddb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_sub_epi8(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_isub((__air_v32i8)a, (__air_v32i8)b); }
#else
__AIR_X86_I __m256i _mm256_sub_epi8(__m256i a, __m256i b) { __asm__("vpsubb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
__AIR_X86_I __m256i _mm256_unpackhi_epi8(__m256i a, __m256i b) { __asm__("vpunpckhbw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_unpacklo_epi8(__m256i a, __m256i b) { __asm__("vpunpcklbw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_adds_epi8(__m256i a, __m256i b) { __asm__("vpaddsb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_adds_epu8(__m256i a, __m256i b) { __asm__("vpaddusb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_subs_epi8(__m256i a, __m256i b) { __asm__("vpsubsb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_subs_epu8(__m256i a, __m256i b) { __asm__("vpsubusb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_avg_epu8(__m256i a, __m256i b) { __asm__("vpavgb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_min_epi8(__m256i a, __m256i b) { __asm__("vpminsb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_max_epi8(__m256i a, __m256i b) { __asm__("vpmaxsb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_min_epu8(__m256i a, __m256i b) { __asm__("vpminub %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_max_epu8(__m256i a, __m256i b) { __asm__("vpmaxub %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_sign_epi8(__m256i a, __m256i b) { __asm__("vpsignb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_cvtepi8_epi16(__m128i a) { __m256i r; __asm__("vpmovsxbw %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256i _mm256_cvtepu8_epi16(__m128i a) { __m256i r; __asm__("vpmovzxbw %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256i _mm256_cvtepi8_epi32(__m128i a) { __m256i r; __asm__("vpmovsxbd %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256i _mm256_cvtepu8_epi32(__m128i a) { __m256i r; __asm__("vpmovzxbd %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256i _mm256_cvtepi8_epi64(__m128i a) { __m256i r; __asm__("vpmovsxbq %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256i _mm256_cvtepu8_epi64(__m128i a) { __m256i r; __asm__("vpmovzxbq %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256i _mm256_broadcastb_epi8(__m128i a) { __m256i r; __asm__("vpbroadcastb %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256i _mm256_abs_epi16(__m256i a) { __m256i r; __asm__("vpabsw %1,%0" : "=x"(r) : "x"(a)); return r; }
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_cmpeq_epi16(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_ieq((__air_v16i16)a, (__air_v16i16)b); }
#else
__AIR_X86_I __m256i _mm256_cmpeq_epi16(__m256i a, __m256i b) { __asm__("vpcmpeqw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_cmpgt_epi16(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_isgt((__air_v16i16)a, (__air_v16i16)b); }
#else
__AIR_X86_I __m256i _mm256_cmpgt_epi16(__m256i a, __m256i b) { __asm__("vpcmpgtw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_add_epi16(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_iadd((__air_v16i16)a, (__air_v16i16)b); }
#else
__AIR_X86_I __m256i _mm256_add_epi16(__m256i a, __m256i b) { __asm__("vpaddw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_sub_epi16(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_isub((__air_v16i16)a, (__air_v16i16)b); }
#else
__AIR_X86_I __m256i _mm256_sub_epi16(__m256i a, __m256i b) { __asm__("vpsubw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
__AIR_X86_I __m256i _mm256_unpackhi_epi16(__m256i a, __m256i b) { __asm__("vpunpckhwd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_unpacklo_epi16(__m256i a, __m256i b) { __asm__("vpunpcklwd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_adds_epi16(__m256i a, __m256i b) { __asm__("vpaddsw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_adds_epu16(__m256i a, __m256i b) { __asm__("vpaddusw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_subs_epi16(__m256i a, __m256i b) { __asm__("vpsubsw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_subs_epu16(__m256i a, __m256i b) { __asm__("vpsubusw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_avg_epu16(__m256i a, __m256i b) { __asm__("vpavgw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_sll_epi16(__m256i a, __m128i count) { __asm__("vpsllw %1,%0,%0" : "+x"(a) : "x"(count));return a; }
__AIR_X86_I __m256i _mm256_srl_epi16(__m256i a, __m128i count) { __asm__("vpsrlw %1,%0,%0" : "+x"(a) : "x"(count));return a; }
__AIR_X86_I __m256i _mm256_sra_epi16(__m256i a, __m128i count) { __asm__("vpsraw %1,%0,%0" : "+x"(a) : "x"(count));return a; }
__AIR_X86_I __m256i _mm256_min_epi16(__m256i a, __m256i b) { __asm__("vpminsw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_max_epi16(__m256i a, __m256i b) { __asm__("vpmaxsw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_min_epu16(__m256i a, __m256i b) { __asm__("vpminuw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_max_epu16(__m256i a, __m256i b) { __asm__("vpmaxuw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_sign_epi16(__m256i a, __m256i b) { __asm__("vpsignw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_cvtepi16_epi32(__m128i a) { __m256i r; __asm__("vpmovsxwd %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256i _mm256_cvtepu16_epi32(__m128i a) { __m256i r; __asm__("vpmovzxwd %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256i _mm256_cvtepi16_epi64(__m128i a) { __m256i r; __asm__("vpmovsxwq %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256i _mm256_cvtepu16_epi64(__m128i a) { __m256i r; __asm__("vpmovzxwq %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256i _mm256_hadd_epi16(__m256i a, __m256i b) { __asm__("vphaddw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_hsub_epi16(__m256i a, __m256i b) { __asm__("vphsubw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_hadds_epi16(__m256i a, __m256i b) { __asm__("vphaddsw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_hsubs_epi16(__m256i a, __m256i b) { __asm__("vphsubsw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_broadcastw_epi16(__m128i a) { __m256i r; __asm__("vpbroadcastw %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256i _mm256_abs_epi32(__m256i a) { __m256i r; __asm__("vpabsd %1,%0" : "=x"(r) : "x"(a)); return r; }
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_cmpeq_epi32(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_ieq((__air_v8i32)a, (__air_v8i32)b); }
#else
__AIR_X86_I __m256i _mm256_cmpeq_epi32(__m256i a, __m256i b) { __asm__("vpcmpeqd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_cmpgt_epi32(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_isgt((__air_v8i32)a, (__air_v8i32)b); }
#else
__AIR_X86_I __m256i _mm256_cmpgt_epi32(__m256i a, __m256i b) { __asm__("vpcmpgtd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_add_epi32(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_iadd((__air_v8i32)a, (__air_v8i32)b); }
#else
__AIR_X86_I __m256i _mm256_add_epi32(__m256i a, __m256i b) { __asm__("vpaddd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_sub_epi32(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_isub((__air_v8i32)a, (__air_v8i32)b); }
#else
__AIR_X86_I __m256i _mm256_sub_epi32(__m256i a, __m256i b) { __asm__("vpsubd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
__AIR_X86_I __m256i _mm256_unpackhi_epi32(__m256i a, __m256i b) { __asm__("vpunpckhdq %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_unpacklo_epi32(__m256i a, __m256i b) { __asm__("vpunpckldq %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_sll_epi32(__m256i a, __m128i count) { __asm__("vpslld %1,%0,%0" : "+x"(a) : "x"(count));return a; }
__AIR_X86_I __m256i _mm256_srl_epi32(__m256i a, __m128i count) { __asm__("vpsrld %1,%0,%0" : "+x"(a) : "x"(count));return a; }
__AIR_X86_I __m256i _mm256_sra_epi32(__m256i a, __m128i count) { __asm__("vpsrad %1,%0,%0" : "+x"(a) : "x"(count));return a; }
__AIR_X86_I __m256i _mm256_min_epi32(__m256i a, __m256i b) { __asm__("vpminsd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_max_epi32(__m256i a, __m256i b) { __asm__("vpmaxsd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_min_epu32(__m256i a, __m256i b) { __asm__("vpminud %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_max_epu32(__m256i a, __m256i b) { __asm__("vpmaxud %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_sign_epi32(__m256i a, __m256i b) { __asm__("vpsignd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_cvtepi32_epi64(__m128i a) { __m256i r; __asm__("vpmovsxdq %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256i _mm256_cvtepu32_epi64(__m128i a) { __m256i r; __asm__("vpmovzxdq %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256i _mm256_hadd_epi32(__m256i a, __m256i b) { __asm__("vphaddd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_hsub_epi32(__m256i a, __m256i b) { __asm__("vphsubd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_broadcastd_epi32(__m128i a) { __m256i r; __asm__("vpbroadcastd %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256i _mm256_maskload_epi32(int const* p, __m256i m) { __m256i a; __asm__("vpmaskmovd (%1),%2,%0" : "=x"(a) : "r"(p),"x"(m) : "memory"); return a; }
__AIR_X86_I void _mm256_maskstore_epi32(int* p, __m256i m, __m256i a) { __asm__ __volatile__("vpmaskmovd %2,%1,(%0)" :: "r"(p),"x"(m),"x"(a) : "memory"); }
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_cmpeq_epi64(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_ieq((__air_v4i64)a, (__air_v4i64)b); }
#else
__AIR_X86_I __m256i _mm256_cmpeq_epi64(__m256i a, __m256i b) { __asm__("vpcmpeqq %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_cmpgt_epi64(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_isgt((__air_v4i64)a, (__air_v4i64)b); }
#else
__AIR_X86_I __m256i _mm256_cmpgt_epi64(__m256i a, __m256i b) { __asm__("vpcmpgtq %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_add_epi64(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_iadd((__air_v4i64)a, (__air_v4i64)b); }
#else
__AIR_X86_I __m256i _mm256_add_epi64(__m256i a, __m256i b) { __asm__("vpaddq %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
#ifdef __AIR_NATIVE_AVX2_INT_INTRINSICS
__AIR_X86_I __m256i _mm256_sub_epi64(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_isub((__air_v4i64)a, (__air_v4i64)b); }
#else
__AIR_X86_I __m256i _mm256_sub_epi64(__m256i a, __m256i b) { __asm__("vpsubq %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
__AIR_X86_I __m256i _mm256_unpackhi_epi64(__m256i a, __m256i b) { __asm__("vpunpckhqdq %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_unpacklo_epi64(__m256i a, __m256i b) { __asm__("vpunpcklqdq %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_sll_epi64(__m256i a, __m128i count) { __asm__("vpsllq %1,%0,%0" : "+x"(a) : "x"(count));return a; }
__AIR_X86_I __m256i _mm256_srl_epi64(__m256i a, __m128i count) { __asm__("vpsrlq %1,%0,%0" : "+x"(a) : "x"(count));return a; }
__AIR_X86_I __m256i _mm256_broadcastq_epi64(__m128i a) { __m256i r; __asm__("vpbroadcastq %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256i _mm256_maskload_epi64(long long const* p, __m256i m) { __m256i a; __asm__("vpmaskmovq (%1),%2,%0" : "=x"(a) : "r"(p),"x"(m) : "memory"); return a; }
__AIR_X86_I void _mm256_maskstore_epi64(long long* p, __m256i m, __m256i a) { __asm__ __volatile__("vpmaskmovq %2,%1,(%0)" :: "r"(p),"x"(m),"x"(a) : "memory"); }
__AIR_X86_I __m256i _mm256_maddubs_epi16(__m256i a, __m256i b) { __asm__("vpmaddubsw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_mulhrs_epi16(__m256i a, __m256i b) { __asm__("vpmulhrsw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_mullo_epi32(__m256i a, __m256i b) { __asm__("vpmulld %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_mul_epi32(__m256i a, __m256i b) { __asm__("vpmuldq %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_packus_epi32(__m256i a, __m256i b) { __asm__("vpackusdw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#ifdef __AIR_NATIVE_AVX2_SHUFFLES
__AIR_X86_I __m256i _mm256_shuffle_epi8(__m256i a, __m256i b) { return (__m256i)__builtin_air_vec_shuffle_bytes((__air_v32i8)a,(__air_v32i8)b); }
#else
__AIR_X86_I __m256i _mm256_shuffle_epi8(__m256i a, __m256i b) { __asm__("vpshufb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
#endif
__AIR_X86_I __m256i _mm256_srav_epi32(__m256i a, __m256i b) { __asm__("vpsravd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_madd_epi16(__m256i a, __m256i b) { __asm__("vpmaddwd %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_mul_epu32(__m256i a, __m256i b) { __asm__("vpmuludq %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_mulhi_epi16(__m256i a, __m256i b) { __asm__("vpmulhw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_mulhi_epu16(__m256i a, __m256i b) { __asm__("vpmulhuw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_mullo_epi16(__m256i a, __m256i b) { __asm__("vpmullw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_packs_epi16(__m256i a, __m256i b) { __asm__("vpacksswb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_packs_epi32(__m256i a, __m256i b) { __asm__("vpackssdw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_packus_epi16(__m256i a, __m256i b) { __asm__("vpackuswb %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_sad_epu8(__m256i a, __m256i b) { __asm__("vpsadbw %1,%0,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m256i _mm256_blendv_epi8(__m256i a, __m256i b, __m256i mask) { __asm__("vpblendvb %2,%1,%0,%0" : "+x"(a) : "m"(b),"x"(mask)); return a; }
__AIR_X86_I __m256i _mm256_stream_load_si256(__m256i const* p) { __m256i r; __asm__("vmovntdqa (%1),%0" : "=x"(r) : "r"(p) : "memory"); return r; }
__AIR_X86_I __m256 _mm256_broadcastss_ps(__m128 a) { __m256 r; __asm__("vbroadcastss %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256d _mm256_broadcastsd_pd(__m128d a) { __m256d r; __asm__("vbroadcastsd %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_minpos_epu16(__m128i a) { __m128i r; __asm__("vphminposuw %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m256i _mm256_permutevar8x32_epi32(__m256i a, __m256i idx) { __asm__("vpermd %0,%1,%0" : "+x"(a) : "x"(idx));return a; }
__AIR_X86_I __m256 _mm256_permutevar8x32_ps(__m256 a, __m256i idx) { __asm__("vpermps %0,%1,%0" : "+x"(a) : "x"(idx));return a; }
#endif /* __AVX2__ */
#pragma GCC pop_options
#pragma GCC push_options
#pragma GCC target("no-sse3,fma")
#if defined(__FMA__)
__AIR_X86_I __m128 _mm_fmadd_ps(__m128 a, __m128 b, __m128 c) { __asm__("vfmadd213ps %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128 _mm_fmsub_ps(__m128 a, __m128 b, __m128 c) { __asm__("vfmsub213ps %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128 _mm_fnmadd_ps(__m128 a, __m128 b, __m128 c) { __asm__("vfnmadd213ps %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128 _mm_fnmsub_ps(__m128 a, __m128 b, __m128 c) { __asm__("vfnmsub213ps %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128 _mm_fmaddsub_ps(__m128 a, __m128 b, __m128 c) { __asm__("vfmaddsub213ps %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128 _mm_fmsubadd_ps(__m128 a, __m128 b, __m128 c) { __asm__("vfmsubadd213ps %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128d _mm_fmadd_pd(__m128d a, __m128d b, __m128d c) { __asm__("vfmadd213pd %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128d _mm_fmsub_pd(__m128d a, __m128d b, __m128d c) { __asm__("vfmsub213pd %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128d _mm_fnmadd_pd(__m128d a, __m128d b, __m128d c) { __asm__("vfnmadd213pd %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128d _mm_fnmsub_pd(__m128d a, __m128d b, __m128d c) { __asm__("vfnmsub213pd %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128d _mm_fmaddsub_pd(__m128d a, __m128d b, __m128d c) { __asm__("vfmaddsub213pd %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128d _mm_fmsubadd_pd(__m128d a, __m128d b, __m128d c) { __asm__("vfmsubadd213pd %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128 _mm_fmadd_ss(__m128 a, __m128 b, __m128 c) { __asm__("vfmadd213ss %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128 _mm_fmsub_ss(__m128 a, __m128 b, __m128 c) { __asm__("vfmsub213ss %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128 _mm_fnmadd_ss(__m128 a, __m128 b, __m128 c) { __asm__("vfnmadd213ss %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128 _mm_fnmsub_ss(__m128 a, __m128 b, __m128 c) { __asm__("vfnmsub213ss %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128d _mm_fmadd_sd(__m128d a, __m128d b, __m128d c) { __asm__("vfmadd213sd %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128d _mm_fmsub_sd(__m128d a, __m128d b, __m128d c) { __asm__("vfmsub213sd %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128d _mm_fnmadd_sd(__m128d a, __m128d b, __m128d c) { __asm__("vfnmadd213sd %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m128d _mm_fnmsub_sd(__m128d a, __m128d b, __m128d c) { __asm__("vfnmsub213sd %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m256 _mm256_fmadd_ps(__m256 a, __m256 b, __m256 c) { __asm__("vfmadd213ps %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m256 _mm256_fmsub_ps(__m256 a, __m256 b, __m256 c) { __asm__("vfmsub213ps %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m256 _mm256_fnmadd_ps(__m256 a, __m256 b, __m256 c) { __asm__("vfnmadd213ps %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m256 _mm256_fnmsub_ps(__m256 a, __m256 b, __m256 c) { __asm__("vfnmsub213ps %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m256 _mm256_fmaddsub_ps(__m256 a, __m256 b, __m256 c) { __asm__("vfmaddsub213ps %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m256 _mm256_fmsubadd_ps(__m256 a, __m256 b, __m256 c) { __asm__("vfmsubadd213ps %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m256d _mm256_fmadd_pd(__m256d a, __m256d b, __m256d c) { __asm__("vfmadd213pd %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m256d _mm256_fmsub_pd(__m256d a, __m256d b, __m256d c) { __asm__("vfmsub213pd %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m256d _mm256_fnmadd_pd(__m256d a, __m256d b, __m256d c) { __asm__("vfnmadd213pd %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m256d _mm256_fnmsub_pd(__m256d a, __m256d b, __m256d c) { __asm__("vfnmsub213pd %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m256d _mm256_fmaddsub_pd(__m256d a, __m256d b, __m256d c) { __asm__("vfmaddsub213pd %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
__AIR_X86_I __m256d _mm256_fmsubadd_pd(__m256d a, __m256d b, __m256d c) { __asm__("vfmsubadd213pd %2,%1,%0" : "+x"(a) : "x"(b),"m"(c));return a; }
#endif /* __FMA__ */
#pragma GCC pop_options
#endif /* __AVX__ */
#pragma GCC pop_options
#if defined(__SSE2__)
#if !defined(__AVX512BW__) || !defined(__AVX512VL__) || !defined(__AVX512CD__) || !defined(__AVX512DQ__) || !defined(__AVX512IFMA__) || !defined(__AVX512VNNI__) || !defined(__AVX512VPOPCNTDQ__) || !defined(__AVX512VBMI__) || !defined(__AVX512VBMI2__) || !defined(__AVX512BITALG__) || !defined(__VAES__) || !defined(__VPCLMULQDQ__) || !defined(__AVX512FP16__) || !defined(__AVX512BF16__) || !defined(__AVX512ER__) || !defined(__AVX512PF__) || !defined(__AVX512VP2INTERSECT__) || !defined(__AVX5124FMAPS__) || !defined(__AVX5124VNNIW__)
#define __AIR_SAVED_FORM_NAMES 1
#pragma GCC push_options
#pragma GCC target("avx512bw,avx512vl,avx512cd,avx512dq,avx512ifma,avx512vnni,avx512vpopcntdq,avx512vbmi,avx512vbmi2,avx512bitalg,vaes,vpclmulqdq,avx512fp16,avx512bf16,avx512er,avx512pf,avx512vp2intersect,avx5124fmaps,avx5124vnniw")
#endif
#include <airx86formsintrin.h>
#include <airx86controls.h>

#include <airx86masktests.h>
#include <airx86multicontrol.h>
#include <airx86rounding.h>
#include <airx86mixedround.h>
#include <airx86memory.h>
#include <airx86indexed.h>
#include <airx86narrowstore.h>
#include <airx86scalar.h>
#include <airx86aliases.h>
#include <airx86moves.h>
#include <airx86construct.h>
#include <airx86reduction.h>
#include <airx86rare.h>
#include <airx86edges.h>
#ifdef __AIR_SAVED_FORM_NAMES
#pragma GCC pop_options
#undef __AIR_SAVED_FORM_NAMES
#endif
#endif
#pragma GCC push_options
#pragma GCC target("no-avx,sse4.2")
#undef _mm_round_pd
#undef _mm_round_ps
#include <airx86legacymin.h>
#pragma GCC pop_options
#pragma GCC push_options
#pragma GCC target("avx2")
#include <airx86lastupper.h>
#pragma GCC pop_options
/* Prefer typed SSA operands over the generated memory-operand asm forms.
   Preserve call-site ISA/immediate validation and single evaluation. */
#if defined(__AIR_NATIVE_AVX2_INT_INTRINSICS) && !defined(__AIR_LEGACY_AVX2_SHIFT_TRANSPORT)
#undef _mm256_slli_epi16
#define _mm256_slli_epi16(A,N) \
  ((void)__builtin_air_x86_require(64),(__m256i)__builtin_air_vec_shift_left((__air_v16i16)(A),(int)(N)))
#undef _mm256_srli_epi16
#define _mm256_srli_epi16(A,N) \
  ((void)__builtin_air_x86_require(64),(__m256i)__builtin_air_vec_shift_right((__air_v16i16)(A),(int)(N)))
#undef _mm256_slli_epi32
#define _mm256_slli_epi32(A,N) \
  ((void)__builtin_air_x86_require(64),(__m256i)__builtin_air_vec_shift_left((__air_v8i32)(A),(int)(N)))
#undef _mm256_srli_epi32
#define _mm256_srli_epi32(A,N) \
  ((void)__builtin_air_x86_require(64),(__m256i)__builtin_air_vec_shift_right((__air_v8i32)(A),(int)(N)))
#undef _mm256_slli_epi64
#define _mm256_slli_epi64(A,N) \
  ((void)__builtin_air_x86_require(64),(__m256i)__builtin_air_vec_shift_left((__air_v4i64)(A),(int)(N)))
#undef _mm256_srli_epi64
#define _mm256_srli_epi64(A,N) \
  ((void)__builtin_air_x86_require(64),(__m256i)__builtin_air_vec_shift_right((__air_v4i64)(A),(int)(N)))
#undef _mm256_permute4x64_epi64
#define _mm256_permute4x64_epi64(A,I) \
  ((void)__builtin_air_x86_require(64),(void)__builtin_air_x86_imm((I),255), \
   (__m256i)__builtin_air_vec_permute_qwords((__air_v4i64)(A),(I)))
#endif
/* Scalar CRC32 is independent of AVX2. The native builtins check the
 * actual calling function, even if a predefine was spoofed. */
#define _mm_crc32_u8(C,A) __builtin_ia32_crc32qi((C),(A))
#define _mm_crc32_u16(C,A) __builtin_ia32_crc32hi((C),(A))
#define _mm_crc32_u32(C,A) __builtin_ia32_crc32si((C),(A))
#define _mm_crc32_u64(C,A) __builtin_ia32_crc32di((C),(A))
#if !defined(__AVX2__)
#define _mm_ceil_ss(A,B) _mm_round_ss((A),(B),2)
#define _mm_ceil_sd(A,B) _mm_round_sd((A),(B),2)
#define _mm_floor_ss(A,B) _mm_round_ss((A),(B),1)
#define _mm_floor_sd(A,B) _mm_round_sd((A),(B),1)
#define _mm_test_all_ones(A) _mm_testc_si128((A),_mm_set1_epi32(-1))
#undef _mm_test_all_zeros
#define _mm_test_all_zeros(A,B) _mm_testz_si128((A),(B))
#undef _mm_test_mix_ones_zeros
#define _mm_test_mix_ones_zeros(A,B) _mm_testnzc_si128((A),(B))
#endif
#endif
