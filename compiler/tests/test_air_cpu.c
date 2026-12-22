#include "air/cpu.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
  unsigned features = air_cpu_features();
  assert(features == air_cpu_features()); /* cached */
#if (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
  assert(features & AIR_CPU_SSE2); /* guaranteed by the x86-64 baseline */
  /* AVX-family bits imply their OS-enabled parent state. */
  if (features & AIR_CPU_AVX2) assert(features & AIR_CPU_AVX);
  if (features & AIR_CPU_AVX512F) assert(features & AIR_CPU_AVX);
#endif
  /* Tests simulate ISA levels instead of requiring the hardware. */
  air_cpu_features_override(AIR_CPU_SSE2 | AIR_CPU_AVX | AIR_CPU_AVX2);
  assert(air_cpu_features() == (AIR_CPU_SSE2 | AIR_CPU_AVX | AIR_CPU_AVX2));
  air_cpu_features_override(AIR_CPU_SSE2);
  assert(air_cpu_features() == AIR_CPU_SSE2);
  air_cpu_features_reset();
  (void)air_cpu_features();
  puts("cpu feature detection passed");
  return 0;
}
