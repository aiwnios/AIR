#ifndef AIR_POSIT_INTERNAL_H
#define AIR_POSIT_INTERNAL_H

/* The Posit Standard (2022) numeric model shared by the arithmetic kernel
 * (posit.c) and the conversion/math library (posit_math.c). A finite
 * magnitude is sig * 2^(scale - 63) with sig normalized, and one packer
 * rounds an exact magnitude once, ties to even, using the standard's
 * widened threshold in the tapered regime. Keeping a single copy means the
 * two units cannot disagree about a tie or a NaR case. */

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct { uint64_t sig; int scale; } PositMagnitude;

/* These are the numeric hot path: every operator calls them with a constant
 * payload width, so always inline them and let that width fold. */
#if defined(__GNUC__) || defined(__clang__)
#define POSIT_INLINE __attribute__((always_inline)) static inline
#else
#define POSIT_INLINE static inline
#endif

POSIT_INLINE unsigned posit_lz64(uint64_t x) {
  if (!x) return 64;
#if (defined(__GNUC__) || defined(__clang__)) && ULLONG_MAX == UINT64_MAX
  return (unsigned)__builtin_clzll((unsigned long long)x);
#else
  unsigned n = 0;
  if (!(x >> 32)) { x <<= 32; n += 32; }
  if (!(x >> 48)) { x <<= 16; n += 16; }
  if (!(x >> 56)) { x <<= 8; n += 8; }
  if (!(x >> 60)) { x <<= 4; n += 4; }
  if (!(x >> 62)) { x <<= 2; n += 2; }
  return n + !(x >> 63);
#endif
}

/* Decode a positive finite encoding (the sign bit is already removed) with
 * payload width bits (31 or 63). Zero decodes to a zero magnitude. */
POSIT_INLINE PositMagnitude posit_decode_positive(uint64_t raw, unsigned bits) {
  if (!raw) return (PositMagnitude){0, 0};
  uint64_t top = raw << (64 - bits);
  unsigned first = (unsigned)(top >> 63);
  unsigned run = posit_lz64(first ? ~top : top);
  int regime = first ? (int)run - 1 : -(int)run;
  uint64_t tail = run + 1 < bits ? top << (run + 1) : 0;
  unsigned exponent = (unsigned)(tail >> 62);
  return (PositMagnitude){UINT64_C(1) << 63 | ((tail << 2) >> 1),
                          4 * regime + (int)exponent};
}

/* Round a positive exact magnitude hi:lo * 2^(base - 127) to the nearest
 * posit encoding, ties to even. sticky marks nonzero bits below lo. */
POSIT_INLINE uint64_t posit_pack_positive(uint64_t hi, uint64_t lo, int base,
                                           bool sticky, unsigned bits) {
  if (!(hi | lo)) return 0;
  int max_scale = 4 * ((int)bits - 1);
  uint64_t top = (UINT64_C(1) << bits) - 1;
  if (base >= max_scale) return top;
  if (base <= -max_scale) return 1;

  int regime = base / 4, exponent = base % 4;
  if (exponent < 0) { exponent += 4; --regime; }
  unsigned room;
  uint64_t down;
  if (regime >= 0) {
    unsigned ones = (unsigned)regime + 1;
    down = ((UINT64_C(1) << ones) - 1) << (bits - ones);
    room = bits - ones - 1;
  } else {
    unsigned zeros = (unsigned)-regime;
    room = bits - zeros - 1;
    down = UINT64_C(1) << room;
  }

  if (room >= 2) {
    room -= 2;
    down |= (uint64_t)exponent << room;
    /* When both exponent bits fit, the appended threshold bit is directly
     * in the fraction, so round at that exact binary digit. */
    unsigned cut = 63 - room;
    uint64_t fraction = hi & (UINT64_MAX >> 1);
    down |= fraction >> cut;
    uint64_t guard = UINT64_C(1) << (cut - 1);
    return down + ((fraction & guard) &&
                   (((fraction & (guard - 1)) | lo) || sticky || (down & 1)));
  }
  if (room) down |= (unsigned)exponent >> 1;

  /* In the tapered regime the appended threshold bit may extend the
   * exponent or regime, not the fraction, so compare with the widened
   * (bits+1)-bit midpoint encoding. */
  PositMagnitude threshold = posit_decode_positive((down << 1) | 1, bits + 1);
  int cmp;
  if (base != threshold.scale) cmp = base > threshold.scale ? 1 : -1;
  else if (hi != threshold.sig) cmp = hi > threshold.sig ? 1 : -1;
  else cmp = (lo || sticky) ? 1 : 0;
  if (cmp > 0 || (cmp == 0 && (down & 1))) ++down;
  return down;
}

#undef POSIT_INLINE

#endif
