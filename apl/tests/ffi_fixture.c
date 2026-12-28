/* All functions below are trusted, fixed-prototype test code. */
#include <math.h>
#include <stdint.h>
static int32_t calls;
int32_t airpl_test_i32(int32_t x) { return x; }
int64_t airpl_test_i64(int64_t x) { return x; }
double airpl_test_f64(double x) { return x; }
double airpl_test_mix(int32_t x, double y, int64_t z) { return (double)x + y * (double)z; }
void airpl_test_set(int32_t x) { calls=x; }
int32_t airpl_test_step(void) { return ++calls; }
int32_t airpl_test_get(void) { return calls; }
double airpl_test_nonfinite(void) { return INFINITY; }
