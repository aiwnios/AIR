/* -march name -> AIR target feature mapping. */
#pragma once
#include "cpu.h"
#include "ir.h"
#include <stdio.h>
#include <string.h>

typedef struct {
  uint16_t target_features; /* AIR_FEATURE_* for the AirFunction */
  int use_avx;             /* prefer VEX encodings where the backend allows */
  unsigned cpu;            /* CPU mask the decision was based on */
} AirIsaFeatures;

/* Returns 1 when name is known, 0 when it is unknown. The cpu mask is the
 * host CPUID/HWCAP result and is consulted only for -march=native; named
 * levels describe the requested target and work on any host. */
static inline int air_isa_features(const char *name, unsigned cpu,
                                   AirIsaFeatures *out) {
  AirIsaFeatures r = {0, 0, cpu};
  if (!name || !*name) name = "x86-64";
  if (!strcmp(name, "native")) {
    /* Use exactly what CPUID/XGETBV (or HWCAP) proved. */
  } else if (!strcmp(name, "x86-64") || !strcmp(name, "baseline") ||
             !strcmp(name, "generic") || !strcmp(name, "x86-64-v1")) {
    cpu = 0;
  } else if (!strcmp(name, "x86-64-v2")) {
    /* A named level is a target contract, not a host probe: it promises
       exactly its own architectural features and must compile on any host.
       Only -march=native consumes the CPUID mask above. */
    cpu = AIR_CPU_SSE2 | AIR_CPU_SSE4_1 | AIR_CPU_SSE4_2 | AIR_CPU_POPCNT;
  } else if (!strcmp(name, "x86-64-v3") || !strcmp(name, "haswell")) {
    cpu = AIR_CPU_SSE2 | AIR_CPU_SSE4_1 | AIR_CPU_SSE4_2 | AIR_CPU_POPCNT |
          AIR_CPU_AVX | AIR_CPU_AVX2 | AIR_CPU_FMA3 | AIR_CPU_BMI1 |
          AIR_CPU_BMI2;
    if (!strcmp(name, "haswell")) cpu |= AIR_CPU_PCLMUL;
  } else if (!strcmp(name, "x86-64-v4") || !strcmp(name, "skylake-avx512")) {
    cpu = AIR_CPU_SSE2 | AIR_CPU_SSE4_1 | AIR_CPU_SSE4_2 | AIR_CPU_POPCNT |
          AIR_CPU_AVX | AIR_CPU_AVX2 | AIR_CPU_FMA3 | AIR_CPU_BMI1 |
          AIR_CPU_BMI2 | AIR_CPU_AVX512F | AIR_CPU_AVX512BW | AIR_CPU_AVX512VL;
    if (!strcmp(name, "skylake-avx512")) cpu |= AIR_CPU_AES | AIR_CPU_PCLMUL;
  } else {
    return 0;
  }
  r.cpu = cpu;
  if (cpu & AIR_CPU_SSE4_1) r.target_features |= AIR_FEATURE_SSE4_1;
  if (cpu & AIR_CPU_AVX2) r.target_features |= AIR_FEATURE_AVX2;
  if (cpu & AIR_CPU_FMA3) r.target_features |= AIR_FEATURE_FMA3;
  if (cpu & AIR_CPU_BMI1) r.target_features |= AIR_FEATURE_BMI1;
  if (cpu & AIR_CPU_BMI2) r.target_features |= AIR_FEATURE_BMI2;
  if (cpu & AIR_CPU_AVX512F) r.target_features |= AIR_FEATURE_AVX512F;
  r.use_avx = (cpu & (AIR_CPU_AVX | AIR_CPU_AVX2)) != 0;
  *out = r;
  return 1;
}

/* Human-readable one-line summary for the driver. */
static inline const char *air_isa_summary(const char *name,
                                          const AirIsaFeatures *f) {
  static char buf[192];
  snprintf(buf, sizeof buf,
           "-march=%s: cpu=0x%x codegen=%s%s%s%s%s%s",
           name ? name : "x86-64", f->cpu,
           (f->target_features & AIR_FEATURE_AVX2) ? "avx2 " : "",
           (f->target_features & AIR_FEATURE_SSE4_1) ? "sse4.1 " : "",
           (f->target_features & AIR_FEATURE_FMA3) ? "fma3 " : "",
           (f->target_features & AIR_FEATURE_BMI1) ? "bmi1 " : "",
           (f->target_features & AIR_FEATURE_BMI2) ? "bmi2 " : "",
           (f->target_features & AIR_FEATURE_AVX512F) ? "avx512f" : "");
  return buf;
}
