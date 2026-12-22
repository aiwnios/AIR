/* Portable double math/conversion baseline. */
#include "../math_impl.h"

#include <math.h>

double air_scalar_fabs(double x) { return __builtin_fabs(x); }

double air_scalar_sqrt(double x) { return __builtin_sqrt(x); }

static double trunc_bits(double x) {
  union { double f; uint64_t u; } v = {x};
  int e = (int)((v.u >> 52) & 0x7ff) - 1023;
  if (e < 0) return (v.u >> 63) ? -0.0 : 0.0;
  if (e >= 52) return x;
  v.u &= ~((UINT64_C(1) << (52 - e)) - 1);
  return v.f;
}

double air_scalar_trunc(double x) { return trunc_bits(x); }

double air_scalar_floor(double x) {
  double t = trunc_bits(x);
  return t > x ? t - 1.0 : t;
}

double air_scalar_ceil(double x) {
  double t = trunc_bits(x);
  return t < x ? t + 1.0 : t;
}

double air_scalar_round(double x) {
  if (x != x || __builtin_fabs(x) >= 4503599627370496.0) return x;
  return x >= 0.0 ? air_scalar_floor(x + 0.5) : air_scalar_ceil(x - 0.5);
}

double air_scalar_min(double a, double b) {
  if (a != a) return b;
  if (b != b) return a;
  return a < b ? a : b;
}

double air_scalar_max(double a, double b) {
  if (a != a) return b;
  if (b != b) return a;
  return a > b ? a : b;
}

int64_t air_scalar_f64_to_i64(double x) {
  if (x != x) return 0;
  if (x >= 9223372036854775807.0) return INT64_MAX;
  if (x <= -9223372036854775808.0) return INT64_MIN;
  return (int64_t)x;
}

uint64_t air_scalar_f64_to_u64(double x) {
  if (x != x || x <= 0.0) return 0;
  if (x >= 18446744073709551615.0) return UINT64_MAX;
  return (uint64_t)x;
}

double air_scalar_i64_to_f64(int64_t x) { return (double)x; }
double air_scalar_u64_to_f64(uint64_t x) { return (double)x; }

void air_sqrt_array_scalar(double *dst, const double *src, size_t n) {
  for (size_t i = 0; i < n; ++i) dst[i] = air_scalar_sqrt(src[i]);
}
