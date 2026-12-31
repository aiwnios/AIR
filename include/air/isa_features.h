/* -march name -> AIR target feature mapping. */
#pragma once
#include "cpu.h"
#include "ir.h"
#include <stdio.h>
#include <string.h>

typedef struct {
  uint32_t target_features; /* AIR_FEATURE_* for the AirFunction */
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
    /* Use exactly what CPUID/XGETBV (or HWCAP/STFLE/hwprobe) proved. */
  } else if (!strcmp(name, "x86-64") || !strcmp(name, "baseline") ||
             !strcmp(name, "generic") || !strcmp(name, "x86-64-v1") ||
             !strcmp(name, "z10") || !strcmp(name, "rv64gc")) {
    cpu = 0;
  } else if (!strcmp(name, "x86-64-v2")) {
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
  } else if (!strcmp(name, "armv8-a")) {
    cpu = AIR_CPU_ASIMD;
  } else if (!strcmp(name, "armv8.1-a") || !strcmp(name, "armv8.2-a") ||
             !strcmp(name, "neoverse-n1")) {
    cpu = AIR_CPU_ASIMD | AIR_CPU_ARM_LSE;
  } else if (!strcmp(name, "armv9-a") || !strcmp(name, "neoverse-v2")) {
    cpu = AIR_CPU_ASIMD | AIR_CPU_ARM_LSE | AIR_CPU_SVE | AIR_CPU_ARM_SVE2;
  } else if (!strcmp(name, "rv64gcb") || !strcmp(name, "rva22")) {
    cpu = AIR_CPU_RV_ZBA | AIR_CPU_RV_ZBB;
  } else if (!strcmp(name, "rv64gcv") || !strcmp(name, "rva23")) {
    cpu = AIR_CPU_RV_ZBA | AIR_CPU_RV_ZBB | AIR_CPU_RV_V;
  } else if (!strcmp(name, "z196") || !strcmp(name, "zEC12")) {
    cpu = AIR_CPU_S390_Z196;
  } else if (!strcmp(name, "z13")) {
    cpu = AIR_CPU_S390_Z196 | AIR_CPU_S390_LOC2 | AIR_CPU_S390_VX;
  } else if (!strcmp(name, "z14")) {
    cpu = AIR_CPU_S390_Z196 | AIR_CPU_S390_LOC2 | AIR_CPU_S390_VX |
          AIR_CPU_S390_VXE;
  } else if (!strcmp(name, "z15") || !strcmp(name, "z16")) {
    cpu = AIR_CPU_S390_Z196 | AIR_CPU_S390_LOC2 | AIR_CPU_S390_VX |
          AIR_CPU_S390_VXE | AIR_CPU_S390_VXE2 | AIR_CPU_S390_MI3;
  } else if (!strcmp(name, "z17") || !strcmp(name, "arch15")) {
    cpu = AIR_CPU_S390_Z196 | AIR_CPU_S390_LOC2 | AIR_CPU_S390_VX |
          AIR_CPU_S390_VXE | AIR_CPU_S390_VXE2 | AIR_CPU_S390_VEF3 |
          AIR_CPU_S390_MI3 | AIR_CPU_S390_MI4;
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
  if (cpu & AIR_CPU_ARM_LSE) r.target_features |= AIR_FEATURE_ARM_LSE;
  if (cpu & AIR_CPU_SVE) r.target_features |= AIR_FEATURE_ARM_SVE;
  if (cpu & AIR_CPU_RV_ZBA) r.target_features |= AIR_FEATURE_RV_ZBA;
  if (cpu & AIR_CPU_RV_ZBB) r.target_features |= AIR_FEATURE_RV_ZBB;
  if (cpu & AIR_CPU_RV_V) r.target_features |= AIR_FEATURE_RV_V;
  if (cpu & AIR_CPU_S390_Z196) r.target_features |= AIR_FEATURE_S390_Z196;
  if (cpu & AIR_CPU_S390_LOC2) r.target_features |= AIR_FEATURE_S390_LOC2;
  if (cpu & AIR_CPU_S390_VX) r.target_features |= AIR_FEATURE_S390_VX;
  if (cpu & AIR_CPU_S390_VXE) r.target_features |= AIR_FEATURE_S390_VXE;
  if (cpu & AIR_CPU_S390_VXE2) r.target_features |= AIR_FEATURE_S390_VXE2;
  if (cpu & AIR_CPU_S390_VEF3) r.target_features |= AIR_FEATURE_S390_VEF3;
  if (cpu & AIR_CPU_S390_MI3) r.target_features |= AIR_FEATURE_S390_MI3;
  if (cpu & AIR_CPU_S390_MI4) r.target_features |= AIR_FEATURE_S390_MI4 | AIR_FEATURE_S390_CUSE;
  if (cpu & AIR_CPU_POPCNT) r.target_features |= AIR_FEATURE_X64_POPCNT;
  if (cpu & AIR_CPU_GFNI) r.target_features |= AIR_FEATURE_X64_GFNI;
  if (cpu & AIR_CPU_PCLMUL) r.target_features |= AIR_FEATURE_X64_PCLMUL;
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
