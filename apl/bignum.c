/* Zero-dependency arbitrary-precision integer (AplBig) & binary floating-point
 * (AplBigFloat) engine for AIRPL.
 *
 * - AplBig: refcounted base-2^32 limb slab, Karatsuba multiplication for large
 *   operands (>= 24 limbs), and Knuth Algorithm D multi-limb division/residue.
 * - AplBigFloat: refcounted `(-1)^neg * mant * 2^exp2` normalized to `prec`
 *   mantissa bits (default 256 bits ~= 77 decimal digits). Automatically
 *   promoted when F64 arithmetic overflows DBL_MAX (e.g. 1e308 * 10, *1000) or
 *   when huge bignums divide non-exactly. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "apl.h"
#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define APL_BIG_MAX_LIMBS 16384u /* ~524,288 bits safety cap against runaway ⋆ */
#define APL_KARATSUBA_MIN 24u

/* ============================================================================
 * AplBig: Arbitrary-precision signed integers (base 2^32)
 * ============================================================================ */

static AplBig *big_alloc(uint32_t len, uint8_t neg) {
  AplBig *b = (AplBig *)calloc(1, sizeof(AplBig) + (size_t)len * sizeof(uint32_t));
  if (!b) return NULL;
  b->refs = 1;
  b->neg = neg;
  b->len = len;
  return b;
}

static AplBig *big_norm(AplBig *b) {
  if (!b) return NULL;
  while (b->len > 0 && b->limbs[b->len - 1] == 0) b->len--;
  if (b->len == 0) b->neg = 0;
  return b;
}

AplBig *apl_big_retain(AplBig *b) {
  if (b) b->refs++;
  return b;
}

void apl_big_release(AplBig *b) {
  if (b && --b->refs == 0) free(b);
}

uint32_t apl_big_bitlen(const AplBig *a) {
  if (!a || a->len == 0) return 0;
  uint32_t top = a->limbs[a->len - 1];
  return (a->len - 1u) * 32u + (32u - (uint32_t)__builtin_clz(top));
}

AplBig *apl_big_from_u64(uint64_t v) {
  if (v == 0) return big_alloc(0, 0);
  uint32_t hi = (uint32_t)(v >> 32);
  AplBig *b = big_alloc(hi ? 2u : 1u, 0);
  if (!b) return NULL;
  b->limbs[0] = (uint32_t)v;
  if (hi) b->limbs[1] = hi;
  return b;
}

AplBig *apl_big_from_i64(int64_t v) {
  if (v == 0) return big_alloc(0, 0);
  uint8_t neg = v < 0 ? 1 : 0;
  uint64_t mag = neg ? (uint64_t)(-(v + 1)) + 1u : (uint64_t)v;
  AplBig *b = apl_big_from_u64(mag);
  if (b) b->neg = neg;
  return b;
}

AplBig *apl_big_neg(const AplBig *a) {
  AplBig *b = big_alloc(a->len, a->len ? (uint8_t)!a->neg : 0);
  if (!b) return NULL;
  if (a->len) memcpy(b->limbs, a->limbs, (size_t)a->len * sizeof(uint32_t));
  return b;
}

AplBig *apl_big_abs(const AplBig *a) {
  AplBig *b = big_alloc(a->len, 0);
  if (!b) return NULL;
  if (a->len) memcpy(b->limbs, a->limbs, (size_t)a->len * sizeof(uint32_t));
  return b;
}

static int big_cmp_mag(const AplBig *a, const AplBig *b) {
  if (a->len != b->len) return a->len < b->len ? -1 : 1;
  DO_REV(a->len,
    if (a->limbs[i] != b->limbs[i])
      return a->limbs[i] < b->limbs[i] ? -1 : 1);
  return 0;
}

int apl_big_cmp(const AplBig *a, const AplBig *b) {
  if (a->len == 0 && b->len == 0) return 0;
  if (a->neg != b->neg) return a->neg ? -1 : 1;
  int m = big_cmp_mag(a, b);
  return a->neg ? -m : m;
}

double apl_big_to_f64(const AplBig *b) {
  if (!b || b->len == 0) return 0.0;
  double acc = 0.0;
  DO_REV(b->len, acc = ldexp(acc, 32) + (double)b->limbs[i]);
  return b->neg ? -acc : acc;
}

bool apl_big_to_i64(const AplBig *b, int64_t *out) {
  if (!b || b->len == 0) { *out = 0; return true; }
  if (b->len > 2) return false;
  uint64_t mag = (uint64_t)b->limbs[0] | (b->len == 2 ? ((uint64_t)b->limbs[1] << 32) : 0u);
  if (!b->neg) {
    if (mag > (uint64_t)INT64_MAX) return false;
    *out = (int64_t)mag;
    return true;
  }
  if (mag > (uint64_t)INT64_MAX + 1u) return false;
  *out = (mag == (uint64_t)INT64_MAX + 1u) ? INT64_MIN : -(int64_t)mag;
  return true;
}

uint64_t apl_big_hash(const AplBig *b) {
  uint64_t h = UINT64_C(14695981039346656037) ^ (b ? b->neg : 0u);
  if (!b) return h;
  DO(b->len, h = (h ^ (uint64_t)b->limbs[i]) * UINT64_C(1099511628211));
  return h;
}

static AplBig *big_add_mag(const AplBig *a, const AplBig *b, uint8_t neg) {
  uint32_t n = MAX2(a->len, b->len);
  AplBig *r = big_alloc(n + 1, neg);
  if (!r) return NULL;
  uint64_t carry = 0;
  DO(n,
    uint64_t s = carry + (i < a->len ? a->limbs[i] : 0u) + (i < b->len ? b->limbs[i] : 0u);
    r->limbs[i] = (uint32_t)s;
    carry = s >> 32);
  r->limbs[n] = (uint32_t)carry;
  return big_norm(r);
}

/* Precondition: |a| >= |b|. */
static AplBig *big_sub_mag(const AplBig *a, const AplBig *b, uint8_t neg) {
  AplBig *r = big_alloc(a->len, neg);
  if (!r) return NULL;
  int64_t borrow = 0;
  DO(a->len,
    int64_t d = (int64_t)a->limbs[i] - (i < b->len ? (int64_t)b->limbs[i] : 0) - borrow;
    if (d < 0) { d += (INT64_C(1) << 32); borrow = 1; } else borrow = 0;
    r->limbs[i] = (uint32_t)d);
  return big_norm(r);
}

AplBig *apl_big_add(const AplBig *a, const AplBig *b) {
  if (a->neg == b->neg) return big_add_mag(a, b, a->neg);
  int c = big_cmp_mag(a, b);
  if (c == 0) return big_alloc(0, 0);
  return c > 0 ? big_sub_mag(a, b, a->neg) : big_sub_mag(b, a, b->neg);
}

AplBig *apl_big_sub(const AplBig *a, const AplBig *b) {
  if (a->neg != b->neg) return big_add_mag(a, b, a->neg);
  int c = big_cmp_mag(a, b);
  if (c == 0) return big_alloc(0, 0);
  return c > 0 ? big_sub_mag(a, b, a->neg) : big_sub_mag(b, a, (uint8_t)!a->neg);
}

static AplBig *big_shl_bits(const AplBig *a, uint32_t shift) {
  if (!a || a->len == 0) return big_alloc(0, 0);
  if (shift == 0) return apl_big_abs(a);
  uint32_t w = shift >> 5, b = shift & 31u;
  if ((uint64_t)a->len + w + 1u > APL_BIG_MAX_LIMBS) return NULL;
  AplBig *r = big_alloc(a->len + w + (b ? 1u : 0u), a->neg);
  if (!r) return NULL;
  if (b == 0) {
    memcpy(r->limbs + w, a->limbs, (size_t)a->len * sizeof(uint32_t));
  } else {
    uint32_t carry = 0;
    DO(a->len,
      r->limbs[i + w] = (a->limbs[i] << b) | carry;
      carry = a->limbs[i] >> (32u - b));
    r->limbs[a->len + w] = carry;
  }
  return big_norm(r);
}

static AplBig *big_shr_bits_round(const AplBig *a, uint32_t shift) {
  if (!a || a->len == 0) return big_alloc(0, 0);
  if (shift == 0) return apl_big_abs(a);
  uint32_t bl = apl_big_bitlen(a);
  if (shift > bl) return big_alloc(0, 0);
  if (shift == bl) return apl_big_from_u64(1); /* >= 0.5 -> round up */
  uint32_t w = shift >> 5, b = shift & 31u;
  /* Check round-to-nearest-even guard + sticky bits. */
  uint32_t gbit = shift - 1u;
  uint32_t guard = (a->limbs[gbit >> 5] >> (gbit & 31u)) & 1u;
  bool sticky = false;
  if (guard) {
    uint32_t gw = gbit >> 5, gb = gbit & 31u;
    if (gb && (a->limbs[gw] & ((1u << gb) - 1u))) sticky = true;
    DO(gw, if (a->limbs[i]) { sticky = true; break; });
  }
  uint32_t rlen = a->len - w;
  AplBig *r = big_alloc(rlen + 1u, 0);
  if (!r) return NULL;
  if (b == 0) {
    memcpy(r->limbs, a->limbs + w, (size_t)rlen * sizeof(uint32_t));
  } else {
    DO(rlen,
      uint32_t lo = a->limbs[i + w] >> b;
      uint32_t hi = (i + w + 1u < a->len) ? (a->limbs[i + w + 1u] << (32u - b)) : 0u;
      r->limbs[i] = lo | hi);
  }
  big_norm(r);
  if (guard && (sticky || (r->len > 0 && (r->limbs[0] & 1u)))) {
    uint64_t carry = 1;
    DO(r->len,
      uint64_t s = (uint64_t)r->limbs[i] + carry;
      r->limbs[i] = (uint32_t)s;
      carry = s >> 32;
      if (!carry) break);
    if (carry) r->limbs[r->len++] = (uint32_t)carry;
  }
  return big_norm(r);
}

static AplBig *big_slice(const AplBig *a, uint32_t start, uint32_t count) {
  if (start >= a->len || count == 0) return big_alloc(0, 0);
  uint32_t n = MIN2(count, a->len - start);
  AplBig *r = big_alloc(n, 0);
  if (!r) return NULL;
  memcpy(r->limbs, a->limbs + start, (size_t)n * sizeof(uint32_t));
  return big_norm(r);
}

static AplBig *big_mul_schoolbook(const AplBig *a, const AplBig *b, uint8_t neg) {
  AplBig *r = big_alloc(a->len + b->len, neg);
  if (!r) return NULL;
  DO(a->len,
    uint64_t carry = 0, ai = a->limbs[i];
    DOK(j, b->len,
      uint64_t p = (uint64_t)r->limbs[i + j] + ai * (uint64_t)b->limbs[j] + carry;
      r->limbs[i + j] = (uint32_t)p;
      carry = p >> 32);
    r->limbs[i + b->len] = (uint32_t)carry);
  return big_norm(r);
}

/* Karatsuba O(n^1.585) multiplication for operands with >= APL_KARATSUBA_MIN limbs. */
static AplBig *big_mul_mag(const AplBig *a, const AplBig *b) {
  if (a->len == 0 || b->len == 0) return big_alloc(0, 0);
  if (MIN2(a->len, b->len) < APL_KARATSUBA_MIN)
    return big_mul_schoolbook(a, b, 0);

  uint32_t m = MAX2(a->len, b->len) >> 1;
  AplBig *a0 = big_slice(a, 0, m), *a1 = big_slice(a, m, a->len);
  AplBig *b0 = big_slice(b, 0, m), *b1 = big_slice(b, m, b->len);
  AplBig *z0 = NULL, *z2 = NULL, *sa = NULL, *sb = NULL, *z1p = NULL, *z1 = NULL, *r = NULL;
  if (!a0 || !a1 || !b0 || !b1) goto done;

  z0 = big_mul_mag(a0, b0);
  z2 = big_mul_mag(a1, b1);
  sa = big_add_mag(a0, a1, 0);
  sb = big_add_mag(b0, b1, 0);
  if (!z0 || !z2 || !sa || !sb) goto done;

  z1p = big_mul_mag(sa, sb);
  if (!z1p) goto done;
  {
    AplBig *t = big_sub_mag(z1p, z0, 0);
    if (!t) goto done;
    z1 = big_sub_mag(t, z2, 0);
    apl_big_release(t);
    if (!z1) goto done;
  }

  /* Assemble r = z0 + (z1 << 32*m) + (z2 << 64*m) directly into one limb slab. */
  r = big_alloc(a->len + b->len + 1u, 0);
  if (!r) goto done;
  memcpy(r->limbs, z0->limbs, (size_t)z0->len * sizeof(uint32_t));
  {
    uint64_t carry = 0;
    DO(z1->len,
      uint64_t s = (uint64_t)r->limbs[i + m] + z1->limbs[i] + carry;
      r->limbs[i + m] = (uint32_t)s;
      carry = s >> 32);
    for (uint32_t k = m + z1->len; carry && k < r->len; ++k) {
      uint64_t s = (uint64_t)r->limbs[k] + carry;
      r->limbs[k] = (uint32_t)s;
      carry = s >> 32;
    }
    carry = 0;
    uint32_t m2 = m * 2u;
    DO(z2->len,
      uint64_t s = (uint64_t)r->limbs[i + m2] + z2->limbs[i] + carry;
      r->limbs[i + m2] = (uint32_t)s;
      carry = s >> 32);
    for (uint32_t k = m2 + z2->len; carry && k < r->len; ++k) {
      uint64_t s = (uint64_t)r->limbs[k] + carry;
      r->limbs[k] = (uint32_t)s;
      carry = s >> 32;
    }
  }
  big_norm(r);
done:
  apl_big_release(a0); apl_big_release(a1);
  apl_big_release(b0); apl_big_release(b1);
  apl_big_release(z0); apl_big_release(z2);
  apl_big_release(sa); apl_big_release(sb);
  apl_big_release(z1p); apl_big_release(z1);
  return r;
}

AplBig *apl_big_mul(const AplBig *a, const AplBig *b) {
  if (a->len == 0 || b->len == 0) return big_alloc(0, 0);
  if ((uint64_t)a->len + (uint64_t)b->len > APL_BIG_MAX_LIMBS) return NULL;
  AplBig *r = big_mul_mag(a, b);
  if (r && r->len > 0) r->neg = (uint8_t)(a->neg ^ b->neg);
  return r;
}

AplBig *apl_big_pow_u64(const AplBig *base, uint64_t exp) {
  AplBig *res = apl_big_from_u64(1);
  if (!res) return NULL;
  if (exp == 0) return res;
  AplBig *cur = apl_big_retain((AplBig *)base);
  while (exp > 0) {
    if (exp & 1u) {
      AplBig *next = apl_big_mul(res, cur);
      apl_big_release(res);
      if (!next) { apl_big_release(cur); return NULL; }
      res = next;
    }
    exp >>= 1;
    if (exp > 0) {
      AplBig *sq = apl_big_mul(cur, cur);
      apl_big_release(cur);
      if (!sq) { apl_big_release(res); return NULL; }
      cur = sq;
    }
  }
  apl_big_release(cur);
  return res;
}

/* Knuth Algorithm D (TAOCP Vol. 2, §4.3.1) base-2^32 multi-limb division
 * with O(n) single-limb fast path. Returns exact non-negative (q, r) such that
 * |a| = q * |b| + r with 0 <= r < |b|. */
static bool big_divmod_mag(const AplBig *a, const AplBig *b,
                           AplBig **q_out, AplBig **r_out) {
  if (!b || b->len == 0) return false;
  if (big_cmp_mag(a, b) < 0) {
    if (q_out) *q_out = big_alloc(0, 0);
    if (r_out) *r_out = apl_big_abs(a);
    return true;
  }
  /* Fast path: single-limb divisor. */
  if (b->len == 1) {
    uint64_t dv = b->limbs[0], rem = 0;
    AplBig *q = big_alloc(a->len, 0);
    if (!q) return false;
    DO_REV(a->len,
      uint64_t cur = (rem << 32) | a->limbs[i];
      q->limbs[i] = (uint32_t)(cur / dv);
      rem = cur % dv);
    big_norm(q);
    if (q_out) *q_out = q; else apl_big_release(q);
    if (r_out) *r_out = apl_big_from_u64(rem);
    return true;
  }

  uint32_t n = b->len;
  uint32_t m = a->len - n;
  uint32_t sh = (uint32_t)__builtin_clz(b->limbs[n - 1]); /* normalize b[n-1] >= 2^31 */

  uint32_t *vn = (uint32_t *)calloc(n, sizeof(uint32_t));
  uint32_t *un = (uint32_t *)calloc((size_t)a->len + 1u, sizeof(uint32_t));
  AplBig *q = big_alloc(m + 1u, 0);
  if (!vn || !un || !q) {
    free(vn); free(un); apl_big_release(q);
    return false;
  }

  if (sh == 0) {
    memcpy(vn, b->limbs, (size_t)n * sizeof(uint32_t));
    memcpy(un, a->limbs, (size_t)a->len * sizeof(uint32_t));
  } else {
    DO_REV(n,
      vn[i] = (b->limbs[i] << sh) | (i > 0 ? (b->limbs[i - 1] >> (32u - sh)) : 0u));
    un[a->len] = a->limbs[a->len - 1] >> (32u - sh);
    DO_REV(a->len,
      un[i] = (a->limbs[i] << sh) | (i > 0 ? (a->limbs[i - 1] >> (32u - sh)) : 0u));
  }

  const uint64_t B = UINT64_C(1) << 32;
  uint64_t vn1 = vn[n - 1], vn2 = vn[n - 2];

  for (int64_t j = (int64_t)m; j >= 0; --j) {
    uint64_t u2 = ((uint64_t)un[j + n] << 32) | un[j + n - 1];
    uint64_t qhat = u2 / vn1;
    uint64_t rhat = u2 % vn1;
    while (qhat >= B || qhat * vn2 > (rhat << 32) + un[j + n - 2]) {
      qhat--;
      rhat += vn1;
      if (rhat >= B) break;
    }
    /* Multiply and subtract: un[j..j+n] -= qhat * vn[0..n-1]. */
    int64_t k = 0;
    DO(n,
      uint64_t p = qhat * vn[i];
      int64_t t = (int64_t)un[j + (int64_t)i] - k - (int64_t)(p & 0xFFFFFFFFu);
      un[j + (int64_t)i] = (uint32_t)t;
      k = (int64_t)(p >> 32) - (t >> 32));
    int64_t t = (int64_t)un[j + n] - k;
    un[j + n] = (uint32_t)t;

    q->limbs[j] = (uint32_t)qhat;
    if (t < 0) {
      /* Rare add-back step (probability <= 2 / 2^32). */
      q->limbs[j]--;
      uint64_t carry = 0;
      DO(n,
        uint64_t s = (uint64_t)un[j + (int64_t)i] + vn[i] + carry;
        un[j + (int64_t)i] = (uint32_t)s;
        carry = s >> 32);
      un[j + n] += (uint32_t)carry;
    }
  }

  big_norm(q);
  if (r_out) {
    AplBig *rem = big_alloc(n, 0);
    if (!rem) { free(vn); free(un); apl_big_release(q); return false; }
    if (sh == 0) {
      memcpy(rem->limbs, un, (size_t)n * sizeof(uint32_t));
    } else {
      DO(n,
        rem->limbs[i] = (un[i] >> sh) | (i + 1u < n ? (un[i + 1u] << (32u - sh)) : 0u));
    }
    *r_out = big_norm(rem);
  }
  free(vn);
  free(un);
  if (q_out) *q_out = q; else apl_big_release(q);
  return true;
}

bool apl_big_divmod(const AplBig *num, const AplBig *den,
                    AplBig **q_out, AplBig **r_out) {
  AplBig *q = NULL, *r = NULL;
  if (!big_divmod_mag(num, den, &q, &r)) return false;
  if (q->len > 0) q->neg = (uint8_t)(num->neg ^ den->neg);
  if (r->len > 0) r->neg = num->neg;
  if (q_out) *q_out = q; else apl_big_release(q);
  if (r_out) *r_out = r; else apl_big_release(r);
  return true;
}

AplBig *apl_big_mod_euclid(const AplBig *d, const AplBig *x) {
  if (d->len == 0) return apl_big_retain((AplBig *)x); /* Dyalog: 0 | x = x */
  AplBig *rem = NULL;
  if (!big_divmod_mag(x, d, NULL, &rem)) return NULL;
  if (rem->len == 0) return rem;
  rem->neg = x->neg;
  if (rem->neg != d->neg) {
    AplBig *adj = apl_big_add(rem, d);
    apl_big_release(rem);
    return adj;
  }
  return rem;
}

AplBig *apl_big_from_dec(const char *digits, size_t n, bool neg) {
  AplBig *acc = big_alloc(0, 0);
  if (!acc) return NULL;
  size_t pos = 0;
  while (pos < n) {
    size_t chunk = MIN2(n - pos, (size_t)9);
    uint64_t mul = 1, val = 0;
    DO(chunk, mul *= 10u; val = val * 10u + (uint64_t)(digits[pos + i] - '0'));
    pos += chunk;
    AplBig *bm = apl_big_from_u64(mul);
    AplBig *bv = apl_big_from_u64(val);
    AplBig *p = apl_big_mul(acc, bm);
    AplBig *s = p ? apl_big_add(p, bv) : NULL;
    apl_big_release(bm); apl_big_release(bv); apl_big_release(p); apl_big_release(acc);
    if (!s) return NULL;
    acc = s;
  }
  if (acc->len > 0 && neg) acc->neg = 1;
  return acc;
}

void apl_big_print(FILE *out, const AplBig *b) {
  if (!b || b->len == 0) { fputc('0', out); return; }
  if (b->neg) fputs("¯", out);
  uint32_t *cur = (uint32_t *)malloc((size_t)b->len * sizeof(uint32_t));
  size_t cap = (size_t)b->len * 2u + 4u;
  uint32_t *chunks = (uint32_t *)malloc(cap * sizeof(uint32_t));
  if (!cur || !chunks) { free(cur); free(chunks); fputs("<OOM>", out); return; }
  memcpy(cur, b->limbs, (size_t)b->len * sizeof(uint32_t));
  uint32_t clen = b->len;
  size_t nchunks = 0;
  while (clen > 0) {
    uint64_t rem = 0;
    DO_REV(clen,
      uint64_t v = (rem << 32) | cur[i];
      cur[i] = (uint32_t)(v / 1000000000u);
      rem = v % 1000000000u);
    while (clen > 0 && cur[clen - 1] == 0) clen--;
    if (nchunks == cap) {
      cap *= 2;
      chunks = (uint32_t *)realloc(chunks, cap * sizeof(uint32_t));
    }
    chunks[nchunks++] = (uint32_t)rem;
  }
  fprintf(out, "%u", chunks[nchunks - 1]);
  DO_REV(nchunks - 1, fprintf(out, "%09u", chunks[i]));
  free(cur);
  free(chunks);
}

/* ============================================================================
 * AplBigFloat: Zero-dependency arbitrary-precision binary floating point
 * Value = (-1)^neg * mant * 2^exp2, with bitlen(mant) == prec (or NULL for 0)
 * ============================================================================ */

static AplBigFloat *bigf_make(AplBig *mant_owned, int64_t exp2, uint8_t neg,
                              uint32_t prec) {
  if (prec < 64u) prec = 64u;
  AplBigFloat *bf = (AplBigFloat *)calloc(1, sizeof *bf);
  if (!bf) { apl_big_release(mant_owned); return NULL; }
  bf->refs = 1;
  bf->prec = prec;
  if (!mant_owned || mant_owned->len == 0) {
    apl_big_release(mant_owned);
    return bf; /* canonical zero */
  }
  mant_owned->neg = 0;
  uint32_t bl = apl_big_bitlen(mant_owned);
  if (bl > prec) {
    uint32_t sh = bl - prec;
    AplBig *rounded = big_shr_bits_round(mant_owned, sh);
    apl_big_release(mant_owned);
    if (!rounded) { free(bf); return NULL; }
    exp2 += (int64_t)sh;
    /* Rounding carry may grow bitlen to prec+1 -> re-shift by 1. */
    uint32_t rbl = apl_big_bitlen(rounded);
    if (rbl > prec) {
      AplBig *r2 = big_shr_bits_round(rounded, rbl - prec);
      apl_big_release(rounded);
      if (!r2) { free(bf); return NULL; }
      exp2 += (int64_t)(rbl - prec);
      rounded = r2;
    }
    mant_owned = rounded;
  } else if (bl < prec) {
    uint32_t sh = prec - bl;
    AplBig *shifted = big_shl_bits(mant_owned, sh);
    apl_big_release(mant_owned);
    if (!shifted) { free(bf); return NULL; }
    exp2 -= (int64_t)sh;
    mant_owned = shifted;
  }
  bf->neg = neg;
  bf->exp2 = exp2;
  bf->mant = mant_owned;
  return bf;
}

AplBigFloat *apl_bigf_retain(AplBigFloat *bf) {
  if (bf) bf->refs++;
  return bf;
}

void apl_bigf_release(AplBigFloat *bf) {
  if (!bf) return;
  if (--bf->refs == 0) {
    apl_big_release(bf->mant);
    free(bf);
  }
}

AplBigFloat *apl_bigf_from_f64(double v, uint32_t prec) {
  if (!isfinite(v)) return NULL;
  if (v == 0.0) return bigf_make(NULL, 0, 0, prec);
  uint8_t neg = v < 0.0 ? 1 : 0;
  int e = 0;
  double m = frexp(fabs(v), &e); /* m in [0.5, 1.0), v = m * 2^e */
  uint64_t sig = (uint64_t)ldexp(m, 53); /* exact 53-bit integer mantissa */
  return bigf_make(apl_big_from_u64(sig), (int64_t)e - 53, neg, prec);
}

AplBigFloat *apl_bigf_from_big(const AplBig *b, uint32_t prec) {
  if (!b || b->len == 0) return bigf_make(NULL, 0, 0, prec);
  return bigf_make(apl_big_abs(b), 0, b->neg, prec);
}

AplBigFloat *apl_bigf_neg(const AplBigFloat *a) {
  if (!a || !a->mant) return bigf_make(NULL, 0, 0, a ? a->prec : 256u);
  return bigf_make(apl_big_abs(a->mant), a->exp2, (uint8_t)!a->neg, a->prec);
}

AplBigFloat *apl_bigf_abs(const AplBigFloat *a) {
  if (!a || !a->mant) return bigf_make(NULL, 0, 0, a ? a->prec : 256u);
  return bigf_make(apl_big_abs(a->mant), a->exp2, 0, a->prec);
}

static int bigf_cmp_mag(const AplBigFloat *a, const AplBigFloat *b) {
  bool az = (!a || !a->mant || a->mant->len == 0);
  bool bz = (!b || !b->mant || b->mant->len == 0);
  if (az && bz) return 0;
  if (az) return -1;
  if (bz) return 1;
  int64_t top_a = a->exp2 + (int64_t)apl_big_bitlen(a->mant);
  int64_t top_b = b->exp2 + (int64_t)apl_big_bitlen(b->mant);
  if (top_a != top_b) return top_a < top_b ? -1 : 1;
  if (a->prec == b->prec) return big_cmp_mag(a->mant, b->mant);
  /* Align precisions for comparison. */
  uint32_t p = MAX2(a->prec, b->prec);
  AplBig *ma = big_shl_bits(a->mant, p - a->prec);
  AplBig *mb = big_shl_bits(b->mant, p - b->prec);
  int c = (ma && mb) ? big_cmp_mag(ma, mb) : 0;
  apl_big_release(ma); apl_big_release(mb);
  return c;
}

int apl_bigf_cmp(const AplBigFloat *a, const AplBigFloat *b) {
  bool az = (!a || !a->mant || a->mant->len == 0);
  bool bz = (!b || !b->mant || b->mant->len == 0);
  if (az && bz) return 0;
  if (az) return b->neg ? 1 : -1;
  if (bz) return a->neg ? -1 : 1;
  if (a->neg != b->neg) return a->neg ? -1 : 1;
  int m = bigf_cmp_mag(a, b);
  return a->neg ? -m : m;
}

double apl_bigf_to_f64(const AplBigFloat *bf) {
  if (!bf || !bf->mant || bf->mant->len == 0) return 0.0;
  uint32_t bl = apl_big_bitlen(bf->mant);
  int64_t top = bf->exp2 + (int64_t)bl;
  if (top > 1024) return bf->neg ? -INFINITY : INFINITY;
  if (top < -1080) return 0.0;
  AplBig *m53 = (bl > 53u) ? big_shr_bits_round(bf->mant, bl - 53u) : apl_big_abs(bf->mant);
  int64_t e = bf->exp2 + (bl > 53u ? (int64_t)(bl - 53u) : 0);
  double v = m53 ? ldexp(apl_big_to_f64(m53), (int)e) : 0.0;
  apl_big_release(m53);
  return bf->neg ? -v : v;
}

uint64_t apl_bigf_hash(const AplBigFloat *bf) {
  if (!bf || !bf->mant) return UINT64_C(14695981039346656037);
  return apl_big_hash(bf->mant) ^ ((uint64_t)bf->exp2 * UINT64_C(0x9E3779B97F4A7C15)) ^ bf->neg;
}

AplBigFloat *apl_bigf_add(const AplBigFloat *a, const AplBigFloat *b, uint32_t prec) {
  if (!a || !a->mant) return b ? bigf_make(b->mant ? apl_big_abs(b->mant) : NULL, b->exp2, b->neg, prec)
                               : bigf_make(NULL, 0, 0, prec);
  if (!b || !b->mant) return bigf_make(apl_big_abs(a->mant), a->exp2, a->neg, prec);

  /* Ensure top_a >= top_b so shift is non-negative. */
  int64_t top_a = a->exp2 + (int64_t)apl_big_bitlen(a->mant);
  int64_t top_b = b->exp2 + (int64_t)apl_big_bitlen(b->mant);
  if (top_b > top_a) SWAP_T(const AplBigFloat *, a, b);

  int64_t diff_e = a->exp2 - b->exp2;
  uint32_t work = MAX2(prec, MAX2(a->prec, b->prec)) + 4u;
  if (diff_e > (int64_t)work + 64) {
    /* b is completely below rounding horizon of a. */
    return bigf_make(apl_big_abs(a->mant), a->exp2, a->neg, prec);
  }
  AplBig *ma = NULL, *mb = NULL;
  int64_t common_e;
  if (diff_e >= 0) {
    ma = big_shl_bits(a->mant, (uint32_t)diff_e);
    mb = apl_big_abs(b->mant);
    common_e = b->exp2;
  } else {
    ma = apl_big_abs(a->mant);
    mb = big_shl_bits(b->mant, (uint32_t)(-diff_e));
    common_e = a->exp2;
  }
  if (!ma || !mb) { apl_big_release(ma); apl_big_release(mb); return NULL; }
  AplBig *sum = NULL;
  uint8_t neg = a->neg;
  if (a->neg == b->neg) {
    sum = big_add_mag(ma, mb, 0);
  } else {
    int c = big_cmp_mag(ma, mb);
    if (c == 0) { apl_big_release(ma); apl_big_release(mb); return bigf_make(NULL, 0, 0, prec); }
    if (c > 0) { sum = big_sub_mag(ma, mb, 0); neg = a->neg; }
    else       { sum = big_sub_mag(mb, ma, 0); neg = b->neg; }
  }
  apl_big_release(ma); apl_big_release(mb);
  return sum ? bigf_make(sum, common_e, neg, prec) : NULL;
}

AplBigFloat *apl_bigf_sub(const AplBigFloat *a, const AplBigFloat *b, uint32_t prec) {
  AplBigFloat *nb = apl_bigf_neg(b);
  if (!nb) return NULL;
  AplBigFloat *r = apl_bigf_add(a, nb, prec);
  apl_bigf_release(nb);
  return r;
}

AplBigFloat *apl_bigf_mul(const AplBigFloat *a, const AplBigFloat *b, uint32_t prec) {
  if (!a || !a->mant || !b || !b->mant) return bigf_make(NULL, 0, 0, prec);
  AplBig *p = big_mul_mag(a->mant, b->mant);
  if (!p) return NULL;
  return bigf_make(p, a->exp2 + b->exp2, (uint8_t)(a->neg ^ b->neg), prec);
}

AplBigFloat *apl_bigf_div(const AplBigFloat *a, const AplBigFloat *b, uint32_t prec) {
  if (!b || !b->mant) {
    /* Dyalog 0 ÷ 0 = 1; x ÷ 0 = DOMAIN ERROR (NULL). */
    if (!a || !a->mant) return apl_bigf_from_f64(1.0, prec);
    return NULL;
  }
  if (!a || !a->mant) return bigf_make(NULL, 0, 0, prec);
  /* Shift numerator left so quotient has at least `prec + 2` bits. */
  uint32_t shift = prec + 2u + apl_big_bitlen(b->mant);
  AplBig *num = big_shl_bits(a->mant, shift);
  if (!num) return NULL;
  AplBig *q = NULL;
  bool ok = big_divmod_mag(num, b->mant, &q, NULL);
  apl_big_release(num);
  if (!ok || !q) return NULL;
  return bigf_make(q, a->exp2 - b->exp2 - (int64_t)shift,
                   (uint8_t)(a->neg ^ b->neg), prec);
}

bool apl_bigf_ct_eq(const AplBigFloat *a, const AplBigFloat *b, double ct) {
  if (apl_bigf_cmp(a, b) == 0) return true;
  if (ct <= 0.0) return false;
  uint32_t prec = MAX2(a ? a->prec : 64u, b ? b->prec : 64u);
  AplBigFloat *diff = apl_bigf_sub(a, b, prec);
  AplBigFloat *adiff = diff ? apl_bigf_abs(diff) : NULL;
  AplBigFloat *aa = apl_bigf_abs(a), *ab = apl_bigf_abs(b);
  AplBigFloat *ct_bf = apl_bigf_from_f64(ct, prec);
  AplBigFloat *scale = (aa && ab && apl_bigf_cmp(aa, ab) >= 0) ? aa : ab;
  AplBigFloat *tol = (ct_bf && scale) ? apl_bigf_mul(ct_bf, scale, prec) : NULL;
  bool eq = (adiff && tol) ? (apl_bigf_cmp(adiff, tol) <= 0) : false;
  apl_bigf_release(diff); apl_bigf_release(adiff);
  apl_bigf_release(aa); apl_bigf_release(ab);
  apl_bigf_release(ct_bf); apl_bigf_release(tol);
  return eq;
}

AplBigFloat *apl_bigf_pow_i64(const AplBigFloat *base, int64_t exp, uint32_t prec) {
  if (exp == 0) return apl_bigf_from_f64(1.0, prec);
  bool neg_exp = exp < 0;
  uint64_t e = neg_exp ? (uint64_t)(-(exp + 1)) + 1u : (uint64_t)exp;
  uint32_t wp = prec + 16u;
  AplBigFloat *res = apl_bigf_from_f64(1.0, wp);
  AplBigFloat *cur = bigf_make(base->mant ? apl_big_abs(base->mant) : NULL,
                               base->exp2, base->neg, wp);
  while (e > 0 && res && cur) {
    if (e & 1u) {
      AplBigFloat *nx = apl_bigf_mul(res, cur, wp);
      apl_bigf_release(res);
      res = nx;
    }
    e >>= 1;
    if (e > 0 && res) {
      AplBigFloat *sq = apl_bigf_mul(cur, cur, wp);
      apl_bigf_release(cur);
      cur = sq;
    }
  }
  apl_bigf_release(cur);
  if (!res) return NULL;
  if (neg_exp) {
    AplBigFloat *one = apl_bigf_from_f64(1.0, prec);
    AplBigFloat *inv = one ? apl_bigf_div(one, res, prec) : NULL;
    apl_bigf_release(one); apl_bigf_release(res);
    return inv;
  }
  AplBigFloat *out = bigf_make(res->mant ? apl_big_abs(res->mant) : NULL,
                               res->exp2, res->neg, prec);
  apl_bigf_release(res);
  return out;
}

AplBigFloat *apl_bigf_sqrt(const AplBigFloat *a, uint32_t prec) {
  if (!a || !a->mant) return bigf_make(NULL, 0, 0, prec);
  if (a->neg) return NULL;
  /* Initial guess: 2^((exp2 + prec) / 2), then Newton x <- 0.5*(x + a/x). */
  int64_t half_e = (a->exp2 + (int64_t)a->prec) / 2;
  AplBigFloat *x = bigf_make(apl_big_from_u64(1), half_e, 0, prec + 16u);
  AplBigFloat *half = apl_bigf_from_f64(0.5, prec + 16u);
  DO(14,
    if (!x) break;
    AplBigFloat *q = apl_bigf_div(a, x, prec + 16u);
    AplBigFloat *s = q ? apl_bigf_add(x, q, prec + 16u) : NULL;
    AplBigFloat *nx = (s && half) ? apl_bigf_mul(s, half, prec + 16u) : NULL;
    apl_bigf_release(q); apl_bigf_release(s); apl_bigf_release(x);
    x = nx);
  apl_bigf_release(half);
  if (!x) return NULL;
  AplBigFloat *out = bigf_make(x->mant ? apl_big_abs(x->mant) : NULL, x->exp2, 0, prec);
  apl_bigf_release(x);
  return out;
}

/* Compute exp(x) for large finite double `x` using range reduction
 * x = k*ln(2) + r (|r| <= 0.35), Taylor series for exp(r), then shift exp2 += k. */
AplBigFloat *apl_bigf_exp_f64(double x, uint32_t prec) {
  if (!isfinite(x)) return NULL;
  const double INV_LN2 = 1.44269504088896340736;
  /* Cody-Waite split of ln(2) so `x - k*ln(2)` keeps full precision for large x. */
  const double LN2_HI  = 0.693147180369123816490;
  const double LN2_LO  = 1.90821492927058770002e-10;
  int64_t k = (int64_t)llround(x * INV_LN2);
  double r = (x - (double)k * LN2_HI) - (double)k * LN2_LO;
  uint32_t wp = prec + 16u;
  AplBigFloat *xr = apl_bigf_from_f64(r, wp);
  AplBigFloat *sum = apl_bigf_from_f64(1.0, wp);
  AplBigFloat *term = apl_bigf_from_f64(1.0, wp);
  for (int n = 1; n <= 48 && sum && term && xr; ++n) {
    AplBigFloat *t1 = apl_bigf_mul(term, xr, wp);
    AplBigFloat *dn = apl_bigf_from_f64((double)n, wp);
    AplBigFloat *t2 = (t1 && dn) ? apl_bigf_div(t1, dn, wp) : NULL;
    AplBigFloat *ns = t2 ? apl_bigf_add(sum, t2, wp) : NULL;
    apl_bigf_release(t1); apl_bigf_release(dn); apl_bigf_release(term); apl_bigf_release(sum);
    term = t2;
    sum = ns;
    if (term && term->mant && sum && sum->mant &&
        (sum->exp2 - term->exp2) > (int64_t)prec + 8)
      break;
  }
  apl_bigf_release(xr);
  apl_bigf_release(term);
  if (!sum) return NULL;
  AplBigFloat *out = bigf_make(sum->mant ? apl_big_abs(sum->mant) : NULL,
                               sum->exp2 + k, sum->neg, prec);
  apl_bigf_release(sum);
  return out;
}

void apl_bigf_print(FILE *out, const AplBigFloat *bf) {
  if (!bf || !bf->mant || bf->mant->len == 0) { fputc('0', out); return; }
  /* If cleanly representable in normal F64 range without overflow, print
   * standard scientific/decimal digits; otherwise compute exact base-10
   * exponent and ~16 significant decimal digits via AplBig scaling! */
  if (bf->neg) fputs("¯", out);
  int64_t top2 = bf->exp2 + (int64_t)apl_big_bitlen(bf->mant) - 1;
  /* log10(|x|) ~= top2 * log10(2). Target 16 significant decimal digits. */
  const int SIG = 16;
  int64_t exp10 = (int64_t)floor((double)top2 * 0.30102999566398119521);
  int64_t shift10 = (int64_t)(SIG - 1) - exp10;
  /* Compute scaled integer D = round(mant * 2^exp2 * 10^shift10). */
  AplBig *ten = apl_big_from_u64(10);
  AplBig *num = apl_big_abs(bf->mant);
  AplBig *den = apl_big_from_u64(1);
  if (shift10 > 0) {
    AplBig *p10 = apl_big_pow_u64(ten, (uint64_t)shift10);
    AplBig *nx = p10 ? apl_big_mul(num, p10) : NULL;
    apl_big_release(p10); apl_big_release(num);
    num = nx;
  } else if (shift10 < 0) {
    AplBig *p10 = apl_big_pow_u64(ten, (uint64_t)(-shift10));
    AplBig *nx = p10 ? apl_big_mul(den, p10) : NULL;
    apl_big_release(p10); apl_big_release(den);
    den = nx;
  }
  if (bf->exp2 > 0 && num) {
    AplBig *nx = big_shl_bits(num, (uint32_t)bf->exp2);
    apl_big_release(num); num = nx;
  } else if (bf->exp2 < 0 && den) {
    AplBig *nx = big_shl_bits(den, (uint32_t)(-bf->exp2));
    apl_big_release(den); den = nx;
  }
  AplBig *q = NULL, *rem = NULL;
  bool ok = (num && den) && big_divmod_mag(num, den, &q, &rem);
  if (ok && rem && rem->len > 0) {
    /* Round half-up: if 2*rem >= den, q += 1. */
    AplBig *r2 = big_shl_bits(rem, 1);
    if (r2 && big_cmp_mag(r2, den) >= 0) {
      AplBig *one = apl_big_from_u64(1);
      AplBig *q1 = big_add_mag(q, one, 0);
      apl_big_release(one); apl_big_release(q); q = q1;
    }
    apl_big_release(r2);
  }
  apl_big_release(ten); apl_big_release(num); apl_big_release(den); apl_big_release(rem);
  if (!ok || !q) { fputs("<BIGF>", out); return; }

  int64_t dval = 0;
  char dbuf[32];
  if (apl_big_to_i64(q, &dval)) {
    snprintf(dbuf, sizeof dbuf, "%lld", (long long)dval);
  } else {
    /* Rare: rounded up to 10^SIG -> extract via temporary memstream. */
    char *mb = NULL; size_t ml = 0;
    FILE *ms = open_memstream(&mb, &ml);
    apl_big_print(ms, q);
    fclose(ms);
    snprintf(dbuf, sizeof dbuf, "%.31s", mb ? mb : "0");
    free(mb);
  }
  apl_big_release(q);

  size_t dl = strlen(dbuf);
  if (dl == 0) { fputc('0', out); return; }
  /* Adjust exp10 if rounding carried an extra digit (or undershot by 1). */
  exp10 += (int64_t)dl - SIG;
  while (dl > 1 && dbuf[dl - 1] == '0') dbuf[--dl] = 0;
  fputc(dbuf[0], out);
  if (dl > 1) {
    fputc('.', out);
    fputs(dbuf + 1, out);
  }
  if (exp10 != 0) {
    if (exp10 < 0) fprintf(out, "e¯%lld", (long long)(-exp10));
    else           fprintf(out, "e%lld", (long long)exp10);
  }
}
