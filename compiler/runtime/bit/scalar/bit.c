/* Portable bit primitives. */
#include "../bit_impl.h"

unsigned air_scalar_popcount64(uint64_t x) {
  x -= (x >> 1) & UINT64_C(0x5555555555555555);
  x = (x & UINT64_C(0x3333333333333333)) + ((x >> 2) & UINT64_C(0x3333333333333333));
  x = (x + (x >> 4)) & UINT64_C(0x0f0f0f0f0f0f0f0f);
  return (unsigned)((x * UINT64_C(0x0101010101010101)) >> 56);
}

unsigned air_scalar_clz64(uint64_t x) {
  if (!x) return 64;
  unsigned n = 0;
  while (!(x & (UINT64_C(1) << 63))) { x <<= 1; n++; }
  return n;
}

unsigned air_scalar_ctz64(uint64_t x) {
  if (!x) return 64;
  unsigned n = 0;
  while (!(x & 1)) { x >>= 1; n++; }
  return n;
}

unsigned air_scalar_bsr64(uint64_t x) {
  return x ? 63 - air_scalar_clz64(x) : 64;
}
