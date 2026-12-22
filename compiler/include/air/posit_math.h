#ifndef AIR_POSIT_MATH_H
#define AIR_POSIT_MATH_H

#include <stdbool.h>
#include <float.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Numeric helpers for the 2022-standard posit32 and posit64 source types.
 * Every function takes and returns the raw encoding word: zero is all-zero
 * and NaR is the sign bit alone. Conversions round once, directly to the
 * destination format; math functions round once to the posit format.
 * Integer results saturate instead of relying on C's undefined
 * out-of-range floating conversion. An IEEE infinity saturates to the
 * largest finite posit of its sign and only NaN becomes NaR. */

uint32_t air_posit32_from_i64(int64_t v);
uint32_t air_posit32_from_u64(uint64_t v);
uint32_t air_posit32_from_f64(double v);
uint32_t air_posit32_from_ld(long double v);
int64_t air_posit32_to_i64(uint32_t p);
uint64_t air_posit32_to_u64(uint32_t p);
double air_posit32_to_f64(uint32_t p);
long double air_posit32_to_ld(uint32_t p);

/* Exact source-text conversion for p32/p64 literals. Returns false when the
 * literal needs more precision than the bounded exact path; callers may then
 * fall back to a host floating conversion. */
bool air_posit32_from_text(const char *text, uint32_t *out);
bool air_posit64_from_text(const char *text, uint64_t *out);

uint32_t air_posit32_from_posit64(uint64_t p);
uint64_t air_posit64_from_posit32(uint32_t p);

uint64_t air_posit64_from_i64(int64_t v);
uint64_t air_posit64_from_u64(uint64_t v);
uint64_t air_posit64_from_f64(double v);
uint64_t air_posit64_from_ld(long double v);
int64_t air_posit64_to_i64(uint64_t p);
uint64_t air_posit64_to_u64(uint64_t p);
double air_posit64_to_f64(uint64_t p);

/* This host can represent every finite P64 exactly in long double and
 * round it directly to IEEE binary32. The compiler uses a float return
 * ABI, not the source program's long-double ABI. */
#if FLT_RADIX == 2 && FLT_MANT_DIG == 24 && FLT_MAX_EXP == 128 && \
    FLT_MIN_EXP == -125 && LDBL_MANT_DIG >= 60 && LDBL_MAX_EXP > 248 && \
    LDBL_MIN_EXP <= -247
#define AIR_POSIT_EXACT_F32 1
float air_posit64_to_f32(uint64_t p);
#else
#define AIR_POSIT_EXACT_F32 0
#endif
long double air_posit64_to_ld(uint64_t p);

/* A posit is true when it is neither zero nor NaR, as in Posit 2022 §5.2. */
bool air_posit32_truth(uint32_t p);
bool air_posit64_truth(uint64_t p);

/* Round-trip decimal text for printf %r/%R. The result points into a small
 * per-thread ring and stays valid across the immediately following calls. */
char *air_posit32_string(uint32_t p);
char *air_posit64_string(uint64_t p);
/* The same text with an explicit significant-digit count (1..20). */
char *air_posit32_string_precision(uint32_t p, int digits);
char *air_posit64_string_precision(uint64_t p, int digits);

uint32_t air_posit32_fabs(uint32_t p);
uint32_t air_posit32_sqrt(uint32_t p);
uint32_t air_posit32_trunc(uint32_t p);
uint32_t air_posit32_floor(uint32_t p);
uint32_t air_posit32_ceil(uint32_t p);
uint32_t air_posit32_round(uint32_t p);
uint32_t air_posit32_fma(uint32_t a, uint32_t b, uint32_t c);
uint32_t air_posit32_pow(uint32_t base, uint32_t exp);
uint32_t air_posit32_fmod(uint32_t x, uint32_t y);

uint64_t air_posit64_fabs(uint64_t p);
uint64_t air_posit64_sqrt(uint64_t p);
uint64_t air_posit64_trunc(uint64_t p);
uint64_t air_posit64_floor(uint64_t p);
uint64_t air_posit64_ceil(uint64_t p);
uint64_t air_posit64_round(uint64_t p);
uint64_t air_posit64_fma(uint64_t a, uint64_t b, uint64_t c);
uint64_t air_posit64_pow(uint64_t base, uint64_t exp);
uint64_t air_posit64_fmod(uint64_t x, uint64_t y);

#ifdef __cplusplus
}
#endif

#endif
