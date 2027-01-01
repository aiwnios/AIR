/* Cached host CPU feature detection for standalone AIR. */
#pragma once
#include <stdint.h>
#include <stddef.h>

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
  AIR_CPU_GFNI = 1u << 12,
  AIR_CPU_POPCNT = 1u << 13,
  AIR_CPU_SSE4_2 = 1u << 14,
  AIR_CPU_AES = 1u << 15,
  AIR_CPU_PCLMUL = 1u << 16,
  AIR_CPU_SHA = 1u << 17,
  /* Not a host probe: a target/backend contract bit (Wasm SIMD128). */
  AIR_CPU_SIMD128 = 1u << 18,
  /* AArch64 ARMv8.1+ / ARMv9 extensions */
  AIR_CPU_ARM_LSE = 1u << 19,
  AIR_CPU_ARM_SVE2 = 1u << 20,
  /* RISC-V 64 extensions (Zba, Zbb, RVV 1.0) */
  AIR_CPU_RV_ZBA = 1u << 21,
  AIR_CPU_RV_ZBB = 1u << 22,
  AIR_CPU_RV_V = 1u << 23,
  /* Linux-on-Z (s390x) facility tiers (z196, z13, z14, z15+) */
  AIR_CPU_S390_Z196 = 1u << 24,  /* STFLE bit 45: distinct-ops + LOCGR */
  AIR_CPU_S390_LOC2 = 1u << 25,  /* STFLE bit 53: LOCGHI (z13+) */
  AIR_CPU_S390_VX = 1u << 26,    /* HWCAP_S390_VX: z13 128-bit Vector Facility */
  AIR_CPU_S390_VXE = 1u << 27,   /* HWCAP_S390_VXE: z14 Vector Enhancements 1 */
  AIR_CPU_S390_VXE2 = 1u << 28,  /* HWCAP_S390_VXE2: z15 Vector Enhancements 2 */
  AIR_CPU_S390_VEF3 = 1u << 29,  /* STFLE bit 198: z17 (arch15) Vector Enhancements 3 */
  AIR_CPU_S390_MI3 = 1u << 30,   /* STFLE bit 61: z15 Misc-Insn-Ext 3 (SELGR, NCGRK, POPCNT M3=8) */
  AIR_CPU_S390_MI4 = 1u << 31    /* STFLE bit 84: z17 (arch15) Misc-Insn-Ext 4 (CLZG/CTZG/LXA/BDEP) */
};

/* The mask is detected once and cached. AVX-family bits are only set when
 * the OS has enabled the matching register state through XCR0, so a client
 * may use them as a bit operations without an illegal-instruction risk on
 * pre-AVX hardware. */
unsigned air_cpu_features(void);

/* Current-core deterministic unified L3 capacity in bytes, or zero when
 * unavailable. Not cached process-wide (heterogeneous cores/cache domains). */
size_t air_cpu_l3_bytes(void);

/* Test hooks: override the cached mask (the vectorizer's differential tests
 * simulate AVX2 this way) and drop the override so the next query probes. */
void air_cpu_features_override(unsigned features);
void air_cpu_features_reset(void);
