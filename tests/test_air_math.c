#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "air/cpu.h"
#include "../runtime/math/math_impl.h"

static uint64_t bits(double x) { uint64_t u; memcpy(&u, &x, 8); return u; }
static int same(double a, double b) {
  if (a != a && b != b) return 1; /* both NaN */
  return bits(a) == bits(b);
}

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
  return t.tv_sec + 1e-9 * t.tv_nsec;
}

int main(void) {
  static const double vals[] = {0.0, -0.0, 1.0, -1.0, 0.5, -0.5, 1.5, -1.5,
    2.5, -2.5, 1e-300, -1e-300, 1e300, -1e300, 4503599627370495.5,
    -4503599627370495.5, 9223372036854775807.0, -9223372036854775808.0,
    3.141592653589793, -2.718281828459045};
  double nan = __builtin_nan(""), inf = __builtin_inf();
  for (unsigned i = 0; i < sizeof vals / sizeof *vals; ++i) {
    double x = vals[i];
    assert(same(air_fabs(x), air_scalar_fabs(x)));
    assert(same(air_sqrt(x), air_scalar_sqrt(x)));
    assert(same(air_floor(x), air_scalar_floor(x)));
    assert(same(air_ceil(x), air_scalar_ceil(x)));
    assert(same(air_trunc(x), air_scalar_trunc(x)));
    assert(same(air_round(x), air_scalar_round(x)));
    assert(air_f64_to_i64(x) == air_scalar_f64_to_i64(x));
    assert(air_f64_to_u64(x) == air_scalar_f64_to_u64(x));
    assert(same(air_i64_to_f64((int64_t)x), air_scalar_i64_to_f64((int64_t)x)));
    assert(same(air_u64_to_f64((uint64_t)x), air_scalar_u64_to_f64((uint64_t)x)));
  }
  assert(same(air_sqrt(nan), air_scalar_sqrt(nan)));
  assert(same(air_floor(inf), air_scalar_floor(inf)));
  assert(same(air_min(1.0, nan), air_scalar_min(1.0, nan)));
  assert(same(air_max(nan, 2.0), air_scalar_max(nan, 2.0)));

  /* Rough per-op cost table over a mixed array. */
  enum { N = 4096 };
  static double in[N];
  for (unsigned i = 0; i < N; ++i) in[i] = (double)(i * 37 % 1000) / 7.0 - 70.0;
  for (unsigned round = 0; round < 2; ++round) {
    double t0 = now(); double s = 0;
    for (unsigned r = 0; r < 400; ++r) for (unsigned i = 0; i < N; ++i) s += air_scalar_sqrt(in[i]);
    double t1 = now();
    for (unsigned r = 0; r < 400; ++r) for (unsigned i = 0; i < N; ++i) s += air_sqrt(in[i]);
    double t2 = now();
    if (!round) continue;
    printf("sqrt: scalar %.2f ns/op, air %.2f ns/op (sink %g)\n",
           1e9 * (t1 - t0) / (400.0 * N), 1e9 * (t2 - t1) / (400.0 * N), s);
  }
  puts("math/conversions passed");
  return 0;
}
