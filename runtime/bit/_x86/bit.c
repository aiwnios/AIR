/* x86 POPCNT/LZCNT/TZCNT/BSR paths, gated at run time by air_cpu_features(). */
#include "../bit_impl.h"

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))

int air_bit_x86_available(void) { return 1; }

__attribute__((target("popcnt")))
unsigned air_x86_popcount64(uint64_t x) { return (unsigned)__builtin_popcountll(x); }

__attribute__((target("lzcnt,bmi")))
unsigned air_x86_clz64(uint64_t x) { return x ? (unsigned)__builtin_clzll(x) : 64; }

__attribute__((target("lzcnt,bmi")))
unsigned air_x86_ctz64(uint64_t x) { return x ? (unsigned)__builtin_ctzll(x) : 64; }

__attribute__((target("lzcnt,bmi")))
unsigned air_x86_bsr64(uint64_t x) { return x ? 63u - (unsigned)__builtin_clzll(x) : 64; }

#else

int air_bit_x86_available(void) { return 0; }
unsigned air_x86_popcount64(uint64_t x) { return air_scalar_popcount64(x); }
unsigned air_x86_clz64(uint64_t x) { return air_scalar_clz64(x); }
unsigned air_x86_ctz64(uint64_t x) { return air_scalar_ctz64(x); }
unsigned air_x86_bsr64(uint64_t x) { return air_scalar_bsr64(x); }

#endif
