#include "air/posit.h"
#include "posit_internal.h"
#include <limits.h>

#if defined(__SIZEOF_INT128__)
/* The wide intermediate is used only where the host can multiply or divide
   it in one instruction; the portable splits below remain the fallback. */
__extension__ typedef unsigned __int128 PositWide;
#define POSIT_HAVE_WIDE 1
#endif
#if defined(POSIT_HAVE_WIDE) || \
    (defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)))
#define POSIT_FAST_DIV 1
#endif

/* Exact 128-by-64 division whose quotient is known to fit in 64 bits:
 * the caller normalizes the numerator so that its high limb is below the
 * divisor. x86-64 exposes that as one DIV; elsewhere the wide type does. */
static uint64_t wide_div(uint64_t hi, uint64_t lo, uint64_t den, uint64_t *rem) {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
  uint64_t q, r;
  /* rcx is fixed for the divisor so it cannot alias the rdx:rax pair. */
  __asm__("divq %4" : "=a"(q), "=d"(r) : "a"(lo), "d"(hi), "c"(den) : "cc");
  *rem = r;
  return q;
#elif defined(POSIT_HAVE_WIDE)
  PositWide n = ((PositWide)hi << 64) | lo;
  *rem = (uint64_t)(n % den);
  return (uint64_t)(n / den);
#else
  (void)hi; (void)lo; (void)den; (void)rem;
  return 0;
#endif
}

/* Posit Standard (2022), §§3.3, 4.1, 5.1 and 5.4:
 * https://posithub.org/docs/posit_standard-2.pdf
 * Decoded positive value = sig * 2^(scale - 63), sig normalized.
 * The model, decoder and packer are shared with posit_math.c. */
typedef struct { uint64_t hi, lo; } WideWord;
enum { POSIT_ADD, POSIT_SUB, POSIT_MUL };

static WideWord wide_mul(uint64_t a, uint64_t b) {
#if defined(POSIT_HAVE_WIDE)
  PositWide p = (PositWide)a * b;
  return (WideWord){(uint64_t)(p >> 64), (uint64_t)p};
#else
  /* Split into 32-bit digits to avoid compiler-specific 128-bit types.
   * Each cross-product sum below stays within an unsigned 64-bit limb. */
  uint64_t x = a >> 32, y = b >> 32;
  a &= UINT32_MAX;
  b &= UINT32_MAX;
  uint64_t albl = a * b;
  uint64_t ahbl = x * b + (albl >> 32);
  uint64_t albh = a * y + (ahbl & UINT32_MAX);
  return (WideWord){x * y + (ahbl >> 32) + (albh >> 32),
                   (albh << 32) | (albl & UINT32_MAX)};
#endif
}

static WideWord wide_add(WideWord a, WideWord b) {
  uint64_t lo = a.lo + b.lo;
  return (WideWord){a.hi + b.hi + (lo < a.lo), lo};
}

static WideWord wide_sub(WideWord a, WideWord b) {
  return (WideWord){a.hi - b.hi - (a.lo < b.lo), a.lo - b.lo};
}

static WideWord aligned_sig(uint64_t sig, unsigned gap) {
  /* Leading bit at 126-gap. With gap <=63 both limbs are exact. */
  return (WideWord){gap == 63 ? 0 : sig >> (gap + 1), sig << (63 - gap)};
}

static WideWord normalize(WideWord w, int *base) {
  if (!w.hi) {
    w.hi = w.lo;
    w.lo = 0;
    *base -= 64;
  }
  unsigned lz = posit_lz64(w.hi);
  if (lz) {
    w.hi = (w.hi << lz) | (w.lo >> (64 - lz));
    w.lo <<= lz;
  }
  *base += 127 - (int)lz;
  return w;
}

/* Inlined so each caller's constant payload width folds the regime
 * arithmetic; the out-of-line form measured slower for every operator. */
static inline uint64_t round_positive(WideWord w, int base, unsigned bits) {
  if (!(w.hi | w.lo)) return 0;
  w = normalize(w, &base);
  return posit_pack_positive(w.hi, w.lo, base, false, bits);
}

static uint64_t arithmetic(uint64_t a, uint64_t b, unsigned bits, int op) {
  uint64_t sign = UINT64_C(1) << bits;
  uint64_t mask = sign | (sign - 1);
  if (a == sign || b == sign) return sign;
  if (op == POSIT_SUB) b = (0 - b) & mask;
  if (!a || !b) return op == POSIT_MUL ? 0 : a | b;

  int sa = !!(a & sign), sb = !!(b & sign);
  uint64_t am = sa ? (0 - a) & mask : a, bm = sb ? (0 - b) & mask : b;
  if (op != POSIT_MUL && am < bm) {
    uint64_t swap = am; am = bm; bm = swap;
    int s = sa; sa = sb; sb = s;
  }
  PositMagnitude x = posit_decode_positive(am, bits);
  PositMagnitude y = posit_decode_positive(bm, bits);
  uint64_t mag;
  if (op == POSIT_MUL) {
    if (bits == 31) {
      /* A posit32 significand is X << 32 with X below 2^32, so the
       * exact product has only a high limb. */
      mag = round_positive((WideWord){(x.sig >> 32) * (y.sig >> 32), 0},
                           x.scale + y.scale - 126, bits);
    } else {
      mag = round_positive(wide_mul(x.sig, y.sig), x.scale + y.scale - 126, bits);
    }
    sa ^= sb;
  } else {
    unsigned gap = (unsigned)(x.scale - y.scale);
    if (gap >= 64) {
      /* A posit64 widened by one bit has at most 61 significant digits.
       * Even below a power-of-two boundary the nearest distinct rounding
       * threshold is at least 2^(x.scale - 61) away. A discarded operand
       * here is strictly smaller than 2^(x.scale - 63). */
      mag = am;
    } else {
      WideWord w = aligned_sig(x.sig, 0), v = aligned_sig(y.sig, gap);
      mag = round_positive(sa == sb ? wide_add(w, v) : wide_sub(w, v),
                           x.scale - 126, bits);
    }
  }
  return sa ? (0 - mag) & mask : mag;
}

/* Positive regime-zero inputs cover [1,16). Their 28-bit exact
 * significands let addition and multiplication stay in one integer
 * limb. The result is in [1,256), where both exponent bits always fit
 * and the exact appended rounding bit is a fraction bit. */
static int posit32_regime_zero_pair(uint32_t a, uint32_t b) {
  return ((a ^ UINT32_C(0x40000000)) |
          (b ^ UINT32_C(0x40000000))) < UINT32_C(0x20000000);
}

static uint64_t posit32_regime_zero_significand(uint32_t a) {
  return UINT32_C(0x08000000) | (a & UINT32_C(0x07ffffff));
}

static uint32_t posit32_round_small(uint64_t sig, int unit_scale) {
  unsigned leading = 63 - posit_lz64(sig);
  unsigned exponent = (unsigned)((int)leading + unit_scale);
  unsigned wide_regime = exponent >= 4;
  unsigned fraction_bits = 27 - wide_regime;
  unsigned cut = leading - fraction_bits;
  uint32_t fraction = (uint32_t)(sig >> cut) &
                        (UINT32_C(0x07ffffff) >> wide_regime);
  uint32_t code = (wide_regime ? UINT32_C(0x60000000) : UINT32_C(0x40000000)) |
                  ((exponent & 3) << fraction_bits) | fraction;
  if (!cut) return code;
  uint64_t guard = UINT64_C(1) << (cut - 1);
  return code + ((sig & guard) && ((sig & (guard - 1)) || (code & 1)));
}

uint32_t air_posit32_add(uint32_t a, uint32_t b) {
  if (posit32_regime_zero_pair(a, b)) {
    uint64_t x = posit32_regime_zero_significand(a) << ((a >> 27) & 3);
    uint64_t y = posit32_regime_zero_significand(b) << ((b >> 27) & 3);
    return posit32_round_small(x + y, -27);
  }
  return (uint32_t)arithmetic(a,b,31,POSIT_ADD);
}
uint32_t air_posit32_sub(uint32_t a, uint32_t b) {
  return (uint32_t)arithmetic(a,b,31,POSIT_SUB);
}
uint32_t air_posit32_mul(uint32_t a, uint32_t b) {
  if (posit32_regime_zero_pair(a, b)) {
    uint64_t prod = posit32_regime_zero_significand(a) *
                    posit32_regime_zero_significand(b);
    int unit = (int)(((a >> 27) & 3) + ((b >> 27) & 3)) - 54;
    return posit32_round_small(prod, unit);
  }
  return (uint32_t)arithmetic(a,b,31,POSIT_MUL);
}
static int posit64_regime_zero_pair(uint64_t a, uint64_t b) {
  return ((a ^ UINT64_C(0x4000000000000000)) |
          (b ^ UINT64_C(0x4000000000000000))) < UINT64_C(0x2000000000000000);
}

static uint64_t posit64_regime_zero_significand(uint64_t a) {
  return UINT64_C(0x0800000000000000) | (a & UINT64_C(0x07ffffffffffffff));
}

static uint64_t posit64_small_code(uint64_t normalized, unsigned exponent) {
  unsigned wide_regime = exponent >= 4;
  unsigned fraction_bits = 59 - wide_regime;
  uint64_t fraction = normalized & (UINT64_C(0x07ffffffffffffff) >> wide_regime);
  return (wide_regime ? UINT64_C(0x6000000000000000) : UINT64_C(0x4000000000000000)) |
         ((uint64_t)(exponent & 3) << fraction_bits) | fraction;
}

uint64_t air_posit64_add(uint64_t a, uint64_t b) {
  if (posit64_regime_zero_pair(a, b)) {
    uint64_t sum = (posit64_regime_zero_significand(a) << ((a >> 59) & 3)) +
                   (posit64_regime_zero_significand(b) << ((b >> 59) & 3));
    unsigned exponent = 4 - posit_lz64(sum);
    unsigned cut = exponent + (exponent >= 4);
    uint64_t code = posit64_small_code(sum >> cut, exponent);
    uint64_t guard = UINT64_C(1) << (cut - 1);
    return code + ((sum & guard) && ((sum & (guard - 1)) || (code & 1)));
  }
  return arithmetic(a,b,63,POSIT_ADD);
}
uint64_t air_posit64_sub(uint64_t a, uint64_t b) { return arithmetic(a,b,63,POSIT_SUB); }
uint64_t air_posit64_mul(uint64_t a, uint64_t b) {
#if defined(POSIT_HAVE_WIDE)
  if (posit64_regime_zero_pair(a, b)) {
    /* The 60x60-bit product has its leading bit at 118 or 119. */
    PositWide prod = (PositWide)posit64_regime_zero_significand(a) *
                     posit64_regime_zero_significand(b);
    unsigned upper = (unsigned)(prod >> 119);
    unsigned exponent = (unsigned)(((a >> 59) & 3) + ((b >> 59) & 3)) + upper;
    unsigned cut = 59 + upper + (exponent >= 4);
    uint64_t code = posit64_small_code((uint64_t)(prod >> cut), exponent);
    uint64_t guard = UINT64_C(1) << (cut - 1);
    uint64_t tail = (uint64_t)prod;
    return code + ((tail & guard) && ((tail & (guard - 1)) || (code & 1)));
  }
#endif
  return arithmetic(a,b,63,POSIT_MUL);
}

static uint64_t divide(uint64_t a, uint64_t b, unsigned bits) {
  uint64_t sign = UINT64_C(1) << bits, mask = sign | (sign - 1);
  if (!b || a == sign || b == sign) return sign;
  if (!a) return 0;
  uint64_t one = sign >> 1;
  if (b == one) return a;
  if (a == b) return one;
  PositMagnitude x = posit_decode_positive(a & sign ? (0 - a) & mask : a, bits);
  PositMagnitude y = posit_decode_positive(b & sign ? (0 - b) & mask : b, bits);
  int scale = x.scale - y.scale;
  uint64_t q = UINT64_C(1) << 63, rem;
#if defined(POSIT_FAST_DIV)
  /* One exact 128/64 division replaces the restoring loop. The quotient
   * is normalized to 64 bits, so its high half is always below y.sig and
   * the hardware quotient cannot overflow. */
  uint64_t hi, lo;
  if (x.sig < y.sig) {
    --scale;
    hi = x.sig;
    lo = 0;
  } else {
    hi = x.sig >> 1;
    lo = x.sig << 63;
  }
  q = wide_div(hi, lo, y.sig, &rem);
#else
  rem = x.sig;
  if (rem < y.sig) {
    --scale;
    // The doubled numerator crosses bit 64; subtraction brings it back.
    rem = (rem << 1) - y.sig;
  } else {
    rem -= y.sig;
  }
  for (uint64_t bit = q >> 1; bit && rem; bit >>= 1) {
    int carry = !!(rem >> 63);
    rem <<= 1;
    if (carry || rem >= y.sig) {
      rem -= y.sig;
      q |= bit;
    }
  }
#endif
  // The expanded posit threshold has no digits beyond q. A nonzero
  // remainder is sufficient to distinguish an exact tie from above it.
  uint64_t mag = round_positive((WideWord){q, !!rem}, scale - 127, bits);
  return (a ^ b) & sign ? (0 - mag) & mask : mag;
}

uint32_t air_posit32_div(uint32_t a, uint32_t b) {
  return (uint32_t)divide(a, b, 31);
}

uint64_t air_posit64_div(uint64_t a, uint64_t b) {
  return divide(a, b, 63);
}
