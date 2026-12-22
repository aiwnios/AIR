/* air_cpu_features() dispatcher for bit primitives. */
#include "bit_impl.h"

#include "air/cpu.h"

static int have_popcnt(void) { return (air_cpu_features() & AIR_CPU_POPCNT) != 0; }
static int have_bmi1(void) { return (air_cpu_features() & AIR_CPU_BMI1) != 0; }

unsigned air_popcount64(uint64_t x) {
  if (have_popcnt() && air_bit_x86_available()) return air_x86_popcount64(x);
  return air_scalar_popcount64(x);
}
unsigned air_clz64(uint64_t x) {
  if (have_bmi1() && air_bit_x86_available()) return air_x86_clz64(x);
  return air_scalar_clz64(x);
}
unsigned air_ctz64(uint64_t x) {
  if (have_bmi1() && air_bit_x86_available()) return air_x86_ctz64(x);
  return air_scalar_ctz64(x);
}
unsigned air_bsr64(uint64_t x) {
  if (have_bmi1() && air_bit_x86_available()) return air_x86_bsr64(x);
  return air_scalar_bsr64(x);
}
