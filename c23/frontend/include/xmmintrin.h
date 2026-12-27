#ifndef __AIR_XMMINTRIN_H
#define __AIR_XMMINTRIN_H
#include <mmintrin.h>
#include <mm_malloc.h>
#define _MM_ALIGN16 __attribute__((__aligned__(16)))
#ifndef __SSE__
#error "xmmintrin.h requires SSE"
#endif
typedef float __m128 __attribute__((__vector_size__(16),__may_alias__));
typedef float __m128_u __attribute__((__vector_size__(16),__may_alias__,__aligned__(1)));
#define _MM_SHUFFLE(z,y,x,w) (((z)<<6)|((y)<<4)|((x)<<2)|(w))
#define _MM_ROUND_MASK 0x6000
#define _MM_ROUND_NEAREST 0
#define _MM_ROUND_DOWN 0x2000
#define _MM_ROUND_UP 0x4000
#define _MM_ROUND_TOWARD_ZERO 0x6000
#define _MM_FLUSH_ZERO_MASK 0x8000
/* MXCSR sticky-status bits and the independent six exception masks. */
#define _MM_EXCEPT_INVALID 0x0001
#define _MM_MASK_INVALID 0x0080
#define _MM_EXCEPT_DENORM 0x0002
#define _MM_MASK_DENORM 0x0100
#define _MM_EXCEPT_DIV_ZERO 0x0004
#define _MM_MASK_DIV_ZERO 0x0200
#define _MM_EXCEPT_OVERFLOW 0x0008
#define _MM_MASK_OVERFLOW 0x0400
#define _MM_EXCEPT_UNDERFLOW 0x0010
#define _MM_MASK_UNDERFLOW 0x0800
#define _MM_EXCEPT_INEXACT 0x0020
#define _MM_MASK_INEXACT 0x1000
#define _MM_EXCEPT_MASK 0x003f
#define _MM_MASK_MASK 0x1f80
#define _MM_FLUSH_ZERO_OFF 0
#define _MM_FLUSH_ZERO_ON _MM_FLUSH_ZERO_MASK
#define _MM_GET_EXCEPTION_STATE() (_mm_getcsr() & _MM_EXCEPT_MASK)
#define _MM_SET_EXCEPTION_STATE(x) _mm_setcsr((_mm_getcsr() & ~_MM_EXCEPT_MASK) | (x))
#define _MM_GET_EXCEPTION_MASK() (_mm_getcsr() & _MM_MASK_MASK)
#define _MM_SET_EXCEPTION_MASK(x) _mm_setcsr((_mm_getcsr() & ~_MM_MASK_MASK) | (x))
/* Transpose four independent lvalues, preserving all lane bit patterns. */
#define _MM_TRANSPOSE4_PS(A,B,C,D) do { \
  __m128 __air_ab0=_mm_unpacklo_ps((A),(B)), __air_ab1=_mm_unpackhi_ps((A),(B)); \
  __m128 __air_cd0=_mm_unpacklo_ps((C),(D)), __air_cd1=_mm_unpackhi_ps((C),(D)); \
  (A)=_mm_movelh_ps(__air_ab0,__air_cd0); (B)=_mm_movehl_ps(__air_cd0,__air_ab0); \
  (C)=_mm_movelh_ps(__air_ab1,__air_cd1); (D)=_mm_movehl_ps(__air_cd1,__air_ab1); \
} while (0)
#define __AIR_X86_I static __inline__ __attribute__((__always_inline__,__unused__))
__AIR_X86_I void _mm_sfence(void) { __asm__ __volatile__("sfence" ::: "memory"); }
__AIR_X86_I void _mm_pause(void) { __builtin_ia32_pause(); }
__AIR_X86_I unsigned int _mm_getcsr(void) { unsigned int v; __asm__ __volatile__("stmxcsr %0" : "=m"(v)); return v; }
__AIR_X86_I void _mm_setcsr(unsigned int v) { __asm__ __volatile__("ldmxcsr %0" :: "m"(v) : "memory"); }
#define _MM_GET_ROUNDING_MODE() (_mm_getcsr() & _MM_ROUND_MASK)
#define _MM_SET_ROUNDING_MODE(x) _mm_setcsr((_mm_getcsr() & ~_MM_ROUND_MASK) | (x))
#define _MM_GET_FLUSH_ZERO_MODE() (_mm_getcsr() & _MM_FLUSH_ZERO_MASK)
#define _MM_SET_FLUSH_ZERO_MODE(x) _mm_setcsr((_mm_getcsr() & ~_MM_FLUSH_ZERO_MASK) | (x))
__AIR_X86_I __m128 _mm_set_ps(float e3, float e2, float e1, float e0) { return (__m128){e0,e1,e2,e3}; }
__AIR_X86_I __m128 _mm_setr_ps(float e0, float e1, float e2, float e3) { return (__m128){e0,e1,e2,e3}; }
__AIR_X86_I __m128 _mm_set1_ps(float a) { return __builtin_air_vec_splat(16, a); }
#define _mm_set_ps1 _mm_set1_ps
__AIR_X86_I __m128 _mm_set_ss(float a) { return (__m128){a,0,0,0}; }
__AIR_X86_I __m128 _mm_setzero_ps(void) { return __builtin_air_vec_splat(16, 0.0f); }
__AIR_X86_I __m128 _mm_add_ps(__m128 a, __m128 b) { return __builtin_air_vec_add(a, b); }
__AIR_X86_I __m128 _mm_mul_ps(__m128 a, __m128 b) { return __builtin_air_vec_mul(a, b); }
__AIR_X86_I __m128 _mm_sub_ps(__m128 a, __m128 b) { return __builtin_air_vec_sub(a, b); }
__AIR_X86_I __m128 _mm_div_ps(__m128 a, __m128 b) { return __builtin_air_vec_div(a, b); }
__AIR_X86_I __m128 _mm_max_ps(__m128 a, __m128 b) { return __builtin_air_vec_max(a, b); }
__AIR_X86_I __m128 _mm_min_ps(__m128 a, __m128 b) { return __builtin_air_vec_min(a, b); }
__AIR_X86_I __m128 _mm_sqrt_ps(__m128 a) { return __builtin_air_vec_sqrt(a); }
__AIR_X86_I __m128 _mm_rcp_ps(__m128 a) { __asm__("rcpps %0,%0" : "+x"(a)); return a; }
__AIR_X86_I __m128 _mm_rsqrt_ps(__m128 a) { __asm__("rsqrtps %0,%0" : "+x"(a)); return a; }
__AIR_X86_I __m128 _mm_cmpeq_ps(__m128 a, __m128 b) { __asm__("cmpeqps %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_cmplt_ps(__m128 a, __m128 b) { __asm__("cmpltps %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_cmple_ps(__m128 a, __m128 b) { __asm__("cmpleps %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_cmpneq_ps(__m128 a, __m128 b) { __asm__("cmpneqps %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_cmpnlt_ps(__m128 a, __m128 b) { __asm__("cmpnltps %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_cmpnle_ps(__m128 a, __m128 b) { __asm__("cmpnleps %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_cmpge_ps(__m128 a, __m128 b) { __asm__("cmpleps %1,%0" : "+x"(b) : "x"(a)); return b; }
__AIR_X86_I __m128 _mm_cmpgt_ps(__m128 a, __m128 b) { __asm__("cmpltps %1,%0" : "+x"(b) : "x"(a)); return b; }
__AIR_X86_I __m128 _mm_cmpnge_ps(__m128 a, __m128 b) { __asm__("cmpnleps %1,%0" : "+x"(b) : "x"(a)); return b; }
__AIR_X86_I __m128 _mm_cmpngt_ps(__m128 a, __m128 b) { __asm__("cmpnltps %1,%0" : "+x"(b) : "x"(a)); return b; }
__AIR_X86_I __m128 _mm_cmpord_ps(__m128 a, __m128 b) { __asm__("cmpordps %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_cmpunord_ps(__m128 a, __m128 b) { __asm__("cmpunordps %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_add_ss(__m128 a, __m128 b) { __asm__("addss %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_mul_ss(__m128 a, __m128 b) { __asm__("mulss %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_sub_ss(__m128 a, __m128 b) { __asm__("subss %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_div_ss(__m128 a, __m128 b) { __asm__("divss %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_max_ss(__m128 a, __m128 b) { __asm__("maxss %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_min_ss(__m128 a, __m128 b) { __asm__("minss %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_sqrt_ss(__m128 a) { __asm__("sqrtss %0,%0" : "+x"(a)); return a; }
__AIR_X86_I __m128 _mm_rcp_ss(__m128 a) { __asm__("rcpss %0,%0" : "+x"(a)); return a; }
__AIR_X86_I __m128 _mm_rsqrt_ss(__m128 a) { __asm__("rsqrtss %0,%0" : "+x"(a)); return a; }
__AIR_X86_I __m128 _mm_cmpeq_ss(__m128 a, __m128 b) { __asm__("cmpeqss %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_cmplt_ss(__m128 a, __m128 b) { __asm__("cmpltss %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_cmple_ss(__m128 a, __m128 b) { __asm__("cmpless %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_cmpneq_ss(__m128 a, __m128 b) { __asm__("cmpneqss %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_cmpnlt_ss(__m128 a, __m128 b) { __asm__("cmpnltss %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_cmpnle_ss(__m128 a, __m128 b) { __asm__("cmpnless %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_cmpge_ss(__m128 a, __m128 b) { __asm__("cmpless %0,%1; movss %1,%0" : "+x"(a), "+x"(b)); return a; }
__AIR_X86_I __m128 _mm_cmpgt_ss(__m128 a, __m128 b) { __asm__("cmpltss %0,%1; movss %1,%0" : "+x"(a), "+x"(b)); return a; }
__AIR_X86_I __m128 _mm_cmpnge_ss(__m128 a, __m128 b) { __asm__("cmpnless %0,%1; movss %1,%0" : "+x"(a), "+x"(b)); return a; }
__AIR_X86_I __m128 _mm_cmpngt_ss(__m128 a, __m128 b) { __asm__("cmpnltss %0,%1; movss %1,%0" : "+x"(a), "+x"(b)); return a; }
__AIR_X86_I __m128 _mm_cmpord_ss(__m128 a, __m128 b) { __asm__("cmpordss %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_cmpunord_ss(__m128 a, __m128 b) { __asm__("cmpunordss %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_and_ps(__m128 a, __m128 b) { return __builtin_air_vec_and(a, b); }
__AIR_X86_I __m128 _mm_andnot_ps(__m128 a, __m128 b) { return __builtin_air_vec_andnot(a, b); }
__AIR_X86_I __m128 _mm_or_ps(__m128 a, __m128 b) { return __builtin_air_vec_or(a, b); }
__AIR_X86_I __m128 _mm_xor_ps(__m128 a, __m128 b) { return __builtin_air_vec_xor(a, b); }
__AIR_X86_I __m128 _mm_unpacklo_ps(__m128 a, __m128 b) { return __builtin_air_vec_unpacklo(a, b); }
__AIR_X86_I __m128 _mm_unpackhi_ps(__m128 a, __m128 b) { return __builtin_air_vec_unpackhi(a, b); }
__AIR_X86_I int _mm_comieq_ss(__m128 a, __m128 b) { unsigned char r; __asm__("comiss %2,%1; sete %b0; setnp %%al; andb %%al,%b0" : "=q"(r) : "x"(a),"x"(b) : "cc", "rax"); return r; }
__AIR_X86_I int _mm_comineq_ss(__m128 a, __m128 b) { unsigned char r; __asm__("comiss %2,%1; setne %b0; setp %%al; orb %%al,%b0" : "=q"(r) : "x"(a),"x"(b) : "cc", "rax"); return r; }
__AIR_X86_I int _mm_comilt_ss(__m128 a, __m128 b) { unsigned char r; __asm__("comiss %1,%2; seta %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_comile_ss(__m128 a, __m128 b) { unsigned char r; __asm__("comiss %1,%2; setae %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_comigt_ss(__m128 a, __m128 b) { unsigned char r; __asm__("comiss %2,%1; seta %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_comige_ss(__m128 a, __m128 b) { unsigned char r; __asm__("comiss %2,%1; setae %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_ucomieq_ss(__m128 a, __m128 b) { unsigned char r; __asm__("ucomiss %2,%1; sete %b0; setnp %%al; andb %%al,%b0" : "=q"(r) : "x"(a),"x"(b) : "cc", "rax"); return r; }
__AIR_X86_I int _mm_ucomineq_ss(__m128 a, __m128 b) { unsigned char r; __asm__("ucomiss %2,%1; setne %b0; setp %%al; orb %%al,%b0" : "=q"(r) : "x"(a),"x"(b) : "cc", "rax"); return r; }
__AIR_X86_I int _mm_ucomilt_ss(__m128 a, __m128 b) { unsigned char r; __asm__("ucomiss %1,%2; seta %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_ucomile_ss(__m128 a, __m128 b) { unsigned char r; __asm__("ucomiss %1,%2; setae %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_ucomigt_ss(__m128 a, __m128 b) { unsigned char r; __asm__("ucomiss %2,%1; seta %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_ucomige_ss(__m128 a, __m128 b) { unsigned char r; __asm__("ucomiss %2,%1; setae %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I __m128 _mm_move_ss(__m128 a, __m128 b) { __asm__("movss %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I int _mm_movemask_ps(__m128 a) { int r; __asm__("movmskps %1,%k0" : "=r"(r) : "x"(a)); return r; }
__AIR_X86_I __m128 _mm_load_ps(float const* p) { return __builtin_air_vec_load(1, 16, p); }
__AIR_X86_I __m128 _mm_loadu_ps(float const* p) { return __builtin_air_vec_load(0, 16, p); }
__AIR_X86_I __m128 _mm_load1_ps(float const* p) { return _mm_set1_ps(*p); }
#define _mm_load_ps1 _mm_load1_ps
__AIR_X86_I __m128 _mm_load_ss(float const* p) { __m128 a; __asm__("movss (%1),%0" : "=x"(a): "r"(p) : "memory"); return a; }
__AIR_X86_I void _mm_store_ps(float* p, __m128 a) { __builtin_air_vec_store(1, p, a); }
__AIR_X86_I void _mm_storeu_ps(float* p, __m128 a) { __builtin_air_vec_store(0, p, a); }
__AIR_X86_I void _mm_stream_ps(float* p, __m128 a) { __asm__ __volatile__("movntps %1,(%0)" :: "r"(p), "x"(a) : "memory"); }
__AIR_X86_I void _mm_store_ss(float* p, __m128 a) { __asm__ __volatile__("movss %1,(%0)" :: "r"(p), "x"(a) : "memory"); }
__AIR_X86_I void _mm_store1_ps(float* p, __m128 a) { _mm_store_ps(p,_mm_set1_ps(a[0])); }
#define _mm_store_ps1 _mm_store1_ps
__AIR_X86_I __m128 _mm_loadr_ps(float const* p) { __m128 a=_mm_load_ps(p);return (__m128){a[3],a[2],a[1],a[0]}; }
__AIR_X86_I void _mm_storer_ps(float* p, __m128 a) { _mm_store_ps(p,(__m128){a[3],a[2],a[1],a[0]}); }
__AIR_X86_I __m128 _mm_loadh_pi(__m128 a, __m64 const* p) { __asm__("movhps (%1),%0" : "+x"(a) : "r"(p) : "memory"); return a; }
__AIR_X86_I void _mm_storeh_pi(__m64* p, __m128 a) { __asm__ __volatile__("movhps %1,(%0)" :: "r"(p), "x"(a) : "memory"); }
__AIR_X86_I __m128 _mm_loadl_pi(__m128 a, __m64 const* p) { __asm__("movlps (%1),%0" : "+x"(a) : "r"(p) : "memory"); return a; }
__AIR_X86_I void _mm_storel_pi(__m64* p, __m128 a) { __asm__ __volatile__("movlps %1,(%0)" :: "r"(p), "x"(a) : "memory"); }
__AIR_X86_I float _mm_cvtss_f32(__m128 a) { return a[0]; }
__AIR_X86_I int _mm_cvtss_si32(__m128 a) { int r; __asm__("cvtss2sil %1,%k0" : "=r"(r): "x"(a)); return r; }
__AIR_X86_I int _mm_cvttss_si32(__m128 a) { int r; __asm__("cvttss2sil %1,%k0" : "=r"(r): "x"(a)); return r; }
__AIR_X86_I __m128 _mm_cvtsi32_ss(__m128 a, int b) { __asm__("cvtsi2ssl %k1,%0" : "+x"(a): "r"(b)); return a; }
__AIR_X86_I long long _mm_cvtss_si64(__m128 a) { long long r; __asm__("cvtss2siq %1,%q0" : "=r"(r): "x"(a)); return r; }
__AIR_X86_I long long _mm_cvttss_si64(__m128 a) { long long r; __asm__("cvttss2siq %1,%q0" : "=r"(r): "x"(a)); return r; }
__AIR_X86_I __m128 _mm_cvtsi64_ss(__m128 a, long long b) { __asm__("cvtsi2ssq %q1,%0" : "+x"(a): "r"(b)); return a; }
#define _mm_cvt_si2ss _mm_cvtsi32_ss
#define _mm_cvt_ss2si _mm_cvtss_si32
#define _mm_cvtt_ss2si _mm_cvttss_si32
__AIR_X86_I __m128 _mm_movehl_ps(__m128 a, __m128 b) { __asm__("movhlps %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_movelh_ps(__m128 a, __m128 b) { __asm__("movlhps %1,%0" : "+x"(a) : "x"(b)); return a; }
#define _mm_shuffle_ps(A,B,I) ({ __m128 __air_a=(A); __m128 __air_b=(B); __asm__("shufps %1,%2,%0" : "+x"(__air_a): "i"(I), "x"(__air_b)); __air_a; })
#include <airx86lastsse.h>
/* Original SSE spellings for operations on 64-bit MMX objects. */
#define _m_pextrw _mm_extract_pi16
#define _m_pinsrw _mm_insert_pi16
#define _m_pmaxsw _mm_max_pi16
#define _m_pmaxub _mm_max_pu8
#define _m_pminsw _mm_min_pi16
#define _m_pminub _mm_min_pu8
#define _m_pmovmskb _mm_movemask_pi8
#define _m_pmulhuw _mm_mulhi_pu16
#define _m_pshufw _mm_shuffle_pi16
#define _m_maskmovq _mm_maskmove_si64
#define _m_pavgb _mm_avg_pu8
#define _m_pavgw _mm_avg_pu16
#define _m_psadbw _mm_sad_pu8
/* A direct SSE leaf include also exposes its generated instruction forms.
 * Wait until required narrower vector typedefs have completed. */
#if !defined(__AIR_EMMINTRIN_H) && !defined(__AIR_WMMINTRIN_H) && !defined(__AIR_IMMINTRIN_H)
#include <immintrin.h>
#endif
#endif
