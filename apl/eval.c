/* Dyalog-faithful scalar reference evaluator for AIRPL.
 *
 * Serves two roles:
 *  1. Ground-truth differential oracle verifying every AIR-compiled fused kernel.
 *  2. Zero-latency execution engine for tiny arrays (< jit_min_elems) and
 *     complex/rare operators (e.g. non-associative right-fold scans, general
 *     rank/inner-product fallbacks, overflow replay). */
#include "apl.h"
#include "foreign.h"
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

/* Monadic ≠ classifies major cells; dyadic ≠ remains scalar inequality. */
static bool is_scalar_monad(uint8_t prim) {
  return is_scalar_prim(prim) && prim != APL_P_NE;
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
  case APL_P_ADD: return !ckd_add(out, x, y);
  case APL_P_SUB: return !ckd_sub(out, x, y);
  case APL_P_MUL: return !ckd_mul(out, x, y);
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
    int64_t *dst = PTR_I64(out);
    DO(y->count, {
      AplBig *b = apl_read_big_at(y, APL_OFF(y, i));
      dst[i] = (b->len == 0) ? 0 : (b->neg ? -1 : 1);
      apl_big_release(b);
    });
    apl_update_i64_range(out);
    return APL_OK;
  }
  TRY(apl_alloc(ctx, APL_BIG, y->rank, y->extent, out));
  AplBig **dst = PTR_BIG(out);
  DO(y->count, {
    AplBig *b = apl_read_big_at(y, APL_OFF(y, i));
    AplBig *r = (prim == APL_P_SUB) ? apl_big_neg(b)
              : (prim == APL_P_MOD) ? apl_big_abs(b)
              : apl_big_retain(b); /* +, ⌊, ⌈ are identity on integers */
    apl_big_release(b);
    if (!r) { apl_release(out); return apl_set_err(ctx, APL_ERR_OOM, "WS FULL"); }
    dst[i] = r;
  });
  return apl_squeeze(ctx, out);
}

static AplStatus eval_bigf_monad(AplCtx *ctx, uint8_t prim, const AplArray *y,
                                 AplArray *out) {
  uint32_t prec = ctx->bigf_prec;
  if (prim == APL_P_MUL) {
    TRY(apl_alloc(ctx, APL_I64, y->rank, y->extent, out));
    int64_t *dst = PTR_I64(out);
    DO(y->count, {
      AplBigFloat *bf = apl_read_bigf_at(y, APL_OFF(y, i), prec);
      dst[i] = (!bf || !bf->mant || bf->mant->len == 0) ? 0 : (bf->neg ? -1 : 1);
      apl_bigf_release(bf);
    });
    apl_update_i64_range(out);
    return APL_OK;
  }
  TRY(apl_alloc(ctx, APL_BIGF, y->rank, y->extent, out));
  AplBigFloat **dst = PTR_BIGF(out);
  DO(y->count, {
    AplBigFloat *r = NULL;
    if (prim == APL_P_POW && y->elem <= APL_F64) {
      r = apl_bigf_exp_f64(apl_read_f64_at(y, APL_OFF(y, i)), prec);
    } else {
      AplBigFloat *bf = apl_read_bigf_at(y, APL_OFF(y, i), prec);
      if (bf) {
        if (prim == APL_P_ADD)      r = apl_bigf_retain(bf);
        else if (prim == APL_P_SUB) r = apl_bigf_neg(bf);
        else if (prim == APL_P_MOD) r = apl_bigf_abs(bf);
        else if (prim == APL_P_DIV) {
          AplBigFloat *one = apl_bigf_from_f64(1.0, prec);
          r = one ? apl_bigf_div(one, bf, prec) : NULL;
          apl_bigf_release(one);
        } else if (prim == APL_P_POW) {
          r = apl_bigf_exp_f64(apl_bigf_to_f64(bf), prec);
        }
        apl_bigf_release(bf);
      }
    }
    if (!r) { apl_release(out); return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: bigfloat monadic op"); }
    dst[i] = r;
  });
  return APL_OK;
}

static AplStatus eval_scalar_monad_ex(AplCtx *ctx, uint8_t prim,
                                      const AplArray *y, AplArray *reuse_y,
                                      AplArray *out) {
  /* Dyalog scalar pervasion into nested/boxed arrays. */
  if (y->elem == APL_BOX) {
    AplArray *items = (AplArray *)calloc((size_t)(y->count ? y->count : 1), sizeof(AplArray));
    CHECK_OOM(items);
    DO(y->count, {
      const AplArray *inner = &AT_BOX(y, APL_OFF(y, i));
      AplStatus st = eval_scalar_monad(ctx, prim, inner, &items[i]);
      if (st != APL_OK) { DOK(k, i, apl_release(&items[k])); free(items); return st; }
    });
    AplStatus st = pack_elements_to_array(ctx, y->rank, y->extent, items, y->count, out);
    DO(y->count, apl_release(&items[i]));
    free(items);
    return st;
  }
  CHECK_DOMAIN(y->elem != APL_CHAR, "DOMAIN ERROR: scalar numeric op on character array");
  if (prim == APL_P_NOT) {
    if (y->elem == APL_BIT && y->contiguous && (y->origin & 63) == 0) {
      UJ n = y->count, nw = apl_bit_words(n);
      if (n == 0) R apl_alloc(ctx, APL_BIT, y->rank, y->extent, out);
      /* Capture source word pointer before apl_alloc_reuse steals reuse_y->owner. */
      const UJ *src = PTR_BIT(y) + (y->origin >> 6);
      bool do_in = (reuse_y != NULL && IS_OWNED(reuse_y));
      TRY(apl_alloc_reuse(ctx, APL_BIT, y->rank, y->extent, do_in ? reuse_y : NULL, out));
      UJ *dst = PTR_BIT(out);
      DO(nw, dst[i] = ~src[i]);
      if (nw && (n & 63)) dst[nw - 1] &= (UINT64_C(1) << (n & 63)) - 1;
      out->owner->range_known = 1; out->owner->lo = 0; out->owner->hi = 1;
      R APL_OK;
    }
    bool pack = (y->count >= 64 && IS_BOOL(y->elem));
    if (pack) {
      TRY(apl_alloc(ctx, APL_BIT, y->rank, y->extent, out));
      UJ *dst = PTR_BIT(out), n = y->count;
      for (UJ i = 0; i < n; i += 64) {
        UJ w = 0, lim = (n - i < 64) ? (n - i) : 64;
        DOK(b, lim, if (!apl_read_i64_at(y, APL_OFF(y, i + b))) w |= UINT64_C(1) << b);
        dst[i >> 6] = w;
      }
      out->owner->range_known = 1; out->owner->lo = 0; out->owner->hi = 1;
      R APL_OK;
    }
    bool do_inplace = (reuse_y != NULL && y->elem == APL_BOOL && IS_OWNED(reuse_y));
    TRY(apl_alloc_reuse(ctx, APL_BOOL, y->rank, y->extent,
                        do_inplace ? reuse_y : NULL, out));
    uint8_t *dst = PTR_BOOL(out);
    DO(y->count, {
      double v = do_inplace ? (double)dst[i] : apl_read_f64_at(y, APL_OFF(y, i));
      if (v != 0.0 && v != 1.0) {
        apl_release(out);
        return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: '~' requires boolean 0/1");
      }
      dst[i] = (v == 0.0) ? 1u : 0u;
    });
    apl_update_i64_range(out);
    return APL_OK;
  }
  if (y->elem == APL_C128)
    return eval_c128_monad(ctx, prim, y, out);
  if (y->elem == APL_BIGF)
    return eval_bigf_monad(ctx, prim, y, out);
  if (y->elem == APL_BIG &&
      (prim == APL_P_ADD || prim == APL_P_SUB || prim == APL_P_MUL ||
       prim == APL_P_MIN || prim == APL_P_MAX || prim == APL_P_MOD))
    return eval_big_monad(ctx, prim, y, out);
  if (y->elem == APL_BIG && prim == APL_P_DIV)
    return eval_bigf_monad(ctx, prim, y, out);

  bool stay_i64 = IS_INT(y->elem) &&
                  (prim == APL_P_ADD || prim == APL_P_SUB || prim == APL_P_MUL ||
                   prim == APL_P_MIN || prim == APL_P_MAX || prim == APL_P_MOD);
  if (stay_i64) {
    bool safe_inplace = (reuse_y != NULL && y->elem == APL_I64 && IS_OWNED(reuse_y) &&
                         (prim != APL_P_SUB && prim != APL_P_MOD ? true :
                          (y->owner->range_known && y->owner->lo > INT64_MIN)));
    TRY(apl_alloc_reuse(ctx, APL_I64, y->rank, y->extent,
                        safe_inplace ? reuse_y : NULL, out));
    bool overflowed = false;
    int64_t *dst = PTR_I64(out);
    DO(y->count, {
      int64_t v = safe_inplace ? dst[i] : apl_read_i64_at(y, APL_OFF(y, i));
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
    DO(y->count, if (apl_read_f64_at(y, APL_OFF(y, i)) < 0.0) { any_neg = true; break; });
    if (any_neg) return eval_c128_monad(ctx, prim, y, out);
  }
  /* Auto-promote overflowing exp(y) (e.g. `⋆ 1000`) to arbitrary-precision BIGF! */
  if (prim == APL_P_POW && ctx->auto_bignum) {
    bool any_huge = false;
    DO(y->count, if (apl_read_f64_at(y, APL_OFF(y, i)) > 709.0) { any_huge = true; break; });
    if (any_huge) return eval_bigf_monad(ctx, prim, y, out);
  }
  bool safe_f64_inplace = (reuse_y != NULL && y->elem == APL_F64 && IS_OWNED(reuse_y) &&
                           (prim == APL_P_ADD || prim == APL_P_SUB || prim == APL_P_MUL ||
                            prim == APL_P_MIN || prim == APL_P_MAX || prim == APL_P_MOD));
  TRY(apl_alloc_reuse(ctx, APL_F64, y->rank, y->extent,
                      safe_f64_inplace ? reuse_y : NULL, out));
  double *dst = PTR_F64(out);
  DO(y->count, {
    double v = safe_f64_inplace ? dst[i] : apl_read_f64_at(y, APL_OFF(y, i));
    AplStatus st = scalar_monad_f64(ctx, prim, v, &dst[i]);
    if (st != APL_OK) { apl_release(out); return st; }
  });
  return APL_OK;
}

static AplStatus eval_scalar_monad(AplCtx *ctx, uint8_t prim, const AplArray *y,
                                   AplArray *out) {
  return eval_scalar_monad_ex(ctx, prim, y, NULL, out);
}

/* Dyalog dense scalar conformity: equal shapes, or either operand is a
 * singleton (count == 1, including rank 0). If both are singletons, result
 * keeps the higher-rank shape (with all extents 1). */
static AplStatus check_scalar_conform(AplCtx *ctx, const AplArray *x,
                                      const AplArray *y, uint8_t *out_rank,
                                      uint64_t *out_ext, bool *x_sing,
                                      bool *y_sing) {
  *x_sing = IS_SCALAR(x);
  *y_sing = IS_SCALAR(y);
  if (apl_is_same_shape(x, y)) {
    *out_rank = x->rank; COPY_SHAPE(out_ext, x);
    *x_sing = *y_sing = false;
    return APL_OK;
  }
  if (*x_sing || *y_sing) {
    const AplArray *hi = (*x_sing && *y_sing) ? (x->rank >= y->rank ? x : y)
                       : (*x_sing ? y : x);
    *out_rank = hi->rank; COPY_SHAPE(out_ext, hi);
    return APL_OK;
  }
  CHECK_RANK(x->rank == y->rank, "RANK ERROR: rank %u vs %u", x->rank, y->rank);
  return apl_set_err(ctx, APL_ERR_LENGTH, "LENGTH ERROR: shape mismatch");
}

static AplStatus eval_c128_dyad(AplCtx *ctx, uint8_t prim, uint8_t rank,
                                const uint64_t *ext, const AplArray *x, bool xs,
                                const AplArray *y, bool ys, AplArray *out) {
  TRY(apl_alloc(ctx, APL_C128, rank, ext, out));
  AplC128 *dst = PTR_C128(out);
  DO(out->count, {
    AplC128 a = apl_read_c128_at(x, APL_OFF_BCAST(x, xs, i));
    AplC128 b = apl_read_c128_at(y, APL_OFF_BCAST(y, ys, i));
    AplC128 r = c128_make(0.0, 0.0);
    switch (prim) {
    case APL_P_ADD: r = c128_add(a, b); break;
    case APL_P_SUB: r = c128_sub(a, b); break;
    case APL_P_MUL: r = c128_mul(a, b); break;
    case APL_P_DIV:
      if (b.re == 0.0 && b.im == 0.0) {
        if (a.re == 0.0 && a.im == 0.0) { r = c128_make(1.0, 0.0); break; }
        FAIL_OUT(out, APL_ERR_DOMAIN, "DOMAIN ERROR: complex divide by zero");
      }
      r = c128_div(a, b);
      break;
    case APL_P_POW: r = c128_pow(a, b); break;
    case APL_P_LOG:
      if ((a.re == 0.0 && a.im == 0.0) || (b.re == 0.0 && b.im == 0.0) ||
          (a.re == 1.0 && a.im == 0.0))
        FAIL_OUT(out, APL_ERR_DOMAIN, "DOMAIN ERROR: invalid complex log");
      r = c128_div(c128_log(b), c128_log(a));
      break;
    default:
      FAIL_OUT(out, APL_ERR_DOMAIN, "DOMAIN ERROR: unsupported complex dyadic op");
    }
    if (!c128_is_finite(r))
      FAIL_OUT(out, APL_ERR_DOMAIN, "DOMAIN ERROR: non-finite complex result");
    dst[i] = r;
  });
  return APL_OK;
}

static AplStatus apl_big_oom_err(AplCtx *ctx) {
  size_t need = 0, lim = 0;
  apl_big_last_oom(&need, &lim);
  if (need > 0 && lim > 0 && need > lim) {
    double nmb = (double)need / (1024.0 * 1024.0);
    double lmb = (double)lim / (1024.0 * 1024.0);
    double miss = (double)(need - lim) / (1024.0 * 1024.0);
    return apl_set_err(ctx, APL_ERR_LIMIT,
                       "LIMIT ERROR: bignum requires %.2f MB (limit %.2f MB, short by %.2f MB)",
                       nmb, lmb, miss);
  }
  if (need > 0)
    return apl_set_err(ctx, APL_ERR_OOM,
                       "WS FULL: bignum allocation failed (needed %.2f MB)",
                       (double)need / (1024.0 * 1024.0));
  return apl_set_err(ctx, APL_ERR_LIMIT, "LIMIT ERROR: bignum overflow/OOM");
}

static AplStatus eval_big_dyad(AplCtx *ctx, uint8_t prim, uint8_t rank,
                               const uint64_t *ext, const AplArray *x, bool xs,
                               const AplArray *y, bool ys, AplArray *out) {
  TRY(apl_alloc(ctx, APL_BIG, rank, ext, out));
  AplBig **dst = PTR_BIG(out);
  DO(out->count, {
    AplBig *a = apl_read_big_at(x, APL_OFF_BCAST(x, xs, i));
    AplBig *b = apl_read_big_at(y, APL_OFF_BCAST(y, ys, i));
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
    if (!r) { apl_release(out); return apl_big_oom_err(ctx); }
    dst[i] = r;
  });
  return apl_squeeze(ctx, out);
}

static AplStatus eval_bigf_dyad(AplCtx *ctx, uint8_t prim, uint8_t rank,
                                const uint64_t *ext, const AplArray *x, bool xs,
                                const AplArray *y, bool ys, AplArray *out) {
  uint32_t prec = ctx->bigf_prec;
  TRY(apl_alloc(ctx, APL_BIGF, rank, ext, out));
  AplBigFloat **dst = PTR_BIGF(out);
  DO(out->count, {
    AplBigFloat *a = apl_read_bigf_at(x, APL_OFF_BCAST(x, xs, i), prec);
    AplBigFloat *b = apl_read_bigf_at(y, APL_OFF_BCAST(y, ys, i), prec);
    AplBigFloat *r = NULL;
    if (a && b) {
      switch (prim) {
      case APL_P_ADD: r = apl_bigf_add(a, b, prec); break;
      case APL_P_SUB: r = apl_bigf_sub(a, b, prec); break;
      case APL_P_MUL: r = apl_bigf_mul(a, b, prec); break;
      case APL_P_DIV: r = apl_bigf_div(a, b, prec); break;
      case APL_P_MIN: r = apl_bigf_cmp(a, b) <= 0 ? apl_bigf_retain(a) : apl_bigf_retain(b); break;
      case APL_P_MAX: r = apl_bigf_cmp(a, b) >= 0 ? apl_bigf_retain(a) : apl_bigf_retain(b); break;
      case APL_P_POW: {
        double ev = apl_bigf_to_f64(b);
        if (isfinite(ev) && floor(ev) == ev && fabs(ev) < 1e7) {
          r = apl_bigf_pow_i64(a, (int64_t)ev, prec);
        } else if (ev == 0.5 && !a->neg) {
          r = apl_bigf_sqrt(a, prec);
        }
        break;
      }
      default: break;
      }
    }
    apl_bigf_release(a); apl_bigf_release(b);
    if (!r) { apl_release(out); return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: bigfloat dyadic op"); }
    dst[i] = r;
  });
  return APL_OK;
}

/* Exact division for bignums using Knuth Algorithm D: if EVERY element divides
 * with remainder 0 (e.g. `(fact 50) ÷ (fact 48)`), returns exact APL_BIG
 * (auto-squeezed to I64); otherwise returns exact-precision APL_BIGF (or F64
 * if finite and auto_bignum is off). */
static AplStatus eval_big_div(AplCtx *ctx, uint8_t rank, const uint64_t *ext,
                              const AplArray *x, bool xs, const AplArray *y,
                              bool ys, AplArray *out) {
  TRY(apl_alloc(ctx, APL_BIG, rank, ext, out));
  AplBig **dst = PTR_BIG(out);
  bool all_exact = true;
  DO(out->count, {
    AplBig *a = apl_read_big_at(x, APL_OFF_BCAST(x, xs, i));
    AplBig *b = apl_read_big_at(y, APL_OFF_BCAST(y, ys, i));
    if (b->len == 0) {
      bool az = (a->len == 0);
      apl_big_release(a); apl_big_release(b);
      if (az) { dst[i] = apl_big_from_i64(1); continue; } /* Dyalog 0 ÷ 0 = 1 */
      apl_release(out);
      return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: divide by zero");
    }
    AplBig *q = NULL, *r = NULL;
    bool ok = apl_big_divmod(a, b, &q, &r);
    apl_big_release(a); apl_big_release(b);
    if (!ok) { apl_release(out); return apl_set_err(ctx, APL_ERR_OOM, "WS FULL"); }
    if (r->len != 0) {
      apl_big_release(q); apl_big_release(r);
      all_exact = false;
      break;
    }
    apl_big_release(r);
    dst[i] = q;
  });
  if (all_exact) return apl_squeeze(ctx, out);
  apl_release(out);
  return eval_bigf_dyad(ctx, APL_P_DIV, rank, ext, x, xs, y, ys, out);
}

static AplStatus read_scalar_elem(AplCtx *ctx, const AplArray *a, int64_t off,
                                  AplArray *out);

static AplStatus eval_scalar_dyad_ex(AplCtx *ctx, uint8_t prim,
                                     const AplArray *x, AplArray *reuse_x,
                                     const AplArray *y, AplArray *reuse_y,
                                     AplArray *out) {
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
    /* Pack >=64 integer comparisons into 1-bit APL_BIT (8x smaller, 64-bit word ops downstream). */
    if (IS_INT(x->elem) && IS_INT(y->elem)) {
      UJ tot = 1; DO(rank, tot *= ext[i]);
      if (tot >= 64) {
        TRY(apl_alloc(ctx, APL_BIT, rank, ext, out));
        UJ *dst = PTR_BIT(out);
        bool fast_same = (x->elem == y->elem && x->elem != APL_BIT &&
                          (xs || x->contiguous) && (ys || y->contiguous));
        if (fast_same) {
          /* Fast SWAR equal/not-equal for contiguous same-width integer arrays
           * (`(1↓s) ≠ (¯1↓s)`): checks 8 bytes per word, skipping equal runs in 1 cycle! */
          if (!xs && !ys && (prim == APL_P_NE || prim == APL_P_EQ)) {
            const B *xb = x->owner->data + x->origin;
            const B *yb = y->owner->data + y->origin;
            bool is_ne = (prim == APL_P_NE);
            #define APL_SWAR_EQNE(T, STEP) do { \
              const T *xp = (const T *)xb, *yp = (const T *)yb; \
              for (UJ i = 0; i < tot; i += 64) { \
                UJ w = 0, lim = (tot - i < 64) ? (tot - i) : 64; \
                UJ b = 0; \
                /* 32-byte (4-word) fast run skip: 1 branch checks 16 H's or 32 I8's! */ \
                for (; b + (STEP) * 4 <= lim; b += (STEP) * 4) { \
                  UJ a0, b0, a1, b1, a2, b2, a3, b3; \
                  const B *px = (const B *)(xp + i + b), *py = (const B *)(yp + i + b); \
                  memcpy(&a0, px, 8);      memcpy(&b0, py, 8); \
                  memcpy(&a1, px + 8, 8);  memcpy(&b1, py + 8, 8); \
                  memcpy(&a2, px + 16, 8); memcpy(&b2, py + 16, 8); \
                  memcpy(&a3, px + 24, 8); memcpy(&b3, py + 24, 8); \
                  if (((a0 ^ b0) | (a1 ^ b1) | (a2 ^ b2) | (a3 ^ b3)) == 0) { \
                    if (!is_ne) { \
                      UJ m = ((STEP) * 4 == 64) ? ~UINT64_C(0) : ((UINT64_C(1) << ((STEP) * 4)) - 1u); \
                      w |= m << b; \
                    } \
                  } else { \
                    DOK(u, (STEP) * 4, w |= (UJ)(is_ne ? (xp[i+b+u] != yp[i+b+u]) : (xp[i+b+u] == yp[i+b+u])) << (b + u)); \
                  } \
                } \
                for (; b < lim; ++b) \
                  w |= (UJ)(is_ne ? (xp[i+b] != yp[i+b]) : (xp[i+b] == yp[i+b])) << b; \
                dst[i >> 6] = w; \
              } \
            } while (0)
            SW(x->elem) {
              CS(APL_BOOL, APL_SWAR_EQNE(B,  8));
              CS(APL_I8,   APL_SWAR_EQNE(I8, 8));
              CS(APL_I16,  APL_SWAR_EQNE(H,  4));
              CS(APL_I32,  APL_SWAR_EQNE(W,  2));
              CS(APL_I64,  {
                const J *xp = (const J *)xb, *yp = (const J *)yb;
                for (UJ i = 0; i < tot; i += 64) {
                  UJ w = 0, lim = (tot - i < 64) ? (tot - i) : 64;
                  if (is_ne) { DOK(b, lim, w |= (UJ)(xp[i+b] != yp[i+b]) << b); }
                  else       { DOK(b, lim, w |= (UJ)(xp[i+b] == yp[i+b]) << b); }
                  dst[i >> 6] = w;
                }
              });
              default: break;
            }
            #undef APL_SWAR_EQNE
            out->owner->range_known = 1; out->owner->lo = 0; out->owner->hi = 1;
            R APL_OK;
          }
          /* Typed contiguous/scalar fast loop: branchless bit accumulation. */
          #define APL_CMP_BIT_LOOP(T) do { \
            const T *xp = (const T *)(x->owner->data + x->origin); \
            const T *yp = (const T *)(y->owner->data + y->origin); \
            T x0 = xs ? xp[0] : 0, y0 = ys ? yp[0] : 0; \
            for (UJ i = 0; i < tot; i += 64) { \
              UJ w = 0, lim = (tot - i < 64) ? (tot - i) : 64; \
              SW(prim) { \
                CS(APL_P_EQ, DOK(b, lim, w |= (UJ)((xs?x0:xp[i+b]) == (ys?y0:yp[i+b])) << b)); \
                CS(APL_P_NE, DOK(b, lim, w |= (UJ)((xs?x0:xp[i+b]) != (ys?y0:yp[i+b])) << b)); \
                CS(APL_P_LT, DOK(b, lim, w |= (UJ)((xs?x0:xp[i+b]) <  (ys?y0:yp[i+b])) << b)); \
                CS(APL_P_LE, DOK(b, lim, w |= (UJ)((xs?x0:xp[i+b]) <= (ys?y0:yp[i+b])) << b)); \
                CS(APL_P_GT, DOK(b, lim, w |= (UJ)((xs?x0:xp[i+b]) >  (ys?y0:yp[i+b])) << b)); \
                CS(APL_P_GE, DOK(b, lim, w |= (UJ)((xs?x0:xp[i+b]) >= (ys?y0:yp[i+b])) << b)); \
                default: break; \
              } \
              dst[i >> 6] = w; \
            } \
          } while (0)
          SW(x->elem) {
            CS(APL_BOOL, APL_CMP_BIT_LOOP(B));
            CS(APL_I8,   APL_CMP_BIT_LOOP(I8));
            CS(APL_I16,  APL_CMP_BIT_LOOP(H));
            CS(APL_I32,  APL_CMP_BIT_LOOP(W));
            CS(APL_I64,  APL_CMP_BIT_LOOP(J));
            default: break;
          }
          #undef APL_CMP_BIT_LOOP
        } else if ((xs && y->elem != APL_BIT && y->contiguous) ||
                   (ys && x->elem != APL_BIT && x->contiguous)) {
          /* Scalar vs contiguous narrow int (e.g. `0 = 3 | ⍳4096`, `n = 3`). */
          const AplArray *vec = xs ? y : x;
          J sv = apl_read_i64_at(xs ? x : y, (xs ? x : y)->origin);
          B p2 = xs ? prim
                    : (prim == APL_P_LT ? APL_P_GT : prim == APL_P_LE ? APL_P_GE
                     : prim == APL_P_GT ? APL_P_LT : prim == APL_P_GE ? APL_P_LE : prim);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
          /* SWAR 8-byte equality/inequality pack for APL_I8 (`n = 3`, `n = 2`):
           * compares 8 signed bytes in parallel and packs all 8 bits via one mul! */
          if (vec->elem == APL_I8 && (p2 == APL_P_EQ || p2 == APL_P_NE)) {
            const I8 *vp = (const I8 *)(vec->owner->data + vec->origin);
            bool is_ne = (p2 == APL_P_NE);
            if (sv < INT8_MIN || sv > INT8_MAX) {
              UJ nw = apl_bit_words(tot), fill = is_ne ? ~UINT64_C(0) : 0u;
              DO(nw, dst[i] = fill);
              if (nw && (tot & 63u)) dst[nw - 1] &= (UINT64_C(1) << (tot & 63u)) - 1u;
            } else {
              UJ splat = UINT64_C(0x0101010101010101) * (B)(I8)sv;
              for (UJ i = 0; i < tot; i += 64) {
                UJ w = 0, lim = (tot - i < 64) ? (tot - i) : 64, b = 0;
                for (; b + 8 <= lim; b += 8) {
                  UJ v; memcpy(&v, vp + i + b, 8);
                  UJ diff = v ^ splat;
                  /* Borrow/carry-free per-byte zero test: max (0x7F+0x7F)=0xFE never carries across lanes. */
                  UJ nz = ((diff & UINT64_C(0x7F7F7F7F7F7F7F7F)) + UINT64_C(0x7F7F7F7F7F7F7F7F)) | diff;
                  UJ eq80 = ~nz & UINT64_C(0x8080808080808080);
                  UJ m8 = ((eq80 >> 7) * UINT64_C(0x0102040810204080)) >> 56;
                  if (is_ne) m8 ^= 0xFFu;
                  w |= m8 << b;
                }
                for (; b < lim; ++b)
                  if (is_ne ? ((J)vp[i+b] != sv) : ((J)vp[i+b] == sv)) w |= UINT64_C(1) << b;
                dst[i >> 6] = w;
              }
            }
            out->owner->range_known = 1; out->owner->lo = 0; out->owner->hi = 1;
            R APL_OK;
          }
#endif
          #define APL_SCMP_BIT_LOOP(T) do { \
            const T *vp = (const T *)(vec->owner->data + vec->origin); \
            for (UJ i = 0; i < tot; i += 64) { \
              UJ w = 0, lim = (tot - i < 64) ? (tot - i) : 64; \
              SW(p2) { \
                CS(APL_P_EQ, DOK(b, lim, w |= (UJ)(sv == (J)vp[i+b]) << b)); \
                CS(APL_P_NE, DOK(b, lim, w |= (UJ)(sv != (J)vp[i+b]) << b)); \
                CS(APL_P_LT, DOK(b, lim, w |= (UJ)(sv <  (J)vp[i+b]) << b)); \
                CS(APL_P_LE, DOK(b, lim, w |= (UJ)(sv <= (J)vp[i+b]) << b)); \
                CS(APL_P_GT, DOK(b, lim, w |= (UJ)(sv >  (J)vp[i+b]) << b)); \
                CS(APL_P_GE, DOK(b, lim, w |= (UJ)(sv >= (J)vp[i+b]) << b)); \
                default: break; \
              } \
              dst[i >> 6] = w; \
            } \
          } while (0)
          SW(vec->elem) {
            CS(APL_BOOL, APL_SCMP_BIT_LOOP(B));
            CS(APL_I8,   APL_SCMP_BIT_LOOP(I8));
            CS(APL_I16,  APL_SCMP_BIT_LOOP(H));
            CS(APL_I32,  APL_SCMP_BIT_LOOP(W));
            CS(APL_I64,  APL_SCMP_BIT_LOOP(J));
            default: break;
          }
          #undef APL_SCMP_BIT_LOOP
        } else {
          for (UJ i = 0; i < tot; i += 64) {
            UJ w = 0, lim = (tot - i < 64) ? (tot - i) : 64;
            DOK(b, lim, {
              J vx = apl_read_i64_at(x, APL_OFF_BCAST(x, xs, i + b));
              J vy = apl_read_i64_at(y, APL_OFF_BCAST(y, ys, i + b));
              if (scalar_cmp_i64(prim, vx, vy)) w |= UINT64_C(1) << b;
            });
            dst[i >> 6] = w;
          }
        }
        out->owner->range_known = 1; out->owner->lo = 0; out->owner->hi = 1;
        R APL_OK;
      }
    }
    TRY(apl_alloc(ctx, APL_BOOL, rank, ext, out));
    if (x->elem == APL_BIGF || y->elem == APL_BIGF) {
      uint32_t prec = ctx->bigf_prec;
      DO(out->count, {
        AplBigFloat *bx = apl_read_bigf_at(x, APL_OFF_BCAST(x, xs, i), prec);
        AplBigFloat *by = apl_read_bigf_at(y, APL_OFF_BCAST(y, ys, i), prec);
        bool eq = (bx && by) ? apl_bigf_ct_eq(bx, by, ctx->ct) : false;
        int c = (bx && by) ? apl_bigf_cmp(bx, by) : 0;
        apl_bigf_release(bx); apl_bigf_release(by);
        bool b = (prim == APL_P_EQ) ? eq : (prim == APL_P_NE) ? !eq
               : (prim == APL_P_LT) ? (c < 0 && !eq) : (prim == APL_P_LE) ? (c <= 0 || eq)
               : (prim == APL_P_GT) ? (c > 0 && !eq) : (c >= 0 || eq);
        PTR_BOOL(out)[i] = b ? 1u : 0u;
      });
    } else if ((x->elem == APL_BIG || y->elem == APL_BIG) &&
               x->elem != APL_F64 && y->elem != APL_F64) {
      DO(out->count, {
        AplBig *bx = apl_read_big_at(x, APL_OFF_BCAST(x, xs, i));
        AplBig *by = apl_read_big_at(y, APL_OFF_BCAST(y, ys, i));
        int c = apl_big_cmp(bx, by);
        apl_big_release(bx); apl_big_release(by);
        bool b = (prim == APL_P_LT) ? (c < 0) : (prim == APL_P_LE) ? (c <= 0)
               : (prim == APL_P_EQ) ? (c == 0) : (prim == APL_P_GE) ? (c >= 0)
               : (prim == APL_P_GT) ? (c > 0) : (c != 0);
        PTR_BOOL(out)[i] = b ? 1u : 0u;
      });
    } else {
      bool use_f64 = (x->elem == APL_F64 || y->elem == APL_F64);
      DO(out->count, {
        int64_t ox = APL_OFF_BCAST(x, xs, i);
        int64_t oy = APL_OFF_BCAST(y, ys, i);
        bool b = use_f64 ? scalar_cmp_f64(prim, apl_read_f64_at(x, ox), apl_read_f64_at(y, oy), ctx->ct)
                         : scalar_cmp_i64(prim, apl_read_i64_at(x, ox), apl_read_i64_at(y, oy));
        PTR_BOOL(out)[i] = b ? 1u : 0u;
      });
    }
    apl_update_i64_range(out);
    return APL_OK;
  }

  CHECK(x->elem != APL_CHAR && y->elem != APL_CHAR, APL_ERR_DOMAIN,
        "DOMAIN ERROR: numeric operation on character array");

  if (is_logic_prim(prim)) {
    /* Fast 64-bit word-at-a-time boolean AND/OR for 1-bit packed APL_BIT arrays. */
    UJ tot = 1; DO(rank, tot *= ext[i]);
    if (tot >= 64 && IS_BOOL(x->elem) && IS_BOOL(y->elem)) {
      bool fast_bit = (x->elem == APL_BIT && y->elem == APL_BIT &&
                       !xs && !ys && x->contiguous && y->contiguous &&
                       (x->origin & 63) == 0 && (y->origin & 63) == 0);
      const UJ *xw = fast_bit ? (PTR_BIT(x) + (x->origin >> 6)) : NULL;
      const UJ *yw = fast_bit ? (PTR_BIT(y) + (y->origin >> 6)) : NULL;
      AplArray *rc = NULL;
      if (fast_bit) {
        if (reuse_x && IS_OWNED(reuse_x)) rc = reuse_x;
        else if (reuse_y && IS_OWNED(reuse_y)) rc = reuse_y;
      }
      TRY(apl_alloc_reuse(ctx, APL_BIT, rank, ext, rc, out));
      UJ *dst = PTR_BIT(out);
      if (fast_bit) {
        UJ nw = apl_bit_words(tot);
        if (prim == APL_P_AND) DO(nw, dst[i] = xw[i] & yw[i]);
        else                   DO(nw, dst[i] = xw[i] | yw[i]);
      } else {
        for (UJ i = 0; i < tot; i += 64) {
          UJ w = 0, lim = (tot - i < 64) ? (tot - i) : 64;
          DOK(b, lim, {
            J bx = apl_read_i64_at(x, APL_OFF_BCAST(x, xs, i + b));
            J by = apl_read_i64_at(y, APL_OFF_BCAST(y, ys, i + b));
            if (prim == APL_P_AND ? (bx & by) : (bx | by)) w |= UINT64_C(1) << b;
          });
          dst[i >> 6] = w;
        }
      }
      out->owner->range_known = 1; out->owner->lo = 0; out->owner->hi = 1;
      R APL_OK;
    }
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

  if (x->elem == APL_BIGF || y->elem == APL_BIGF)
    return eval_bigf_dyad(ctx, prim, rank, ext, x, xs, y, ys, out);

  /* Exact arbitrary-precision integer arithmetic when either arg is APL_BIG. */
  bool both_int = IS_EXACT_INT(x->elem) && IS_EXACT_INT(y->elem);
  if (both_int && (x->elem == APL_BIG || y->elem == APL_BIG)) {
    if (prim == APL_P_DIV)
      return eval_big_div(ctx, rank, ext, x, xs, y, ys, out);
    if (prim == APL_P_ADD || prim == APL_P_SUB || prim == APL_P_MUL ||
        prim == APL_P_MIN || prim == APL_P_MAX || prim == APL_P_MOD ||
        prim == APL_P_POW) {
      bool ok_pow = true;
      if (prim == APL_P_POW) {
        DO(ys ? 1 : y->count, {
          AplBig *by = apl_read_big_at(y, APL_OFF_BCAST(y, ys, i));
          if (by->neg) ok_pow = false;
          apl_big_release(by);
          if (!ok_pow) break;
        });
      }
      if (ok_pow) return eval_big_dyad(ctx, prim, rank, ext, x, xs, y, ys, out);
    }
  }
  /* Mixed APL_BIG with F64 promotes to high-precision APL_BIGF when auto_bignum is on. */
  if (ctx->auto_bignum && (x->elem == APL_BIG || y->elem == APL_BIG) &&
      (prim == APL_P_ADD || prim == APL_P_SUB || prim == APL_P_MUL ||
       prim == APL_P_DIV || prim == APL_P_MIN || prim == APL_P_MAX))
    return eval_bigf_dyad(ctx, prim, rank, ext, x, xs, y, ys, out);

  /* Integer power `I64 ⋆ non-negative I64` promotes to exact APL_BIG on overflow! */
  if (ctx->auto_bignum && prim == APL_P_POW &&
      IS_INT(x->elem) && IS_INT(y->elem)) {
    bool all_nonneg_int = true, needs_big = false;
    uint64_t total = 1;
    DO(rank, total *= ext[i]);
    DO(total, {
      int64_t vx = apl_read_i64_at(x, APL_OFF_BCAST(x, xs, i));
      int64_t vy = apl_read_i64_at(y, APL_OFF_BCAST(y, ys, i));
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

  bool try_i64 = IS_INT(x->elem) && IS_INT(y->elem) &&
                 (prim == APL_P_ADD || prim == APL_P_SUB || prim == APL_P_MUL ||
                  prim == APL_P_MIN || prim == APL_P_MAX || prim == APL_P_MOD);
  if (try_i64) {
    /* Interval check: if bounds prove overflow-free, enable narrow I8/I16/I32
     * allocation and refcount-1 in-place reuse when output width matches. */
    bool proven_safe = (prim == APL_P_MIN || prim == APL_P_MAX || prim == APL_P_MOD);
    bool have_range = false;
    J rlo = 0, rhi = 0;
    if (x->owner && y->owner && x->owner->range_known && y->owner->range_known) {
      J xl = x->owner->lo, xh = x->owner->hi, yl = y->owner->lo, yh = y->owner->hi;
      if (prim == APL_P_ADD)      { proven_safe = have_range = apl_interval_add(xl, xh, yl, yh, &rlo, &rhi); }
      else if (prim == APL_P_SUB) { proven_safe = have_range = apl_interval_sub(xl, xh, yl, yh, &rlo, &rhi); }
      else if (prim == APL_P_MUL) { proven_safe = have_range = apl_interval_mul(xl, xh, yl, yh, &rlo, &rhi); }
      else if (prim == APL_P_MIN) { have_range = true; rlo = MIN2(xl, yl); rhi = MIN2(xh, yh); }
      else if (prim == APL_P_MAX) { have_range = true; rlo = MAX2(xl, yl); rhi = MAX2(xh, yh); }
    }
    if (prim == APL_P_MOD && xs) {
      J d = apl_read_i64_at(x, x->origin);
      if (d > 0) { have_range = true; rlo = 0; rhi = d - 1; }
    }
    UJ tot = 1; DO(rank, tot *= ext[i]);
    B out_elem = (proven_safe && have_range && tot >= 64)
                     ? apl_narrow_int_elem(rlo, rhi, tot) : APL_I64;
    AplArray *rcand = NULL;
    if (proven_safe) {
      if (!xs && reuse_x && x->elem == out_elem && IS_OWNED(reuse_x)) rcand = reuse_x;
      else if (!ys && reuse_y && y->elem == out_elem && IS_OWNED(reuse_y)) rcand = reuse_y;
    }
    bool reuse_xi = (rcand != NULL && rcand == reuse_x);
    bool reuse_yi = (rcand != NULL && rcand == reuse_y);
    TRY(apl_alloc_reuse(ctx, out_elem, rank, ext, rcand, out));
    if (tot == 0) R APL_OK;
    /* Fast scalar-modulus path `d | vec` for positive `d` on contiguous ints. */
    if (prim == APL_P_MOD && xs && !ys && y->contiguous && y->elem != APL_BIT &&
        !reuse_yi && have_range && rhi >= 0) {
      UJ ud = (UJ)(rhi + 1);
      bool nonneg = (y->owner && y->owner->range_known && y->owner->lo >= 0);
      J vlo = INT64_MAX, vhi = INT64_MIN;
      #define APL_MOD_FAST(DT, ST) do { \
        DT *dp = (DT *)out->owner->data; \
        const ST *sp = (const ST *)(y->owner->data + y->origin); \
        if (nonneg) { \
          DO(tot, { J r = (J)((UJ)(J)sp[i] % ud); dp[i] = (DT)r; if (r < vlo) vlo = r; if (r > vhi) vhi = r; }); \
        } else { \
          J sd = (J)ud; \
          DO(tot, { J r = (J)sp[i] % sd; if (r < 0) r += sd; dp[i] = (DT)r; if (r < vlo) vlo = r; if (r > vhi) vhi = r; }); \
        } \
      } while (0)
      #define APL_MOD_DISP(DT) do { \
        SW(y->elem) { \
          CS(APL_BOOL, APL_MOD_FAST(DT, B)); \
          CS(APL_I8,   APL_MOD_FAST(DT, I8)); \
          CS(APL_I16,  APL_MOD_FAST(DT, H)); \
          CS(APL_I32,  APL_MOD_FAST(DT, W)); \
          CS(APL_I64,  APL_MOD_FAST(DT, J)); \
          default: break; \
        } \
      } while (0)
      SW(out_elem) {
        CS(APL_I8,  APL_MOD_DISP(I8));
        CS(APL_I16, APL_MOD_DISP(H));
        CS(APL_I32, APL_MOD_DISP(W));
        CS(APL_I64, APL_MOD_DISP(J));
        default: break;
      }
      #undef APL_MOD_DISP
      #undef APL_MOD_FAST
      if (tot > 0) { out->owner->range_known = 1; out->owner->lo = vlo; out->owner->hi = vhi; }
      R APL_OK;
    }
    /* Fast proven-safe contiguous same-width ADD/SUB for narrow ints (`(1↓idx)-(¯1↓idx)`). */
    if (proven_safe && !xs && !ys && !reuse_xi && !reuse_yi &&
        x->contiguous && y->contiguous && x->elem == y->elem && x->elem == out_elem &&
        x->elem >= APL_I8 && x->elem <= APL_I64 &&
        (prim == APL_P_ADD || prim == APL_P_SUB)) {
      #define APL_FAST_ADDSUB(T) do { \
        const T *xp = (const T *)(x->owner->data + x->origin); \
        const T *yp = (const T *)(y->owner->data + y->origin); \
        T *dp = (T *)out->owner->data; \
        if (prim == APL_P_ADD) { DO(tot, dp[i] = (T)((J)xp[i] + (J)yp[i])); } \
        else                   { DO(tot, dp[i] = (T)((J)xp[i] - (J)yp[i])); } \
      } while (0)
      SW(out_elem) {
        CS(APL_I8,  APL_FAST_ADDSUB(I8));
        CS(APL_I16, APL_FAST_ADDSUB(H));
        CS(APL_I32, APL_FAST_ADDSUB(W));
        CS(APL_I64, APL_FAST_ADDSUB(J));
        default: break;
      }
      #undef APL_FAST_ADDSUB
      if (have_range) { out->owner->range_known = 1; out->owner->lo = rlo; out->owner->hi = rhi; }
      else apl_update_i64_range(out);
      R APL_OK;
    }
    bool overflowed = false;
    if (out_elem == APL_I64) {
      int64_t *dst = PTR_I64(out);
      DO(out->count, {
        int64_t vx = reuse_xi ? dst[i] : apl_read_i64_at(x, APL_OFF_BCAST(x, xs, i));
        int64_t vy = reuse_yi ? dst[i] : apl_read_i64_at(y, APL_OFF_BCAST(y, ys, i));
        if (!checked_i64_dyad(prim, vx, vy, &dst[i])) { overflowed = true; break; }
      });
    } else {
      DO(out->count, {
        J vx = reuse_xi ? apl_read_i64_at(out, (J)(i * apl_elem_size(out_elem)))
                        : apl_read_i64_at(x, APL_OFF_BCAST(x, xs, i));
        J vy = reuse_yi ? apl_read_i64_at(out, (J)(i * apl_elem_size(out_elem)))
                        : apl_read_i64_at(y, APL_OFF_BCAST(y, ys, i));
        J res = 0;
        if (!checked_i64_dyad(prim, vx, vy, &res)) { overflowed = true; break; }
        apl_write_i64_at(out, i, res);
      });
    }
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
      double vx = apl_read_f64_at(x, APL_OFF_BCAST(x, xs, i));
      double vy = apl_read_f64_at(y, APL_OFF_BCAST(y, ys, i));
      if (vx < 0.0 && floor(vy) != vy) { needs_c128 = true; break; }
    });
    if (needs_c128) return eval_c128_dyad(ctx, prim, rank, ext, x, xs, y, ys, out);
  }

  /* Refcount-1 in-place reuse on F64 when op cannot overflow to BIGF (min/max)
   * or when auto_bignum is off; otherwise allocate from O(1) pool so F64->BIGF
   * overflow promotion can replay cleanly from untouched inputs. */
  bool f64_safe_inplace = (prim == APL_P_MIN || prim == APL_P_MAX || !ctx->auto_bignum);
  AplArray *fcand = NULL;
  if (f64_safe_inplace) {
    if (!xs && reuse_x && x->elem == APL_F64 && IS_OWNED(reuse_x)) fcand = reuse_x;
    else if (!ys && reuse_y && y->elem == APL_F64 && IS_OWNED(reuse_y)) fcand = reuse_y;
  }
  bool reuse_fx = (fcand != NULL && fcand == reuse_x);
  bool reuse_fy = (fcand != NULL && fcand == reuse_y);
  TRY(apl_alloc_reuse(ctx, APL_F64, rank, ext, fcand, out));
  double *dst = PTR_F64(out);
  bool f64_overflow = false;
  uint32_t max_exp = 0;
  DO(out->count, {
    double vx = reuse_fx ? dst[i] : apl_read_f64_at(x, APL_OFF_BCAST(x, xs, i));
    double vy = reuse_fy ? dst[i] : apl_read_f64_at(y, APL_OFF_BCAST(y, ys, i));
    AplStatus st = scalar_dyad_f64(ctx, prim, vx, vy, &dst[i]);
    if (st != APL_OK) {
      /* Promote finite-input F64 overflow (`1e308 * 10`, `2.0 ** 2000`) to BIGF! */
      if (ctx->auto_bignum && isfinite(vx) && isfinite(vy) &&
          !(prim == APL_P_DIV && vy == 0.0) &&
          (prim == APL_P_ADD || prim == APL_P_SUB || prim == APL_P_MUL ||
           prim == APL_P_DIV || prim == APL_P_POW)) {
        f64_overflow = true;
        break;
      }
      apl_release(out);
      return st;
    }
    uint64_t bits;
    memcpy(&bits, &dst[i], sizeof bits);
    uint32_t b = (uint32_t)((bits >> 52) & 2047u);
    if (b > max_exp) max_exp = b;
  });
  if (f64_overflow) {
    apl_release(out);
    ctx->err[0] = 0;
    return eval_bigf_dyad(ctx, prim, rank, ext, x, xs, y, ys, out);
  }
  /* Cache the owner-wide finite magnitude exponent in O(1) so downstream JIT
   * maps (e.g. `2.5×x+y` on `x←0.5+⍳N`) prove finiteness without an in-loop
   * NaN/Inf accumulator or extra input scan. */
  if (max_exp < 2047u)
    apl_f64_set_bound(out, max_exp > 1022u ? (int)max_exp - 1022 : 0);
  return APL_OK;
}

static AplStatus eval_scalar_dyad(AplCtx *ctx, uint8_t prim, const AplArray *x,
                                  const AplArray *y, AplArray *out) {
  return eval_scalar_dyad_ex(ctx, prim, x, NULL, y, NULL, out);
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
    *out = AT_BOX(a, off);
    apl_retain(out);
    return APL_OK;
  }
  if (a->elem == APL_CHAR) return apl_scalar_char(ctx, AT_CHAR(a, off), out);
  if (a->elem == APL_C128) return apl_scalar_c128(ctx, apl_read_c128_at(a, off), out);
  if (a->elem == APL_BIG) {
    AplBig *b = apl_read_big_at(a, off);
    AplStatus st = apl_scalar_big(ctx, b, out);
    apl_big_release(b);
    return st;
  }
  if (a->elem == APL_BIGF) {
    AplBigFloat *bf = apl_read_bigf_at(a, off, ctx->bigf_prec);
    AplStatus st = apl_scalar_bigf(ctx, bf, out);
    apl_bigf_release(bf);
    return st;
  }
  if (a->elem == APL_F64) return apl_scalar_f64(ctx, apl_read_f64_at(a, off), out);
  if (IS_BOOL(a->elem)) return apl_scalar_bool(ctx, (uint8_t)apl_read_i64_at(a, off), out);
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
  bool any_c128 = false, any_bigf = false, any_f64 = false, any_big = false, any_i64 = false;
  DO(count, {
    const AplArray *it = &items[i];
    if (it->rank != 0 || it->elem == APL_BOX) { all_simple_scalar = false; break; }
    if (it->elem == APL_CHAR) any_char = true;
    else {
      any_num = true;
      if (it->elem == APL_C128) any_c128 = true;
      else if (it->elem == APL_BIGF) any_bigf = true;
      else if (it->elem == APL_F64) any_f64 = true;
      else if (it->elem == APL_BIG) any_big = true;
      else if (IS_INT(it->elem) && !IS_BOOL(it->elem)) any_i64 = true;
    }
  });
  if (all_simple_scalar && !(any_char && any_num)) {
    uint8_t elem = any_char ? APL_CHAR
                 : any_c128 ? APL_C128
                 : (any_bigf || (any_big && any_f64)) ? APL_BIGF
                 : any_f64  ? APL_F64
                 : any_big  ? APL_BIG
                 : any_i64  ? APL_I64 : APL_BOOL;
    TRY(apl_alloc(ctx, elem, rank, ext, out));
    DO(count, {
      const AplArray *it = &items[i];
      if (elem == APL_CHAR)      PTR_CHAR(out)[i] = AT_CHAR(it, it->origin);
      else if (elem == APL_C128) PTR_C128(out)[i] = apl_read_c128_at(it, it->origin);
      else if (elem == APL_BIGF) PTR_BIGF(out)[i] = apl_read_bigf_at(it, it->origin, ctx->bigf_prec);
      else if (elem == APL_F64)  PTR_F64(out)[i]  = apl_read_f64_at(it, it->origin);
      else if (elem == APL_BIG)  PTR_BIG(out)[i]  = apl_read_big_at(it, it->origin);
      else if (elem == APL_I64)  PTR_I64(out)[i]  = apl_read_i64_at(it, it->origin);
      else                       PTR_BOOL(out)[i] = (uint8_t)apl_read_i64_at(it, it->origin);
    });
    apl_update_i64_range(out);
    return APL_OK;
  }
  TRY(apl_alloc(ctx, APL_BOX, rank, ext, out));
  AplArray *dst = PTR_BOX(out);
  DO(count, {
    dst[i] = items[i];
    apl_retain(&dst[i]);
  });
  return apl_squeeze(ctx, out);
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

/* A renamed primitive remains the same operation. Resolve only bare names,
 * never a dfn or train: e.g. (+∘⊢)/ is not the primitive +/ special case. */
static uint8_t reduction_primitive(AplCtx *ctx, const AplAst *ast, AplExprId id) {
  for (unsigned depth = 0; depth < 32 && id && id < ast->len; ++depth) {
    const AplNode *n = &ast->nodes[id];
    if (n->kind == APL_N_PRIM) return n->prim;
    if (n->kind != APL_N_VAR) break;
    AplBinding *b = apl_lookup_var(ctx, n->name, n->name_hash);
    if (!b || !b->is_func) break;
    ast = &b->fn_ast; id = b->fn_root;
  }
  return APL_P_NONE;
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

  uint8_t prim = reduction_primitive(ctx, ast, fn_id);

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
    for (uint64_t o = 0; o < outer; ++o)
      for (uint64_t j = 0; j < inner; ++j) {
        uint64_t src_off = apl_linear_to_offset(y, o * inner + j);
        apl_copy_at(out, o * inner + j, y, (J)src_off);
      }
    apl_update_i64_range(out);
    return APL_OK;
  }

  /* Fast 64-bit word reduction on contiguous 1-bit APL_BIT vectors (`+/`, `∨/`, `∧/`). */
  if (y->elem == APL_BIT && y->rank == 1 && y->contiguous && (y->origin & 63) == 0 &&
      (prim == APL_P_ADD || prim == APL_P_OR || prim == APL_P_AND)) {
    const UJ *sw = PTR_BIT(y) + (y->origin >> 6);
    UJ n = y->count, nw = apl_bit_words(n);
    UJ tail_mask = (n & 63) ? ((UINT64_C(1) << (n & 63)) - 1) : ~UINT64_C(0);
    if (prim == APL_P_ADD) {
      J s = 0;
      DO(nw, { UJ w = (i + 1 == nw) ? (sw[i] & tail_mask) : sw[i]; s += (J)__builtin_popcountll(w); });
      R apl_scalar_i64(ctx, s, out);
    }
    if (prim == APL_P_OR) {
      DO(nw, { UJ w = (i + 1 == nw) ? (sw[i] & tail_mask) : sw[i]; if (w) R apl_scalar_bool(ctx, 1, out); });
      R apl_scalar_bool(ctx, 0, out);
    }
    DO(nw, {
      UJ exp = (i + 1 == nw) ? tail_mask : ~UINT64_C(0);
      if ((sw[i] & exp) != exp) R apl_scalar_bool(ctx, 0, out);
    });
    R apl_scalar_bool(ctx, 1, out);
  }

  /* Balanced binary-splitting product tree for `×/` on integer vectors:
   * tries exact I64 first and, on overflow with auto_bignum, switches to
   * O(M(n) log n) Karatsuba product-tree multiplication (`×/⍳100000` in ~30ms). */
  if (prim == APL_P_MUL && y->rank == 1 && IS_INT(y->elem) && rlen >= 32 && ctx->auto_bignum) {
    J iprod = 1;
    bool ov = false;
    for (uint64_t i = 0; i < rlen; ++i) {
      J v = apl_read_i64_at(y, (J)apl_linear_to_offset(y, i));
      if (v == 0) return apl_scalar_i64(ctx, 0, out);
      if (!ov && ckd_mul(&iprod, iprod, v)) ov = true;
    }
    if (!ov) return apl_scalar_i64(ctx, iprod, out);
    /* Iterative bottom-up balanced product tree over chunks of up to 16 elems. */
    size_t nleaves = (size_t)((rlen + 15u) / 16u);
    AplBig **tree = (AplBig **)calloc(nleaves, sizeof(AplBig *));
    if (!tree) return apl_set_err(ctx, APL_ERR_OOM, "WS FULL: bignum product tree OOM");
    bool ok = true;
    for (size_t bi = 0; bi < nleaves && ok; ++bi) {
      uint64_t lo = (uint64_t)bi * 16u, hi = lo + 16u < rlen ? lo + 16u : rlen;
      AplBig *acc = apl_big_from_i64(1);
      if (!acc) { ok = false; break; }
      for (uint64_t k = lo; k < hi; ++k) {
        J v = apl_read_i64_at(y, (J)apl_linear_to_offset(y, k));
        AplBig *bv = apl_big_from_i64(v);
        AplBig *nx = bv ? apl_big_mul(acc, bv) : NULL;
        apl_big_release(bv);
        apl_big_release(acc);
        if (!nx) { acc = NULL; ok = false; break; }
        acc = nx;
      }
      tree[bi] = acc;
    }
    size_t cur = nleaves;
    while (ok && cur > 1) {
      size_t w = 0;
      for (size_t i = 0; i < cur; i += 2) {
        if (i + 1 < cur) {
          AplBig *p = apl_big_mul(tree[i], tree[i + 1]);
          apl_big_release(tree[i]);
          apl_big_release(tree[i + 1]);
          tree[i] = tree[i + 1] = NULL;
          if (!p) { ok = false; break; }
          tree[w++] = p;
        } else {
          tree[w++] = tree[i];
          tree[i] = NULL;
        }
      }
      cur = w;
    }
    if (!ok) {
      for (size_t i = 0; i < nleaves; ++i) apl_big_release(tree[i]);
      free(tree);
      return apl_big_oom_err(ctx);
    }
    AplStatus st = apl_scalar_big(ctx, tree[0], out);
    apl_big_release(tree[0]);
    free(tree);
    return st;
  }

  /* Dyalog specifies a left fold for primitive sums/products of simple
   * vectors. All other cases here retain the existing right fold. */
  bool left = apl_ordered_vector_fold(ctx) && y->rank == 1 &&
              y->elem != APL_BOX && y->elem != APL_CHAR &&
              (prim == APL_P_ADD || prim == APL_P_MUL);
  /* A held, contiguous F64 vector needs no per-element array allocation or
   * scalar dispatch. Seed with the first value (including -0.0). If overflow
   * produced a nonfinite, replay via the usual promotion/error rules. */
  if (left && y->elem == APL_F64 && y->contiguous) {
    const double *v = (const double *)(y->owner->data + y->origin);
    double acc = v[0];
    if (prim == APL_P_ADD) { for (uint64_t i = 1; i < rlen; ++i) acc += v[i]; }
    else                   { for (uint64_t i = 1; i < rlen; ++i) acc *= v[i]; }
    if (isfinite(acc)) return apl_scalar_f64(ctx, acc, out);
  }
  AplArray *cell_res = (AplArray *)calloc((size_t)ncells, sizeof(AplArray));
  if (!cell_res) return apl_set_err(ctx, APL_ERR_OOM, "WS FULL");
  for (uint64_t o = 0; o < outer; ++o) {
    for (uint64_t j = 0; j < inner; ++j) {
      uint64_t ci = o * inner + j;
      uint64_t seed = (o * rlen + (left ? 0 : rlen - 1)) * inner + j;
      AplArray acc;
      AplStatus st = read_scalar_elem(ctx, y, (int64_t)apl_linear_to_offset(y, seed), &acc);
      if (st != APL_OK) {
        for (uint64_t k = 0; k < ci; ++k) apl_release(&cell_res[k]);
        free(cell_res);
        return st;
      }
      for (uint64_t k = 1; k < rlen; ++k) {
        uint64_t r = left ? k : rlen - 1 - k;
        uint64_t lin = (o * rlen + r) * inner + j;
        AplArray lhs = {0}, next;
        st = read_scalar_elem(ctx, y, (int64_t)apl_linear_to_offset(y, lin), &lhs);
        if (st == APL_OK) st = apply_dyad(ctx, ast, fn_id, left ? &acc : &lhs, left ? &lhs : &acc, &next);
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
  uint64_t rlen = y->extent[ax], outer = 1, inner = 1;
  DOK(d, (uint64_t)ax, outer *= y->extent[d]);
  DO_RANGE(d, (uint64_t)ax + 1, y->rank, inner *= y->extent[d]);
  uint8_t prim = (ast->nodes[fn_id].kind == APL_N_PRIM) ? ast->nodes[fn_id].prim : APL_P_NONE;
  bool assoc = (prim == APL_P_ADD || prim == APL_P_MUL || prim == APL_P_MIN ||
                prim == APL_P_MAX || prim == APL_P_AND || prim == APL_P_OR);

  AplArray *vals = (AplArray *)calloc((size_t)y->count, sizeof(AplArray));
  CHECK_OOM(vals);
  AplStatus err_st = APL_OK;
  DOK(o, outer, DOK(j, inner, {
    if (assoc) {
      /* O(n) prefix recurrence for associative scans (+, ×, ⌊, ⌈, ∧, ∨). */
      uint64_t lin0 = (o * rlen) * inner + j;
      if ((err_st = read_scalar_elem(ctx, y, APL_OFF(y, lin0), &vals[lin0])) != APL_OK) goto fail_scan;
      DO_RANGE(r, 1, rlen, {
        uint64_t lin = (o * rlen + r) * inner + j;
        AplArray rhs;
        if ((err_st = read_scalar_elem(ctx, y, APL_OFF(y, lin), &rhs)) != APL_OK) goto fail_scan;
        err_st = apply_dyad(ctx, ast, fn_id, &vals[lin - inner], &rhs, &vals[lin]);
        REL(rhs);
        if (err_st != APL_OK) goto fail_scan;
      });
    } else {
      /* Exact Dyalog right-fold over each prefix [0..r] for non-associative ops (-, ÷). */
      DOK(r, rlen, {
        uint64_t lin_r = (o * rlen + r) * inner + j;
        AplArray acc;
        if ((err_st = read_scalar_elem(ctx, y, APL_OFF(y, lin_r), &acc)) != APL_OK) goto fail_scan;
        DO_REV(r, {
          AplArray lhs, next;
          err_st = read_scalar_elem(ctx, y, APL_OFF(y, (o * rlen + i) * inner + j), &lhs);
          if (err_st == APL_OK) err_st = apply_dyad(ctx, ast, fn_id, &lhs, &acc, &next);
          REL2(lhs, acc);
          if (err_st != APL_OK) goto fail_scan;
          acc = next;
        });
        vals[lin_r] = acc;
      });
    }
  }));
  err_st = pack_elements_to_array(ctx, y->rank, y->extent, vals, y->count, out);
fail_scan:
  DO(y->count, REL(vals[i]));
  free(vals);
  return err_st;
}

/* ---- Dyalog outer product (`A ∘.f B`) & inner product (`A f.g B`) ---- */

static AplStatus eval_outer(AplCtx *ctx, const AplAst *ast, AplExprId g_id,
                            const AplArray *x, const AplArray *y, AplArray *out) {
  CHECK((unsigned)x->rank + (unsigned)y->rank <= APL_MAX_RANK,
        APL_ERR_LIMIT, "RANK LIMIT: outer product rank exceeds %u", APL_MAX_RANK);
  uint8_t orank = x->rank + y->rank;
  uint64_t oext[APL_MAX_RANK];
  FOR_RANK(x, oext[d] = x->extent[d]);
  FOR_RANK(y, oext[x->rank + d] = y->extent[d]);
  uint64_t total = x->count * y->count;
  if (total == 0) return apl_alloc(ctx, MAX2(x->elem, y->elem), orank, oext, out);

  /* Fast flat numeric outer product (`A ∘.+ B`, `A ∘.× B`, `A ∘.= B`, etc.):
   * writes directly into one output buffer with zero per-element AplArray allocs. */
  const AplNode *gn = &ast->nodes[g_id];
  if (gn->kind == APL_N_PRIM && x->elem <= APL_F64 && y->elem <= APL_F64) {
    B gp = gn->prim;
    if (gp == APL_P_ADD || gp == APL_P_SUB || gp == APL_P_MUL ||
        gp == APL_P_MIN || gp == APL_P_MAX) {
      if (x->elem == APL_F64 || y->elem == APL_F64) {
        TRY(apl_alloc(ctx, APL_F64, orank, oext, out));
        E *dp = PTR_F64(out);
        UJ nx = x->count, ny = y->count;
        if (x->elem == APL_F64 && y->elem == APL_F64 && x->contiguous && y->contiguous) {
          const E *xp = (const E *)(x->owner->data + x->origin);
          const E *yp = (const E *)(y->owner->data + y->origin);
          DO(nx, {
            E xv = xp[i], *row = dp + i * ny;
            SW(gp) {
              CS(APL_P_ADD, DOK(j, ny, row[j] = xv + yp[j]));
              CS(APL_P_SUB, DOK(j, ny, row[j] = xv - yp[j]));
              CS(APL_P_MUL, DOK(j, ny, row[j] = xv * yp[j]));
              CS(APL_P_MIN, DOK(j, ny, row[j] = xv < yp[j] ? xv : yp[j]));
              CS(APL_P_MAX, DOK(j, ny, row[j] = xv > yp[j] ? xv : yp[j]));
              default: break;
            }
          });
        } else {
          DO(nx, {
            E xv = apl_read_f64_at(x, APL_OFF(x, i)), *row = dp + i * ny;
            DOK(j, ny, {
              E yv = apl_read_f64_at(y, APL_OFF(y, j));
              row[j] = gp==APL_P_ADD ? xv+yv : gp==APL_P_SUB ? xv-yv
                     : gp==APL_P_MUL ? xv*yv : gp==APL_P_MIN ? (xv<yv?xv:yv) : (xv>yv?xv:yv);
            });
          });
        }
        DO(total, if (!isfinite(dp[i])) { REL(*out); R apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: non-finite result"); });
        R APL_OK;
      }
    } else if (is_cmp_prim(gp) && x->elem != APL_F64 && y->elem != APL_F64) {
      TRY(apl_alloc(ctx, APL_BOOL, orank, oext, out));
      B *dp = PTR_BOOL(out);
      UJ nx = x->count, ny = y->count;
      DO(nx, {
        J xv = apl_read_i64_at(x, APL_OFF(x, i));
        B *row = dp + i * ny;
        DOK(j, ny, row[j] = (B)scalar_cmp_i64(gp, xv, apl_read_i64_at(y, APL_OFF(y, j))));
      });
      out->owner->range_known = 1; out->owner->lo = 0; out->owner->hi = 1;
      R APL_OK;
    }
  }

  AplArray *vals = (AplArray *)calloc((size_t)total, sizeof(AplArray));
  CHECK_OOM(vals);
  AplStatus st = APL_OK;
  DO(x->count, {
    AplArray lx;
    if ((st = read_scalar_elem(ctx, x, APL_OFF(x, i), &lx)) != APL_OK) break;
    DOK(j, y->count, {
      AplArray ly;
      st = read_scalar_elem(ctx, y, APL_OFF(y, j), &ly);
      if (st == APL_OK) st = apply_dyad(ctx, ast, g_id, &lx, &ly, &vals[i * y->count + j]);
      REL(ly);
      if (st != APL_OK) break;
    });
    REL(lx);
    if (st != APL_OK) break;
  });
  if (st == APL_OK) st = pack_elements_to_array(ctx, orank, oext, vals, total, out);
  DO(total, REL(vals[i]));
  free(vals);
  return st;
}

static AplStatus eval_inner(AplCtx *ctx, const AplAst *ast, AplExprId f_id,
                            AplExprId g_id, const AplArray *x,
                            const AplArray *y, AplArray *out) {
  uint64_t kx = x->rank ? x->extent[x->rank - 1] : 1;
  uint64_t ky = y->rank ? y->extent[0] : 1;
  CHECK_LENGTH(kx == ky || kx == 1 || ky == 1,
               "LENGTH ERROR: inner product %llu != %llu",
               (unsigned long long)kx, (unsigned long long)ky);
  uint64_t K = (kx == 0 || ky == 0) ? 0 : MAX2(kx, ky);
  uint8_t rx = x->rank ? x->rank - 1 : 0, ry = y->rank ? y->rank - 1 : 0;
  CHECK((unsigned)rx + (unsigned)ry <= APL_MAX_RANK,
        APL_ERR_LIMIT, "RANK LIMIT: inner product rank exceeds %u", APL_MAX_RANK);
  uint8_t orank = rx + ry;
  uint64_t oext[APL_MAX_RANK], nx = 1, ny = 1;
  DOK(d, rx, oext[d] = x->extent[d]; nx *= oext[d]);
  DOK(d, ry, oext[rx + d] = y->extent[d + 1]; ny *= oext[rx + d]);
  uint64_t total = nx * ny;
  uint8_t fprim = (ast->nodes[f_id].kind == APL_N_PRIM) ? ast->nodes[f_id].prim : APL_P_NONE;
  if (K == 0) {
    AplArray id_val;
    TRY(reduce_identity(ctx, fprim, MAX2(x->elem, y->elem), &id_val));
    AplStatus st = apl_alloc(ctx, id_val.elem, orank, oext, out);
    if (st == APL_OK && out->count > 0) {
      size_t esz = apl_elem_size(id_val.elem);
      DO(out->count, memcpy(out->owner->data + i * esz, id_val.owner->data, esz));
      apl_update_i64_range(out);
    }
    REL(id_val);
    return st;
  }
  if (total == 0) return apl_alloc(ctx, MAX2(x->elem, y->elem), orank, oext, out);
  AplArray *vals = (AplArray *)calloc((size_t)total, sizeof(AplArray));
  CHECK_OOM(vals);
  AplStatus st = APL_OK;
  DO(nx, DOK(j, ny, {
    AplArray acc; memset(&acc, 0, sizeof acc);
    /* Exact Dyalog right-fold over k = K-1 .. 0. */
    DOK_REV(k, K, {
      AplArray lx, ly, prod;
      st = read_scalar_elem(ctx, x, APL_OFF(x, (kx == 1) ? i : (i * kx + k)), &lx);
      if (st == APL_OK) st = read_scalar_elem(ctx, y, APL_OFF(y, (ky == 1) ? j : (k * ny + j)), &ly);
      if (st == APL_OK) st = apply_dyad(ctx, ast, g_id, &lx, &ly, &prod);
      REL2(lx, ly);
      if (st != APL_OK) { REL(acc); goto fail_inner; }
      if (k == K - 1) {
        acc = prod;
      } else {
        AplArray next;
        st = apply_dyad(ctx, ast, f_id, &prod, &acc, &next);
        REL2(prod, acc);
        if (st != APL_OK) goto fail_inner;
        acc = next;
      }
    });
    vals[i * ny + j] = acc;
  }));
  st = pack_elements_to_array(ctx, orank, oext, vals, total, out);
fail_inner:
  DO(total, REL(vals[i]));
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
      else if (IS_INT(elem))
        apl_write_i64_at(out, dst_i, apl_read_i64_at(&cells[c], off));
      else
        apl_copy_at(out, dst_i, &cells[c], off);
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

/* A speculative matcher can evaluate child expressions before discovering
 * that its kernel is unsuitable, then the ordinary evaluator replays them.
 * Both idiom and JIT entry points use this transitive effect gate. It is not
 * a proof of totality: pure numeric/domain errors still use the ordinary
 * evaluator when the matcher cannot handle them. */
static bool probe_safe_d(AplCtx *ctx, const AplAst *ast, AplExprId id,
                         unsigned depth) {
  if (!id || id >= ast->len || depth > 64) return false;
  const AplNode *n = &ast->nodes[id];
  switch (n->kind) {
  case APL_N_LITERAL:
    return true;
  case APL_N_PRIM:
    /* Native calls may have effects; speculative replay would execute them twice. */
    return n->prim != APL_P_FOREIGN_CALL && n->prim != APL_P_NAME_CLASS && n->prim != APL_P_NAME_LIST;
  case APL_N_DFN_ARG:
    return n->flags < 2;
  case APL_N_VAR: {
    /* Named functions are always resolved in the global function binding.
     * A same-named local must not hide an effectful function from this gate. */
    AplBinding *b = apl_lookup_var(ctx, n->name, n->name_hash);
    if (b && b->is_func)
      return probe_safe_d(ctx, &b->fn_ast, b->fn_root, depth + 1);
    if (ctx->dfn_depth) {
      const AplDfnFrame *fr = &ctx->dfn_stack[ctx->dfn_depth - 1];
      for (uint8_t i = 0; i < fr->nlocals; ++i)
        if (fr->locals[i].hash == n->name_hash &&
            strcmp(fr->locals[i].name, n->name) == 0)
          return !fr->locals[i].is_lazy ||
              probe_safe_d(ctx, fr->locals[i].lazy_ast,
                           fr->locals[i].lazy_expr, depth + 1);
    }
    return b != NULL || strcmp(n->name, "⎕IO") == 0 ||
                        strcmp(n->name, "⎕CT") == 0;
  }
  case APL_N_DERIVED1:
    return probe_safe_d(ctx, ast, n->a, depth + 1);
  case APL_N_DERIVED2:
    /* Outer product carries only the right function operand. */
    return (n->mod == APL_OP_OUTER ||
            probe_safe_d(ctx, ast, n->a, depth + 1)) &&
           probe_safe_d(ctx, ast, n->b, depth + 1);
  case APL_N_STRAND:
    return probe_safe_d(ctx, ast, n->a, depth + 1) &&
           (!n->b || probe_safe_d(ctx, ast, n->b, depth + 1));
  case APL_N_INDEX: case APL_N_TRAIN2: case APL_N_MONAD:
    return probe_safe_d(ctx, ast, n->a, depth + 1) &&
           probe_safe_d(ctx, ast, n->b, depth + 1);
  case APL_N_DYAD: case APL_N_TRAIN3:
    return probe_safe_d(ctx, ast, n->a, depth + 1) &&
           probe_safe_d(ctx, ast, n->b, depth + 1) &&
           probe_safe_d(ctx, ast, n->c, depth + 1);
  /* A dfn call may contain assignments or recurse. Enter its ordinary frame
   * once; pure expressions inside that frame remain eligible for fusion. */
  default:
    return false;
  }
}

bool apl_probe_safe(AplCtx *ctx, const AplAst *ast, AplExprId id) {
  return probe_safe_d(ctx, ast, id, 0);
}

/* ---- General Dfn Lazy Pointwise Local Inlining ----
 * Defers pure pointwise array assignments (`dx←⍺-mx`, `res←⍵-b0+b1×⍺`) inside
 * dfn sequences so downstream AIR JIT reductions/maps fuse them directly into
 * registers without allocating or writing intermediate arrays. Any non-JIT
 * reference materializes the local on demand once, preserving exact semantics. */

static bool dfn_expr_pure_pointwise(const AplCtx *ctx, const AplDfnFrame *fr,
                                    const AplAst *ast, AplExprId id, int depth,
                                    bool *has_op, bool *has_arr) {
  if (!id || id >= ast->len || depth > 16) return false;
  const AplNode *n = &ast->nodes[id];
  if (n->kind == APL_N_LITERAL) {
    if (n->lit.count > 1) *has_arr = true;
    return true;
  }
  if (n->kind == APL_N_DFN_ARG) {
    if (n->flags == 0) { if (fr->omega.count > 1) *has_arr = true; return true; }
    if (n->flags == 1 && fr->has_alpha) { if (fr->alpha.count > 1) *has_arr = true; return true; }
    return false;
  }
  if (n->kind == APL_N_VAR) {
    if (strncmp(n->name, "⎕", 3) == 0) return false;
    for (uint8_t i = 0; i < fr->nlocals; ++i) {
      if (fr->locals[i].hash == n->name_hash && strcmp(fr->locals[i].name, n->name) == 0) {
        if (fr->locals[i].is_lazy || fr->locals[i].val.count > 1) *has_arr = true;
        return true;
      }
    }
    AplBinding *b = apl_lookup_var((AplCtx *)ctx, n->name, n->name_hash);
    if (!b || b->is_func) return false;
    if (b->val.count > 1) *has_arr = true;
    return true;
  }
  if (n->kind == APL_N_MONAD) {
    const AplNode *fn = &ast->nodes[n->a];
    if (fn->kind != APL_N_PRIM) return false;
    uint8_t p = fn->prim;
    if (p != APL_P_ADD && p != APL_P_SUB && p != APL_P_MUL && p != APL_P_MIN &&
        p != APL_P_MAX && p != APL_P_MOD && !(ctx->fast_math && (p == APL_P_DIV || p == APL_P_POW)))
      return false;
    *has_op = true;
    return dfn_expr_pure_pointwise(ctx, fr, ast, n->b, depth + 1, has_op, has_arr);
  }
  if (n->kind == APL_N_DYAD) {
    const AplNode *fn = &ast->nodes[n->b];
    if (fn->kind != APL_N_PRIM) return false;
    uint8_t p = fn->prim;
    if (p != APL_P_ADD && p != APL_P_SUB && p != APL_P_MUL && p != APL_P_MIN &&
        p != APL_P_MAX && !(ctx->fast_math && (p == APL_P_DIV || p == APL_P_POW)))
      return false;
    *has_op = true;
    return dfn_expr_pure_pointwise(ctx, fr, ast, n->a, depth + 1, has_op, has_arr) &&
           dfn_expr_pure_pointwise(ctx, fr, ast, n->c, depth + 1, has_op, has_arr);
  }
  return false;
}

static bool dfn_expr_reads_var(const AplAst *ast, AplExprId id, uint32_t hash,
                               const char *name, int depth) {
  if (!id || id >= ast->len || depth > 24) return false;
  const AplNode *n = &ast->nodes[id];
  if (n->kind == APL_N_VAR)
    return n->name_hash == hash && strcmp(n->name, name) == 0;
  if (n->kind == APL_N_MONAD) return dfn_expr_reads_var(ast, n->b, hash, name, depth + 1);
  if (n->kind == APL_N_DYAD)
    return dfn_expr_reads_var(ast, n->a, hash, name, depth + 1) ||
           dfn_expr_reads_var(ast, n->c, hash, name, depth + 1);
  return false;
}

static bool dfn_rest_safe_for_lazy(const AplAst *ast, AplExprId id, uint32_t thash,
                                   const char *tname, AplExprId rhs_id,
                                   int *uses, int depth) {
  if (!id || id >= ast->len || depth > 48) return false;
  const AplNode *n = &ast->nodes[id];
  switch (n->kind) {
  case APL_N_LITERAL: case APL_N_PRIM: case APL_N_DFN_ARG:
    return true;
  case APL_N_VAR:
    if (n->name_hash == thash && strcmp(n->name, tname) == 0) (*uses)++;
    return true;
  case APL_N_GUARD: case APL_N_DFN:
    return false;
  case APL_N_ASSIGN:
    if (n->flags == 2) return false;
    if (n->flags == 0 &&
        ((n->name_hash == thash && strcmp(n->name, tname) == 0) ||
         dfn_expr_reads_var(ast, rhs_id, n->name_hash, n->name, 0)))
      return false;
    return dfn_rest_safe_for_lazy(ast, n->a, thash, tname, rhs_id, uses, depth + 1);
  case APL_N_SEQ: case APL_N_STRAND: case APL_N_INDEX: case APL_N_TRAIN2: case APL_N_DERIVED2:
    return dfn_rest_safe_for_lazy(ast, n->a, thash, tname, rhs_id, uses, depth + 1) &&
           dfn_rest_safe_for_lazy(ast, n->b, thash, tname, rhs_id, uses, depth + 1);
  case APL_N_MONAD:
    return dfn_rest_safe_for_lazy(ast, n->a, thash, tname, rhs_id, uses, depth + 1) &&
           dfn_rest_safe_for_lazy(ast, n->b, thash, tname, rhs_id, uses, depth + 1);
  case APL_N_DYAD: case APL_N_TRAIN3:
    return dfn_rest_safe_for_lazy(ast, n->a, thash, tname, rhs_id, uses, depth + 1) &&
           dfn_rest_safe_for_lazy(ast, n->b, thash, tname, rhs_id, uses, depth + 1) &&
           dfn_rest_safe_for_lazy(ast, n->c, thash, tname, rhs_id, uses, depth + 1);
  case APL_N_DERIVED1:
    return dfn_rest_safe_for_lazy(ast, n->a, thash, tname, rhs_id, uses, depth + 1);
  default:
    return false;
  }
}

static bool dfn_can_defer_local(const AplCtx *ctx, const AplDfnFrame *fr,
                                const AplAst *ast, AplExprId assign_id,
                                const AplExprId *rest, int nrest) {
  if (!ctx->use_jit || fr->nlocals >= APL_MAX_DFN_LOCALS || nrest <= 0) return false;
  const AplNode *as = &ast->nodes[assign_id];
  if (as->kind != APL_N_ASSIGN || as->flags != 0 || strncmp(as->name, "⎕", 3) == 0)
    return false;
  for (uint8_t i = 0; i < fr->nlocals; ++i)
    if (fr->locals[i].hash == as->name_hash && strcmp(fr->locals[i].name, as->name) == 0)
      return false; /* already bound; keep eager overwrite */
  bool has_op = false, has_arr = false;
  AplExprId rm_x = 0;
  bool is_rm = apl_match_run_mask_arg(ast, as->a, &rm_x) &&
               apl_probe_safe((AplCtx *)ctx, ast, rm_x);
  if (!is_rm && (!dfn_expr_pure_pointwise(ctx, fr, ast, as->a, 0, &has_op, &has_arr) || !has_op || !has_arr))
    return false;
  int uses = 0;
  for (int k = 0; k < nrest; ++k) {
    if (!dfn_rest_safe_for_lazy(ast, rest[k], as->name_hash, as->name, as->a, &uses, 0))
      return false;
  }
  return is_rm ? (uses == 1) : (uses >= 1 && uses <= 4);
}

static bool dfn_flatten_seq(const AplAst *ast, AplExprId id,
                            AplExprId *out, int *n, int cap) {
  if (!id || id >= ast->len) return false;
  const AplNode *nd = &ast->nodes[id];
  if (nd->kind == APL_N_SEQ)
    return dfn_flatten_seq(ast, nd->a, out, n, cap) &&
           dfn_flatten_seq(ast, nd->b, out, n, cap);
  if (*n >= cap) return false;
  out[(*n)++] = id;
  return true;
}

/* Only fresh local bindings over immutable frame arguments. No dependency
 * on the other binding, even through a deferred local, is possible here. */
static AplExprId dfn_arg_sum(const AplDfnFrame *fr, const AplAst *ast,
                             const AplNode *as, uint64_t *divisor) {
  if (as->kind != APL_N_ASSIGN || as->flags || !strncmp(as->name,"⎕",3)) return 0;
  for (unsigned i=0;i<fr->nlocals;++i)
    if (!strcmp(fr->locals[i].name,as->name)) return 0;
  AplExprId sum=as->a, tally_arg=0;
  const AplNode *e=&ast->nodes[sum];
  if (e->kind==APL_N_DYAD && ast->nodes[e->b].kind==APL_N_PRIM &&
      ast->nodes[e->b].prim==APL_P_DIV) {
    const AplNode *t=&ast->nodes[e->c];
    if (t->kind!=APL_N_MONAD || ast->nodes[t->a].kind!=APL_N_PRIM ||
        ast->nodes[t->a].prim!=APL_P_TALLY) return 0;
    tally_arg=t->b; sum=e->a; e=&ast->nodes[sum];
  }
  if (e->kind != APL_N_MONAD) return 0;
  const AplNode *a=&ast->nodes[e->b];
  if (a->kind!=APL_N_DFN_ARG || a->flags>1 || (a->flags&&!fr->has_alpha)) return 0;
  if (tally_arg && (ast->nodes[tally_arg].kind!=APL_N_DFN_ARG ||
                    ast->nodes[tally_arg].flags!=a->flags)) return 0;
  const AplArray *arg=a->flags?&fr->alpha:&fr->omega;
  if (arg->rank!=1 || arg->elem!=APL_F64 || arg->count<256) return 0;
  *divisor=tally_arg?arg->count:0; return sum;
}

static AplStatus dfn_try_pair_locals(AplCtx *ctx, AplDfnFrame *fr, const AplAst *ast,
                                     const AplExprId *ids, bool *paired) {
  if (!ctx->use_jit || fr->nlocals+2>APL_MAX_DFN_LOCALS) return APL_OK;
  const AplNode *a=&ast->nodes[ids[0]], *b=&ast->nodes[ids[1]];
  uint64_t da,db;
  AplExprId ia=dfn_arg_sum(fr,ast,a,&da), ib=dfn_arg_sum(fr,ast,b,&db);
  if (!ia || !ib || !strcmp(a->name,b->name)) return APL_OK;
  double val[2];
  if (!apl_jit_pair_sums(ctx,ast,ia,ib,val)) return APL_OK;
  *paired=true;
  const AplNode *targets[]={a,b};
  const uint64_t divisors[]={da,db};
  for(unsigned i=0;i<2;++i) {
    AplArray arr;
    TRY(apl_scalar_f64(ctx,divisors[i]?val[i]/(double)divisors[i]:val[i],&arr));
    fr->locals[fr->nlocals++]=(AplDfnLocal){targets[i]->name,targets[i]->name_hash,
                                             arr,NULL,0,false};
  }
  return APL_OK;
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
  if (!handled && ast->nodes[body].kind == APL_N_SEQ) {
    /* Flatten the dfn statement sequence so pure pointwise locals (`dx←⍺-mx`,
     * `res←⍵-b0+b1×⍺`) can see ALL downstream uses regardless of SEQ nesting. */
    AplExprId stmts[64];
    int nst = 0;
    if (dfn_flatten_seq(ast, body, stmts, &nst, 64) && nst >= 2) {
      handled = true;
      for (int k = 0; k < nst; ++k) {
        if (k+2<nst && ast->nodes[stmts[k]].kind==APL_N_ASSIGN &&
            ast->nodes[stmts[k+1]].kind==APL_N_ASSIGN) {
          bool paired=false;
          st=dfn_try_pair_locals(ctx,fr,ast,stmts+k,&paired);
          if(st!=APL_OK) break;
          if(paired) { ++k; continue; }
        }
        if (k + 1 < nst &&
            dfn_can_defer_local(ctx, fr, ast, stmts[k], stmts + k + 1, nst - k - 1)) {
          const AplNode *as = &ast->nodes[stmts[k]];
          fr->locals[fr->nlocals++] = (AplDfnLocal){
              as->name, as->name_hash, apl_empty_array(), ast, as->a, true};
          continue;
        }
        AplArray sv;
        st = apl_eval_opt(ctx, ast, stmts[k], &sv);
        if (st != APL_OK) break;
        if (ctx->dfn_returned || k + 1 == nst) {
          *out = sv;
          break;
        }
        apl_release(&sv);
      }
    }
  }
  if (!handled)
    st = apl_eval_ref(ctx, ast, body, out);
  ctx->dfn_returned = saved_ret;

  for (uint8_t i = 0; i < fr->nlocals; ++i)
    if (!fr->locals[i].is_lazy) apl_release(&fr->locals[i].val);
  apl_release(&fr->omega);
  if (fr->has_alpha) apl_release(&fr->alpha);
  ctx->dfn_depth--;
  return st;
}

/* ---- Function application (primitives, derived operators, Dyalog trains) ---- */

/* Modern Dyalog forms: monadic Behind uses Y twice, but evaluates it
 * once. For dyadic Over, g Y is evaluated before g X; dfns can observe
 * this order. Release all intermediate arrays on failure. */
static AplStatus apply_composition(AplCtx *ctx, const AplAst *ast, const AplNode *fn,
                                   const AplArray *x, const AplArray *y, AplArray *out) {
  AplArray lhs, rhs;
  if (fn->mod == APL_OP_BEHIND) {
    TRY(apply_monad(ctx, ast, fn->a, x ? x : y, &lhs));
    AplStatus st = apply_dyad(ctx, ast, fn->b, &lhs, y, out);
    apl_release(&lhs);
    return st;
  }
  TRY(apply_monad(ctx, ast, fn->b, y, &rhs));
  AplStatus st;
  if (x) {
    st = apply_monad(ctx, ast, fn->b, x, &lhs);
    if (st == APL_OK) {
      st = apply_dyad(ctx, ast, fn->a, &lhs, &rhs, out);
      apl_release(&lhs);
    }
  } else {
    st = apply_monad(ctx, ast, fn->a, &rhs, out);
  }
  apl_release(&rhs);
  return st;
}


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
    if (is_scalar_monad(fn->prim)) return eval_scalar_monad(ctx, fn->prim, y, out);
    switch (fn->prim) {
    case APL_P_RHO:       return apl_op_shape(ctx, y, out);
    case APL_P_NE:
    case APL_P_NUB_COUNT: return apl_op_unique(ctx, y, true, out);
    case APL_P_UNIQUE:    return apl_op_unique(ctx, y, false, out);
    case APL_P_WHERE:     return apl_op_where(ctx, y, out);
    case APL_P_NAME_CLASS: return apl_name_class(ctx,y,out);
    case APL_P_NAME_LIST:  return apl_name_list(ctx,NULL,y,out);
    case APL_P_IOTA:      return apl_op_iota(ctx, y, out);
    case APL_P_COMMA:     return apl_op_ravel(ctx, y, out);
    case APL_P_CATFIRST:  return apl_op_table(ctx, y, out);
    case APL_P_MEMBER:    return apl_op_enlist(ctx, y, out);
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
    if (fn->mod == APL_OP_OVER || fn->mod == APL_OP_BEHIND)
      return apply_composition(ctx, ast, fn, NULL, y, out);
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
    case APL_P_FOREIGN_CALL: return apl_foreign_call(ctx, x, y, out);
    case APL_P_NAME_LIST: return apl_name_list(ctx,x,y,out);
    case APL_P_UNIQUE:
    case APL_P_NOT:
    case APL_P_INTERSECTION: return apl_op_set(ctx, fn->prim, x, y, out);
    case APL_P_NUB_COUNT: return apl_op_count_in(ctx, x, y, out);
    case APL_P_RHO:       return apl_op_reshape(ctx, x, y, out);
    case APL_P_TRANSPOSE: return apl_op_transpose_axes(ctx, x, y, out);
    case APL_P_TALLY:     return apl_scalar_bool(ctx, !apl_arrays_match(x, y, ctx->ct), out);
    case APL_P_IOTA:      return apl_op_index_of(ctx, x, y, out);
    case APL_P_COMMA:     return apl_op_catenate(ctx, x, y, out);
    case APL_P_CATFIRST:  return apl_op_catenate_first(ctx, x, y, out);
    case APL_P_MEMBER:    return apl_op_member(ctx, x, y, out);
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
    if (fn->mod == APL_OP_OVER || fn->mod == APL_OP_BEHIND)
      return apply_composition(ctx, ast, fn, x, y, out);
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

static AplStatus apl_assign_global(AplCtx *ctx, const char *name, const AplArray *val) {
  if (strcmp(name, "⎕CT") == 0) {
    CHECK_DOMAIN(val->count == 1 && val->elem <= APL_F64,
                 "DOMAIN ERROR: ⎕CT must be a non-negative real scalar");
    double nv = apl_read_f64_at(val, val->origin);
    CHECK_DOMAIN(isfinite(nv) && nv >= 0.0 && nv <= 1e-5,
                 "DOMAIN ERROR: ⎕CT out of range [0, 1e-5]");
    ctx->ct = nv;
    return APL_OK;
  }
  if (strcmp(name, "⎕IO") == 0) {
    CHECK_DOMAIN(val->count == 1 && val->elem <= APL_F64,
                 "DOMAIN ERROR: ⎕IO must be 0 or 1");
    double nv = apl_read_f64_at(val, val->origin);
    CHECK_DOMAIN(nv == 0.0 || nv == 1.0, "DOMAIN ERROR: ⎕IO must be 0 or 1");
    ctx->io = (int)nv;
    return APL_OK;
  }
  return apl_bind_array(ctx, name, val);
}

/* Plain and indexed assignment use the same local/global name rules. Bind
 * retains its input on success; callers keep ownership of their expression. */
static AplStatus bind_value(AplCtx *ctx, const AplNode *name, const AplArray *val) {
  if (!ctx->dfn_depth || !strncmp(name->name, "⎕", 3))
    return apl_assign_global(ctx, name->name, val);
  AplDfnFrame *fr = &ctx->dfn_stack[ctx->dfn_depth - 1];
  unsigned i = 0;
  while (i < fr->nlocals && (fr->locals[i].hash != name->name_hash ||
                              strcmp(fr->locals[i].name, name->name))) ++i;
  if (i == fr->nlocals) {
    CHECK(i < APL_MAX_DFN_LOCALS, APL_ERR_LIMIT, "LIMIT ERROR: too many local variables in dfn");
    ++fr->nlocals;
  } else if (!fr->locals[i].is_lazy) apl_release(&fr->locals[i].val);
  fr->locals[i] = (AplDfnLocal){name->name, name->name_hash, *val, NULL, 0, false};
  apl_retain(&fr->locals[i].val);
  return APL_OK;
}

AplStatus apl_eval_opt(AplCtx *ctx, const AplAst *ast, AplExprId id,
                       AplArray *out) {
  if (!id || id >= ast->len) return apl_eval_ref(ctx, ast, id, out);
  uint8_t k = ast->nodes[id].kind;
  /* Fast-path leaves and control-flow wrappers straight to apl_eval_ref;
   * only compound expressions can trigger idiom/JIT maximal-munch fusion. */
  if (k == APL_N_MONAD || k == APL_N_DYAD || k == APL_N_INDEX) {
    bool handled = false;
    AplStatus st = APL_OK;
    if (ctx->use_idioms) {
      st = apl_try_eval_idiom(ctx, ast, id, out, &handled);
      if (handled) return st;
    }
    if (ctx->use_jit) {
      st = apl_try_eval_jit(ctx, ast, id, out, &handled);
      if (handled) return st;
    }
  }
  return apl_eval_ref(ctx, ast, id, out);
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
    if (strcmp(n->name, "⎕CT") == 0) return apl_scalar_f64(ctx, ctx->ct, out);
    if (strcmp(n->name, "⎕IO") == 0) return apl_scalar_i64(ctx, ctx->io, out);
    if (ctx->dfn_depth > 0) {
      AplDfnFrame *fr = &ctx->dfn_stack[ctx->dfn_depth - 1];
      for (uint8_t i = 0; i < fr->nlocals; ++i) {
        if (fr->locals[i].hash == n->name_hash &&
            strcmp(fr->locals[i].name, n->name) == 0) {
          if (fr->locals[i].is_lazy) {
            fr->locals[i].is_lazy = false;
            TRY(apl_eval_opt(ctx, fr->locals[i].lazy_ast, fr->locals[i].lazy_expr,
                             &fr->locals[i].val));
          }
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
      TRY(apl_eval_opt(ctx, ast, n->a, &defv));
      fr->alpha = defv;
      fr->has_alpha = true;
      *out = defv;
      apl_retain(out);
      return APL_OK;
    }
    if (n->flags & 1) {
      TRY(apl_bind_func(ctx, n->name, ast, n->a));
      *out = apl_empty_array();
      return APL_OK;
    }
    AplArray val;
    TRY(apl_eval_opt(ctx, ast, n->a, &val));
    if (strcmp(n->name, "⎕") == 0) {
      /* Dyalog quad output `⎕←expr`: print value to stdout and yield it. */
      apl_print(stdout, &val);
      fflush(stdout);
      *out = val;
      return APL_OK;
    }
    TRY_REL(bind_value(ctx, n, &val), &val);
    *out = val;
    return APL_OK;
  }
  case APL_N_GUARD: {
    AplArray cond;
    TRY(apl_eval_opt(ctx, ast, n->a, &cond));
    if (cond.count != 1)
      FAIL_OUT(&cond, APL_ERR_DOMAIN, "DOMAIN ERROR: dfn guard must be scalar 0 or 1");
    double cv = apl_read_f64_at(&cond, cond.origin);
    REL(cond);
    CHECK_DOMAIN(cv == 0.0 || cv == 1.0, "DOMAIN ERROR: dfn guard must be 0 or 1");
    if (cv == 1.0) {
      AplStatus st = apl_eval_opt(ctx, ast, n->b, out);
      if (st == APL_OK) ctx->dfn_returned = true;
      return st;
    }
    *out = apl_empty_array();
    return APL_OK;
  }
  case APL_N_SEQ: {
    AplArray a;
    TRY(apl_eval_opt(ctx, ast, n->a, &a));
    if (ctx->dfn_returned) { *out = a; return APL_OK; }
    REL(a);
    return apl_eval_opt(ctx, ast, n->b, out);
  }
  case APL_N_MONAD: {
    AplArray y;
    TRY(apl_eval_opt(ctx, ast, n->b, &y));
    const AplNode *fn = &ast->nodes[n->a];
    AplStatus st = (fn->kind == APL_N_PRIM && is_scalar_monad(fn->prim))
                 ? eval_scalar_monad_ex(ctx, fn->prim, &y, &y, out)
                 : apply_monad(ctx, ast, n->a, &y, out);
    REL(y);
    return st;
  }
  case APL_N_DYAD: {
    /* Dyalog evaluates right-to-left: evaluate right arg before left arg. */
    AplArray y, x;
    double pair[2];
    if (ctx->use_jit && ast->nodes[n->c].kind == APL_N_MONAD &&
        ast->nodes[n->a].kind == APL_N_MONAD && apl_jit_pair_sums(ctx,ast,n->c,n->a,pair)) {
      TRY(apl_scalar_f64(ctx,pair[0],&y));
      TRY_REL(apl_scalar_f64(ctx,pair[1],&x), &y);
    } else {
      TRY(apl_eval_opt(ctx, ast, n->c, &y));
      TRY_REL(apl_eval_opt(ctx, ast, n->a, &x), &y);
    }
    const AplNode *fn = &ast->nodes[n->b];
    AplStatus st = (fn->kind == APL_N_PRIM && is_scalar_prim(fn->prim) && fn->prim != APL_P_NOT)
                 ? eval_scalar_dyad_ex(ctx, fn->prim, &x, &x, &y, &y, out)
                 : apply_dyad(ctx, ast, n->b, &x, &y, out);
    REL2(x, y);
    return st;
  }
  case APL_N_INDEX_SET: case APL_N_INDEX_AXES: {
    /* Indexed assignment evaluates RHS first, then all subscripts (from
     * right to left), then the named array. No binding changes before the
     * detached replacement succeeds. The value of the expression is RHS. */
    const bool replacing = n->kind == APL_N_INDEX_SET;
    const AplNode *sel = replacing ? &ast->nodes[n->a] : n;
    AplArray rhs = {0};
    if (replacing) TRY(apl_eval_opt(ctx, ast, n->b, &rhs));
    AplExprId ids[APL_MAX_RANK];
    const AplArray *subs[APL_MAX_RANK] = {0};
    AplArray values[APL_MAX_RANK] = {0};
    unsigned nsubs = 0;
    if (sel->kind == APL_N_INDEX) ids[nsubs++] = sel->b;
    else for (AplExprId k = sel->b; k; k = ast->nodes[k].b) {
      if (nsubs >= APL_MAX_RANK || ast->nodes[k].kind != APL_N_SUBSCRIPT) {
        apl_release(&rhs);
        return apl_set_err(ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: invalid index list");
      }
      ids[nsubs++] = ast->nodes[k].a;
    }
    AplStatus st = APL_OK;
    for (unsigned j = nsubs; j-- && st == APL_OK;) {
      if (ids[j]) {
        st = apl_eval_opt(ctx, ast, ids[j], &values[j]);
        if (st == APL_OK) subs[j] = &values[j];
      }
    }
    AplArray y;
    if (st == APL_OK && (st = apl_eval_opt(ctx, ast, sel->a, &y)) == APL_OK) {
      if (!replacing) st = apl_op_index_axes(ctx, &y, nsubs, subs, out);
      else {
        AplArray updated;
        st = apl_index_replace(ctx, &y, nsubs, subs, &rhs, &updated);
        if (st == APL_OK) {
          st = bind_value(ctx, &ast->nodes[sel->a], &updated);
          apl_release(&updated);
        }
      }
      apl_release(&y);
    }
    for (unsigned j = 0; j < nsubs; ++j) if (subs[j]) apl_release(&values[j]);
    if (replacing && st == APL_OK) *out = rhs;
    else apl_release(&rhs);
    return st;
  }
  case APL_N_INDEX: {
    AplArray y, idx;
    TRY(apl_eval_opt(ctx, ast, n->b, &idx));
    TRY_REL(apl_eval_opt(ctx, ast, n->a, &y), &idx);
    AplStatus st = apl_op_index(ctx, &y, &idx, out);
    REL2(y, idx);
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

/* ============================================================================
 * Upfront Algebraic Type, Range, Bit-Width & Shape-Size Inference
 * (Star ε(s) shape algebra + J/CBQN type-lattice join/narrowing)
 *
 * Runs O(AST) BEFORE executing a statement so the planner knows from the start:
 *  1) Expected element type (`BOOL`/`I64`/`F64`/`BIG`/`BIGF`/`C128`/`CHAR`/`BOX`)
 *  2) Whether exact integer bit-width exceeds 63 bits (`overflows_i64 -> BIG`)
 *     or F64 magnitude exceeds DBL_MAX (`overflows_f64 -> BIGF`)
 *  3) Estimated peak working-set bytes to pre-warm the O(1) size-class pool!
 * ============================================================================ */

static uint32_t i64_range_bits(int64_t lo, int64_t hi) {
  uint64_t alo = lo < 0 ? (uint64_t)(-(lo + 1)) + 1u : (uint64_t)lo;
  uint64_t ahi = hi < 0 ? (uint64_t)(-(hi + 1)) + 1u : (uint64_t)hi;
  uint64_t m = MAX2(alo, ahi);
  return m == 0 ? 1u : (64u - (uint32_t)__builtin_clzll(m));
}

static void infer_from_array(const AplArray *a, AplTypeFact *out) {
  memset(out, 0, sizeof *out);
  out->elem = a->elem;
  out->known_elem = true;
  out->known_shape = true;
  out->rank = a->rank;
  out->count = a->count;
  out->est_bytes = apl_buf_bytes(a->elem, a->count);
  if (IS_BOOL(a->elem)) {
    out->exact_range = true; out->lo = 0; out->hi = 1; out->max_bits = 1;
  } else if (IS_INT(a->elem) && a->owner && a->owner->range_known) {
    out->exact_range = true; out->lo = a->owner->lo; out->hi = a->owner->hi;
    out->max_bits = i64_range_bits(out->lo, out->hi);
  } else if (a->elem == APL_BIG) {
    out->overflows_i64 = true;
    out->max_bits = 128;
    if (a->count > 0 && a->owner)
      out->max_bits = MAX2(64u, apl_big_bitlen(AT_BIG(a, a->origin)));
  } else if (a->elem == APL_BIGF) {
    out->overflows_f64 = true;
  }
}

void apl_infer_expr(const AplCtx *ctx, const AplAst *ast, AplExprId id,
                    AplTypeFact *out) {
  memset(out, 0, sizeof *out);
  if (!id || id >= ast->len) return;
  const AplNode *n = &ast->nodes[id];
  switch (n->kind) {
  case APL_N_LITERAL:
    infer_from_array(&n->lit, out);
    return;
  case APL_N_VAR: {
    AplBinding *b = apl_lookup_var(ctx, n->name, n->name_hash);
    if (b && !b->is_func) infer_from_array(&b->val, out);
    return;
  }
  case APL_N_ASSIGN:
    if (!(n->flags & 1)) apl_infer_expr(ctx, ast, n->a, out);
    return;
  case APL_N_MONAD: {
    AplTypeFact fy;
    apl_infer_expr(ctx, ast, n->b, &fy);
    const AplNode *fn = &ast->nodes[n->a];
    if (fn->kind == APL_N_PRIM) {
      uint8_t p = fn->prim;
      if (p == APL_P_IOTA && fy.exact_range && fy.hi >= 0) {
        out->known_elem = true; out->elem = APL_I64;
        out->known_shape = true; out->rank = 1; out->count = (uint64_t)fy.hi;
        out->exact_range = true; out->lo = ctx->io; out->hi = ctx->io + fy.hi - 1;
        out->max_bits = i64_range_bits(out->lo, out->hi);
        out->est_bytes = out->count * 8u;
        return;
      }
      if (p == APL_P_POW && fy.known_elem && fy.exact_range && fy.hi > 709) {
        *out = fy; out->elem = APL_BIGF; out->overflows_f64 = true;
        out->est_bytes = fy.est_bytes * 2u;
        return;
      }
      if (is_scalar_monad(p) && fy.known_elem) {
        *out = fy;
        if (p == APL_P_NOT) out->elem = APL_BOOL;
        else if (p == APL_P_DIV || p == APL_P_POW || p == APL_P_LOG) {
          if (fy.elem <= APL_F64) out->elem = APL_F64;
        }
        out->est_bytes = fy.est_bytes + (fy.known_shape ? fy.count * apl_elem_size(out->elem) : 0);
        return;
      }
    }
    if (fn->kind == APL_N_DERIVED1 &&
        (fn->mod == APL_OP_REDUCE || fn->mod == APL_OP_REDUCE1) && fy.known_elem) {
      *out = fy;
      out->known_shape = fy.known_shape && fy.rank > 0;
      if (out->known_shape) { out->rank = fy.rank - 1; out->count = fy.rank == 1 ? 1 : fy.count; }
      return;
    }
    *out = fy;
    return;
  }
  case APL_N_DYAD: {
    AplTypeFact fx, fy;
    apl_infer_expr(ctx, ast, n->a, &fx);
    apl_infer_expr(ctx, ast, n->c, &fy);
    const AplNode *fn = &ast->nodes[n->b];
    uint64_t cnt = (fx.known_shape && fy.known_shape) ? MAX2(fx.count, fy.count) : 0;
    uint8_t rk = (fx.known_shape && fy.known_shape) ? MAX2(fx.rank, fy.rank) : 0;
    /* The vector set ops filter by run-time membership, not broadcasting. */
    if (fn->kind == APL_N_PRIM && (fn->prim == APL_P_NOT || fn->prim == APL_P_UNIQUE ||
                                    fn->prim == APL_P_INTERSECTION || fn->prim == APL_P_NUB_COUNT)) {
      out->est_bytes = fx.est_bytes + fy.est_bytes;
      return;
    }
    out->known_shape = fx.known_shape && fy.known_shape;
    out->count = cnt; out->rank = rk;
    out->est_bytes = fx.est_bytes + fy.est_bytes;
    if (fn->kind == APL_N_PRIM && is_scalar_prim(fn->prim) && fx.known_elem && fy.known_elem) {
      uint8_t p = fn->prim;
      out->known_elem = true;
      if (is_cmp_prim(p) || is_logic_prim(p)) {
        out->elem = APL_BOOL;
        out->exact_range = true; out->lo = 0; out->hi = 1; out->max_bits = 1;
      } else if (fx.elem == APL_C128 || fy.elem == APL_C128) {
        out->elem = APL_C128;
      } else if (fx.elem == APL_BIGF || fy.elem == APL_BIGF ||
                 fx.overflows_f64 || fy.overflows_f64) {
        out->elem = APL_BIGF; out->overflows_f64 = true;
      } else if (fx.elem == APL_BIG || fy.elem == APL_BIG ||
                 fx.overflows_i64 || fy.overflows_i64) {
        out->elem = (fx.elem == APL_F64 || fy.elem == APL_F64) ? APL_BIGF : APL_BIG;
        out->overflows_i64 = (out->elem == APL_BIG);
        out->overflows_f64 = (out->elem == APL_BIGF);
      } else if (IS_INT(fx.elem) && IS_INT(fy.elem)) {
        if (p == APL_P_POW && fx.exact_range && fy.exact_range && fy.lo >= 0) {
          uint32_t base_b = fx.max_bits;
          uint64_t est_b = (uint64_t)base_b * (uint64_t)fy.hi;
          if (est_b >= 63u && (fx.lo < -1 || fx.hi > 1)) {
            out->elem = ctx->auto_bignum ? APL_BIG : APL_F64;
            out->overflows_i64 = ctx->auto_bignum;
            out->max_bits = est_b > 524288u ? 524288u : (uint32_t)est_b;
          } else {
            out->elem = APL_F64;
          }
        } else if (p == APL_P_ADD || p == APL_P_SUB || p == APL_P_MUL) {
          bool ov = false;
          if (fx.exact_range && fy.exact_range) {
            int64_t rlo = 0, rhi = 0;
            bool ok = (p == APL_P_ADD) ? apl_interval_add(fx.lo, fx.hi, fy.lo, fy.hi, &rlo, &rhi)
                    : (p == APL_P_SUB) ? apl_interval_sub(fx.lo, fx.hi, fy.lo, fy.hi, &rlo, &rhi)
                                       : apl_interval_mul(fx.lo, fx.hi, fy.lo, fy.hi, &rlo, &rhi);
            ov = !ok;
            if (ok) {
              out->exact_range = true; out->lo = rlo; out->hi = rhi;
              out->max_bits = i64_range_bits(rlo, rhi);
            }
          }
          if (ov && ctx->auto_bignum) {
            out->elem = APL_BIG; out->overflows_i64 = true;
            out->max_bits = (p == APL_P_MUL) ? (fx.max_bits + fy.max_bits) : (MAX2(fx.max_bits, fy.max_bits) + 1u);
          } else {
            out->elem = APL_I64;
          }
        } else if (p == APL_P_DIV || p == APL_P_LOG || p == APL_P_POW) {
          out->elem = APL_F64;
        } else {
          out->elem = APL_I64;
        }
      } else {
        out->elem = APL_F64;
        /* Detect obvious F64 overflow upfront (e.g. `1e308 * 10`, `2.0 ** 2000`). */
        if (ctx->auto_bignum && p == APL_P_POW && fy.exact_range && fy.hi > 1024 &&
            fx.elem == APL_F64 && ast->nodes[n->a].kind == APL_N_LITERAL &&
            ast->nodes[n->a].lit.count == 1 &&
            fabs(apl_read_f64_at(&ast->nodes[n->a].lit, ast->nodes[n->a].lit.origin)) >= 2.0) {
          out->elem = APL_BIGF; out->overflows_f64 = true;
        } else if (ctx->auto_bignum && p == APL_P_MUL &&
                   ast->nodes[n->a].kind == APL_N_LITERAL && ast->nodes[n->c].kind == APL_N_LITERAL &&
                   ast->nodes[n->a].lit.count == 1 && ast->nodes[n->c].lit.count == 1) {
          double va = apl_read_f64_at(&ast->nodes[n->a].lit, ast->nodes[n->a].lit.origin);
          double vb = apl_read_f64_at(&ast->nodes[n->c].lit, ast->nodes[n->c].lit.origin);
          if (isfinite(va) && isfinite(vb) && !isfinite(va * vb)) {
            out->elem = APL_BIGF; out->overflows_f64 = true;
          }
        }
      }
      if (out->known_shape) out->est_bytes += out->count * apl_elem_size(out->elem);
    }
    return;
  }
  default:
    return;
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

  /* Upfront per-line type, range, bit-width & memory-budget planning. */
  AplExprId target_id = (rn->kind == APL_N_ASSIGN) ? rn->a : root;
  AplTypeFact fact;
  apl_infer_expr(ctx, &ast, target_id, &fact);
  if (fact.est_bytes >= 256u) {
    ctx->stats.planned_bytes += fact.est_bytes;
    if (fact.known_shape && fact.count >= 64u)
      apl_pool_prewarm(ctx, fact.count * apl_elem_size(fact.known_elem ? fact.elem : APL_F64), 2);
  }
  if (fact.overflows_i64 && ctx->auto_bignum) ctx->stats.inferred_big++;
  if (fact.overflows_f64 && ctx->auto_bignum) ctx->stats.inferred_bigf++;
  bool skip_jit = (fact.known_elem && fact.elem > APL_F64) ||
                  fact.overflows_i64 || fact.overflows_f64;

  ctx->quad_printed = false;
  ctx->shy_result = rn->kind == APL_N_INDEX_SET;
  if (rn->kind == APL_N_ASSIGN && !(rn->flags & 1)) {
    AplArray val;
    bool handled = false;
    if (ctx->use_idioms)
      st = apl_try_eval_idiom(ctx, &ast, rn->a, &val, &handled);
    if (!handled && ctx->use_jit && !skip_jit)
      st = apl_try_eval_jit(ctx, &ast, rn->a, &val, &handled);
    if (!handled)
      st = apl_eval_ref(ctx, &ast, rn->a, &val);
    if (st == APL_OK) {
      if (strcmp(rn->name, "⎕") == 0) {
        apl_print(stdout, &val);
        fflush(stdout);
        ctx->quad_printed = true;
        *out = val;
        if (has_value) *has_value = true;
      } else {
        st = apl_assign_global(ctx, rn->name, &val);
        if (st == APL_OK) { *out = val; if (has_value) *has_value = true; }
        else apl_release(&val);
      }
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
  if (ctx->use_jit && !skip_jit) {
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
