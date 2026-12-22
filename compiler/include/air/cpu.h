/* Cached host CPU feature detection for standalone AIR. */
#pragma once
#include <stdint.h>

enum {
  AIR_CPU_SSE2 = 1u << 0,
  AIR_CPU_AVX = 1u << 1,
  AIR_CPU_AVX2 = 1u << 2,
  AIR_CPU_BMI1 = 1u << 3,
  AIR_CPU_BMI2 = 1u << 4,
  AIR_CPU_AVX512F = 1u << 5,
  AIR_CPU_AVX512BW = 1u << 6,
  AIR_CPU_AVX512VL = 1u << 7,
  AIR_CPU_ASIMD = 1u << 8,
  AIR_CPU_SVE = 1u << 9,
  AIR_CPU_SSE4_1 = 1u << 10,
  AIR_CPU_FMA3 = 1u << 11,
  AIR_CPU_POPCNT = 1u << 13,
  AIR_CPU_SSE4_2 = 1u << 14,
  AIR_CPU_AES = 1u << 15,
  AIR_CPU_PCLMUL = 1u << 16,
  AIR_CPU_SHA = 1u << 17,
  /* Not a host probe: a target/backend contract bit (Wasm SIMD128). */
  AIR_CPU_SIMD128 = 1u << 18
};

/* The mask is detected once and cached. AVX-family bits are only set when
 * the OS has enabled the matching register state through XCR0, so a client
 * may use them as a bit operations without an illegal-instruction risk on
 * pre-AVX hardware. */
unsigned air_cpu_features(void);

/* Test hooks: override the cached mask (the vectorizer's differential tests
 * simulate AVX2 this way) and drop the override so the next query probes. */
void air_cpu_features_override(unsigned features);
void air_cpu_features_reset(void);
