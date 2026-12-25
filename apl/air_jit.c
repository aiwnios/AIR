/* Fused domain planner, direct AirFunction emitter, and flat kernel cache.
 *
 * Instead of lowering each APL primitive to a temporary array or building a
 * second SSA IR, this module expands Dyalog trains and operators inline into
 * a bounded flat DAG (zero linked lists) with same-domain CSE, proves integer
 * overflow safety from lazy AplBuf [lo, hi] bounds, and emits canonical
 * AirFunction loops straight to air_compile_detailed().
 *
 * Supported fused kernel classes:
 *  - KERN_MAP:      arbitrary pointwise DAG (including trains, ⍨, comparisons,
 *                   scalar broadcast, contiguous & strided 1D views)
 *  - KERN_REDUCE:   fused map-reduce (`+/ A×B`, `A (+/ (×⍨ -)) B`, `+/ A>B`, ...)
 *  - KERN_SCAN:     fused associative prefix scan (`+\ (A×B)`, `⌊\ X`, ...)
 *  - KERN_COMPRESS: push-fused filter (`(A>0) / (A + B×C)` in one pass)
 *  - KERN_MATMUL:   fused 2D dense inner product `A +.× B` (matvec & matmul,
 *                   preserving arbitrary signed strides for zero-copy `⍉B`)
 *
 * All kernels share one 6-register C ABI:
 *   int64_t kernel(void *dst, const void *const *ptrs, const int64_t *strides,
 *                  uint64_t n, uint64_t m, uint64_t k)
 * `dst` is marked param_restrict[0]=1 and cir_frame_private=1 so AIR's AA and
 * global allocator keep all leaf pointers/strides in registers with zero spills. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "apl.h"
#include "air_dsl.h"
#include "air/cpu.h"
#include "air/tier.h"
#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#define DAG_MAX_NODES 64
#define DAG_MAX_LEAVES 12

typedef enum {
  KERN_MAP = 0,
  KERN_REDUCE = 1,
  KERN_SCAN = 2,
  KERN_COMPRESS = 3,
  KERN_MATMUL = 4,
  KERN_RANK_RED2D = 5,
  KERN_RANK_MAP2D = 6,
} KernKind;

typedef enum {
  D_LEAF = 0,
  D_MONAD,
  D_DYAD,
} DagKind;

typedef struct {
  uint8_t kind;       /* DagKind */
  uint8_t prim;       /* AplPrim */
  uint8_t elem;       /* result AplElem */
  uint8_t leaf_idx;   /* for D_LEAF */
  uint8_t a, b;       /* child DAG indices */
  uint8_t range_ok;   /* 1 if lo..hi bounds every element of this node */
  int64_t lo, hi;     /* exact integer interval bounds for overflow proofs */
} DagNode;

typedef struct {
  AplArray arr;       /* retained leaf array */
  uint8_t is_scalar;  /* 1 if count==1 broadcast (stride 0) */
  uint8_t elem;
} DagLeaf;

typedef struct {
  DagNode nodes[DAG_MAX_NODES];
  uint8_t nnodes;
  DagLeaf leaves[DAG_MAX_LEAVES];
  uint8_t nleaves;
  bool has_domain;
  uint8_t rank;
  uint64_t extent[APL_MAX_RANK];
  uint64_t count;
  double ct;          /* non-zero when any F64 comparison uses ⎕CT tolerance */
} AplDag;

static void dag_dispose(AplDag *d) {
  for (uint8_t i = 0; i < d->nleaves; ++i)
    apl_release(&d->leaves[i].arr);
  d->nleaves = 0;
  d->nnodes = 0;
}

static inline uint32_t kbloom_mask(uint64_t h) {
  return (UINT32_C(1) << (h & 31u)) | (UINT32_C(1) << ((h >> 16) & 31u));
}
static inline unsigned kbloom_word(uint64_t h) {
  return (unsigned)((h >> 5) & (APL_BLOOM_WORDS - 1));
}

static uint64_t fnv64(const void *data, size_t n) {
  const uint8_t *p = (const uint8_t *)data;
  uint64_t h = UINT64_C(14695981039346656037);
  for (size_t i = 0; i < n; ++i)
    h = (h ^ p[i]) * UINT64_C(1099511628211);
  return h;
}

static double now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

/* ---- Native W^X publisher & flat open-addressed kernel cache ---- */

static AirTarget host_air_target(void) {
#if defined(__aarch64__) || defined(_M_ARM64)
  return AIR_TARGET_AARCH64;
#elif defined(__riscv) && __riscv_xlen == 64
  return AIR_TARGET_RV64;
#else
  return AIR_TARGET_X64_SYSV;
#endif
}

static void *publish_rx_code(const uint8_t *bytes, size_t size, size_t *mapped_sz) {
  size_t ps = 4096;
  size_t alloc = (size + ps - 1) & ~(ps - 1);
  if (!alloc) alloc = ps;
  void *mem = mmap(NULL, alloc, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) return NULL;
  memcpy(mem, bytes, size);
  if (mprotect(mem, alloc, PROT_READ | PROT_EXEC) != 0) {
    munmap(mem, alloc);
    return NULL;
  }
#if defined(__aarch64__) || defined(__riscv)
  __builtin___clear_cache((char *)mem, (char *)mem + size);
#endif
  *mapped_sz = alloc;
  return mem;
}

typedef struct {
  void *ptr;
  size_t size;
} AplTierAlloc;

static size_t apl_page_round(size_t sz) {
  size_t ps = 4096;
  return sz ? ((sz + ps - 1) & ~(ps - 1)) : ps;
}

static void *apl_tier_alloc_code(void *vctx, size_t size, size_t align,
                                 uint8_t **rw_out, void **exec_out) {
  (void)vctx; (void)align;
  size_t map_sz = apl_page_round(size);
  void *mem = mmap(NULL, map_sz, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) return NULL;
  AplTierAlloc *h = (AplTierAlloc *)malloc(sizeof *h);
  if (!h) { munmap(mem, map_sz); return NULL; }
  h->ptr = mem;
  h->size = map_sz;
  *rw_out = (uint8_t *)mem;
  *exec_out = mem;
  return h;
}

static void apl_tier_free_code(void *vctx, void *handle) {
  (void)vctx;
  AplTierAlloc *h = (AplTierAlloc *)handle;
  if (!h) return;
  munmap(h->ptr, h->size);
  free(h);
}

static void apl_tier_flush_code(void *vctx, uint8_t *rw, void *exec, size_t size) {
  (void)vctx;
  size_t map_sz = apl_page_round(size);
  (void)mprotect(rw, map_sz, PROT_READ | PROT_EXEC);
#if defined(__aarch64__) || defined(__riscv)
  __builtin___clear_cache((char *)exec, (char *)exec + size);
#else
  (void)exec;
#endif
}

static void apl_tier_on_promote(void *vctx, const char *name, uint8_t from_tier,
                                uint8_t to_tier, void *exec,
                                const AirTierPromoteStats *stats) {
  (void)name; (void)from_tier; (void)exec; (void)stats;
  AplCtx *ctx = (AplCtx *)vctx;
  if (!ctx) return;
  if (to_tier == 1)      ctx->stats.t1_promos++;
  else if (to_tier == 2) ctx->stats.t2_promos++;
  else if (to_tier >= 3) ctx->stats.t3_promos++;
}

void apl_jit_cache_dispose(AplCtx *ctx) {
  if (!ctx || !ctx->kernels) return;
  DO(ctx->kernel_cap, {
    if (ctx->kernels[i].tier_entry)
      air_tier_entry_free(ctx->kernels[i].tier_entry);
    else if (ctx->kernels[i].code_rx)
      munmap(ctx->kernels[i].code_rx, ctx->kernels[i].code_size);
  });
  free(ctx->kernels);
  ctx->kernels = NULL;
  ctx->kernel_cap = 0;
  ctx->kernel_len = 0;
  memset(ctx->kernel_bloom, 0, sizeof ctx->kernel_bloom);
}

static AplKernelEntry *cache_lookup(AplCtx *ctx, const uint8_t *key, uint32_t klen,
                                    uint64_t khash) {
  if (!ctx->kernel_cap) return NULL;
  uint32_t bm = kbloom_mask(khash);
  if ((ctx->kernel_bloom[kbloom_word(khash)] & bm) != bm) return NULL;
  uint32_t mask = ctx->kernel_cap - 1;
  uint32_t idx = (uint32_t)khash & mask;
  for (;;) {
    AplKernelEntry *e = &ctx->kernels[idx];
    if (!e->code_rx) return NULL;
    if (e->key_hash == khash && e->key_len == klen &&
        memcmp(e->key_bytes, key, klen) == 0)
      return e;
    idx = (idx + 1) & mask;
  }
}

static void cache_grow(AplCtx *ctx) {
  uint32_t ncap = ctx->kernel_cap ? ctx->kernel_cap * 2 : 64;
  AplKernelEntry *ntab = (AplKernelEntry *)calloc(ncap, sizeof(AplKernelEntry));
  if (!ntab) return;
  uint32_t mask = ncap - 1;
  for (uint32_t i = 0; i < ctx->kernel_cap; ++i) {
    if (!ctx->kernels[i].code_rx) continue;
    uint32_t idx = (uint32_t)ctx->kernels[i].key_hash & mask;
    while (ntab[idx].code_rx) idx = (idx + 1) & mask;
    ntab[idx] = ctx->kernels[i];
  }
  free(ctx->kernels);
  ctx->kernels = ntab;
  ctx->kernel_cap = ncap;
}

static void cache_insert(AplCtx *ctx, const uint8_t *key, uint32_t klen,
                         uint64_t khash, void *rx, size_t rx_sz,
                         AirTierEntry *te, uint8_t kind) {
  if (!ctx->kernel_cap || ctx->kernel_len * 10 >= ctx->kernel_cap * 6)
    cache_grow(ctx);
  if (!ctx->kernel_cap || klen > sizeof(ctx->kernels[0].key_bytes)) return;
  ctx->kernel_bloom[kbloom_word(khash)] |= kbloom_mask(khash);
  uint32_t mask = ctx->kernel_cap - 1;
  uint32_t idx = (uint32_t)khash & mask;
  while (ctx->kernels[idx].code_rx) idx = (idx + 1) & mask;
  AplKernelEntry *e = &ctx->kernels[idx];
  e->key_hash = khash;
  e->key_len = klen;
  memcpy(e->key_bytes, key, klen);
  e->code_rx = rx;
  e->code_size = rx_sz;
  e->tier_entry = te;
  e->calls = 1;
  e->kind = kind;
  ctx->kernel_len++;
}

/* ---- Flat DAG builder with train expansion, CSE, and I64 range proofs ---- */

static bool prim_jit_supported_monad(uint8_t p) {
  return p == APL_P_ADD || p == APL_P_SUB || p == APL_P_MOD ||
         p == APL_P_DIV || p == APL_P_NOT;
}

static bool prim_jit_supported_dyad(uint8_t p) {
  return p == APL_P_ADD || p == APL_P_SUB || p == APL_P_MUL ||
         p == APL_P_DIV || p == APL_P_MIN || p == APL_P_MAX ||
         (p >= APL_P_LT && p <= APL_P_NE) ||
         p == APL_P_AND || p == APL_P_OR;
}

/* Register a concrete runtime array leaf into the flat DAG, checking shape
 * agreement and deduplicating identical (owner, origin, shape, stride) leaves
 * so expressions like `A + A × A` share a single base pointer & load! */
static int dag_add_leaf(AplDag *d, const AplArray *a) {
  if (a->count == 0) return -1;
  /* AIR JIT targets dense numeric BOOL/I64/F64; complex/char/big/box use eval.c. */
  if (a->elem > APL_F64) return -1;
  bool is_scalar = (a->count == 1);
  if (!is_scalar) {
    /* Only 1D strided or contiguous ND arrays flatten cleanly into a single
     * linear loop with constant byte stride `s`. */
    if (!a->contiguous && a->rank > 1) return -1;
    if (!d->has_domain) {
      d->has_domain = true;
      d->rank = a->rank;
      d->count = a->count;
      for (uint8_t k = 0; k < a->rank; ++k) d->extent[k] = a->extent[k];
    } else {
      if (d->rank != a->rank) return -1;
      for (uint8_t k = 0; k < a->rank; ++k)
        if (d->extent[k] != a->extent[k]) return -1;
    }
  }
  /* Deduplicate identical leaf array references for intra-kernel CSE. */
  int lidx = -1;
  for (uint8_t i = 0; i < d->nleaves; ++i) {
    const AplArray *e = &d->leaves[i].arr;
    if (e->owner == a->owner && e->origin == a->origin && e->elem == a->elem &&
        e->rank == a->rank && e->count == a->count &&
        e->contiguous == a->contiguous &&
        (e->rank == 0 || e->stride[0] == a->stride[0])) {
      lidx = (int)i;
      break;
    }
  }
  if (lidx < 0) {
    if (d->nleaves >= DAG_MAX_LEAVES) return -1;
    lidx = d->nleaves++;
    d->leaves[lidx].arr = *a;
    apl_retain(&d->leaves[lidx].arr);
    d->leaves[lidx].is_scalar = is_scalar ? 1 : 0;
    d->leaves[lidx].elem = a->elem;
  }
  /* Reuse existing D_LEAF node if already present (same-domain CSE). */
  for (uint8_t i = 0; i < d->nnodes; ++i)
    if (d->nodes[i].kind == D_LEAF && d->nodes[i].leaf_idx == (uint8_t)lidx)
      return (int)i;
  if (d->nnodes >= DAG_MAX_NODES) return -1;
  int nid = d->nnodes++;
  DagNode *n = &d->nodes[nid];
  memset(n, 0, sizeof *n);
  n->kind = D_LEAF;
  n->elem = a->elem;
  n->leaf_idx = (uint8_t)lidx;
  if (a->elem == APL_BOOL) {
    n->range_ok = 1; n->lo = 0; n->hi = 1;
  } else if (a->elem == APL_I64 && a->owner && a->owner->range_known) {
    n->range_ok = 1; n->lo = a->owner->lo; n->hi = a->owner->hi;
  }
  return nid;
}

/* Interval arithmetic proof for exact I64 operations without overflow. */
static bool prove_i64_dyad_range(uint8_t prim, const DagNode *a, const DagNode *b,
                                 int64_t *lo_out, int64_t *hi_out) {
  if (!a->range_ok || !b->range_ok) return false;
  switch (prim) {
  case APL_P_ADD: return apl_interval_add(a->lo, a->hi, b->lo, b->hi, lo_out, hi_out);
  case APL_P_SUB: return apl_interval_sub(a->lo, a->hi, b->lo, b->hi, lo_out, hi_out);
  case APL_P_MUL: return apl_interval_mul(a->lo, a->hi, b->lo, b->hi, lo_out, hi_out);
  case APL_P_MIN: *lo_out = MIN2(a->lo, b->lo); *hi_out = MIN2(a->hi, b->hi); return true;
  case APL_P_MAX: *lo_out = MAX2(a->lo, b->lo); *hi_out = MAX2(a->hi, b->hi); return true;
  default: return false;
  }
}

static int dag_add_monad(const AplCtx *ctx, AplDag *d, uint8_t prim, int a_id) {
  if (a_id < 0 || !prim_jit_supported_monad(prim)) return -1;
  const DagNode *ca = &d->nodes[a_id];
  if (prim == APL_P_NOT && ca->elem != APL_BOOL) return -1;
  /* Same-domain CSE: reuse identical monadic node if already in the DAG. */
  for (uint8_t i = 0; i < d->nnodes; ++i)
    if (d->nodes[i].kind == D_MONAD && d->nodes[i].prim == prim && d->nodes[i].a == (uint8_t)a_id)
      return (int)i;
  if (d->nnodes >= DAG_MAX_NODES) return -1;
  uint8_t elem = (prim == APL_P_NOT) ? APL_BOOL
               : (prim == APL_P_DIV) ? APL_F64
               : (ca->elem == APL_F64 ? APL_F64 : APL_I64);
  int64_t lo = 0, hi = 0;
  bool rok = false;
  if (elem == APL_BOOL) {
    rok = true; lo = 0; hi = 1;
  } else if (elem == APL_I64) {
    if (prim == APL_P_ADD) { rok = ca->range_ok; lo = ca->lo; hi = ca->hi; }
    else if (prim == APL_P_SUB && ca->range_ok && ca->lo > INT64_MIN) {
      rok = true; lo = -ca->hi; hi = -ca->lo;
    } else if (prim == APL_P_MOD && ca->range_ok && ca->lo > INT64_MIN) {
      int64_t a0 = ca->lo < 0 ? -ca->lo : ca->lo;
      int64_t a1 = ca->hi < 0 ? -ca->hi : ca->hi;
      rok = true; lo = 0; hi = a0 > a1 ? a0 : a1;
    }
    if (!rok && !ctx->fast_math) return -1;
  }
  int nid = d->nnodes++;
  d->nodes[nid] = (DagNode){
      .kind = D_MONAD, .prim = prim, .elem = elem,
      .a = (uint8_t)a_id, .range_ok = rok ? 1 : 0, .lo = lo, .hi = hi};
  return nid;
}

static int dag_add_dyad(const AplCtx *ctx, AplDag *d, uint8_t prim, int a_id, int b_id) {
  if (a_id < 0 || b_id < 0 || !prim_jit_supported_dyad(prim)) return -1;
  const DagNode *ca = &d->nodes[a_id], *cb = &d->nodes[b_id];
  if ((prim == APL_P_AND || prim == APL_P_OR) &&
      (ca->elem != APL_BOOL || cb->elem != APL_BOOL))
    return -1;
  /* Same-domain CSE: reuse identical (prim, a, b) node so `×⍨ (A - B)` computes
   * `d = A - B` once in a register and emits `fmul d, d`! */
  for (uint8_t i = 0; i < d->nnodes; ++i)
    if (d->nodes[i].kind == D_DYAD && d->nodes[i].prim == prim &&
        d->nodes[i].a == (uint8_t)a_id && d->nodes[i].b == (uint8_t)b_id)
      return (int)i;
  if (d->nnodes >= DAG_MAX_NODES) return -1;

  bool is_cmp = (prim >= APL_P_LT && prim <= APL_P_NE);
  bool is_log = (prim == APL_P_AND || prim == APL_P_OR);
  /* Record ⎕CT on the DAG when an F64 comparison is present so ab_emit_dag
   * emits Dyalog relative tolerance inline and the kernel cache key isolates it. */
  if (is_cmp && ctx->ct > 0.0 && (ca->elem == APL_F64 || cb->elem == APL_F64))
    d->ct = ctx->ct;
  uint8_t elem;
  if (is_cmp || is_log) elem = APL_BOOL;
  else if (prim == APL_P_DIV || ca->elem == APL_F64 || cb->elem == APL_F64) elem = APL_F64;
  else elem = APL_I64;

  /* Guarded division: IEEE-754 divpd maps x/0 -> ±Inf and 0/0 -> NaN. Any pure
   * arithmetic consumer propagates non-finite values to `out`, where the
   * post-kernel finiteness check replays on eval_ref for exact Dyalog 0÷0=1 or
   * DOMAIN ERROR. Reject only if a DIV feeds a MIN/MAX/CMP that could mask NaN. */
  if (prim == APL_P_DIV && elem != APL_F64) elem = APL_F64;

  int64_t lo = 0, hi = 0;
  bool rok = false;
  if (elem == APL_BOOL) {
    rok = true; lo = 0; hi = 1;
  } else if (elem == APL_I64) {
    rok = prove_i64_dyad_range(prim, ca, cb, &lo, &hi);
    if (!rok && !ctx->fast_math) return -1;
  }
  int nid = d->nnodes++;
  d->nodes[nid] = (DagNode){
      .kind = D_DYAD, .prim = prim, .elem = elem,
      .a = (uint8_t)a_id, .b = (uint8_t)b_id,
      .range_ok = rok ? 1 : 0, .lo = lo, .hi = hi};
  return nid;
}

static int dag_build_expr(AplCtx *ctx, const AplAst *ast, AplExprId id, AplDag *d);
static int dag_apply_monad(AplCtx *ctx, const AplAst *ast, AplExprId fn_id,
                           int y_dag, AplDag *d);
static int dag_apply_dyad(AplCtx *ctx, const AplAst *ast, AplExprId fn_id,
                          int x_dag, int y_dag, AplDag *d);

static int dag_apply_monad(AplCtx *ctx, const AplAst *ast, AplExprId fn_id,
                           int y_dag, AplDag *d) {
  if (y_dag < 0) return -1;
  const AplNode *fn = &ast->nodes[fn_id];
  if (fn->kind == APL_N_VAR) {
    AplBinding *b = apl_lookup_var(ctx, fn->name, fn->name_hash);
    if (!b || !b->is_func) return -1;
    return dag_apply_monad(ctx, &b->fn_ast, b->fn_root, y_dag, d);
  }
  if (fn->kind == APL_N_PRIM) {
    if (fn->prim == APL_P_RIGHT || fn->prim == APL_P_LEFT) return y_dag;
    return dag_add_monad(ctx, d, fn->prim, y_dag);
  }
  if (fn->kind == APL_N_DERIVED1) {
    if (fn->mod == APL_OP_COMMUTE)
      return dag_apply_dyad(ctx, ast, fn->a, y_dag, y_dag, d);
    if (fn->mod == APL_OP_EACH)
      return dag_apply_monad(ctx, ast, fn->a, y_dag, d);
    return -1;
  }
  if (fn->kind == APL_N_DERIVED2 && fn->mod == APL_OP_BESIDE) {
    if (fn->flags & 1) {
      int a_dag = dag_build_expr(ctx, ast, fn->a, d);
      return dag_apply_dyad(ctx, ast, fn->b, a_dag, y_dag, d);
    }
    if (fn->flags & 2) {
      int b_dag = dag_build_expr(ctx, ast, fn->b, d);
      return dag_apply_dyad(ctx, ast, fn->a, y_dag, b_dag, d);
    }
    int gy = dag_apply_monad(ctx, ast, fn->b, y_dag, d);
    return dag_apply_monad(ctx, ast, fn->a, gy, d);
  }
  if (fn->kind == APL_N_TRAIN2) {
    int gy = dag_apply_monad(ctx, ast, fn->b, y_dag, d);
    return dag_apply_monad(ctx, ast, fn->a, gy, d);
  }
  if (fn->kind == APL_N_TRAIN3) {
    int hy = dag_apply_monad(ctx, ast, fn->c, y_dag, d);
    int fy = (fn->flags & 1) ? dag_build_expr(ctx, ast, fn->a, d)
                             : dag_apply_monad(ctx, ast, fn->a, y_dag, d);
    return dag_apply_dyad(ctx, ast, fn->b, fy, hy, d);
  }
  return -1;
}

static int dag_apply_dyad(AplCtx *ctx, const AplAst *ast, AplExprId fn_id,
                          int x_dag, int y_dag, AplDag *d) {
  if (x_dag < 0 || y_dag < 0) return -1;
  const AplNode *fn = &ast->nodes[fn_id];
  if (fn->kind == APL_N_VAR) {
    AplBinding *b = apl_lookup_var(ctx, fn->name, fn->name_hash);
    if (!b || !b->is_func) return -1;
    return dag_apply_dyad(ctx, &b->fn_ast, b->fn_root, x_dag, y_dag, d);
  }
  if (fn->kind == APL_N_PRIM) {
    if (fn->prim == APL_P_RIGHT) return y_dag;
    if (fn->prim == APL_P_LEFT)  return x_dag;
    /* Algebraic strength reduction: `X ⋆ 2` -> `X × X` so squared norms
     * (`+/ X ⋆ 2`) fuse into 2-wide V128 mulpd instead of scalar pow(). */
    if (fn->prim == APL_P_POW && d->nodes[y_dag].kind == D_LEAF) {
      const DagLeaf *yl = &d->leaves[d->nodes[y_dag].leaf_idx];
      if (yl->is_scalar && apl_read_f64_at(&yl->arr, yl->arr.origin) == 2.0)
        return dag_add_dyad(ctx, d, APL_P_MUL, x_dag, x_dag);
    }
    return dag_add_dyad(ctx, d, fn->prim, x_dag, y_dag);
  }
  if (fn->kind == APL_N_DERIVED1) {
    if (fn->mod == APL_OP_COMMUTE)
      return dag_apply_dyad(ctx, ast, fn->a, y_dag, x_dag, d);
    if (fn->mod == APL_OP_EACH)
      return dag_apply_dyad(ctx, ast, fn->a, x_dag, y_dag, d);
    return -1;
  }
  if (fn->kind == APL_N_DERIVED2 && fn->mod == APL_OP_BESIDE && !fn->flags) {
    int gy = dag_apply_monad(ctx, ast, fn->b, y_dag, d);
    return dag_apply_dyad(ctx, ast, fn->a, x_dag, gy, d);
  }
  if (fn->kind == APL_N_TRAIN2) {
    int xgy = dag_apply_dyad(ctx, ast, fn->b, x_dag, y_dag, d);
    return dag_apply_monad(ctx, ast, fn->a, xgy, d);
  }
  if (fn->kind == APL_N_TRAIN3) {
    int xhy = dag_apply_dyad(ctx, ast, fn->c, x_dag, y_dag, d);
    int xfy = (fn->flags & 1) ? dag_build_expr(ctx, ast, fn->a, d)
                              : dag_apply_dyad(ctx, ast, fn->a, x_dag, y_dag, d);
    return dag_apply_dyad(ctx, ast, fn->b, xfy, xhy, d);
  }
  return -1;
}

static int dag_build_expr(AplCtx *ctx, const AplAst *ast, AplExprId id, AplDag *d) {
  if (!id || id >= ast->len) return -1;
  const AplNode *n = &ast->nodes[id];
  if (n->kind == APL_N_LITERAL) return dag_add_leaf(d, &n->lit);
  if (n->kind == APL_N_DFN_ARG) {
    if (ctx->dfn_depth == 0) return -1;
    const AplDfnFrame *fr = &ctx->dfn_stack[ctx->dfn_depth - 1];
    if (n->flags == 0) return dag_add_leaf(d, &fr->omega);
    if (n->flags == 1 && fr->has_alpha) return dag_add_leaf(d, &fr->alpha);
    return -1;
  }
  if (n->kind == APL_N_VAR) {
    if (ctx->dfn_depth > 0) {
      const AplDfnFrame *fr = &ctx->dfn_stack[ctx->dfn_depth - 1];
      for (uint8_t i = 0; i < fr->nlocals; ++i) {
        if (fr->locals[i].hash == n->name_hash &&
            strcmp(fr->locals[i].name, n->name) == 0)
          return dag_add_leaf(d, &fr->locals[i].val);
      }
    }
    AplBinding *b = apl_lookup_var(ctx, n->name, n->name_hash);
    if (!b || b->is_func) return -1;
    return dag_add_leaf(d, &b->val);
  }
  if (n->kind == APL_N_MONAD) {
    /* Allow zero-copy `⌽X` (reverse 1D view) directly as a fused leaf! */
    const AplNode *fn = &ast->nodes[n->a];
    if (fn->kind == APL_N_PRIM && fn->prim == APL_P_REVERSE) {
      AplArray sub;
      if (apl_eval_ref(ctx, ast, n->b, &sub) == APL_OK) {
        AplArray rev;
        if (apl_op_reverse(ctx, &sub, -1, &rev) == APL_OK) {
          int res = dag_add_leaf(d, &rev);
          apl_release(&rev);
          apl_release(&sub);
          return res;
        }
        apl_release(&sub);
      }
      return -1;
    }
    int y = dag_build_expr(ctx, ast, n->b, d);
    return dag_apply_monad(ctx, ast, n->a, y, d);
  }
  if (n->kind == APL_N_DYAD) {
    int y = dag_build_expr(ctx, ast, n->c, d);
    int x = dag_build_expr(ctx, ast, n->a, d);
    return dag_apply_dyad(ctx, ast, n->b, x, y, d);
  }
  return -1;
}

/* ---- Direct AirFunction DAG & Scalar/SIMD Emitters (via air_dsl.h) ---- */

static AirCc prim_to_air_cc(uint8_t prim) {
  static const AirCc map[] = {
      [APL_P_LT] = AIR_CC_SLT, [APL_P_LE] = AIR_CC_SLE, [APL_P_EQ] = AIR_CC_EQ,
      [APL_P_GE] = AIR_CC_SGE, [APL_P_GT] = AIR_CC_SGT, [APL_P_NE] = AIR_CC_NE,
  };
  return (prim >= APL_P_LT && prim <= APL_P_NE) ? map[prim] : AIR_CC_EQ;
}

/* Emit the entire fused DAG inside the current loop body at index `idx_val`.
 * Leaf pointers/strides are read from entry-hoisted AirVars (never raw ARG). */
static unsigned ab_emit_dag(AirBuilder *ab, const AplDag *d, unsigned idx_val,
                            const unsigned *ptr_vars, const unsigned *stride_vars,
                            unsigned *nv) {
  DO(d->nnodes, {
    const DagNode *n = &d->nodes[i];
    if (n->kind == D_LEAF) {
      uint8_t l = n->leaf_idx;
      unsigned base = VG(ptr_vars[l]);
      unsigned addr = d->leaves[l].is_scalar ? base
                    : ADD(base, MUL(idx_val, VG(stride_vars[l])));
      nv[i] = LD_E(n->elem, addr);
    } else if (n->kind == D_MONAD) {
      unsigned va = nv[n->a];
      if (n->prim == APL_P_NOT) {
        nv[i] = BXOR(va, I(1));
      } else if (n->elem == APL_F64) {
        unsigned fa = TO_F64(va, d->nodes[n->a].elem);
        nv[i] = n->prim == APL_P_ADD ? fa
              : n->prim == APL_P_SUB ? FNEG(fa)
              : n->prim == APL_P_MOD ? FABS(fa)
                                     : FDIV(F(1.0), fa);
      } else if (n->prim == APL_P_MOD) {
        nv[i] = SELI(SLT(va, I(0)), INEG(va), va);
      } else {
        nv[i] = n->prim == APL_P_SUB ? INEG(va) : va;
      }
    } else {
      const DagNode *ca = &d->nodes[n->a], *cb = &d->nodes[n->b];
      unsigned va = nv[n->a], vb = nv[n->b];
      if (n->prim >= APL_P_LT && n->prim <= APL_P_NE) {
        AirCc cc = prim_to_air_cc(n->prim);
        if (ca->elem == APL_F64 || cb->elem == APL_F64) {
          unsigned fa = TO_F64(va, ca->elem), fb = TO_F64(vb, cb->elem);
          if (d->ct > 0.0) {
            /* Inline Dyalog ⎕CT tolerance: |a - b| <= ct * max(|a|, |b|). */
            unsigned aa = FABS(fa), bb = FABS(fb);
            unsigned eq = FLE(FABS(FSUB(fa, fb)), FMUL(F(d->ct), SELF(FGT(aa, bb), aa, bb)));
            nv[i] = n->prim == APL_P_EQ ? eq
                  : n->prim == APL_P_NE ? BXOR(eq, I(1))
                  : (n->prim == APL_P_LT || n->prim == APL_P_GT)
                      ? BAND(FC(cc, fa, fb), BXOR(eq, I(1)))
                      : BOR(FC(cc, fa, fb), eq);
          } else {
            nv[i] = FC(cc, fa, fb);
          }
        } else {
          nv[i] = IC(cc, va, vb);
        }
      } else if (n->prim == APL_P_AND) {
        nv[i] = BAND(va, vb);
      } else if (n->prim == APL_P_OR) {
        nv[i] = BOR(va, vb);
      } else if (n->elem == APL_F64) {
        unsigned fa = TO_F64(va, ca->elem), fb = TO_F64(vb, cb->elem);
        nv[i] = n->prim == APL_P_ADD ? FADD(fa, fb)
              : n->prim == APL_P_SUB ? FSUB(fa, fb)
              : n->prim == APL_P_MUL ? FMUL(fa, fb)
              : n->prim == APL_P_DIV ? FDIV(fa, fb)
              : SELF(FC(n->prim == APL_P_MIN ? AIR_CC_SLT : AIR_CC_SGT, fa, fb), fa, fb);
      } else {
        nv[i] = n->prim == APL_P_ADD ? ADD(va, vb)
              : n->prim == APL_P_SUB ? SUB(va, vb)
              : n->prim == APL_P_MUL ? MUL(va, vb)
              : SELI(IC(n->prim == APL_P_MIN ? AIR_CC_SLT : AIR_CC_SGT, va, vb), va, vb);
      }
    }
  });
  return nv[d->nnodes - 1];
}

/* Emit block-0 parameter hoisting: dst, n, and each leaf's (ptr, stride). */
static void ab_hoist_dag_params(AirBuilder *ab, const AplDag *d,
                                unsigned *dst_v, unsigned *n_v,
                                unsigned *ptr_v, unsigned *str_v) {
  unsigned a_dst = ARG(0), a_ptrs = ARG(1), a_str = ARG(2), a_n = ARG(3);
  *dst_v = VI64(); VS(*dst_v, a_dst);
  *n_v   = VI64(); VS(*n_v,   a_n);
  DO(d->nleaves, {
    ptr_v[i] = VI64(); VS(ptr_v[i], LD_TAB(a_ptrs, i));
    if (!d->leaves[i].is_scalar) {
      str_v[i] = VI64(); VS(str_v[i], LD_TAB(a_str, i));
    }
  });
}

typedef int64_t (*AplKernelFn)(void *dst, const void *const *ptrs,
                               const int64_t *strides, uint64_t n,
                               uint64_t m, uint64_t k);

static AplKernelFn compile_and_cache_ex(AplCtx *ctx, AirBuilder *ab,
                                        const uint8_t *key, uint32_t klen,
                                        uint64_t khash, uint8_t kkind,
                                        uint64_t work_elems) {
  double t0 = now_ms();
  AirTarget tgt = host_air_target();
  AirCompileError err = {0};

  /* Tap directly into AIR's optimizing multi-tier JIT (Tier 1 -> Tier 2 -> Tier 3):
   * skips unoptimized baseline T0 completely by promoting immediately to T1
   * (SSA + fast Apter-64 scheduling), auto-promoting on countdown to T2 (live
   * PGO + e-graph scheduling) and T3 (aggressive unroll + LICM + remat). Large
   * workloads promote straight to T2 (>= 4096) or T3 (>= 32768) on first run! */
  if (ctx->use_tiered_jit && air_tier_supported(tgt)) {
    AirTierHost host;
    air_tier_host_init(&host);
    air_tier_host_set_ctx(&host, ctx);
    air_tier_host_set_alloc_code(&host, apl_tier_alloc_code);
    air_tier_host_set_free_code(&host, apl_tier_free_code);
    air_tier_host_set_flush_code(&host, apl_tier_flush_code);
    air_tier_host_set_on_promote(&host, apl_tier_on_promote);

    AirTierConfig cfg;
    air_tier_config_init(&cfg);
    air_tier_config_set_t0_threshold(&cfg, 1);
    air_tier_config_set_t1_threshold(&cfg, 4);
    air_tier_config_set_t2_threshold(&cfg, 12);
    air_tier_config_set_enable_t3(&cfg, 1);
    air_tier_config_set_direct_patch(&cfg, 1);
    /* On out-of-order x86-64, AIR_SCHED_MODE_FAST beats EGRAPH on both JIT
     * compile latency and steady-state kernel throughput (matching Aiwnios's
     * cross-arch tier policy); keep EGRAPH only on non-x86 targets at T3. */
    int is_x64 = (tgt == AIR_TARGET_X64_SYSV || tgt == AIR_TARGET_X64_WIN64);
    air_tier_config_set_t1_sched_mode(&cfg, (int)AIR_SCHED_MODE_FAST);
    air_tier_config_set_t2_sched_mode(&cfg, (int)AIR_SCHED_MODE_FAST);
    air_tier_config_set_t3_sched_mode(&cfg, is_x64 ? (int)AIR_SCHED_MODE_FAST
                                                   : (int)AIR_SCHED_MODE_EGRAPH);
    /* Disable VPlan inside pre-vectorized APL kernels (which already emit
     * direct register-SSA AIR_V128 loops) to keep T1/T2/T3 compile ultra-fast. */
    air_tier_config_set_vectorize_loops(&cfg, -1);

    AirTierEntry *te = air_tier_compile_ex(tgt, &ab->f, NULL, 0,
                                           &cfg, sizeof cfg, &host, sizeof host,
                                           &err);
    if (te) {
      ctx->stats.t0_compiles++;
      if (work_elems >= 32768u)     (void)air_tier_promote(te, 3);
      else if (work_elems >= 4096u) (void)air_tier_promote(te, 2);
      else                          (void)air_tier_promote(te, 1);
      void *entry = air_tier_entry_code(te);
      ctx->stats.compile_ms += now_ms() - t0;
      ctx->stats.jit_compiles++;
      cache_insert(ctx, key, klen, khash, entry, 0, te, kkind);
      return (AplKernelFn)(uintptr_t)entry;
    }
  }

  AirMachineCode mc = {0};
  int ok = air_compile_detailed(tgt, &ab->f, &mc, NULL, &err);
  ctx->stats.compile_ms += now_ms() - t0;
  if (!ok || !mc.bytes || !mc.size) {
    free(mc.bytes);
    return NULL;
  }
  size_t rx_sz = 0;
  void *rx = publish_rx_code(mc.bytes, mc.size, &rx_sz);
  free(mc.bytes);
  if (!rx) return NULL;
  ctx->stats.jit_compiles++;
  cache_insert(ctx, key, klen, khash, rx, rx_sz, NULL, kkind);
  return (AplKernelFn)(uintptr_t)rx;
}

static inline AplKernelFn cache_hit_fn(AplCtx *ctx, AplKernelEntry *ce,
                                       uint64_t work_elems) {
  ce->calls++;
  ctx->stats.jit_cache_hits++;
  if (ce->tier_entry) {
    uint8_t cur = air_tier_entry_level(ce->tier_entry);
    if (work_elems >= 32768u && cur < 3)     (void)air_tier_promote(ce->tier_entry, 3);
    else if (work_elems >= 4096u && cur < 2) (void)air_tier_promote(ce->tier_entry, 2);
    ce->code_rx = air_tier_entry_code(ce->tier_entry);
  }
  return (AplKernelFn)(uintptr_t)ce->code_rx;
}

static uint32_t build_dag_key(uint8_t *buf, size_t cap, uint8_t kkind,
                              uint8_t extra_op, uint8_t out_elem, bool fast,
                              const AplDag *d, int root_a, int root_b) {
  uint32_t pos = 0;
  if (cap < 16) return 0;
  buf[pos++] = kkind;
  buf[pos++] = extra_op;
  buf[pos++] = out_elem;
  buf[pos++] = (uint8_t)((fast ? 1u : 0u) | (d->ct > 0.0 ? 2u : 0u));
  buf[pos++] = d->nnodes;
  buf[pos++] = d->nleaves;
  buf[pos++] = (uint8_t)(root_a >= 0 ? root_a : 255);
  buf[pos++] = (uint8_t)(root_b >= 0 ? root_b : 255);
  if (d->ct > 0.0 && pos + 8 <= cap) {
    memcpy(buf + pos, &d->ct, 8);
    pos += 8;
  }
  for (uint8_t l = 0; l < d->nleaves && pos + 2 < cap; ++l)
    buf[pos++] = (uint8_t)((d->leaves[l].elem & 7u) | (d->leaves[l].is_scalar << 3));
  for (uint8_t i = 0; i < d->nnodes && pos + 5 < cap; ++i) {
    const DagNode *n = &d->nodes[i];
    buf[pos++] = (uint8_t)((n->kind & 3u) | ((n->elem & 3u) << 2));
    buf[pos++] = n->prim;
    buf[pos++] = n->kind == D_LEAF ? n->leaf_idx : n->a;
    buf[pos++] = n->b;
  }
  return pos;
}

static void prepare_leaf_args(const AplDag *d, const void **ptrs, int64_t *strides) {
  for (uint8_t l = 0; l < d->nleaves; ++l) {
    const AplArray *a = &d->leaves[l].arr;
    ptrs[l] = a->owner->data + a->origin;
    strides[l] = d->leaves[l].is_scalar ? 0
               : (a->contiguous ? (int64_t)apl_elem_size(a->elem) : a->stride[0]);
  }
}

static bool verify_f64_array_finite(const AplArray *a) {
  if (a->elem != APL_F64 || !a->owner) return true;
  const double *p = (const double *)(a->owner->data + a->origin);
  for (uint64_t i = 0; i < a->count; ++i)
    if (!isfinite(p[i])) return false;
  return true;
}

/* ---- Direct 2x64-bit AIR_V128 register-SSA SIMD emission (x86-64 SSE2) ---- */

static int prim_to_v128_dyad_op(uint8_t prim, uint8_t elem) {
  if (elem == APL_F64) {
    switch (prim) {
    case APL_P_ADD: return AIR_LANE_FADD;
    case APL_P_SUB: return AIR_LANE_FSUB;
    case APL_P_MUL: return AIR_LANE_FMUL;
    case APL_P_DIV: return AIR_LANE_FDIV;
    case APL_P_MIN: return AIR_LANE_FMIN;
    case APL_P_MAX: return AIR_LANE_FMAX;
    default: return -1;
    }
  }
  if (elem == APL_I64) {
    if (prim == APL_P_ADD) return AIR_LANE_ADD;
    if (prim == APL_P_SUB) return AIR_LANE_SUB;
  }
  return -1;
}

/* Check whether the entire DAG can execute 2-wide in 128-bit XMM registers
 * with zero per-iteration scalar loads or type conversions. Pointwise 2xF64
 * SSE2 arithmetic is IEEE-754 bit-exact even in strict mode. */
static bool dag_can_v128(const AplDag *d, int root_id) {
  if (host_air_target() != AIR_TARGET_X64_SYSV) return false;
  if (d->nnodes == 0 || d->nnodes > 16 || d->count < 2) return false;
  uint8_t elem = d->nodes[root_id].elem;
  if (elem != APL_F64 && elem != APL_I64) return false;
  for (uint8_t l = 0; l < d->nleaves; ++l) {
    if (d->leaves[l].is_scalar) continue;
    const AplArray *a = &d->leaves[l].arr;
    if (!a->contiguous || a->elem != elem) return false;
  }
  for (uint8_t i = 0; i < d->nnodes; ++i) {
    const DagNode *n = &d->nodes[i];
    if (n->kind == D_LEAF) continue;
    if (n->elem != elem) return false;
    if (n->kind == D_MONAD) {
      if (elem == APL_F64) {
        if (n->prim != APL_P_ADD && n->prim != APL_P_SUB &&
            n->prim != APL_P_MOD && n->prim != APL_P_DIV)
          return false;
      } else {
        if (n->prim != APL_P_ADD && n->prim != APL_P_SUB) return false;
      }
    } else if (n->kind == D_DYAD) {
      if (prim_to_v128_dyad_op(n->prim, elem) < 0) return false;
    }
  }
  return true;
}

/* Hoist and splat all scalar leaves once in block 0 so the hot SIMD loop
 * keeps broadcast constants permanently in XMM registers. */
static void ab_hoist_v128_scalars(AirBuilder *ab, const AplDag *d,
                                  uint8_t target_elem, const unsigned *ptr_v,
                                  unsigned *splat_v) {
  DO(d->nleaves, {
    splat_v[i] = 0;
    if (!d->leaves[i].is_scalar) continue;
    uint8_t le = d->leaves[i].elem;
    unsigned sv = LD_E(le, VG(ptr_v[i]));
    if (target_elem == APL_F64) sv = TO_F64(sv, le);
    splat_v[i] = VV128();
    VS(splat_v[i], VSPLAT(8, sv));
  });
}

static unsigned ab_emit_dag_v128(AirBuilder *ab, const AplDag *d,
                                 uint8_t te, unsigned boff,
                                 const unsigned *ptr_v, const unsigned *splat_v,
                                 unsigned *nv) {
  DO(d->nnodes, {
    const DagNode *n = &d->nodes[i];
    if (n->kind == D_LEAF) {
      uint8_t l = n->leaf_idx;
      nv[i] = d->leaves[l].is_scalar ? VG(splat_v[l]) : VLD(ADD(VG(ptr_v[l]), boff));
    } else if (n->kind == D_MONAD) {
      unsigned va = nv[n->a];
      if (n->prim == APL_P_ADD)              nv[i] = va;
      else if (te == APL_F64 && n->prim == APL_P_SUB) nv[i] = VLANE(AIR_LANE_XOR,  8, va, VSPLAT(8, U(UINT64_C(0x8000000000000000))));
      else if (te == APL_F64 && n->prim == APL_P_MOD) nv[i] = VLANE(AIR_LANE_AND,  8, va, VSPLAT(8, U(UINT64_C(0x7FFFFFFFFFFFFFFF))));
      else if (te == APL_F64 && n->prim == APL_P_DIV) nv[i] = VLANE(AIR_LANE_FDIV, 8, VSPLAT(8, F(1.0)), va);
      else                                   nv[i] = VLANE(AIR_LANE_SUB,  8, VSPLAT(8, I(0)), va);
    } else {
      nv[i] = VLANE(prim_to_v128_dyad_op(n->prim, te), 8, nv[n->a], nv[n->b]);
    }
  });
  return nv[d->nnodes - 1];
}

/* Verify that any division node in `d` cannot have its NaN/Inf masked by a
 * downstream min/max/comparison/logic op before verify_f64_array_finite runs. */
static bool dag_div_is_finite_guarded(const AplCtx *ctx, const AplDag *d) {
  if (ctx->fast_math) return true;
  bool has_div[DAG_MAX_NODES];
  for (uint8_t i = 0; i < d->nnodes; ++i) {
    const DagNode *n = &d->nodes[i];
    bool hd = false;
    if (n->kind == D_MONAD)
      hd = (n->prim == APL_P_DIV) || has_div[n->a];
    else if (n->kind == D_DYAD)
      hd = (n->prim == APL_P_DIV) || has_div[n->a] || has_div[n->b];
    if (hd && (n->prim == APL_P_MIN || n->prim == APL_P_MAX ||
               (n->prim >= APL_P_LT && n->prim <= APL_P_NE) ||
               n->prim == APL_P_AND || n->prim == APL_P_OR || n->prim == APL_P_NOT))
      return false;
    has_div[i] = hd;
  }
  return true;
}

/* ---- Kernel 1: Fused Pointwise Map (`A + B × C`, `(⊢ - 1) × (⊢ + 1)`, ...) ---- */

static AplStatus run_jit_map(AplCtx *ctx, const AplDag *d, int root_id,
                             AplArray *out, bool *handled) {
  if (!d->has_domain || d->count == 0) return APL_OK;
  if (!ctx->force_jit && d->count < ctx->jit_min_elems) return APL_OK;
  if (!dag_div_is_finite_guarded(ctx, d)) return APL_OK;
  uint8_t out_elem = d->nodes[root_id].elem;
  bool use_v128 = dag_can_v128(d, root_id);
  uint8_t key[96];
  uint32_t klen = build_dag_key(key, sizeof key, KERN_MAP, use_v128 ? 1 : 0,
                                out_elem, ctx->fast_math, d, root_id, -1);
  if (!klen) return APL_OK;
  uint64_t kh = fnv64(key, klen);
  AplKernelFn fn = NULL;
  AplKernelEntry *ce = cache_lookup(ctx, key, klen, kh);
  if (ce) {
    fn = cache_hit_fn(ctx, ce, d->count);
  } else {
    AB_BEGIN(4);
    BLK(ent);
    unsigned dst_v, n_v, ptr_v[DAG_MAX_LEAVES], str_v[DAG_MAX_LEAVES];
    ab_hoist_dag_params(ab, d, &dst_v, &n_v, ptr_v, str_v);
    unsigned i_v = VI64(); VS(i_v, I(0));

    if (use_v128) {
      unsigned spl_v[DAG_MAX_LEAVES];
      ab_hoist_v128_scalars(ab, d, out_elem, ptr_v, spl_v);
      unsigned nvec_v = VI64(); VS(nvec_v, BAND(VG(n_v), I(-2)));
      END_NEXT(ent);

      BLK(vhead); END_JNZ(vhead, ULT(VG(i_v), VG(nvec_v)));
      BLK(thead); END_JNZ(thead, ULT(VG(i_v), VG(n_v)));
      BLK(exit);  END_RET(exit, I(0));

      BLK(vbody);
      unsigned iv = VG(i_v), boff = SHL(iv, I(3)), vn[DAG_MAX_NODES];
      (void)ab_emit_dag_v128(ab, d, out_elem, boff, ptr_v, spl_v, vn);
      VST(ADD(VG(dst_v), boff), vn[root_id]);
      VS(i_v, ADD(iv, I(2)));
      END_JMP(vbody, vhead);

      BLK(tbody);
      unsigned it = VG(i_v), sn[DAG_MAX_NODES];
      (void)ab_emit_dag(ab, d, it, ptr_v, str_v, sn);
      ST_E(out_elem, IDX8(VG(dst_v), it), sn[root_id]);
      VS(i_v, ADD(it, I(1)));
      END_JMP(tbody, thead);

      PATCH(vhead, vbody);
      PATCH(thead, tbody);
    } else {
      END_NEXT(ent);
      BLK(head); END_JNZ(head, ULT(VG(i_v), VG(n_v)));
      BLK(exit); END_RET(exit, I(0));

      BLK(body);
      unsigned ib = VG(i_v), nv[DAG_MAX_NODES];
      (void)ab_emit_dag(ab, d, ib, ptr_v, str_v, nv);
      ST_E(out_elem, ADD(VG(dst_v), SCALE(ib, apl_elem_size(out_elem))), nv[root_id]);
      VS(i_v, ADD(ib, I(1)));
      END_JMP(body, head);
      PATCH(head, body);
    }

    fn = compile_and_cache_ex(ctx, ab, key, klen, kh, KERN_MAP, d->count);
    AB_END();
    if (!fn) return APL_OK;
  }

  AplStatus st = apl_alloc(ctx, out_elem, d->rank, d->extent, out);
  if (st != APL_OK) { *handled = true; return st; }
  const void *ptrs[DAG_MAX_LEAVES];
  int64_t strides[DAG_MAX_LEAVES];
  prepare_leaf_args(d, ptrs, strides);
  (void)fn(out->owner->data, ptrs, strides, d->count, 0, 0);
  if (!ctx->fast_math && !verify_f64_array_finite(out)) {
    apl_release(out);
    return APL_OK; /* replay on ref evaluator for exact DOMAIN ERROR */
  }
  if (d->nodes[root_id].range_ok && out->owner && out_elem != APL_F64) {
    out->owner->range_known = 1;
    out->owner->lo = d->nodes[root_id].lo;
    out->owner->hi = d->nodes[root_id].hi;
  }
  ctx->stats.jit_runs++;
  if (use_v128) ctx->stats.simd_runs++;
  ctx->stats.fused_ops += d->nnodes;
  *handled = true;
  return APL_OK;
}

/* ---- Kernel 2: Fused Map-Reduce (`+/ A×B`, `A (+/ (×⍨ -)) B`, `+/ A>B`) ---- */

static bool prove_reduce_i64_safe(uint8_t rprim, const DagNode *n, uint64_t count) {
  if (!n->range_ok) return false;
  if (rprim == APL_P_MIN || rprim == APL_P_MAX) return true;
  if (rprim == APL_P_ADD || rprim == APL_P_SUB) {
    int64_t a0 = n->lo == INT64_MIN ? INT64_MAX : (n->lo < 0 ? -n->lo : n->lo);
    int64_t a1 = n->hi < 0 ? -n->hi : n->hi;
    int64_t m = a0 > a1 ? a0 : a1;
    return m == 0 || count <= (uint64_t)(INT64_MAX / m);
  }
  return false;
}

static unsigned ab_emit_reduce_step(AirBuilder *ab, uint8_t rprim, uint8_t out_elem,
                                    unsigned lhs, unsigned rhs) {
  if (out_elem == APL_F64) {
    return rprim == APL_P_ADD ? FADD(lhs, rhs)
         : rprim == APL_P_SUB ? FSUB(lhs, rhs)
         : rprim == APL_P_MUL ? FMUL(lhs, rhs)
         : SELF(FC(rprim == APL_P_MIN ? AIR_CC_SLT : AIR_CC_SGT, lhs, rhs), lhs, rhs);
  }
  return rprim == APL_P_ADD ? ADD(lhs, rhs)
       : rprim == APL_P_SUB ? SUB(lhs, rhs)
       : rprim == APL_P_MUL ? MUL(lhs, rhs)
       : SELI(IC(rprim == APL_P_MIN ? AIR_CC_SLT : AIR_CC_SGT, lhs, rhs), lhs, rhs);
}

static AplStatus run_jit_reduce(AplCtx *ctx, uint8_t rprim, const AplDag *d,
                                int root_id, AplArray *out, bool *handled) {
  if (!d->has_domain || d->rank != 1 || d->count < 2) return APL_OK;
  if (!ctx->force_jit && d->count < ctx->jit_min_elems) return APL_OK;
  if (rprim != APL_P_ADD && rprim != APL_P_SUB && rprim != APL_P_MUL &&
      rprim != APL_P_MIN && rprim != APL_P_MAX)
    return APL_OK;

  const DagNode *rn = &d->nodes[root_id];
  uint8_t out_elem = (rn->elem == APL_F64) ? APL_F64 : APL_I64;
  if (out_elem == APL_I64 && !ctx->fast_math &&
      !prove_reduce_i64_safe(rprim, rn, d->count))
    return APL_OK;
  if (!dag_div_is_finite_guarded(ctx, d)) return APL_OK;
  if (!ctx->fast_math && (rprim == APL_P_MIN || rprim == APL_P_MAX)) {
    /* minpd/maxpd could mask a NaN from an inner DIV; guard against it. */
    for (uint8_t i = 0; i < d->nnodes; ++i)
      if (d->nodes[i].prim == APL_P_DIV) return APL_OK;
  }

  /* Default (Dyalog-fast): associative forward V128 SIMD for +, *, min, max;
   * `-/` always keeps exact Dyalog right-fold, and `--strict-fp` restores
   * exact scalar right-to-left FP rounding for all reductions. */
  bool forward = (!ctx->strict_fp_fold || out_elem == APL_I64) && rprim != APL_P_SUB;
  int rlop = prim_to_v128_dyad_op(rprim, out_elem);
  bool use_v128 = forward && rlop >= 0 && d->count >= 4 && dag_can_v128(d, root_id);
  uint8_t key[96];
  uint32_t klen = build_dag_key(key, sizeof key, KERN_REDUCE,
                                (uint8_t)(rprim | (forward ? 64 : 0) | (use_v128 ? 128 : 0)),
                                out_elem, ctx->fast_math, d, root_id, -1);
  if (!klen) return APL_OK;
  uint64_t kh = fnv64(key, klen);
  AplKernelFn fn = NULL;
  AplKernelEntry *ce = cache_lookup(ctx, key, klen, kh);
  if (ce) {
    fn = cache_hit_fn(ctx, ce, d->count);
  } else {
    AB_BEGIN(4);
    AirType aty = (out_elem == APL_F64) ? AIR_F64 : AIR_I64;
    if (use_v128) {
      ab->f.frame_size = 16; /* 16-byte private frame cell for 2-lane horizontal merge */
      BLK(ent);
      unsigned dst_v, n_v, ptr_v[DAG_MAX_LEAVES], str_v[DAG_MAX_LEAVES], spl_v[DAG_MAX_LEAVES];
      ab_hoist_dag_params(ab, d, &dst_v, &n_v, ptr_v, str_v);
      ab_hoist_v128_scalars(ab, d, out_elem, ptr_v, spl_v);
      unsigned i_v = VI64(), nvec_v = VI64(), vacc_v = VV128(), acc_v = VAR(aty);
      unsigned vn0[DAG_MAX_NODES];
      VS(nvec_v, BAND(VG(n_v), I(-2)));
      (void)ab_emit_dag_v128(ab, d, out_elem, I(0), ptr_v, spl_v, vn0);
      VS(vacc_v, vn0[root_id]);
      VS(i_v, I(2));
      END_NEXT(ent);

      BLK(vhead);  END_JNZ(vhead, ULT(VG(i_v), VG(nvec_v)));

      BLK(hmerge);
      unsigned fa = FRAME(-16);
      VST(fa, VG(vacc_v));
      VS(acc_v, ab_emit_reduce_step(ab, rprim, out_elem,
                                    LD_E(out_elem, fa), LD_E(out_elem, ADD(fa, I(8)))));
      END_NEXT(hmerge);

      BLK(thead);  END_JNZ(thead, ULT(VG(i_v), VG(n_v)));
      BLK(exit);   ST_E(out_elem, VG(dst_v), VG(acc_v)); END_RET(exit, I(0));

      BLK(vbody);
      unsigned iv = VG(i_v), vn[DAG_MAX_NODES];
      (void)ab_emit_dag_v128(ab, d, out_elem, SHL(iv, I(3)), ptr_v, spl_v, vn);
      VS(vacc_v, VLANE(rlop, 8, VG(vacc_v), vn[root_id]));
      VS(i_v, ADD(iv, I(2)));
      END_JMP(vbody, vhead);

      BLK(tbody);
      unsigned it = VG(i_v), sn[DAG_MAX_NODES];
      (void)ab_emit_dag(ab, d, it, ptr_v, str_v, sn);
      VS(acc_v, ab_emit_reduce_step(ab, rprim, out_elem, VG(acc_v), sn[root_id]));
      VS(i_v, ADD(it, I(1)));
      END_JMP(tbody, thead);

      PATCH(vhead, vbody);
      PATCH(thead, tbody);
    } else {
      BLK(ent);
      unsigned dst_v, n_v, ptr_v[DAG_MAX_LEAVES], str_v[DAG_MAX_LEAVES];
      ab_hoist_dag_params(ab, d, &dst_v, &n_v, ptr_v, str_v);
      unsigned i_v = VI64(), acc_v = VAR(aty);
      /* Seed accumulator from boundary element (0 forward, n-1 right-fold). */
      unsigned nv0 = VG(n_v), init_i = forward ? I(0) : SUB(nv0, I(1)), n0[DAG_MAX_NODES];
      (void)ab_emit_dag(ab, d, init_i, ptr_v, str_v, n0);
      unsigned v0 = (out_elem == APL_F64) ? TO_F64(n0[root_id], rn->elem) : n0[root_id];
      VS(acc_v, v0);
      VS(i_v, forward ? I(1) : init_i);
      END_NEXT(ent);

      BLK(head);
      unsigned iv = VG(i_v);
      END_JNZ(head, forward ? ULT(iv, VG(n_v)) : SGT(iv, I(0)));

      BLK(exit); ST_E(out_elem, VG(dst_v), VG(acc_v)); END_RET(exit, I(0));

      BLK(body);
      unsigned ib = VG(i_v), idx = forward ? ib : SUB(ib, I(1)), nv[DAG_MAX_NODES];
      (void)ab_emit_dag(ab, d, idx, ptr_v, str_v, nv);
      unsigned ev = (out_elem == APL_F64) ? TO_F64(nv[root_id], rn->elem) : nv[root_id];
      unsigned cur = VG(acc_v);
      VS(acc_v, ab_emit_reduce_step(ab, rprim, out_elem, forward ? cur : ev, forward ? ev : cur));
      VS(i_v, forward ? ADD(ib, I(1)) : idx);
      END_JMP(body, head);
      PATCH(head, body);
    }

    fn = compile_and_cache_ex(ctx, ab, key, klen, kh, KERN_REDUCE, d->count);
    AB_END();
    if (!fn) return APL_OK;
  }

  AplStatus st = apl_alloc(ctx, out_elem, 0, NULL, out);
  if (st != APL_OK) { *handled = true; return st; }
  const void *ptrs[DAG_MAX_LEAVES];
  int64_t strides[DAG_MAX_LEAVES];
  prepare_leaf_args(d, ptrs, strides);
  (void)fn(out->owner->data, ptrs, strides, d->count, 0, 0);
  if (!ctx->fast_math && !verify_f64_array_finite(out)) {
    apl_release(out);
    return APL_OK;
  }
  apl_update_i64_range(out);
  ctx->stats.jit_runs++;
  if (use_v128) ctx->stats.simd_runs++;
  ctx->stats.fused_ops += d->nnodes + 1;
  *handled = true;
  return APL_OK;
}

/* ---- Kernel 3: Fused Associative Scan (`+\ (A×B)`, `⌊\ X`, `⌈\ X`) ---- */

static AplStatus run_jit_scan(AplCtx *ctx, uint8_t sprim, const AplDag *d,
                              int root_id, AplArray *out, bool *handled) {
  if (!d->has_domain || d->rank != 1 || d->count < 2) return APL_OK;
  if (!ctx->force_jit && d->count < ctx->jit_min_elems) return APL_OK;
  if (sprim != APL_P_ADD && sprim != APL_P_MUL &&
      sprim != APL_P_MIN && sprim != APL_P_MAX)
    return APL_OK;
  const DagNode *rn = &d->nodes[root_id];
  uint8_t out_elem = (rn->elem == APL_F64) ? APL_F64 : APL_I64;
  if (out_elem == APL_I64 && !ctx->fast_math &&
      !prove_reduce_i64_safe(sprim, rn, d->count))
    return APL_OK;

  uint8_t key[96];
  uint32_t klen = build_dag_key(key, sizeof key, KERN_SCAN, sprim, out_elem,
                                ctx->fast_math, d, root_id, -1);
  if (!klen) return APL_OK;
  uint64_t kh = fnv64(key, klen);
  AplKernelFn fn = NULL;
  AplKernelEntry *ce = cache_lookup(ctx, key, klen, kh);
  if (ce) {
    fn = cache_hit_fn(ctx, ce, d->count);
  } else {
    AB_BEGIN(4);
    BLK(ent);
    unsigned dst_v, n_v, ptr_v[DAG_MAX_LEAVES], str_v[DAG_MAX_LEAVES];
    ab_hoist_dag_params(ab, d, &dst_v, &n_v, ptr_v, str_v);
    unsigned i_v = VI64(), acc_v = VAR(out_elem == APL_F64 ? AIR_F64 : AIR_I64);
    unsigned n0[DAG_MAX_NODES];
    (void)ab_emit_dag(ab, d, I(0), ptr_v, str_v, n0);
    unsigned v0 = (out_elem == APL_F64) ? TO_F64(n0[root_id], rn->elem) : n0[root_id];
    ST_E(out_elem, VG(dst_v), v0);
    VS(acc_v, v0);
    VS(i_v, I(1));
    END_NEXT(ent);

    BLK(head); END_JNZ(head, ULT(VG(i_v), VG(n_v)));
    BLK(exit); END_RET(exit, I(0));

    BLK(body);
    unsigned ib = VG(i_v), nv[DAG_MAX_NODES];
    (void)ab_emit_dag(ab, d, ib, ptr_v, str_v, nv);
    unsigned ev = (out_elem == APL_F64) ? TO_F64(nv[root_id], rn->elem) : nv[root_id];
    unsigned na = ab_emit_reduce_step(ab, sprim, out_elem, VG(acc_v), ev);
    VS(acc_v, na);
    ST_E(out_elem, IDX8(VG(dst_v), ib), na);
    VS(i_v, ADD(ib, I(1)));
    END_JMP(body, head);
    PATCH(head, body);

    fn = compile_and_cache_ex(ctx, ab, key, klen, kh, KERN_SCAN, d->count);
    AB_END();
    if (!fn) return APL_OK;
  }

  AplStatus st = apl_alloc(ctx, out_elem, d->rank, d->extent, out);
  if (st != APL_OK) { *handled = true; return st; }
  const void *ptrs[DAG_MAX_LEAVES];
  int64_t strides[DAG_MAX_LEAVES];
  prepare_leaf_args(d, ptrs, strides);
  (void)fn(out->owner->data, ptrs, strides, d->count, 0, 0);
  if (!ctx->fast_math && !verify_f64_array_finite(out)) {
    apl_release(out);
    return APL_OK;
  }
  apl_update_i64_range(out);
  ctx->stats.jit_runs++;
  ctx->stats.fused_ops += d->nnodes + 1;
  *handled = true;
  return APL_OK;
}

/* ---- Kernel 4: Push-Fused Compress (`(A > 0) / (A + B × C)` in one pass) ---- */

static AplStatus run_jit_compress(AplCtx *ctx, const AplDag *d, int mask_id,
                                  int val_id, AplArray *out, bool *handled) {
  if (!d->has_domain || d->rank != 1 || d->count == 0) return APL_OK;
  if (!ctx->force_jit && d->count < ctx->jit_min_elems) return APL_OK;
  if (d->nodes[mask_id].elem != APL_BOOL) return APL_OK;
  uint8_t out_elem = d->nodes[val_id].elem;

  uint8_t key[96];
  uint32_t klen = build_dag_key(key, sizeof key, KERN_COMPRESS, 0, out_elem,
                                ctx->fast_math, d, mask_id, val_id);
  if (!klen) return APL_OK;
  uint64_t kh = fnv64(key, klen);
  AplKernelFn fn = NULL;
  AplKernelEntry *ce = cache_lookup(ctx, key, klen, kh);
  if (ce) {
    fn = cache_hit_fn(ctx, ce, d->count);
  } else {
    AB_BEGIN(4);
    BLK(ent);
    unsigned dst_v, n_v, ptr_v[DAG_MAX_LEAVES], str_v[DAG_MAX_LEAVES];
    ab_hoist_dag_params(ab, d, &dst_v, &n_v, ptr_v, str_v);
    unsigned i_v = VI64(), w_v = VI64();
    VS(i_v, I(0)); VS(w_v, I(0));
    END_NEXT(ent);

    BLK(head); END_JNZ(head, ULT(VG(i_v), VG(n_v)));
    BLK(exit); END_RET(exit, VG(w_v));

    /* Branchless push-filter: store into upper-bound dst[w] and bump w += pred. */
    BLK(body);
    unsigned ib = VG(i_v), wv = VG(w_v), nv[DAG_MAX_NODES];
    (void)ab_emit_dag(ab, d, ib, ptr_v, str_v, nv);
    ST_E(out_elem, ADD(VG(dst_v), SCALE(wv, apl_elem_size(out_elem))), nv[val_id]);
    VS(w_v, ADD(wv, nv[mask_id]));
    VS(i_v, ADD(ib, I(1)));
    END_JMP(body, head);
    PATCH(head, body);

    fn = compile_and_cache_ex(ctx, ab, key, klen, kh, KERN_COMPRESS, d->count);
    AB_END();
    if (!fn) return APL_OK;
  }

  /* Allocate upper-bound buffer (n+1 slots so the final branchless masked store
   * when w == n-1 and pred == 0 never writes out of bounds), then slice to exact w. */
  uint64_t cap_ext[1] = {d->count + 1};
  AplArray tmp;
  AplStatus st = apl_alloc(ctx, out_elem, 1, cap_ext, &tmp);
  if (st != APL_OK) { *handled = true; return st; }
  const void *ptrs[DAG_MAX_LEAVES];
  int64_t strides[DAG_MAX_LEAVES];
  prepare_leaf_args(d, ptrs, strides);
  int64_t written = fn(tmp.owner->data, ptrs, strides, d->count, 0, 0);
  tmp.extent[0] = (uint64_t)written;
  tmp.count = (uint64_t)written;
  if (written == 0) {
    apl_release(&tmp);
    uint64_t z[1] = {0};
    st = apl_alloc(ctx, out_elem, 1, z, out);
    if (st != APL_OK) { *handled = true; return st; }
  } else {
    *out = tmp;
    if (!ctx->fast_math && !verify_f64_array_finite(out)) {
      apl_release(out);
      return APL_OK;
    }
    apl_update_i64_range(out);
  }
  ctx->stats.jit_runs++;
  ctx->stats.fused_ops += d->nnodes + 1;
  *handled = true;
  return APL_OK;
}

/* ---- Kernel 5: Fused Dense 2D Inner Product `A +.× B` (Zero-Copy Strides) ---- */

static AplStatus run_jit_matmul(AplCtx *ctx, const AplArray *a, const AplArray *b,
                                AplArray *out, bool *handled) {
  if (a->rank != 2 || b->rank != 2 || a->elem > APL_F64 || b->elem > APL_F64) return APL_OK;
  uint64_t M = a->extent[0], K = a->extent[1], N = b->extent[1];
  if (b->extent[0] != K || M == 0 || N == 0 || K == 0) return APL_OK;
  if (!ctx->force_jit && M * N * K < ctx->jit_min_elems) return APL_OK;
  bool is_f64 = (a->elem == APL_F64 || b->elem == APL_F64);
  if (!is_f64 && !ctx->fast_math) {
    if (!a->owner || !a->owner->range_known || !b->owner || !b->owner->range_known)
      return APL_OK;
    int64_t plo = 0, phi = 0;
    if (!apl_interval_mul(a->owner->lo, a->owner->hi, b->owner->lo, b->owner->hi, &plo, &phi))
      return APL_OK;
    int64_t a0 = plo == INT64_MIN ? INT64_MAX : (plo < 0 ? -plo : plo);
    int64_t a1 = phi == INT64_MIN ? INT64_MAX : (phi < 0 ? -phi : phi);
    int64_t pmax = MAX2(a0, a1);
    if (pmax > 0 && K > (uint64_t)(INT64_MAX / pmax)) return APL_OK;
  }

  uint8_t out_elem = is_f64 ? APL_F64 : APL_I64;
  bool forward = !ctx->strict_fp_fold || !is_f64;
  uint8_t key[16] = {KERN_MATMUL, out_elem, a->elem, b->elem, (uint8_t)forward};
  uint64_t kh = fnv64(key, 5);
  AplKernelFn fn = NULL;
  AplKernelEntry *ce = cache_lookup(ctx, key, 5, kh);
  if (ce) {
    fn = cache_hit_fn(ctx, ce, M * N * K);
  } else {
    AB_BEGIN(6);
    BLK(ent);
    unsigned a_dst = ARG(0), a_ptrs = ARG(1), a_str = ARG(2), a_n = ARG(3), a_m = ARG(4), a_k = ARG(5);
    unsigned v_dst = VI64(), v_a = VI64(), v_b = VI64();
    unsigned v_as0 = VI64(), v_as1 = VI64(), v_bs0 = VI64(), v_bs1 = VI64();
    unsigned v_m = VI64(), v_n = VI64(), v_k = VI64();
    unsigned v_i = VI64(), v_j = VI64(), v_kk = VI64();
    unsigned v_acc = VAR(is_f64 ? AIR_F64 : AIR_I64);
    VS(v_dst, a_dst); VS(v_a, LD_TAB(a_ptrs, 0)); VS(v_b, LD_TAB(a_ptrs, 1));
    VS(v_as0, LD_TAB(a_str, 0)); VS(v_as1, LD_TAB(a_str, 1));
    VS(v_bs0, LD_TAB(a_str, 2)); VS(v_bs1, LD_TAB(a_str, 3));
    VS(v_m, a_m); VS(v_n, a_n); VS(v_k, a_k); VS(v_i, I(0));
    END_NEXT(ent);

    BLK(ihead); END_JNZ(ihead, ULT(VG(v_i), VG(v_m)));
    BLK(done);  END_RET(done, I(0));
    BLK(ibody); VS(v_j, I(0)); END_NEXT(ibody);
    BLK(jhead); END_JNZ(jhead, ULT(VG(v_j), VG(v_n)));
    BLK(inext); VS(v_i, ADD(VG(v_i), I(1))); END_JMP(inext, ihead);

    /* Seed inner product from boundary k (0 forward, K-1 strict right-fold). */
    BLK(jbody);
    unsigned k0 = forward ? I(0) : SUB(VG(v_k), I(1));
    unsigned av0 = LD_E(a->elem, ADD(VG(v_a), ADD(MUL(VG(v_i), VG(v_as0)), MUL(k0, VG(v_as1)))));
    unsigned bv0 = LD_E(b->elem, ADD(VG(v_b), ADD(MUL(k0, VG(v_bs0)), MUL(VG(v_j), VG(v_bs1)))));
    VS(v_acc, is_f64 ? FMUL(TO_F64(av0, a->elem), TO_F64(bv0, b->elem)) : MUL(av0, bv0));
    VS(v_kk, forward ? I(1) : k0);
    END_NEXT(jbody);

    BLK(khead);
    unsigned kkv = VG(v_kk);
    END_JNZ(khead, forward ? ULT(kkv, VG(v_k)) : SGT(kkv, I(0)));

    BLK(jstore);
    unsigned olin = ADD(MUL(VG(v_i), VG(v_n)), VG(v_j));
    ST_E(out_elem, IDX8(VG(v_dst), olin), VG(v_acc));
    VS(v_j, ADD(VG(v_j), I(1)));
    END_JMP(jstore, jhead);

    BLK(kbody);
    unsigned kc = VG(v_kk), ku = forward ? kc : SUB(kc, I(1));
    unsigned av = LD_E(a->elem, ADD(VG(v_a), ADD(MUL(VG(v_i), VG(v_as0)), MUL(ku, VG(v_as1)))));
    unsigned bv = LD_E(b->elem, ADD(VG(v_b), ADD(MUL(ku, VG(v_bs0)), MUL(VG(v_j), VG(v_bs1)))));
    unsigned pv = is_f64 ? FMUL(TO_F64(av, a->elem), TO_F64(bv, b->elem)) : MUL(av, bv);
    unsigned ao = VG(v_acc);
    VS(v_acc, is_f64 ? (forward ? FADD(ao, pv) : FADD(pv, ao)) : ADD(pv, ao));
    VS(v_kk, forward ? ADD(kc, I(1)) : ku);
    END_JMP(kbody, khead);

    PATCH(ihead, ibody); PATCH(jhead, jbody); PATCH(khead, kbody);
    fn = compile_and_cache_ex(ctx, ab, key, 5, kh, KERN_MATMUL, M * N * K);
    AB_END();
    if (!fn) return APL_OK;
  }

  uint64_t oext[2] = {M, N};
  AplStatus st = apl_alloc(ctx, out_elem, 2, oext, out);
  if (st != APL_OK) { *handled = true; return st; }
  const void *ptrs[2] = {a->owner->data + a->origin, b->owner->data + b->origin};
  int64_t strides[4] = {a->stride[0], a->stride[1], b->stride[0], b->stride[1]};
  (void)fn(out->owner->data, ptrs, strides, N, M, K);
  if (!ctx->fast_math && !verify_f64_array_finite(out)) {
    apl_release(out);
    return APL_OK;
  }
  apl_update_i64_range(out);
  ctx->stats.jit_runs++;
  ctx->stats.fused_ops += 2;
  *handled = true;
  return APL_OK;
}

/* ---- Kernel 6: Rank-Cell Fused 2D Row Reduce (`op/⍤1 M`, `op/ M`) ---- */

static AplStatus run_jit_rank_red2d(AplCtx *ctx, uint8_t rprim, const AplArray *m,
                                    AplArray *out, bool *handled) {
  if (m->rank != 2 || m->elem > APL_F64 || m->extent[0] == 0 || m->extent[1] < 2) return APL_OK;
  uint64_t R = m->extent[0], C = m->extent[1];
  if (!ctx->force_jit && R * C < ctx->jit_min_elems) return APL_OK;
  if (rprim != APL_P_ADD && rprim != APL_P_SUB && rprim != APL_P_MUL &&
      rprim != APL_P_MIN && rprim != APL_P_MAX)
    return APL_OK;

  uint8_t out_elem = (m->elem == APL_F64) ? APL_F64 : APL_I64;
  if (out_elem == APL_I64 && !ctx->fast_math) {
    if (!m->owner || !m->owner->range_known) return APL_OK;
    if (rprim == APL_P_MUL) return APL_OK;
    if (rprim == APL_P_ADD || rprim == APL_P_SUB) {
      int64_t a0 = m->owner->lo == INT64_MIN ? INT64_MAX : (m->owner->lo < 0 ? -m->owner->lo : m->owner->lo);
      int64_t a1 = m->owner->hi < 0 ? -m->owner->hi : m->owner->hi;
      int64_t mv = a0 > a1 ? a0 : a1;
      if (mv > 0 && C > (uint64_t)(INT64_MAX / mv)) return APL_OK;
    }
  }

  bool forward = (!ctx->strict_fp_fold || out_elem == APL_I64) && rprim != APL_P_SUB;
  int rlop = prim_to_v128_dyad_op(rprim, out_elem);
  bool use_v128 = forward && rlop >= 0 && m->contiguous && m->elem == out_elem &&
                  C >= 4 && host_air_target() == AIR_TARGET_X64_SYSV;

  uint8_t key[16] = {KERN_RANK_RED2D, rprim, out_elem, m->elem,
                     (uint8_t)((forward ? 1 : 0) | (use_v128 ? 2 : 0))};
  uint64_t kh = fnv64(key, 5);
  AplKernelFn fn = NULL;
  AplKernelEntry *ce = cache_lookup(ctx, key, 5, kh);
  if (ce) {
    fn = cache_hit_fn(ctx, ce, R * C);
  } else {
    AB_BEGIN(6);
    if (use_v128) ab->f.frame_size = 16;
    BLK(ent);
    unsigned a_dst = ARG(0), a_ptrs = ARG(1), a_str = ARG(2), a_c = ARG(3), a_r = ARG(4);
    unsigned v_dst = VI64(), v_base = VI64(), v_s0 = VI64(), v_s1 = VI64();
    unsigned v_r = VI64(), v_c = VI64(), v_i = VI64(), v_j = VI64(), v_row = VI64();
    unsigned v_acc = VAR(out_elem == APL_F64 ? AIR_F64 : AIR_I64);
    VS(v_dst, a_dst); VS(v_base, LD_TAB(a_ptrs, 0));
    VS(v_s0, LD_TAB(a_str, 0)); VS(v_s1, LD_TAB(a_str, 1));
    VS(v_c, a_c); VS(v_r, a_r); VS(v_i, I(0));

    if (use_v128) {
      unsigned v_cvec = VI64(), v_vacc = VV128();
      VS(v_cvec, BAND(a_c, I(-2)));
      END_NEXT(ent);

      BLK(rhead); END_JNZ(rhead, ULT(VG(v_i), VG(v_r)));
      BLK(done);  END_RET(done, I(0));

      BLK(rbody);
      unsigned rptr = ADD(VG(v_base), MUL(VG(v_i), VG(v_s0)));
      VS(v_row, rptr); VS(v_vacc, VLD(rptr)); VS(v_j, I(2));
      END_NEXT(rbody);

      BLK(vhead);  END_JNZ(vhead, ULT(VG(v_j), VG(v_cvec)));

      BLK(hmerge);
      unsigned fa = FRAME(-16);
      VST(fa, VG(v_vacc));
      VS(v_acc, ab_emit_reduce_step(ab, rprim, out_elem,
                                    LD_E(out_elem, fa), LD_E(out_elem, ADD(fa, I(8)))));
      END_NEXT(hmerge);

      BLK(thead);  END_JNZ(thead, ULT(VG(v_j), VG(v_c)));

      BLK(rstore);
      unsigned ii = VG(v_i);
      ST_E(out_elem, IDX8(VG(v_dst), ii), VG(v_acc));
      VS(v_i, ADD(ii, I(1)));
      END_JMP(rstore, rhead);

      BLK(vbody);
      unsigned jj = VG(v_j);
      VS(v_vacc, VLANE(rlop, 8, VG(v_vacc), VLD(IDX8(VG(v_row), jj))));
      VS(v_j, ADD(jj, I(2)));
      END_JMP(vbody, vhead);

      BLK(tbody);
      unsigned jt = VG(v_j);
      VS(v_acc, ab_emit_reduce_step(ab, rprim, out_elem, VG(v_acc),
                                    LD_E(out_elem, IDX8(VG(v_row), jt))));
      VS(v_j, ADD(jt, I(1)));
      END_JMP(tbody, thead);

      PATCH(rhead, rbody); PATCH(vhead, vbody); PATCH(thead, tbody);
    } else {
      END_NEXT(ent);
      BLK(rhead); END_JNZ(rhead, ULT(VG(v_i), VG(v_r)));
      BLK(done);  END_RET(done, I(0));

      BLK(rbody);
      unsigned rptr = ADD(VG(v_base), MUL(VG(v_i), VG(v_s0)));
      unsigned j0 = forward ? I(0) : SUB(VG(v_c), I(1));
      unsigned v0 = LD_E(m->elem, ADD(rptr, MUL(j0, VG(v_s1))));
      VS(v_row, rptr);
      VS(v_acc, out_elem == APL_F64 ? TO_F64(v0, m->elem) : v0);
      VS(v_j, forward ? I(1) : j0);
      END_NEXT(rbody);

      BLK(chead);
      unsigned jv = VG(v_j);
      END_JNZ(chead, forward ? ULT(jv, VG(v_c)) : SGT(jv, I(0)));

      BLK(rstore);
      unsigned ii = VG(v_i);
      ST_E(out_elem, IDX8(VG(v_dst), ii), VG(v_acc));
      VS(v_i, ADD(ii, I(1)));
      END_JMP(rstore, rhead);

      BLK(cbody);
      unsigned jc = VG(v_j), ju = forward ? jc : SUB(jc, I(1));
      unsigned ev = LD_E(m->elem, ADD(VG(v_row), MUL(ju, VG(v_s1))));
      if (out_elem == APL_F64) ev = TO_F64(ev, m->elem);
      unsigned oa = VG(v_acc);
      VS(v_acc, ab_emit_reduce_step(ab, rprim, out_elem, forward ? oa : ev, forward ? ev : oa));
      VS(v_j, forward ? ADD(jc, I(1)) : ju);
      END_JMP(cbody, chead);

      PATCH(rhead, rbody); PATCH(chead, cbody);
    }

    fn = compile_and_cache_ex(ctx, ab, key, 5, kh, KERN_RANK_RED2D, R * C);
    AB_END();
    if (!fn) return APL_OK;
  }

  uint64_t oext[1] = {R};
  AplStatus st = apl_alloc(ctx, out_elem, 1, oext, out);
  if (st != APL_OK) { *handled = true; return st; }
  const void *ptrs[1] = {m->owner->data + m->origin};
  int64_t strides[2] = {m->stride[0], m->stride[1]};
  (void)fn(out->owner->data, ptrs, strides, C, R, 0);
  if (!ctx->fast_math && !verify_f64_array_finite(out)) {
    apl_release(out);
    return APL_OK;
  }
  apl_update_i64_range(out);
  ctx->stats.jit_runs++;
  ctx->stats.rank_runs++;
  if (use_v128) ctx->stats.simd_runs++;
  ctx->stats.fused_ops += 2;
  *handled = true;
  return APL_OK;
}

/* ---- Kernel 7: Rank-Cell Fused 2D Row Broadcast (`V (op⍤0 1) M`, `M (op⍤1 0) V`) ---- */

static AplStatus run_jit_rank_map2d(AplCtx *ctx, uint8_t prim, const AplArray *vec,
                                    const AplArray *mat, bool vec_on_left,
                                    AplArray *out, bool *handled) {
  if (vec->rank != 1 || mat->rank != 2 || vec->elem > APL_F64 || mat->elem > APL_F64) return APL_OK;
  uint64_t R = mat->extent[0], C = mat->extent[1];
  if (vec->extent[0] != R || R == 0 || C == 0) return APL_OK;
  if (!ctx->force_jit && R * C < ctx->jit_min_elems) return APL_OK;
  if (prim != APL_P_ADD && prim != APL_P_SUB && prim != APL_P_MUL &&
      prim != APL_P_DIV && prim != APL_P_MIN && prim != APL_P_MAX)
    return APL_OK;

  uint8_t out_elem = (vec->elem == APL_F64 || mat->elem == APL_F64 || prim == APL_P_DIV)
                     ? APL_F64 : APL_I64;
  if (out_elem == APL_I64 && !ctx->fast_math) {
    DagNode dv = {.elem = vec->elem,
                  .range_ok = (vec->elem == APL_BOOL || (vec->owner && vec->owner->range_known)) ? 1 : 0,
                  .lo = vec->elem == APL_BOOL ? 0 : (vec->owner ? vec->owner->lo : 0),
                  .hi = vec->elem == APL_BOOL ? 1 : (vec->owner ? vec->owner->hi : 0)};
    DagNode dm = {.elem = mat->elem,
                  .range_ok = (mat->elem == APL_BOOL || (mat->owner && mat->owner->range_known)) ? 1 : 0,
                  .lo = mat->elem == APL_BOOL ? 0 : (mat->owner ? mat->owner->lo : 0),
                  .hi = mat->elem == APL_BOOL ? 1 : (mat->owner ? mat->owner->hi : 0)};
    int64_t lo, hi;
    if (!prove_i64_dyad_range(prim, vec_on_left ? &dv : &dm, vec_on_left ? &dm : &dv, &lo, &hi))
      return APL_OK;
  }

  int lop = prim_to_v128_dyad_op(prim, out_elem);
  bool use_v128 = lop >= 0 && mat->contiguous && mat->elem == out_elem &&
                  C >= 2 && host_air_target() == AIR_TARGET_X64_SYSV;

  uint8_t key[16] = {KERN_RANK_MAP2D, prim, out_elem, vec->elem, mat->elem,
                     (uint8_t)((vec_on_left ? 1 : 0) | (use_v128 ? 2 : 0))};
  uint64_t kh = fnv64(key, 6);
  AplKernelFn fn = NULL;
  AplKernelEntry *ce = cache_lookup(ctx, key, 6, kh);
  if (ce) {
    fn = cache_hit_fn(ctx, ce, R * C);
  } else {
    AB_BEGIN(6);
    BLK(ent);
    unsigned a_dst = ARG(0), a_ptrs = ARG(1), a_str = ARG(2), a_c = ARG(3), a_r = ARG(4);
    unsigned v_dst = VI64(), v_vp = VI64(), v_mp = VI64();
    unsigned v_vs = VI64(), v_ms0 = VI64(), v_ms1 = VI64();
    unsigned v_r = VI64(), v_c = VI64(), v_i = VI64(), v_j = VI64();
    unsigned v_rowm = VI64(), v_rowd = VI64(), v_sval = VAR(out_elem == APL_F64 ? AIR_F64 : AIR_I64);
    VS(v_dst, a_dst); VS(v_vp, LD_TAB(a_ptrs, 0)); VS(v_mp, LD_TAB(a_ptrs, 1));
    VS(v_vs, LD_TAB(a_str, 0)); VS(v_ms0, LD_TAB(a_str, 1)); VS(v_ms1, LD_TAB(a_str, 2));
    VS(v_c, a_c); VS(v_r, a_r); VS(v_i, I(0));

    if (use_v128) {
      unsigned v_cvec = VI64(), v_svec = VV128();
      VS(v_cvec, BAND(a_c, I(-2)));
      END_NEXT(ent);

      BLK(rhead); END_JNZ(rhead, ULT(VG(v_i), VG(v_r)));
      BLK(done);  END_RET(done, I(0));

      BLK(rbody);
      unsigned ii = VG(v_i);
      unsigned vv = LD_E(vec->elem, ADD(VG(v_vp), MUL(ii, VG(v_vs))));
      if (out_elem == APL_F64) vv = TO_F64(vv, vec->elem);
      VS(v_sval, vv);
      VS(v_svec, VSPLAT(8, vv)); /* broadcast V[r] once per row */
      VS(v_rowm, ADD(VG(v_mp), MUL(ii, VG(v_ms0))));
      VS(v_rowd, IDX8(VG(v_dst), MUL(ii, VG(v_c))));
      VS(v_j, I(0));
      END_NEXT(rbody);

      BLK(vhead); END_JNZ(vhead, ULT(VG(v_j), VG(v_cvec)));
      BLK(thead); END_JNZ(thead, ULT(VG(v_j), VG(v_c)));
      BLK(rnext); VS(v_i, ADD(VG(v_i), I(1))); END_JMP(rnext, rhead);

      BLK(vbody);
      unsigned jj = VG(v_j), boff = SHL(jj, I(3));
      unsigned mv = VLD(ADD(VG(v_rowm), boff)), sv = VG(v_svec);
      VST(ADD(VG(v_rowd), boff), VLANE(lop, 8, vec_on_left ? sv : mv, vec_on_left ? mv : sv));
      VS(v_j, ADD(jj, I(2)));
      END_JMP(vbody, vhead);

      BLK(tbody);
      unsigned jt = VG(v_j), toff = SHL(jt, I(3));
      unsigned mt = LD_E(out_elem, ADD(VG(v_rowm), toff)), stv = VG(v_sval);
      unsigned lhs = vec_on_left ? stv : mt, rhs = vec_on_left ? mt : stv;
      unsigned res = (prim == APL_P_DIV) ? FDIV(lhs, rhs)
                                         : ab_emit_reduce_step(ab, prim, out_elem, lhs, rhs);
      ST_E(out_elem, ADD(VG(v_rowd), toff), res);
      VS(v_j, ADD(jt, I(1)));
      END_JMP(tbody, thead);

      PATCH(rhead, rbody); PATCH(vhead, vbody); PATCH(thead, tbody);
    } else {
      END_NEXT(ent);
      BLK(rhead); END_JNZ(rhead, ULT(VG(v_i), VG(v_r)));
      BLK(done);  END_RET(done, I(0));

      BLK(rbody);
      unsigned ii = VG(v_i);
      unsigned vv = LD_E(vec->elem, ADD(VG(v_vp), MUL(ii, VG(v_vs))));
      if (out_elem == APL_F64) vv = TO_F64(vv, vec->elem);
      VS(v_sval, vv);
      VS(v_rowm, ADD(VG(v_mp), MUL(ii, VG(v_ms0))));
      VS(v_rowd, IDX8(VG(v_dst), MUL(ii, VG(v_c))));
      VS(v_j, I(0));
      END_NEXT(rbody);

      BLK(chead); END_JNZ(chead, ULT(VG(v_j), VG(v_c)));
      BLK(rnext); VS(v_i, ADD(VG(v_i), I(1))); END_JMP(rnext, rhead);

      BLK(cbody);
      unsigned jj = VG(v_j);
      unsigned mv = LD_E(mat->elem, ADD(VG(v_rowm), MUL(jj, VG(v_ms1))));
      if (out_elem == APL_F64) mv = TO_F64(mv, mat->elem);
      unsigned sv = VG(v_sval);
      unsigned lhs = vec_on_left ? sv : mv, rhs = vec_on_left ? mv : sv;
      unsigned res = (prim == APL_P_DIV) ? FDIV(lhs, rhs)
                                         : ab_emit_reduce_step(ab, prim, out_elem, lhs, rhs);
      ST_E(out_elem, IDX8(VG(v_rowd), jj), res);
      VS(v_j, ADD(jj, I(1)));
      END_JMP(cbody, chead);

      PATCH(rhead, rbody); PATCH(chead, cbody);
    }

    fn = compile_and_cache_ex(ctx, ab, key, 6, kh, KERN_RANK_MAP2D, R * C);
    AB_END();
    if (!fn) return APL_OK;
  }

  uint64_t oext[2] = {R, C};
  AplStatus st = apl_alloc(ctx, out_elem, 2, oext, out);
  if (st != APL_OK) { *handled = true; return st; }
  const void *ptrs[2] = {vec->owner->data + vec->origin, mat->owner->data + mat->origin};
  int64_t strides[3] = {vec->stride[0], mat->stride[0], mat->stride[1]};
  (void)fn(out->owner->data, ptrs, strides, C, R, 0);
  if (!ctx->fast_math && !verify_f64_array_finite(out)) {
    apl_release(out);
    return APL_OK;
  }
  apl_update_i64_range(out);
  ctx->stats.jit_runs++;
  ctx->stats.rank_runs++;
  if (use_v128) ctx->stats.simd_runs++;
  ctx->stats.fused_ops += 2;
  *handled = true;
  return APL_OK;
}

/* ---- Top-level JIT pattern dispatcher ---- */

/* Unwrap bound function names so `mean X` or `A dot B` fuses identically to
 * writing the train inline! */
static void resolve_fn(const AplCtx *ctx, const AplAst **ast_io, AplExprId *fn_io) {
  for (int depth = 0; depth < 16; ++depth) {
    const AplNode *fn = &(*ast_io)->nodes[*fn_io];
    if (fn->kind != APL_N_VAR) break;
    AplBinding *b = apl_lookup_var(ctx, fn->name, fn->name_hash);
    if (!b || !b->is_func) break;
    *ast_io = &b->fn_ast;
    *fn_io = b->fn_root;
  }
}

AplStatus apl_try_eval_jit(AplCtx *ctx, const AplAst *ast, AplExprId id,
                           AplArray *out, bool *handled) {
  *handled = false;
  if (!id || id >= ast->len) return APL_OK;
  const AplNode *n = &ast->nodes[id];

  /* Case 1: Monadic reduce / scan (`f/ expr`, `f\ expr`), or 2-train atop
   * `(f/ g) y` where `f/` is the outer verb! */
  if (n->kind == APL_N_MONAD) {
    const AplAst *fast = ast;
    AplExprId fid = n->a;
    resolve_fn(ctx, &fast, &fid);
    const AplNode *fn = &fast->nodes[fid];

    /* 2-train atop `(f/ g) y` or `(f\ g) y` -> fuse `g y` into `f/` or `f\`! */
    if (fn->kind == APL_N_TRAIN2) {
      const AplAst *oast = fast;
      AplExprId oid = fn->a;
      resolve_fn(ctx, &oast, &oid);
      const AplNode *ofn = &oast->nodes[oid];
      if (ofn->kind == APL_N_DERIVED1 &&
          (ofn->mod == APL_OP_REDUCE || ofn->mod == APL_OP_SCAN) &&
          oast->nodes[ofn->a].kind == APL_N_PRIM) {
        AplDag d;
        memset(&d, 0, sizeof d);
        int y = dag_build_expr(ctx, ast, n->b, &d);
        int inner = dag_apply_monad(ctx, fast, fn->b, y, &d);
        AplStatus st = APL_OK;
        if (inner >= 0) {
          if (ofn->mod == APL_OP_REDUCE)
            st = run_jit_reduce(ctx, oast->nodes[ofn->a].prim, &d, inner, out, handled);
          else
            st = run_jit_scan(ctx, oast->nodes[ofn->a].prim, &d, inner, out, handled);
        }
        dag_dispose(&d);
        if (*handled) return st;
      }
    }

    /* Rank-cell fused 2D row reduction: `op/⍤1 M` */
    if (fn->kind == APL_N_DERIVED2 && fn->mod == APL_OP_RANK) {
      const AplAst *last = fast; AplExprId lid = fn->a;
      resolve_fn(ctx, &last, &lid);
      const AplNode *lfn = &last->nodes[lid];
      if (lfn->kind == APL_N_DERIVED1 && lfn->mod == APL_OP_REDUCE &&
          last->nodes[lfn->a].kind == APL_N_PRIM) {
        AplArray rspec, my;
        if (apl_eval_ref(ctx, fast, fn->b, &rspec) == APL_OK) {
          bool is_rank1 = (rspec.count == 1 &&
                           apl_read_i64_at(&rspec, rspec.origin) == 1);
          apl_release(&rspec);
          if (is_rank1 && apl_eval_ref(ctx, ast, n->b, &my) == APL_OK) {
            AplStatus st = run_jit_rank_red2d(ctx, last->nodes[lfn->a].prim, &my, out, handled);
            apl_release(&my);
            if (*handled) return st;
          }
        }
      }
    }

    if (fn->kind == APL_N_DERIVED1 &&
        (fn->mod == APL_OP_REDUCE || fn->mod == APL_OP_SCAN) &&
        fast->nodes[fn->a].kind == APL_N_PRIM) {
      AplDag d;
      memset(&d, 0, sizeof d);
      int r = dag_build_expr(ctx, ast, n->b, &d);
      AplStatus st = APL_OK;
      if (r >= 0) {
        if (fn->mod == APL_OP_REDUCE)
          st = run_jit_reduce(ctx, fast->nodes[fn->a].prim, &d, r, out, handled);
        else
          st = run_jit_scan(ctx, fast->nodes[fn->a].prim, &d, r, out, handled);
      }
      dag_dispose(&d);
      if (*handled) return st;
      /* Also fuse 2D matrix row reduction `+/ M` via KERN_RANK_RED2D! */
      if (fn->mod == APL_OP_REDUCE) {
        AplArray my;
        if (apl_eval_ref(ctx, ast, n->b, &my) == APL_OK) {
          if (my.rank == 2)
            st = run_jit_rank_red2d(ctx, fast->nodes[fn->a].prim, &my, out, handled);
          apl_release(&my);
          if (*handled) return st;
        }
      }
    }

    /* Fork `(f/ g h) y` (e.g. mean `(+/ ÷ ≢) X` or centering `(⊢ - +/ ÷ ≢) X`):
     * evaluate tines with JIT so the reduction runs in AIR, then combine! */
    if (fn->kind == APL_N_TRAIN3 && !(fn->flags & 1)) {
      const AplAst *last = fast; AplExprId lid = fn->a;
      resolve_fn(ctx, &last, &lid);
      if (last->nodes[lid].kind == APL_N_DERIVED1 &&
          last->nodes[lid].mod == APL_OP_REDUCE &&
          last->nodes[last->nodes[lid].a].kind == APL_N_PRIM) {
        AplDag d;
        memset(&d, 0, sizeof d);
        int r = dag_build_expr(ctx, ast, n->b, &d);
        if (r >= 0) {
          AplArray fy;
          bool fy_ok = false;
          AplStatus st = run_jit_reduce(ctx, last->nodes[last->nodes[lid].a].prim,
                                        &d, r, &fy, &fy_ok);
          dag_dispose(&d);
          if (fy_ok && st == APL_OK) {
            /* Evaluate right tine `h y` (e.g. `≢ y`) and combine via `g`. */
            AplAst tmp_ast;
            memset(&tmp_ast, 0, sizeof tmp_ast);
            AplArray yv, hy;
            st = apl_eval_ref(ctx, ast, n->b, &yv);
            if (st == APL_OK) {
              /* Build a tiny monad application for `h y` and dyad for `fy g hy`. */
              AplAst wrap = *fast;
              /* Evaluate via ref on hy (e.g. tally is O(1)) then combine. */
              AplExprId y_lit = 0;
              (void)wrap; (void)y_lit;
              /* Fast path specifically for `≢` (`tally`) right tine -> mean! */
              const AplAst *rast = fast; AplExprId rid = fn->c;
              resolve_fn(ctx, &rast, &rid);
              if (rast->nodes[rid].kind == APL_N_PRIM && rast->nodes[rid].prim == APL_P_TALLY &&
                  fast->nodes[fn->b].kind == APL_N_PRIM && fast->nodes[fn->b].prim == APL_P_DIV) {
                AplStatus st2 = apl_op_tally(ctx, &yv, &hy);
                if (st2 == APL_OK) {
                  double num = apl_read_f64_at(&fy, fy.origin);
                  double den = apl_read_f64_at(&hy, hy.origin);
                  if (den != 0.0) {
                    st2 = apl_scalar_f64(ctx, num / den, out);
                    if (st2 == APL_OK) *handled = true;
                  }
                  apl_release(&hy);
                }
              }
              apl_release(&yv);
            }
            apl_release(&fy);
            if (*handled) return st;
          }
        } else {
          dag_dispose(&d);
        }
      }
    }
  }

  /* Case 2: Dyadic applications (`A (+/ ×) B`, `A (+/ (×⍨ -)) B`, `A +.× B`, `mask / expr`) */
  if (n->kind == APL_N_DYAD) {
    const AplAst *fast = ast;
    AplExprId fid = n->b;
    resolve_fn(ctx, &fast, &fid);
    const AplNode *fn = &fast->nodes[fid];

    /* 2-train atop `x (f/ g) y` (dot product `A (+/ ×) B`, squared dist `A (+/ (×⍨ -)) B`!) */
    if (fn->kind == APL_N_TRAIN2) {
      const AplAst *oast = fast;
      AplExprId oid = fn->a;
      resolve_fn(ctx, &oast, &oid);
      const AplNode *ofn = &oast->nodes[oid];
      if (ofn->kind == APL_N_DERIVED1 &&
          (ofn->mod == APL_OP_REDUCE || ofn->mod == APL_OP_SCAN) &&
          oast->nodes[ofn->a].kind == APL_N_PRIM) {
        AplDag d;
        memset(&d, 0, sizeof d);
        int y = dag_build_expr(ctx, ast, n->c, &d);
        int x = dag_build_expr(ctx, ast, n->a, &d);
        int inner = dag_apply_dyad(ctx, fast, fn->b, x, y, &d);
        AplStatus st = APL_OK;
        if (inner >= 0) {
          if (ofn->mod == APL_OP_REDUCE)
            st = run_jit_reduce(ctx, oast->nodes[ofn->a].prim, &d, inner, out, handled);
          else
            st = run_jit_scan(ctx, oast->nodes[ofn->a].prim, &d, inner, out, handled);
        }
        dag_dispose(&d);
        if (*handled) return st;
      }
    }

    /* Dense 2D `A +.× B` inner product */
    if (fn->kind == APL_N_DERIVED2 && fn->mod == APL_OP_INNER &&
        fast->nodes[fn->a].kind == APL_N_PRIM && fast->nodes[fn->a].prim == APL_P_ADD &&
        fast->nodes[fn->b].kind == APL_N_PRIM && fast->nodes[fn->b].prim == APL_P_MUL) {
      AplArray ax, ay;
      if (apl_eval_ref(ctx, ast, n->c, &ay) == APL_OK) {
        if (apl_eval_ref(ctx, ast, n->a, &ax) == APL_OK) {
          AplStatus st = run_jit_matmul(ctx, &ax, &ay, out, handled);
          apl_release(&ax);
          apl_release(&ay);
          if (*handled) return st;
        } else {
          apl_release(&ay);
        }
      }
    }

    /* Rank-cell fused 2D row broadcast: `V (op⍤0 1) M` or `M (op⍤1 0) V` */
    if (fn->kind == APL_N_DERIVED2 && fn->mod == APL_OP_RANK) {
      const AplAst *last = fast; AplExprId lid = fn->a;
      resolve_fn(ctx, &last, &lid);
      const AplNode *lfn = &last->nodes[lid];
      if (lfn->kind == APL_N_PRIM) {
        AplArray rspec;
        if (apl_eval_ref(ctx, fast, fn->b, &rspec) == APL_OK) {
          int64_t lr = -99, rr = -99;
          if (rspec.count == 2) {
            lr = apl_read_i64_at(&rspec, (int64_t)apl_linear_to_offset(&rspec, 0));
            rr = apl_read_i64_at(&rspec, (int64_t)apl_linear_to_offset(&rspec, 1));
          } else if (rspec.count == 3) {
            lr = apl_read_i64_at(&rspec, (int64_t)apl_linear_to_offset(&rspec, 1));
            rr = apl_read_i64_at(&rspec, (int64_t)apl_linear_to_offset(&rspec, 2));
          }
          apl_release(&rspec);
          if ((lr == 0 && rr == 1) || (lr == 1 && rr == 0)) {
            AplArray ax, ay;
            if (apl_eval_ref(ctx, ast, n->c, &ay) == APL_OK) {
              if (apl_eval_ref(ctx, ast, n->a, &ax) == APL_OK) {
                AplStatus st = APL_OK;
                if (lr == 0 && rr == 1)
                  st = run_jit_rank_map2d(ctx, lfn->prim, &ax, &ay, true, out, handled);
                else
                  st = run_jit_rank_map2d(ctx, lfn->prim, &ay, &ax, false, out, handled);
                apl_release(&ax);
                apl_release(&ay);
                if (*handled) return st;
              } else {
                apl_release(&ay);
              }
            }
          }
        }
      }
    }

    /* Push-fused compress `mask / expr` (single pass, zero bool[] or expr[] temp!) */
    if (fn->kind == APL_N_PRIM && fn->prim == APL_P_COMPRESS) {
      AplDag d;
      memset(&d, 0, sizeof d);
      int v_id = dag_build_expr(ctx, ast, n->c, &d);
      int m_id = dag_build_expr(ctx, ast, n->a, &d);
      AplStatus st = APL_OK;
      if (v_id >= 0 && m_id >= 0)
        st = run_jit_compress(ctx, &d, m_id, v_id, out, handled);
      dag_dispose(&d);
      if (*handled) return st;
    }
  }

  /* Case 3: General fused pointwise map DAG (covers arbitrary `A + B × C`,
   * trains like `((⊢ + 1) × (⊢ - 1)) X`, `B × (A > 0)`, etc.). */
  {
    AplDag d;
    memset(&d, 0, sizeof d);
    int r = dag_build_expr(ctx, ast, id, &d);
    AplStatus st = APL_OK;
    if (r >= 0 && d.nnodes >= 2)
      st = run_jit_map(ctx, &d, r, out, handled);
    dag_dispose(&d);
    return st;
  }
}
