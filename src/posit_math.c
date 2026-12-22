#include "air/posit_math.h"
#include "posit_internal.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* Posit Standard (2022), §§3.3, 4.1, 5.1 and 5.4:
 * https://posithub.org/docs/posit_standard-2.pdf
 *
 * This is the frontend-facing numeric support library. Arithmetic stays in
 * posit.c; this file only converts between posit words and ordinary scalar
 * values and evaluates the elementary functions that math.h names. The
 * decoder and packer come from posit_internal.h, the same normalized-
 * significand model the arithmetic kernel uses. */

/* Round a positive exact value (with an optional sticky bit below sig) to
 * the nearest posit encoding, ties to even. */
static uint64_t posit_encode_positive(PositMagnitude v, bool sticky,
                                     unsigned bits) {
  return posit_pack_positive(v.sig, 0, v.scale, sticky, bits);
}

static uint64_t posit_encode(bool negative, PositMagnitude v, bool sticky,
                            unsigned bits) {
  uint64_t sign = UINT64_C(1) << bits;
  uint64_t mask = sign | (sign - 1);
  uint64_t mag = posit_encode_positive(v, sticky, bits);
  if (negative && mag) return ((0 - mag) & mask) | sign;
  return mag;
}

static uint64_t posit_nar(unsigned bits) { return UINT64_C(1) << bits; }

static PositMagnitude posit_from_u64_magnitude(uint64_t n) {
  if (!n) return (PositMagnitude){0, 0};
  unsigned lz = posit_lz64(n);
  return (PositMagnitude){n << lz, 63 - (int)lz};
}

/* Integer part and whether any fraction bit was discarded. */
static uint64_t posit_integer_part(PositMagnitude v, bool *fraction) {
  if (v.scale >= 63) { *fraction = false; return v.sig; }
  unsigned shift = (unsigned)(63 - v.scale);
  if (shift >= 64) { *fraction = v.sig != 0; return 0; }
  *fraction = (v.sig & ((UINT64_C(1) << shift) - 1)) != 0;
  return v.sig >> shift;
}

static uint64_t posit_to_magnitude(uint64_t raw, unsigned bits) {
  uint64_t mask = (UINT64_C(1) << bits) - 1;
  return (raw >> bits) ? (0 - raw) & mask : raw & mask;
}

static bool posit_is_negative(uint64_t raw, unsigned bits) {
  return (raw >> bits) != 0;
}

static uint64_t posit_unsigned_value(PositMagnitude v, bool *overflow) {
  *overflow = false;
  if (v.scale >= 63) {
    unsigned shift = (unsigned)(v.scale - 63);
    if (!shift) return v.sig;
    if (shift >= 64 || (v.sig >> (64 - shift)) != 0) {
      *overflow = true;
      return UINT64_MAX;
    }
    return v.sig << shift;
  }
  unsigned shift = (unsigned)(63 - v.scale);
  return shift >= 64 ? 0 : v.sig >> shift;
}

static int64_t posit_to_i64(uint64_t raw, unsigned bits) {
  if (raw == posit_nar(bits)) return 0;
  bool negative = posit_is_negative(raw, bits);
  PositMagnitude v = posit_decode_positive(posit_to_magnitude(raw, bits), bits);
  bool overflow;
  uint64_t magnitude = posit_unsigned_value(v, &overflow);
  if (negative) {
    if (overflow || magnitude > (UINT64_C(1) << 63)) return INT64_MIN;
    return (int64_t)(0 - magnitude);
  }
  if (overflow || magnitude > (uint64_t)INT64_MAX) return INT64_MAX;
  return (int64_t)magnitude;
}

static uint64_t posit_to_u64(uint64_t raw, unsigned bits) {
  if (raw == posit_nar(bits) || posit_is_negative(raw, bits)) return 0;
  PositMagnitude v = posit_decode_positive(raw, bits);
  bool overflow;
  uint64_t magnitude = posit_unsigned_value(v, &overflow);
  return overflow ? UINT64_MAX : magnitude;
}

static long double posit_to_ld(uint64_t raw, unsigned bits) {
  if (raw == posit_nar(bits)) return NAN;
  if (!raw) return 0.0L;
  bool negative = posit_is_negative(raw, bits);
  PositMagnitude v = posit_decode_positive(posit_to_magnitude(raw, bits), bits);
  long double magnitude = ldexpl((long double)v.sig, v.scale - 63);
  return negative ? -magnitude : magnitude;
}

/* IEEE infinities are an overflow, not a "not a real": saturate to the
 * largest finite posit of the same sign, as the arithmetic kernel does.
 * Only NaN becomes NaR. */
static uint64_t posit_from_overflow(bool negative, unsigned bits) {
  uint64_t sign = UINT64_C(1) << bits;
  return negative ? sign | 1 : sign - 1;
}

static uint64_t posit_from_f64(double x, unsigned bits) {
  if (x != x) return posit_nar(bits);
  if (isinf(x)) return posit_from_overflow(x < 0, bits);
  bool negative = signbit(x);
  if (x == 0) return 0;
  uint64_t word;
  memcpy(&word, &x, sizeof word);
  unsigned exponent = (unsigned)((word >> 52) & 0x7ff);
  uint64_t fraction = word & ((UINT64_C(1) << 52) - 1);
  PositMagnitude v;
  if (!exponent) {
    if (!fraction) return 0;
    unsigned lz = posit_lz64(fraction);
    v = (PositMagnitude){fraction << lz, -1011 - (int)lz};
  } else {
    v = (PositMagnitude){((UINT64_C(1) << 52) | fraction) << 11,
                         (int)exponent - 1023};
  }
  return posit_encode(negative, v, false, bits);
}

static uint64_t posit_from_ld(long double x, unsigned bits) {
  if (x != x) return posit_nar(bits);
  if (isinf(x)) return posit_from_overflow(x < 0, bits);
  bool negative = signbit(x);
  if (x == 0) return 0;
  int exponent;
  long double fraction = frexpl(negative ? -x : x, &exponent);
  uint64_t sig = (uint64_t)ldexpl(fraction, 64);
  bool sticky = ldexpl((long double)sig, -64) != fraction;
  return posit_encode(negative, (PositMagnitude){sig, exponent - 1}, sticky,
                      bits);
}

static bool posit_truth(uint64_t raw, unsigned bits) {
  return raw != 0 && raw != posit_nar(bits);
}

static uint64_t posit_fabs(uint64_t raw, unsigned bits) {
  if (raw == posit_nar(bits)) return raw;
  return posit_to_magnitude(raw, bits);
}

#if defined(__SIZEOF_INT128__)
__extension__ typedef unsigned __int128 PositWide;
static PositWide posit_isqrt(PositWide n) {
  PositWide root = 0, bit = (PositWide)1 << 126;
  while (bit > n) bit >>= 2;
  while (bit) {
    if (n >= root + bit) {
      n -= root + bit;
      root = (root >> 1) + bit;
    } else {
      root >>= 1;
    }
    bit >>= 2;
  }
  return root;
}
#endif

static uint64_t posit_sqrt(uint64_t raw, unsigned bits) {
  if (raw == posit_nar(bits)) return raw;
  if (posit_is_negative(raw, bits)) return posit_nar(bits);
  if (!raw) return 0;
  PositMagnitude v = posit_decode_positive(raw, bits);
#if defined(__SIZEOF_INT128__)
  /* N = floor(sqrt(x) * 2^(63-e)) is the exact normalized significand;
     the remainder decides the sticky bit for one final posit rounding. */
  int e = v.scale >> 1;
  PositWide radicand = (PositWide)v.sig << (63 + (v.scale & 1));
  PositWide root = posit_isqrt(radicand);
  bool sticky = root * root != radicand;
  return posit_encode_positive((PositMagnitude){(uint64_t)root, e}, sticky, bits);
#else
  return posit_from_ld(sqrtl(posit_to_ld(raw, bits)), bits);
#endif
}

enum { POSIT_TRUNC, POSIT_FLOOR, POSIT_CEIL, POSIT_ROUND };

static uint64_t posit_integral(uint64_t raw, unsigned bits, int mode) {
  if (raw == posit_nar(bits)) return raw;
  bool negative = posit_is_negative(raw, bits);
  if (!raw) return 0;
  PositMagnitude v = posit_decode_positive(posit_to_magnitude(raw, bits), bits);
  if (v.scale >= 63) return raw;
  bool fraction;
  uint64_t magnitude = posit_integer_part(v, &fraction);
  if (fraction) {
    if (mode == POSIT_FLOOR) {
      if (negative) ++magnitude;
    } else if (mode == POSIT_CEIL) {
      if (!negative) ++magnitude;
    } else if (mode == POSIT_ROUND && v.scale < 63) {
      unsigned shift = (unsigned)(63 - v.scale);
      if (shift <= 64 && ((v.sig >> (shift - 1)) & 1)) ++magnitude;
    }
  }
  PositMagnitude result = posit_from_u64_magnitude(magnitude);
  return posit_encode(negative && magnitude, result, false, bits);
}

/* Exact fused multiply-add (a*b + c) rounded once to the destination posit.
 * Both the 128-bit product P and the 64-bit addend Q (widened to 128 bits)
 * are normalized so bit 127 is set before alignment. Shifting only the smaller
 * magnitude right eliminates any possibility of MSB truncation across large
 * scale separations; a 1-bit guard handles exact cancellation when diff == 1. */
static uint64_t posit_fma(uint64_t a, uint64_t b, uint64_t c, unsigned bits) {
  if (a == posit_nar(bits) || b == posit_nar(bits) || c == posit_nar(bits))
    return posit_nar(bits);

  bool prod_negative = posit_is_negative(a, bits) != posit_is_negative(b, bits);
  bool c_negative = posit_is_negative(c, bits);
  PositMagnitude x = posit_decode_positive(posit_to_magnitude(a, bits), bits);
  PositMagnitude y = posit_decode_positive(posit_to_magnitude(b, bits), bits);
  PositMagnitude z = posit_decode_positive(posit_to_magnitude(c, bits), bits);

  bool have_product = x.sig && y.sig;
  bool have_c = z.sig != 0;
  if (!have_product && !have_c) return 0;
  if (!have_product) return c;

#if defined(__SIZEOF_INT128__)
  __extension__ typedef unsigned __int128 PositWide;
  PositWide product = (PositWide)x.sig * (PositWide)y.sig;
  uint64_t p_hi = (uint64_t)(product >> 64), p_lo = (uint64_t)product;
#else
  uint64_t p_hi = 0, p_lo = 0;
  {
    uint64_t xh = x.sig >> 32, yh = y.sig >> 32;
    uint64_t xl = (uint32_t)x.sig, yl = (uint32_t)y.sig;
    uint64_t ll = xl * yl, lh = xl * yh + (ll >> 32);
    uint64_t hl = xh * yl + (lh & UINT32_MAX);
    p_hi = xh * yh + (lh >> 32) + (hl >> 32);
    p_lo = (hl << 32) | (uint32_t)ll;
  }
#endif
  int p_scale = x.scale + y.scale + 1;
  if (!(p_hi & (UINT64_C(1) << 63))) {
    p_hi = (p_hi << 1) | (p_lo >> 63);
    p_lo <<= 1;
    --p_scale;
  }

  if (!have_c) {
    return posit_encode(prod_negative, (PositMagnitude){p_hi, p_scale},
                        p_lo != 0, bits);
  }

  uint64_t q_hi = z.sig, q_lo = 0;
  int q_scale = z.scale;

  /* Order operands so (b_hi:b_lo, b_scale) >= (s_hi:s_lo, s_scale). */
  int cmp = p_scale != q_scale ? (p_scale > q_scale ? 1 : -1)
          : p_hi != q_hi ? (p_hi > q_hi ? 1 : -1)
          : p_lo != q_lo ? (p_lo > q_lo ? 1 : -1) : 0;
  bool b_neg = prod_negative, s_neg = c_negative;
  uint64_t b_hi = p_hi, b_lo = p_lo, s_hi = q_hi, s_lo = q_lo;
  int b_scale = p_scale, s_scale = q_scale;
  if (cmp < 0) {
    b_neg = c_negative; s_neg = prod_negative;
    b_hi = q_hi; b_lo = q_lo; b_scale = q_scale;
    s_hi = p_hi; s_lo = p_lo; s_scale = p_scale;
  } else if (cmp == 0 && b_neg != s_neg) {
    return 0;
  }

  bool same_sign = (b_neg == s_neg);
  int diff = b_scale - s_scale;
  int r_scale = b_scale;
  uint64_t r_hi, r_lo;
  bool sticky = false;

  if (diff >= 128) {
    /* Every bit of the smaller magnitude lies strictly below big's LSB. */
    if (same_sign) {
      r_hi = b_hi;
      r_lo = b_lo;
      sticky = true;
    } else if (b_hi == (UINT64_C(1) << 63) && b_lo == 0) {
      /* big - tiny is in (2^127 - 1, 2^127); normalized at b_scale - 1 the
         top 64 bits are all ones with a strictly positive remainder. */
      r_hi = UINT64_MAX;
      r_lo = UINT64_MAX;
      --r_scale;
      sticky = true;
    } else {
      r_lo = b_lo - 1;
      r_hi = b_hi - (b_lo == 0);
      sticky = true;
    }
  } else if (diff == 1 && !same_sign) {
    /* Keep the shifted-out half-LSB bit so near-exact cancellation at
       diff == 1 remains lossless in 129 bits. */
    uint64_t s_guard = s_lo & 1;
    uint64_t sh = s_hi >> 1;
    uint64_t sl = (s_hi << 63) | (s_lo >> 1);
    uint64_t borrow = s_guard;
    uint64_t lo_diff = b_lo - sl;
    uint64_t b1 = b_lo < sl;
    r_lo = lo_diff - borrow;
    b1 |= lo_diff < borrow;
    r_hi = b_hi - sh - b1;
    uint64_t r_guard = s_guard;
    if (!r_hi && !r_lo) {
      if (!r_guard) return 0;
      r_hi = UINT64_C(1) << 63;
      r_lo = 0;
      r_scale -= 128;
    } else {
      while (!(r_hi & (UINT64_C(1) << 63))) {
        r_hi = (r_hi << 1) | (r_lo >> 63);
        r_lo = (r_lo << 1) | r_guard;
        r_guard = 0;
        --r_scale;
      }
      sticky = (r_lo != 0) || (r_guard != 0);
    }
  } else {
    unsigned udiff = (unsigned)diff;
    uint64_t sh, sl;
    bool s_sticky = false;
    if (udiff == 0) {
      sh = s_hi; sl = s_lo;
    } else if (udiff < 64) {
      s_sticky = (s_lo & ((UINT64_C(1) << udiff) - 1)) != 0;
      sl = (s_hi << (64 - udiff)) | (s_lo >> udiff);
      sh = s_hi >> udiff;
    } else if (udiff == 64) {
      s_sticky = s_lo != 0;
      sl = s_hi;
      sh = 0;
    } else {
      unsigned rem = udiff - 64;
      s_sticky = s_lo != 0 || (s_hi & ((UINT64_C(1) << rem) - 1)) != 0;
      sl = s_hi >> rem;
      sh = 0;
    }

    if (same_sign) {
      uint64_t lo_sum = b_lo + sl;
      uint64_t c0 = lo_sum < b_lo;
      uint64_t hi_sum = b_hi + sh;
      uint64_t carry = (hi_sum < b_hi) || (hi_sum + c0 < hi_sum);
      r_lo = lo_sum;
      r_hi = hi_sum + c0;
      if (carry) {
        s_sticky |= (r_lo & 1) != 0;
        r_lo = (r_hi << 63) | (r_lo >> 1);
        r_hi = (UINT64_C(1) << 63) | (r_hi >> 1);
        ++r_scale;
      }
      sticky = (r_lo != 0) || s_sticky;
    } else {
      uint64_t borrow = s_sticky ? 1 : 0;
      uint64_t lo_diff = b_lo - sl;
      uint64_t b1 = b_lo < sl;
      r_lo = lo_diff - borrow;
      b1 |= lo_diff < borrow;
      r_hi = b_hi - sh - b1;
      if (!r_hi && !r_lo && !s_sticky) return 0;
      while (!(r_hi & (UINT64_C(1) << 63))) {
        r_hi = (r_hi << 1) | (r_lo >> 63);
        r_lo <<= 1;
        --r_scale;
      }
      sticky = (r_lo != 0) || s_sticky;
    }
  }

  return posit_encode(b_neg, (PositMagnitude){r_hi, r_scale}, sticky, bits);
}

/* Exact posit remainder x - trunc(x / y) * y computed by binary modular
 * reduction on the decoded significands. Because posit scales are bounded
 * (|scale| <= 4*(bits-1)), the reduction takes at most ~500 steps for p64
 * with zero intermediate rounding error. */
static uint64_t posit_fmod(uint64_t x, uint64_t y, unsigned bits) {
  if (x == posit_nar(bits) || y == posit_nar(bits) || !y)
    return posit_nar(bits);
  if (!x) return 0;
  bool x_neg = posit_is_negative(x, bits);
  PositMagnitude xm = posit_decode_positive(posit_to_magnitude(x, bits), bits);
  PositMagnitude ym = posit_decode_positive(posit_to_magnitude(y, bits), bits);
  if (xm.scale < ym.scale || (xm.scale == ym.scale && xm.sig < ym.sig))
    return x;
  int steps = xm.scale - ym.scale;
  uint64_t r = xm.sig;
  if (r >= ym.sig) r -= ym.sig;
  for (int i = 0; i < steps; ++i) {
    bool carry = (r >> 63) != 0;
    r <<= 1;
    if (carry || r >= ym.sig) r -= ym.sig;
  }
  if (!r) return 0;
  unsigned lz = posit_lz64(r);
  return posit_encode(x_neg, (PositMagnitude){r << lz, ym.scale - (int)lz},
                      false, bits);
}

/* Posit exponentiation base^exp. Handles NaR, zero, negative bases with
 * integer exponents (rejecting non-integer exponents on negative bases as
 * NaR), and rounds the extended-precision result once to the posit format. */
static uint64_t posit_pow(uint64_t base, uint64_t exp, unsigned bits) {
  uint64_t nar = posit_nar(bits);
  uint64_t one = UINT64_C(1) << (bits - 1);
  if (base == nar || exp == nar) return nar;
  if (!exp) return one;
  if (!base) return posit_is_negative(exp, bits) ? nar : 0;
  if (base == one) return one;

  bool base_neg = posit_is_negative(base, bits);
  bool exp_int = false, exp_odd = false;
  if (base_neg) {
    PositMagnitude em = posit_decode_positive(posit_to_magnitude(exp, bits), bits);
    if (em.scale >= 63) {
      exp_int = true;
      exp_odd = (em.scale == 63) && ((em.sig & 1) != 0);
    } else if (em.scale >= 0) {
      unsigned shift = (unsigned)(63 - em.scale);
      if ((em.sig & ((UINT64_C(1) << shift) - 1)) == 0) {
        exp_int = true;
        exp_odd = ((em.sig >> shift) & 1) != 0;
      }
    }
    if (!exp_int) return nar;
  }

  long double b_ld = posit_to_ld(base_neg ? posit_to_magnitude(base, bits) : base, bits);
  long double e_ld = posit_to_ld(exp, bits);
  long double r_ld = powl(b_ld, e_ld);
  if (base_neg && exp_odd) r_ld = -r_ld;
  return posit_from_ld(r_ld, bits);
}

/* Enough live slots for nested argument lists; the ring never hands the
 * same buffer to two conversions that a single printf can still consume.
 * The C23 frontend admits at most 64 rewritten conversions per call. */
#define POSIT_STRING_SLOTS 64
#define POSIT_STRING_SIZE 40
static _Thread_local char posit32_strings[POSIT_STRING_SLOTS][POSIT_STRING_SIZE];
static _Thread_local char posit64_strings[POSIT_STRING_SLOTS][POSIT_STRING_SIZE];
static _Thread_local unsigned posit32_string_next, posit64_string_next;

static char *posit_string(char (*slots)[POSIT_STRING_SIZE], unsigned *next,
                          bool nar, long double value, int digits) {
  char *out = slots[(*next)++ % POSIT_STRING_SLOTS];
  if (nar) memcpy(out, "NaR", 4);
  else snprintf(out, POSIT_STRING_SIZE, "%.*Lg", digits, value);
  return out;
}

char *air_posit32_string(uint32_t p) {
  return posit_string(posit32_strings, &posit32_string_next,
                      p == (UINT32_C(1) << 31), air_posit32_to_ld(p), 11);
}

char *air_posit64_string(uint64_t p) {
  return posit_string(posit64_strings, &posit64_string_next,
                      p == (UINT64_C(1) << 63), air_posit64_to_ld(p), 20);
}

/* Explicit printf precision: at most 20 significant digits, still from the
 * exact long double value. Fewer than one digit is one digit. */
char *air_posit32_string_precision(uint32_t p, int digits) {
  if (digits < 1) digits = 1;
  if (digits > 20) digits = 20;
  return posit_string(posit32_strings, &posit32_string_next,
                      p == (UINT32_C(1) << 31), air_posit32_to_ld(p), digits);
}

char *air_posit64_string_precision(uint64_t p, int digits) {
  if (digits < 1) digits = 1;
  if (digits > 20) digits = 20;
  return posit_string(posit64_strings, &posit64_string_next,
                      p == (UINT64_C(1) << 63), air_posit64_to_ld(p), digits);
}

#if defined(__SIZEOF_INT128__)
/* Exact literal conversion: a 256-bit fixed accumulator covers every decimal
   or hexadecimal significand that can still change a 64-bit Posit
   significand. Inputs that outgrow it decline, and the caller falls back. */
typedef struct { uint64_t w[4]; } PositBig;
__extension__ typedef unsigned __int128 PositBigWide;

static bool posit_big_mul(PositBig *x, uint32_t m) {
  uint64_t carry = 0;
  for (unsigned i = 0; i < 4; ++i) {
    PositBigWide p = (PositBigWide)x->w[i] * m + carry;
    x->w[i] = (uint64_t)p;
    carry = (uint64_t)(p >> 64);
  }
  return !carry;
}

static bool posit_big_add(PositBig *x, uint32_t v) {
  uint64_t carry = v;
  for (unsigned i = 0; i < 4 && carry; ++i) {
    uint64_t sum = x->w[i] + carry;
    carry = sum < x->w[i];
    x->w[i] = sum;
  }
  return !carry;
}

static bool posit_big_shift(PositBig *x, unsigned bits) {
  if (!bits) return true;
  unsigned words = bits / 64, offset = bits % 64;
  if (words >= 4) {
    for (unsigned i = 0; i < 4; ++i)
      if (x->w[i]) return false;
    return true;
  }
  /* Refuse a shift that would discard nonzero bits: whole words above the
     destination plus the top bits of the last surviving word. */
  bool lost = false;
  for (unsigned i = 4 - words; i < 4; ++i) lost |= x->w[i] != 0;
  if (offset) lost |= (x->w[3 - words] >> (64 - offset)) != 0;
  if (lost) return false;
  for (unsigned i = 4; i-- > words;)
    x->w[i] = x->w[i - words];
  for (unsigned i = 0; i < words; ++i) x->w[i] = 0;
  if (offset)
    for (unsigned i = 4; i-- > 0;)
      x->w[i] = (x->w[i] << offset) |
                (i ? x->w[i - 1] >> (64 - offset) : 0);
  return true;
}

static unsigned posit_big_remainder(PositBig *x, uint32_t divisor) {
  uint64_t rem = 0;
  for (unsigned i = 4; i-- > 0;) {
    PositBigWide cur = ((PositBigWide)rem << 64) | x->w[i];
    x->w[i] = (uint64_t)(cur / divisor);
    rem = (uint64_t)(cur % divisor);
  }
  return (unsigned)rem;
}

static bool posit_big_zero(const PositBig *x) {
  return !(x->w[0] | x->w[1] | x->w[2] | x->w[3]);
}

static unsigned posit_big_bits(const PositBig *x) {
  for (unsigned i = 4; i-- > 0;)
    if (x->w[i]) return i * 64 + 64 - posit_lz64(x->w[i]);
  return 0;
}

static unsigned posit_big_bit(const PositBig *x, unsigned bit) {
  return (unsigned)((x->w[bit / 64] >> (bit % 64)) & 1);
}

/* Top 64 bits and whether anything below them is nonzero. */
static uint64_t posit_big_top(const PositBig *x, bool *sticky) {
  unsigned bits = posit_big_bits(x);
  if (bits <= 64) { *sticky = false; return x->w[0] << (64 - bits); }
  unsigned start = bits - 64;
  uint64_t sig = 0;
  for (unsigned j = 0; j < 64 && start + j < bits; ++j)
    sig |= (uint64_t)posit_big_bit(x, start + j) << j;
  *sticky = false;
  for (unsigned i = 0; i < start; ++i)
    if (posit_big_bit(x, i)) { *sticky = true; break; }
  return sig;
}
#endif

static bool posit_from_text(const char *text, unsigned bits, uint64_t *out) {
#if !defined(__SIZEOF_INT128__)
  (void)text; (void)bits; (void)out;
  return false;
#else
  if (!text || !*text) return false;
  bool negative = false;
  if (*text == '+' || *text == '-') negative = *text++ == '-';
  PositBig value = {{0, 0, 0, 0}};
  int exponent10 = 0, exponent2 = 0;
  bool hex = text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
  unsigned base = hex ? 16 : 10;
  if (hex) text += 2;
  long fraction_digits = 0;
  bool dot = false, any = false;
  for (; *text; ++text) {
    if (*text == '.') {
      if (dot) return false;
      dot = true;
      continue;
    }
    unsigned digit;
    if (*text >= '0' && *text <= '9') digit = (unsigned)(*text - '0');
    else if (hex && *text >= 'a' && *text <= 'f') digit = (unsigned)(*text - 'a' + 10);
    else if (hex && *text >= 'A' && *text <= 'F') digit = (unsigned)(*text - 'A' + 10);
    else break;
    if (digit >= base) return false;
    if (!posit_big_mul(&value, base) || !posit_big_add(&value, digit)) return false;
    if (dot) ++fraction_digits;
    any = true;
  }
  if (!any) return false;
  if (*text == 'e' || *text == 'E' || *text == 'p' || *text == 'P') {
    bool exp_negative = false;
    ++text;
    if (*text == '+' || *text == '-') exp_negative = *text++ == '-';
    int exp = 0;
    if (!(*text >= '0' && *text <= '9')) return false;
    while (*text >= '0' && *text <= '9') {
      if (exp > 100000) return false;
      exp = exp * 10 + (*text++ - '0');
    }
    if (*text) return false;
    if (exp_negative) exp = -exp;
    if (hex) exponent2 = exp;
    else exponent10 = exp;
  } else if (*text) return false;
  if (posit_big_zero(&value)) { *out = 0; return true; }

  bool extra_sticky = false;
  if (hex) {
    exponent2 -= 4 * (int)fraction_digits;
  } else {
    exponent10 -= (int)fraction_digits;
    if (exponent10 >= 0) {
      for (int i = 0; i < exponent10; ++i)
        if (!posit_big_mul(&value, 5)) return false;
      exponent2 = exponent10;
    } else {
      const int min_scale = -4 * ((int)bits - 1);
      const int length = (int)posit_big_bits(&value);
      /* The coefficient is nonzero and below 2^length. Since 10 > 2^3,
         coefficient * 10^exponent10 is below 2^(length + 3*exponent10).
         Decide proven underflow before the bounded divisor or a host
         floating conversion can lose the nonzero sign/magnitude. */
      if (length + 3LL * exponent10 <= min_scale) {
        *out = posit_encode(negative,
                            (PositMagnitude){UINT64_C(1) << 63, min_scale},
                            false, bits);
        return true;
      }
      int k = -exponent10;
      PositBig divisor = {{1, 0, 0, 0}};
      for (int i = 0; i < k; ++i)
        if (!posit_big_mul(&divisor, 5)) return false;
      int shift = (int)posit_big_bits(&divisor) + 128 - (int)posit_big_bits(&value);
      if (shift < 0) shift = 0;
      if (!posit_big_shift(&value, (unsigned)shift)) return false;
      for (int i = 0; i < k; ++i)
        extra_sticky |= posit_big_remainder(&value, 5) != 0;
      exponent2 = -k - shift;
    }
  }
  bool sticky;
  uint64_t sig = posit_big_top(&value, &sticky);
  if (!sig) return false;
  unsigned length = posit_big_bits(&value);
  *out = posit_encode(negative, (PositMagnitude){sig, (int)length - 1 + exponent2},
                      sticky || extra_sticky, bits);
  return true;
#endif
}

bool air_posit32_from_text(const char *text, uint32_t *out) {
  uint64_t word;
  if (!posit_from_text(text, 31, &word)) return false;
  *out = (uint32_t)word;
  return true;
}

bool air_posit64_from_text(const char *text, uint64_t *out) {
  return posit_from_text(text, 63, out);
}

#define POSIT_DEFINE(width, payload, word, other)                                             \
  word air_posit##width##_from_i64(int64_t v) {                               \
    if (!v) return 0;                                                         \
    bool negative = v < 0;                                                    \
    uint64_t magnitude = negative ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;  \
    return posit_encode(negative, posit_from_u64_magnitude(magnitude), false, \
                        payload);                                              \
  }                                                                          \
  word air_posit##width##_from_u64(uint64_t v) {                              \
    return posit_encode(false, posit_from_u64_magnitude(v), false, payload);   \
  }                                                                          \
  word air_posit##width##_from_posit##other(uint##other##_t v) {              \
    if (v == (uint##other##_t)(UINT64_C(1) << (other - 1)))                    \
      return posit_nar(payload);                                               \
    PositMagnitude m = posit_decode_positive(posit_to_magnitude(v, other - 1), other - 1); \
    return posit_encode(posit_is_negative(v, other - 1), m, false, payload);    \
  }                                                                          \
  word air_posit##width##_from_f64(double v) { return posit_from_f64(v, payload); } \
  word air_posit##width##_from_ld(long double v) { return posit_from_ld(v, payload); } \
  int64_t air_posit##width##_to_i64(word p) { return posit_to_i64(p, payload); } \
  uint64_t air_posit##width##_to_u64(word p) { return posit_to_u64(p, payload); } \
  double air_posit##width##_to_f64(word p) {                                   \
    return (double)posit_to_ld(p, payload);                                      \
  }                                                                          \
  long double air_posit##width##_to_ld(word p) { return posit_to_ld(p, payload); } \
  bool air_posit##width##_truth(word p) { return posit_truth(p, payload); }     \
  word air_posit##width##_fabs(word p) { return posit_fabs(p, payload); }       \
  word air_posit##width##_sqrt(word p) { return posit_sqrt(p, payload); }       \
  word air_posit##width##_trunc(word p) { return posit_integral(p, payload, POSIT_TRUNC); } \
  word air_posit##width##_floor(word p) { return posit_integral(p, payload, POSIT_FLOOR); } \
  word air_posit##width##_ceil(word p) { return posit_integral(p, payload, POSIT_CEIL); } \
  word air_posit##width##_round(word p) { return posit_integral(p, payload, POSIT_ROUND); } \
  word air_posit##width##_fma(word a, word b, word c) {                       \
    return posit_fma(a, b, c, payload);                                         \
  }                                                                          \
  word air_posit##width##_pow(word base, word exp) {                          \
    return posit_pow(base, exp, payload);                                       \
  }                                                                          \
  word air_posit##width##_fmod(word x, word y) {                              \
    return posit_fmod(x, y, payload);                                           \
  }

POSIT_DEFINE(32, 31, uint32_t, 64)
POSIT_DEFINE(64, 63, uint64_t, 32)
#undef POSIT_DEFINE

#if AIR_POSIT_EXACT_F32
float air_posit64_to_f32(uint64_t p) {
  /* No binary64 intermediate, including at the binary32 subnormal range. */
  return (float)posit_to_ld(p, 63);
}
#endif
