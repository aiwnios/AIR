/* Compiled APLcart / Dyalog Idiom Recognizer & Fast Algorithmic Implementations.
 *
 * Uses the auto-generated static C matcher in `idioms_gen.h` (produced by
 * `tools/gen_apl_idioms.py` from `apl/idioms.rules`) to intercept canonical
 * multi-primitive APL idioms before generic evaluation and execute asymptotically
 * superior single-pass kernels:
 *   - Y[⍋Y] / Y[⍒Y]         -> direct in-place AIR_DEFINE_SORT (zero gather)
 *   - ⊃⍒Y / ⊃⍋Y             -> O(n) single-pass argmax/argmin (vs O(n log n))
 *   - ((Y⍳Y)=⍳≢Y)/Y         -> O(n) flat open-addressed hash + 32-bit Bloom nub
 *   - (X⍳Y)<≢X, ∨/Y∘.=X     -> O(n+m) Bloom-filtered membership (vs O(n*m))
 *   - +/∧\B                 -> O(k) early-exit leading-ones count
 *   - ∧/(X cmp Y), ∨/(X cmp Y) -> short-circuiting single-pass comparison
 *   - ⌊0.5+X                -> single-pass nearest-integer round
 *   - +/0=d|X               -> single-pass divisibility count */
#include "apl.h"
#include "air/sort.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Structural AST equality for repeated `$x` idiom captures (bounded depth). */
static bool apl_ast_same_expr_rec(const AplAst *ast, AplExprId a, AplExprId b,
                                  int depth) {
  if (depth > 32) return false;
  if (a == b) return true;
  if (!a || !b || a >= ast->len || b >= ast->len) return false;
  const AplNode *na = &ast->nodes[a], *nb = &ast->nodes[b];
  if (na->kind != nb->kind || na->prim != nb->prim ||
      na->mod != nb->mod || na->flags != nb->flags)
    return false;
  switch (na->kind) {
  case APL_N_VAR:
    return na->name_hash == nb->name_hash && strcmp(na->name, nb->name) == 0;
  case APL_N_DFN_ARG:
  case APL_N_PRIM:
    return true;
  case APL_N_LITERAL:
    return apl_arrays_equal(&na->lit, &nb->lit, 0.0);
  case APL_N_MONAD:
  case APL_N_INDEX:
  case APL_N_TRAIN2:
    return apl_ast_same_expr_rec(ast, na->a, nb->a, depth + 1) &&
           apl_ast_same_expr_rec(ast, na->b, nb->b, depth + 1);
  case APL_N_DYAD:
  case APL_N_TRAIN3:
    return apl_ast_same_expr_rec(ast, na->a, nb->a, depth + 1) &&
           apl_ast_same_expr_rec(ast, na->b, nb->b, depth + 1) &&
           apl_ast_same_expr_rec(ast, na->c, nb->c, depth + 1);
  case APL_N_DERIVED1:
    return apl_ast_same_expr_rec(ast, na->a, nb->a, depth + 1);
  case APL_N_DERIVED2:
    return apl_ast_same_expr_rec(ast, na->a, nb->a, depth + 1) &&
           apl_ast_same_expr_rec(ast, na->b, nb->b, depth + 1);
  default:
    return false;
  }
}

static bool apl_ast_same_expr(const AplAst *ast, AplExprId a, AplExprId b) {
  return apl_ast_same_expr_rec(ast, a, b, 0);
}

static bool apl_ast_is_scalar_lit(const AplAst *ast, AplExprId id, double want) {
  if (!id || id >= ast->len) return false;
  const AplNode *n = &ast->nodes[id];
  if (n->kind != APL_N_LITERAL || n->lit.count != 1) return false;
  double v = apl_read_f64_at(&n->lit, n->lit.origin);
  return v == want;
}

/* ---- Direct in-place sort via AIR_DEFINE_SORT (zero permutation array) ---- */

#define APL_LT(a, b) ((a) < (b))
#define APL_GT(a, b) ((a) > (b))
AIR_DEFINE_SORT(apl_dir_sort_i64_asc,  int64_t,  APL_LT)
AIR_DEFINE_SORT(apl_dir_sort_i64_desc, int64_t,  APL_GT)
AIR_DEFINE_SORT(apl_dir_sort_f64_asc,  double,   APL_LT)
AIR_DEFINE_SORT(apl_dir_sort_f64_desc, double,   APL_GT)
AIR_DEFINE_SORT(apl_dir_sort_u32_asc,  uint32_t, APL_LT)
AIR_DEFINE_SORT(apl_dir_sort_u32_desc, uint32_t, APL_GT)

static AplStatus apl_idiom_sort(AplCtx *ctx, const AplAst *ast, AplExprId x_id,
                                bool desc, AplArray *out, bool *handled) {
  AplArray x;
  AplStatus st = apl_eval_ref(ctx, ast, x_id, &x);
  if (st != APL_OK) { *handled = true; return st; }
  if (x.rank != 1 || (x.elem > APL_F64 && x.elem != APL_CHAR)) {
    apl_release(&x);
    return APL_OK;
  }
  /* Uiua/CBQN sorted-flag O(1) shortcut: sorting an already-sorted vector is a zero-copy retain! */
  if ((!desc && HAS_FL(&x, APL_FL_ASC)) || (desc && HAS_FL(&x, APL_FL_DSC))) {
    *out = x;
    ctx->stats.sorted_hits++;
    ctx->stats.idiom_runs++;
    *handled = true;
    return APL_OK;
  }

  st = apl_clone_contiguous(ctx, &x, out);
  apl_release(&x);
  if (st != APL_OK) { *handled = true; return st; }

  uint64_t n = out->count;
  if (n >= 2) {
    if (out->elem == APL_F64) {
      double *p = PTR_F64(out);
      if (desc) apl_dir_sort_f64_desc(p, (size_t)n);
      else apl_dir_sort_f64_asc(p, (size_t)n);
    } else if (out->elem == APL_I64) {
      int64_t *p = PTR_I64(out);
      if (desc) apl_dir_sort_i64_desc(p, (size_t)n);
      else apl_dir_sort_i64_asc(p, (size_t)n);
    } else if (out->elem == APL_CHAR) {
      uint32_t *p = PTR_CHAR(out);
      if (desc) apl_dir_sort_u32_desc(p, (size_t)n);
      else apl_dir_sort_u32_asc(p, (size_t)n);
    } else {
      /* Canonical bool vector: O(n) counting sort! */
      uint8_t *p = PTR_BOOL(out);
      uint64_t ones = 0;
      DO(n, ones += p[i]);
      uint64_t zeros = n - ones;
      if (desc) {
        memset(p, 1, (size_t)ones);
        memset(p + ones, 0, (size_t)zeros);
      } else {
        memset(p, 0, (size_t)zeros);
        memset(p + zeros, 1, (size_t)ones);
      }
    }
  }
  SET_FL(out, desc ? APL_FL_DSC : APL_FL_ASC);
  ctx->stats.idiom_runs++;
  *handled = true;
  return APL_OK;
}

/* ---- O(n) single-pass argmax / argmin (`⊃⍒Y`, `⊃⍋Y`) ---- */

static AplStatus apl_idiom_argext(AplCtx *ctx, const AplAst *ast, AplExprId x_id,
                                  bool is_max, AplArray *out, bool *handled) {
  AplArray x;
  AplStatus st = apl_eval_ref(ctx, ast, x_id, &x);
  if (st != APL_OK) { *handled = true; return st; }
  if (x.rank != 1 || x.count == 0 || (x.elem > APL_F64 && x.elem != APL_CHAR)) {
    apl_release(&x);
    return APL_OK;
  }
  /* Uiua/CBQN sorted-flag O(1) shortcut: first index of asc/dsc vector is already min/max! */
  if ((!is_max && HAS_FL(&x, APL_FL_ASC)) || (is_max && HAS_FL(&x, APL_FL_DSC))) {
    apl_release(&x);
    st = apl_scalar_i64(ctx, (int64_t)ctx->io, out);
    ctx->stats.sorted_hits++;
    ctx->stats.idiom_runs++;
    *handled = true;
    return st;
  }

  uint64_t best = 0;
  if (x.elem == APL_F64) {
    double bv = apl_read_f64_at(&x, x.origin);
    DO_RANGE(i, 1, x.count, {
      double v = apl_read_f64_at(&x, APL_OFF(&x, i));
      if (is_max ? (v > bv) : (v < bv)) { bv = v; best = i; }
    });
  } else if (x.elem == APL_CHAR) {
    uint32_t bv = AT_CHAR(&x, x.origin);
    DO_RANGE(i, 1, x.count, {
      uint32_t v = AT_CHAR(&x, APL_OFF(&x, i));
      if (is_max ? (v > bv) : (v < bv)) { bv = v; best = i; }
    });
  } else {
    int64_t bv = apl_read_i64_at(&x, x.origin);
    DO_RANGE(i, 1, x.count, {
      int64_t v = apl_read_i64_at(&x, APL_OFF(&x, i));
      if (is_max ? (v > bv) : (v < bv)) { bv = v; best = i; }
    });
  }
  apl_release(&x);
  st = apl_scalar_i64(ctx, (int64_t)best + ctx->io, out);
  ctx->stats.idiom_runs++;
  *handled = true;
  return st;
}

/* ---- Flat open-addressed hash + 32-bit Bloom helpers for nub & membership ---- */

static inline uint64_t idiom_canon_f64(double v) {
  if (v == 0.0) v = 0.0;
  uint64_t bits = 0;
  memcpy(&bits, &v, sizeof bits);
  return bits;
}

static inline uint64_t idiom_mix64(uint64_t x) {
  x ^= x >> 30; x *= UINT64_C(0xBF58476D1CE4E5B9);
  x ^= x >> 27; x *= UINT64_C(0x94D049BB133111EB);
  x ^= x >> 31;
  return x;
}

typedef struct { uint64_t key; uint8_t used; } IdiomSetSlot;

static AplStatus apl_idiom_unique(AplCtx *ctx, const AplAst *ast, AplExprId x_id,
                                  AplArray *out, bool *handled) {
  AplArray x;
  AplStatus st = apl_eval_ref(ctx, ast, x_id, &x);
  if (st != APL_OK) { *handled = true; return st; }
  if (x.rank != 1 || (x.elem > APL_F64 && x.elem != APL_CHAR)) {
    apl_release(&x);
    return APL_OK;
  }

  uint64_t n = x.extent[0];
  if (n == 0) {
    uint64_t z[1] = {0};
    st = apl_alloc(ctx, x.elem, 1, z, out);
    apl_release(&x);
    ctx->stats.idiom_runs++;
    *handled = true;
    return st;
  }

  /* Tolerant ⎕CT F64 nub: direct single-buffer pass (no intermediate X⍳X). */
  if (x.elem == APL_F64 && ctx->ct > 0.0) {
    if (n > 512) { apl_release(&x); return APL_OK; }
    uint64_t ext[1] = {n};
    AplArray tmp;
    st = apl_alloc(ctx, APL_F64, 1, ext, &tmp);
    if (st != APL_OK) { apl_release(&x); *handled = true; return st; }
    double *kept = (double *)tmp.owner->data;
    uint64_t w = 0;
    for (uint64_t i = 0; i < n; ++i) {
      double v = apl_read_f64_at(&x, (int64_t)apl_linear_to_offset(&x, i));
      bool seen = false;
      for (uint64_t k = 0; k < w; ++k) {
        if (apl_ct_eq(v, kept[k], ctx->ct)) { seen = true; break; }
      }
      if (!seen) kept[w++] = v;
    }
    apl_release(&x);
    tmp.extent[0] = w;
    tmp.count = w;
    *out = tmp;
    ctx->stats.idiom_runs++;
    *handled = true;
    return APL_OK;
  }

  size_t cap = 16;
  while (cap < (size_t)n * 2u) cap <<= 1;
  size_t mask = cap - 1;
  size_t bwords = cap / 8;
  if (bwords < 8) bwords = 8;
  size_t bmask = bwords - 1;

  IdiomSetSlot *tab = (IdiomSetSlot *)calloc(cap, sizeof *tab);
  uint32_t *bloom = (uint32_t *)calloc(bwords, sizeof *bloom);
  AplArray tmp;
  uint64_t ext[1] = {n};
  st = apl_alloc(ctx, x.elem, 1, ext, &tmp);
  if (!tab || !bloom || st != APL_OK) {
    free(tab); free(bloom);
    if (st == APL_OK) apl_release(&tmp);
    apl_release(&x);
    *handled = true;
    return st != APL_OK ? st : apl_set_err(ctx, APL_ERR_OOM, "WS FULL");
  }

  bool char_mode = (x.elem == APL_CHAR);
  bool int_mode = (x.elem != APL_F64 && !char_mode);
  size_t esz = apl_elem_size(x.elem);
  uint64_t w = 0;
  for (uint64_t i = 0; i < n; ++i) {
    int64_t off = (int64_t)apl_linear_to_offset(&x, i);
    uint64_t key = char_mode ? (uint64_t)*(const uint32_t *)(x.owner->data + off)
                 : int_mode  ? (uint64_t)apl_read_i64_at(&x, off)
                             : idiom_canon_f64(apl_read_f64_at(&x, off));
    uint64_t h = idiom_mix64(key);
    uint32_t bm = (1u << (h & 31u)) | (1u << ((h >> 5) & 31u));
    bool seen = false;
    if ((bloom[(h >> 10) & bmask] & bm) == bm) {
      size_t slot = (size_t)h & mask;
      for (;;) {
        if (!tab[slot].used) break;
        if (tab[slot].key == key) { seen = true; break; }
        slot = (slot + 1) & mask;
      }
    }
    if (!seen) {
      bloom[(h >> 10) & bmask] |= bm;
      size_t slot = (size_t)h & mask;
      while (tab[slot].used) slot = (slot + 1) & mask;
      tab[slot] = (IdiomSetSlot){key, 1};
      memcpy(tmp.owner->data + (w++) * esz, x.owner->data + off, esz);
    }
  }

  free(tab);
  free(bloom);
  apl_release(&x);
  tmp.extent[0] = w;
  tmp.count = w;
  apl_update_i64_range(&tmp);
  *out = tmp;
  ctx->stats.idiom_runs++;
  *handled = true;
  return APL_OK;
}

static AplStatus apl_idiom_member(AplCtx *ctx, const AplAst *ast, AplExprId x_id,
                                  AplExprId y_id, AplArray *out, bool *handled) {
  AplArray x, y;
  AplStatus st = apl_eval_ref(ctx, ast, y_id, &y);
  if (st != APL_OK) { *handled = true; return st; }
  st = apl_eval_ref(ctx, ast, x_id, &x);
  if (st != APL_OK) { apl_release(&y); *handled = true; return st; }
  if (x.rank != 1 ||
      (x.elem > APL_F64 && x.elem != APL_CHAR) ||
      (y.elem > APL_F64 && y.elem != APL_CHAR) ||
      ((x.elem == APL_CHAR) != (y.elem == APL_CHAR))) {
    apl_release(&x); apl_release(&y);
    return APL_OK;
  }

  st = apl_alloc(ctx, APL_BOOL, y.rank, y.extent, out);
  if (st != APL_OK) { apl_release(&x); apl_release(&y); *handled = true; return st; }
  if (y.count == 0) {
    apl_release(&x); apl_release(&y);
    ctx->stats.idiom_runs++;
    *handled = true;
    return APL_OK;
  }

  uint64_t nx = x.extent[0];
  if (nx == 0) {
    memset(out->owner->data, 0, (size_t)y.count);
    apl_update_i64_range(out);
    apl_release(&x); apl_release(&y);
    ctx->stats.idiom_runs++;
    *handled = true;
    return APL_OK;
  }

  if ((x.elem == APL_F64 || y.elem == APL_F64) && ctx->ct > 0.0) {
    if (nx > 512) { apl_release(out); apl_release(&x); apl_release(&y); return APL_OK; }
    for (uint64_t i = 0; i < y.count; ++i) {
      double vy = apl_read_f64_at(&y, (int64_t)apl_linear_to_offset(&y, i));
      uint8_t found = 0;
      for (uint64_t j = 0; j < nx; ++j) {
        if (apl_ct_eq(vy, apl_read_f64_at(&x, (int64_t)apl_linear_to_offset(&x, j)), ctx->ct)) {
          found = 1;
          break;
        }
      }
      out->owner->data[i] = found;
    }
    apl_release(&x); apl_release(&y);
    apl_update_i64_range(out);
    ctx->stats.idiom_runs++;
    *handled = true;
    return APL_OK;
  }

  bool char_mode = (x.elem == APL_CHAR);
  bool int_mode = (!char_mode && x.elem != APL_F64 && y.elem != APL_F64);
  size_t cap = 16;
  while (cap < (size_t)nx * 2u) cap <<= 1;
  size_t mask = cap - 1;
  size_t bwords = cap / 8;
  if (bwords < 8) bwords = 8;
  size_t bmask = bwords - 1;

  IdiomSetSlot *tab = (IdiomSetSlot *)calloc(cap, sizeof *tab);
  uint32_t *bloom = (uint32_t *)calloc(bwords, sizeof *bloom);
  if (!tab || !bloom) {
    free(tab); free(bloom); apl_release(out); apl_release(&x); apl_release(&y);
    *handled = true;
    return apl_set_err(ctx, APL_ERR_OOM, "WS FULL");
  }

  for (uint64_t i = 0; i < nx; ++i) {
    int64_t off = (int64_t)apl_linear_to_offset(&x, i);
    uint64_t key = char_mode ? (uint64_t)*(const uint32_t *)(x.owner->data + off)
                 : int_mode  ? (uint64_t)apl_read_i64_at(&x, off)
                             : idiom_canon_f64(apl_read_f64_at(&x, off));
    uint64_t h = idiom_mix64(key);
    uint32_t bm = (1u << (h & 31u)) | (1u << ((h >> 5) & 31u));
    bloom[(h >> 10) & bmask] |= bm;
    size_t slot = (size_t)h & mask;
    for (;;) {
      if (!tab[slot].used) { tab[slot] = (IdiomSetSlot){key, 1}; break; }
      if (tab[slot].key == key) break;
      slot = (slot + 1) & mask;
    }
  }

  for (uint64_t i = 0; i < y.count; ++i) {
    int64_t off = (int64_t)apl_linear_to_offset(&y, i);
    uint64_t key = char_mode ? (uint64_t)*(const uint32_t *)(y.owner->data + off)
                 : int_mode  ? (uint64_t)apl_read_i64_at(&y, off)
                             : idiom_canon_f64(apl_read_f64_at(&y, off));
    uint64_t h = idiom_mix64(key);
    uint32_t bm = (1u << (h & 31u)) | (1u << ((h >> 5) & 31u));
    uint8_t found = 0;
    if ((bloom[(h >> 10) & bmask] & bm) == bm) {
      size_t slot = (size_t)h & mask;
      for (;;) {
        if (!tab[slot].used) break;
        if (tab[slot].key == key) { found = 1; break; }
        slot = (slot + 1) & mask;
      }
    }
    out->owner->data[i] = found;
  }

  free(tab);
  free(bloom);
  apl_release(&x);
  apl_release(&y);
  apl_update_i64_range(out);
  ctx->stats.idiom_runs++;
  *handled = true;
  return APL_OK;
}

/* ---- Leading-ones count (`+/ ∧\ B` on canonical bool vectors) ---- */

static AplStatus apl_idiom_leading_ones(AplCtx *ctx, const AplAst *ast,
                                        AplExprId x_id, AplArray *out,
                                        bool *handled) {
  AplArray x;
  AplStatus st = apl_eval_ref(ctx, ast, x_id, &x);
  if (st != APL_OK) { *handled = true; return st; }
  if (x.rank != 1 || x.elem != APL_BOOL) { apl_release(&x); return APL_OK; }

  int64_t cnt = 0;
  if (x.contiguous) {
    const uint8_t *p = x.owner->data + x.origin;
    while ((uint64_t)cnt < x.count && p[cnt]) cnt++;
  } else {
    while ((uint64_t)cnt < x.count &&
           x.owner->data[apl_linear_to_offset(&x, (uint64_t)cnt)])
      cnt++;
  }
  apl_release(&x);
  st = apl_scalar_i64(ctx, cnt, out);
  ctx->stats.idiom_runs++;
  *handled = true;
  return st;
}

/* ---- Short-circuiting all/any comparisons (`∧/ X cmp Y`, `∨/ X cmp Y`) ---- */

static inline bool idiom_cmp_f64_ct(uint8_t prim, double a, double b, double ct) {
  switch (prim) {
  case APL_P_LT: return apl_ct_lt(a, b, ct);
  case APL_P_LE: return apl_ct_le(a, b, ct);
  case APL_P_EQ: return apl_ct_eq(a, b, ct);
  case APL_P_GE: return apl_ct_ge(a, b, ct);
  case APL_P_GT: return apl_ct_gt(a, b, ct);
  case APL_P_NE: return !apl_ct_eq(a, b, ct);
  default: return false;
  }
}

static inline bool idiom_cmp_i64(uint8_t prim, int64_t a, int64_t b) {
  switch (prim) {
  case APL_P_LT: return a < b;
  case APL_P_LE: return a <= b;
  case APL_P_EQ: return a == b;
  case APL_P_GE: return a >= b;
  case APL_P_GT: return a > b;
  case APL_P_NE: return a != b;
  default: return false;
  }
}

static AplStatus apl_idiom_quant_cmp(AplCtx *ctx, const AplAst *ast, bool is_all,
                                     uint8_t cmp_prim, AplExprId x_id,
                                     AplExprId y_id, AplArray *out,
                                     bool *handled) {
  AplArray x, y;
  AplStatus st = apl_eval_ref(ctx, ast, y_id, &y);
  if (st != APL_OK) { *handled = true; return st; }
  st = apl_eval_ref(ctx, ast, x_id, &x);
  if (st != APL_OK) { apl_release(&y); *handled = true; return st; }

  if (x.elem > APL_F64 || y.elem > APL_F64) {
    apl_release(&x); apl_release(&y);
    return APL_OK;
  }
  bool xs = (x.count == 1), ys = (y.count == 1);
  if (!((x.rank == 1 && y.rank == 1 && x.extent[0] == y.extent[0]) ||
        (x.rank == 1 && ys) || (y.rank == 1 && xs))) {
    apl_release(&x); apl_release(&y);
    return APL_OK;
  }
  uint64_t n = (x.rank == 1) ? x.extent[0] : y.extent[0];
  bool res = is_all;
  bool use_f64 = (x.elem == APL_F64 || y.elem == APL_F64);
  DO(n, {
    int64_t ox = APL_OFF_BCAST(&x, xs, i);
    int64_t oy = APL_OFF_BCAST(&y, ys, i);
    bool c = use_f64 ? idiom_cmp_f64_ct(cmp_prim, apl_read_f64_at(&x, ox), apl_read_f64_at(&y, oy), ctx->ct)
                     : idiom_cmp_i64(cmp_prim, apl_read_i64_at(&x, ox), apl_read_i64_at(&y, oy));
    if (is_all && !c) { res = false; break; }
    if (!is_all && c) { res = true; break; }
  });
  apl_release(&x);
  apl_release(&y);
  st = apl_scalar_bool(ctx, res ? 1u : 0u, out);
  ctx->stats.idiom_runs++;
  *handled = true;
  return st;
}

/* ---- Fused nearest-integer rounding (`⌊ 0.5 + X`) ---- */

static AplStatus apl_idiom_round_nearest(AplCtx *ctx, const AplAst *ast,
                                         AplExprId x_id, AplArray *out,
                                         bool *handled) {
  AplArray x;
  AplStatus st = apl_eval_ref(ctx, ast, x_id, &x);
  if (st != APL_OK) { *handled = true; return st; }
  if (x.elem > APL_F64) { apl_release(&x); return APL_OK; }
  st = apl_alloc(ctx, APL_F64, x.rank, x.extent, out);
  if (st != APL_OK) { apl_release(&x); *handled = true; return st; }
  double *dst = out->owner ? (double *)out->owner->data : NULL;
  for (uint64_t i = 0; i < x.count; ++i) {
    double v = apl_ct_floor(apl_read_f64_at(&x, (int64_t)apl_linear_to_offset(&x, i)) + 0.5, ctx->ct);
    if (!ctx->fast_math && !isfinite(v)) {
      apl_release(out); apl_release(&x);
      return APL_OK;
    }
    dst[i] = v;
  }
  apl_release(&x);
  ctx->stats.idiom_runs++;
  *handled = true;
  return APL_OK;
}

/* ---- Single-pass divisibility count (`+/ 0 = d | X`) ---- */

static AplStatus apl_idiom_count_divisible(AplCtx *ctx, const AplAst *ast,
                                           AplExprId d_id, AplExprId x_id,
                                           AplArray *out, bool *handled) {
  AplArray d, x;
  AplStatus st = apl_eval_ref(ctx, ast, x_id, &x);
  if (st != APL_OK) { *handled = true; return st; }
  st = apl_eval_ref(ctx, ast, d_id, &d);
  if (st != APL_OK) { apl_release(&x); *handled = true; return st; }
  if (x.rank != 1 || x.elem > APL_I64 || d.count != 1 || d.elem > APL_I64) {
    apl_release(&d); apl_release(&x);
    return APL_OK;
  }
  int64_t dv = apl_read_i64_at(&d, d.origin);
  apl_release(&d);
  if (dv == 0 || dv == -1) { apl_release(&x); return APL_OK; }

  int64_t cnt = 0;
  for (uint64_t i = 0; i < x.count; ++i) {
    int64_t v = apl_read_i64_at(&x, (int64_t)apl_linear_to_offset(&x, i));
    if ((v % dv) == 0) cnt++;
  }
  apl_release(&x);
  st = apl_scalar_i64(ctx, cnt, out);
  ctx->stats.idiom_runs++;
  *handled = true;
  return st;
}

#include "idioms_gen.h"

AplStatus apl_try_eval_idiom(AplCtx *ctx, const AplAst *ast, AplExprId id,
                             AplArray *out, bool *handled) {
  *handled = false;
  return apl_match_and_run_idiom(ctx, ast, id, out, handled);
}
