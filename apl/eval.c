/* Dyalog-faithful scalar reference evaluator for AIRPL.
 *
 * Serves two roles:
 *  1. Ground-truth differential oracle verifying every AIR-compiled fused kernel.
 *  2. Zero-latency execution engine for tiny arrays (< jit_min_elems) and
 *     complex/rare operators (e.g. non-associative right-fold scans, general
 *     rank/inner-product fallbacks, overflow replay). */
#include "apl.h"
#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static AplStatus apply_monad(AplCtx *ctx, const AplAst *ast, AplExprId fn_id,
                             const AplArray *y, AplArray *out);
static AplStatus apply_dyad(AplCtx *ctx, const AplAst *ast, AplExprId fn_id,
                            const AplArray *x, const AplArray *y, AplArray *out);

static bool is_scalar_prim(uint8_t prim) {
  return prim >= APL_P_ADD && prim <= APL_P_NOT;
}

static bool is_cmp_prim(uint8_t prim) {
  return prim >= APL_P_LT && prim <= APL_P_NE;
}

static bool is_logic_prim(uint8_t prim) {
  return prim == APL_P_AND || prim == APL_P_OR || prim == APL_P_NOT;
}

static AplStatus check_finite(AplCtx *ctx, double v, const char *opname) {
  if (!isfinite(v))
    return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: non-finite result in %s", opname);
  return APL_OK;
}

static AplStatus scalar_monad_f64(AplCtx *ctx, uint8_t prim, double y, double *out) {
  double r = 0.0;
  switch (prim) {
  case APL_P_ADD: r = y; break;
  case APL_P_SUB: r = -y; break;
  case APL_P_MUL: r = (y > 0.0) ? 1.0 : (y < 0.0 ? -1.0 : 0.0); break;
  case APL_P_DIV:
    CHECK(y != 0.0, APL_ERR_DOMAIN, "DOMAIN ERROR: divide by zero");
    r = 1.0 / y;
    break;
  case APL_P_POW: r = exp(y); break;
  case APL_P_LOG:
    CHECK(y > 0.0, APL_ERR_DOMAIN, "DOMAIN ERROR: log of non-positive");
    r = log(y);
    break;
  case APL_P_MIN: r = apl_ct_floor(y, ctx->ct); break;
  case APL_P_MAX: r = apl_ct_ceil(y, ctx->ct); break;
  case APL_P_MOD: r = fabs(y); break;
  default: return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: unsupported monadic scalar op");
  }
  TRY(check_finite(ctx, r, "monadic op"));
  *out = r;
  return APL_OK;
}

static AplStatus scalar_dyad_f64(AplCtx *ctx, uint8_t prim, double x, double y,
                                 double *out) {
  double r = 0.0;
  switch (prim) {
  case APL_P_ADD: r = x + y; break;
  case APL_P_SUB: r = x - y; break;
  case APL_P_MUL: r = x * y; break;
  case APL_P_DIV:
    if (y == 0.0) {
      if (x == 0.0) { *out = 1.0; return APL_OK; } /* Dyalog: 0 ÷ 0 = 1 */
      return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: divide by zero");
    }
    r = x / y;
    break;
  case APL_P_POW: r = pow(x, y); break;
  case APL_P_LOG:
    CHECK(x > 0.0 && x != 1.0 && y > 0.0, APL_ERR_DOMAIN, "DOMAIN ERROR: invalid log base/arg");
    r = log(y) / log(x);
    break;
  case APL_P_MIN: r = x < y ? x : y; break;
  case APL_P_MAX: r = x > y ? x : y; break;
  case APL_P_MOD:
    if (x == 0.0) { *out = y; return APL_OK; } /* Dyalog: 0 | y = y */
    r = y - x * apl_ct_floor(y / x, ctx->ct);
    break;
  default: return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: unsupported dyadic scalar op");
  }
  TRY(check_finite(ctx, r, "dyadic op"));
  *out = r;
  return APL_OK;
}

static bool scalar_cmp_f64(uint8_t prim, double x, double y, double ct) {
  switch (prim) {
  case APL_P_LT: return apl_ct_lt(x, y, ct);
  case APL_P_LE: return apl_ct_le(x, y, ct);
  case APL_P_EQ: return apl_ct_eq(x, y, ct);
  case APL_P_GE: return apl_ct_ge(x, y, ct);
  case APL_P_GT: return apl_ct_gt(x, y, ct);
  case APL_P_NE: return !apl_ct_eq(x, y, ct);
  default: return false;
  }
}

static bool scalar_cmp_i64(uint8_t prim, int64_t x, int64_t y) {
  switch (prim) {
  case APL_P_LT: return x < y;
  case APL_P_LE: return x <= y;
  case APL_P_EQ: return x == y;
  case APL_P_GE: return x >= y;
  case APL_P_GT: return x > y;
  case APL_P_NE: return x != y;
  default: return false;
  }
}

static bool checked_i64_dyad(uint8_t prim, int64_t x, int64_t y, int64_t *out) {
  switch (prim) {
  case APL_P_ADD: return !__builtin_add_overflow(x, y, out);
  case APL_P_SUB: return !__builtin_sub_overflow(x, y, out);
  case APL_P_MUL: return !__builtin_mul_overflow(x, y, out);
  case APL_P_MIN: *out = x < y ? x : y; return true;
  case APL_P_MAX: *out = x > y ? x : y; return true;
  case APL_P_MOD:
    if (x == 0) { *out = y; return true; }
    if (x == -1 && y == INT64_MIN) { *out = 0; return true; }
    {
      int64_t rem = y % x;
      if (rem != 0 && ((rem < 0) != (x < 0))) rem += x;
      *out = rem;
      return true;
    }
  default: return false;
  }
}

static AplStatus pack_elements_to_array(AplCtx *ctx, uint8_t rank,
                                        const uint64_t *ext,
                                        const AplArray *items, uint64_t count,
                                        AplArray *out);
static AplStatus eval_scalar_monad(AplCtx *ctx, uint8_t prim, const AplArray *y,
                                   AplArray *out);
static AplStatus eval_scalar_dyad(AplCtx *ctx, uint8_t prim, const AplArray *x,
                                  const AplArray *y, AplArray *out);

static AplStatus eval_c128_monad(AplCtx *ctx, uint8_t prim, const AplArray *y,
                                 AplArray *out) {
  if (prim == APL_P_MOD) {
    /* Monadic `| z` returns real F64 magnitude `hypot(re, im)` per Dyalog. */
    TRY(apl_alloc(ctx, APL_F64, y->rank, y->extent, out));
    double *dst = out->owner ? (double *)out->owner->data : NULL;
    DO(y->count, {
      double m = c128_abs(apl_read_c128_at(y, APL_OFF(y, i)));
      if (!isfinite(m)) { apl_release(out); return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: non-finite |z|"); }
      dst[i] = m;
    });
    return APL_OK;
  }
  TRY(apl_alloc(ctx, APL_C128, y->rank, y->extent, out));
  AplC128 *dst = out->owner ? (AplC128 *)out->owner->data : NULL;
  DO(y->count, {
    AplC128 z = apl_read_c128_at(y, APL_OFF(y, i));
    AplC128 r = z;
    switch (prim) {
    case APL_P_ADD: r = c128_conj(z); break; /* Dyalog: monadic `+` is conjugate! */
    case APL_P_SUB: r = c128_make(-z.re, -z.im); break;
    case APL_P_MUL: {
      double m = c128_abs(z);
      r = (m == 0.0) ? c128_make(0.0, 0.0) : c128_make(z.re / m, z.im / m);
      break;
    }
    case APL_P_DIV:
      if (z.re == 0.0 && z.im == 0.0) { apl_release(out); return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: divide by zero"); }
      r = c128_div(c128_make(1.0, 0.0), z);
      break;
    case APL_P_POW: r = c128_exp(z); break;
    case APL_P_LOG:
      if (z.re == 0.0 && z.im == 0.0) { apl_release(out); return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: log of zero"); }
      r = c128_log(z);
      break;
    default:
      apl_release(out);
      return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: unsupported complex monadic op");
    }
    if (!c128_is_finite(r)) { apl_release(out); return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: non-finite complex op"); }
    dst[i] = r;
  });
  return APL_OK;
}

static AplStatus eval_big_monad(AplCtx *ctx, uint8_t prim, const AplArray *y,
                                AplArray *out) {
  if (prim == APL_P_MUL) {
    TRY(apl_alloc(ctx, APL_I64, y->rank, y->extent, out));
    int64_t *dst = out->owner ? (int64_t *)out->owner->data : NULL;
    DO(y->count, {
      AplBig *b = apl_read_big_at(y, APL_OFF(y, i));
      dst[i] = (b->len == 0) ? 0 : (b->neg ? -1 : 1);
      apl_big_release(b);
    });
    apl_update_i64_range(out);
    return APL_OK;
  }
  TRY(apl_alloc(ctx, APL_BIG, y->rank, y->extent, out));
  AplBig **dst = out->owner ? (AplBig **)out->owner->data : NULL;
  DO(y->count, {
    AplBig *b = apl_read_big_at(y, APL_OFF(y, i));
    AplBig *r = NULL;
    if (prim == APL_P_SUB) r = apl_big_neg(b);
    else if (prim == APL_P_MOD) r = apl_big_abs(b);
    else r = apl_big_retain(b); /* +, ⌊, ⌈ are identity on integers */
    apl_big_release(b);
    if (!r) { apl_release(out); return apl_set_err(ctx, APL_ERR_OOM, "WS FULL"); }
    dst[i] = r;
  });
  return APL_OK;
}

static AplStatus eval_scalar_monad(AplCtx *ctx, uint8_t prim, const AplArray *y,
                                   AplArray *out) {
  /* Dyalog scalar pervasion into nested/boxed arrays. */
  if (y->elem == APL_BOX) {
    AplArray *items = (AplArray *)calloc((size_t)(y->count ? y->count : 1), sizeof(AplArray));
    CHECK(items != NULL, APL_ERR_OOM, "WS FULL");
    DO(y->count, {
      const AplArray *inner = (const AplArray *)(y->owner->data + APL_OFF(y, i));
      AplStatus st = eval_scalar_monad(ctx, prim, inner, &items[i]);
      if (st != APL_OK) { DOK(k, i, apl_release(&items[k])); free(items); return st; }
    });
    AplStatus st = pack_elements_to_array(ctx, y->rank, y->extent, items, y->count, out);
    DO(y->count, apl_release(&items[i]));
    free(items);
    return st;
  }
  CHECK(y->elem != APL_CHAR, APL_ERR_DOMAIN, "DOMAIN ERROR: scalar numeric op on character array");
  if (prim == APL_P_NOT) {
    TRY(apl_alloc(ctx, APL_BOOL, y->rank, y->extent, out));
    DO(y->count, {
      double v = apl_read_f64_at(y, APL_OFF(y, i));
      if (v != 0.0 && v != 1.0) {
        apl_release(out);
        return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: '~' requires boolean 0/1");
      }
      out->owner->data[i] = (v == 0.0) ? 1u : 0u;
    });
    apl_update_i64_range(out);
    return APL_OK;
  }
  if (y->elem == APL_C128)
    return eval_c128_monad(ctx, prim, y, out);
  if (y->elem == APL_BIG &&
      (prim == APL_P_ADD || prim == APL_P_SUB || prim == APL_P_MUL ||
       prim == APL_P_MIN || prim == APL_P_MAX || prim == APL_P_MOD))
    return eval_big_monad(ctx, prim, y, out);

  bool stay_i64 = (y->elem == APL_BOOL || y->elem == APL_I64) &&
                  (prim == APL_P_ADD || prim == APL_P_SUB || prim == APL_P_MUL ||
                   prim == APL_P_MIN || prim == APL_P_MAX || prim == APL_P_MOD);
  if (stay_i64) {
    TRY(apl_alloc(ctx, APL_I64, y->rank, y->extent, out));
    bool overflowed = false;
    int64_t *dst = out->owner ? (int64_t *)out->owner->data : NULL;
    DO(y->count, {
      int64_t v = apl_read_i64_at(y, APL_OFF(y, i));
      int64_t r = v;
      if (prim == APL_P_SUB) {
        if (v == INT64_MIN) { overflowed = true; break; }
        r = -v;
      } else if (prim == APL_P_MUL) {
        r = (v > 0) ? 1 : (v < 0 ? -1 : 0);
      } else if (prim == APL_P_MOD) {
        if (v == INT64_MIN) { overflowed = true; break; }
        r = v < 0 ? -v : v;
      }
      dst[i] = r;
    });
    if (!overflowed) {
      apl_update_i64_range(out);
      return APL_OK;
    }
    apl_release(out);
    if (ctx->auto_bignum) return eval_big_monad(ctx, prim, y, out);
    CHECK(ctx->dyalog_promote, APL_ERR_OVERFLOW, "DOMAIN ERROR: integer overflow");
  }
  /* Dyalog: natural log of negative real promotes seamlessly to complex C128. */
  if (prim == APL_P_LOG) {
    bool any_neg = false;
    DO(y->count, {
      double v = apl_read_f64_at(y, APL_OFF(y, i));
      if (v < 0.0) { any_neg = true; break; }
    });
    if (any_neg) return eval_c128_monad(ctx, prim, y, out);
  }
  TRY(apl_alloc(ctx, APL_F64, y->rank, y->extent, out));
  double *dst = out->owner ? (double *)out->owner->data : NULL;
  DO(y->count, {
    double v = apl_read_f64_at(y, APL_OFF(y, i));
    AplStatus st = scalar_monad_f64(ctx, prim, v, &dst[i]);
    if (st != APL_OK) { apl_release(out); return st; }
  });
  return APL_OK;
}

/* Dyalog dense scalar conformity: equal shapes, or either operand is a
 * singleton (count == 1, including rank 0). If both are singletons, result
 * keeps the higher-rank shape (with all extents 1). */
static AplStatus check_scalar_conform(AplCtx *ctx, const AplArray *x,
                                      const AplArray *y, uint8_t *out_rank,
                                      uint64_t *out_ext, bool *x_sing,
                                      bool *y_sing) {
  *x_sing = (x->count == 1);
  *y_sing = (y->count == 1);
  if (apl_is_same_shape(x, y)) {
    *out_rank = x->rank;
    for (uint8_t d = 0; d < x->rank; ++d) out_ext[d] = x->extent[d];
    *x_sing = false; *y_sing = false;
    return APL_OK;
  }
  if (*x_sing && *y_sing) {
    const AplArray *hi = x->rank >= y->rank ? x : y;
    *out_rank = hi->rank;
    for (uint8_t d = 0; d < hi->rank; ++d) out_ext[d] = hi->extent[d];
    return APL_OK;
  }
  if (*x_sing) {
    *out_rank = y->rank;
    for (uint8_t d = 0; d < y->rank; ++d) out_ext[d] = y->extent[d];
    return APL_OK;
  }
  if (*y_sing) {
    *out_rank = x->rank;
    for (uint8_t d = 0; d < x->rank; ++d) out_ext[d] = x->extent[d];
    return APL_OK;
  }
  if (x->rank != y->rank)
    return apl_set_err(ctx, APL_ERR_RANK, "RANK ERROR: rank %u vs %u", x->rank, y->rank);
  return apl_set_err(ctx, APL_ERR_LENGTH, "LENGTH ERROR: shape mismatch");
}

static AplStatus eval_c128_dyad(AplCtx *ctx, uint8_t prim, uint8_t rank,
                                const uint64_t *ext, const AplArray *x, bool xs,
                                const AplArray *y, bool ys, AplArray *out) {
  TRY(apl_alloc(ctx, APL_C128, rank, ext, out));
  AplC128 *dst = out->owner ? (AplC128 *)out->owner->data : NULL;
  DO(out->count, {
    AplC128 a = apl_read_c128_at(x, xs ? x->origin : APL_OFF(x, i));
    AplC128 b = apl_read_c128_at(y, ys ? y->origin : APL_OFF(y, i));
    AplC128 r = c128_make(0.0, 0.0);
    switch (prim) {
    case APL_P_ADD: r = c128_add(a, b); break;
    case APL_P_SUB: r = c128_sub(a, b); break;
    case APL_P_MUL: r = c128_mul(a, b); break;
    case APL_P_DIV:
      if (b.re == 0.0 && b.im == 0.0) {
        if (a.re == 0.0 && a.im == 0.0) { r = c128_make(1.0, 0.0); break; }
        apl_release(out);
        return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: complex divide by zero");
      }
      r = c128_div(a, b);
      break;
    case APL_P_POW: r = c128_pow(a, b); break;
    case APL_P_LOG:
      if ((a.re == 0.0 && a.im == 0.0) || (b.re == 0.0 && b.im == 0.0) ||
          (a.re == 1.0 && a.im == 0.0)) {
        apl_release(out);
        return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: invalid complex log");
      }
      r = c128_div(c128_log(b), c128_log(a));
      break;
    default:
      apl_release(out);
      return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: unsupported complex dyadic op");
    }
    if (!c128_is_finite(r)) { apl_release(out); return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: non-finite complex result"); }
    dst[i] = r;
  });
  return APL_OK;
}

static AplStatus eval_big_dyad(AplCtx *ctx, uint8_t prim, uint8_t rank,
                               const uint64_t *ext, const AplArray *x, bool xs,
                               const AplArray *y, bool ys, AplArray *out) {
  TRY(apl_alloc(ctx, APL_BIG, rank, ext, out));
  AplBig **dst = out->owner ? (AplBig **)out->owner->data : NULL;
  DO(out->count, {
    AplBig *a = apl_read_big_at(x, xs ? x->origin : APL_OFF(x, i));
    AplBig *b = apl_read_big_at(y, ys ? y->origin : APL_OFF(y, i));
    AplBig *r = NULL;
    switch (prim) {
    case APL_P_ADD: r = apl_big_add(a, b); break;
    case APL_P_SUB: r = apl_big_sub(a, b); break;
    case APL_P_MUL: r = apl_big_mul(a, b); break;
    case APL_P_MIN: r = apl_big_cmp(a, b) <= 0 ? apl_big_retain(a) : apl_big_retain(b); break;
    case APL_P_MAX: r = apl_big_cmp(a, b) >= 0 ? apl_big_retain(a) : apl_big_retain(b); break;
    case APL_P_MOD: r = apl_big_mod_euclid(a, b); break;
    case APL_P_POW: {
      int64_t ev = 0;
      if (!apl_big_to_i64(b, &ev) || ev < 0) {
        apl_big_release(a); apl_big_release(b); apl_release(out);
        return apl_set_err(ctx, APL_ERR_LIMIT, "LIMIT ERROR: bignum exponent out of range");
      }
      r = apl_big_pow_u64(a, (uint64_t)ev);
      break;
    }
    default: break;
    }
    apl_big_release(a);
    apl_big_release(b);
    if (!r) { apl_release(out); return apl_set_err(ctx, APL_ERR_LIMIT, "LIMIT ERROR: bignum overflow/OOM"); }
    dst[i] = r;
  });
  return APL_OK;
}

static AplStatus read_scalar_elem(AplCtx *ctx, const AplArray *a, int64_t off,
                                  AplArray *out);

static AplStatus eval_scalar_dyad(AplCtx *ctx, uint8_t prim, const AplArray *x,
                                  const AplArray *y, AplArray *out) {
  uint8_t rank = 0;
  uint64_t ext[APL_MAX_RANK];
  bool xs = false, ys = false;
  TRY(check_scalar_conform(ctx, x, y, &rank, ext, &xs, &ys));

  /* Dyalog scalar pervasion into nested/boxed arrays. */
  if (x->elem == APL_BOX || y->elem == APL_BOX) {
    uint64_t n = 1;
    DO(rank, n *= ext[i]);
    AplArray *items = (AplArray *)calloc((size_t)(n ? n : 1), sizeof(AplArray));
    CHECK(items != NULL, APL_ERR_OOM, "WS FULL");
    DO(n, {
      AplArray ex, ey;
      AplStatus st = read_scalar_elem(ctx, x, xs ? x->origin : APL_OFF(x, i), &ex);
      if (st == APL_OK) st = read_scalar_elem(ctx, y, ys ? y->origin : APL_OFF(y, i), &ey);
      if (st == APL_OK) st = eval_scalar_dyad(ctx, prim, &ex, &ey, &items[i]);
      apl_release(&ex); apl_release(&ey);
      if (st != APL_OK) { DOK(k, i, apl_release(&items[k])); free(items); return st; }
    });
    AplStatus st = pack_elements_to_array(ctx, rank, ext, items, n, out);
    DO(n, apl_release(&items[i]));
    free(items);
    return st;
  }

  if (is_cmp_prim(prim)) {
    bool is_eq = (prim == APL_P_EQ || prim == APL_P_NE);
    if (x->elem == APL_CHAR || y->elem == APL_CHAR) {
      CHECK(is_eq, APL_ERR_DOMAIN, "DOMAIN ERROR: ordered comparison on character array");
      TRY(apl_alloc(ctx, APL_BOOL, rank, ext, out));
      DO(out->count, {
        bool eq = false;
        if (x->elem == APL_CHAR && y->elem == APL_CHAR) {
          uint32_t cx = 0, cy = 0;
          memcpy(&cx, x->owner->data + (xs ? x->origin : APL_OFF(x, i)), 4);
          memcpy(&cy, y->owner->data + (ys ? y->origin : APL_OFF(y, i)), 4);
          eq = (cx == cy);
        }
        out->owner->data[i] = (prim == APL_P_EQ ? eq : !eq) ? 1u : 0u;
      });
      apl_update_i64_range(out);
      return APL_OK;
    }
    if (x->elem == APL_C128 || y->elem == APL_C128) {
      CHECK(is_eq, APL_ERR_DOMAIN, "DOMAIN ERROR: ordered comparison on complex number");
      TRY(apl_alloc(ctx, APL_BOOL, rank, ext, out));
      DO(out->count, {
        AplC128 cx = apl_read_c128_at(x, xs ? x->origin : APL_OFF(x, i));
        AplC128 cy = apl_read_c128_at(y, ys ? y->origin : APL_OFF(y, i));
        bool eq = c128_ct_eq(cx, cy, ctx->ct);
        out->owner->data[i] = (prim == APL_P_EQ ? eq : !eq) ? 1u : 0u;
      });
      apl_update_i64_range(out);
      return APL_OK;
    }
    TRY(apl_alloc(ctx, APL_BOOL, rank, ext, out));
    if ((x->elem == APL_BIG || y->elem == APL_BIG) &&
        x->elem != APL_F64 && y->elem != APL_F64) {
      DO(out->count, {
        AplBig *bx = apl_read_big_at(x, xs ? x->origin : APL_OFF(x, i));
        AplBig *by = apl_read_big_at(y, ys ? y->origin : APL_OFF(y, i));
        int c = apl_big_cmp(bx, by);
        apl_big_release(bx); apl_big_release(by);
        bool b = (prim == APL_P_LT) ? (c < 0) : (prim == APL_P_LE) ? (c <= 0)
               : (prim == APL_P_EQ) ? (c == 0) : (prim == APL_P_GE) ? (c >= 0)
               : (prim == APL_P_GT) ? (c > 0) : (c != 0);
        out->owner->data[i] = b ? 1u : 0u;
      });
    } else {
      bool use_f64 = (x->elem == APL_F64 || y->elem == APL_F64);
      DO(out->count, {
        int64_t ox = xs ? x->origin : APL_OFF(x, i);
        int64_t oy = ys ? y->origin : APL_OFF(y, i);
        bool b = use_f64 ? scalar_cmp_f64(prim, apl_read_f64_at(x, ox), apl_read_f64_at(y, oy), ctx->ct)
                         : scalar_cmp_i64(prim, apl_read_i64_at(x, ox), apl_read_i64_at(y, oy));
        out->owner->data[i] = b ? 1u : 0u;
      });
    }
    apl_update_i64_range(out);
    return APL_OK;
  }

  CHECK(x->elem != APL_CHAR && y->elem != APL_CHAR, APL_ERR_DOMAIN,
        "DOMAIN ERROR: numeric operation on character array");

  if (is_logic_prim(prim)) {
    TRY(apl_alloc(ctx, APL_BOOL, rank, ext, out));
    DO(out->count, {
      double vx = apl_read_f64_at(x, xs ? x->origin : APL_OFF(x, i));
      double vy = apl_read_f64_at(y, ys ? y->origin : APL_OFF(y, i));
      if ((vx != 0.0 && vx != 1.0) || (vy != 0.0 && vy != 1.0)) {
        apl_release(out);
        return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: logical op requires boolean 0/1");
      }
      uint8_t bx = vx != 0.0, by = vy != 0.0;
      out->owner->data[i] = (prim == APL_P_AND) ? (bx & by) : (bx | by);
    });
    apl_update_i64_range(out);
    return APL_OK;
  }

  if (x->elem == APL_C128 || y->elem == APL_C128)
    return eval_c128_dyad(ctx, prim, rank, ext, x, xs, y, ys, out);

  /* Exact arbitrary-precision integer arithmetic when either arg is APL_BIG
   * (and neither is F64) or when integer `x ⋆ y` has a large non-negative exp. */
  bool both_int = (x->elem == APL_BOOL || x->elem == APL_I64 || x->elem == APL_BIG) &&
                  (y->elem == APL_BOOL || y->elem == APL_I64 || y->elem == APL_BIG);
  if (both_int && (x->elem == APL_BIG || y->elem == APL_BIG) &&
      (prim == APL_P_ADD || prim == APL_P_SUB || prim == APL_P_MUL ||
       prim == APL_P_MIN || prim == APL_P_MAX || prim == APL_P_MOD ||
       prim == APL_P_POW)) {
    bool ok_pow = true;
    if (prim == APL_P_POW) {
      DO(out->count ? out->count : 1, {
        if (i >= (ys ? 1 : y->count)) break;
        AplBig *by = apl_read_big_at(y, ys ? y->origin : APL_OFF(y, i));
        if (by->neg) ok_pow = false;
        apl_big_release(by);
        if (!ok_pow) break;
      });
    }
    if (ok_pow) return eval_big_dyad(ctx, prim, rank, ext, x, xs, y, ys, out);
  }

  /* Integer power `I64 ⋆ non-negative I64` promotes to exact APL_BIG on overflow! */
  if (ctx->auto_bignum && prim == APL_P_POW &&
      (x->elem == APL_BOOL || x->elem == APL_I64) &&
      (y->elem == APL_BOOL || y->elem == APL_I64)) {
    bool all_nonneg_int = true, needs_big = false;
    uint64_t total = 1;
    DO(rank, total *= ext[i]);
    DO(total, {
      int64_t vx = apl_read_i64_at(x, xs ? x->origin : APL_OFF(x, i));
      int64_t vy = apl_read_i64_at(y, ys ? y->origin : APL_OFF(y, i));
      if (vy < 0) { all_nonneg_int = false; break; }
      if (vy > 62 && vx != 0 && vx != 1 && vx != -1) needs_big = true;
      else if (vy >= 2 && vx != 0 && vx != 1 && vx != -1) {
        double est = (double)vy * log2(fabs((double)vx));
        if (est >= 62.0) needs_big = true;
      }
    });
    if (all_nonneg_int && needs_big)
      return eval_big_dyad(ctx, prim, rank, ext, x, xs, y, ys, out);
  }

  bool try_i64 = (x->elem == APL_BOOL || x->elem == APL_I64) &&
                 (y->elem == APL_BOOL || y->elem == APL_I64) &&
                 (prim == APL_P_ADD || prim == APL_P_SUB || prim == APL_P_MUL ||
                  prim == APL_P_MIN || prim == APL_P_MAX || prim == APL_P_MOD);
  if (try_i64) {
    TRY(apl_alloc(ctx, APL_I64, rank, ext, out));
    bool overflowed = false;
    int64_t *dst = out->owner ? (int64_t *)out->owner->data : NULL;
    DO(out->count, {
      int64_t vx = apl_read_i64_at(x, xs ? x->origin : APL_OFF(x, i));
      int64_t vy = apl_read_i64_at(y, ys ? y->origin : APL_OFF(y, i));
      if (!checked_i64_dyad(prim, vx, vy, &dst[i])) {
        overflowed = true;
        break;
      }
    });
    if (!overflowed) {
      apl_update_i64_range(out);
      return APL_OK;
    }
    apl_release(out);
    if (ctx->auto_bignum)
      return eval_big_dyad(ctx, prim, rank, ext, x, xs, y, ys, out);
    CHECK(ctx->dyalog_promote, APL_ERR_OVERFLOW, "DOMAIN ERROR: integer overflow");
  }

  /* Dyalog: `negative ⋆ non-integer` (e.g. `¯1 ⋆ 0.5`) promotes to complex C128! */
  if (prim == APL_P_POW) {
    bool needs_c128 = false;
    uint64_t total = 1;
    DO(rank, total *= ext[i]);
    DO(total, {
      double vx = apl_read_f64_at(x, xs ? x->origin : APL_OFF(x, i));
      double vy = apl_read_f64_at(y, ys ? y->origin : APL_OFF(y, i));
      if (vx < 0.0 && floor(vy) != vy) { needs_c128 = true; break; }
    });
    if (needs_c128) return eval_c128_dyad(ctx, prim, rank, ext, x, xs, y, ys, out);
  }

  TRY(apl_alloc(ctx, APL_F64, rank, ext, out));
  double *dst = out->owner ? (double *)out->owner->data : NULL;
  DO(out->count, {
    double vx = apl_read_f64_at(x, xs ? x->origin : APL_OFF(x, i));
    double vy = apl_read_f64_at(y, ys ? y->origin : APL_OFF(y, i));
    AplStatus st = scalar_dyad_f64(ctx, prim, vx, vy, &dst[i]);
    if (st != APL_OK) { apl_release(out); return st; }
  });
  return APL_OK;
}

/* ---- Dyalog reduce (`f/`, `f⌿`) and scan (`f\`, `f⍀`) ---- */

static AplStatus reduce_identity(AplCtx *ctx, uint8_t prim, uint8_t elem,
                                 AplArray *out) {
  switch (prim) {
  case APL_P_ADD: case APL_P_SUB:
    return elem == APL_F64 ? apl_scalar_f64(ctx, 0.0, out) : apl_scalar_i64(ctx, 0, out);
  case APL_P_MUL:
    return elem == APL_F64 ? apl_scalar_f64(ctx, 1.0, out) : apl_scalar_i64(ctx, 1, out);
  case APL_P_DIV:
    return apl_scalar_f64(ctx, 1.0, out);
  case APL_P_AND:
    return apl_scalar_bool(ctx, 1, out);
  case APL_P_OR:
    return apl_scalar_bool(ctx, 0, out);
  case APL_P_MIN:
    return apl_scalar_f64(ctx, DBL_MAX, out);
  case APL_P_MAX:
    return apl_scalar_f64(ctx, -DBL_MAX, out);
  default:
    return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: no identity element for empty reduce");
  }
}

static AplStatus read_scalar_elem(AplCtx *ctx, const AplArray *a, int64_t off,
                                  AplArray *out) {
  if (a->elem == APL_BOX) {
    const AplArray *inner = (const AplArray *)(a->owner->data + off);
    *out = *inner;
    apl_retain(out);
    return APL_OK;
  }
  if (a->elem == APL_CHAR) {
    uint32_t cp = 0; memcpy(&cp, a->owner->data + off, 4);
    return apl_scalar_char(ctx, cp, out);
  }
  if (a->elem == APL_C128) return apl_scalar_c128(ctx, apl_read_c128_at(a, off), out);
  if (a->elem == APL_BIG) {
    AplBig *b = apl_read_big_at(a, off);
    AplStatus st = apl_scalar_big(ctx, b, out);
    apl_big_release(b);
    return st;
  }
  if (a->elem == APL_F64) return apl_scalar_f64(ctx, apl_read_f64_at(a, off), out);
  if (a->elem == APL_BOOL) return apl_scalar_bool(ctx, (uint8_t)apl_read_i64_at(a, off), out);
  return apl_scalar_i64(ctx, apl_read_i64_at(a, off), out);
}

/* Pack `count` evaluated element arrays into a flat dense array when every item
 * is a compatible simple scalar, or into a nested APL_BOX array when items are
 * arrays/ragged/mixed char+num — matching Dyalog's strand, ¨, /, \, and ∘. rules. */
static AplStatus pack_elements_to_array(AplCtx *ctx, uint8_t rank,
                                        const uint64_t *ext,
                                        const AplArray *items, uint64_t count,
                                        AplArray *out) {
  if (count == 0) return apl_alloc(ctx, APL_I64, rank, ext, out);
  bool all_simple_scalar = true, any_char = false, any_num = false;
  bool any_c128 = false, any_f64 = false, any_big = false, any_i64 = false;
  DO(count, {
    const AplArray *it = &items[i];
    if (it->rank != 0 || it->elem == APL_BOX) { all_simple_scalar = false; break; }
    if (it->elem == APL_CHAR) any_char = true;
    else {
      any_num = true;
      if (it->elem == APL_C128) any_c128 = true;
      else if (it->elem == APL_F64) any_f64 = true;
      else if (it->elem == APL_BIG) any_big = true;
      else if (it->elem == APL_I64) any_i64 = true;
    }
  });
  if (all_simple_scalar && !(any_char && any_num)) {
    uint8_t elem = any_char ? APL_CHAR
                 : any_c128 ? APL_C128
                 : any_f64  ? APL_F64
                 : any_big  ? APL_BIG
                 : any_i64  ? APL_I64 : APL_BOOL;
    TRY(apl_alloc(ctx, elem, rank, ext, out));
    DO(count, {
      const AplArray *it = &items[i];
      if (elem == APL_CHAR) {
        uint32_t cp = 0; memcpy(&cp, it->owner->data + it->origin, 4);
        ((uint32_t *)out->owner->data)[i] = cp;
      } else if (elem == APL_C128) {
        ((AplC128 *)out->owner->data)[i] = apl_read_c128_at(it, it->origin);
      } else if (elem == APL_F64) {
        ((double *)out->owner->data)[i] = apl_read_f64_at(it, it->origin);
      } else if (elem == APL_BIG) {
        ((AplBig **)out->owner->data)[i] = apl_read_big_at(it, it->origin);
      } else if (elem == APL_I64) {
        ((int64_t *)out->owner->data)[i] = apl_read_i64_at(it, it->origin);
      } else {
        out->owner->data[i] = (uint8_t)apl_read_i64_at(it, it->origin);
      }
    });
    apl_update_i64_range(out);
    return APL_OK;
  }
  TRY(apl_alloc(ctx, APL_BOX, rank, ext, out));
  AplArray *dst = (AplArray *)out->owner->data;
  DO(count, {
    dst[i] = items[i];
    apl_retain(&dst[i]);
  });
  return APL_OK;
}

/* General Dyalog `f¨` (each): supports simple and nested/ragged arrays. */
static AplStatus eval_each_monad(AplCtx *ctx, const AplAst *ast, AplExprId fn_id,
                                 const AplArray *y, AplArray *out) {
  if (y->count == 0) return apl_alloc(ctx, y->elem, y->rank, y->extent, out);
  AplArray *items = (AplArray *)calloc((size_t)y->count, sizeof(AplArray));
  CHECK(items != NULL, APL_ERR_OOM, "WS FULL");
  DO(y->count, {
    AplArray elem_y;
    AplStatus st = read_scalar_elem(ctx, y, APL_OFF(y, i), &elem_y);
    if (st == APL_OK) st = apply_monad(ctx, ast, fn_id, &elem_y, &items[i]);
    apl_release(&elem_y);
    if (st != APL_OK) { DOK(k, i, apl_release(&items[k])); free(items); return st; }
  });
  AplStatus st = pack_elements_to_array(ctx, y->rank, y->extent, items, y->count, out);
  DO(y->count, apl_release(&items[i]));
  free(items);
  return st;
}

static AplStatus eval_each_dyad(AplCtx *ctx, const AplAst *ast, AplExprId fn_id,
                                const AplArray *x, const AplArray *y,
                                AplArray *out) {
  uint8_t rank = 0;
  uint64_t ext[APL_MAX_RANK];
  bool xs = false, ys = false;
  TRY(check_scalar_conform(ctx, x, y, &rank, ext, &xs, &ys));
  uint64_t count = 1;
  DO(rank, count *= ext[i]);
  if (count == 0) return apl_alloc(ctx, APL_I64, rank, ext, out);
  AplArray *items = (AplArray *)calloc((size_t)count, sizeof(AplArray));
  CHECK(items != NULL, APL_ERR_OOM, "WS FULL");
  DO(count, {
    AplArray ex, ey;
    AplStatus st = read_scalar_elem(ctx, x, xs ? x->origin : APL_OFF(x, i), &ex);
    if (st == APL_OK) st = read_scalar_elem(ctx, y, ys ? y->origin : APL_OFF(y, i), &ey);
    if (st == APL_OK) st = apply_dyad(ctx, ast, fn_id, &ex, &ey, &items[i]);
    apl_release(&ex); apl_release(&ey);
    if (st != APL_OK) { DOK(k, i, apl_release(&items[k])); free(items); return st; }
  });
  AplStatus st = pack_elements_to_array(ctx, rank, ext, items, count, out);
  DO(count, apl_release(&items[i]));
  free(items);
  return st;
}

static AplStatus eval_reduce(AplCtx *ctx, const AplAst *ast, AplExprId fn_id,
                             const AplArray *y, int axis, AplArray *out) {
  if (y->rank == 0) return apl_clone_contiguous(ctx, y, out);
  int ax = axis < 0 ? (int)y->rank - 1 : axis;
  uint64_t rlen = y->extent[ax];
  uint8_t orank = y->rank - 1;
  uint64_t oext[APL_MAX_RANK];
  for (int d = 0, w = 0; d < (int)y->rank; ++d)
    if (d != ax) oext[w++] = y->extent[d];

  uint8_t prim = (ast->nodes[fn_id].kind == APL_N_PRIM) ? ast->nodes[fn_id].prim : APL_P_NONE;

  /* Fast typed scalar-primitive reduction path (preserves exact right-fold). */
  if (rlen == 0) {
    AplArray id_val;
    AplStatus st = reduce_identity(ctx, prim, y->elem, &id_val);
    if (st != APL_OK) return st;
    st = apl_alloc(ctx, id_val.elem, orank, oext, out);
    if (st != APL_OK) { apl_release(&id_val); return st; }
    size_t esz = apl_elem_size(id_val.elem);
    for (uint64_t i = 0; i < out->count; ++i)
      memcpy(out->owner->data + i * esz, id_val.owner->data, esz);
    apl_release(&id_val);
    apl_update_i64_range(out);
    return APL_OK;
  }

  uint64_t outer = 1, inner = 1;
  for (int d = 0; d < ax; ++d) outer *= y->extent[d];
  for (int d = ax + 1; d < (int)y->rank; ++d) inner *= y->extent[d];
  uint64_t ncells = outer * inner;
  if (ncells == 0) return apl_alloc(ctx, y->elem, orank, oext, out);

  if (rlen == 1) {
    AplStatus st = apl_alloc(ctx, y->elem, orank, oext, out);
    if (st != APL_OK) return st;
    size_t esz = apl_elem_size(y->elem);
    for (uint64_t o = 0; o < outer; ++o)
      for (uint64_t j = 0; j < inner; ++j) {
        uint64_t src_off = apl_linear_to_offset(y, o * inner + j);
        memcpy(out->owner->data + (o * inner + j) * esz, y->owner->data + src_off, esz);
      }
    apl_update_i64_range(out);
    return APL_OK;
  }

  /* General exact right-fold over each cell slice along `ax`. */
  AplArray *cell_res = (AplArray *)calloc((size_t)ncells, sizeof(AplArray));
  if (!cell_res) return apl_set_err(ctx, APL_ERR_OOM, "WS FULL");
  for (uint64_t o = 0; o < outer; ++o) {
    for (uint64_t j = 0; j < inner; ++j) {
      uint64_t ci = o * inner + j;
      uint64_t last_lin = (o * rlen + (rlen - 1)) * inner + j;
      AplArray acc;
      AplStatus st = read_scalar_elem(ctx, y, (int64_t)apl_linear_to_offset(y, last_lin), &acc);
      if (st != APL_OK) {
        for (uint64_t k = 0; k < ci; ++k) apl_release(&cell_res[k]);
        free(cell_res);
        return st;
      }
      for (uint64_t r = rlen - 1; r-- > 0;) {
        uint64_t lin = (o * rlen + r) * inner + j;
        AplArray lhs, next;
        st = read_scalar_elem(ctx, y, (int64_t)apl_linear_to_offset(y, lin), &lhs);
        if (st == APL_OK) st = apply_dyad(ctx, ast, fn_id, &lhs, &acc, &next);
        apl_release(&lhs);
        apl_release(&acc);
        if (st != APL_OK) {
          for (uint64_t k = 0; k < ci; ++k) apl_release(&cell_res[k]);
          free(cell_res);
          return st;
        }
        acc = next;
      }
      cell_res[ci] = acc;
    }
  }
  /* If reducing a 1D nested array down to rank-0, Dyalog `f/` unboxes a single
   * scalar result (e.g. `,/ (1 2) (3 4)` -> `1 2 3 4` boxed as rank-0, wait:
   * in Dyalog `,/ (1 2) (3 4)` returns `⊂ 1 2 3 4`, while `⊃,/ (1 2) (3 4)` is `1 2 3 4`!
   * `pack_elements_to_array` handles BOTH simple scalars and rank-0 boxes cleanly). */
  AplStatus st = pack_elements_to_array(ctx, orank, oext, cell_res, ncells, out);
  DO(ncells, apl_release(&cell_res[i]));
  free(cell_res);
  return st;
}

static AplStatus eval_scan(AplCtx *ctx, const AplAst *ast, AplExprId fn_id,
                           const AplArray *y, int axis, AplArray *out) {
  if (y->rank == 0 || y->count == 0) return apl_clone_contiguous(ctx, y, out);
  int ax = axis < 0 ? (int)y->rank - 1 : axis;
  uint64_t rlen = y->extent[ax];
  uint64_t outer = 1, inner = 1;
  for (int d = 0; d < ax; ++d) outer *= y->extent[d];
  for (int d = ax + 1; d < (int)y->rank; ++d) inner *= y->extent[d];
  uint8_t prim = (ast->nodes[fn_id].kind == APL_N_PRIM) ? ast->nodes[fn_id].prim : APL_P_NONE;
  bool assoc = (prim == APL_P_ADD || prim == APL_P_MUL || prim == APL_P_MIN ||
                prim == APL_P_MAX || prim == APL_P_AND || prim == APL_P_OR);

  AplArray *vals = (AplArray *)calloc((size_t)y->count, sizeof(AplArray));
  if (!vals) return apl_set_err(ctx, APL_ERR_OOM, "WS FULL");
  for (uint64_t o = 0; o < outer; ++o) {
    for (uint64_t j = 0; j < inner; ++j) {
      if (assoc) {
        /* O(n) prefix recurrence for associative scans (+, ×, ⌊, ⌈, ∧, ∨). */
        uint64_t lin0 = (o * rlen) * inner + j;
        AplArray acc;
        AplStatus st = read_scalar_elem(ctx, y, (int64_t)apl_linear_to_offset(y, lin0), &acc);
        if (st != APL_OK) goto fail_scan;
        vals[lin0] = acc;
        for (uint64_t r = 1; r < rlen; ++r) {
          uint64_t lin = (o * rlen + r) * inner + j;
          AplArray rhs, next;
          st = read_scalar_elem(ctx, y, (int64_t)apl_linear_to_offset(y, lin), &rhs);
          if (st == APL_OK) st = apply_dyad(ctx, ast, fn_id, &vals[lin - inner], &rhs, &next);
          apl_release(&rhs);
          if (st != APL_OK) goto fail_scan;
          vals[lin] = next;
        }
      } else {
        /* Exact Dyalog right-fold over each prefix [0..r] for non-associative ops (-, ÷). */
        for (uint64_t r = 0; r < rlen; ++r) {
          uint64_t lin_r = (o * rlen + r) * inner + j;
          AplArray acc;
          AplStatus st = read_scalar_elem(ctx, y, (int64_t)apl_linear_to_offset(y, lin_r), &acc);
          if (st != APL_OK) goto fail_scan;
          for (uint64_t k = r; k-- > 0;) {
            uint64_t lin_k = (o * rlen + k) * inner + j;
            AplArray lhs, next;
            st = read_scalar_elem(ctx, y, (int64_t)apl_linear_to_offset(y, lin_k), &lhs);
            if (st == APL_OK) st = apply_dyad(ctx, ast, fn_id, &lhs, &acc, &next);
            apl_release(&lhs);
            apl_release(&acc);
            if (st != APL_OK) goto fail_scan;
            acc = next;
          }
          vals[lin_r] = acc;
        }
      }
    }
  }
  {
    AplStatus st = pack_elements_to_array(ctx, y->rank, y->extent, vals, y->count, out);
    DO(y->count, apl_release(&vals[i]));
    free(vals);
    return st;
  }
fail_scan:
  for (uint64_t i = 0; i < y->count; ++i) apl_release(&vals[i]);
  free(vals);
  return APL_ERR_DOMAIN;
}

/* ---- Dyalog outer product (`A ∘.f B`) & inner product (`A f.g B`) ---- */

static AplStatus eval_outer(AplCtx *ctx, const AplAst *ast, AplExprId g_id,
                            const AplArray *x, const AplArray *y, AplArray *out) {
  if ((unsigned)x->rank + (unsigned)y->rank > APL_MAX_RANK)
    return apl_set_err(ctx, APL_ERR_LIMIT, "RANK LIMIT: outer product rank exceeds %u", APL_MAX_RANK);
  uint8_t orank = x->rank + y->rank;
  uint64_t oext[APL_MAX_RANK];
  for (uint8_t d = 0; d < x->rank; ++d) oext[d] = x->extent[d];
  for (uint8_t d = 0; d < y->rank; ++d) oext[x->rank + d] = y->extent[d];
  uint64_t total = x->count * y->count;
  if (total == 0) return apl_alloc(ctx, x->elem > y->elem ? x->elem : y->elem, orank, oext, out);
  AplArray *vals = (AplArray *)calloc((size_t)total, sizeof(AplArray));
  if (!vals) return apl_set_err(ctx, APL_ERR_OOM, "WS FULL");
  for (uint64_t i = 0; i < x->count; ++i) {
    AplArray lx;
    AplStatus st = read_scalar_elem(ctx, x, (int64_t)apl_linear_to_offset(x, i), &lx);
    if (st != APL_OK) { free(vals); return st; }
    for (uint64_t j = 0; j < y->count; ++j) {
      AplArray ly, res;
      st = read_scalar_elem(ctx, y, (int64_t)apl_linear_to_offset(y, j), &ly);
      if (st == APL_OK) st = apply_dyad(ctx, ast, g_id, &lx, &ly, &res);
      apl_release(&ly);
      if (st != APL_OK) {
        apl_release(&lx);
        for (uint64_t k = 0; k < i * y->count + j; ++k) apl_release(&vals[k]);
        free(vals);
        return st;
      }
      vals[i * y->count + j] = res;
    }
    apl_release(&lx);
  }
  AplStatus st = pack_elements_to_array(ctx, orank, oext, vals, total, out);
  DO(total, apl_release(&vals[i]));
  free(vals);
  return st;
}

static AplStatus eval_inner(AplCtx *ctx, const AplAst *ast, AplExprId f_id,
                            AplExprId g_id, const AplArray *x,
                            const AplArray *y, AplArray *out) {
  uint64_t kx = x->rank ? x->extent[x->rank - 1] : 1;
  uint64_t ky = y->rank ? y->extent[0] : 1;
  if (kx != ky && kx != 1 && ky != 1)
    return apl_set_err(ctx, APL_ERR_LENGTH, "LENGTH ERROR: inner product %llu != %llu",
                       (unsigned long long)kx, (unsigned long long)ky);
  uint64_t K = kx > ky ? kx : ky;
  if (kx == 0 || ky == 0) K = 0;
  uint8_t rx = x->rank ? x->rank - 1 : 0;
  uint8_t ry = y->rank ? y->rank - 1 : 0;
  if ((unsigned)rx + (unsigned)ry > APL_MAX_RANK)
    return apl_set_err(ctx, APL_ERR_LIMIT, "RANK LIMIT: inner product rank exceeds %u", APL_MAX_RANK);
  uint8_t orank = rx + ry;
  uint64_t oext[APL_MAX_RANK];
  uint64_t nx = 1, ny = 1;
  for (uint8_t d = 0; d < rx; ++d) { oext[d] = x->extent[d]; nx *= oext[d]; }
  for (uint8_t d = 0; d < ry; ++d) { oext[rx + d] = y->extent[d + 1]; ny *= oext[rx + d]; }
  uint64_t total = nx * ny;
  uint8_t fprim = (ast->nodes[f_id].kind == APL_N_PRIM) ? ast->nodes[f_id].prim : APL_P_NONE;
  if (K == 0) {
    AplArray id_val;
    AplStatus st = reduce_identity(ctx, fprim, x->elem > y->elem ? x->elem : y->elem, &id_val);
    if (st != APL_OK) return st;
    st = apl_alloc(ctx, id_val.elem, orank, oext, out);
    if (st == APL_OK && out->count > 0) {
      size_t esz = apl_elem_size(id_val.elem);
      for (uint64_t i = 0; i < out->count; ++i)
        memcpy(out->owner->data + i * esz, id_val.owner->data, esz);
      apl_update_i64_range(out);
    }
    apl_release(&id_val);
    return st;
  }
  if (total == 0) return apl_alloc(ctx, x->elem > y->elem ? x->elem : y->elem, orank, oext, out);
  AplArray *vals = (AplArray *)calloc((size_t)total, sizeof(AplArray));
  if (!vals) return apl_set_err(ctx, APL_ERR_OOM, "WS FULL");
  for (uint64_t i = 0; i < nx; ++i) {
    for (uint64_t j = 0; j < ny; ++j) {
      AplArray acc;
      memset(&acc, 0, sizeof acc);
      /* Exact Dyalog right-fold over k = K-1 .. 0. */
      for (uint64_t k = K; k-- > 0;) {
        uint64_t ix = (kx == 1) ? i : (i * kx + k);
        uint64_t iy = (ky == 1) ? j : (k * ny + j);
        AplArray lx, ly, prod;
        AplStatus st = read_scalar_elem(ctx, x, (int64_t)apl_linear_to_offset(x, ix), &lx);
        if (st == APL_OK) st = read_scalar_elem(ctx, y, (int64_t)apl_linear_to_offset(y, iy), &ly);
        if (st == APL_OK) st = apply_dyad(ctx, ast, g_id, &lx, &ly, &prod);
        apl_release(&lx); apl_release(&ly);
        if (st != APL_OK) {
          apl_release(&acc);
          for (uint64_t u = 0; u < i * ny + j; ++u) apl_release(&vals[u]);
          free(vals);
          return st;
        }
        if (k == K - 1) {
          acc = prod;
        } else {
          AplArray next;
          st = apply_dyad(ctx, ast, f_id, &prod, &acc, &next);
          apl_release(&prod);
          apl_release(&acc);
          if (st != APL_OK) {
            for (uint64_t u = 0; u < i * ny + j; ++u) apl_release(&vals[u]);
            free(vals);
            return st;
          }
          acc = next;
        }
      }
      vals[i * ny + j] = acc;
    }
  }
  AplStatus st = pack_elements_to_array(ctx, orank, oext, vals, total, out);
  DO(total, apl_release(&vals[i]));
  free(vals);
  return st;
}

/* ---- Dyalog rank operator (`f⍤r`) ---- */

static uint8_t eff_cell_rank(uint8_t arr_rank, int64_t spec) {
  if (spec < 0) {
    int64_t r = (int64_t)arr_rank + spec;
    return r < 0 ? 0 : (uint8_t)r;
  }
  return (uint64_t)spec > arr_rank ? arr_rank : (uint8_t)spec;
}

static AplArray slice_cell_view(const AplArray *a, uint8_t frame_rank,
                                uint64_t frame_idx) {
  AplArray cell;
  memset(&cell, 0, sizeof cell);
  cell.owner = a->owner;
  apl_retain(&cell);
  cell.elem = a->elem;
  cell.rank = a->rank - frame_rank;
  int64_t off = a->origin;
  uint64_t rem = frame_idx;
  for (int d = (int)frame_rank - 1; d >= 0; --d) {
    uint64_t c = rem % a->extent[d];
    rem /= a->extent[d];
    off += (int64_t)c * a->stride[d];
  }
  cell.origin = off;
  cell.count = 1;
  for (uint8_t d = 0; d < cell.rank; ++d) {
    cell.extent[d] = a->extent[frame_rank + d];
    cell.stride[d] = a->stride[frame_rank + d];
    cell.count *= cell.extent[d];
  }
  cell.contiguous = a->contiguous;
  return cell;
}

static AplStatus assemble_frame_cells(AplCtx *ctx, uint8_t frame_rank,
                                      const uint64_t *frame_ext, uint64_t ncells,
                                      AplArray *cells, AplArray *out) {
  if (ncells == 0)
    return apl_alloc(ctx, APL_I64, frame_rank, frame_ext, out);
  uint8_t cr = cells[0].rank, elem = cells[0].elem;
  for (uint64_t i = 1; i < ncells; ++i) {
    if (!apl_is_same_shape(&cells[0], &cells[i]))
      return apl_set_err(ctx, APL_ERR_LENGTH, "LENGTH ERROR: rank operator requires uniform cell shapes");
    if (cells[i].elem > elem) elem = cells[i].elem;
  }
  if ((unsigned)frame_rank + (unsigned)cr > APL_MAX_RANK)
    return apl_set_err(ctx, APL_ERR_LIMIT, "RANK LIMIT: rank result exceeds %u", APL_MAX_RANK);
  uint64_t oext[APL_MAX_RANK];
  for (uint8_t d = 0; d < frame_rank; ++d) oext[d] = frame_ext[d];
  for (uint8_t d = 0; d < cr; ++d) oext[frame_rank + d] = cells[0].extent[d];
  AplStatus st = apl_alloc(ctx, elem, frame_rank + cr, oext, out);
  if (st != APL_OK || out->count == 0) return st;
  uint64_t ccnt = cells[0].count;
  for (uint64_t c = 0; c < ncells; ++c) {
    for (uint64_t j = 0; j < ccnt; ++j) {
      int64_t off = (int64_t)apl_linear_to_offset(&cells[c], j);
      uint64_t dst_i = c * ccnt + j;
      if (elem == APL_F64)
        ((double *)out->owner->data)[dst_i] = apl_read_f64_at(&cells[c], off);
      else if (elem == APL_I64)
        ((int64_t *)out->owner->data)[dst_i] = apl_read_i64_at(&cells[c], off);
      else
        out->owner->data[dst_i] = (uint8_t)apl_read_i64_at(&cells[c], off);
    }
  }
  apl_update_i64_range(out);
  return APL_OK;
}

static AplStatus parse_rank_spec(AplCtx *ctx, const AplAst *ast, AplExprId r_id,
                                 bool is_dyad, int64_t *lr, int64_t *rr) {
  AplArray spec;
  AplStatus st = apl_eval_ref(ctx, ast, r_id, &spec);
  if (st != APL_OK) return st;
  if (spec.rank > 1 || spec.count < 1 || spec.count > 3) {
    apl_release(&spec);
    return apl_set_err(ctx, APL_ERR_LENGTH, "LENGTH ERROR: rank spec takes 1..3 integers");
  }
  int64_t v[3] = {0, 0, 0};
  for (uint64_t i = 0; i < spec.count; ++i)
    v[i] = apl_read_i64_at(&spec, (int64_t)apl_linear_to_offset(&spec, i));
  apl_release(&spec);
  if (!is_dyad) {
    *rr = (spec.count == 2) ? v[1] : v[0];
  } else if (spec.count == 1) {
    *lr = v[0]; *rr = v[0];
  } else if (spec.count == 2) {
    *lr = v[0]; *rr = v[1];
  } else {
    *lr = v[1]; *rr = v[2];
  }
  return APL_OK;
}

static AplStatus eval_rank_monad(AplCtx *ctx, const AplAst *ast, AplExprId fn_id,
                                 AplExprId r_id, const AplArray *y, AplArray *out) {
  int64_t dummy = 0, rspec = 0;
  AplStatus st = parse_rank_spec(ctx, ast, r_id, false, &dummy, &rspec);
  if (st != APL_OK) return st;
  uint8_t cr = eff_cell_rank(y->rank, rspec);
  uint8_t fr = y->rank - cr;
  uint64_t ncells = 1;
  for (uint8_t d = 0; d < fr; ++d) ncells *= y->extent[d];
  if (fr == 0) return apply_monad(ctx, ast, fn_id, y, out);
  AplArray *cells = (AplArray *)calloc((size_t)(ncells ? ncells : 1), sizeof(AplArray));
  if (!cells) return apl_set_err(ctx, APL_ERR_OOM, "WS FULL");
  for (uint64_t i = 0; i < ncells; ++i) {
    AplArray cy = slice_cell_view(y, fr, i);
    st = apply_monad(ctx, ast, fn_id, &cy, &cells[i]);
    apl_release(&cy);
    if (st != APL_OK) {
      for (uint64_t k = 0; k < i; ++k) apl_release(&cells[k]);
      free(cells);
      return st;
    }
  }
  st = assemble_frame_cells(ctx, fr, y->extent, ncells, cells, out);
  for (uint64_t i = 0; i < ncells; ++i) apl_release(&cells[i]);
  free(cells);
  return st;
}

static AplStatus eval_rank_dyad(AplCtx *ctx, const AplAst *ast, AplExprId fn_id,
                                AplExprId r_id, const AplArray *x,
                                const AplArray *y, AplArray *out) {
  int64_t lspec = 0, rspec = 0;
  AplStatus st = parse_rank_spec(ctx, ast, r_id, true, &lspec, &rspec);
  if (st != APL_OK) return st;
  uint8_t lcr = eff_cell_rank(x->rank, lspec), rcr = eff_cell_rank(y->rank, rspec);
  uint8_t lfr = x->rank - lcr, rfr = y->rank - rcr;
  if (lfr == 0 && rfr == 0) return apply_dyad(ctx, ast, fn_id, x, y, out);
  uint8_t fr = lfr > rfr ? lfr : rfr;
  const uint64_t *fext = lfr >= rfr ? x->extent : y->extent;
  if (lfr != 0 && rfr != 0) {
    if (lfr != rfr)
      return apl_set_err(ctx, APL_ERR_RANK, "RANK ERROR: dyadic rank frame mismatch");
    for (uint8_t d = 0; d < fr; ++d)
      if (x->extent[d] != y->extent[d])
        return apl_set_err(ctx, APL_ERR_LENGTH, "LENGTH ERROR: dyadic rank frame mismatch");
  }
  uint64_t ncells = 1;
  for (uint8_t d = 0; d < fr; ++d) ncells *= fext[d];
  AplArray *cells = (AplArray *)calloc((size_t)(ncells ? ncells : 1), sizeof(AplArray));
  if (!cells) return apl_set_err(ctx, APL_ERR_OOM, "WS FULL");
  for (uint64_t i = 0; i < ncells; ++i) {
    AplArray cx = lfr ? slice_cell_view(x, lfr, i) : *x;
    if (!lfr) apl_retain(&cx);
    AplArray cy = rfr ? slice_cell_view(y, rfr, i) : *y;
    if (!rfr) apl_retain(&cy);
    st = apply_dyad(ctx, ast, fn_id, &cx, &cy, &cells[i]);
    apl_release(&cx);
    apl_release(&cy);
    if (st != APL_OK) {
      for (uint64_t k = 0; k < i; ++k) apl_release(&cells[k]);
      free(cells);
      return st;
    }
  }
  st = assemble_frame_cells(ctx, fr, fext, ncells, cells, out);
  for (uint64_t i = 0; i < ncells; ++i) apl_release(&cells[i]);
  free(cells);
  return st;
}

/* ---- Dfn lexical frame evaluation (flat call stack, zero linked lists) ---- */

static AplStatus eval_dfn(AplCtx *ctx, const AplAst *ast, AplExprId dfn_id,
                          const AplArray *x, const AplArray *y, AplArray *out) {
  if (!ctx->dfn_stack) {
    ctx->dfn_stack = (AplDfnFrame *)calloc(APL_MAX_DFN_DEPTH, sizeof(AplDfnFrame));
    if (!ctx->dfn_stack) return apl_set_err(ctx, APL_ERR_OOM, "WS FULL: dfn stack OOM");
  }
  if (ctx->dfn_depth >= APL_MAX_DFN_DEPTH)
    return apl_set_err(ctx, APL_ERR_LIMIT, "LIMIT ERROR: dfn recursion depth > %u", APL_MAX_DFN_DEPTH);

  AplDfnFrame *fr = &ctx->dfn_stack[ctx->dfn_depth++];
  memset(fr, 0, sizeof *fr);
  fr->ast = ast;
  fr->dfn_id = dfn_id;
  fr->omega = *y;
  apl_retain(&fr->omega);
  if (x) {
    fr->alpha = *x;
    apl_retain(&fr->alpha);
    fr->has_alpha = true;
  }
  bool saved_ret = ctx->dfn_returned;
  ctx->dfn_returned = false;

  AplExprId body = ast->nodes[dfn_id].a;
  AplStatus st = APL_OK;
  bool handled = false;
  if (ctx->use_idioms)
    st = apl_try_eval_idiom(ctx, ast, body, out, &handled);
  if (!handled && ctx->use_jit)
    st = apl_try_eval_jit(ctx, ast, body, out, &handled);
  if (!handled)
    st = apl_eval_ref(ctx, ast, body, out);
  ctx->dfn_returned = saved_ret;

  for (uint8_t i = 0; i < fr->nlocals; ++i)
    apl_release(&fr->locals[i].val);
  apl_release(&fr->omega);
  if (fr->has_alpha) apl_release(&fr->alpha);
  ctx->dfn_depth--;
  return st;
}

/* ---- Function application (primitives, derived operators, Dyalog trains) ---- */

static AplStatus apply_monad(AplCtx *ctx, const AplAst *ast, AplExprId fn_id,
                             const AplArray *y, AplArray *out) {
  const AplNode *fn = &ast->nodes[fn_id];
  if (fn->kind == APL_N_DFN)
    return eval_dfn(ctx, ast, fn_id, NULL, y, out);
  if (fn->kind == APL_N_DFN_ARG && fn->flags == 2) {
    if (ctx->dfn_depth == 0)
      return apl_set_err(ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: '∇' outside dfn");
    const AplDfnFrame *fr = &ctx->dfn_stack[ctx->dfn_depth - 1];
    return eval_dfn(ctx, fr->ast, fr->dfn_id, NULL, y, out);
  }
  if (fn->kind == APL_N_VAR) {
    AplBinding *b = apl_lookup_var(ctx, fn->name, fn->name_hash);
    if (!b || !b->is_func)
      return apl_set_err(ctx, APL_ERR_VALUE, "VALUE ERROR: '%s' is not a function", fn->name);
    return apply_monad(ctx, &b->fn_ast, b->fn_root, y, out);
  }
  if (fn->kind == APL_N_PRIM) {
    if (is_scalar_prim(fn->prim)) return eval_scalar_monad(ctx, fn->prim, y, out);
    switch (fn->prim) {
    case APL_P_RHO:       return apl_op_shape(ctx, y, out);
    case APL_P_IOTA:      return apl_op_iota(ctx, y, out);
    case APL_P_COMMA:     return apl_op_ravel(ctx, y, out);
    case APL_P_TRANSPOSE: return apl_op_transpose(ctx, y, out);
    case APL_P_REVERSE:   return apl_op_reverse(ctx, y, -1, out);
    case APL_P_REVERSE1:  return apl_op_reverse(ctx, y, 0, out);
    case APL_P_TALLY:     return apl_op_tally(ctx, y, out);
    case APL_P_FIRST:
    case APL_P_TAKE:       return apl_op_first(ctx, y, out);
    case APL_P_ENCLOSE:    return apl_op_enclose(ctx, y, out);
    case APL_P_MATCH:      return apl_scalar_i64(ctx, apl_array_depth(y), out);
    case APL_P_GRADE_UP:   return apl_op_grade(ctx, y, false, out);
    case APL_P_GRADE_DOWN: return apl_op_grade(ctx, y, true, out);
    case APL_P_RIGHT:
    case APL_P_LEFT:      *out = *y; apl_retain(out); return APL_OK;
    default:
      return apl_set_err(ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: primitive has no monadic form");
    }
  }
  if (fn->kind == APL_N_DERIVED1) {
    switch (fn->mod) {
    case APL_OP_REDUCE:  return eval_reduce(ctx, ast, fn->a, y, -1, out);
    case APL_OP_REDUCE1: return eval_reduce(ctx, ast, fn->a, y, 0, out);
    case APL_OP_SCAN:    return eval_scan(ctx, ast, fn->a, y, -1, out);
    case APL_OP_SCAN1:   return eval_scan(ctx, ast, fn->a, y, 0, out);
    case APL_OP_COMMUTE: return apply_dyad(ctx, ast, fn->a, y, y, out); /* f⍨ y <=> y f y */
    case APL_OP_EACH:    return eval_each_monad(ctx, ast, fn->a, y, out);
    default: return apl_set_err(ctx, APL_ERR_UNSUPPORTED, "unsupported monadic operator");
    }
  }
  if (fn->kind == APL_N_DERIVED2) {
    if (fn->mod == APL_OP_RANK)
      return eval_rank_monad(ctx, ast, fn->a, fn->b, y, out);
    if (fn->mod == APL_OP_BESIDE) {
      if (fn->flags & 1) { /* A ∘ f y <=> A f y */
        AplArray a;
        AplStatus st = apl_eval_ref(ctx, ast, fn->a, &a);
        if (st != APL_OK) return st;
        st = apply_dyad(ctx, ast, fn->b, &a, y, out);
        apl_release(&a);
        return st;
      }
      if (fn->flags & 2) { /* f ∘ B y <=> y f B */
        AplArray b;
        AplStatus st = apl_eval_ref(ctx, ast, fn->b, &b);
        if (st != APL_OK) return st;
        st = apply_dyad(ctx, ast, fn->a, y, &b, out);
        apl_release(&b);
        return st;
      }
      /* (f ∘ g) y <=> f (g y) */
      AplArray gy;
      AplStatus st = apply_monad(ctx, ast, fn->b, y, &gy);
      if (st != APL_OK) return st;
      st = apply_monad(ctx, ast, fn->a, &gy, out);
      apl_release(&gy);
      return st;
    }
    return apl_set_err(ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: operator requires dyadic arguments");
  }
  if (fn->kind == APL_N_TRAIN2) {
    /* Dyalog 2-train atop: (f g) y <=> f (g y). */
    AplArray gy;
    AplStatus st = apply_monad(ctx, ast, fn->b, y, &gy);
    if (st != APL_OK) return st;
    st = apply_monad(ctx, ast, fn->a, &gy, out);
    apl_release(&gy);
    return st;
  }
  if (fn->kind == APL_N_TRAIN3) {
    /* Dyalog 3-train fork `(f g h) y <=> (f y) g (h y)` or A-train `(A g h) y <=> A g (h y)`. */
    AplArray hy, fy;
    AplStatus st = apply_monad(ctx, ast, fn->c, y, &hy);
    if (st != APL_OK) return st;
    if (fn->flags & 1) st = apl_eval_ref(ctx, ast, fn->a, &fy);
    else st = apply_monad(ctx, ast, fn->a, y, &fy);
    if (st != APL_OK) { apl_release(&hy); return st; }
    st = apply_dyad(ctx, ast, fn->b, &fy, &hy, out);
    apl_release(&fy);
    apl_release(&hy);
    return st;
  }
  return apl_set_err(ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: invalid monadic function");
}

static AplStatus apply_dyad(AplCtx *ctx, const AplAst *ast, AplExprId fn_id,
                            const AplArray *x, const AplArray *y, AplArray *out) {
  const AplNode *fn = &ast->nodes[fn_id];
  if (fn->kind == APL_N_DFN)
    return eval_dfn(ctx, ast, fn_id, x, y, out);
  if (fn->kind == APL_N_DFN_ARG && fn->flags == 2) {
    if (ctx->dfn_depth == 0)
      return apl_set_err(ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: '∇' outside dfn");
    const AplDfnFrame *fr = &ctx->dfn_stack[ctx->dfn_depth - 1];
    return eval_dfn(ctx, fr->ast, fr->dfn_id, x, y, out);
  }
  if (fn->kind == APL_N_VAR) {
    AplBinding *b = apl_lookup_var(ctx, fn->name, fn->name_hash);
    if (!b || !b->is_func)
      return apl_set_err(ctx, APL_ERR_VALUE, "VALUE ERROR: '%s' is not a function", fn->name);
    return apply_dyad(ctx, &b->fn_ast, b->fn_root, x, y, out);
  }
  if (fn->kind == APL_N_PRIM) {
    if (is_scalar_prim(fn->prim) && fn->prim != APL_P_NOT)
      return eval_scalar_dyad(ctx, fn->prim, x, y, out);
    switch (fn->prim) {
    case APL_P_RHO:       return apl_op_reshape(ctx, x, y, out);
    case APL_P_IOTA:      return apl_op_index_of(ctx, x, y, out);
    case APL_P_COMMA:     return apl_op_catenate(ctx, x, y, out);
    case APL_P_REVERSE:   return apl_op_rotate(ctx, x, y, -1, out);
    case APL_P_REVERSE1:  return apl_op_rotate(ctx, x, y, 0, out);
    case APL_P_TAKE:      return apl_op_take(ctx, x, y, out);
    case APL_P_DROP:      return apl_op_drop(ctx, x, y, out);
    case APL_P_MATCH:     return apl_scalar_bool(ctx, apl_arrays_match(x, y, ctx->ct) ? 1u : 0u, out);
    case APL_P_RIGHT:     *out = *y; apl_retain(out); return APL_OK;
    case APL_P_LEFT:      *out = *x; apl_retain(out); return APL_OK;
    case APL_P_COMPRESS:  return apl_op_compress(ctx, x, y, -1, out);
    case APL_P_COMPRESS1: return apl_op_compress(ctx, x, y, 0, out);
    default:
      return apl_set_err(ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: primitive has no dyadic form");
    }
  }
  if (fn->kind == APL_N_DERIVED1) {
    if (fn->mod == APL_OP_COMMUTE)
      return apply_dyad(ctx, ast, fn->a, y, x, out); /* x f⍨ y <=> y f x */
    if (fn->mod == APL_OP_EACH)
      return eval_each_dyad(ctx, ast, fn->a, x, y, out);
    return apl_set_err(ctx, APL_ERR_UNSUPPORTED, "unsupported dyadic use of monadic operator");
  }
  if (fn->kind == APL_N_DERIVED2) {
    if (fn->mod == APL_OP_OUTER) return eval_outer(ctx, ast, fn->b, x, y, out);
    if (fn->mod == APL_OP_INNER) return eval_inner(ctx, ast, fn->a, fn->b, x, y, out);
    if (fn->mod == APL_OP_RANK)  return eval_rank_dyad(ctx, ast, fn->a, fn->b, x, y, out);
    if (fn->mod == APL_OP_BESIDE && !fn->flags) {
      /* x (f ∘ g) y <=> x f (g y) per Dyalog beside. */
      AplArray gy;
      AplStatus st = apply_monad(ctx, ast, fn->b, y, &gy);
      if (st != APL_OK) return st;
      st = apply_dyad(ctx, ast, fn->a, x, &gy, out);
      apl_release(&gy);
      return st;
    }
    return apl_set_err(ctx, APL_ERR_UNSUPPORTED, "unsupported dyadic operator");
  }
  if (fn->kind == APL_N_TRAIN2) {
    /* Dyalog 2-train atop: x (f g) y <=> f (x g y). */
    AplArray xgy;
    AplStatus st = apply_dyad(ctx, ast, fn->b, x, y, &xgy);
    if (st != APL_OK) return st;
    st = apply_monad(ctx, ast, fn->a, &xgy, out);
    apl_release(&xgy);
    return st;
  }
  if (fn->kind == APL_N_TRAIN3) {
    /* Dyalog 3-train fork `x (f g h) y <=> (x f y) g (x h y)` or A-train `A g (x h y)`. */
    AplArray xhy, xfy;
    AplStatus st = apply_dyad(ctx, ast, fn->c, x, y, &xhy);
    if (st != APL_OK) return st;
    if (fn->flags & 1) st = apl_eval_ref(ctx, ast, fn->a, &xfy);
    else st = apply_dyad(ctx, ast, fn->a, x, y, &xfy);
    if (st != APL_OK) { apl_release(&xhy); return st; }
    st = apply_dyad(ctx, ast, fn->b, &xfy, &xhy, out);
    apl_release(&xfy);
    apl_release(&xhy);
    return st;
  }
  return apl_set_err(ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: invalid dyadic function");
}

AplStatus apl_eval_ref(AplCtx *ctx, const AplAst *ast, AplExprId id,
                       AplArray *out) {
  if (!id || id >= ast->len)
    return apl_set_err(ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: empty AST");
  const AplNode *n = &ast->nodes[id];
  switch (n->kind) {
  case APL_N_LITERAL:
    *out = n->lit;
    apl_retain(out);
    return APL_OK;
  case APL_N_DFN_ARG: {
    if (ctx->dfn_depth == 0)
      return apl_set_err(ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: dfn arg outside '{...}'");
    const AplDfnFrame *fr = &ctx->dfn_stack[ctx->dfn_depth - 1];
    if (n->flags == 0) {
      *out = fr->omega;
      apl_retain(out);
      return APL_OK;
    }
    if (n->flags == 1) {
      if (!fr->has_alpha)
        return apl_set_err(ctx, APL_ERR_VALUE, "VALUE ERROR: dyadic left arg '⍺' missing");
      *out = fr->alpha;
      apl_retain(out);
      return APL_OK;
    }
    return apl_set_err(ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: cannot evaluate bare '∇'");
  }
  case APL_N_VAR: {
    if (ctx->dfn_depth > 0) {
      AplDfnFrame *fr = &ctx->dfn_stack[ctx->dfn_depth - 1];
      for (uint8_t i = 0; i < fr->nlocals; ++i) {
        if (fr->locals[i].hash == n->name_hash &&
            strcmp(fr->locals[i].name, n->name) == 0) {
          *out = fr->locals[i].val;
          apl_retain(out);
          return APL_OK;
        }
      }
    }
    AplBinding *b = apl_lookup_var(ctx, n->name, n->name_hash);
    if (!b)
      return apl_set_err(ctx, APL_ERR_VALUE, "VALUE ERROR: undefined name '%s'", n->name);
    if (b->is_func)
      return apl_set_err(ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: '%s' is a function, not an array", n->name);
    *out = b->val;
    apl_retain(out);
    return APL_OK;
  }
  case APL_N_ASSIGN: {
    if (n->flags == 2) {
      /* Dyalog default left-arg assignment `⍺ ← default` inside dfn. */
      if (ctx->dfn_depth == 0)
        return apl_set_err(ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: '⍺←' outside dfn");
      AplDfnFrame *fr = &ctx->dfn_stack[ctx->dfn_depth - 1];
      if (fr->has_alpha) {
        *out = fr->alpha;
        apl_retain(out);
        return APL_OK;
      }
      AplArray defv;
      AplStatus st = apl_eval_ref(ctx, ast, n->a, &defv);
      if (st != APL_OK) return st;
      fr->alpha = defv;
      fr->has_alpha = true;
      *out = defv;
      apl_retain(out);
      return APL_OK;
    }
    if (n->flags & 1) {
      AplStatus st = apl_bind_func(ctx, n->name, ast, n->a);
      if (st != APL_OK) return st;
      *out = apl_empty_array();
      return APL_OK;
    }
    AplArray val;
    AplStatus st = apl_eval_ref(ctx, ast, n->a, &val);
    if (st != APL_OK) return st;
    if (ctx->dfn_depth > 0) {
      /* Assignments inside dfns are strictly local to the active call frame. */
      AplDfnFrame *fr = &ctx->dfn_stack[ctx->dfn_depth - 1];
      for (uint8_t i = 0; i < fr->nlocals; ++i) {
        if (fr->locals[i].hash == n->name_hash &&
            strcmp(fr->locals[i].name, n->name) == 0) {
          apl_release(&fr->locals[i].val);
          fr->locals[i].val = val;
          apl_retain(&fr->locals[i].val);
          *out = val;
          return APL_OK;
        }
      }
      if (fr->nlocals >= APL_MAX_DFN_LOCALS) {
        apl_release(&val);
        return apl_set_err(ctx, APL_ERR_LIMIT, "LIMIT ERROR: too many local variables in dfn");
      }
      fr->locals[fr->nlocals++] = (AplDfnLocal){n->name, n->name_hash, val};
      apl_retain(&val);
      *out = val;
      return APL_OK;
    }
    st = apl_bind_array(ctx, n->name, &val);
    if (st != APL_OK) { apl_release(&val); return st; }
    *out = val;
    return APL_OK;
  }
  case APL_N_GUARD: {
    AplArray cond;
    AplStatus st = apl_eval_ref(ctx, ast, n->a, &cond);
    if (st != APL_OK) return st;
    if (cond.count != 1) {
      apl_release(&cond);
      return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: dfn guard must be scalar 0 or 1");
    }
    double cv = apl_read_f64_at(&cond, cond.origin);
    apl_release(&cond);
    if (cv != 0.0 && cv != 1.0)
      return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: dfn guard must be 0 or 1");
    if (cv == 1.0) {
      st = apl_eval_ref(ctx, ast, n->b, out);
      if (st == APL_OK) ctx->dfn_returned = true;
      return st;
    }
    *out = apl_empty_array();
    return APL_OK;
  }
  case APL_N_SEQ: {
    AplArray a;
    AplStatus st = apl_eval_ref(ctx, ast, n->a, &a);
    if (st != APL_OK) return st;
    if (ctx->dfn_returned) {
      *out = a;
      return APL_OK;
    }
    apl_release(&a);
    return apl_eval_ref(ctx, ast, n->b, out);
  }
  case APL_N_MONAD: {
    AplArray y;
    AplStatus st = apl_eval_ref(ctx, ast, n->b, &y);
    if (st != APL_OK) return st;
    st = apply_monad(ctx, ast, n->a, &y, out);
    apl_release(&y);
    return st;
  }
  case APL_N_DYAD: {
    /* Dyalog evaluates right-to-left: evaluate right arg before left arg. */
    AplArray y, x;
    AplStatus st = apl_eval_ref(ctx, ast, n->c, &y);
    if (st != APL_OK) return st;
    st = apl_eval_ref(ctx, ast, n->a, &x);
    if (st != APL_OK) { apl_release(&y); return st; }
    st = apply_dyad(ctx, ast, n->b, &x, &y, out);
    apl_release(&x);
    apl_release(&y);
    return st;
  }
  case APL_N_INDEX: {
    AplArray y, idx;
    AplStatus st = apl_eval_ref(ctx, ast, n->b, &idx);
    if (st != APL_OK) return st;
    st = apl_eval_ref(ctx, ast, n->a, &y);
    if (st != APL_OK) { apl_release(&idx); return st; }
    st = apl_op_index(ctx, &y, &idx, out);
    apl_release(&y);
    apl_release(&idx);
    return st;
  }
  case APL_N_STRAND: {
    /* Flatten right-nested APL_N_STRAND chain into a contiguous strand array. */
    uint64_t cnt = 0;
    for (AplExprId cur = id; cur && ast->nodes[cur].kind == APL_N_STRAND; cur = ast->nodes[cur].b)
      cnt++;
    cnt++; /* final tail element */
    AplArray *items = (AplArray *)calloc((size_t)cnt, sizeof(AplArray));
    CHECK(items != NULL, APL_ERR_OOM, "WS FULL");
    uint64_t idx = 0;
    AplExprId cur = id;
    while (cur && ast->nodes[cur].kind == APL_N_STRAND) {
      AplStatus st = apl_eval_ref(ctx, ast, ast->nodes[cur].a, &items[idx]);
      if (st != APL_OK) { DOK(k, idx, apl_release(&items[k])); free(items); return st; }
      idx++;
      cur = ast->nodes[cur].b;
    }
    AplStatus st = apl_eval_ref(ctx, ast, cur, &items[idx]);
    if (st != APL_OK) { DOK(k, idx, apl_release(&items[k])); free(items); return st; }
    uint64_t ext[1] = {cnt};
    st = pack_elements_to_array(ctx, 1, ext, items, cnt, out);
    DO(cnt, apl_release(&items[i]));
    free(items);
    return st;
  }
  default:
    return apl_set_err(ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: cannot evaluate bare function");
  }
}

static AplStatus eval_single_stmt(AplCtx *ctx, const char *src, AplArray *out,
                                  bool *has_value) {
  if (has_value) *has_value = false;
  AplAst ast;
  AplExprId root = 0;
  AplStatus st = apl_parse(ctx, src, &ast, &root);
  if (st != APL_OK) return st;
  if (!root) { apl_ast_dispose(&ast); return APL_OK; }

  const AplNode *rn = &ast.nodes[root];
  if (rn->kind == APL_N_ASSIGN && (rn->flags & 1)) {
    st = apl_bind_func(ctx, rn->name, &ast, rn->a);
    apl_ast_dispose(&ast);
    return st;
  }
  if (rn->kind == APL_N_ASSIGN && !(rn->flags & 1)) {
    AplArray val;
    bool handled = false;
    if (ctx->use_idioms) {
      st = apl_try_eval_idiom(ctx, &ast, rn->a, &val, &handled);
      if (handled) {
        if (st == APL_OK) {
          st = apl_bind_array(ctx, rn->name, &val);
          if (st == APL_OK) { *out = val; if (has_value) *has_value = true; }
          else apl_release(&val);
        }
        apl_ast_dispose(&ast);
        return st;
      }
    }
    if (ctx->use_jit) {
      st = apl_try_eval_jit(ctx, &ast, rn->a, &val, &handled);
      if (handled && st == APL_OK) {
        st = apl_bind_array(ctx, rn->name, &val);
        if (st == APL_OK) { *out = val; if (has_value) *has_value = true; }
        else apl_release(&val);
        apl_ast_dispose(&ast);
        return st;
      }
      if (handled && st != APL_OK) { apl_ast_dispose(&ast); return st; }
    }
    st = apl_eval_ref(ctx, &ast, rn->a, &val);
    if (st == APL_OK) {
      st = apl_bind_array(ctx, rn->name, &val);
      if (st == APL_OK) { *out = val; if (has_value) *has_value = true; }
      else apl_release(&val);
    }
    apl_ast_dispose(&ast);
    return st;
  }

  bool handled = false;
  if (ctx->use_idioms) {
    st = apl_try_eval_idiom(ctx, &ast, root, out, &handled);
    if (handled) {
      if (st == APL_OK && has_value) *has_value = true;
      apl_ast_dispose(&ast);
      return st;
    }
  }
  if (ctx->use_jit) {
    st = apl_try_eval_jit(ctx, &ast, root, out, &handled);
    if (handled) {
      if (st == APL_OK && has_value) *has_value = true;
      apl_ast_dispose(&ast);
      return st;
    }
  }
  ctx->stats.ref_fallbacks++;
  st = apl_eval_ref(ctx, &ast, root, out);
  if (st == APL_OK && has_value) *has_value = true;
  apl_ast_dispose(&ast);
  return st;
}

/* Split top-level diamond/semicolon (`⋄` / `;`) statements so function/train
 * assignments like `mean <- (+/ % tally); mean X` bind before parsing the next
 * statement, matching Dyalog's dynamic name-class resolution. */
AplStatus apl_eval_line(AplCtx *ctx, const char *src, AplArray *out,
                        bool *has_value) {
  if (has_value) *has_value = false;
  ctx->err[0] = 0;
  AplArray last_val = apl_empty_array();
  bool last_has = false;
  const char *p = src, *seg = src;
  int depth = 0;
  bool in_str = false;
  for (;;) {
    bool is_end = (*p == 0);
    if (!is_end && *p == '\'') {
      if (in_str && p[1] == '\'') { p += 2; continue; }
      in_str = !in_str;
      ++p;
      continue;
    }
    if (in_str && !is_end) { ++p; continue; }
    bool is_comment = (!is_end && ((p[0] == '/' && p[1] == '/') ||
                       ((unsigned char)p[0] == 0xE2 && (unsigned char)p[1] == 0x8D &&
                        (unsigned char)p[2] == 0x9D))); /* ⍝ */
    bool is_sep = false;
    size_t sep_len = 0;
    if (!is_end && !is_comment && depth == 0) {
      if (*p == ';') { is_sep = true; sep_len = 1; }
      else if ((unsigned char)p[0] == 0xE2 && (unsigned char)p[1] == 0x8B &&
               (unsigned char)p[2] == 0x84) { is_sep = true; sep_len = 3; } /* ⋄ */
    }
    if (is_end || is_comment || is_sep) {
      size_t slen = (size_t)(p - seg);
      if (slen > 0) {
        char *buf = (char *)malloc(slen + 1);
        if (!buf) {
          if (last_has) apl_release(&last_val);
          return apl_set_err(ctx, APL_ERR_OOM, "WS FULL");
        }
        memcpy(buf, seg, slen);
        buf[slen] = 0;
        AplArray cur;
        bool cur_has = false;
        AplStatus st = eval_single_stmt(ctx, buf, &cur, &cur_has);
        free(buf);
        if (st != APL_OK) {
          if (last_has) apl_release(&last_val);
          return st;
        }
        if (cur_has) {
          if (last_has) apl_release(&last_val);
          last_val = cur;
          last_has = true;
        }
      }
      if (is_end || is_comment) break;
      p += sep_len;
      seg = p;
      continue;
    }
    if (*p == '(' || *p == '[' || *p == '{') depth++;
    else if ((*p == ')' || *p == ']' || *p == '}') && depth > 0) depth--;
    ++p;
  }
  if (last_has) {
    *out = last_val;
    if (has_value) *has_value = true;
  }
  return APL_OK;
}
