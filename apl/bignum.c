/* Zero-dependency arbitrary-precision signed integer engine for AIRPL.
 *
 * Representation: refcounted flat limb slab in base 2^32 (little-endian limbs,
 * normalized so limbs[len-1] != 0 and zero has len == 0, neg == 0).
 * Automatically triggered when I64 arithmetic (+, -, ×, integer ⋆) overflows
 * int64_t or when source code contains integer literals beyond INT64_MAX. */
#include "apl.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define APL_BIG_MAX_LIMBS 16384u /* ~524,288 bits safety cap against runaway ⋆ */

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
  DO_REV(a->len, {
    if (a->limbs[i] != b->limbs[i])
      return a->limbs[i] < b->limbs[i] ? -1 : 1;
  });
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
  DO(b->len, {
    h ^= (uint64_t)b->limbs[i];
    h *= UINT64_C(1099511628211);
  });
  return h;
}

static AplBig *big_add_mag(const AplBig *a, const AplBig *b, uint8_t neg) {
  uint32_t n = a->len > b->len ? a->len : b->len;
  AplBig *r = big_alloc(n + 1, neg);
  if (!r) return NULL;
  uint64_t carry = 0;
  DO(n, {
    uint64_t s = carry + (i < a->len ? a->limbs[i] : 0u) + (i < b->len ? b->limbs[i] : 0u);
    r->limbs[i] = (uint32_t)s;
    carry = s >> 32;
  });
  r->limbs[n] = (uint32_t)carry;
  return big_norm(r);
}

/* Precondition: |a| >= |b|. */
static AplBig *big_sub_mag(const AplBig *a, const AplBig *b, uint8_t neg) {
  AplBig *r = big_alloc(a->len, neg);
  if (!r) return NULL;
  int64_t borrow = 0;
  DO(a->len, {
    int64_t d = (int64_t)a->limbs[i] - (i < b->len ? (int64_t)b->limbs[i] : 0) - borrow;
    if (d < 0) { d += (INT64_C(1) << 32); borrow = 1; }
    else borrow = 0;
    r->limbs[i] = (uint32_t)d;
  });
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

AplBig *apl_big_mul(const AplBig *a, const AplBig *b) {
  if (a->len == 0 || b->len == 0) return big_alloc(0, 0);
  if ((uint64_t)a->len + (uint64_t)b->len > APL_BIG_MAX_LIMBS) return NULL;
  uint32_t n = a->len + b->len;
  AplBig *r = big_alloc(n, (uint8_t)(a->neg ^ b->neg));
  if (!r) return NULL;
  DO(a->len, {
    uint64_t carry = 0, ai = a->limbs[i];
    DOK(j, b->len, {
      uint64_t p = (uint64_t)r->limbs[i + j] + ai * (uint64_t)b->limbs[j] + carry;
      r->limbs[i + j] = (uint32_t)p;
      carry = p >> 32;
    });
    r->limbs[i + b->len] = (uint32_t)carry;
  });
  return big_norm(r);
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

/* Exact Euclidean residue `d | x` (Dyalog: result has sign of d, |r| < |d|).
 * Uses bitwise shift-subtract division over magnitudes for simplicity and exactness. */
static bool big_divmod_mag(const AplBig *a, const AplBig *b,
                           AplBig **q_out, AplBig **r_out) {
  if (b->len == 0) return false;
  if (big_cmp_mag(a, b) < 0) {
    if (q_out) *q_out = big_alloc(0, 0);
    if (r_out) *r_out = apl_big_abs(a);
    return true;
  }
  uint32_t nbits = a->len * 32u;
  AplBig *q = big_alloc(a->len, 0);
  AplBig *rem = big_alloc(a->len + 1, 0);
  if (!q || !rem) { apl_big_release(q); apl_big_release(rem); return false; }
  rem->len = 0;

  for (uint32_t bit = nbits; bit-- > 0;) {
    /* rem = (rem << 1) | bit(a, bit) */
    uint32_t carry = (a->limbs[bit >> 5] >> (bit & 31u)) & 1u;
    DO(rem->len, {
      uint32_t next_c = rem->limbs[i] >> 31;
      rem->limbs[i] = (rem->limbs[i] << 1) | carry;
      carry = next_c;
    });
    if (carry) rem->limbs[rem->len++] = carry;
    if (big_cmp_mag(rem, b) >= 0) {
      int64_t borrow = 0;
      DO(rem->len, {
        int64_t d = (int64_t)rem->limbs[i] - (i < b->len ? (int64_t)b->limbs[i] : 0) - borrow;
        if (d < 0) { d += (INT64_C(1) << 32); borrow = 1; }
        else borrow = 0;
        rem->limbs[i] = (uint32_t)d;
      });
      big_norm(rem);
      q->limbs[bit >> 5] |= (1u << (bit & 31u));
    }
  }
  big_norm(q);
  if (q_out) *q_out = q; else apl_big_release(q);
  if (r_out) *r_out = rem; else apl_big_release(rem);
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
    size_t chunk = (n - pos > 9) ? 9 : (n - pos);
    uint64_t mul = 1, val = 0;
    DO(chunk, { mul *= 10u; val = val * 10u + (uint64_t)(digits[pos + i] - '0'); });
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
  /* Repeatedly divide a scratch copy by 10^9 to extract base-10^9 decimal digits. */
  uint32_t *cur = (uint32_t *)malloc((size_t)b->len * sizeof(uint32_t));
  size_t cap = (size_t)b->len * 2u + 4u;
  uint32_t *chunks = (uint32_t *)malloc(cap * sizeof(uint32_t));
  if (!cur || !chunks) { free(cur); free(chunks); fputs("<OOM>", out); return; }
  memcpy(cur, b->limbs, (size_t)b->len * sizeof(uint32_t));
  uint32_t clen = b->len;
  size_t nchunks = 0;
  while (clen > 0) {
    uint64_t rem = 0;
    DO_REV(clen, {
      uint64_t v = (rem << 32) | cur[i];
      cur[i] = (uint32_t)(v / 1000000000u);
      rem = v % 1000000000u;
    });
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
