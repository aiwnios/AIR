/* Value and scalar-store recipe for existing bounded constant byte fills.
 * Frontends and targets own alignment, vector prefixes, and fallback policy. */
#pragma once
#include <stdint.h>

enum { AIR_SMALL_FILL_MAX = 128 };

static inline uint64_t air_small_fill_word(uint64_t value) {
  return (value & 255) * UINT64_C(0x0101010101010101);
}

/* A store of width bytes has memset semantics exactly when its low
 * width bytes all equal. High carrier bits are not observed. */
static inline int air_small_fill_byte(uint64_t value, unsigned width,
                                      unsigned *byte) {
  if (!width || width > 8 || !byte) return 0;
  unsigned b = (unsigned)value & 255u;
  uint64_t mask = width == 8 ? UINT64_MAX : (UINT64_C(1) << (width * 8)) - 1;
  if ((value & mask) != (air_small_fill_word(b) & mask)) return 0;
  *byte = b;
  return 1;
}

static inline unsigned air_small_fill_scalar_chunk(unsigned remaining) {
  return remaining >= 8 ? 8 : remaining >= 4 ? 4 : remaining >= 2 ? 2 : remaining;
}
