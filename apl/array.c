/* Dense rectangular array runtime, workspace bindings, and Dyalog structural
 * array views/operations for AIRPL.
 *
 * Views (transpose, reverse, contiguous reshape, scalar broadcast) share the
 * underlying refcounted AplBuf via signed byte strides rather than copying.
 * Integer buffers track exact [lo, hi] bounds when constructed from known
 * sources (iota, literals, bool) so the AIR JIT can prove overflow-free I64
 * loops without per-element checks. */
#include "apl.h"
#include "air/sort.h"
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static inline uint32_t apl_bloom_mask(uint32_t h) {
  return (UINT32_C(1) << (h & 31u)) | (UINT32_C(1) << ((h >> 16) & 31u));
}

static inline unsigned apl_bloom_word(uint32_t h) {
  return (h >> 5) & (APL_BLOOM_WORDS - 1);
}

uint32_t apl_hash_name(const char *s) {
  uint32_t h = 2166136261u;
  while (*s) h = (h ^ (unsigned char)*s++) * 16777619u;
  return h;
}

AplStatus apl_set_err(AplCtx *ctx, AplStatus st, const char *fmt, ...) {
  if (ctx) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ctx->err, sizeof ctx->err, fmt, ap);
    va_end(ap);
  }
  return st;
}

void apl_ctx_init(AplCtx *ctx) {
  memset(ctx, 0, sizeof *ctx);
  ctx->io = 0;
  ctx->fast_math = false;
  ctx->strict_fp_fold = false;
  ctx->dyalog_promote = true;
  ctx->use_jit = true;
  ctx->use_idioms = true;
  ctx->force_jit = false;
  ctx->jit_min_elems = 64;
}

void apl_ctx_dispose(AplCtx *ctx) {
  if (!ctx) return;
  apl_jit_cache_dispose(ctx);
  for (uint32_t i = 0; i < ctx->var_cap; ++i) {
    if (!ctx->vars[i].name) continue;
    free((void *)ctx->vars[i].name);
    if (ctx->vars[i].is_func) apl_ast_dispose(&ctx->vars[i].fn_ast);
    else apl_release(&ctx->vars[i].val);
  }
  free(ctx->vars);
  free(ctx->dfn_stack);
  memset(ctx, 0, sizeof *ctx);
}

size_t apl_elem_size(uint8_t elem) {
  switch (elem) {
  case APL_BOOL: return 1;
  case APL_I64:  return 8;
  case APL_F64:  return 8;
  default:       return 8;
  }
}

AplArray apl_empty_array(void) {
  AplArray a;
  memset(&a, 0, sizeof a);
  a.elem = APL_I64;
  a.contiguous = 1;
  return a;
}

void apl_retain(AplArray *a) {
  if (a && a->owner) a->owner->refs++;
}

void apl_release(AplArray *a) {
  if (!a) return;
  if (a->owner) {
    if (--a->owner->refs == 0) free(a->owner);
    a->owner = NULL;
  }
}

AplStatus apl_alloc(AplCtx *ctx, uint8_t elem, uint8_t rank,
                    const uint64_t *extent, AplArray *out) {
  if (rank > APL_MAX_RANK)
    return apl_set_err(ctx, APL_ERR_LIMIT, "RANK LIMIT: rank %u exceeds %u",
                       rank, APL_MAX_RANK);
  uint64_t count = 1;
  for (uint8_t i = 0; i < rank; ++i) {
    if (extent[i] == 0) { count = 0; break; }
    if (count > UINT64_MAX / extent[i])
      return apl_set_err(ctx, APL_ERR_LIMIT, "WS FULL: array count overflow");
    count *= extent[i];
  }
  size_t esz = apl_elem_size(elem);
  if (count > (SIZE_MAX - sizeof(AplBuf)) / esz)
    return apl_set_err(ctx, APL_ERR_LIMIT, "WS FULL: allocation too large");
  size_t bytes = (size_t)count * esz;
  /* Zero-length arrays still allocate a header-only owner? No, owner=NULL is
   * valid when count==0 so empty arrays never touch heap allocation or load. */
  AplBuf *buf = NULL;
  if (bytes > 0) {
    buf = (AplBuf *)malloc(sizeof(AplBuf) + bytes);
    if (!buf) return apl_set_err(ctx, APL_ERR_OOM, "WS FULL: out of memory");
    buf->refs = 1;
    buf->elem = elem;
    buf->range_known = 0;
    buf->cap_bytes = bytes;
    buf->lo = 0;
    buf->hi = 0;
  }
  memset(out, 0, sizeof *out);
  out->owner = buf;
  out->origin = 0;
  out->count = count;
  out->rank = rank;
  out->elem = elem;
  out->contiguous = 1;
  int64_t s = (int64_t)esz;
  for (int i = (int)rank - 1; i >= 0; --i) {
    out->extent[i] = extent[i];
    out->stride[i] = s;
    if (extent[i] > 0 && s <= INT64_MAX / (int64_t)extent[i])
      s *= (int64_t)extent[i];
  }
  return APL_OK;
}

AplStatus apl_scalar_bool(AplCtx *ctx, uint8_t v, AplArray *out) {
  AplStatus st = apl_alloc(ctx, APL_BOOL, 0, NULL, out);
  if (st != APL_OK) return st;
  out->owner->data[0] = v ? 1u : 0u;
  out->owner->range_known = 1;
  out->owner->lo = v ? 1 : 0;
  out->owner->hi = v ? 1 : 0;
  return APL_OK;
}

AplStatus apl_scalar_i64(AplCtx *ctx, int64_t v, AplArray *out) {
  AplStatus st = apl_alloc(ctx, APL_I64, 0, NULL, out);
  if (st != APL_OK) return st;
  memcpy(out->owner->data, &v, sizeof v);
  out->owner->range_known = 1;
  out->owner->lo = v;
  out->owner->hi = v;
  return APL_OK;
}

AplStatus apl_scalar_f64(AplCtx *ctx, double v, AplArray *out) {
  AplStatus st = apl_alloc(ctx, APL_F64, 0, NULL, out);
  if (st != APL_OK) return st;
  memcpy(out->owner->data, &v, sizeof v);
  return APL_OK;
}

uint64_t apl_linear_to_offset(const AplArray *a, uint64_t linear_idx) {
  if (a->contiguous)
    return (uint64_t)(a->origin + (int64_t)(linear_idx * apl_elem_size(a->elem)));
  int64_t off = a->origin;
  uint64_t rem = linear_idx;
  for (int d = (int)a->rank - 1; d >= 0; --d) {
    uint64_t ext = a->extent[d];
    uint64_t coord = rem % ext;
    rem /= ext;
    off += (int64_t)coord * a->stride[d];
  }
  return (uint64_t)off;
}

double apl_read_f64_at(const AplArray *a, int64_t byte_off) {
  const uint8_t *p = a->owner->data + byte_off;
  if (a->elem == APL_F64) { double v; memcpy(&v, p, 8); return v; }
  if (a->elem == APL_I64) { int64_t v; memcpy(&v, p, 8); return (double)v; }
  return (double)p[0];
}

int64_t apl_read_i64_at(const AplArray *a, int64_t byte_off) {
  const uint8_t *p = a->owner->data + byte_off;
  if (a->elem == APL_I64) { int64_t v; memcpy(&v, p, 8); return v; }
  if (a->elem == APL_BOOL) return (int64_t)p[0];
  double v; memcpy(&v, p, 8); return (int64_t)v;
}

void apl_update_i64_range(AplArray *a) {
  if (!a || !a->owner || !a->contiguous || a->count == 0) return;
  if (a->elem == APL_BOOL) {
    a->owner->range_known = 1;
    a->owner->lo = 0;
    a->owner->hi = 1;
    return;
  }
  if (a->elem != APL_I64) return;
  const int64_t *p = (const int64_t *)(a->owner->data + a->origin);
  int64_t lo = p[0], hi = p[0];
  for (uint64_t i = 1; i < a->count; ++i) {
    if (p[i] < lo) lo = p[i];
    if (p[i] > hi) hi = p[i];
  }
  a->owner->range_known = 1;
  a->owner->lo = lo;
  a->owner->hi = hi;
}

AplStatus apl_clone_contiguous(AplCtx *ctx, const AplArray *in, AplArray *out) {
  AplStatus st = apl_alloc(ctx, in->elem, in->rank, in->extent, out);
  if (st != APL_OK) return st;
  if (in->count == 0) return APL_OK;
  size_t esz = apl_elem_size(in->elem);
  if (in->contiguous) {
    memcpy(out->owner->data, in->owner->data + in->origin, (size_t)in->count * esz);
    if (in->owner->range_known) {
      out->owner->range_known = 1;
      out->owner->lo = in->owner->lo;
      out->owner->hi = in->owner->hi;
    }
    return APL_OK;
  }
  for (uint64_t i = 0; i < in->count; ++i) {
    uint64_t off = apl_linear_to_offset(in, i);
    memcpy(out->owner->data + i * esz, in->owner->data + off, esz);
  }
  if (in->owner && in->owner->range_known) {
    out->owner->range_known = 1;
    out->owner->lo = in->owner->lo;
    out->owner->hi = in->owner->hi;
  }
  return APL_OK;
}

AplStatus apl_promote_elem(AplCtx *ctx, const AplArray *in, uint8_t target_elem,
                           AplArray *out) {
  if (in->elem == target_elem) {
    *out = *in;
    apl_retain(out);
    return APL_OK;
  }
  AplStatus st = apl_alloc(ctx, target_elem, in->rank, in->extent, out);
  if (st != APL_OK) return st;
  if (in->count == 0) return APL_OK;
  if (target_elem == APL_I64) {
    int64_t *dst = (int64_t *)out->owner->data;
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    for (uint64_t i = 0; i < in->count; ++i) {
      int64_t v = apl_read_i64_at(in, (int64_t)apl_linear_to_offset(in, i));
      dst[i] = v;
      if (v < lo) lo = v;
      if (v > hi) hi = v;
    }
    out->owner->range_known = 1;
    out->owner->lo = lo;
    out->owner->hi = hi;
  } else if (target_elem == APL_F64) {
    double *dst = (double *)out->owner->data;
    for (uint64_t i = 0; i < in->count; ++i)
      dst[i] = apl_read_f64_at(in, (int64_t)apl_linear_to_offset(in, i));
  }
  return APL_OK;
}

bool apl_is_same_shape(const AplArray *a, const AplArray *b) {
  if (a->rank != b->rank) return false;
  for (uint8_t i = 0; i < a->rank; ++i)
    if (a->extent[i] != b->extent[i]) return false;
  return true;
}

bool apl_arrays_equal(const AplArray *a, const AplArray *b, double tol) {
  if (!apl_is_same_shape(a, b)) return false;
  for (uint64_t i = 0; i < a->count; ++i) {
    int64_t oa = (int64_t)apl_linear_to_offset(a, i);
    int64_t ob = (int64_t)apl_linear_to_offset(b, i);
    if (a->elem == APL_F64 || b->elem == APL_F64) {
      double va = apl_read_f64_at(a, oa), vb = apl_read_f64_at(b, ob);
      if (tol == 0.0) {
        if (va != vb) return false;
        /* Preserve IEEE -0.0 vs +0.0 distinction in strict equality checks. */
        if (va == 0.0 && signbit(va) != signbit(vb)) return false;
      } else {
        double scale = fabs(va) > fabs(vb) ? fabs(va) : fabs(vb);
        if (scale < 1.0) scale = 1.0;
        if (fabs(va - vb) > tol * scale) return false;
      }
    } else {
      if (apl_read_i64_at(a, oa) != apl_read_i64_at(b, ob)) return false;
    }
  }
  return true;
}

/* ---- Flat open-addressed workspace variable table + 32-bit Bloom ---- */

static void apl_grow_vars(AplCtx *ctx) {
  uint32_t ncap = ctx->var_cap ? ctx->var_cap * 2 : 64;
  AplBinding *ntab = (AplBinding *)calloc(ncap, sizeof(AplBinding));
  if (!ntab) return;
  uint32_t mask = ncap - 1;
  for (uint32_t i = 0; i < ctx->var_cap; ++i) {
    if (!ctx->vars[i].name) continue;
    uint32_t idx = ctx->vars[i].hash & mask;
    while (ntab[idx].name) idx = (idx + 1) & mask;
    ntab[idx] = ctx->vars[i];
  }
  free(ctx->vars);
  ctx->vars = ntab;
  ctx->var_cap = ncap;
}

AplBinding *apl_lookup_var(const AplCtx *ctx, const char *name, uint32_t hash) {
  if (!ctx->var_cap) return NULL;
  uint32_t bm = apl_bloom_mask(hash);
  if ((ctx->var_bloom[apl_bloom_word(hash)] & bm) != bm) return NULL;
  uint32_t mask = ctx->var_cap - 1;
  uint32_t idx = hash & mask;
  for (;;) {
    AplBinding *b = &ctx->vars[idx];
    if (!b->name) return NULL;
    if (b->hash == hash && strcmp(b->name, name) == 0) return b;
    idx = (idx + 1) & mask;
  }
}

static AplBinding *apl_insert_slot(AplCtx *ctx, const char *name) {
  if (!ctx->var_cap || ctx->var_len * 10 >= ctx->var_cap * 6)
    apl_grow_vars(ctx);
  if (!ctx->var_cap) return NULL;
  uint32_t h = apl_hash_name(name);
  ctx->var_bloom[apl_bloom_word(h)] |= apl_bloom_mask(h);
  uint32_t mask = ctx->var_cap - 1;
  uint32_t idx = h & mask;
  for (;;) {
    AplBinding *b = &ctx->vars[idx];
    if (!b->name) {
      size_t n = strlen(name);
      char *copy = (char *)malloc(n + 1);
      if (!copy) return NULL;
      memcpy(copy, name, n + 1);
      b->name = copy;
      b->hash = h;
      ctx->var_len++;
      return b;
    }
    if (b->hash == h && strcmp(b->name, name) == 0) {
      if (b->is_func) apl_ast_dispose(&b->fn_ast);
      else apl_release(&b->val);
      b->is_func = 0;
      memset(&b->val, 0, sizeof b->val);
      memset(&b->fn_ast, 0, sizeof b->fn_ast);
      return b;
    }
    idx = (idx + 1) & mask;
  }
}

AplStatus apl_bind_array(AplCtx *ctx, const char *name, const AplArray *val) {
  AplBinding *b = apl_insert_slot(ctx, name);
  if (!b) return apl_set_err(ctx, APL_ERR_OOM, "WS FULL: binding allocation failed");
  b->is_func = 0;
  b->val = *val;
  apl_retain(&b->val);
  return APL_OK;
}

static AplExprId clone_ast_subtree(const AplAst *src, AplExprId id, AplAst *dst) {
  if (!id || id >= src->len) return 0;
  const AplNode *sn = &src->nodes[id];
  AplExprId ca = clone_ast_subtree(src, sn->a, dst);
  AplExprId cb = clone_ast_subtree(src, sn->b, dst);
  AplExprId cc = clone_ast_subtree(src, sn->c, dst);
  if (dst->len == dst->cap) {
    uint32_t nc = dst->cap ? dst->cap * 2 : 16;
    AplNode *p = (AplNode *)realloc(dst->nodes, nc * sizeof *p);
    if (!p) return 0;
    dst->nodes = p;
    dst->cap = nc;
  }
  AplExprId nid = dst->len++;
  AplNode dn = *sn;
  dn.a = ca; dn.b = cb; dn.c = cc;
  if (dn.name) {
    size_t slen = strlen(dn.name);
    char *sc = (char *)malloc(slen + 1);
    memcpy(sc, dn.name, slen + 1);
    if (dst->nstrings == dst->string_cap) {
      uint32_t sc2 = dst->string_cap ? dst->string_cap * 2 : 8;
      dst->strings = (char **)realloc(dst->strings, sc2 * sizeof(char *));
      dst->string_cap = sc2;
    }
    dst->strings[dst->nstrings++] = sc;
    dn.name = sc;
  }
  if (dn.kind == APL_N_LITERAL) apl_retain(&dn.lit);
  dst->nodes[nid] = dn;
  return nid;
}

AplStatus apl_bind_func(AplCtx *ctx, const char *name, const AplAst *src,
                        AplExprId root) {
  AplBinding *b = apl_insert_slot(ctx, name);
  if (!b) return apl_set_err(ctx, APL_ERR_OOM, "WS FULL: function binding failed");
  b->is_func = 1;
  memset(&b->fn_ast, 0, sizeof b->fn_ast);
  /* Reserve slot 0 as sentinel APL_N_NONE matching parse.c. */
  b->fn_ast.nodes = (AplNode *)calloc(16, sizeof(AplNode));
  b->fn_ast.cap = 16;
  b->fn_ast.len = 1;
  b->fn_root = clone_ast_subtree(src, root, &b->fn_ast);
  return APL_OK;
}

/* ---- Dyalog structural operations ---- */

static bool read_exact_int(const AplArray *a, uint64_t idx, int64_t *out) {
  int64_t off = (int64_t)apl_linear_to_offset(a, idx);
  if (a->elem == APL_F64) {
    double v = apl_read_f64_at(a, off);
    if (!isfinite(v) || floor(v) != v || v < (double)INT64_MIN || v >= 9223372036854775808.0)
      return false;
    *out = (int64_t)v;
    return true;
  }
  *out = apl_read_i64_at(a, off);
  return true;
}

AplStatus apl_op_iota(AplCtx *ctx, const AplArray *y, AplArray *out) {
  if (y->rank != 0 && !(y->rank == 1 && y->count == 1))
    return apl_set_err(ctx, APL_ERR_RANK, "RANK ERROR: iota expects non-negative scalar integer");
  int64_t n = 0;
  if (!read_exact_int(y, 0, &n) || n < 0)
    return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: iota expects non-negative integer");
  uint64_t ext[1] = {(uint64_t)n};
  AplStatus st = apl_alloc(ctx, APL_I64, 1, ext, out);
  if (st != APL_OK) return st;
  if (n > 0) {
    int64_t *p = (int64_t *)out->owner->data;
    int64_t base = (int64_t)ctx->io;
    for (int64_t i = 0; i < n; ++i) p[i] = base + i;
    out->owner->range_known = 1;
    out->owner->lo = base;
    out->owner->hi = base + n - 1;
  }
  return APL_OK;
}

AplStatus apl_op_shape(AplCtx *ctx, const AplArray *y, AplArray *out) {
  uint64_t ext[1] = {y->rank};
  AplStatus st = apl_alloc(ctx, APL_I64, 1, ext, out);
  if (st != APL_OK) return st;
  int64_t *p = out->owner ? (int64_t *)out->owner->data : NULL;
  int64_t lo = INT64_MAX, hi = INT64_MIN;
  for (uint8_t i = 0; i < y->rank; ++i) {
    int64_t e = (int64_t)y->extent[i];
    p[i] = e;
    if (e < lo) lo = e;
    if (e > hi) hi = e;
  }
  if (out->owner) {
    out->owner->range_known = 1;
    out->owner->lo = lo;
    out->owner->hi = hi;
  }
  return APL_OK;
}

AplStatus apl_op_reshape(AplCtx *ctx, const AplArray *x, const AplArray *y,
                         AplArray *out) {
  if (x->rank > 1)
    return apl_set_err(ctx, APL_ERR_RANK, "RANK ERROR: reshape left arg must be scalar or vector");
  if (x->count > APL_MAX_RANK)
    return apl_set_err(ctx, APL_ERR_LIMIT, "RANK LIMIT: reshape rank exceeds %u", APL_MAX_RANK);
  uint64_t ext[APL_MAX_RANK];
  for (uint64_t i = 0; i < x->count; ++i) {
    int64_t d = 0;
    if (!read_exact_int(x, i, &d) || d < 0)
      return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: reshape dimensions must be non-negative integers");
    ext[i] = (uint64_t)d;
  }
  /* Zero-copy view when input is contiguous and total count matches exactly. */
  uint64_t total = 1;
  for (uint64_t i = 0; i < x->count; ++i) {
    if (ext[i] == 0) { total = 0; break; }
    if (total > UINT64_MAX / ext[i])
      return apl_set_err(ctx, APL_ERR_LIMIT, "WS FULL: reshape size overflow");
    total *= ext[i];
  }
  if (y->contiguous && total == y->count && total > 0) {
    memset(out, 0, sizeof *out);
    out->owner = y->owner;
    apl_retain(out);
    out->origin = y->origin;
    out->count = total;
    out->rank = (uint8_t)x->count;
    out->elem = y->elem;
    out->contiguous = 1;
    int64_t s = (int64_t)apl_elem_size(y->elem);
    for (int i = (int)out->rank - 1; i >= 0; --i) {
      out->extent[i] = ext[i];
      out->stride[i] = s;
      s *= (int64_t)ext[i];
    }
    return APL_OK;
  }
  AplStatus st = apl_alloc(ctx, y->elem, (uint8_t)x->count, ext, out);
  if (st != APL_OK) return st;
  if (out->count == 0) return APL_OK;
  size_t esz = apl_elem_size(y->elem);
  if (y->count == 0) {
    /* Dyalog: reshaping an empty numeric array fills with prototype 0. */
    memset(out->owner->data, 0, (size_t)out->count * esz);
    if (y->elem != APL_F64) {
      out->owner->range_known = 1;
      out->owner->lo = 0;
      out->owner->hi = 0;
    }
    return APL_OK;
  }
  /* Cyclic row-major repetition/truncation per Dyalog specification. */
  for (uint64_t i = 0; i < out->count; ++i) {
    uint64_t off = apl_linear_to_offset(y, i % y->count);
    memcpy(out->owner->data + i * esz, y->owner->data + off, esz);
  }
  if (y->owner && y->owner->range_known) {
    out->owner->range_known = 1;
    out->owner->lo = y->owner->lo;
    out->owner->hi = y->owner->hi;
  }
  return APL_OK;
}

AplStatus apl_op_ravel(AplCtx *ctx, const AplArray *y, AplArray *out) {
  uint64_t ext[1] = {y->count};
  if (y->contiguous && y->count > 0) {
    memset(out, 0, sizeof *out);
    out->owner = y->owner;
    apl_retain(out);
    out->origin = y->origin;
    out->count = y->count;
    out->rank = 1;
    out->elem = y->elem;
    out->contiguous = 1;
    out->extent[0] = y->count;
    out->stride[0] = (int64_t)apl_elem_size(y->elem);
    return APL_OK;
  }
  AplStatus st = apl_alloc(ctx, y->elem, 1, ext, out);
  if (st != APL_OK) return st;
  if (y->count == 0) return APL_OK;
  size_t esz = apl_elem_size(y->elem);
  for (uint64_t i = 0; i < y->count; ++i) {
    uint64_t off = apl_linear_to_offset(y, i);
    memcpy(out->owner->data + i * esz, y->owner->data + off, esz);
  }
  if (y->owner && y->owner->range_known) {
    out->owner->range_known = 1;
    out->owner->lo = y->owner->lo;
    out->owner->hi = y->owner->hi;
  }
  return APL_OK;
}

AplStatus apl_op_catenate(AplCtx *ctx, const AplArray *x, const AplArray *y,
                          AplArray *out) {
  /* Dyalog `,` catenates along the last axis; scalars extend to match other rank. */
  uint8_t elem = x->elem > y->elem ? x->elem : y->elem;
  if (x->rank <= 1 && y->rank <= 1) {
    uint64_t ext[1] = {x->count + y->count};
    AplStatus st = apl_alloc(ctx, elem, 1, ext, out);
    if (st != APL_OK) return st;
    for (uint64_t i = 0; i < x->count; ++i) {
      int64_t off = (int64_t)apl_linear_to_offset(x, i);
      if (elem == APL_F64) ((double *)out->owner->data)[i] = apl_read_f64_at(x, off);
      else if (elem == APL_I64) ((int64_t *)out->owner->data)[i] = apl_read_i64_at(x, off);
      else out->owner->data[i] = (uint8_t)apl_read_i64_at(x, off);
    }
    for (uint64_t i = 0; i < y->count; ++i) {
      int64_t off = (int64_t)apl_linear_to_offset(y, i);
      uint64_t d = x->count + i;
      if (elem == APL_F64) ((double *)out->owner->data)[d] = apl_read_f64_at(y, off);
      else if (elem == APL_I64) ((int64_t *)out->owner->data)[d] = apl_read_i64_at(y, off);
      else out->owner->data[d] = (uint8_t)apl_read_i64_at(y, off);
    }
    apl_update_i64_range(out);
    return APL_OK;
  }
  if (x->rank != y->rank)
    return apl_set_err(ctx, APL_ERR_RANK, "RANK ERROR: catenate rank mismatch");
  uint64_t ext[APL_MAX_RANK];
  for (uint8_t d = 0; d + 1 < x->rank; ++d) {
    if (x->extent[d] != y->extent[d])
      return apl_set_err(ctx, APL_ERR_LENGTH, "LENGTH ERROR: catenate leading axes mismatch");
    ext[d] = x->extent[d];
  }
  uint64_t lx = x->extent[x->rank - 1], ly = y->extent[y->rank - 1];
  ext[x->rank - 1] = lx + ly;
  AplStatus st = apl_alloc(ctx, elem, x->rank, ext, out);
  if (st != APL_OK) return st;
  uint64_t rows = (lx + ly) ? (out->count / (lx + ly)) : 0;
  for (uint64_t r = 0; r < rows; ++r) {
    for (uint64_t j = 0; j < lx; ++j) {
      int64_t off = (int64_t)apl_linear_to_offset(x, r * lx + j);
      uint64_t d = r * (lx + ly) + j;
      if (elem == APL_F64) ((double *)out->owner->data)[d] = apl_read_f64_at(x, off);
      else if (elem == APL_I64) ((int64_t *)out->owner->data)[d] = apl_read_i64_at(x, off);
      else out->owner->data[d] = (uint8_t)apl_read_i64_at(x, off);
    }
    for (uint64_t j = 0; j < ly; ++j) {
      int64_t off = (int64_t)apl_linear_to_offset(y, r * ly + j);
      uint64_t d = r * (lx + ly) + lx + j;
      if (elem == APL_F64) ((double *)out->owner->data)[d] = apl_read_f64_at(y, off);
      else if (elem == APL_I64) ((int64_t *)out->owner->data)[d] = apl_read_i64_at(y, off);
      else out->owner->data[d] = (uint8_t)apl_read_i64_at(y, off);
    }
  }
  apl_update_i64_range(out);
  return APL_OK;
}

AplStatus apl_op_transpose(AplCtx *ctx, const AplArray *y, AplArray *out) {
  (void)ctx;
  /* Zero-copy view: reverse extent[] and stride[] per Dyalog monadic ⍉. */
  *out = *y;
  apl_retain(out);
  if (y->rank <= 1) return APL_OK;
  for (uint8_t i = 0; i < y->rank; ++i) {
    out->extent[i] = y->extent[y->rank - 1 - i];
    out->stride[i] = y->stride[y->rank - 1 - i];
  }
  out->contiguous = 0;
  return APL_OK;
}

AplStatus apl_op_reverse(AplCtx *ctx, const AplArray *y, int axis, AplArray *out) {
  (void)ctx;
  *out = *y;
  apl_retain(out);
  if (y->rank == 0 || y->count == 0) return APL_OK;
  int ax = axis < 0 ? (int)y->rank - 1 : axis;
  if (ax < 0 || ax >= (int)y->rank)
    return apl_set_err(ctx, APL_ERR_RANK, "RANK ERROR: invalid reverse axis");
  if (out->extent[ax] > 1) {
    /* Zero-copy view: advance origin to last element along `ax`, negate stride. */
    out->origin += (int64_t)(out->extent[ax] - 1) * out->stride[ax];
    out->stride[ax] = -out->stride[ax];
    out->contiguous = 0;
  }
  return APL_OK;
}

AplStatus apl_op_rotate(AplCtx *ctx, const AplArray *x, const AplArray *y,
                        int axis, AplArray *out) {
  if (x->rank != 0)
    return apl_set_err(ctx, APL_ERR_RANK, "RANK ERROR: rotate expects scalar shift");
  int64_t shift = 0;
  if (!read_exact_int(x, 0, &shift))
    return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: rotate shift must be integer");
  if (y->rank == 0) return apl_clone_contiguous(ctx, y, out);
  int ax = axis < 0 ? (int)y->rank - 1 : axis;
  if (ax < 0 || ax >= (int)y->rank)
    return apl_set_err(ctx, APL_ERR_RANK, "RANK ERROR: invalid rotate axis");
  AplStatus st = apl_alloc(ctx, y->elem, y->rank, y->extent, out);
  if (st != APL_OK || y->count == 0) return st;
  uint64_t len = y->extent[ax];
  int64_t k = shift % (int64_t)len;
  if (k < 0) k += (int64_t)len;
  size_t esz = apl_elem_size(y->elem);
  uint64_t coords[APL_MAX_RANK];
  for (uint64_t i = 0; i < out->count; ++i) {
    uint64_t rem = i;
    for (int d = (int)y->rank - 1; d >= 0; --d) {
      coords[d] = rem % y->extent[d];
      rem /= y->extent[d];
    }
    coords[ax] = (coords[ax] + (uint64_t)k) % len;
    int64_t src_off = y->origin;
    for (uint8_t d = 0; d < y->rank; ++d)
      src_off += (int64_t)coords[d] * y->stride[d];
    memcpy(out->owner->data + i * esz, y->owner->data + src_off, esz);
  }
  if (y->owner && y->owner->range_known) {
    out->owner->range_known = 1;
    out->owner->lo = y->owner->lo;
    out->owner->hi = y->owner->hi;
  }
  return APL_OK;
}

AplStatus apl_op_tally(AplCtx *ctx, const AplArray *y, AplArray *out) {
  int64_t n = y->rank == 0 ? 1 : (int64_t)y->extent[0];
  return apl_scalar_i64(ctx, n, out);
}

AplStatus apl_op_first(AplCtx *ctx, const AplArray *y, AplArray *out) {
  if (y->count == 0) {
    if (y->elem == APL_F64) return apl_scalar_f64(ctx, 0.0, out);
    if (y->elem == APL_BOOL) return apl_scalar_bool(ctx, 0, out);
    return apl_scalar_i64(ctx, 0, out);
  }
  if (y->elem == APL_F64) return apl_scalar_f64(ctx, apl_read_f64_at(y, y->origin), out);
  if (y->elem == APL_BOOL) return apl_scalar_bool(ctx, (uint8_t)apl_read_i64_at(y, y->origin), out);
  return apl_scalar_i64(ctx, apl_read_i64_at(y, y->origin), out);
}

AplStatus apl_op_take(AplCtx *ctx, const AplArray *x, const AplArray *y,
                      AplArray *out) {
  if (x->rank > 1)
    return apl_set_err(ctx, APL_ERR_RANK, "RANK ERROR: take left arg must be scalar or vector");
  AplArray yv = *y;
  bool y_scalar = (y->rank == 0);
  if (y_scalar) {
    yv.rank = (uint8_t)(x->count ? x->count : 1);
    for (uint8_t d = 0; d < yv.rank; ++d) { yv.extent[d] = 1; yv.stride[d] = 0; }
    yv.contiguous = 0;
  }
  if (x->count != yv.rank)
    return apl_set_err(ctx, APL_ERR_LENGTH, "LENGTH ERROR: take count must match rank");
  int64_t req[APL_MAX_RANK];
  uint64_t ext[APL_MAX_RANK];
  for (uint8_t d = 0; d < yv.rank; ++d) {
    if (!read_exact_int(x, d, &req[d]))
      return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: take requires integer count");
    ext[d] = (uint64_t)(req[d] < 0 ? -req[d] : req[d]);
  }
  AplStatus st = apl_alloc(ctx, yv.elem, yv.rank, ext, out);
  if (st != APL_OK || out->count == 0) return st;
  size_t esz = apl_elem_size(yv.elem);
  memset(out->owner->data, 0, (size_t)out->count * esz);
  for (uint64_t i = 0; i < out->count; ++i) {
    uint64_t rem = i;
    bool in_bounds = true;
    int64_t src_off = yv.origin;
    for (int d = (int)yv.rank - 1; d >= 0; --d) {
      uint64_t c = rem % ext[d];
      rem /= ext[d];
      int64_t sc = req[d] >= 0 ? (int64_t)c
                               : (int64_t)yv.extent[d] - (int64_t)ext[d] + (int64_t)c;
      if (sc < 0 || (uint64_t)sc >= yv.extent[d]) { in_bounds = false; break; }
      src_off += sc * yv.stride[d];
    }
    if (in_bounds && yv.owner)
      memcpy(out->owner->data + i * esz, yv.owner->data + src_off, esz);
  }
  apl_update_i64_range(out);
  return APL_OK;
}

AplStatus apl_op_drop(AplCtx *ctx, const AplArray *x, const AplArray *y,
                      AplArray *out) {
  if (x->rank > 1)
    return apl_set_err(ctx, APL_ERR_RANK, "RANK ERROR: drop left arg must be scalar or vector");
  if (x->count != y->rank)
    return apl_set_err(ctx, APL_ERR_LENGTH, "LENGTH ERROR: drop count must match rank");
  uint64_t ext[APL_MAX_RANK];
  int64_t start[APL_MAX_RANK];
  for (uint8_t d = 0; d < y->rank; ++d) {
    int64_t k = 0;
    if (!read_exact_int(x, d, &k))
      return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: drop requires integer count");
    uint64_t drop = (uint64_t)(k < 0 ? -k : k);
    ext[d] = drop >= y->extent[d] ? 0 : y->extent[d] - drop;
    start[d] = k >= 0 ? (int64_t)drop : 0;
  }
  /* Zero-copy slice view when dropping along a non-empty array! */
  uint64_t total = 1;
  for (uint8_t d = 0; d < y->rank; ++d) total *= ext[d];
  if (total == 0) return apl_alloc(ctx, y->elem, y->rank, ext, out);
  *out = *y;
  apl_retain(out);
  out->count = total;
  out->contiguous = (y->contiguous && (y->rank <= 1));
  for (uint8_t d = 0; d < y->rank; ++d) {
    out->origin += start[d] * y->stride[d];
    out->extent[d] = ext[d];
  }
  return APL_OK;
}

AplStatus apl_op_index(AplCtx *ctx, const AplArray *y, const AplArray *idx,
                       AplArray *out) {
  if (y->rank != 1)
    return apl_set_err(ctx, APL_ERR_RANK, "RANK ERROR: Y[I] prototype supports rank-1 target");
  /* Prevalidate all indices before allocating to preserve exact error order. */
  for (uint64_t i = 0; i < idx->count; ++i) {
    int64_t k = 0;
    if (!read_exact_int(idx, i, &k))
      return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: index must be integer");
    k -= (int64_t)ctx->io;
    if (k < 0 || (uint64_t)k >= y->extent[0])
      return apl_set_err(ctx, APL_ERR_INDEX, "INDEX ERROR: index %lld out of range [0..%llu)",
                         (long long)k, (unsigned long long)y->extent[0]);
  }
  AplStatus st = apl_alloc(ctx, y->elem, idx->rank, idx->extent, out);
  if (st != APL_OK || out->count == 0) return st;
  size_t esz = apl_elem_size(y->elem);
  for (uint64_t i = 0; i < idx->count; ++i) {
    int64_t k = 0;
    (void)read_exact_int(idx, i, &k);
    k -= (int64_t)ctx->io;
    int64_t off = y->origin + k * y->stride[0];
    memcpy(out->owner->data + i * esz, y->owner->data + off, esz);
  }
  if (y->owner && y->owner->range_known) {
    out->owner->range_known = 1;
    out->owner->lo = y->owner->lo;
    out->owner->hi = y->owner->hi;
  }
  return APL_OK;
}

AplStatus apl_op_compress(AplCtx *ctx, const AplArray *mask, const AplArray *y,
                          int axis, AplArray *out) {
  if (mask->rank > 1)
    return apl_set_err(ctx, APL_ERR_RANK, "RANK ERROR: replicate mask must be scalar or vector");
  if (y->rank == 0) {
    /* Scalar y replicated by vector or scalar mask. */
    uint64_t total = 0;
    for (uint64_t i = 0; i < mask->count; ++i) {
      int64_t rep = 0;
      if (!read_exact_int(mask, i, &rep) || rep < 0)
        return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: replicate count must be non-negative integer");
      total += (uint64_t)rep;
    }
    uint64_t ext[1] = {total};
    AplStatus st = apl_alloc(ctx, y->elem, 1, ext, out);
    if (st != APL_OK || total == 0) return st;
    size_t esz = apl_elem_size(y->elem);
    for (uint64_t i = 0; i < total; ++i)
      memcpy(out->owner->data + i * esz, y->owner->data + y->origin, esz);
    if (y->owner && y->owner->range_known) {
      out->owner->range_known = 1;
      out->owner->lo = y->owner->lo;
      out->owner->hi = y->owner->hi;
    }
    return APL_OK;
  }
  int ax = axis < 0 ? (int)y->rank - 1 : axis;
  if (ax < 0 || ax >= (int)y->rank)
    return apl_set_err(ctx, APL_ERR_RANK, "RANK ERROR: invalid compress axis");
  uint64_t len = y->extent[ax];
  if (mask->rank == 1 && mask->count != len)
    return apl_set_err(ctx, APL_ERR_LENGTH, "LENGTH ERROR: mask length %llu != axis %llu",
                       (unsigned long long)mask->count, (unsigned long long)len);
  uint64_t new_len = 0;
  for (uint64_t i = 0; i < len; ++i) {
    int64_t rep = 0;
    if (!read_exact_int(mask, mask->rank == 0 ? 0 : i, &rep) || rep < 0)
      return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: replicate count must be non-negative integer");
    new_len += (uint64_t)rep;
  }
  uint64_t ext[APL_MAX_RANK];
  for (uint8_t d = 0; d < y->rank; ++d) ext[d] = y->extent[d];
  ext[ax] = new_len;
  AplStatus st = apl_alloc(ctx, y->elem, y->rank, ext, out);
  if (st != APL_OK || out->count == 0) return st;
  size_t esz = apl_elem_size(y->elem);
  if (y->rank == 1) {
    uint64_t w = 0;
    for (uint64_t i = 0; i < len; ++i) {
      int64_t rep = 0;
      (void)read_exact_int(mask, mask->rank == 0 ? 0 : i, &rep);
      int64_t src_off = y->origin + (int64_t)i * y->stride[0];
      for (int64_t r = 0; r < rep; ++r)
        memcpy(out->owner->data + (w++) * esz, y->owner->data + src_off, esz);
    }
  } else {
    /* General multi-dimensional replicate along axis `ax`. */
    uint64_t outer = 1, inner = 1;
    for (int d = 0; d < ax; ++d) outer *= y->extent[d];
    for (int d = ax + 1; d < (int)y->rank; ++d) inner *= y->extent[d];
    uint64_t w = 0;
    for (uint64_t o = 0; o < outer; ++o) {
      for (uint64_t i = 0; i < len; ++i) {
        int64_t rep = 0;
        (void)read_exact_int(mask, mask->rank == 0 ? 0 : i, &rep);
        for (int64_t r = 0; r < rep; ++r) {
          for (uint64_t j = 0; j < inner; ++j) {
            uint64_t src_lin = (o * len + i) * inner + j;
            uint64_t src_off = apl_linear_to_offset(y, src_lin);
            memcpy(out->owner->data + (w++) * esz, y->owner->data + src_off, esz);
          }
        }
      }
    }
  }
  if (y->owner && y->owner->range_known) {
    out->owner->range_known = 1;
    out->owner->lo = y->owner->lo;
    out->owner->hi = y->owner->hi;
  }
  return APL_OK;
}

/* ---- Grade Up (⍋) & Grade Down (⍒) via stable AIR_DEFINE_SORT ---- */

typedef struct { int64_t v; uint64_t idx; } AplGradeI64;
typedef struct { double  v; uint64_t idx; } AplGradeF64;
typedef struct {
  const AplArray *arr;
  uint64_t row_len;
  uint64_t idx;
} AplGradeRow;

#define APL_GI64_ASC(a, b)  ((a).v < (b).v)
#define APL_GI64_DESC(a, b) ((a).v > (b).v)
#define APL_GF64_ASC(a, b)  ((a).v < (b).v)
#define APL_GF64_DESC(a, b) ((a).v > (b).v)

static inline int apl_grade_row_cmp(const AplGradeRow *a, const AplGradeRow *b) {
  const AplArray *arr = a->arr;
  uint64_t rl = a->row_len;
  uint64_t ba = a->idx * rl, bb = b->idx * rl;
  if (arr->elem == APL_F64) {
    for (uint64_t j = 0; j < rl; ++j) {
      double va = apl_read_f64_at(arr, (int64_t)apl_linear_to_offset(arr, ba + j));
      double vb = apl_read_f64_at(arr, (int64_t)apl_linear_to_offset(arr, bb + j));
      if (va < vb) return -1;
      if (va > vb) return 1;
    }
  } else {
    for (uint64_t j = 0; j < rl; ++j) {
      int64_t va = apl_read_i64_at(arr, (int64_t)apl_linear_to_offset(arr, ba + j));
      int64_t vb = apl_read_i64_at(arr, (int64_t)apl_linear_to_offset(arr, bb + j));
      if (va < vb) return -1;
      if (va > vb) return 1;
    }
  }
  return 0;
}

#define APL_GROW_ASC(a, b)  (apl_grade_row_cmp(&(a), &(b)) < 0)
#define APL_GROW_DESC(a, b) (apl_grade_row_cmp(&(a), &(b)) > 0)

AIR_DEFINE_SORT(apl_sort_i64_asc,  AplGradeI64, APL_GI64_ASC)
AIR_DEFINE_SORT(apl_sort_i64_desc, AplGradeI64, APL_GI64_DESC)
AIR_DEFINE_SORT(apl_sort_f64_asc,  AplGradeF64, APL_GF64_ASC)
AIR_DEFINE_SORT(apl_sort_f64_desc, AplGradeF64, APL_GF64_DESC)
AIR_DEFINE_SORT(apl_sort_row_asc,  AplGradeRow, APL_GROW_ASC)
AIR_DEFINE_SORT(apl_sort_row_desc, AplGradeRow, APL_GROW_DESC)

AplStatus apl_op_grade(AplCtx *ctx, const AplArray *y, bool descending,
                       AplArray *out) {
  if (y->rank == 0)
    return apl_set_err(ctx, APL_ERR_RANK, "RANK ERROR: grade requires rank >= 1");
  uint64_t n = y->extent[0];
  uint64_t ext[1] = {n};
  AplStatus st = apl_alloc(ctx, APL_I64, 1, ext, out);
  if (st != APL_OK) return st;
  if (n == 0) return APL_OK;
  int64_t *dst = (int64_t *)out->owner->data;
  int64_t io = (int64_t)ctx->io;

  if (y->rank == 1) {
    if (y->elem == APL_F64) {
      AplGradeF64 *tmp = (AplGradeF64 *)malloc((size_t)n * sizeof *tmp);
      if (!tmp) { apl_release(out); return apl_set_err(ctx, APL_ERR_OOM, "WS FULL"); }
      for (uint64_t i = 0; i < n; ++i)
        tmp[i] = (AplGradeF64){apl_read_f64_at(y, (int64_t)apl_linear_to_offset(y, i)), i};
      if (descending) apl_sort_f64_desc(tmp, (size_t)n);
      else apl_sort_f64_asc(tmp, (size_t)n);
      for (uint64_t i = 0; i < n; ++i) dst[i] = (int64_t)tmp[i].idx + io;
      free(tmp);
    } else {
      AplGradeI64 *tmp = (AplGradeI64 *)malloc((size_t)n * sizeof *tmp);
      if (!tmp) { apl_release(out); return apl_set_err(ctx, APL_ERR_OOM, "WS FULL"); }
      for (uint64_t i = 0; i < n; ++i)
        tmp[i] = (AplGradeI64){apl_read_i64_at(y, (int64_t)apl_linear_to_offset(y, i)), i};
      if (descending) apl_sort_i64_desc(tmp, (size_t)n);
      else apl_sort_i64_asc(tmp, (size_t)n);
      for (uint64_t i = 0; i < n; ++i) dst[i] = (int64_t)tmp[i].idx + io;
      free(tmp);
    }
  } else {
    uint64_t row_len = y->count / n;
    AplGradeRow *tmp = (AplGradeRow *)malloc((size_t)n * sizeof *tmp);
    if (!tmp) { apl_release(out); return apl_set_err(ctx, APL_ERR_OOM, "WS FULL"); }
    for (uint64_t i = 0; i < n; ++i)
      tmp[i] = (AplGradeRow){y, row_len, i};
    if (descending) apl_sort_row_desc(tmp, (size_t)n);
    else apl_sort_row_asc(tmp, (size_t)n);
    for (uint64_t i = 0; i < n; ++i) dst[i] = (int64_t)tmp[i].idx + io;
    free(tmp);
  }
  out->owner->range_known = 1;
  out->owner->lo = io;
  out->owner->hi = io + (int64_t)n - 1;
  return APL_OK;
}

/* ---- Dyadic Index-Of (X ⍳ Y): flat open-addressed table + 32-bit Bloom ---- */

static inline uint64_t apl_canon_f64_bits(double v) {
  /* Dyalog treats -0.0 and +0.0 as numerically identical keys. */
  if (v == 0.0) v = 0.0;
  uint64_t bits = 0;
  memcpy(&bits, &v, sizeof bits);
  return bits;
}

static inline uint64_t apl_mix64(uint64_t x) {
  x ^= x >> 30;
  x *= UINT64_C(0xBF58476D1CE4E5B9);
  x ^= x >> 27;
  x *= UINT64_C(0x94D049BB133111EB);
  x ^= x >> 31;
  return x;
}

typedef struct {
  uint64_t key;
  uint64_t idx_plus1; /* 0 = empty slot; otherwise 1-based first match in X */
} AplIdxSlot;

AplStatus apl_op_index_of(AplCtx *ctx, const AplArray *x, const AplArray *y,
                          AplArray *out) {
  if (x->rank != 1)
    return apl_set_err(ctx, APL_ERR_RANK, "RANK ERROR: dyadic index-of requires rank-1 left argument");
  AplStatus st = apl_alloc(ctx, APL_I64, y->rank, y->extent, out);
  if (st != APL_OK) return st;
  if (y->count == 0) return APL_OK;
  int64_t *dst = (int64_t *)out->owner->data;
  int64_t io = (int64_t)ctx->io;
  uint64_t nx = x->extent[0];
  int64_t miss = (int64_t)nx + io;

  if (nx == 0) {
    for (uint64_t i = 0; i < y->count; ++i) dst[i] = miss;
    out->owner->range_known = 1;
    out->owner->lo = miss;
    out->owner->hi = miss;
    return APL_OK;
  }

  /* Integer-exact mode when neither operand is F64; otherwise canonical double
   * bits so 3 and 3.0 match identically. */
  bool int_mode = (x->elem != APL_F64 && y->elem != APL_F64);

  /* Flat power-of-2 open-addressed hash table (<= 50% load) guarded by an array
   * of 32-bit blocked Bloom filters for O(1) miss rejection. */
  size_t cap = 16;
  while (cap < (size_t)nx * 2u) cap <<= 1;
  size_t mask = cap - 1;
  size_t bwords = cap / 8;
  if (bwords < 8) bwords = 8;
  size_t bmask = bwords - 1;

  AplIdxSlot *tab = (AplIdxSlot *)calloc(cap, sizeof *tab);
  uint32_t *bloom = (uint32_t *)calloc(bwords, sizeof *bloom);
  if (!tab || !bloom) {
    free(tab); free(bloom); apl_release(out);
    return apl_set_err(ctx, APL_ERR_OOM, "WS FULL: index-of table OOM");
  }

  for (uint64_t i = 0; i < nx; ++i) {
    int64_t off = (int64_t)apl_linear_to_offset(x, i);
    uint64_t key = int_mode ? (uint64_t)apl_read_i64_at(x, off)
                            : apl_canon_f64_bits(apl_read_f64_at(x, off));
    uint64_t h = apl_mix64(key);
    uint32_t bm = (1u << (h & 31u)) | (1u << ((h >> 5) & 31u));
    bloom[(h >> 10) & bmask] |= bm;
    size_t slot = (size_t)h & mask;
    for (;;) {
      if (!tab[slot].idx_plus1) {
        tab[slot].key = key;
        tab[slot].idx_plus1 = i + 1;
        break;
      }
      if (tab[slot].key == key) break; /* Dyalog: keep FIRST occurrence in X */
      slot = (slot + 1) & mask;
    }
  }

  for (uint64_t i = 0; i < y->count; ++i) {
    int64_t off = (int64_t)apl_linear_to_offset(y, i);
    uint64_t key = int_mode ? (uint64_t)apl_read_i64_at(y, off)
                            : apl_canon_f64_bits(apl_read_f64_at(y, off));
    uint64_t h = apl_mix64(key);
    uint32_t bm = (1u << (h & 31u)) | (1u << ((h >> 5) & 31u));
    if ((bloom[(h >> 10) & bmask] & bm) != bm) {
      dst[i] = miss;
      continue;
    }
    size_t slot = (size_t)h & mask;
    int64_t res = miss;
    for (;;) {
      if (!tab[slot].idx_plus1) break;
      if (tab[slot].key == key) {
        res = (int64_t)(tab[slot].idx_plus1 - 1) + io;
        break;
      }
      slot = (slot + 1) & mask;
    }
    dst[i] = res;
  }

  free(tab);
  free(bloom);
  out->owner->range_known = 1;
  out->owner->lo = io;
  out->owner->hi = miss;
  return APL_OK;
}

static void print_elem(FILE *out, const AplArray *a, int64_t off) {
  if (a->elem == APL_F64) {
    double v = apl_read_f64_at(a, off);
    if (v == 0.0 && signbit(v)) fputs("¯0", out);
    else if (v < 0.0) fprintf(out, "¯%.10g", -v);
    else fprintf(out, "%.10g", v);
  } else {
    int64_t v = apl_read_i64_at(a, off);
    if (v < 0) fprintf(out, "¯%llu", (unsigned long long)(-(uint64_t)v));
    else fprintf(out, "%lld", (long long)v);
  }
}

void apl_print(FILE *out, const AplArray *a) {
  if (a->count == 0) {
    fputc('\n', out);
    return;
  }
  if (a->rank == 0) {
    print_elem(out, a, a->origin);
    fputc('\n', out);
    return;
  }
  uint64_t cols = a->extent[a->rank - 1];
  uint64_t rows = a->count / cols;
  uint64_t plane = a->rank >= 2 ? a->extent[a->rank - 2] : rows;
  for (uint64_t r = 0; r < rows; ++r) {
    if (a->rank >= 3 && r > 0 && (r % plane) == 0) fputc('\n', out);
    for (uint64_t c = 0; c < cols; ++c) {
      if (c > 0) fputc(' ', out);
      int64_t off = (int64_t)apl_linear_to_offset(a, r * cols + c);
      print_elem(out, a, off);
    }
    fputc('\n', out);
  }
}
