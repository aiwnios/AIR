/* Value and scalar-store recipe for existing bounded constant byte fills.
 * Frontends and targets own alignment, vector prefixes, and fallback policy. */
#pragma once
#include <stdint.h>

enum { AIR_SMALL_FILL_MAX = 128 };

static inline uint64_t air_small_fill_word(uint64_t value) {
  return (value & 255) * UINT64_C(0x0101010101010101);
}

static inline unsigned air_small_fill_scalar_chunk(unsigned remaining) {
  return remaining >= 8 ? 8 : remaining >= 4 ? 4 : remaining >= 2 ? 2 : remaining;
}
