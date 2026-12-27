#ifndef __AIR_EMMINTRIN_H
#define __AIR_EMMINTRIN_H
#define _MM_SHUFFLE2(hi,lo) (((hi)<<1)|(lo))
#include <xmmintrin.h>
#ifndef __SSE2__
#error "emmintrin.h requires SSE2"
#endif
typedef double __m128d __attribute__((__vector_size__(16),__may_alias__));
typedef double __m128d_u __attribute__((__vector_size__(16),__may_alias__,__aligned__(1)));
typedef long long __m128i __attribute__((__vector_size__(16),__may_alias__));
typedef long long __m128i_u __attribute__((__vector_size__(16),__may_alias__,__aligned__(1)));
__AIR_X86_I void _mm_lfence(void) { __asm__ __volatile__("lfence" ::: "memory"); }
__AIR_X86_I void _mm_mfence(void) { __asm__ __volatile__("mfence" ::: "memory"); }
__AIR_X86_I __m128d _mm_set_pd(double e1, double e0) { return (__m128d){e0,e1}; }
__AIR_X86_I __m128d _mm_setr_pd(double e0, double e1) { return (__m128d){e0,e1}; }
__AIR_X86_I __m128d _mm_set1_pd(double a) { return __builtin_air_vec_splat(16, a); }
#define _mm_set_pd1 _mm_set1_pd
__AIR_X86_I __m128d _mm_set_sd(double a) { return (__m128d){a,0}; }
__AIR_X86_I __m128d _mm_setzero_pd(void) { return __builtin_air_vec_splat(16, 0.0); }
__AIR_X86_I __m128d _mm_add_pd(__m128d a, __m128d b) { return __builtin_air_vec_add(a, b); }
__AIR_X86_I __m128d _mm_mul_pd(__m128d a, __m128d b) { return __builtin_air_vec_mul(a, b); }
__AIR_X86_I __m128d _mm_sub_pd(__m128d a, __m128d b) { return __builtin_air_vec_sub(a, b); }
__AIR_X86_I __m128d _mm_div_pd(__m128d a, __m128d b) { return __builtin_air_vec_div(a, b); }
__AIR_X86_I __m128d _mm_max_pd(__m128d a, __m128d b) { return __builtin_air_vec_max(a, b); }
__AIR_X86_I __m128d _mm_min_pd(__m128d a, __m128d b) { return __builtin_air_vec_min(a, b); }
__AIR_X86_I __m128d _mm_sqrt_pd(__m128d a) { return __builtin_air_vec_sqrt(a); }
__AIR_X86_I __m128d _mm_cmpeq_pd(__m128d a, __m128d b) { __asm__("cmpeqpd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmplt_pd(__m128d a, __m128d b) { __asm__("cmpltpd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmple_pd(__m128d a, __m128d b) { __asm__("cmplepd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmpneq_pd(__m128d a, __m128d b) { __asm__("cmpneqpd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmpnlt_pd(__m128d a, __m128d b) { __asm__("cmpnltpd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmpnle_pd(__m128d a, __m128d b) { __asm__("cmpnlepd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmpge_pd(__m128d a, __m128d b) { __asm__("cmplepd %1,%0" : "+x"(b) : "x"(a)); return b; }
__AIR_X86_I __m128d _mm_cmpgt_pd(__m128d a, __m128d b) { __asm__("cmpltpd %1,%0" : "+x"(b) : "x"(a)); return b; }
__AIR_X86_I __m128d _mm_cmpnge_pd(__m128d a, __m128d b) { __asm__("cmpnlepd %1,%0" : "+x"(b) : "x"(a)); return b; }
__AIR_X86_I __m128d _mm_cmpngt_pd(__m128d a, __m128d b) { __asm__("cmpnltpd %1,%0" : "+x"(b) : "x"(a)); return b; }
__AIR_X86_I __m128d _mm_cmpord_pd(__m128d a, __m128d b) { __asm__("cmpordpd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmpunord_pd(__m128d a, __m128d b) { __asm__("cmpunordpd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_add_sd(__m128d a, __m128d b) { __asm__("addsd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_mul_sd(__m128d a, __m128d b) { __asm__("mulsd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_sub_sd(__m128d a, __m128d b) { __asm__("subsd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_div_sd(__m128d a, __m128d b) { __asm__("divsd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_max_sd(__m128d a, __m128d b) { __asm__("maxsd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_min_sd(__m128d a, __m128d b) { __asm__("minsd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_sqrt_sd(__m128d a, __m128d b) { __asm__("sqrtsd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmpeq_sd(__m128d a, __m128d b) { __asm__("cmpeqsd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmplt_sd(__m128d a, __m128d b) { __asm__("cmpltsd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmple_sd(__m128d a, __m128d b) { __asm__("cmplesd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmpneq_sd(__m128d a, __m128d b) { __asm__("cmpneqsd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmpnlt_sd(__m128d a, __m128d b) { __asm__("cmpnltsd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmpnle_sd(__m128d a, __m128d b) { __asm__("cmpnlesd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmpge_sd(__m128d a, __m128d b) { __asm__("cmplesd %0,%1; movsd %1,%0" : "+x"(a), "+x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmpgt_sd(__m128d a, __m128d b) { __asm__("cmpltsd %0,%1; movsd %1,%0" : "+x"(a), "+x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmpnge_sd(__m128d a, __m128d b) { __asm__("cmpnlesd %0,%1; movsd %1,%0" : "+x"(a), "+x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmpngt_sd(__m128d a, __m128d b) { __asm__("cmpnltsd %0,%1; movsd %1,%0" : "+x"(a), "+x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmpord_sd(__m128d a, __m128d b) { __asm__("cmpordsd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_cmpunord_sd(__m128d a, __m128d b) { __asm__("cmpunordsd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128d _mm_and_pd(__m128d a, __m128d b) { return __builtin_air_vec_and(a, b); }
__AIR_X86_I __m128d _mm_andnot_pd(__m128d a, __m128d b) { return __builtin_air_vec_andnot(a, b); }
__AIR_X86_I __m128d _mm_or_pd(__m128d a, __m128d b) { return __builtin_air_vec_or(a, b); }
__AIR_X86_I __m128d _mm_xor_pd(__m128d a, __m128d b) { return __builtin_air_vec_xor(a, b); }
__AIR_X86_I __m128d _mm_unpacklo_pd(__m128d a, __m128d b) { return __builtin_air_vec_unpacklo(a, b); }
__AIR_X86_I __m128d _mm_unpackhi_pd(__m128d a, __m128d b) { return __builtin_air_vec_unpackhi(a, b); }
__AIR_X86_I int _mm_comieq_sd(__m128d a, __m128d b) { unsigned char r; __asm__("comisd %2,%1; sete %b0; setnp %%al; andb %%al,%b0" : "=q"(r) : "x"(a),"x"(b) : "cc", "rax"); return r; }
__AIR_X86_I int _mm_comineq_sd(__m128d a, __m128d b) { unsigned char r; __asm__("comisd %2,%1; setne %b0; setp %%al; orb %%al,%b0" : "=q"(r) : "x"(a),"x"(b) : "cc", "rax"); return r; }
__AIR_X86_I int _mm_comilt_sd(__m128d a, __m128d b) { unsigned char r; __asm__("comisd %1,%2; seta %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_comile_sd(__m128d a, __m128d b) { unsigned char r; __asm__("comisd %1,%2; setae %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_comigt_sd(__m128d a, __m128d b) { unsigned char r; __asm__("comisd %2,%1; seta %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_comige_sd(__m128d a, __m128d b) { unsigned char r; __asm__("comisd %2,%1; setae %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_ucomieq_sd(__m128d a, __m128d b) { unsigned char r; __asm__("ucomisd %2,%1; sete %b0; setnp %%al; andb %%al,%b0" : "=q"(r) : "x"(a),"x"(b) : "cc", "rax"); return r; }
__AIR_X86_I int _mm_ucomineq_sd(__m128d a, __m128d b) { unsigned char r; __asm__("ucomisd %2,%1; setne %b0; setp %%al; orb %%al,%b0" : "=q"(r) : "x"(a),"x"(b) : "cc", "rax"); return r; }
__AIR_X86_I int _mm_ucomilt_sd(__m128d a, __m128d b) { unsigned char r; __asm__("ucomisd %1,%2; seta %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_ucomile_sd(__m128d a, __m128d b) { unsigned char r; __asm__("ucomisd %1,%2; setae %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_ucomigt_sd(__m128d a, __m128d b) { unsigned char r; __asm__("ucomisd %2,%1; seta %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I int _mm_ucomige_sd(__m128d a, __m128d b) { unsigned char r; __asm__("ucomisd %2,%1; setae %b0" : "=q"(r) : "x"(a),"x"(b) : "cc"); return r; }
__AIR_X86_I __m128d _mm_move_sd(__m128d a, __m128d b) { __asm__("movsd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I int _mm_movemask_pd(__m128d a) { int r; __asm__("movmskpd %1,%k0" : "=r"(r) : "x"(a)); return r; }
__AIR_X86_I __m128d _mm_load_pd(double const* p) { return __builtin_air_vec_load(1, 16, p); }
__AIR_X86_I __m128d _mm_loadu_pd(double const* p) { return __builtin_air_vec_load(0, 16, p); }
__AIR_X86_I __m128d _mm_load1_pd(double const* p) { return _mm_set1_pd(*p); }
#define _mm_load_pd1 _mm_load1_pd
__AIR_X86_I __m128d _mm_load_sd(double const* p) { __m128d a; __asm__("movsd (%1),%0" : "=x"(a): "r"(p) : "memory"); return a; }
__AIR_X86_I void _mm_store_pd(double* p, __m128d a) { __builtin_air_vec_store(1, p, a); }
__AIR_X86_I void _mm_storeu_pd(double* p, __m128d a) { __builtin_air_vec_store(0, p, a); }
__AIR_X86_I void _mm_stream_pd(double* p, __m128d a) { __asm__ __volatile__("movntpd %1,(%0)" :: "r"(p), "x"(a) : "memory"); }
__AIR_X86_I void _mm_store_sd(double* p, __m128d a) { __asm__ __volatile__("movsd %1,(%0)" :: "r"(p), "x"(a) : "memory"); }
__AIR_X86_I void _mm_store1_pd(double* p, __m128d a) { _mm_store_pd(p,_mm_set1_pd(a[0])); }
#define _mm_store_pd1 _mm_store1_pd
__AIR_X86_I __m128d _mm_loadr_pd(double const* p) { __m128d a=_mm_load_pd(p);return (__m128d){a[1],a[0]}; }
__AIR_X86_I void _mm_storer_pd(double* p, __m128d a) { _mm_store_pd(p,(__m128d){a[1],a[0]}); }
__AIR_X86_I __m128d _mm_loadh_pd(__m128d a, double const* p) { __asm__("movhpd (%1),%0" : "+x"(a) : "r"(p) : "memory"); return a; }
__AIR_X86_I void _mm_storeh_pd(double* p, __m128d a) { __asm__ __volatile__("movhpd %1,(%0)" :: "r"(p), "x"(a) : "memory"); }
__AIR_X86_I __m128d _mm_loadl_pd(__m128d a, double const* p) { __asm__("movlpd (%1),%0" : "+x"(a) : "r"(p) : "memory"); return a; }
__AIR_X86_I void _mm_storel_pd(double* p, __m128d a) { __asm__ __volatile__("movlpd %1,(%0)" :: "r"(p), "x"(a) : "memory"); }
__AIR_X86_I double _mm_cvtsd_f64(__m128d a) { return a[0]; }
__AIR_X86_I int _mm_cvtsd_si32(__m128d a) { int r; __asm__("cvtsd2sil %1,%k0" : "=r"(r): "x"(a)); return r; }
__AIR_X86_I int _mm_cvttsd_si32(__m128d a) { int r; __asm__("cvttsd2sil %1,%k0" : "=r"(r): "x"(a)); return r; }
__AIR_X86_I __m128d _mm_cvtsi32_sd(__m128d a, int b) { __asm__("cvtsi2sdl %k1,%0" : "+x"(a): "r"(b)); return a; }
__AIR_X86_I long long _mm_cvtsd_si64(__m128d a) { long long r; __asm__("cvtsd2siq %1,%q0" : "=r"(r): "x"(a)); return r; }
__AIR_X86_I long long _mm_cvttsd_si64(__m128d a) { long long r; __asm__("cvttsd2siq %1,%q0" : "=r"(r): "x"(a)); return r; }
__AIR_X86_I __m128d _mm_cvtsi64_sd(__m128d a, long long b) { __asm__("cvtsi2sdq %q1,%0" : "+x"(a): "r"(b)); return a; }
#define _mm_shuffle_pd(A,B,I) ({ __m128d __air_a=(A); __m128d __air_b=(B); __asm__("shufpd %1,%2,%0" : "+x"(__air_a): "i"(I), "x"(__air_b)); __air_a; })
#define _mm_shuffle_epi32(A,I) ({ __m128i __air_a=(A); __asm__("pshufd %1,%0,%0" : "+x"(__air_a): "i"(I)); __air_a; })
__AIR_X86_I __m128d _mm_castps_pd(__m128 a) { return (__m128d)a; }
__AIR_X86_I __m128i _mm_castps_si128(__m128 a) { return (__m128i)a; }
__AIR_X86_I __m128 _mm_castpd_ps(__m128d a) { return (__m128)a; }
__AIR_X86_I __m128i _mm_castpd_si128(__m128d a) { return (__m128i)a; }
__AIR_X86_I __m128 _mm_castsi128_ps(__m128i a) { return (__m128)a; }
__AIR_X86_I __m128d _mm_castsi128_pd(__m128i a) { return (__m128d)a; }
__AIR_X86_I __m128d _mm_cvtepi32_pd(__m128i a) { __m128d r; __asm__("cvtdq2pd %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128 _mm_cvtepi32_ps(__m128i a) { __m128 r; __asm__("cvtdq2ps %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128 _mm_cvtpd_ps(__m128d a) { __m128 r; __asm__("cvtpd2ps %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128d _mm_cvtps_pd(__m128 a) { __m128d r; __asm__("cvtps2pd %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_cvtpd_epi32(__m128d a) { __m128i r; __asm__("cvtpd2dq %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_cvttpd_epi32(__m128d a) { __m128i r; __asm__("cvttpd2dq %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_cvtps_epi32(__m128 a) { __m128i r; __asm__("cvtps2dq %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128i _mm_cvttps_epi32(__m128 a) { __m128i r; __asm__("cvttps2dq %1,%0" : "=x"(r) : "x"(a)); return r; }
__AIR_X86_I __m128d _mm_cvtss_sd(__m128d a, __m128 b) { __asm__("cvtss2sd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128 _mm_cvtsd_ss(__m128 a, __m128d b) { __asm__("cvtsd2ss %1,%0" : "+x"(a) : "x"(b)); return a; }
typedef char __air_v16i8 __attribute__((__vector_size__(16)));
__AIR_X86_I __m128i _mm_set_epi8(char e15, char e14, char e13, char e12, char e11, char e10, char e9, char e8, char e7, char e6, char e5, char e4, char e3, char e2, char e1, char e0) { return (__m128i)(__air_v16i8){e0,e1,e2,e3,e4,e5,e6,e7,e8,e9,e10,e11,e12,e13,e14,e15}; }
__AIR_X86_I __m128i _mm_setr_epi8(char e0, char e1, char e2, char e3, char e4, char e5, char e6, char e7, char e8, char e9, char e10, char e11, char e12, char e13, char e14, char e15) { return (__m128i)(__air_v16i8){e0,e1,e2,e3,e4,e5,e6,e7,e8,e9,e10,e11,e12,e13,e14,e15}; }
__AIR_X86_I __m128i _mm_set1_epi8(char a) { return (__m128i)(__air_v16i8){a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a}; }
__AIR_X86_I __m128i _mm_add_epi8(__m128i a, __m128i b) { __asm__("paddb %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_sub_epi8(__m128i a, __m128i b) { __asm__("psubb %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_cmpeq_epi8(__m128i a, __m128i b) { __asm__("pcmpeqb %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_cmpgt_epi8(__m128i a, __m128i b) { __asm__("pcmpgtb %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_adds_epi8(__m128i a, __m128i b) { __asm__("paddsb %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_adds_epu8(__m128i a, __m128i b) { __asm__("paddusb %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_subs_epi8(__m128i a, __m128i b) { __asm__("psubsb %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_subs_epu8(__m128i a, __m128i b) { __asm__("psubusb %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_avg_epu8(__m128i a, __m128i b) { __asm__("pavgb %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_unpackhi_epi8(__m128i a, __m128i b) { __asm__("punpckhbw %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_unpacklo_epi8(__m128i a, __m128i b) { __asm__("punpcklbw %1,%0" : "+x"(a) : "x"(b)); return a; }
typedef short __air_v8i16 __attribute__((__vector_size__(16)));
__AIR_X86_I __m128i _mm_set_epi16(short e7, short e6, short e5, short e4, short e3, short e2, short e1, short e0) { return (__m128i)(__air_v8i16){e0,e1,e2,e3,e4,e5,e6,e7}; }
__AIR_X86_I __m128i _mm_setr_epi16(short e0, short e1, short e2, short e3, short e4, short e5, short e6, short e7) { return (__m128i)(__air_v8i16){e0,e1,e2,e3,e4,e5,e6,e7}; }
__AIR_X86_I __m128i _mm_set1_epi16(short a) { return (__m128i)(__air_v8i16){a,a,a,a,a,a,a,a}; }
__AIR_X86_I __m128i _mm_add_epi16(__m128i a, __m128i b) { __asm__("paddw %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_sub_epi16(__m128i a, __m128i b) { __asm__("psubw %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_cmpeq_epi16(__m128i a, __m128i b) { __asm__("pcmpeqw %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_cmpgt_epi16(__m128i a, __m128i b) { __asm__("pcmpgtw %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_adds_epi16(__m128i a, __m128i b) { __asm__("paddsw %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_adds_epu16(__m128i a, __m128i b) { __asm__("paddusw %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_subs_epi16(__m128i a, __m128i b) { __asm__("psubsw %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_subs_epu16(__m128i a, __m128i b) { __asm__("psubusw %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_avg_epu16(__m128i a, __m128i b) { __asm__("pavgw %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_sll_epi16(__m128i a, __m128i b) { __asm__("psllw %1,%0" : "+x"(a) : "x"(b)); return a; }
#define _mm_slli_epi16(A,I) ({ __m128i __air_a=(A); __asm__("psllw %1,%0" : "+x"(__air_a) : "i"(I)); __air_a; })
__AIR_X86_I __m128i _mm_srl_epi16(__m128i a, __m128i b) { __asm__("psrlw %1,%0" : "+x"(a) : "x"(b)); return a; }
#define _mm_srli_epi16(A,I) ({ __m128i __air_a=(A); __asm__("psrlw %1,%0" : "+x"(__air_a) : "i"(I)); __air_a; })
__AIR_X86_I __m128i _mm_sra_epi16(__m128i a, __m128i b) { __asm__("psraw %1,%0" : "+x"(a) : "x"(b)); return a; }
#define _mm_srai_epi16(A,I) ({ __m128i __air_a=(A); __asm__("psraw %1,%0" : "+x"(__air_a) : "i"(I)); __air_a; })
__AIR_X86_I __m128i _mm_unpackhi_epi16(__m128i a, __m128i b) { __asm__("punpckhwd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_unpacklo_epi16(__m128i a, __m128i b) { __asm__("punpcklwd %1,%0" : "+x"(a) : "x"(b)); return a; }
typedef int __air_v4i32 __attribute__((__vector_size__(16)));
__AIR_X86_I __m128i _mm_set_epi32(int e3, int e2, int e1, int e0) { return (__m128i)(__air_v4i32){e0,e1,e2,e3}; }
__AIR_X86_I __m128i _mm_setr_epi32(int e0, int e1, int e2, int e3) { return (__m128i)(__air_v4i32){e0,e1,e2,e3}; }
__AIR_X86_I __m128i _mm_set1_epi32(int a) { return (__m128i)(__air_v4i32){a,a,a,a}; }
__AIR_X86_I __m128i _mm_add_epi32(__m128i a, __m128i b) { __asm__("paddd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_sub_epi32(__m128i a, __m128i b) { __asm__("psubd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_cmpeq_epi32(__m128i a, __m128i b) { __asm__("pcmpeqd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_cmpgt_epi32(__m128i a, __m128i b) { __asm__("pcmpgtd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_sll_epi32(__m128i a, __m128i b) { __asm__("pslld %1,%0" : "+x"(a) : "x"(b)); return a; }
#define _mm_slli_epi32(A,I) ({ __m128i __air_a=(A); __asm__("pslld %1,%0" : "+x"(__air_a) : "i"(I)); __air_a; })
__AIR_X86_I __m128i _mm_srl_epi32(__m128i a, __m128i b) { __asm__("psrld %1,%0" : "+x"(a) : "x"(b)); return a; }
#define _mm_srli_epi32(A,I) ({ __m128i __air_a=(A); __asm__("psrld %1,%0" : "+x"(__air_a) : "i"(I)); __air_a; })
__AIR_X86_I __m128i _mm_sra_epi32(__m128i a, __m128i b) { __asm__("psrad %1,%0" : "+x"(a) : "x"(b)); return a; }
#define _mm_srai_epi32(A,I) ({ __m128i __air_a=(A); __asm__("psrad %1,%0" : "+x"(__air_a) : "i"(I)); __air_a; })
__AIR_X86_I __m128i _mm_unpackhi_epi32(__m128i a, __m128i b) { __asm__("punpckhdq %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_unpacklo_epi32(__m128i a, __m128i b) { __asm__("punpckldq %1,%0" : "+x"(a) : "x"(b)); return a; }
typedef long long __air_v2i64 __attribute__((__vector_size__(16)));
__AIR_X86_I __m128i _mm_set_epi64x(long long e1, long long e0) { return (__m128i)(__air_v2i64){e0,e1}; }
__AIR_X86_I __m128i _mm_set1_epi64x(long long a) { return (__m128i)(__air_v2i64){a,a}; }
__AIR_X86_I __m128i _mm_add_epi64(__m128i a, __m128i b) { __asm__("paddq %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_sub_epi64(__m128i a, __m128i b) { __asm__("psubq %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_sll_epi64(__m128i a, __m128i b) { __asm__("psllq %1,%0" : "+x"(a) : "x"(b)); return a; }
#define _mm_slli_epi64(A,I) ({ __m128i __air_a=(A); __asm__("psllq %1,%0" : "+x"(__air_a) : "i"(I)); __air_a; })
__AIR_X86_I __m128i _mm_srl_epi64(__m128i a, __m128i b) { __asm__("psrlq %1,%0" : "+x"(a) : "x"(b)); return a; }
#define _mm_srli_epi64(A,I) ({ __m128i __air_a=(A); __asm__("psrlq %1,%0" : "+x"(__air_a) : "i"(I)); __air_a; })
__AIR_X86_I __m128i _mm_unpackhi_epi64(__m128i a, __m128i b) { __asm__("punpckhqdq %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_unpacklo_epi64(__m128i a, __m128i b) { __asm__("punpcklqdq %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_and_si128(__m128i a, __m128i b) { __asm__("pand %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_andnot_si128(__m128i a, __m128i b) { __asm__("pandn %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_or_si128(__m128i a, __m128i b) { __asm__("por %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_xor_si128(__m128i a, __m128i b) { __asm__("pxor %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_madd_epi16(__m128i a, __m128i b) { __asm__("pmaddwd %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_max_epi16(__m128i a, __m128i b) { __asm__("pmaxsw %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_max_epu8(__m128i a, __m128i b) { __asm__("pmaxub %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_min_epi16(__m128i a, __m128i b) { __asm__("pminsw %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_min_epu8(__m128i a, __m128i b) { __asm__("pminub %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_mul_epu32(__m128i a, __m128i b) { __asm__("pmuludq %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_mulhi_epi16(__m128i a, __m128i b) { __asm__("pmulhw %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_mulhi_epu16(__m128i a, __m128i b) { __asm__("pmulhuw %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_mullo_epi16(__m128i a, __m128i b) { __asm__("pmullw %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_packs_epi16(__m128i a, __m128i b) { __asm__("packsswb %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_packs_epi32(__m128i a, __m128i b) { __asm__("packssdw %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_packus_epi16(__m128i a, __m128i b) { __asm__("packuswb %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_sad_epu8(__m128i a, __m128i b) { __asm__("psadbw %1,%0" : "+x"(a) : "x"(b)); return a; }
__AIR_X86_I __m128i _mm_setzero_si128(void) { return (__m128i){0,0}; }
__AIR_X86_I __m128i _mm_cvtsi32_si128(int a) { return (__m128i)(__air_v4i32){a,0,0,0}; }
__AIR_X86_I __m128i _mm_cvtsi64_si128(long long a) { return (__m128i){a,0}; }
__AIR_X86_I int _mm_cvtsi128_si32(__m128i a) { return ((__air_v4i32)a)[0]; }
__AIR_X86_I long long _mm_cvtsi128_si64(__m128i a) { return a[0]; }
__AIR_X86_I __m128i _mm_move_epi64(__m128i a) { return (__m128i){a[0],0}; }
__AIR_X86_I int _mm_movemask_epi8(__m128i a) { return __builtin_ia32_pmovmskb128(a); }
__AIR_X86_I __m128i _mm_load_si128(__m128i const* p) { __m128i a; __asm__("movdqa (%1),%0" : "=x"(a) : "r"(p) : "memory"); return a; }
__AIR_X86_I __m128i _mm_loadu_si128(__m128i_u const* p) { __m128i a; __asm__("movdqu (%1),%0" : "=x"(a) : "r"(p) : "memory"); return a; }
__AIR_X86_I __m128i _mm_loadl_epi64(__m128i_u const* p) { __m128i a; __asm__("movq (%1),%0" : "=x"(a) : "r"(p) : "memory"); return a; }
__AIR_X86_I void _mm_store_si128(__m128i* p, __m128i a) { __asm__ __volatile__("movdqa %1,(%0)" :: "r"(p), "x"(a) : "memory"); }
__AIR_X86_I void _mm_storeu_si128(__m128i_u* p, __m128i a) { __asm__ __volatile__("movdqu %1,(%0)" :: "r"(p), "x"(a) : "memory"); }
__AIR_X86_I void _mm_storel_epi64(__m128i_u* p, __m128i a) { __asm__ __volatile__("movq %1,(%0)" :: "r"(p), "x"(a) : "memory"); }
__AIR_X86_I void _mm_stream_si128(__m128i* p, __m128i a) { __asm__ __volatile__("movntdq %1,(%0)" :: "r"(p), "x"(a) : "memory"); }
__AIR_X86_I void _mm_stream_si32(int* p, int a) { __asm__ __volatile__("movnti %k1,(%0)" :: "r"(p),"r"(a) : "memory"); }
__AIR_X86_I void _mm_stream_si64(long long* p, long long a) { __asm__ __volatile__("movnti %q1,(%0)" :: "r"(p),"r"(a) : "memory"); }
__AIR_X86_I void _mm_clflush(void const* p) { __asm__ __volatile__("clflush (%0)" :: "r"(p) : "memory"); }
__AIR_X86_I void _mm_maskmoveu_si128(__m128i a, __m128i mask, char* p) { __asm__ __volatile__("maskmovdqu %1,%0" :: "x"(a), "x"(mask), "D"(p) : "memory"); }
__AIR_X86_I __m128i _mm_cmplt_epi8(__m128i a, __m128i b) { __asm__("pcmpgtb %1,%0" : "+x"(b) : "x"(a)); return b; }
__AIR_X86_I __m128i _mm_cmplt_epi16(__m128i a, __m128i b) { __asm__("pcmpgtw %1,%0" : "+x"(b) : "x"(a)); return b; }
__AIR_X86_I __m128i _mm_cmplt_epi32(__m128i a, __m128i b) { __asm__("pcmpgtd %1,%0" : "+x"(b) : "x"(a)); return b; }
#include <airx86lastsse2.h>
__AIR_X86_I __m64 _mm_add_si64(__m64 a,__m64 b) {
  unsigned long long x,y;__builtin_memcpy(&x,&a,8);__builtin_memcpy(&y,&b,8);x+=y;__builtin_memcpy(&a,&x,8);return a;
}
__AIR_X86_I __m64 _mm_sub_si64(__m64 a,__m64 b) {
  unsigned long long x,y;__builtin_memcpy(&x,&a,8);__builtin_memcpy(&y,&b,8);x-=y;__builtin_memcpy(&a,&x,8);return a;
}
/* A direct SSE leaf include also exposes its generated instruction forms.
 * Wait until required narrower vector typedefs have completed. */
#if !defined(__AIR_WMMINTRIN_H) && !defined(__AIR_IMMINTRIN_H)
#include <immintrin.h>
#endif
#endif
