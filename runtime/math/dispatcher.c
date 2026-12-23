/* air_cpu_features() dispatcher for double math/conversions. */
#include "math_impl.h"

#include "air/cpu.h"

static unsigned feat(void) { return air_cpu_features(); }
#define AVX2_OK ((feat() & AIR_CPU_AVX2) && air_math_avx2_available())
#define SSE2_OK ((feat() & AIR_CPU_SSE2) && air_math_sse2_available())

#define DISPATCH(name) \
  double air_##name(double x) { \
    if (AVX2_OK) return air_avx2_##name(x); \
    if (SSE2_OK) return air_sse2_##name(x); \
    return air_scalar_##name(x); \
  }
DISPATCH(fabs) DISPATCH(sqrt) DISPATCH(floor) DISPATCH(ceil) DISPATCH(trunc) DISPATCH(round)

double air_min(double a, double b) {
  if (AVX2_OK) return air_avx2_min(a, b);
  if (SSE2_OK) return air_sse2_min(a, b);
  return air_scalar_min(a, b);
}
double air_max(double a, double b) {
  if (AVX2_OK) return air_avx2_max(a, b);
  if (SSE2_OK) return air_sse2_max(a, b);
  return air_scalar_max(a, b);
}
int64_t air_f64_to_i64(double x) {
  if (AVX2_OK) return air_avx2_f64_to_i64(x);
  if (SSE2_OK) return air_sse2_f64_to_i64(x);
  return air_scalar_f64_to_i64(x);
}
uint64_t air_f64_to_u64(double x) {
  if (AVX2_OK) return air_avx2_f64_to_u64(x);
  if (SSE2_OK) return air_sse2_f64_to_u64(x);
  return air_scalar_f64_to_u64(x);
}
double air_i64_to_f64(int64_t x) {
  if (AVX2_OK) return air_avx2_i64_to_f64(x);
  if (SSE2_OK) return air_sse2_i64_to_f64(x);
  return air_scalar_i64_to_f64(x);
}
double air_u64_to_f64(uint64_t x) {
  if (AVX2_OK) return air_avx2_u64_to_f64(x);
  if (SSE2_OK) return air_sse2_u64_to_f64(x);
  return air_scalar_u64_to_f64(x);
}
void air_sqrt_array(double *dst, const double *src, size_t n) {
  if (AVX2_OK) { air_sqrt_array_avx2(dst, src, n); return; }
  if (SSE2_OK) { air_sqrt_array_sse2(dst, src, n); return; }
  air_sqrt_array_scalar(dst, src, n);
}
