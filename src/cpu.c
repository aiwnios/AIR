#include "air/cpu.h"

#include <stdatomic.h>

#if (defined(__aarch64__) || defined(__s390x__) || defined(__riscv)) && defined(__linux__)
#include <sys/auxv.h>
#endif
#if defined(__aarch64__) && defined(__APPLE__)
#include <sys/sysctl.h>
#endif

#if defined(__x86_64__) || defined(__i386__)
#if defined(__GNUC__) || defined(__clang__)
static void air_cpuid(unsigned leaf, unsigned sub, unsigned out[4]) {
  __asm__ __volatile__("cpuid"
                       : "=a"(out[0]), "=b"(out[1]), "=c"(out[2]), "=d"(out[3])
                       : "a"(leaf), "c"(sub));
}

static uint64_t air_xgetbv0(void) {
  unsigned lo, hi;
  __asm__ __volatile__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
  return ((uint64_t)hi << 32) | lo;
}
#endif
#endif

/* Deterministic cache descriptors: Intel SDM leaf 4 and AMD extended
 * leaf 0x8000001d. Do not guess L3 from LLC size or aggregate domains. */
size_t air_cpu_l3_bytes(void) {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
  unsigned r[4], leaf;
  air_cpuid(0, 0, r);
  unsigned max_basic = r[0];
  air_cpuid(0x80000000u, 0, r);
  if (r[0] >= 0x8000001du) leaf = 0x8000001du;
  else if (max_basic >= 4) leaf = 4;
  else return 0;
  size_t l3 = 0;
  for (unsigned sub = 0; sub < 32; ++sub) {
    air_cpuid(leaf, sub, r);
    unsigned type = r[0] & 31u;
    if (!type) return l3;
    if (type != 3 || ((r[0] >> 5) & 7u) != 3) continue;
    size_t line = (r[1] & 4095u) + 1u;
    size_t partitions = ((r[1] >> 12) & 1023u) + 1u;
    size_t ways = (r[1] >> 22) + 1u;
    uint64_t sets = (uint64_t)r[2] + 1u;
    size_t bytes = line * partitions * ways;
    if (sets > SIZE_MAX / bytes) return 0;
    bytes *= (size_t)sets;
    if (!l3 || bytes < l3) l3 = bytes;
  }
#endif
  return 0;
}

static unsigned air_cpu_detect(void) {
  unsigned features = 0;
#if (defined(__x86_64__) || defined(__i386__)) && \
    (defined(__GNUC__) || defined(__clang__))
  unsigned r[4];
  air_cpuid(0, 0, r);
  unsigned max_leaf = r[0];
  uint64_t xcr0 = 0;
  int osxsave = 0, avx_hw = 0;
  if (max_leaf >= 1) {
    air_cpuid(1, 0, r);
    if (r[3] & (1u << 26)) features |= AIR_CPU_SSE2; /* EDX.SSE2 */
    if (r[2] & (1u << 19)) features |= AIR_CPU_SSE4_1; /* ECX.SSE4.1 */
    if (r[2] & (1u << 23)) features |= AIR_CPU_POPCNT; /* ECX.POPCNT */
    if (r[2] & (1u << 20)) features |= AIR_CPU_SSE4_2; /* ECX.SSE4.2 */
    if (r[2] & (1u << 25)) features |= AIR_CPU_AES;    /* ECX.AES */
    if (r[2] & (1u << 1)) features |= AIR_CPU_PCLMUL;  /* ECX.PCLMULQDQ */
    osxsave = (r[2] & (1u << 27)) != 0;             /* ECX.OSXSAVE */
    avx_hw = (r[2] & (1u << 28)) != 0;              /* ECX.AVX */
  }
  if (osxsave && avx_hw) {
    xcr0 = air_xgetbv0();
    /* XMM (bit 1) and YMM (bit 2) state must both be enabled by the OS. */
    if ((xcr0 & 0x6) == 0x6) features |= AIR_CPU_AVX;
    if ((features & AIR_CPU_AVX) && (r[2] & (1u << 12))) features |= AIR_CPU_FMA3;
  }
  if (max_leaf >= 7) {
    air_cpuid(7, 0, r);
    if (r[1] & (1u << 3)) features |= AIR_CPU_BMI1;  /* EBX.BMI1 */
    if (r[1] & (1u << 8)) features |= AIR_CPU_BMI2;  /* EBX.BMI2 */
    if (r[1] & (1u << 29)) features |= AIR_CPU_SHA;  /* EBX.SHA */
    if (r[2] & (1u << 8)) features |= AIR_CPU_GFNI;  /* ECX.GFNI */
    if ((features & AIR_CPU_AVX) && (r[1] & (1u << 5)))
      features |= AIR_CPU_AVX2;                      /* EBX.AVX2 */
    /* ZMM state additionally needs opmask, ZMM_Hi256 and Hi16_ZMM. */
    if ((features & AIR_CPU_AVX) && (r[1] & (1u << 16)) &&
        (xcr0 & 0xe6) == 0xe6) {
      features |= AIR_CPU_AVX512F;
      if (r[1] & (1u << 30)) features |= AIR_CPU_AVX512BW;
      if (r[1] & (1u << 31)) features |= AIR_CPU_AVX512VL;
    }
  }
#elif defined(__aarch64__)
  /* ASIMD (NEON) is mandatory in ARMv8.0-A. */
  features |= AIR_CPU_ASIMD;
#if defined(__linux__)
  unsigned long hwcap = getauxval(AT_HWCAP);
  unsigned long hwcap2 = getauxval(AT_HWCAP2);
  if (hwcap & (1ul << 8)) features |= AIR_CPU_ARM_LSE;   /* HWCAP_ATOMICS (ARMv8.1) */
  if (hwcap & (1ul << 22)) features |= AIR_CPU_SVE;      /* HWCAP_SVE */
  if (hwcap2 & (1ul << 1)) features |= AIR_CPU_ARM_SVE2; /* HWCAP2_SVE2 (ARMv9) */
#elif defined(__APPLE__)
  int lse = 0;
  size_t lse_sz = sizeof(lse);
  if (sysctlbyname("hw.optional.arm.FEAT_LSE", &lse, &lse_sz, NULL, 0) == 0 && lse)
    features |= AIR_CPU_ARM_LSE;
#endif
#elif defined(__riscv) && (__riscv_xlen == 64)
#if defined(__linux__)
  unsigned long hwcap = getauxval(AT_HWCAP);
  if (hwcap & (1ul << ('V' - 'A'))) features |= AIR_CPU_RV_V;
  /* Probe Zba/Zbb/V via Linux __NR_riscv_hwprobe (258, key 4 = IMA_EXT_0). */
  struct { int64_t key; uint64_t value; } pair = {4, 0};
  register int64_t a0 __asm__("a0") = (int64_t)(uintptr_t)&pair;
  register int64_t a1 __asm__("a1") = 1;
  register int64_t a2 __asm__("a2") = 0;
  register int64_t a3 __asm__("a3") = 0;
  register int64_t a4 __asm__("a4") = 0;
  register int64_t a7 __asm__("a7") = 258;
  __asm__ __volatile__("ecall"
                       : "+r"(a0)
                       : "r"(a1), "r"(a2), "r"(a3), "r"(a4), "r"(a7)
                       : "memory");
  if (a0 == 0) {
    if (pair.value & (1ull << 2)) features |= AIR_CPU_RV_V;   /* IMA_V */
    if (pair.value & (1ull << 3)) features |= AIR_CPU_RV_ZBA; /* EXT_ZBA */
    if (pair.value & (1ull << 4)) features |= AIR_CPU_RV_ZBB; /* EXT_ZBB */
  }
#endif
#elif defined(__s390x__) && defined(__linux__)
  unsigned long hwcap = getauxval(AT_HWCAP);
  /* HWCAP_S390_STFLE (4 = bit 2): userspace STFLE reads facility bits. */
  uint64_t fac[4] = {0, 0, 0, 0};
  if (hwcap & (1ul << 2)) {
    register uint64_t r0 __asm__("0") = 3; /* 4 doublewords (bits 0..255) */
    __asm__ __volatile__(".insn s,0xb2b00000,%0" /* stfle 0(%0) */
                         : "=Q"(fac), "+d"(r0)
                         :
                         : "cc", "memory");
    /* z/Architecture numbers facility bit b from MSB of doubleword (b>>6). */
    if (fac[0] & (UINT64_C(1) << (63u - 45u)))
      features |= AIR_CPU_S390_Z196; /* bit 45: distinct-operands + LOCGR */
    if (fac[0] & (UINT64_C(1) << (63u - 53u)))
      features |= AIR_CPU_S390_LOC2; /* bit 53: LOCGHI (z13+) */
    if (fac[0] & (UINT64_C(1) << (63u - 61u)))
      features |= AIR_CPU_S390_MI3;  /* bit 61: z15 MI3 (SELGR, NCGRK, POPCNT M3=8) */
    if (fac[1] & (UINT64_C(1) << (63u - (84u - 64u))))
      features |= AIR_CPU_S390_MI4;  /* bit 84: z17 MI4 (CLZG/CTZG/LXA/BDEPG/BEXTG) */
  }
  /* HWCAP_S390_VX (2048 = bit 11), VXE (8192 = bit 13), VXRS_EXT2 (32768 = bit 15).
   * Kernel sets VX iff BOTH CPU and OS save/restore v0..v31 across switches. */
  if (hwcap & (1ul << 11)) {
    features |= AIR_CPU_S390_VX;
    if (hwcap & (1ul << 13)) features |= AIR_CPU_S390_VXE;
    if (hwcap & (1ul << 15)) features |= AIR_CPU_S390_VXE2;
    if (fac[3] & (UINT64_C(1) << (63u - (198u - 192u))))
      features |= AIR_CPU_S390_VEF3; /* bit 198: z17 (arch15) Vector Enhancements 3 */
  }
#endif
  return features;
}

static atomic_uint air_cpu_cached;
static atomic_int air_cpu_ready;

unsigned air_cpu_features(void) {
  if (atomic_load_explicit(&air_cpu_ready, memory_order_acquire))
    return atomic_load_explicit(&air_cpu_cached, memory_order_relaxed);
  unsigned features = air_cpu_detect();
  atomic_store_explicit(&air_cpu_cached, features, memory_order_relaxed);
  atomic_store_explicit(&air_cpu_ready, 1, memory_order_release);
  return features;
}

void air_cpu_features_override(unsigned features) {
  atomic_store_explicit(&air_cpu_cached, features, memory_order_relaxed);
  atomic_store_explicit(&air_cpu_ready, 1, memory_order_release);
}

void air_cpu_features_reset(void) {
  atomic_store_explicit(&air_cpu_ready, 0, memory_order_release);
}
