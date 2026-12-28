/* Compiled APLcart / Dyalog Idiom Recognizer & Fast Algorithmic Implementations.
 *
 * Uses the auto-generated static C matcher in `idioms_gen.h` (produced by
 * `tools/gen_apl_idioms.py` from `apl/idioms.rules`) to intercept canonical
 * multi-primitive APL idioms before generic evaluation and execute asymptotically
 * superior single-pass kernels:
 *   - Y[⍋Y] / Y[⍒Y]         -> O(n) pooled counting/radix sort or AIR_DEFINE_SORT
 *   - ⊃⍒Y / ⊃⍋Y             -> O(n) single-pass argmax/argmin (O(1) if sorted)
 *   - ((Y⍳Y)=⍳≢Y)/Y         -> O(n) range-bitset or flat hash + 32-bit Bloom nub
 *   - (X⍳Y)<≢X, ∨/Y∘.=X     -> O(n+m) Bloom-filtered membership (vs O(n*m))
 *   - +/∧\B                 -> O(k) ctzll / early-exit leading-ones count
 *   - ∧/(X cmp Y), ∨/(X cmp Y) -> short-circuiting single-pass comparison
 *   - ⌊0.5+X                -> single-pass nearest-integer round
 *   - +/0=d|X               -> single-pass divisibility count
 *   - M/⍳≢X, M/⍳N           -> direct bitset-ctzll `where` (no `⍳N` allocation) */
#include "apl.h"
#include "air/sort.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Structural AST equality for repeated `$x` idiom captures (bounded depth). */
Z bool apl_ast_same_expr_rec(const AplAst *ast, AplExprId a, AplExprId b, int dep) {
  P(dep > 32, false);
  P(a == b, true);
  P(!a || !b || a >= ast->len || b >= ast->len, false);
  const AplNode *na = &ast->nodes[a], *nb = &ast->nodes[b];
  P(na->kind != nb->kind || na->prim != nb->prim ||
    na->mod != nb->mod || na->flags != nb->flags, false);
  SW(na->kind) {
    CS(APL_N_VAR,      R na->name_hash == nb->name_hash && strcmp(na->name, nb->name) == 0);
    CS(APL_N_DFN_ARG,  R true);
    CS(APL_N_PRIM,     R true);
    CS(APL_N_LITERAL,  R apl_arrays_equal(&na->lit, &nb->lit, 0.0));
    CS(APL_N_DERIVED1, R apl_ast_same_expr_rec(ast, na->a, nb->a, dep + 1));
    CS(APL_N_MONAD,    R apl_ast_same_expr_rec(ast, na->a, nb->a, dep + 1) &&
                         apl_ast_same_expr_rec(ast, na->b, nb->b, dep + 1));
    CS(APL_N_INDEX,    R apl_ast_same_expr_rec(ast, na->a, nb->a, dep + 1) &&
                         apl_ast_same_expr_rec(ast, na->b, nb->b, dep + 1));
    CS(APL_N_TRAIN2,   R apl_ast_same_expr_rec(ast, na->a, nb->a, dep + 1) &&
                         apl_ast_same_expr_rec(ast, na->b, nb->b, dep + 1));
    CS(APL_N_DERIVED2, R apl_ast_same_expr_rec(ast, na->a, nb->a, dep + 1) &&
                         apl_ast_same_expr_rec(ast, na->b, nb->b, dep + 1));
    CS(APL_N_DYAD,     R apl_ast_same_expr_rec(ast, na->a, nb->a, dep + 1) &&
                         apl_ast_same_expr_rec(ast, na->b, nb->b, dep + 1) &&
                         apl_ast_same_expr_rec(ast, na->c, nb->c, dep + 1));
    CS(APL_N_TRAIN3,   R apl_ast_same_expr_rec(ast, na->a, nb->a, dep + 1) &&
                         apl_ast_same_expr_rec(ast, na->b, nb->b, dep + 1) &&
                         apl_ast_same_expr_rec(ast, na->c, nb->c, dep + 1));
    CD R false;
  }
}

Z bool apl_ast_same_expr(const AplAst *ast, AplExprId a, AplExprId b) {
  R apl_ast_same_expr_rec(ast, a, b, 0);
}

Z bool apl_ast_is_scalar_lit(const AplAst *ast, AplExprId id, E want) {
  P(!id || id >= ast->len, false);
  const AplNode *n = &ast->nodes[id];
  P(n->kind != APL_N_LITERAL || !IS_SCALAR(&n->lit), false);
  R apl_read_f64_at(&n->lit, n->lit.origin) == want;
}

/* ---- Direct in-place sort via AIR_DEFINE_SORT (zero permutation array) ---- */

#define APL_LT(a, b) ((a) < (b))
#define APL_GT(a, b) ((a) > (b))
AIR_DEFINE_SORT(apl_dir_sort_i8_asc,   I8, APL_LT)
AIR_DEFINE_SORT(apl_dir_sort_i8_desc,  I8, APL_GT)
AIR_DEFINE_SORT(apl_dir_sort_i16_asc,  H,  APL_LT)
AIR_DEFINE_SORT(apl_dir_sort_i16_desc, H,  APL_GT)
AIR_DEFINE_SORT(apl_dir_sort_i32_asc,  W,  APL_LT)
AIR_DEFINE_SORT(apl_dir_sort_i32_desc, W,  APL_GT)
AIR_DEFINE_SORT(apl_dir_sort_i64_asc,  J,  APL_LT)
AIR_DEFINE_SORT(apl_dir_sort_i64_desc, J,  APL_GT)
AIR_DEFINE_SORT(apl_dir_sort_f64_asc,  E,  APL_LT)
AIR_DEFINE_SORT(apl_dir_sort_f64_desc, E,  APL_GT)
AIR_DEFINE_SORT(apl_dir_sort_u32_asc,  C,  APL_LT)
AIR_DEFINE_SORT(apl_dir_sort_u32_desc, C,  APL_GT)

/* O(n) counting sort for bounded-range integer vectors (using AplCtx's pool
 * to avoid glibc >128KB mmap page faults, plus 64-bit packed run fills for
 * narrow I8/I16/I32), and pooled 8-bit L1/dTLB-friendly LSD radix sort (256
 * buckets = 1KB L1 histogram, <=256 write streams = zero TLB thrash). */
#define APL_FILL_RUN_I8(p, w, c, v) do { \
  memset((p) + (w), (B)(v), (size_t)(c)); (w) += (c); \
} while (0)
#define APL_FILL_RUN_I16(p, w, c, v) do { \
  H _v = (H)(v); UJ _u = (UJ)(UH)_v * UINT64_C(0x0001000100010001); \
  while ((c) >= 4u) { memcpy((p) + (w), &_u, 8); (w) += 4u; (c) -= 4u; } \
  while ((c)--) (p)[(w)++] = _v; \
} while (0)
#define APL_FILL_RUN_I32(p, w, c, v) do { \
  W _v = (W)(v); UJ _u = (UJ)(UW)_v | ((UJ)(UW)_v << 32); \
  while ((c) >= 2u) { memcpy((p) + (w), &_u, 8); (w) += 2u; (c) -= 2u; } \
  if (c) (p)[(w)++] = _v; \
} while (0)
#define APL_FILL_RUN_I64(p, w, c, v) do { \
  J _v = (J)(v); while ((c)--) (p)[(w)++] = _v; \
} while (0)

#define APL_DEFINE_INT_FAST_SORT(NAME, T, ELEM, FILL_RUN, ASC_FN, DESC_FN) \
Z V NAME(AplCtx *ctx, const T *src, T *dst, UJ n, J lo, J hi, bool desc) { \
  UJ span = (UJ)hi - (UJ)lo; \
  if (!span) { UJ w = 0, c = n; FILL_RUN(dst, w, c, (T)lo); R; } \
  if (span <= 262144u && span <= n * 2u) { \
    UW stk[2048], *cnt = NULL; AplArray ca; bool pooled = false; \
    if (span < 2048u) { cnt = stk; memset(stk, 0, ((size_t)span + 1u) * 4); } \
    else { \
      UJ cext[1] = {span + 1u}; \
      if (apl_alloc(ctx, APL_I32, 1, cext, &ca) == APL_OK) { \
        cnt = (UW *)ca.owner->data; memset(cnt, 0, ((size_t)span + 1u) * 4); pooled = true; \
      } \
    } \
    if (cnt) { \
      UJ i = 0; \
      for (; i + 4 <= n; i += 4) { \
        cnt[(UJ)(J)src[i]   - (UJ)lo]++; cnt[(UJ)(J)src[i+1] - (UJ)lo]++; \
        cnt[(UJ)(J)src[i+2] - (UJ)lo]++; cnt[(UJ)(J)src[i+3] - (UJ)lo]++; \
      } \
      for (; i < n; ++i) cnt[(UJ)(J)src[i] - (UJ)lo]++; \
      UJ w = 0; \
      if (!desc) { DOK(k, span + 1u, { UW c = cnt[k]; if (c) { T v = (T)(J)((UJ)lo + k); FILL_RUN(dst, w, c, v); } }); } \
      else       { DOK_REV(k, span + 1u, { UW c = cnt[k]; if (c) { T v = (T)(J)((UJ)lo + k); FILL_RUN(dst, w, c, v); } }); } \
      if (pooled) REL(ca); \
      R; \
    } \
  } \
  if (n >= 512u) { \
    AplArray sc; UJ sext[1] = {n}; \
    if (apl_alloc(ctx, (ELEM), 1, sext, &sc) == APL_OK) { \
      T *tmp = (T *)sc.owner->data; \
      UJ base = desc ? (UJ)hi : (UJ)lo; \
      int np = span <= 0xFFFFu ? 2 : span <= 0xFFFFFFu ? 3 : span <= 0xFFFFFFFFULL ? 4 : 8; \
      UW hist[8][256] = {{0}}; \
      DO(n, { UJ k = desc ? (base - (UJ)(J)src[i]) : ((UJ)(J)src[i] - base); \
              DOK(p, (UJ)np, hist[p][(k >> (p * 8)) & 255u]++); }); \
      int act[8], na = 0; \
      DOK(p, (UJ)np, { bool one = false; DOK(b, 256u, if (hist[p][b] == n) { one = true; break; }); if (!one) act[na++] = (int)p; }); \
      if (!na) { memcpy(dst, src, (size_t)n * sizeof(T)); REL(sc); R; } \
      const T *cur = src; T *out = (na & 1) ? dst : tmp; \
      DOK(ai, (UJ)na, { \
        unsigned sh = (unsigned)(act[ai] * 8); UW *cnt = hist[act[ai]], sum = 0; \
        DOK(b, 256u, { UW c = cnt[b]; cnt[b] = sum; sum += c; }); \
        if (!desc) DO(n, out[cnt[(((UJ)(J)cur[i] - base) >> sh) & 255u]++] = cur[i]); \
        else       DO(n, out[cnt[((base - (UJ)(J)cur[i]) >> sh) & 255u]++] = cur[i]); \
        cur = out; out = (out == dst) ? tmp : dst; \
      }); \
      REL(sc); R; \
    } \
  } \
  memcpy(dst, src, (size_t)n * sizeof(T)); \
  if (desc) DESC_FN(dst, (size_t)n); else ASC_FN(dst, (size_t)n); \
}

APL_DEFINE_INT_FAST_SORT(apl_fast_sort_i8,  I8, APL_I8,  APL_FILL_RUN_I8,  apl_dir_sort_i8_asc,  apl_dir_sort_i8_desc)
APL_DEFINE_INT_FAST_SORT(apl_fast_sort_i16, H,  APL_I16, APL_FILL_RUN_I16, apl_dir_sort_i16_asc, apl_dir_sort_i16_desc)
APL_DEFINE_INT_FAST_SORT(apl_fast_sort_i32, W,  APL_I32, APL_FILL_RUN_I32, apl_dir_sort_i32_asc, apl_dir_sort_i32_desc)
APL_DEFINE_INT_FAST_SORT(apl_fast_sort_i64, J,  APL_I64, APL_FILL_RUN_I64, apl_dir_sort_i64_asc, apl_dir_sort_i64_desc)

Z V apl_dispatch_int_sort(AplCtx *ctx, B elem, const B *src, B *dst, UJ n, J lo, J hi, bool desc) {
  SW(elem) {
    CS(APL_I8,  apl_fast_sort_i8(ctx,  (const I8 *)src, (I8 *)dst, n, lo, hi, desc));
    CS(APL_I16, apl_fast_sort_i16(ctx, (const H *)src,  (H *)dst,  n, lo, hi, desc));
    CS(APL_I32, apl_fast_sort_i32(ctx, (const W *)src,  (W *)dst,  n, lo, hi, desc));
    CS(APL_I64, apl_fast_sort_i64(ctx, (const J *)src,  (J *)dst,  n, lo, hi, desc));
    CD break;
  }
}

Z AplStatus apl_idiom_sort(AplCtx *ctx, const AplAst *ast, AplExprId x_id,
                           bool desc, AplArray *out, bool *handled) {
  AplArray x;
  TRY_H(apl_eval_opt(ctx, ast, x_id, &x));
  P_REL(!IS_VEC(&x) || (x.elem > APL_F64 && x.elem != APL_CHAR), x, APL_OK);
  /* Uiua/CBQN sorted-flag O(1) shortcut: sorting an already-sorted vector is a zero-copy retain. */
  if ((!desc && HAS_FL(&x, APL_FL_ASC)) || (desc && HAS_FL(&x, APL_FL_DSC))) {
    *out = x; ctx->stats.sorted_hits++; IDIOM_DONE(APL_OK);
  }

  /* Fast zero-clone integer sort: allocate out directly and sort from contiguous x. */
  if (x.count >= 2 && x.contiguous && x.elem >= APL_I8 && x.elem <= APL_I64) {
    UJ n = x.count; J lo = 0, hi = 0;
    if (x.owner && x.owner->range_known) { lo = x.owner->lo; hi = x.owner->hi; }
    else {
      lo = hi = apl_read_i64_at(&x, x.origin);
      DO_RANGE(i, 1, n, { J v = apl_read_i64_at(&x, APL_OFF(&x, i)); if (v < lo) lo = v; if (v > hi) hi = v; });
    }
    TRY_H_REL(apl_alloc(ctx, x.elem, 1, x.extent, out), &x);
    apl_dispatch_int_sort(ctx, x.elem, x.owner->data + x.origin, out->owner->data, n, lo, hi, desc);
    REL(x); RANGE_SET(out, lo, hi); SET_FL(out, desc ? APL_FL_DSC : APL_FL_ASC);
    IDIOM_DONE(APL_OK);
  }

  AplStatus st = apl_clone_contiguous(ctx, &x, out);
  REL(x);
  if (st != APL_OK) { *handled = true; R st; }

  UJ n = out->count;
  if (n >= 2) {
    if (out->elem == APL_F64) {
      if (desc) apl_dir_sort_f64_desc(PTR_F64(out), (size_t)n);
      else      apl_dir_sort_f64_asc(PTR_F64(out), (size_t)n);
    } else if (out->elem == APL_CHAR) {
      if (desc) apl_dir_sort_u32_desc(PTR_CHAR(out), (size_t)n);
      else      apl_dir_sort_u32_asc(PTR_CHAR(out), (size_t)n);
    } else if (out->elem == APL_BIT) {
      UJ *wp = PTR_BIT(out), nw = apl_bit_words(n), ones = 0, tm = BIT_TAIL(n);
      DO(nw, ones += (UJ)__builtin_popcountll(i + 1 == nw ? (wp[i] & tm) : wp[i]));
      memset(wp, 0, (size_t)nw * 8u);
      DO_RANGE(b, desc ? 0 : (n - ones), desc ? ones : n, wp[b >> 6] |= UINT64_C(1) << (b & 63));
    } else if (out->elem == APL_BOOL) {
      B *p = PTR_BOOL(out); UJ ones = 0;
      DO(n, ones += p[i]);
      UJ z = n - ones;
      if (desc) { memset(p, 1, (size_t)ones); memset(p + ones, 0, (size_t)z); }
      else      { memset(p, 0, (size_t)z);    memset(p + z, 1, (size_t)ones); }
    } else {
      if (!out->owner->range_known) apl_update_i64_range(out);
      apl_dispatch_int_sort(ctx, out->elem, out->owner->data, out->owner->data,
                            n, out->owner->lo, out->owner->hi, desc);
    }
  }
  SET_FL(out, desc ? APL_FL_DSC : APL_FL_ASC);
  IDIOM_DONE(APL_OK);
}

/* ---- O(n) single-pass argmax / argmin (`⊃⍒Y`, `⊃⍋Y`) ---- */

Z AplStatus apl_idiom_argext(AplCtx *ctx, const AplAst *ast, AplExprId x_id,
                             bool is_max, AplArray *out, bool *handled) {
  AplArray x;
  TRY_H(apl_eval_opt(ctx, ast, x_id, &x));
  P_REL(!IS_VEC(&x) || !x.count || (x.elem > APL_F64 && x.elem != APL_CHAR), x, APL_OK);
  if ((!is_max && HAS_FL(&x, APL_FL_ASC)) || (is_max && HAS_FL(&x, APL_FL_DSC))) {
    REL(x); ctx->stats.sorted_hits++;
    IDIOM_DONE(apl_scalar_i64(ctx, (J)ctx->io, out));
  }
  UJ best = 0;
  if (x.elem == APL_F64) {
    E bv = apl_read_f64_at(&x, x.origin);
    DO_RANGE(i, 1, x.count, { E v = apl_read_f64_at(&x, APL_OFF(&x, i)); if (is_max ? v > bv : v < bv) { bv = v; best = i; } });
  } else if (x.elem == APL_CHAR) {
    C bv = AT_CHAR(&x, x.origin);
    DO_RANGE(i, 1, x.count, { C v = AT_CHAR(&x, APL_OFF(&x, i)); if (is_max ? v > bv : v < bv) { bv = v; best = i; } });
  } else {
    J bv = apl_read_i64_at(&x, x.origin);
    DO_RANGE(i, 1, x.count, { J v = apl_read_i64_at(&x, APL_OFF(&x, i)); if (is_max ? v > bv : v < bv) { bv = v; best = i; } });
  }
  REL(x);
  IDIOM_DONE(apl_scalar_i64(ctx, (J)best + ctx->io, out));
}

/* ---- Flat open-addressed hash + 32-bit Bloom helpers for nub & membership ---- */

ZI UJ idiom_canon_f64(E v) { UJ b = 0; if (v == 0.0) v = 0.0; memcpy(&b, &v, 8); R b; }
ZI UJ idiom_mix64(UJ x) {
  x ^= x >> 30; x *= UINT64_C(0xBF58476D1CE4E5B9);
  x ^= x >> 27; x *= UINT64_C(0x94D049BB133111EB);
  R x ^ (x >> 31);
}
ZI UJ idiom_elem_key(const AplArray *a, J off, bool cm, bool im) {
  R cm ? (UJ)AT_CHAR(a, off) : im ? (UJ)apl_read_i64_at(a, off) : idiom_canon_f64(apl_read_f64_at(a, off));
}
ZI UW bloom_bits(UJ h) { R (1u << (h & 31u)) | (1u << ((h >> 5) & 31u)); }

typedef struct { UJ key; B used; } IdiomSetSlot;

Z AplStatus apl_idiom_unique(AplCtx *ctx, const AplAst *ast, AplExprId x_id,
                             AplArray *out, bool *handled) {
  AplArray x;
  TRY_H(apl_eval_opt(ctx, ast, x_id, &x));
  P_REL(!IS_VEC(&x) || (x.elem > APL_F64 && x.elem != APL_CHAR), x, APL_OK);
  UJ n = x.extent[0];
  if (!n) { UJ z[1] = {0}; AplStatus st = apl_alloc(ctx, x.elem, 1, z, out); REL(x); IDIOM_DONE(st); }

  /* Range-bitset nub for bounded integer vectors: O(n) with zero hashing,
   * L1 stack bitset for ranges <= 16384, and early exit when w == span + 1. */
  if (IS_INT(x.elem) && x.elem != APL_BIT && x.contiguous && n >= 16) {
    J lo = 0, hi = 0;
    if (x.owner && x.owner->range_known) { lo = x.owner->lo; hi = x.owner->hi; }
    else {
      lo = hi = apl_read_i64_at(&x, x.origin);
      DO_RANGE(i, 1, n, { J v = apl_read_i64_at(&x, APL_OFF(&x, i)); if (v < lo) lo = v; if (v > hi) hi = v; });
    }
    UJ span = (UJ)hi - (UJ)lo;
    if (span < (UINT64_C(1) << 20)) {
      UJ nw = (span >> 6) + 1u, stk[256];
      UJ *bs = (nw <= 256u) ? stk : (UJ *)calloc((size_t)nw, 8);
      if (bs) {
        if (bs == stk) memset(stk, 0, (size_t)nw * 8);
        AplArray tmp; UJ max_u = span + 1u, ext[1] = {MIN2(n, max_u)};
        AplStatus st = apl_alloc(ctx, x.elem, 1, ext, &tmp);
        if (st != APL_OK) { if (bs != stk) free(bs); REL(x); *handled = true; R st; }
        UJ w = 0;
        #define APL_NUB_BS(T) do { \
          const T *sp = (const T *)(x.owner->data + x.origin); \
          T *dp = (T *)tmp.owner->data; \
          DO(n, { T raw = sp[i]; UJ u = (UJ)(J)raw - (UJ)lo, bit = UINT64_C(1) << (u & 63u); \
                  if (!(bs[u >> 6] & bit)) { bs[u >> 6] |= bit; dp[w++] = raw; if (w == max_u) break; } }); \
        } while (0)
        DISPATCH_INT(x.elem, APL_NUB_BS);
        #undef APL_NUB_BS
        if (bs != stk) free(bs);
        REL(x); tmp.extent[0] = tmp.count = w; RANGE_SET(&tmp, lo, hi); *out = tmp;
        IDIOM_DONE(APL_OK);
      }
    }
  }

  /* Tolerant ⎕CT F64 nub: direct single-buffer pass (no intermediate X⍳X). */
  if (x.elem == APL_F64 && ctx->ct > 0.0) {
    P_REL(n > 512, x, APL_OK);
    AplArray tmp; UJ ext[1] = {n};
    TRY_H_REL(apl_alloc(ctx, APL_F64, 1, ext, &tmp), &x);
    E *kept = PTR_F64(&tmp); UJ w = 0;
    DO(n, {
      E v = apl_read_f64_at(&x, APL_OFF(&x, i)); bool seen = false;
      /* Tolerant equality is not transitive: index-of checks every prior
       * input, including elements removed from the result. */
      DOK(k, i, if (apl_ct_eq(apl_read_f64_at(&x, APL_OFF(&x, k)), v,
                              ctx->ct)) { seen = true; break; });
      if (!seen) kept[w++] = v;
    });
    REL(x); tmp.extent[0] = tmp.count = w; *out = tmp;
    IDIOM_DONE(APL_OK);
  }

  size_t cap = 16; while (cap < (size_t)n * 2u) cap <<= 1;
  size_t mask = cap - 1, bw = MAX2(cap / 8, (size_t)8), bmask = bw - 1;
  IdiomSetSlot *tab = (IdiomSetSlot *)calloc(cap, sizeof *tab);
  UW *bloom = (UW *)calloc(bw, 4);
  AplArray tmp; UJ ext[1] = {n};
  AplStatus st = apl_alloc(ctx, x.elem, 1, ext, &tmp);
  if (!tab || !bloom || st != APL_OK) {
    free(tab); free(bloom); if (st == APL_OK) REL(tmp); REL(x);
    *handled = true; R st != APL_OK ? st : apl_set_err(ctx, APL_ERR_OOM, "WS FULL");
  }
  bool cm = x.elem == APL_CHAR, im = (x.elem != APL_F64 && !cm);
  UJ w = 0;
  DO(n, {
    J off = APL_OFF(&x, i); UJ key = idiom_elem_key(&x, off, cm, im), h = idiom_mix64(key);
    UW bm = bloom_bits(h); bool seen = false;
    if ((bloom[(h >> 10) & bmask] & bm) == bm)
      for (size_t s = (size_t)h & mask; tab[s].used; s = (s + 1) & mask)
        if (tab[s].key == key) { seen = true; break; }
    if (!seen) {
      bloom[(h >> 10) & bmask] |= bm;
      size_t s = (size_t)h & mask; while (tab[s].used) s = (s + 1) & mask;
      tab[s] = (IdiomSetSlot){key, 1};
      apl_copy_at(&tmp, w++, &x, off);
    }
  });
  free(tab); free(bloom); REL(x);
  tmp.extent[0] = tmp.count = w; apl_update_i64_range(&tmp); *out = tmp;
  IDIOM_DONE(APL_OK);
}

Z AplStatus apl_idiom_member(AplCtx *ctx, const AplAst *ast, AplExprId x_id,
                             AplExprId y_id, AplArray *out, bool *handled) {
  AplArray x, y;
  TRY_H(apl_eval_opt(ctx, ast, y_id, &y));
  TRY_H_REL(apl_eval_opt(ctx, ast, x_id, &x), &y);
  if (!IS_VEC(&x) || (x.elem > APL_F64 && x.elem != APL_CHAR) ||
      (y.elem > APL_F64 && y.elem != APL_CHAR) ||
      ((x.elem == APL_CHAR) != (y.elem == APL_CHAR))) { REL2(x, y); R APL_OK; }
  TRY_H_REL2(apl_alloc(ctx, APL_BOOL, y.rank, y.extent, out), &x, &y);
  if (!y.count || !x.extent[0]) {
    if (y.count) memset(out->owner->data, 0, (size_t)y.count);
    RANGE_BOOL(out); REL2(x, y); IDIOM_DONE(APL_OK);
  }

  UJ nx = x.extent[0];
  if ((x.elem == APL_F64 || y.elem == APL_F64) && ctx->ct > 0.0) {
    if (nx > 512) { apl_release(out); REL2(x, y); R APL_OK; }
    DO(y.count, {
      E vy = apl_read_f64_at(&y, APL_OFF(&y, i)); B f = 0;
      DOK(j, nx, if (apl_ct_eq(vy, apl_read_f64_at(&x, APL_OFF(&x, j)), ctx->ct)) { f = 1; break; });
      out->owner->data[i] = f;
    });
    REL2(x, y); RANGE_BOOL(out); IDIOM_DONE(APL_OK);
  }

  bool cm = x.elem == APL_CHAR, im = (!cm && x.elem != APL_F64 && y.elem != APL_F64);
  size_t cap = 16; while (cap < (size_t)nx * 2u) cap <<= 1;
  size_t mask = cap - 1, bw = MAX2(cap / 8, (size_t)8), bmask = bw - 1;
  IdiomSetSlot *tab = (IdiomSetSlot *)calloc(cap, sizeof *tab);
  UW *bloom = (UW *)calloc(bw, 4);
  if (!tab || !bloom) {
    free(tab); free(bloom); apl_release(out); REL2(x, y);
    *handled = true; R apl_set_err(ctx, APL_ERR_OOM, "WS FULL");
  }
  DO(nx, {
    UJ key = idiom_elem_key(&x, APL_OFF(&x, i), cm, im), h = idiom_mix64(key);
    bloom[(h >> 10) & bmask] |= bloom_bits(h);
    for (size_t s = (size_t)h & mask; ; s = (s + 1) & mask) {
      if (!tab[s].used) { tab[s] = (IdiomSetSlot){key, 1}; break; }
      if (tab[s].key == key) break;
    }
  });
  DO(y.count, {
    UJ key = idiom_elem_key(&y, APL_OFF(&y, i), cm, im), h = idiom_mix64(key);
    UW bm = bloom_bits(h); B f = 0;
    if ((bloom[(h >> 10) & bmask] & bm) == bm)
      for (size_t s = (size_t)h & mask; tab[s].used; s = (s + 1) & mask)
        if (tab[s].key == key) { f = 1; break; }
    out->owner->data[i] = f;
  });
  free(tab); free(bloom); REL2(x, y); RANGE_BOOL(out);
  IDIOM_DONE(APL_OK);
}

/* ---- Leading-ones count (`+/ ∧\ B` on canonical bool vectors) ---- */

Z AplStatus apl_idiom_leading_ones(AplCtx *ctx, const AplAst *ast, AplExprId x_id,
                                   AplArray *out, bool *handled) {
  AplArray x;
  TRY_H(apl_eval_opt(ctx, ast, x_id, &x));
  P_REL(!IS_VEC(&x) || !IS_BOOL(x.elem), x, APL_OK);
  J cnt = 0;
  if (x.elem == APL_BIT && x.contiguous && (x.origin & 63) == 0) {
    const UJ *sw = PTR_BIT(&x) + (x.origin >> 6);
    UJ n = x.count, nw = apl_bit_words(n);
    cnt = (J)n;
    DO(nw, { UJ inv = ~sw[i]; if (inv) { cnt = (J)MIN2((i << 6) + (UJ)__builtin_ctzll(inv), n); break; } });
  } else {
    while ((UJ)cnt < x.count && apl_read_i64_at(&x, APL_OFF(&x, (UJ)cnt))) cnt++;
  }
  REL(x);
  IDIOM_DONE(apl_scalar_i64(ctx, cnt, out));
}

/* ---- Short-circuiting all/any comparisons (`∧/ X cmp Y`, `∨/ X cmp Y`) ---- */

ZI bool idiom_cmp_f64_ct(B p, E a, E b, E ct) {
  SW(p) {
    CS(APL_P_LT, R apl_ct_lt(a, b, ct)); CS(APL_P_LE, R apl_ct_le(a, b, ct));
    CS(APL_P_EQ, R apl_ct_eq(a, b, ct)); CS(APL_P_GE, R apl_ct_ge(a, b, ct));
    CS(APL_P_GT, R apl_ct_gt(a, b, ct)); CS(APL_P_NE, R !apl_ct_eq(a, b, ct));
    CD R false;
  }
}

ZI bool idiom_cmp_i64(B p, J a, J b) {
  SW(p) {
    CS(APL_P_LT, R a < b);  CS(APL_P_LE, R a <= b); CS(APL_P_EQ, R a == b);
    CS(APL_P_GE, R a >= b); CS(APL_P_GT, R a > b);  CS(APL_P_NE, R a != b);
    CD R false;
  }
}

Z AplStatus apl_idiom_quant_cmp(AplCtx *ctx, const AplAst *ast, bool is_all, B cmp_prim,
                                AplExprId x_id, AplExprId y_id, AplArray *out, bool *handled) {
  AplArray x, y;
  TRY_H(apl_eval_opt(ctx, ast, y_id, &y));
  TRY_H_REL(apl_eval_opt(ctx, ast, x_id, &x), &y);
  if (x.elem > APL_F64 || y.elem > APL_F64) { REL2(x, y); R APL_OK; }
  bool xs = IS_SCALAR(&x), ys = IS_SCALAR(&y);
  if (!((IS_VEC(&x) && IS_VEC(&y) && x.extent[0] == y.extent[0]) ||
        (IS_VEC(&x) && ys) || (IS_VEC(&y) && xs))) { REL2(x, y); R APL_OK; }
  UJ n = IS_VEC(&x) ? x.extent[0] : y.extent[0];
  bool res = is_all, f64 = (x.elem == APL_F64 || y.elem == APL_F64);
  DO(n, {
    J ox = APL_OFF_BCAST(&x, xs, i), oy = APL_OFF_BCAST(&y, ys, i);
    bool c = f64 ? idiom_cmp_f64_ct(cmp_prim, apl_read_f64_at(&x, ox), apl_read_f64_at(&y, oy), ctx->ct)
                 : idiom_cmp_i64(cmp_prim, apl_read_i64_at(&x, ox), apl_read_i64_at(&y, oy));
    if (is_all ? !c : c) { res = !is_all; break; }
  });
  REL2(x, y);
  IDIOM_DONE(apl_scalar_bool(ctx, res ? 1u : 0u, out));
}

/* ---- Fused nearest-integer rounding (`⌊ 0.5 + X`) & divisibility count (`+/ 0 = d | X`) ---- */

Z AplStatus apl_idiom_round_nearest(AplCtx *ctx, const AplAst *ast, AplExprId x_id,
                                    AplArray *out, bool *handled) {
  AplArray x;
  TRY_H(apl_eval_opt(ctx, ast, x_id, &x));
  P_REL(x.elem > APL_F64, x, APL_OK);
  TRY_H_REL(apl_alloc(ctx, APL_F64, x.rank, x.extent, out), &x);
  E *dst = PTR_F64(out);
  DO(x.count, {
    E v = apl_ct_floor(apl_read_f64_at(&x, APL_OFF(&x, i)) + 0.5, ctx->ct);
    if (!ctx->fast_math && !isfinite(v)) { apl_release(out); REL(x); R APL_OK; }
    dst[i] = v;
  });
  REL(x); IDIOM_DONE(APL_OK);
}

Z AplStatus apl_idiom_count_divisible(AplCtx *ctx, const AplAst *ast, AplExprId d_id,
                                      AplExprId x_id, AplArray *out, bool *handled) {
  AplArray d, x;
  TRY_H(apl_eval_opt(ctx, ast, x_id, &x));
  TRY_H_REL(apl_eval_opt(ctx, ast, d_id, &d), &x);
  if (!IS_VEC(&x) || !IS_INT(x.elem) || !IS_SCALAR(&d) || !IS_INT(d.elem)) { REL2(d, x); R APL_OK; }
  J dv = apl_read_i64_at(&d, d.origin), cnt = 0;
  REL(d);
  P_REL(dv == 0 || dv == -1, x, APL_OK);
  DO(x.count, if ((apl_read_i64_at(&x, APL_OFF(&x, i)) % dv) == 0) cnt++);
  REL(x); IDIOM_DONE(apl_scalar_i64(ctx, cnt, out));
}

Z AplStatus apl_idiom_run_starts(AplCtx *ctx, const AplAst *ast, AplExprId x_id,
                                 AplArray *out, bool *handled);

/* Matches `1 , (1↓X) ≠ ¯1↓X` or `1 , (¯1↓X) ≠ 1↓X` and outputs `X`. */
bool apl_match_run_mask_arg(const AplAst *ast, AplExprId id, AplExprId *x_out) {
  if (!id || id >= ast->len) return false;
  const AplNode *n = &ast->nodes[id];
  if (n->kind != APL_N_DYAD || ast->nodes[n->b].kind != APL_N_PRIM ||
      ast->nodes[n->b].prim != APL_P_COMMA || !apl_ast_is_scalar_lit(ast, n->a, 1.0))
    return false;
  const AplNode *ne = &ast->nodes[n->c];
  if (ne->kind != APL_N_DYAD || ast->nodes[ne->b].kind != APL_N_PRIM ||
      ast->nodes[ne->b].prim != APL_P_NE)
    return false;
  const AplNode *l = &ast->nodes[ne->a], *r = &ast->nodes[ne->c];
  if (l->kind != APL_N_DYAD || r->kind != APL_N_DYAD ||
      ast->nodes[l->b].kind != APL_N_PRIM || ast->nodes[l->b].prim != APL_P_DROP ||
      ast->nodes[r->b].kind != APL_N_PRIM || ast->nodes[r->b].prim != APL_P_DROP)
    return false;
  bool ok = (apl_ast_is_scalar_lit(ast, l->a, 1.0) && apl_ast_is_scalar_lit(ast, r->a, -1.0)) ||
            (apl_ast_is_scalar_lit(ast, l->a, -1.0) && apl_ast_is_scalar_lit(ast, r->a, 1.0));
  if (!ok || !apl_ast_same_expr(ast, l->c, r->c)) return false;
  if (x_out) *x_out = l->c;
  return true;
}

/* ---- Direct boolean `where`: `M / ⍳≢X` and `M / ⍳N` without materializing `⍳N` ---- */

Z AplStatus apl_idiom_where(AplCtx *ctx, const AplAst *ast, AplExprId m_id, AplExprId n_id,
                            bool is_tally, AplArray *out, bool *handled) {
  /* Fuse single-use deferred dfn local `i←1,(1↓X)≠¯1↓X ⋄ p←i/⍳≢X` straight
   * into single-pass SWAR `run_starts` with zero intermediate bitmask. */
  if (is_tally && ctx->dfn_depth > 0 && m_id < ast->len &&
      ast->nodes[m_id].kind == APL_N_VAR) {
    const AplNode *mn = &ast->nodes[m_id];
    const AplDfnFrame *fr = &ctx->dfn_stack[ctx->dfn_depth - 1];
    for (uint8_t li = 0; li < fr->nlocals; ++li) {
      if (fr->locals[li].is_lazy && fr->locals[li].hash == mn->name_hash &&
          strcmp(fr->locals[li].name, mn->name) == 0) {
        AplExprId rx = 0;
        if (fr->locals[li].lazy_ast == ast &&
            apl_match_run_mask_arg(ast, fr->locals[li].lazy_expr, &rx) &&
            apl_ast_same_expr(ast, rx, n_id))
          return apl_idiom_run_starts(ctx, ast, rx, out, handled);
        break;
      }
    }
  }
  AplArray narg;
  TRY_H(apl_eval_opt(ctx, ast, n_id, &narg));
  UJ len = 0;
  if (is_tally) {
    len = narg.rank ? narg.extent[0] : 1u;
  } else {
    P_REL(!IS_SCALAR(&narg) || !IS_INT(narg.elem), narg, APL_OK);
    J nv = apl_read_i64_at(&narg, narg.origin);
    P_REL(nv < 0, narg, APL_OK);
    len = (UJ)nv;
  }
  REL(narg);

  AplArray m;
  TRY_H(apl_eval_opt(ctx, ast, m_id, &m));
  P_REL(!IS_VEC(&m) || m.count != len || !IS_BOOL(m.elem), m, APL_OK);
  J io = (J)ctx->io;

  if (m.elem == APL_BIT && m.contiguous && (m.origin & 63) == 0) {
    const UJ *sw = PTR_BIT(&m) + (m.origin >> 6);
    UJ nw = apl_bit_words(len), tot = 0, tm = BIT_TAIL(len);
    DO(nw, tot += (UJ)__builtin_popcountll(i + 1 == nw ? (sw[i] & tm) : sw[i]));
    UJ ext[1] = {tot}, k = 0;
    B oe = (tot >= 64) ? apl_narrow_int_elem(io, io + (J)(len ? len - 1 : 0), tot) : APL_I64;
    TRY_H_REL(apl_alloc(ctx, oe, 1, ext, out), &m);
    #define APL_WHERE_BIT(T) do { \
      T *dp = (T *)out->owner->data; \
      DO(nw, { UJ w = i + 1 == nw ? (sw[i] & tm) : sw[i]; J base = io + (J)(i << 6); \
               while (w) { dp[k++] = (T)(base + (J)__builtin_ctzll(w)); w &= w - 1; } }); \
    } while (0)
    DISPATCH_NARROW(oe, APL_WHERE_BIT);
    #undef APL_WHERE_BIT
    REL(m);
    if (tot) RANGE_SET(out, apl_read_i64_at(out, 0), apl_read_i64_at(out, (J)((tot - 1) * apl_elem_size(oe))));
    SET_FL(out, APL_FL_ASC);
    IDIOM_DONE(APL_OK);
  }

  /* Byte-boolean fallback with 8-byte zero-chunk skipping. */
  UJ tot = 0;
  if (m.elem == APL_BOOL && m.contiguous) {
    const B *mp = m.owner->data + m.origin;
    DO(len, tot += mp[i]);
    UJ ext[1] = {tot}, k = 0, i = 0;
    B oe = (tot >= 64) ? apl_narrow_int_elem(io, io + (J)(len ? len - 1 : 0), tot) : APL_I64;
    TRY_H_REL(apl_alloc(ctx, oe, 1, ext, out), &m);
    for (; i + 8 <= len; i += 8) {
      UJ chunk; memcpy(&chunk, mp + i, 8);
      if (!chunk) continue;
      DOK(b, 8, if (mp[i + b]) apl_write_i64_at(out, k++, io + (J)(i + b)));
    }
    for (; i < len; ++i) if (mp[i]) apl_write_i64_at(out, k++, io + (J)i);
  } else {
    DO(len, if (apl_read_i64_at(&m, APL_OFF(&m, i))) tot++);
    UJ ext[1] = {tot}, k = 0;
    TRY_H_REL(apl_alloc(ctx, APL_I64, 1, ext, out), &m);
    J *dp = PTR_I64(out);
    DO(len, if (apl_read_i64_at(&m, APL_OFF(&m, i))) dp[k++] = io + (J)i);
  }
  REL(m);
  if (tot) RANGE_SET(out, apl_read_i64_at(out, 0), apl_read_i64_at(out, (J)((tot - 1) * apl_elem_size(out->elem))));
  SET_FL(out, APL_FL_ASC);
  IDIOM_DONE(APL_OK);
}

/* ---- Adjacent monotonicity / all-equal (`∧/ (¯1↓X) ≤ 1↓X`, `∧/ (1↓X) = ¯1↓X`) ---- */

Z AplStatus apl_idiom_adj_order(AplCtx *ctx, const AplAst *ast, AplExprId x_id, B cmp_prim,
                                AplArray *out, bool *handled) {
  AplArray x;
  TRY_H(apl_eval_opt(ctx, ast, x_id, &x));
  P_REL(!IS_VEC(&x) || x.elem > APL_F64, x, APL_OK);
  UJ n = x.count;
  if (n <= 1) { REL(x); IDIOM_DONE(apl_scalar_bool(ctx, 1u, out)); }
  if (cmp_prim == APL_P_LE && HAS_FL(&x, APL_FL_ASC)) { REL(x); IDIOM_DONE(apl_scalar_bool(ctx, 1u, out)); }
  if (cmp_prim == APL_P_GE && HAS_FL(&x, APL_FL_DSC)) { REL(x); IDIOM_DONE(apl_scalar_bool(ctx, 1u, out)); }
  bool ok = true, exact_order = true;
  if (x.elem == APL_F64) {
    E prev = apl_read_f64_at(&x, APL_OFF(&x, 0));
    DO_RANGE(i, 1, n, {
      E cur = apl_read_f64_at(&x, APL_OFF(&x, i));
      if (!idiom_cmp_f64_ct(cmp_prim, prev, cur, ctx->ct)) { ok = false; break; }
      /* ASC/DSC are exact-order facts consumed by grade, sort and argext,
       * independently of the tolerance used to answer this query. */
      if (cmp_prim == APL_P_LE && !(prev <= cur)) exact_order = false;
      if (cmp_prim == APL_P_GE && !(prev >= cur)) exact_order = false;
      prev = cur;
    });
  } else if (x.contiguous && x.elem >= APL_I8 && x.elem <= APL_I64) {
    #define APL_ADJ_ORD(T) do { \
      const T *p = (const T *)(x.owner->data + x.origin); \
      if (cmp_prim == APL_P_LE)      { DO_RANGE(i, 1, n, if (p[i - 1] > p[i])  { ok = false; break; }); } \
      else if (cmp_prim == APL_P_GE) { DO_RANGE(i, 1, n, if (p[i - 1] < p[i])  { ok = false; break; }); } \
      else                           { DO_RANGE(i, 1, n, if (p[i - 1] != p[i]) { ok = false; break; }); } \
    } while (0)
    DISPATCH_NARROW(x.elem, APL_ADJ_ORD);
    #undef APL_ADJ_ORD
  } else {
    J prev = apl_read_i64_at(&x, APL_OFF(&x, 0));
    DO_RANGE(i, 1, n, {
      J cur = apl_read_i64_at(&x, APL_OFF(&x, i));
      if (!idiom_cmp_i64(cmp_prim, prev, cur)) { ok = false; break; }
      prev = cur;
    });
  }
  if (ok && exact_order && x.owner && x.contiguous &&
      x.origin == 0 && x.count == x.owner->nelems) {
    if (cmp_prim == APL_P_LE) SET_FL(&x, APL_FL_ASC);
    else if (cmp_prim == APL_P_GE) SET_FL(&x, APL_FL_DSC);
  }
  REL(x);
  IDIOM_DONE(apl_scalar_bool(ctx, ok ? 1u : 0u, out));
}

/* ---- Direct comparison count (`+/ (X cmp Y)` — zero boolean allocation!) ---- */

Z AplStatus apl_idiom_count_cmp(AplCtx *ctx, const AplAst *ast, B cmp_prim,
                                AplExprId x_id, AplExprId y_id, AplArray *out, bool *handled) {
  AplArray x, y;
  TRY_H(apl_eval_opt(ctx, ast, y_id, &y));
  TRY_H_REL(apl_eval_opt(ctx, ast, x_id, &x), &y);
  if (x.elem > APL_F64 || y.elem > APL_F64) { REL2(x, y); R APL_OK; }
  bool xs = IS_SCALAR(&x), ys = IS_SCALAR(&y);
  if (!((IS_VEC(&x) && IS_VEC(&y) && x.extent[0] == y.extent[0]) ||
        (IS_VEC(&x) && ys) || (IS_VEC(&y) && xs))) { REL2(x, y); R APL_OK; }
  UJ n = IS_VEC(&x) ? x.extent[0] : y.extent[0];
  /* Let AIR JIT compile vector-vector F64/I64 count-if (`+/ A > B`) via SVEC;
   * handle mixed scalar-vector (`+/ A > s`), narrow ints, and ref-mode directly. */
  if (!xs && !ys && ctx->use_jit && (ctx->force_jit || n >= ctx->jit_min_elems) &&
      (x.elem == APL_F64 || y.elem == APL_F64 || x.elem == APL_I64 || y.elem == APL_I64)) {
    REL2(x, y); R APL_OK;
  }
  if (n == 0) { REL2(x, y); IDIOM_DONE(apl_scalar_i64(ctx, 0, out)); }
  J cnt = 0;
  bool f64 = (x.elem == APL_F64 || y.elem == APL_F64);
  if (!f64 && !xs && ys && x.contiguous && x.elem >= APL_I8 && x.elem <= APL_I64) {
    J sv = apl_read_i64_at(&y, y.origin);
    #define APL_CNT_VS(T) do { \
      const T *p = (const T *)(x.owner->data + x.origin); \
      SW(cmp_prim) { \
        CS(APL_P_EQ, DO(n, cnt += ((J)p[i] == sv))); \
        CS(APL_P_NE, DO(n, cnt += ((J)p[i] != sv))); \
        CS(APL_P_LT, DO(n, cnt += ((J)p[i] <  sv))); \
        CS(APL_P_LE, DO(n, cnt += ((J)p[i] <= sv))); \
        CS(APL_P_GT, DO(n, cnt += ((J)p[i] >  sv))); \
        CS(APL_P_GE, DO(n, cnt += ((J)p[i] >= sv))); \
        CD break; \
      } \
    } while (0)
    DISPATCH_NARROW(x.elem, APL_CNT_VS);
    #undef APL_CNT_VS
  } else if (!f64 && xs && !ys && y.contiguous && y.elem >= APL_I8 && y.elem <= APL_I64) {
    J sv = apl_read_i64_at(&x, x.origin);
    #define APL_CNT_SV(T) do { \
      const T *p = (const T *)(y.owner->data + y.origin); \
      SW(cmp_prim) { \
        CS(APL_P_EQ, DO(n, cnt += (sv == (J)p[i]))); \
        CS(APL_P_NE, DO(n, cnt += (sv != (J)p[i]))); \
        CS(APL_P_LT, DO(n, cnt += (sv <  (J)p[i]))); \
        CS(APL_P_LE, DO(n, cnt += (sv <= (J)p[i]))); \
        CS(APL_P_GT, DO(n, cnt += (sv >  (J)p[i]))); \
        CS(APL_P_GE, DO(n, cnt += (sv >= (J)p[i]))); \
        CD break; \
      } \
    } while (0)
    DISPATCH_NARROW(y.elem, APL_CNT_SV);
    #undef APL_CNT_SV
  } else {
    DO(n, {
      J ox = APL_OFF_BCAST(&x, xs, i), oy = APL_OFF_BCAST(&y, ys, i);
      cnt += f64 ? idiom_cmp_f64_ct(cmp_prim, apl_read_f64_at(&x, ox), apl_read_f64_at(&y, oy), ctx->ct)
                 : idiom_cmp_i64(cmp_prim, apl_read_i64_at(&x, ox), apl_read_i64_at(&y, oy));
    });
  }
  REL2(x, y);
  IDIOM_DONE(apl_scalar_i64(ctx, cnt, out));
}

/* ---- Filtered count (`≢ M / V`) & masked sum (`+/ M / V`) ---- */

Z AplStatus apl_idiom_count_filter(AplCtx *ctx, const AplAst *ast, AplExprId m_id,
                                   AplExprId v_id, AplArray *out, bool *handled) {
  AplArray m, v;
  TRY_H(apl_eval_opt(ctx, ast, v_id, &v));
  TRY_H_REL(apl_eval_opt(ctx, ast, m_id, &m), &v);
  if (!IS_VEC(&m) || !IS_VEC(&v) || m.count != v.count || !IS_BOOL(m.elem)) { REL2(m, v); R APL_OK; }
  J tot = 0;
  if (m.elem == APL_BIT && m.contiguous && (m.origin & 63) == 0) {
    const UJ *sw = PTR_BIT(&m) + (m.origin >> 6);
    UJ nw = apl_bit_words(m.count), tm = BIT_TAIL(m.count);
    DO(nw, tot += (J)__builtin_popcountll(i + 1 == nw ? (sw[i] & tm) : sw[i]));
  } else {
    DO(m.count, tot += apl_read_i64_at(&m, APL_OFF(&m, i)));
  }
  REL2(m, v);
  IDIOM_DONE(apl_scalar_i64(ctx, tot, out));
}

Z AplStatus apl_idiom_sum_filter(AplCtx *ctx, const AplAst *ast, AplExprId m_id,
                                 AplExprId v_id, AplArray *out, bool *handled) {
  AplArray m, v;
  TRY_H(apl_eval_opt(ctx, ast, v_id, &v));
  TRY_H_REL(apl_eval_opt(ctx, ast, m_id, &m), &v);
  if (!IS_VEC(&m) || !IS_VEC(&v) || m.count != v.count || !IS_BOOL(m.elem) ||
      v.elem == APL_BIT || v.elem > APL_F64) { REL2(m, v); R APL_OK; }
  UJ n = m.count;
  if (n == 0) {
    bool is_f = (v.elem == APL_F64);
    REL2(m, v);
    IDIOM_DONE(is_f ? apl_scalar_f64(ctx, 0.0, out) : apl_scalar_i64(ctx, 0, out));
  }
  if (v.elem == APL_F64) {
    E acc = 0.0;
    if (apl_ordered_vector_fold(ctx)) {
      bool seeded = false;
      DO(n, if (apl_read_i64_at(&m, APL_OFF(&m, i))) {
        E z = apl_read_f64_at(&v, APL_OFF(&v, i));
        acc = seeded ? acc + z : z;
        seeded = true;
      });
      if (!isfinite(acc)) { REL2(m, v); return APL_OK; }
    } else if (!ctx->fast_math) {
      /* Preserve exact Dyalog right-to-left FP summation in --strict-fp mode. */
      DO_REV(n, if (apl_read_i64_at(&m, APL_OFF(&m, i))) acc += apl_read_f64_at(&v, APL_OFF(&v, i)));
    } else if (m.elem == APL_BIT && m.contiguous && (m.origin & 63) == 0 && v.contiguous) {
      const UJ *sw = PTR_BIT(&m) + (m.origin >> 6);
      const E *vp = (const E *)(v.owner->data + v.origin);
      UJ nw = apl_bit_words(n), tm = BIT_TAIL(n);
      DO(nw, {
        UJ w = i + 1 == nw ? (sw[i] & tm) : sw[i]; UJ base = i << 6;
        while (w) { acc += vp[base + (UJ)__builtin_ctzll(w)]; w &= w - 1; }
      });
    } else {
      DO(n, if (apl_read_i64_at(&m, APL_OFF(&m, i))) acc += apl_read_f64_at(&v, APL_OFF(&v, i)));
    }
    REL2(m, v);
    IDIOM_DONE(apl_scalar_f64(ctx, acc, out));
  }
  J acc = 0; bool ov = false;
  if (m.elem == APL_BIT && m.contiguous && (m.origin & 63) == 0 && v.contiguous &&
      v.elem >= APL_I8 && v.elem <= APL_I64) {
    const UJ *sw = PTR_BIT(&m) + (m.origin >> 6);
    UJ nw = apl_bit_words(n), tm = BIT_TAIL(n);
    #define APL_SUMF_BIT(T) do { \
      const T *vp = (const T *)(v.owner->data + v.origin); \
      DO(nw, { UJ w = i + 1 == nw ? (sw[i] & tm) : sw[i]; UJ base = i << 6; \
               while (w) { if (ADD_ON(acc, (J)vp[base + (UJ)__builtin_ctzll(w)])) { ov = true; break; } w &= w - 1; } \
               if (ov) break; }); \
    } while (0)
    DISPATCH_NARROW(v.elem, APL_SUMF_BIT);
    #undef APL_SUMF_BIT
  } else {
    DO(n, if (apl_read_i64_at(&m, APL_OFF(&m, i))) {
      if (ADD_ON(acc, apl_read_i64_at(&v, APL_OFF(&v, i)))) { ov = true; break; }
    });
  }
  if (ov) { REL2(m, v); R APL_OK; }
  REL2(m, v);
  IDIOM_DONE(apl_scalar_i64(ctx, acc, out));
}

/* ---- Direct run-start / partition-boundary indices: `(1 , (1↓X) ≠ ¯1↓X) / ⍳≢X` ---- */

Z AplStatus apl_idiom_run_starts(AplCtx *ctx, const AplAst *ast, AplExprId x_id,
                                 AplArray *out, bool *handled) {
  AplArray x;
  TRY_H(apl_eval_opt(ctx, ast, x_id, &x));
  P_REL(!IS_VEC(&x) || !x.count || (x.elem > APL_F64 && x.elem != APL_CHAR) || x.elem == APL_BIT, x, APL_OK);
  UJ n = x.count;
  J io = (J)ctx->io;
  if (n == 1) {
    REL(x);
    UJ ext[1] = {1};
    TRY_H(apl_alloc(ctx, APL_I64, 1, ext, out));
    PTR_I64(out)[0] = io;
    RANGE_SET(out, io, io); SET_FL(out, APL_FL_ASC);
    IDIOM_DONE(APL_OK);
  }

  /* Two-stage or single-pass upper-bound slab from the O(1) pool: write indices
   * directly into an N-slot narrow int buffer, then shrink extent[0] = k! */
  B oe = (n >= 64) ? apl_narrow_int_elem(io, io + (J)(n - 1), n) : APL_I64;
  UJ ext[1] = {n}, k = 0;
  TRY_H_REL(apl_alloc(ctx, oe, 1, ext, out), &x);

  if (x.contiguous && x.elem >= APL_I8 && x.elem <= APL_I64) {
    /* On exact sorted integer vectors (APL_FL_ASC / APL_FL_DSC, never set from
     * approximate tolerant order), sp[a] == sp[b] implies every intermediate
     * element equals sp[a]. Bentley-Yao galloping + branchless binary search
     * locates k run boundaries in O(k log(n/k)) loads with minimal mispredicts
     * (fast-falling back to linear when runs are short). */
    bool is_sorted_int = (x.owner->flags & (APL_FL_ASC | APL_FL_DSC)) != 0;
    if (is_sorted_int && n >= 64) {
      #define APL_RSTARTS_SORTED(DT, ST) do { \
        const ST *sp = (const ST *)(x.owner->data + x.origin); \
        DT *dp = (DT *)out->owner->data; \
        UJ i = 0, hint = 0; \
        while (i < n) { \
          dp[k++] = (DT)(io + (J)i); \
          ST v = sp[i]; \
          if (hint >= 2 && i + hint <= n && sp[i + hint - 1] == v && \
              (i + hint == n || sp[i + hint] != v)) { \
            i += hint; \
            continue; \
          } \
          UJ lo = i + 1; \
          if (lo >= n) break; \
          if (sp[lo] != v) { hint = 1; i = lo; continue; } \
          /* Exponential gallop to bracket the run end [lo, hi]. */ \
          UJ step = 4; \
          while (lo + step < n && sp[lo + step] == v) { lo += step; step <<= 1; } \
          UJ hi = (lo + step < n) ? (lo + step) : n; \
          /* Branchless binary search for first index in (lo, hi] != v. */ \
          while (hi - lo > 1) { \
            UJ mid = lo + ((hi - lo) >> 1); \
            bool eq = (sp[mid] == v); \
            lo = eq ? mid : lo; \
            hi = eq ? hi : mid; \
          } \
          hint = hi - i; \
          i = hi; \
        } \
      } while (0)
      #define APL_RS_I8(ST)  APL_RSTARTS_SORTED(I8, ST)
      #define APL_RS_H(ST)   APL_RSTARTS_SORTED(H,  ST)
      #define APL_RS_W(ST)   APL_RSTARTS_SORTED(W,  ST)
      #define APL_RS_J(ST)   APL_RSTARTS_SORTED(J,  ST)
      SW(oe) {
        CS(APL_I8,  DISPATCH_NARROW(x.elem, APL_RS_I8));
        CS(APL_I16, DISPATCH_NARROW(x.elem, APL_RS_H));
        CS(APL_I32, DISPATCH_NARROW(x.elem, APL_RS_W));
        CD          DISPATCH_NARROW(x.elem, APL_RS_J);
      }
      #undef APL_RS_I8
      #undef APL_RS_H
      #undef APL_RS_W
      #undef APL_RS_J
      #undef APL_RSTARTS_SORTED
      ctx->stats.sorted_hits++;
    } else if (ctx->use_jit && n >= 64 && apl_jit_run_starts(ctx, &x, out, &k)) {
      /* filled by AIR_SVEC JIT */
    } else {
    /* SWAR 16-byte chunk-skip: on sorted/run-heavy arrays (`Histogram`), ~95%
     * of 16-byte spans have `sp[i-1..i+step-2] == sp[i..i+step-1]`, skipping
     * whole runs in two XORs + one branch (~0.2 cycles/element, portable C). */
    #define APL_RSTARTS_DT(DT, ST) do { \
      const ST *sp = (const ST *)(x.owner->data + x.origin); \
      DT *dp = (DT *)out->owner->data; \
      UJ i = 1, step = 16u / sizeof(ST); \
      dp[k++] = (DT)io; \
      for (; i + step <= n; i += step) { \
        UJ a0, b0, a1, b1; \
        memcpy(&a0, (const char *)(sp + i - 1), 8); \
        memcpy(&b0, (const char *)(sp + i),     8); \
        memcpy(&a1, (const char *)(sp + i - 1) + 8, 8); \
        memcpy(&b1, (const char *)(sp + i)     + 8, 8); \
        if (LIKELY(((a0 ^ b0) | (a1 ^ b1)) == 0)) continue; \
        DOK(j, step, if (sp[i + j] != sp[i + j - 1]) dp[k++] = (DT)(io + (J)(i + j))); \
      } \
      for (; i < n; ++i) if (sp[i] != sp[i - 1]) dp[k++] = (DT)(io + (J)i); \
    } while (0)
    #define APL_RSTARTS_I8(ST) APL_RSTARTS_DT(I8, ST)
    #define APL_RSTARTS_H(ST)  APL_RSTARTS_DT(H,  ST)
    #define APL_RSTARTS_W(ST)  APL_RSTARTS_DT(W,  ST)
    #define APL_RSTARTS_J(ST)  APL_RSTARTS_DT(J,  ST)
    SW(oe) {
      CS(APL_I8,  DISPATCH_NARROW(x.elem, APL_RSTARTS_I8));
      CS(APL_I16, DISPATCH_NARROW(x.elem, APL_RSTARTS_H));
      CS(APL_I32, DISPATCH_NARROW(x.elem, APL_RSTARTS_W));
      CS(APL_I64, DISPATCH_NARROW(x.elem, APL_RSTARTS_J));
      CD break;
    }
    #undef APL_RSTARTS_I8
    #undef APL_RSTARTS_H
    #undef APL_RSTARTS_W
    #undef APL_RSTARTS_J
    #undef APL_RSTARTS_DT
    }
  } else if (x.elem == APL_F64) {
    E prev = apl_read_f64_at(&x, APL_OFF(&x, 0));
    apl_write_i64_at(out, k++, io);
    DO_RANGE(i, 1, n, {
      E cur = apl_read_f64_at(&x, APL_OFF(&x, i));
      if (!apl_ct_eq(cur, prev, ctx->ct)) apl_write_i64_at(out, k++, io + (J)i);
      prev = cur;
    });
  } else if (x.elem == APL_CHAR) {
    C prev = AT_CHAR(&x, APL_OFF(&x, 0));
    apl_write_i64_at(out, k++, io);
    DO_RANGE(i, 1, n, {
      C cur = AT_CHAR(&x, APL_OFF(&x, i));
      if (cur != prev) { apl_write_i64_at(out, k++, io + (J)i); prev = cur; }
    });
  } else {
    J prev = apl_read_i64_at(&x, APL_OFF(&x, 0));
    apl_write_i64_at(out, k++, io);
    DO_RANGE(i, 1, n, {
      J cur = apl_read_i64_at(&x, APL_OFF(&x, i));
      if (cur != prev) { apl_write_i64_at(out, k++, io + (J)i); prev = cur; }
    });
  }
  REL(x);
  out->extent[0] = out->count = k;
  RANGE_SET(out, io, apl_read_i64_at(out, (J)((k - 1) * apl_elem_size(oe))));
  SET_FL(out, APL_FL_ASC);
  IDIOM_DONE(APL_OK);
}

/* ---- Direct run-start bitmask: `1 , (1↓X) ≠ ¯1↓X` -> SWAR packed APL_BIT ---- */

Z AplStatus apl_idiom_run_mask(AplCtx *ctx, const AplAst *ast, AplExprId x_id,
                               AplArray *out, bool *handled) {
  AplArray x;
  TRY_H(apl_eval_opt(ctx, ast, x_id, &x));
  P_REL(!IS_VEC(&x) || !x.count || (x.elem > APL_F64 && x.elem != APL_CHAR) || x.elem == APL_BIT, x, APL_OK);
  UJ n = x.count;
  UJ ext[1] = {n};
  TRY_H_REL(apl_alloc(ctx, APL_BIT, 1, ext, out), &x);
  UJ *bw = PTR_BIT(out);
  memset(bw, 0, ((n + 63) >> 6) * sizeof(UJ));
  bw[0] |= 1ULL;
  if (n > 1) {
    if (x.contiguous && x.elem >= APL_I8 && x.elem <= APL_I64) {
      #define APL_RMASK_ST(ST) do { \
        const ST *sp = (const ST *)(x.owner->data + x.origin); \
        UJ i = 1, step = 16u / sizeof(ST); \
        for (; i + step <= n; i += step) { \
          UJ a0, b0, a1, b1; \
          memcpy(&a0, (const char *)(sp + i - 1), 8); \
          memcpy(&b0, (const char *)(sp + i),     8); \
          memcpy(&a1, (const char *)(sp + i - 1) + 8, 8); \
          memcpy(&b1, (const char *)(sp + i)     + 8, 8); \
          if (LIKELY(((a0 ^ b0) | (a1 ^ b1)) == 0)) continue; \
          DOK(j, step, if (sp[i + j] != sp[i + j - 1]) bw[(i + j) >> 6] |= 1ULL << ((i + j) & 63)); \
        } \
        for (; i < n; ++i) if (sp[i] != sp[i - 1]) bw[i >> 6] |= 1ULL << (i & 63); \
      } while (0)
      DISPATCH_NARROW(x.elem, APL_RMASK_ST);
      #undef APL_RMASK_ST
    } else if (x.elem == APL_F64) {
      E prev = apl_read_f64_at(&x, APL_OFF(&x, 0));
      DO_RANGE(i, 1, n, {
        E cur = apl_read_f64_at(&x, APL_OFF(&x, i));
        if (!apl_ct_eq(cur, prev, ctx->ct)) bw[i >> 6] |= 1ULL << (i & 63);
        prev = cur;
      });
    } else if (x.elem == APL_CHAR) {
      C prev = AT_CHAR(&x, APL_OFF(&x, 0));
      DO_RANGE(i, 1, n, {
        C cur = AT_CHAR(&x, APL_OFF(&x, i));
        if (cur != prev) { bw[i >> 6] |= 1ULL << (i & 63); prev = cur; }
      });
    } else {
      J prev = apl_read_i64_at(&x, APL_OFF(&x, 0));
      DO_RANGE(i, 1, n, {
        J cur = apl_read_i64_at(&x, APL_OFF(&x, i));
        if (cur != prev) { bw[i >> 6] |= 1ULL << (i & 63); prev = cur; }
      });
    }
  }
  REL(x);
  RANGE_SET(out, 0, 1);
  IDIOM_DONE(APL_OK);
}

/* ---- Sentinel-terminated adjacent differences: `(1↓P,N) - P` ---- */

Z AplStatus apl_idiom_diff_with_end(AplCtx *ctx, const AplAst *ast,
                                    AplExprId p_id, AplExprId n_id,
                                    AplArray *out, bool *handled) {
  AplArray p, nv;
  TRY_H(apl_eval_opt(ctx, ast, p_id, &p));
  if (!IS_VEC(&p) || !p.count || !p.contiguous ||
      p.elem < APL_I8 || p.elem > APL_I64) {
    REL(p);
    R APL_OK;
  }
  AplStatus st = apl_eval_opt(ctx, ast, n_id, &nv);
  if (st != APL_OK) { REL(p); *handled = true; R st; }
  if (nv.rank != 0 || nv.count != 1 || nv.elem < APL_BOOL || nv.elem > APL_I64) {
    REL(p); REL(nv);
    R APL_OK;
  }
  UJ k = p.count;
  J end_val = apl_read_i64_at(&nv, nv.origin);
  REL(nv);

  /* Fast proven-safe narrow path when `P` is ascending with known bounds
   * (the common `Histogram` case where `P` came from `run_starts`!). */
  bool fast_asc = p.owner->range_known && (p.owner->flags & APL_FL_ASC) &&
                  p.owner->lo >= 0 && end_val >= p.owner->hi;
  J max_span = fast_asc ? (end_val - p.owner->lo) : 0;
  if (fast_asc && max_span >= 0) {
    B oe = (k >= 64) ? apl_narrow_int_elem(0, max_span, k) : APL_I64;
    UJ ext[1] = {k};
    TRY_H_REL(apl_alloc(ctx, oe, 1, ext, out), &p);
    J lo = max_span, hi = 0;
    #define APL_DIFF_END(DT, ST) do { \
      const ST *sp = (const ST *)(p.owner->data + p.origin); \
      DT *dp = (DT *)out->owner->data; \
      for (UJ i = 0; i + 1 < k; ++i) { \
        J d = (J)sp[i + 1] - (J)sp[i]; \
        dp[i] = (DT)d; if (d < lo) lo = d; if (d > hi) hi = d; \
      } \
      J dl = end_val - (J)sp[k - 1]; \
      dp[k - 1] = (DT)dl; if (dl < lo) lo = dl; if (dl > hi) hi = dl; \
    } while (0)
    #define APL_DE_I8(ST)  APL_DIFF_END(I8, ST)
    #define APL_DE_H(ST)   APL_DIFF_END(H,  ST)
    #define APL_DE_W(ST)   APL_DIFF_END(W,  ST)
    #define APL_DE_J(ST)   APL_DIFF_END(J,  ST)
    SW(oe) {
      CS(APL_I8,  DISPATCH_NARROW(p.elem, APL_DE_I8));
      CS(APL_I16, DISPATCH_NARROW(p.elem, APL_DE_H));
      CS(APL_I32, DISPATCH_NARROW(p.elem, APL_DE_W));
      CD          DISPATCH_NARROW(p.elem, APL_DE_J);
    }
    #undef APL_DE_I8
    #undef APL_DE_H
    #undef APL_DE_W
    #undef APL_DE_J
    #undef APL_DIFF_END
    REL(p);
    RANGE_SET(out, lo, hi);
    IDIOM_DONE(APL_OK);
  }

  /* General integer path with exact overflow checking (falls back to eval_ref
   * on signed 64-bit overflow so bignum/Dyalog promotion stays exact). */
  UJ ext[1] = {k};
  TRY_H_REL(apl_alloc(ctx, APL_I64, 1, ext, out), &p);
  J *dp = PTR_I64(out), lo = INT64_MAX, hi = INT64_MIN;
  bool ov = false;
  for (UJ i = 0; i + 1 < k; ++i) {
    J a = apl_read_i64_at(&p, APL_OFF(&p, i + 1));
    J b = apl_read_i64_at(&p, APL_OFF(&p, i));
    J d = 0;
    if (ckd_sub(&d, a, b)) { ov = true; break; }
    dp[i] = d;
    if (d < lo) lo = d;
    if (d > hi) hi = d;
  }
  if (!ov) {
    J b = apl_read_i64_at(&p, APL_OFF(&p, k - 1)), d = 0;
    if (ckd_sub(&d, end_val, b)) ov = true;
    else { dp[k - 1] = d; if (d < lo) lo = d; if (d > hi) hi = d; }
  }
  REL(p);
  if (ov) { REL(*out); R APL_OK; }
  RANGE_SET(out, lo, hi);
  IDIOM_DONE(APL_OK);
}

/* Auto-generated switch-dispatched idiom recognizer (from `apl/idioms.rules`). */
#include "idioms_gen.h"

AplStatus apl_try_eval_idiom(AplCtx *ctx, const AplAst *ast, AplExprId id,
                             AplArray *out, bool *handled) {
  *handled = false;
  P(!id || id >= ast->len || !apl_probe_safe(ctx, ast, id), APL_OK);
  R apl_match_and_run_idiom(ctx, ast, id, out, handled);
}
