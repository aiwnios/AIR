#ifndef AIR_C23_RV64_ABI_FIXTURE_H
#define AIR_C23_RV64_ABI_FIXTURE_H
#include <stdint.h>
typedef unsigned __int128 Wide;

typedef struct { uint64_t x, y; } Pair;
typedef struct { uint64_t x; double f; } Mixed;
typedef struct { uint64_t x, y, z; } Big;

/* Alternate banks, then overflow both register banks into the stack. */
#define BANKS \
  uint64_t u0, double f0, uint64_t u1, double f1, uint64_t u2, double f2, \
  uint64_t u3, double f3, uint64_t u4, double f4, uint64_t u5, double f5, \
  uint64_t u6, double f6, uint64_t u7, double f7, uint64_t u8, double f8, \
  uint64_t u9, double f9

extern uint64_t abi_bias;
uint64_t abi_banks(BANKS);
Pair abi_pair(Pair x, uint64_t n);
Mixed abi_mixed(Mixed x, uint64_t n, double y);
Big abi_big(Big x, uint64_t n);
uint64_t abi_variadic(double named, uint64_t seed, ...);
uint64_t abi_call_host(uint64_t x, uint64_t (*callback)(uint64_t));
#endif
