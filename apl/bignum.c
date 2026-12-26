/* Zero-dependency arbitrary-precision integer (AplBig) & binary floating-point
 * (AplBigFloat) engine for AIRPL.
 *
 * - AplBig: refcounted base-2^32 limb slab, Karatsuba O(n^1.585) multiply
 *   (>= 24 limbs), and Knuth Algorithm D multi-limb division/residue.
 * - AplBigFloat: refcounted `(-1)^neg * mant * 2^exp2` normalized to `prec`
 *   bits (default 256 ~= 77 decimal digits), auto-promoted on F64 overflow
 *   (e.g. 1e308 * 10, *1000) or non-exact bignum division. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <unistd.h>
#endif
#include "apl.h"
#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Adaptive bignum memory policy:
 * - <= 4 MiB (1M limbs): fast standard Karatsuba / Knuth path, no OS RAM query.
 * - > 4 MiB up to 1 GiB (268M limbs): upfront available-RAM check (75% of free
 *   physical RAM, capped at 1 GiB) so huge computations (`2⋆100000000`, `×/⍳200000`)
 *   succeed cleanly when RAM permits, and impossible requests report exact MB
 *   needed vs available/limit without thrashing swap. */
#define APL_BIG_FAST_LIMBS 1048576u    /* 4 MiB fast-path threshold */
#define APL_BIG_MAX_LIMBS  268435456u  /* 1 GiB hard safety ceiling */
#define APL_KARATSUBA_MIN 24u
#define BG   AplBig
#define BF   AplBigFloat
#define BREL apl_big_release
#define FREL apl_bigf_release
#define B0(a) (!(a) || !(a)->len)
#define F0(a) (!(a) || !(a)->mant || !(a)->mant->len)

static _Thread_local size_t g_big_oom_need = 0;
static _Thread_local size_t g_big_oom_limit = 0;

Z size_t big_effective_limit_bytes(V) {
  size_t hard = sizeof(BG) + (size_t)APL_BIG_MAX_LIMBS * 4u;
  size_t avail = 0;
#ifdef _WIN32
  MEMORYSTATUSEX ms;
  ms.dwLength = sizeof ms;
  if (GlobalMemoryStatusEx(&ms)) avail = (size_t)ms.ullAvailPhys;
#elif defined(_SC_AVPHYS_PAGES) && defined(_SC_PAGESIZE)
  long pg = sysconf(_SC_AVPHYS_PAGES), ps = sysconf(_SC_PAGESIZE);
  if (pg > 0 && ps > 0) avail = (size_t)pg * (size_t)ps;
#endif
  if (avail > 0) {
    size_t budget = (avail / 4u) * 3u; /* cap at 75% of currently free RAM */
    if (budget < hard) R budget;
  }
  R hard;
}

V apl_big_last_oom(size_t *need_bytes, size_t *limit_bytes) {
  if (need_bytes) *need_bytes = g_big_oom_need;
  if (limit_bytes) *limit_bytes = g_big_oom_limit;
}

/* ============================================================================
 * AplBig: Arbitrary-precision signed integers (base 2^32)
 * ============================================================================ */

Z BG *big_alloc(UW len, B neg) {
  size_t need = sizeof(BG) + (size_t)len * 4u;
  if (len > APL_BIG_FAST_LIMBS) {
    size_t lim = big_effective_limit_bytes();
    if (len > APL_BIG_MAX_LIMBS || need > lim) {
      g_big_oom_need = need;
      g_big_oom_limit = lim;
      R NULL;
    }
  }
  BG *b = (BG *)calloc(1, need);
  if (!b) {
    g_big_oom_need = need;
    g_big_oom_limit = 0;
    R NULL;
  }
  b->refs = 1; b->neg = neg; b->len = len;
  R b;
}

Z BG *big_norm(BG *b) {
  P(!b, NULL);
  while (b->len && !b->limbs[b->len - 1]) b->len--;
  if (!b->len) b->neg = 0;
  R b;
}

BG *apl_big_retain(BG *b)  { if (b) b->refs++; R b; }
V   apl_big_release(BG *b) { if (b && --b->refs == 0) free(b); }

UW apl_big_bitlen(const BG *a) {
  P(B0(a), 0);
  R (a->len - 1u) * 32u + (32u - (UW)__builtin_clz(a->limbs[a->len - 1]));
}

BG *apl_big_from_u64(UJ v) {
  P(!v, big_alloc(0, 0));
  UW hi = (UW)(v >> 32);
  BG *b = big_alloc(hi ? 2u : 1u, 0);
  P(!b, NULL);
  b->limbs[0] = (UW)v;
  if (hi) b->limbs[1] = hi;
  R b;
}

BG *apl_big_from_i64(J v) {
  P(!v, big_alloc(0, 0));
  B neg = v < 0;
  BG *b = apl_big_from_u64(neg ? (UJ)(-(v + 1)) + 1u : (UJ)v);
  if (b) b->neg = neg;
  R b;
}

BG *apl_big_neg(const BG *a) {
  BG *b = big_alloc(a->len, a->len ? (B)!a->neg : 0);
  P(!b, NULL);
  if (a->len) memcpy(b->limbs, a->limbs, (size_t)a->len * 4);
  R b;
}

BG *apl_big_abs(const BG *a) {
  BG *b = big_alloc(a->len, 0);
  P(!b, NULL);
  if (a->len) memcpy(b->limbs, a->limbs, (size_t)a->len * 4);
  R b;
}

Z int big_cmp_mag(const BG *a, const BG *b) {
  P(a->len != b->len, ICMP(a->len, b->len));
  DO_REV(a->len, if (a->limbs[i] != b->limbs[i]) R ICMP(a->limbs[i], b->limbs[i]));
  R 0;
}

int apl_big_cmp(const BG *a, const BG *b) {
  P(!a->len && !b->len, 0);
  P(a->neg != b->neg, a->neg ? -1 : 1);
  int m = big_cmp_mag(a, b);
  R a->neg ? -m : m;
}

E apl_big_to_f64(const BG *b) {
  P(B0(b), 0.0);
  E acc = 0.0;
  DO_REV(b->len, acc = ldexp(acc, 32) + (E)b->limbs[i]);
  R b->neg ? -acc : acc;
}

bool apl_big_to_i64(const BG *b, J *out) {
  if (B0(b)) { *out = 0; R true; }
  P(b->len > 2, false);
  UJ mag = (UJ)b->limbs[0] | (b->len == 2 ? ((UJ)b->limbs[1] << 32) : 0u);
  if (!b->neg) { P(mag > (UJ)INT64_MAX, false); *out = (J)mag; R true; }
  P(mag > (UJ)INT64_MAX + 1u, false);
  *out = (mag == (UJ)INT64_MAX + 1u) ? INT64_MIN : -(J)mag;
  R true;
}

UJ apl_big_hash(const BG *b) {
  UJ h = UINT64_C(14695981039346656037) ^ (b ? b->neg : 0u);
  P(!b, h);
  DO(b->len, h = (h ^ (UJ)b->limbs[i]) * UINT64_C(1099511628211));
  R h;
}

Z BG *big_add_mag(const BG *a, const BG *b, B neg) {
  UW n = MAX2(a->len, b->len);
  BG *r = big_alloc(n + 1, neg);
  P(!r, NULL);
  UJ cy = 0;
  DO(n, { UJ s = cy + (i < a->len ? a->limbs[i] : 0u) + (i < b->len ? b->limbs[i] : 0u);
          r->limbs[i] = (UW)s; cy = s >> 32; });
  r->limbs[n] = (UW)cy;
  R big_norm(r);
}

/* Precondition: |a| >= |b|. */
Z BG *big_sub_mag(const BG *a, const BG *b, B neg) {
  BG *r = big_alloc(a->len, neg);
  P(!r, NULL);
  J bw = 0;
  DO(a->len, { J d = (J)a->limbs[i] - (i < b->len ? (J)b->limbs[i] : 0) - bw;
               if (d < 0) { d += (INT64_C(1) << 32); bw = 1; } else bw = 0;
               r->limbs[i] = (UW)d; });
  R big_norm(r);
}

BG *apl_big_add(const BG *a, const BG *b) {
  P(a->neg == b->neg, big_add_mag(a, b, a->neg));
  int c = big_cmp_mag(a, b);
  R !c ? big_alloc(0, 0) : c > 0 ? big_sub_mag(a, b, a->neg) : big_sub_mag(b, a, b->neg);
}

BG *apl_big_sub(const BG *a, const BG *b) {
  P(a->neg != b->neg, big_add_mag(a, b, a->neg));
  int c = big_cmp_mag(a, b);
  R !c ? big_alloc(0, 0) : c > 0 ? big_sub_mag(a, b, a->neg) : big_sub_mag(b, a, (B)!a->neg);
}

Z BG *big_shl_bits(const BG *a, UW sh) {
  P(B0(a), big_alloc(0, 0));
  P(!sh, apl_big_abs(a));
  UW w = sh >> 5, b = sh & 31u;
  P((UJ)a->len + w + 1u > APL_BIG_MAX_LIMBS, NULL);
  BG *r = big_alloc(a->len + w + (b ? 1u : 0u), a->neg);
  P(!r, NULL);
  if (!b) memcpy(r->limbs + w, a->limbs, (size_t)a->len * 4);
  else {
    UW cy = 0;
    DO(a->len, { r->limbs[i + w] = (a->limbs[i] << b) | cy; cy = a->limbs[i] >> (32u - b); });
    r->limbs[a->len + w] = cy;
  }
  R big_norm(r);
}

Z BG *big_shr_bits_round(const BG *a, UW sh) {
  P(B0(a), big_alloc(0, 0));
  P(!sh, apl_big_abs(a));
  UW bl = apl_big_bitlen(a);
  P(sh > bl, big_alloc(0, 0));
  P(sh == bl, apl_big_from_u64(1)); /* >= 0.5 -> round up */
  UW w = sh >> 5, b = sh & 31u, gb = sh - 1u;
  UW guard = (a->limbs[gb >> 5] >> (gb & 31u)) & 1u;
  bool sticky = false;
  if (guard) {
    UW gw = gb >> 5, gbit = gb & 31u;
    if (gbit && (a->limbs[gw] & ((1u << gbit) - 1u))) sticky = true;
    DO(gw, if (a->limbs[i]) { sticky = true; break; });
  }
  UW rlen = a->len - w;
  BG *r = big_alloc(rlen + 1u, 0);
  P(!r, NULL);
  if (!b) memcpy(r->limbs, a->limbs + w, (size_t)rlen * 4);
  else DO(rlen, r->limbs[i] = (a->limbs[i + w] >> b) |
                              (i + w + 1u < a->len ? (a->limbs[i + w + 1u] << (32u - b)) : 0u));
  big_norm(r);
  if (guard && (sticky || (r->len && (r->limbs[0] & 1u)))) {
    UJ cy = 1;
    DO(r->len, { UJ s = (UJ)r->limbs[i] + cy; r->limbs[i] = (UW)s; cy = s >> 32; if (!cy) break; });
    if (cy) r->limbs[r->len++] = (UW)cy;
  }
  R big_norm(r);
}

Z BG *big_slice(const BG *a, UW st, UW cnt) {
  P(st >= a->len || !cnt, big_alloc(0, 0));
  UW n = MIN2(cnt, a->len - st);
  BG *r = big_alloc(n, 0);
  P(!r, NULL);
  memcpy(r->limbs, a->limbs + st, (size_t)n * 4);
  R big_norm(r);
}

Z BG *big_mul_schoolbook(const BG *a, const BG *b, B neg) {
  BG *r = big_alloc(a->len + b->len, neg);
  P(!r, NULL);
  DO(a->len, {
    UJ cy = 0, ai = a->limbs[i];
    DOK(j, b->len, { UJ p = (UJ)r->limbs[i + j] + ai * b->limbs[j] + cy;
                     r->limbs[i + j] = (UW)p; cy = p >> 32; });
    r->limbs[i + b->len] = (UW)cy;
  });
  R big_norm(r);
}

Z V big_acc_shifted(BG *r, const BG *src, UW off) {
  UJ cy = 0;
  DO(src->len, { UJ s = (UJ)r->limbs[i + off] + src->limbs[i] + cy;
                 r->limbs[i + off] = (UW)s; cy = s >> 32; });
  for (UW k = off + src->len; cy && k < r->len; ++k) {
    UJ s = (UJ)r->limbs[k] + cy; r->limbs[k] = (UW)s; cy = s >> 32;
  }
}

/* Karatsuba O(n^1.585) multiplication for operands with >= APL_KARATSUBA_MIN limbs. */
Z BG *big_mul_mag(const BG *a, const BG *b) {
  P(!a->len || !b->len, big_alloc(0, 0));
  P(MIN2(a->len, b->len) < APL_KARATSUBA_MIN, big_mul_schoolbook(a, b, 0));
  UW m = MAX2(a->len, b->len) >> 1;
  BG *a0 = big_slice(a, 0, m), *a1 = big_slice(a, m, a->len);
  BG *b0 = big_slice(b, 0, m), *b1 = big_slice(b, m, b->len);
  BG *z0 = NULL, *z2 = NULL, *sa = NULL, *sb = NULL, *z1p = NULL, *z1 = NULL, *r = NULL;
  if (!a0 || !a1 || !b0 || !b1) goto done;
  z0 = big_mul_mag(a0, b0); z2 = big_mul_mag(a1, b1);
  sa = big_add_mag(a0, a1, 0); sb = big_add_mag(b0, b1, 0);
  if (!z0 || !z2 || !sa || !sb) goto done;
  z1p = big_mul_mag(sa, sb);
  if (!z1p) goto done;
  { BG *t = big_sub_mag(z1p, z0, 0); if (!t) goto done; z1 = big_sub_mag(t, z2, 0); BREL(t); if (!z1) goto done; }
  /* Assemble r = z0 + (z1 << 32*m) + (z2 << 64*m) directly into one limb slab. */
  r = big_alloc(a->len + b->len + 1u, 0);
  if (!r) goto done;
  memcpy(r->limbs, z0->limbs, (size_t)z0->len * 4);
  big_acc_shifted(r, z1, m);
  big_acc_shifted(r, z2, m * 2u);
  big_norm(r);
done:
  BREL(a0); BREL(a1); BREL(b0); BREL(b1); BREL(z0); BREL(z2);
  BREL(sa); BREL(sb); BREL(z1p); BREL(z1);
  R r;
}

BG *apl_big_mul(const BG *a, const BG *b) {
  P(!a->len || !b->len, big_alloc(0, 0));
  UJ sum_limbs = (UJ)a->len + (UJ)b->len;
  if (sum_limbs > APL_BIG_FAST_LIMBS) {
    size_t lim = big_effective_limit_bytes();
    size_t need = (sum_limbs > SIZE_MAX / 4u) ? SIZE_MAX : (sizeof(BG) + (size_t)sum_limbs * 4u);
    if (sum_limbs > APL_BIG_MAX_LIMBS || need > lim) {
      g_big_oom_need = need;
      g_big_oom_limit = lim;
      R NULL;
    }
  }
  BG *r = big_mul_mag(a, b);
  if (r && r->len) r->neg = (B)(a->neg ^ b->neg);
  R r;
}

BG *apl_big_pow_u64(const BG *base, UJ exp) {
  P(!exp, apl_big_from_u64(1));
  P(B0(base), big_alloc(0, 0));
  UW bl = apl_big_bitlen(base);
  /* Exact upfront size check against adaptive RAM / 1 GiB cap before allocating. */
  if (bl > 1u) {
    UJ lo_bits = (UJ)(bl - 1u);
    size_t lim = big_effective_limit_bytes();
    UJ max_limbs = (UJ)((lim > sizeof(BG) ? lim - sizeof(BG) : 0u) / 4u);
    if (max_limbs > APL_BIG_MAX_LIMBS) max_limbs = APL_BIG_MAX_LIMBS;
    if (exp > (max_limbs * 32u) / lo_bits) {
      UJ est_limbs = (exp <= UINT64_MAX / lo_bits) ? ((lo_bits * exp) / 32u + 1u) : (UINT64_MAX / 4u);
      g_big_oom_need = (est_limbs > (SIZE_MAX - sizeof(BG)) / 4u)
                     ? SIZE_MAX : (sizeof(BG) + (size_t)est_limbs * 4u);
      g_big_oom_limit = lim;
      R NULL;
    }
  }
  /* O(n) power-of-2 fast path: (±2^k)^exp = (±1) << (k * exp) with zero squarings! */
  if (base->len == 1u && base->limbs[0] > 1u && (base->limbs[0] & (base->limbs[0] - 1u)) == 0u) {
    UJ k = (UJ)__builtin_ctz(base->limbs[0]);
    UJ bit = k * exp;
    UW nlimbs = (UW)(bit / 32u) + 1u;
    BG *r = big_alloc(nlimbs, (B)(base->neg && (exp & 1u)));
    P(!r, NULL);
    r->limbs[bit / 32u] = 1u << (bit & 31u);
    R r;
  }
  BG *res = apl_big_from_u64(1);
  P(!res, NULL);
  BG *cur = apl_big_retain((BG *)base);
  while (exp) {
    if (exp & 1u) { BG *nx = apl_big_mul(res, cur); BREL(res); if (!nx) { BREL(cur); R NULL; } res = nx; }
    if ((exp >>= 1)) { BG *sq = apl_big_mul(cur, cur); BREL(cur); if (!sq) { BREL(res); R NULL; } cur = sq; }
  }
  BREL(cur);
  R res;
}

/* Knuth Algorithm D (TAOCP Vol. 2, §4.3.1) base-2^32 multi-limb division with
 * O(n) single-limb fast path: yields non-negative (q, r) with |a| = q*|b| + r. */
Z bool big_divmod_mag(const BG *a, const BG *b, BG **qo, BG **ro) {
  P(B0(b), false);
  if (big_cmp_mag(a, b) < 0) { if (qo) *qo = big_alloc(0, 0); if (ro) *ro = apl_big_abs(a); R true; }
  if (b->len == 1) {
    UJ dv = b->limbs[0], rem = 0;
    BG *q = big_alloc(a->len, 0); P(!q, false);
    DO_REV(a->len, { UJ cur = (rem << 32) | a->limbs[i]; q->limbs[i] = (UW)(cur / dv); rem = cur % dv; });
    big_norm(q);
    if (qo) *qo = q; else BREL(q);
    if (ro) *ro = apl_big_from_u64(rem);
    R true;
  }
  UW n = b->len, m = a->len - n, sh = (UW)__builtin_clz(b->limbs[n - 1]);
  UW *vn = (UW *)calloc(n, 4), *un = (UW *)calloc((size_t)a->len + 1u, 4);
  BG *q = big_alloc(m + 1u, 0);
  if (!vn || !un || !q) { free(vn); free(un); BREL(q); R false; }
  if (!sh) { memcpy(vn, b->limbs, (size_t)n * 4); memcpy(un, a->limbs, (size_t)a->len * 4); }
  else {
    DO_REV(n, vn[i] = (b->limbs[i] << sh) | (i ? (b->limbs[i - 1] >> (32u - sh)) : 0u));
    un[a->len] = a->limbs[a->len - 1] >> (32u - sh);
    DO_REV(a->len, un[i] = (a->limbs[i] << sh) | (i ? (a->limbs[i - 1] >> (32u - sh)) : 0u));
  }
  const UJ BASE = UINT64_C(1) << 32;
  UJ vn1 = vn[n - 1], vn2 = vn[n - 2];
  for (J j = (J)m; j >= 0; --j) {
    UJ u2 = ((UJ)un[j + n] << 32) | un[j + n - 1], qhat = u2 / vn1, rhat = u2 % vn1;
    while (qhat >= BASE || qhat * vn2 > (rhat << 32) + un[j + n - 2]) {
      qhat--; rhat += vn1; if (rhat >= BASE) break;
    }
    J k = 0;
    DO(n, { UJ p = qhat * vn[i]; J t = (J)un[j + (J)i] - k - (J)(p & 0xFFFFFFFFu);
            un[j + (J)i] = (UW)t; k = (J)(p >> 32) - (t >> 32); });
    J t = (J)un[j + n] - k; un[j + n] = (UW)t; q->limbs[j] = (UW)qhat;
    if (t < 0) { /* Rare Knuth D add-back step (prob <= 2 / 2^32). */
      q->limbs[j]--; UJ cy = 0;
      DO(n, { UJ s = (UJ)un[j + (J)i] + vn[i] + cy; un[j + (J)i] = (UW)s; cy = s >> 32; });
      un[j + n] += (UW)cy;
    }
  }
  big_norm(q);
  if (ro) {
    BG *rem = big_alloc(n, 0);
    if (!rem) { free(vn); free(un); BREL(q); R false; }
    if (!sh) memcpy(rem->limbs, un, (size_t)n * 4);
    else DO(n, rem->limbs[i] = (un[i] >> sh) | (i + 1u < n ? (un[i + 1u] << (32u - sh)) : 0u));
    *ro = big_norm(rem);
  }
  free(vn); free(un);
  if (qo) *qo = q; else BREL(q);
  R true;
}

bool apl_big_divmod(const BG *num, const BG *den, BG **qo, BG **ro) {
  BG *q = NULL, *r = NULL;
  P(!big_divmod_mag(num, den, &q, &r), false);
  if (q->len) q->neg = (B)(num->neg ^ den->neg);
  if (r->len) r->neg = num->neg;
  if (qo) *qo = q; else BREL(q);
  if (ro) *ro = r; else BREL(r);
  R true;
}

BG *apl_big_mod_euclid(const BG *d, const BG *x) {
  P(!d->len, apl_big_retain((BG *)x)); /* Dyalog: 0 | x = x */
  BG *rem = NULL; P(!big_divmod_mag(x, d, NULL, &rem), NULL);
  P(!rem->len, rem);
  rem->neg = x->neg;
  if (rem->neg != d->neg) { BG *adj = apl_big_add(rem, d); BREL(rem); R adj; }
  R rem;
}

BG *apl_big_from_dec(const char *digits, size_t n, bool neg) {
  BG *acc = big_alloc(0, 0); P(!acc, NULL);
  for (size_t pos = 0; pos < n;) {
    size_t ch = MIN2(n - pos, (size_t)9);
    UJ mul = 1, val = 0;
    DO(ch, { mul *= 10u; val = val * 10u + (UJ)(digits[pos + i] - '0'); });
    pos += ch;
    BG *bm = apl_big_from_u64(mul), *bv = apl_big_from_u64(val);
    BG *p = apl_big_mul(acc, bm), *s = p ? apl_big_add(p, bv) : NULL;
    BREL(bm); BREL(bv); BREL(p); BREL(acc);
    P(!s, NULL); acc = s;
  }
  if (acc->len && neg) acc->neg = 1;
  R acc;
}

/* Recursive divide-and-conquer base-10^9 printer for huge bignums (> 128 limbs,
 * e.g. 100000! = 456,574 digits) using O(M(n) log n) splits instead of O(n^2). */
Z V big_print_small(FILE *out, const BG *b, size_t pad_chunks) {
  if (B0(b)) {
    if (pad_chunks == 0) fputc('0', out);
    else DO(pad_chunks, fputs("000000000", out));
    R;
  }
  UW *cur = (UW *)malloc((size_t)b->len * 4u);
  size_t cap = (size_t)b->len * 2u + 4u, nch = 0;
  UW *ch = (UW *)malloc(cap * 4u);
  if (!cur || !ch) { free(cur); free(ch); fputs("<OOM>", out); R; }
  memcpy(cur, b->limbs, (size_t)b->len * 4u);
  UW clen = b->len;
  while (clen) {
    UJ rem = 0;
    DO_REV(clen, { UJ v = (rem << 32) | cur[i]; cur[i] = (UW)(v / 1000000000u); rem = v % 1000000000u; });
    while (clen && !cur[clen - 1]) clen--;
    if (nch == cap) { cap *= 2; ch = (UW *)realloc(ch, cap * 4u); }
    ch[nch++] = (UW)rem;
  }
  if (pad_chunks > 0) {
    for (size_t k = pad_chunks; k > nch; --k) fputs("000000000", out);
    DO_REV(nch, fprintf(out, "%09u", ch[i]));
  } else if (!nch) {
    fputc('0', out);
  } else {
    fprintf(out, "%u", ch[nch - 1]);
    DO_REV(nch - 1, fprintf(out, "%09u", ch[i]));
  }
  free(cur); free(ch);
}

Z V big_print_dc(FILE *out, const BG *b, BG *const *pows, int lvl, size_t pad_chunks) {
  if (b->len <= 128u || lvl < 0) {
    big_print_small(out, b, pad_chunks);
    R;
  }
  while (lvl > 0 && big_cmp_mag(b, pows[lvl]) < 0) {
    if (pad_chunks > ((size_t)1u << (unsigned)lvl)) break;
    lvl--;
  }
  if (big_cmp_mag(b, pows[lvl]) < 0) {
    big_print_dc(out, b, pows, lvl - 1, pad_chunks);
    R;
  }
  BG *q = NULL, *r = NULL;
  if (!big_divmod_mag(b, pows[lvl], &q, &r)) {
    big_print_small(out, b, pad_chunks);
    R;
  }
  size_t lo_chunks = (size_t)1u << (unsigned)lvl;
  size_t hi_pad = pad_chunks > lo_chunks ? pad_chunks - lo_chunks : 0;
  big_print_dc(out, q, pows, lvl - 1, hi_pad);
  big_print_dc(out, r, pows, lvl - 1, lo_chunks);
  BREL(q); BREL(r);
}

V apl_big_print(FILE *out, const BG *b) {
  if (B0(b)) { fputc('0', out); R; }
  if (b->neg) fputs("¯", out);
  if (b->len <= 128u) { big_print_small(out, b, 0); R; }
  /* Build power table pows[k] = (10^9)^(2^k) up to half the limb width of b. */
  BG *pows[24];
  int np = 0;
  pows[0] = apl_big_from_u64(1000000000u);
  if (!pows[0]) { big_print_small(out, b, 0); R; }
  np = 1;
  while (np < 24 && pows[np - 1]->len * 2u <= b->len) {
    BG *sq = apl_big_mul(pows[np - 1], pows[np - 1]);
    if (!sq) break;
    pows[np++] = sq;
  }
  BG *ab = apl_big_abs(b);
  if (ab) { big_print_dc(out, ab, pows, np - 1, 0); BREL(ab); }
  else big_print_small(out, b, 0);
  DO(np, BREL(pows[i]));
}

/* ============================================================================
 * AplBigFloat: Arbitrary-precision binary floating point (-1)^neg * mant * 2^exp2
 * ============================================================================ */

Z BF *bigf_make(BG *m, J exp2, B neg, UW prec) {
  if (prec < 64u) prec = 64u;
  BF *bf = (BF *)calloc(1, sizeof *bf);
  if (!bf) { BREL(m); R NULL; }
  bf->refs = 1; bf->prec = prec;
  if (B0(m)) { BREL(m); R bf; }
  m->neg = 0;
  UW bl = apl_big_bitlen(m);
  if (bl > prec) {
    UW sh = bl - prec;
    BG *rd = big_shr_bits_round(m, sh); BREL(m);
    if (!rd) { free(bf); R NULL; }
    exp2 += (J)sh;
    UW rbl = apl_big_bitlen(rd);
    if (rbl > prec) { /* Rounding carry grew bitlen to prec+1 -> re-shift by 1. */
      BG *r2 = big_shr_bits_round(rd, rbl - prec); BREL(rd);
      if (!r2) { free(bf); R NULL; }
      exp2 += (J)(rbl - prec); rd = r2;
    }
    m = rd;
  } else if (bl < prec) {
    UW sh = prec - bl;
    BG *sf = big_shl_bits(m, sh); BREL(m);
    if (!sf) { free(bf); R NULL; }
    exp2 -= (J)sh; m = sf;
  }
  bf->neg = neg; bf->exp2 = exp2; bf->mant = m;
  R bf;
}

BF *apl_bigf_retain(BF *bf)  { if (bf) bf->refs++; R bf; }
V   apl_bigf_release(BF *bf) { if (bf && --bf->refs == 0) { BREL(bf->mant); free(bf); } }

BF *apl_bigf_from_f64(E v, UW prec) {
  P(!isfinite(v), NULL);
  P(v == 0.0, bigf_make(NULL, 0, 0, prec));
  int e = 0; E m = frexp(fabs(v), &e);
  R bigf_make(apl_big_from_u64((UJ)ldexp(m, 53)), (J)e - 53, v < 0.0, prec);
}

BF *apl_bigf_from_big(const BG *b, UW prec) {
  R B0(b) ? bigf_make(NULL, 0, 0, prec) : bigf_make(apl_big_abs(b), 0, b->neg, prec);
}
BF *apl_bigf_neg(const BF *a) {
  R F0(a) ? bigf_make(NULL, 0, 0, a ? a->prec : 256u)
          : bigf_make(apl_big_abs(a->mant), a->exp2, (B)!a->neg, a->prec);
}
BF *apl_bigf_abs(const BF *a) {
  R F0(a) ? bigf_make(NULL, 0, 0, a ? a->prec : 256u)
          : bigf_make(apl_big_abs(a->mant), a->exp2, 0, a->prec);
}

Z int bigf_cmp_mag(const BF *a, const BF *b) {
  bool az = F0(a), bz = F0(b);
  P(az && bz, 0); P(az, -1); P(bz, 1);
  J ta = a->exp2 + (J)apl_big_bitlen(a->mant), tb = b->exp2 + (J)apl_big_bitlen(b->mant);
  P(ta != tb, ICMP(ta, tb));
  P(a->prec == b->prec, big_cmp_mag(a->mant, b->mant));
  UW p = MAX2(a->prec, b->prec);
  BG *ma = big_shl_bits(a->mant, p - a->prec), *mb = big_shl_bits(b->mant, p - b->prec);
  int c = (ma && mb) ? big_cmp_mag(ma, mb) : 0;
  BREL(ma); BREL(mb); R c;
}

int apl_bigf_cmp(const BF *a, const BF *b) {
  bool az = F0(a), bz = F0(b);
  P(az && bz, 0); P(az, b->neg ? 1 : -1); P(bz, a->neg ? -1 : 1);
  P(a->neg != b->neg, a->neg ? -1 : 1);
  int m = bigf_cmp_mag(a, b); R a->neg ? -m : m;
}

E apl_bigf_to_f64(const BF *bf) {
  P(F0(bf), 0.0);
  UW bl = apl_big_bitlen(bf->mant); J top = bf->exp2 + (J)bl;
  P(top > 1024, bf->neg ? -INFINITY : INFINITY);
  P(top < -1080, 0.0);
  BG *m53 = bl > 53u ? big_shr_bits_round(bf->mant, bl - 53u) : apl_big_abs(bf->mant);
  E v = m53 ? ldexp(apl_big_to_f64(m53), (int)(bf->exp2 + (bl > 53u ? (J)(bl - 53u) : 0))) : 0.0;
  BREL(m53); R bf->neg ? -v : v;
}

UJ apl_bigf_hash(const BF *bf) {
  P(F0(bf), UINT64_C(14695981039346656037));
  R apl_big_hash(bf->mant) ^ ((UJ)bf->exp2 * UINT64_C(0x9E3779B97F4A7C15)) ^ bf->neg;
}

BF *apl_bigf_add(const BF *a, const BF *b, UW prec) {
  if (F0(a)) R F0(b) ? bigf_make(NULL, 0, 0, prec) : bigf_make(apl_big_abs(b->mant), b->exp2, b->neg, prec);
  if (F0(b)) R bigf_make(apl_big_abs(a->mant), a->exp2, a->neg, prec);
  if (b->exp2 + (J)apl_big_bitlen(b->mant) > a->exp2 + (J)apl_big_bitlen(a->mant))
    SWAP_T(const BF *, a, b);
  J de = a->exp2 - b->exp2;
  UW work = MAX2(prec, MAX2(a->prec, b->prec)) + 4u;
  P(de > (J)work + 64, bigf_make(apl_big_abs(a->mant), a->exp2, a->neg, prec));
  BG *ma = de >= 0 ? big_shl_bits(a->mant, (UW)de) : apl_big_abs(a->mant);
  BG *mb = de >= 0 ? apl_big_abs(b->mant) : big_shl_bits(b->mant, (UW)(-de));
  J ce = de >= 0 ? b->exp2 : a->exp2;
  if (!ma || !mb) { BREL(ma); BREL(mb); R NULL; }
  BG *sum = NULL; B neg = a->neg;
  if (a->neg == b->neg) sum = big_add_mag(ma, mb, 0);
  else {
    int c = big_cmp_mag(ma, mb);
    if (!c) { BREL(ma); BREL(mb); R bigf_make(NULL, 0, 0, prec); }
    sum = c > 0 ? big_sub_mag(ma, mb, 0) : big_sub_mag(mb, ma, 0);
    neg = c > 0 ? a->neg : b->neg;
  }
  BREL(ma); BREL(mb);
  R sum ? bigf_make(sum, ce, neg, prec) : NULL;
}

BF *apl_bigf_sub(const BF *a, const BF *b, UW prec) {
  BF *nb = apl_bigf_neg(b); P(!nb, NULL);
  BF *r = apl_bigf_add(a, nb, prec); FREL(nb); R r;
}

BF *apl_bigf_mul(const BF *a, const BF *b, UW prec) {
  P(F0(a) || F0(b), bigf_make(NULL, 0, 0, prec));
  BG *p = big_mul_mag(a->mant, b->mant);
  R p ? bigf_make(p, a->exp2 + b->exp2, (B)(a->neg ^ b->neg), prec) : NULL;
}

BF *apl_bigf_div(const BF *a, const BF *b, UW prec) {
  if (F0(b)) R F0(a) ? apl_bigf_from_f64(1.0, prec) : NULL; /* Dyalog 0÷0=1 */
  P(F0(a), bigf_make(NULL, 0, 0, prec));
  UW sh = prec + 2u + apl_big_bitlen(b->mant);
  BG *num = big_shl_bits(a->mant, sh), *q = NULL;
  P(!num, NULL);
  bool ok = big_divmod_mag(num, b->mant, &q, NULL); BREL(num);
  P(!ok || !q, NULL);
  R bigf_make(q, a->exp2 - b->exp2 - (J)sh, (B)(a->neg ^ b->neg), prec);
}

bool apl_bigf_ct_eq(const BF *a, const BF *b, E ct) {
  P(!apl_bigf_cmp(a, b), true);
  P(ct <= 0.0, false);
  UW prec = MAX2(a ? a->prec : 64u, b ? b->prec : 64u);
  BF *d = apl_bigf_sub(a, b, prec), *ad = d ? apl_bigf_abs(d) : NULL;
  BF *aa = apl_bigf_abs(a), *ab = apl_bigf_abs(b), *cb = apl_bigf_from_f64(ct, prec);
  BF *sc = (aa && ab && apl_bigf_cmp(aa, ab) >= 0) ? aa : ab;
  BF *tol = (cb && sc) ? apl_bigf_mul(cb, sc, prec) : NULL;
  bool eq = (ad && tol) && apl_bigf_cmp(ad, tol) <= 0;
  FREL(d); FREL(ad); FREL(aa); FREL(ab); FREL(cb); FREL(tol);
  R eq;
}

BF *apl_bigf_pow_i64(const BF *base, J exp, UW prec) {
  P(!exp, apl_bigf_from_f64(1.0, prec));
  bool neg = exp < 0; UJ e = neg ? (UJ)(-(exp + 1)) + 1u : (UJ)exp;
  UW wp = prec + 16u;
  BF *res = apl_bigf_from_f64(1.0, wp);
  BF *cur = bigf_make(base->mant ? apl_big_abs(base->mant) : NULL, base->exp2, base->neg, wp);
  while (e && res && cur) {
    if (e & 1u) { BF *nx = apl_bigf_mul(res, cur, wp); FREL(res); res = nx; }
    if ((e >>= 1) && res) { BF *sq = apl_bigf_mul(cur, cur, wp); FREL(cur); cur = sq; }
  }
  FREL(cur); P(!res, NULL);
  if (neg) { BF *one = apl_bigf_from_f64(1.0, prec), *inv = one ? apl_bigf_div(one, res, prec) : NULL; FREL(one); FREL(res); R inv; }
  BF *out = bigf_make(res->mant ? apl_big_abs(res->mant) : NULL, res->exp2, res->neg, prec);
  FREL(res); R out;
}

BF *apl_bigf_sqrt(const BF *a, UW prec) {
  P(F0(a), bigf_make(NULL, 0, 0, prec));
  P(a->neg, NULL);
  UW wp = prec + 16u;
  BF *x = bigf_make(apl_big_from_u64(1), (a->exp2 + (J)a->prec) / 2, 0, wp);
  BF *half = apl_bigf_from_f64(0.5, wp);
  DO(14, {
    if (!x) break;
    BF *q = apl_bigf_div(a, x, wp), *s = q ? apl_bigf_add(x, q, wp) : NULL;
    BF *nx = (s && half) ? apl_bigf_mul(s, half, wp) : NULL;
    FREL(q); FREL(s); FREL(x); x = nx;
  });
  FREL(half); P(!x, NULL);
  BF *out = bigf_make(x->mant ? apl_big_abs(x->mant) : NULL, x->exp2, 0, prec);
  FREL(x); R out;
}

/* Range-reduced exp(x): x = k*ln(2) + r (|r| <= 0.35 via Cody-Waite split),
 * Taylor series for exp(r), then shift exp2 += k. */
BF *apl_bigf_exp_f64(E x, UW prec) {
  P(!isfinite(x), NULL);
  J k = (J)llround(x * 1.44269504088896340736);
  E r = (x - (E)k * 0.693147180369123816490) - (E)k * 1.90821492927058770002e-10;
  UW wp = prec + 16u;
  BF *xr = apl_bigf_from_f64(r, wp), *sum = apl_bigf_from_f64(1.0, wp), *term = apl_bigf_from_f64(1.0, wp);
  for (int n = 1; n <= 48 && sum && term && xr; ++n) {
    BF *t1 = apl_bigf_mul(term, xr, wp), *dn = apl_bigf_from_f64((E)n, wp);
    BF *t2 = (t1 && dn) ? apl_bigf_div(t1, dn, wp) : NULL;
    BF *ns = t2 ? apl_bigf_add(sum, t2, wp) : NULL;
    FREL(t1); FREL(dn); FREL(term); FREL(sum); term = t2; sum = ns;
    if (term && term->mant && sum && sum->mant && (sum->exp2 - term->exp2) > (J)prec + 8) break;
  }
  FREL(xr); FREL(term); P(!sum, NULL);
  BF *out = bigf_make(sum->mant ? apl_big_abs(sum->mant) : NULL, sum->exp2 + k, sum->neg, prec);
  FREL(sum); R out;
}

V apl_bigf_print(FILE *out, const BF *bf) {
  if (F0(bf)) { fputc('0', out); R; }
  if (bf->neg) fputs("¯", out);
  const int SIG = 16;
  J top2 = bf->exp2 + (J)apl_big_bitlen(bf->mant) - 1;
  J exp10 = (J)floor((E)top2 * 0.30102999566398119521), sh10 = (J)(SIG - 1) - exp10;
  BG *ten = apl_big_from_u64(10), *num = apl_big_abs(bf->mant), *den = apl_big_from_u64(1);
  if (sh10 > 0)      { BG *p = apl_big_pow_u64(ten, (UJ)sh10), *nx = p ? apl_big_mul(num, p) : NULL; BREL(p); BREL(num); num = nx; }
  else if (sh10 < 0) { BG *p = apl_big_pow_u64(ten, (UJ)(-sh10)), *nx = p ? apl_big_mul(den, p) : NULL; BREL(p); BREL(den); den = nx; }
  if (bf->exp2 > 0 && num) { BG *nx = big_shl_bits(num, (UW)bf->exp2); BREL(num); num = nx; }
  else if (bf->exp2 < 0 && den) { BG *nx = big_shl_bits(den, (UW)(-bf->exp2)); BREL(den); den = nx; }
  BG *q = NULL, *rem = NULL;
  bool ok = num && den && big_divmod_mag(num, den, &q, &rem);
  if (ok && !B0(rem)) {
    BG *r2 = big_shl_bits(rem, 1);
    if (r2 && big_cmp_mag(r2, den) >= 0) {
      BG *one = apl_big_from_u64(1), *q1 = big_add_mag(q, one, 0);
      BREL(one); BREL(q); q = q1;
    }
    BREL(r2);
  }
  BREL(ten); BREL(num); BREL(den); BREL(rem);
  if (!ok || !q) { fputs("<BIGF>", out); R; }

  J dv = 0; char dbuf[64];
  if (apl_big_to_i64(q, &dv)) snprintf(dbuf, sizeof dbuf, "%lld", (long long)dv);
  else {
    /* Portable base-10^9 format into stack buffer (q has ~17 digits, <= 4 limbs). */
    UW tmp[8], ch[8]; UW clen = q->len < 8u ? q->len : 8u, nch = 0;
    memcpy(tmp, q->limbs, (size_t)clen * 4u);
    while (clen && nch < 8u) {
      UJ rem = 0;
      DO_REV(clen, { UJ v = (rem << 32) | tmp[i]; tmp[i] = (UW)(v / 1000000000u); rem = v % 1000000000u; });
      while (clen && !tmp[clen - 1]) clen--;
      ch[nch++] = (UW)rem;
    }
    size_t pos = 0;
    if (!nch) dbuf[pos++] = '0';
    else {
      pos += (size_t)snprintf(dbuf + pos, sizeof dbuf - pos, "%u", ch[nch - 1]);
      DO_REV(nch - 1, {
        if (pos + 10 < sizeof dbuf)
          pos += (size_t)snprintf(dbuf + pos, sizeof dbuf - pos, "%09u", ch[i]);
      });
    }
    dbuf[pos < sizeof dbuf ? pos : sizeof dbuf - 1] = 0;
  }
  BREL(q);
  size_t dl = strlen(dbuf);
  if (!dl) { fputc('0', out); R; }
  exp10 += (J)dl - SIG;
  while (dl > 1 && dbuf[dl - 1] == '0') dbuf[--dl] = 0;
  fputc(dbuf[0], out);
  if (dl > 1) { fputc('.', out); fputs(dbuf + 1, out); }
  if (exp10) fprintf(out, exp10 < 0 ? "e¯%lld" : "e%lld", (long long)(exp10 < 0 ? -exp10 : exp10));
}
