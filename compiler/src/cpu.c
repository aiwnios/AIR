#include "air/cpu.h"

#include <stdatomic.h>

#if defined(__aarch64__) && defined(__linux__)
#include <sys/auxv.h>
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
#elif defined(__aarch64__) && defined(__linux__)
  unsigned long hwcap = getauxval(AT_HWCAP);
  if (hwcap & (1ul << 1)) features |= AIR_CPU_ASIMD; /* HWCAP_ASIMD */
  if (hwcap & (1ul << 22)) features |= AIR_CPU_SVE;  /* HWCAP_SVE */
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
