/* SSE2 double math/conversion paths. Original AIR implementation. */
#include "../math_impl.h"

#if defined(__x86_64__) && defined(__SSE2__) && \
    (defined(__GNUC__) || defined(__clang__))
#include <emmintrin.h>

int air_math_sse2_available(void) { return 1; }

double air_sse2_fabs(double x) {
  __m128d v = _mm_set_sd(x);
  return _mm_cvtsd_f64(_mm_andnot_pd(_mm_set_sd(-0.0), v));
}
double air_sse2_sqrt(double x) {
  return _mm_cvtsd_f64(_mm_sqrt_sd(_mm_setzero_pd(), _mm_set_sd(x)));
}
double air_sse2_floor(double x) { return air_scalar_floor(x); }
double air_sse2_ceil(double x) { return air_scalar_ceil(x); }
double air_sse2_trunc(double x) { return air_scalar_trunc(x); }
double air_sse2_round(double x) { return air_scalar_round(x); }
double air_sse2_min(double a, double b) {
  if (a != a) return b;
  if (b != b) return a;
  return _mm_cvtsd_f64(_mm_min_sd(_mm_set_sd(a), _mm_set_sd(b)));
}
double air_sse2_max(double a, double b) {
  if (a != a) return b;
  if (b != b) return a;
  return _mm_cvtsd_f64(_mm_max_sd(_mm_set_sd(a), _mm_set_sd(b)));
}
int64_t air_sse2_f64_to_i64(double x) {
  if (x != x) return 0;
  if (x >= 9223372036854775807.0) return INT64_MAX;
  if (x <= -9223372036854775808.0) return INT64_MIN;
  return (int64_t)_mm_cvttsd_si64(_mm_set_sd(x));
}
uint64_t air_sse2_f64_to_u64(double x) { return air_scalar_f64_to_u64(x); }
double air_sse2_i64_to_f64(int64_t x) {
  return _mm_cvtsd_f64(_mm_cvtsi64_sd(_mm_setzero_pd(), x));
}
double air_sse2_u64_to_f64(uint64_t x) { return air_scalar_u64_to_f64(x); }

void air_sqrt_array_sse2(double *dst, const double *src, size_t n) {
  size_t i = 0;
  for (; i + 2 <= n; i += 2) {
    __m128d x = _mm_loadu_pd(src + i);
    _mm_storeu_pd(dst + i, _mm_sqrt_pd(x));
  }
  for (; i < n; ++i) dst[i] = air_scalar_sqrt(src[i]);
}

#else
int air_math_sse2_available(void) { return 0; }
#define STUB(name) double air_sse2_##name(double x) { return air_scalar_##name(x); }
STUB(fabs) STUB(sqrt) STUB(floor) STUB(ceil) STUB(trunc) STUB(round)
double air_sse2_min(double a, double b) { return air_scalar_min(a, b); }
double air_sse2_max(double a, double b) { return air_scalar_max(a, b); }
int64_t air_sse2_f64_to_i64(double x) { return air_scalar_f64_to_i64(x); }
uint64_t air_sse2_f64_to_u64(double x) { return air_scalar_f64_to_u64(x); }
double air_sse2_i64_to_f64(int64_t x) { return air_scalar_i64_to_f64(x); }
double air_sse2_u64_to_f64(uint64_t x) { return air_scalar_u64_to_f64(x); }

void air_sqrt_array_sse2(double *dst, const double *src, size_t n) {
  size_t i = 0;
  for (; i + 2 <= n; i += 2) {
    __m128d x = _mm_loadu_pd(src + i);
    _mm_storeu_pd(dst + i, _mm_sqrt_pd(x));
  }
  for (; i < n; ++i) dst[i] = air_scalar_sqrt(src[i]);
}
#endif
