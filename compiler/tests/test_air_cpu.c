#include "air/cpu.h"
#include "air/isa_features.h"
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
  /* -march mapping under simulated feature masks. */
  {
    AirIsaFeatures isa;
    unsigned v2 = AIR_CPU_SSE2 | AIR_CPU_SSE4_1;
    unsigned v3 = v2 | AIR_CPU_AVX | AIR_CPU_AVX2 | AIR_CPU_FMA3 | AIR_CPU_BMI1 | AIR_CPU_BMI2;
    assert(air_isa_features("native", AIR_CPU_SSE2, &isa));
    assert(isa.target_features == 0 && !isa.use_avx);
    assert(air_isa_features("native", v2, &isa));
    assert(isa.target_features == AIR_FEATURE_SSE4_1);
    /* Named levels describe the target, not the build host. */
    assert(air_isa_features("x86-64-v3", AIR_CPU_SSE2, &isa));
    assert((isa.target_features & AIR_FEATURE_AVX2) && isa.use_avx);
    assert(air_isa_features("x86-64-v3", 0, &isa));
    assert((isa.target_features & AIR_FEATURE_AVX2) && isa.use_avx);
    /* Named levels never pull in a higher level's features. */
    assert(!(isa.target_features & AIR_FEATURE_AVX512F));
    assert(air_isa_features("x86-64-v2", v3 | AIR_CPU_AVX512F, &isa));
    assert(!(isa.target_features & (AIR_FEATURE_AVX2 | AIR_FEATURE_AVX512F)));
    assert(!isa.use_avx);
    assert(air_isa_features("native", v3 | AIR_CPU_AVX512F, &isa));
    assert(isa.target_features & AIR_FEATURE_AVX512F);
    assert(!air_isa_features("not-a-cpu", v3, &isa));
  }
  puts("cpu feature detection passed");
  return 0;
}
