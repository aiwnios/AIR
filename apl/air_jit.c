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
  if (to_tier == 1) ctx->stats.t1_promos++;
  else if (to_tier >= 2) ctx->stats.t2_promos++;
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
  int64_t r0, r1, r2, r3;
  switch (prim) {
  case APL_P_ADD:
    if (__builtin_add_overflow(a->lo, b->lo, &r0) ||
        __builtin_add_overflow(a->hi, b->hi, &r1)) return false;
    *lo_out = r0; *hi_out = r1;
    return true;
  case APL_P_SUB:
    if (__builtin_sub_overflow(a->lo, b->hi, &r0) ||
        __builtin_sub_overflow(a->hi, b->lo, &r1)) return false;
    *lo_out = r0; *hi_out = r1;
    return true;
  case APL_P_MUL:
    if (__builtin_mul_overflow(a->lo, b->lo, &r0) ||
        __builtin_mul_overflow(a->lo, b->hi, &r1) ||
        __builtin_mul_overflow(a->hi, b->lo, &r2) ||
        __builtin_mul_overflow(a->hi, b->hi, &r3)) return false;
    {
      int64_t lo = r0, hi = r0;
      if (r1 < lo) lo = r1;
      if (r1 > hi) hi = r1;
      if (r2 < lo) lo = r2;
      if (r2 > hi) hi = r2;
      if (r3 < lo) lo = r3;
      if (r3 > hi) hi = r3;
      *lo_out = lo; *hi_out = hi;
      return true;
    }
  case APL_P_MIN:
    *lo_out = a->lo < b->lo ? a->lo : b->lo;
    *hi_out = a->hi < b->hi ? a->hi : b->hi;
    return true;
  case APL_P_MAX:
    *lo_out = a->lo > b->lo ? a->lo : b->lo;
    *hi_out = a->hi > b->hi ? a->hi : b->hi;
    return true;
  default:
    return false;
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

/* ---- Direct AirFunction builder ---- */

typedef struct {
  AirFunction f;
  uint8_t param_f64[6];
  uint8_t param_restrict[6];
} AirBuilder;

static void ab_init(AirBuilder *ab, unsigned argc) {
  memset(ab, 0, sizeof *ab);
  ab->f.vcap = 256;
  ab->f.v = (AirValue *)calloc(ab->f.vcap, sizeof(AirValue));
  ab->f.bcap = 16;
  ab->f.block = (AirBlock *)calloc(ab->f.bcap, sizeof(AirBlock));
  ab->f.varcap = 48;
  ab->f.vars = (AirVar *)calloc(ab->f.varcap, sizeof(AirVar));
  ab->f.argc = argc;
  ab->f.param_cap = argc;
  ab->f.param_f64 = ab->param_f64;
  ab->f.param_restrict = ab->param_restrict;
  ab->param_restrict[0] = 1; /* dst is always a freshly allocated disjoint buffer */
  ab->f.cir_frame_private = 1;
  ab->f.use_cfg_analysis = 1;
  ab->f.enable_unroll = 1;
  ab->f.x64_opt_flags = AIR_X64_OPT_REMAT | AIR_X64_OPT_VAR_HOME_REUSE |
                        AIR_X64_OPT_CMOV_COST | AIR_X64_OPT_STRICT_ALIAS |
                        AIR_X64_OPT_VECTOR_AA;
}

static void ab_dispose(AirBuilder *ab) {
  free(ab->f.v);
  free(ab->f.block);
  free(ab->f.vars);
  memset(ab, 0, sizeof *ab);
}

static unsigned ab_var(AirBuilder *ab, AirType ty) {
  if (ab->f.nvars == ab->f.varcap) {
    ab->f.varcap *= 2;
    ab->f.vars = (AirVar *)realloc(ab->f.vars, ab->f.varcap * sizeof(AirVar));
  }
  unsigned id = ab->f.nvars++;
  ab->f.vars[id] = (AirVar){.type = ty, .uses = 1};
  return id;
}

static unsigned ab_emit(AirBuilder *ab, AirOp op, AirType ty,
                        unsigned a, unsigned b, unsigned c,
                        int aux, uint64_t imm) {
  if (ab->f.nv == ab->f.vcap) {
    ab->f.vcap *= 2;
    ab->f.v = (AirValue *)realloc(ab->f.v, ab->f.vcap * sizeof(AirValue));
  }
  unsigned id = ab->f.nv++;
  ab->f.v[id] = (AirValue){
      .op = op, .type = ty, .a = a, .b = b, .c = c, .aux = aux, .imm = imm};
  return id;
}

static unsigned ab_imm_i64(AirBuilder *ab, int64_t v) {
  return ab_emit(ab, AIR_IMM, AIR_I64, 0, 0, 0, 0, (uint64_t)v);
}

static unsigned ab_imm_f64(AirBuilder *ab, double v) {
  uint64_t bits;
  memcpy(&bits, &v, 8);
  return ab_emit(ab, AIR_IMM, AIR_F64, 0, 0, 0, 0, bits);
}

static unsigned ab_vget(AirBuilder *ab, unsigned var_id) {
  ab->f.vars[var_id].uses++;
  return ab_emit(ab, AIR_VGET, ab->f.vars[var_id].type, 0, 0, 0, 0, var_id);
}

static unsigned ab_vset(AirBuilder *ab, unsigned var_id, unsigned val) {
  return ab_emit(ab, AIR_VSET, ab->f.vars[var_id].type, val, 0, 0, 0, var_id);
}

static unsigned ab_begin_block(AirBuilder *ab) {
  if (ab->f.nb == ab->f.bcap) {
    ab->f.bcap *= 2;
    ab->f.block = (AirBlock *)realloc(ab->f.block, ab->f.bcap * sizeof(AirBlock));
  }
  unsigned bid = ab->f.nb++;
  ab->f.block[bid] = (AirBlock){.start = ab->f.nv, .end = ab->f.nv, .exit = AIR_NEXT};
  return bid;
}

static void ab_seal(AirBuilder *ab, unsigned bid, AirExit exit, unsigned res,
                    unsigned target) {
  ab->f.block[bid].end = ab->f.nv;
  ab->f.block[bid].exit = exit;
  ab->f.block[bid].result = res;
  ab->f.block[bid].target = target;
}

static AirCc prim_to_air_cc(uint8_t prim) {
  switch (prim) {
  case APL_P_LT: return AIR_CC_SLT;
  case APL_P_LE: return AIR_CC_SLE;
  case APL_P_EQ: return AIR_CC_EQ;
  case APL_P_GE: return AIR_CC_SGE;
  case APL_P_GT: return AIR_CC_SGT;
  case APL_P_NE: return AIR_CC_NE;
  default:       return AIR_CC_EQ;
  }
}

static unsigned ab_to_f64(AirBuilder *ab, unsigned v, uint8_t from_elem) {
  if (from_elem == APL_F64) return v;
  return ab_emit(ab, AIR_I2F, AIR_F64, v, 0, 0, 0, 0);
}

/* Emit the entire fused DAG expression inside the current loop body block
 * at logical iteration index `idx_val`. Leaf pointers/strides are read from
 * entry-hoisted AirVars (never raw AIR_ARG across blocks). */
static unsigned ab_emit_dag(AirBuilder *ab, const AplDag *d, unsigned idx_val,
                            const unsigned *ptr_vars, const unsigned *stride_vars,
                            unsigned *node_vals) {
  for (uint8_t i = 0; i < d->nnodes; ++i) {
    const DagNode *n = &d->nodes[i];
    if (n->kind == D_LEAF) {
      uint8_t l = n->leaf_idx;
      unsigned base = ab_vget(ab, ptr_vars[l]);
      unsigned addr = base;
      if (!d->leaves[l].is_scalar) {
        unsigned st = ab_vget(ab, stride_vars[l]);
        unsigned off = ab_emit(ab, AIR_MUL, AIR_I64, idx_val, st, 0, 0, 0);
        addr = ab_emit(ab, AIR_ADD, AIR_I64, base, off, 0, 0, 0);
      }
      if (n->elem == APL_F64)
        node_vals[i] = ab_emit(ab, AIR_LOAD, AIR_F64, addr, 0, 0, 8 | 32, 0);
      else if (n->elem == APL_I64)
        node_vals[i] = ab_emit(ab, AIR_LOAD, AIR_I64, addr, 0, 0, 8, 0);
      else
        node_vals[i] = ab_emit(ab, AIR_LOAD, AIR_I64, addr, 0, 0, 1, 0);
    } else if (n->kind == D_MONAD) {
      const DagNode *ca = &d->nodes[n->a];
      unsigned va = node_vals[n->a];
      if (n->prim == APL_P_NOT) {
        unsigned one = ab_imm_i64(ab, 1);
        node_vals[i] = ab_emit(ab, AIR_XOR, AIR_I64, va, one, 0, 0, 0);
      } else if (n->elem == APL_F64) {
        unsigned fa = ab_to_f64(ab, va, ca->elem);
        if (n->prim == APL_P_ADD) node_vals[i] = fa;
        else if (n->prim == APL_P_SUB) node_vals[i] = ab_emit(ab, AIR_FNEG, AIR_F64, fa, 0, 0, 0, 0);
        else if (n->prim == APL_P_MOD) node_vals[i] = ab_emit(ab, AIR_FABS, AIR_F64, fa, 0, 0, 0, 0);
        else if (n->prim == APL_P_DIV) {
          unsigned one = ab_imm_f64(ab, 1.0);
          node_vals[i] = ab_emit(ab, AIR_FDIV, AIR_F64, one, fa, 0, 0, 0);
        }
      } else {
        if (n->prim == APL_P_ADD) node_vals[i] = va;
        else if (n->prim == APL_P_SUB) node_vals[i] = ab_emit(ab, AIR_NEG, AIR_I64, va, 0, 0, 0, 0);
        else if (n->prim == APL_P_MOD) {
          unsigned z = ab_imm_i64(ab, 0);
          unsigned neg = ab_emit(ab, AIR_NEG, AIR_I64, va, 0, 0, 0, 0);
          unsigned is_neg = ab_emit(ab, AIR_ICMP, AIR_I64, va, z, 0, AIR_CC_SLT, 0);
          node_vals[i] = ab_emit(ab, AIR_SELECT, AIR_I64, is_neg, neg, va, 0, 0);
        }
      }
    } else {
      const DagNode *ca = &d->nodes[n->a], *cb = &d->nodes[n->b];
      unsigned va = node_vals[n->a], vb = node_vals[n->b];
      bool is_cmp = (n->prim >= APL_P_LT && n->prim <= APL_P_NE);
      if (is_cmp) {
        AirCc cc = prim_to_air_cc(n->prim);
        if (ca->elem == APL_F64 || cb->elem == APL_F64) {
          unsigned fa = ab_to_f64(ab, va, ca->elem);
          unsigned fb = ab_to_f64(ab, vb, cb->elem);
          if (d->ct > 0.0) {
            /* Inline Dyalog ⎕CT tolerance: |a - b| <= ct * max(|a|, |b|). */
            unsigned sub = ab_emit(ab, AIR_FSUB, AIR_F64, fa, fb, 0, 0, 0);
            unsigned diff = ab_emit(ab, AIR_FABS, AIR_F64, sub, 0, 0, 0, 0);
            unsigned aa = ab_emit(ab, AIR_FABS, AIR_F64, fa, 0, 0, 0, 0);
            unsigned bb = ab_emit(ab, AIR_FABS, AIR_F64, fb, 0, 0, 0, 0);
            unsigned agb = ab_emit(ab, AIR_FCMP, AIR_I64, aa, bb, 0, AIR_CC_SGT, 0);
            unsigned scale = ab_emit(ab, AIR_SELECT, AIR_F64, agb, aa, bb, 0, 0);
            unsigned tol = ab_emit(ab, AIR_FMUL, AIR_F64, ab_imm_f64(ab, d->ct), scale, 0, 0, 0);
            unsigned eq = ab_emit(ab, AIR_FCMP, AIR_I64, diff, tol, 0, AIR_CC_SLE, 0);
            unsigned one = ab_imm_i64(ab, 1);
            if (n->prim == APL_P_EQ) {
              node_vals[i] = eq;
            } else if (n->prim == APL_P_NE) {
              node_vals[i] = ab_emit(ab, AIR_XOR, AIR_I64, eq, one, 0, 0, 0);
            } else if (n->prim == APL_P_LT || n->prim == APL_P_GT) {
              unsigned raw = ab_emit(ab, AIR_FCMP, AIR_I64, fa, fb, 0, cc, 0);
              unsigned neq = ab_emit(ab, AIR_XOR, AIR_I64, eq, one, 0, 0, 0);
              node_vals[i] = ab_emit(ab, AIR_AND, AIR_I64, raw, neq, 0, 0, 0);
            } else {
              unsigned raw = ab_emit(ab, AIR_FCMP, AIR_I64, fa, fb, 0, cc, 0);
              node_vals[i] = ab_emit(ab, AIR_OR, AIR_I64, raw, eq, 0, 0, 0);
            }
          } else {
            node_vals[i] = ab_emit(ab, AIR_FCMP, AIR_I64, fa, fb, 0, cc, 0);
          }
        } else {
          node_vals[i] = ab_emit(ab, AIR_ICMP, AIR_I64, va, vb, 0, cc, 0);
        }
      } else if (n->prim == APL_P_AND) {
        node_vals[i] = ab_emit(ab, AIR_AND, AIR_I64, va, vb, 0, 0, 0);
      } else if (n->prim == APL_P_OR) {
        node_vals[i] = ab_emit(ab, AIR_OR, AIR_I64, va, vb, 0, 0, 0);
      } else if (n->elem == APL_F64) {
        unsigned fa = ab_to_f64(ab, va, ca->elem);
        unsigned fb = ab_to_f64(ab, vb, cb->elem);
        if (n->prim == APL_P_ADD)      node_vals[i] = ab_emit(ab, AIR_FADD, AIR_F64, fa, fb, 0, 0, 0);
        else if (n->prim == APL_P_SUB) node_vals[i] = ab_emit(ab, AIR_FSUB, AIR_F64, fa, fb, 0, 0, 0);
        else if (n->prim == APL_P_MUL) node_vals[i] = ab_emit(ab, AIR_FMUL, AIR_F64, fa, fb, 0, 0, 0);
        else if (n->prim == APL_P_DIV) node_vals[i] = ab_emit(ab, AIR_FDIV, AIR_F64, fa, fb, 0, 0, 0);
        else if (n->prim == APL_P_MIN || n->prim == APL_P_MAX) {
          AirCc cc = (n->prim == APL_P_MIN) ? AIR_CC_SLT : AIR_CC_SGT;
          unsigned cmp = ab_emit(ab, AIR_FCMP, AIR_I64, fa, fb, 0, cc, 0);
          node_vals[i] = ab_emit(ab, AIR_SELECT, AIR_F64, cmp, fa, fb, 0, 0);
        }
      } else {
        if (n->prim == APL_P_ADD)      node_vals[i] = ab_emit(ab, AIR_ADD, AIR_I64, va, vb, 0, 0, 0);
        else if (n->prim == APL_P_SUB) node_vals[i] = ab_emit(ab, AIR_SUB, AIR_I64, va, vb, 0, 0, 0);
        else if (n->prim == APL_P_MUL) node_vals[i] = ab_emit(ab, AIR_MUL, AIR_I64, va, vb, 0, 0, 0);
        else if (n->prim == APL_P_MIN || n->prim == APL_P_MAX) {
          AirCc cc = (n->prim == APL_P_MIN) ? AIR_CC_SLT : AIR_CC_SGT;
          unsigned cmp = ab_emit(ab, AIR_ICMP, AIR_I64, va, vb, 0, cc, 0);
          node_vals[i] = ab_emit(ab, AIR_SELECT, AIR_I64, cmp, va, vb, 0, 0);
        }
      }
    }
  }
  return node_vals[d->nnodes - 1];
}

/* Emit block-0 parameter hoisting: dst, n, and each leaf's (ptr, stride). */
static void ab_hoist_dag_params(AirBuilder *ab, const AplDag *d,
                                unsigned *dst_var, unsigned *n_var,
                                unsigned *ptr_vars, unsigned *stride_vars) {
  unsigned a_dst = ab_emit(ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 0);
  unsigned a_ptrs = ab_emit(ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 1);
  unsigned a_strides = ab_emit(ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 2);
  unsigned a_n = ab_emit(ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 3);
  *dst_var = ab_var(ab, AIR_I64);
  *n_var = ab_var(ab, AIR_I64);
  ab_vset(ab, *dst_var, a_dst);
  ab_vset(ab, *n_var, a_n);
  for (uint8_t l = 0; l < d->nleaves; ++l) {
    unsigned off = ab_imm_i64(ab, (int64_t)l * 8);
    unsigned pa = l ? ab_emit(ab, AIR_ADD, AIR_I64, a_ptrs, off, 0, 0, 0) : a_ptrs;
    unsigned pv = ab_emit(ab, AIR_LOAD, AIR_I64, pa, 0, 0, 8, 0);
    ptr_vars[l] = ab_var(ab, AIR_I64);
    ab_vset(ab, ptr_vars[l], pv);
    if (!d->leaves[l].is_scalar) {
      unsigned sa = l ? ab_emit(ab, AIR_ADD, AIR_I64, a_strides, off, 0, 0, 0) : a_strides;
      unsigned sv = ab_emit(ab, AIR_LOAD, AIR_I64, sa, 0, 0, 8, 0);
      stride_vars[l] = ab_var(ab, AIR_I64);
      ab_vset(ab, stride_vars[l], sv);
    }
  }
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

  /* Tap directly into AIR's multi-tier JIT (T0 baseline -> T1 fast sched + SSA
   * -> T2 hot PGO + e-graph). Small kernels start at ultra-fast T0 and promote
   * on countdown; large workloads (>= 4096 elems) promote straight to T2! */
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
    air_tier_config_set_t0_threshold(&cfg, 2);
    air_tier_config_set_t1_threshold(&cfg, 6);
    air_tier_config_set_direct_patch(&cfg, 1);
    /* Disable VPlan inside pre-vectorized APL kernels (which already emit
     * direct register-SSA AIR_V128 loops) to keep T1/T2 compile ultra-fast. */
    air_tier_config_set_vectorize_loops(&cfg, -1);

    AirTierEntry *te = air_tier_compile_ex(tgt, &ab->f, NULL, 0,
                                           &cfg, sizeof cfg, &host, sizeof host,
                                           &err);
    if (te) {
      ctx->stats.t0_compiles++;
      if (work_elems >= 4096u) {
        (void)air_tier_promote(te, 2);
      }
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
    if (work_elems >= 4096u && air_tier_entry_level(ce->tier_entry) < 2)
      (void)air_tier_promote(ce->tier_entry, 2);
    ce->code_rx = air_tier_entry_code(ce->tier_entry);
  }
  return (AplKernelFn)(uintptr_t)ce->code_rx;
}

static AplKernelFn compile_and_cache(AplCtx *ctx, AirBuilder *ab,
                                     const uint8_t *key, uint32_t klen,
                                     uint64_t khash, uint8_t kkind) {
  return compile_and_cache_ex(ctx, ab, key, klen, khash, kkind, 0);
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
                                  uint8_t target_elem, const unsigned *ptr_vars,
                                  unsigned *splat_vars) {
  for (uint8_t l = 0; l < d->nleaves; ++l) {
    splat_vars[l] = 0;
    if (!d->leaves[l].is_scalar) continue;
    unsigned addr = ab_vget(ab, ptr_vars[l]);
    uint8_t le = d->leaves[l].elem;
    unsigned sv;
    if (le == APL_F64)
      sv = ab_emit(ab, AIR_LOAD, AIR_F64, addr, 0, 0, 8 | 32, 0);
    else if (le == APL_I64)
      sv = ab_emit(ab, AIR_LOAD, AIR_I64, addr, 0, 0, 8, 0);
    else
      sv = ab_emit(ab, AIR_LOAD, AIR_I64, addr, 0, 0, 1, 0);
    if (target_elem == APL_F64 && le != APL_F64)
      sv = ab_to_f64(ab, sv, le);
    unsigned vec = ab_emit(ab, AIR_V128_SPLAT_RR, AIR_V128, sv, 0, 0, 0, 8);
    splat_vars[l] = ab_var(ab, AIR_V128);
    ab_vset(ab, splat_vars[l], vec);
  }
}

static unsigned ab_emit_dag_v128(AirBuilder *ab, const AplDag *d,
                                 uint8_t target_elem, unsigned byte_off,
                                 const unsigned *ptr_vars,
                                 const unsigned *splat_vars,
                                 unsigned *node_vals) {
  for (uint8_t i = 0; i < d->nnodes; ++i) {
    const DagNode *n = &d->nodes[i];
    if (n->kind == D_LEAF) {
      uint8_t l = n->leaf_idx;
      if (d->leaves[l].is_scalar) {
        node_vals[i] = ab_vget(ab, splat_vars[l]);
      } else {
        unsigned base = ab_vget(ab, ptr_vars[l]);
        unsigned addr = ab_emit(ab, AIR_ADD, AIR_I64, base, byte_off, 0, 0, 0);
        node_vals[i] = ab_emit(ab, AIR_V128_LOAD, AIR_V128, addr, 0, 0, 0, 0);
      }
    } else if (n->kind == D_MONAD) {
      unsigned va = node_vals[n->a];
      if (n->prim == APL_P_ADD) {
        node_vals[i] = va;
      } else if (target_elem == APL_F64 && n->prim == APL_P_SUB) {
        /* Exact IEEE-754 sign-bit flip via packed XOR with -0.0 mask. */
        unsigned sm = ab_emit(ab, AIR_IMM, AIR_I64, 0, 0, 0, 0, UINT64_C(0x8000000000000000));
        unsigned sv = ab_emit(ab, AIR_V128_SPLAT_RR, AIR_V128, sm, 0, 0, 0, 8);
        node_vals[i] = ab_emit(ab, AIR_V128_LANE_RR, AIR_V128, va, sv, 0, AIR_LANE_XOR, 8);
      } else if (target_elem == APL_F64 && n->prim == APL_P_MOD) {
        unsigned am = ab_emit(ab, AIR_IMM, AIR_I64, 0, 0, 0, 0, UINT64_C(0x7FFFFFFFFFFFFFFF));
        unsigned av = ab_emit(ab, AIR_V128_SPLAT_RR, AIR_V128, am, 0, 0, 0, 8);
        node_vals[i] = ab_emit(ab, AIR_V128_LANE_RR, AIR_V128, va, av, 0, AIR_LANE_AND, 8);
      } else if (target_elem == APL_F64 && n->prim == APL_P_DIV) {
        unsigned one = ab_imm_f64(ab, 1.0);
        unsigned ov = ab_emit(ab, AIR_V128_SPLAT_RR, AIR_V128, one, 0, 0, 0, 8);
        node_vals[i] = ab_emit(ab, AIR_V128_LANE_RR, AIR_V128, ov, va, 0, AIR_LANE_FDIV, 8);
      } else {
        unsigned z = ab_imm_i64(ab, 0);
        unsigned zv = ab_emit(ab, AIR_V128_SPLAT_RR, AIR_V128, z, 0, 0, 0, 8);
        node_vals[i] = ab_emit(ab, AIR_V128_LANE_RR, AIR_V128, zv, va, 0, AIR_LANE_SUB, 8);
      }
    } else {
      int lop = prim_to_v128_dyad_op(n->prim, target_elem);
      node_vals[i] = ab_emit(ab, AIR_V128_LANE_RR, AIR_V128,
                             node_vals[n->a], node_vals[n->b], 0, lop, 8);
    }
  }
  return node_vals[d->nnodes - 1];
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
    AirBuilder ab;
    ab_init(&ab, 4);
    unsigned b_ent = ab_begin_block(&ab);
    unsigned dst_var, n_var, ptr_vars[DAG_MAX_LEAVES], stride_vars[DAG_MAX_LEAVES];
    ab_hoist_dag_params(&ab, d, &dst_var, &n_var, ptr_vars, stride_vars);
    unsigned i_var = ab_var(&ab, AIR_I64);
    ab_vset(&ab, i_var, ab_imm_i64(&ab, 0));

    if (use_v128) {
      unsigned splat_vars[DAG_MAX_LEAVES];
      ab_hoist_v128_scalars(&ab, d, out_elem, ptr_vars, splat_vars);
      unsigned nvec_var = ab_var(&ab, AIR_I64);
      unsigned nv0 = ab_vget(&ab, n_var);
      unsigned nvec = ab_emit(&ab, AIR_AND, AIR_I64, nv0, ab_imm_i64(&ab, -2), 0, 0, 0);
      ab_vset(&ab, nvec_var, nvec);
      ab_seal(&ab, b_ent, AIR_NEXT, 0, 0);

      /* 2-wide V128 main loop: i = 0, 2, ..., (n & ~1) - 2 */
      unsigned b_vhead = ab_begin_block(&ab);
      unsigned vmore = ab_emit(&ab, AIR_ICMP, AIR_I64, ab_vget(&ab, i_var),
                               ab_vget(&ab, nvec_var), 0, AIR_CC_ULT, 0);
      ab_seal(&ab, b_vhead, AIR_JNZ, vmore, 0);

      /* Scalar tail header (handles odd trailing element when n is odd). */
      unsigned b_thead = ab_begin_block(&ab);
      unsigned tmore = ab_emit(&ab, AIR_ICMP, AIR_I64, ab_vget(&ab, i_var),
                               ab_vget(&ab, n_var), 0, AIR_CC_ULT, 0);
      ab_seal(&ab, b_thead, AIR_JNZ, tmore, 0);

      unsigned b_exit = ab_begin_block(&ab);
      ab_seal(&ab, b_exit, AIR_RET, ab_imm_i64(&ab, 0), 0);

      unsigned b_vbody = ab_begin_block(&ab);
      unsigned iv = ab_vget(&ab, i_var);
      unsigned boff = ab_emit(&ab, AIR_SHL, AIR_I64, iv, ab_imm_i64(&ab, 3), 0, 0, 0);
      unsigned vnodes[DAG_MAX_NODES];
      (void)ab_emit_dag_v128(&ab, d, out_elem, boff, ptr_vars, splat_vars, vnodes);
      unsigned daddr = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, dst_var), boff, 0, 0, 0);
      ab_emit(&ab, AIR_V128_STORE, AIR_I64, daddr, vnodes[root_id], 0, 0, 0);
      ab_vset(&ab, i_var, ab_emit(&ab, AIR_ADD, AIR_I64, iv, ab_imm_i64(&ab, 2), 0, 0, 0));
      ab_seal(&ab, b_vbody, AIR_JMP, 0, b_vhead);

      unsigned b_tbody = ab_begin_block(&ab);
      unsigned it = ab_vget(&ab, i_var);
      unsigned snodes[DAG_MAX_NODES];
      (void)ab_emit_dag(&ab, d, it, ptr_vars, stride_vars, snodes);
      unsigned toff = ab_emit(&ab, AIR_SHL, AIR_I64, it, ab_imm_i64(&ab, 3), 0, 0, 0);
      unsigned tda = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, dst_var), toff, 0, 0, 0);
      int st_aux = (out_elem == APL_F64) ? (8 | 32) : 8;
      ab_emit(&ab, AIR_STORE, out_elem == APL_F64 ? AIR_F64 : AIR_I64,
              tda, snodes[root_id], 0, st_aux, 0);
      ab_vset(&ab, i_var, ab_emit(&ab, AIR_ADD, AIR_I64, it, ab_imm_i64(&ab, 1), 0, 0, 0));
      ab_seal(&ab, b_tbody, AIR_JMP, 0, b_thead);

      ab.f.block[b_vhead].target = b_vbody;
      ab.f.block[b_thead].target = b_tbody;
    } else {
      ab_seal(&ab, b_ent, AIR_NEXT, 0, 0);

      unsigned b_head = ab_begin_block(&ab);
      unsigned iv = ab_vget(&ab, i_var);
      unsigned nv = ab_vget(&ab, n_var);
      unsigned more = ab_emit(&ab, AIR_ICMP, AIR_I64, iv, nv, 0, AIR_CC_ULT, 0);
      ab_seal(&ab, b_head, AIR_JNZ, more, 2);

      unsigned b_exit = ab_begin_block(&ab);
      unsigned ok0 = ab_imm_i64(&ab, 0);
      ab_seal(&ab, b_exit, AIR_RET, ok0, 0);

      unsigned b_body = ab_begin_block(&ab);
      unsigned ib = ab_vget(&ab, i_var);
      unsigned node_vals[DAG_MAX_NODES];
      (void)ab_emit_dag(&ab, d, ib, ptr_vars, stride_vars, node_vals);
      unsigned res = node_vals[root_id];
      unsigned dst = ab_vget(&ab, dst_var);
      size_t esz = apl_elem_size(out_elem);
      unsigned off = (esz == 1) ? ib
                   : ab_emit(&ab, AIR_MUL, AIR_I64, ib, ab_imm_i64(&ab, (int64_t)esz), 0, 0, 0);
      unsigned da = ab_emit(&ab, AIR_ADD, AIR_I64, dst, off, 0, 0, 0);
      int st_aux = (out_elem == APL_F64) ? (8 | 32) : (out_elem == APL_I64 ? 8 : 1);
      ab_emit(&ab, AIR_STORE, out_elem == APL_F64 ? AIR_F64 : AIR_I64, da, res, 0, st_aux, 0);
      unsigned next_i = ab_emit(&ab, AIR_ADD, AIR_I64, ib, ab_imm_i64(&ab, 1), 0, 0, 0);
      ab_vset(&ab, i_var, next_i);
      ab_seal(&ab, b_body, AIR_JMP, 0, b_head);
      ab.f.block[b_head].target = b_body;
    }

    fn = compile_and_cache_ex(ctx, &ab, key, klen, kh, KERN_MAP, d->count);
    ab_dispose(&ab);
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
    if (rprim == APL_P_ADD) return ab_emit(ab, AIR_FADD, AIR_F64, lhs, rhs, 0, 0, 0);
    if (rprim == APL_P_SUB) return ab_emit(ab, AIR_FSUB, AIR_F64, lhs, rhs, 0, 0, 0);
    if (rprim == APL_P_MUL) return ab_emit(ab, AIR_FMUL, AIR_F64, lhs, rhs, 0, 0, 0);
    AirCc cc = (rprim == APL_P_MIN) ? AIR_CC_SLT : AIR_CC_SGT;
    unsigned cmp = ab_emit(ab, AIR_FCMP, AIR_I64, lhs, rhs, 0, cc, 0);
    return ab_emit(ab, AIR_SELECT, AIR_F64, cmp, lhs, rhs, 0, 0);
  }
  if (rprim == APL_P_ADD) return ab_emit(ab, AIR_ADD, AIR_I64, lhs, rhs, 0, 0, 0);
  if (rprim == APL_P_SUB) return ab_emit(ab, AIR_SUB, AIR_I64, lhs, rhs, 0, 0, 0);
  if (rprim == APL_P_MUL) return ab_emit(ab, AIR_MUL, AIR_I64, lhs, rhs, 0, 0, 0);
  AirCc cc = (rprim == APL_P_MIN) ? AIR_CC_SLT : AIR_CC_SGT;
  unsigned cmp = ab_emit(ab, AIR_ICMP, AIR_I64, lhs, rhs, 0, cc, 0);
  return ab_emit(ab, AIR_SELECT, AIR_I64, cmp, lhs, rhs, 0, 0);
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
    AirBuilder ab;
    ab_init(&ab, 4);
    AirType aty = (out_elem == APL_F64) ? AIR_F64 : AIR_I64;
    if (use_v128) {
      /* Reserve 16-byte private frame scratch for horizontal 2-lane merge. */
      ab.f.frame_size = 16;
      unsigned b_ent = ab_begin_block(&ab);
      unsigned dst_var, n_var, ptr_vars[DAG_MAX_LEAVES], stride_vars[DAG_MAX_LEAVES];
      ab_hoist_dag_params(&ab, d, &dst_var, &n_var, ptr_vars, stride_vars);
      unsigned splat_vars[DAG_MAX_LEAVES];
      ab_hoist_v128_scalars(&ab, d, out_elem, ptr_vars, splat_vars);
      unsigned i_var = ab_var(&ab, AIR_I64);
      unsigned nvec_var = ab_var(&ab, AIR_I64);
      unsigned vacc_var = ab_var(&ab, AIR_V128);
      unsigned acc_var = ab_var(&ab, aty);

      unsigned nv0 = ab_vget(&ab, n_var);
      ab_vset(&ab, nvec_var, ab_emit(&ab, AIR_AND, AIR_I64, nv0, ab_imm_i64(&ab, -2), 0, 0, 0));
      unsigned vnodes0[DAG_MAX_NODES];
      (void)ab_emit_dag_v128(&ab, d, out_elem, ab_imm_i64(&ab, 0), ptr_vars, splat_vars, vnodes0);
      ab_vset(&ab, vacc_var, vnodes0[root_id]);
      ab_vset(&ab, i_var, ab_imm_i64(&ab, 2));
      ab_seal(&ab, b_ent, AIR_NEXT, 0, 0);

      unsigned b_vhead = ab_begin_block(&ab);
      unsigned vmore = ab_emit(&ab, AIR_ICMP, AIR_I64, ab_vget(&ab, i_var),
                               ab_vget(&ab, nvec_var), 0, AIR_CC_ULT, 0);
      ab_seal(&ab, b_vhead, AIR_JNZ, vmore, 0);

      /* Horizontal 2-lane merge via 16-byte private frame cell, then odd tail. */
      unsigned b_hmerge = ab_begin_block(&ab);
      unsigned faddr = ab_emit(&ab, AIR_FRAME_ADDR, AIR_I64, 0, 0, 0, 0, (uint64_t)(int64_t)-16);
      ab_emit(&ab, AIR_V128_STORE, AIR_I64, faddr, ab_vget(&ab, vacc_var), 0, 0, 0);
      int ld_aux = (out_elem == APL_F64) ? (8 | 32) : 8;
      unsigned lane0 = ab_emit(&ab, AIR_LOAD, aty, faddr, 0, 0, ld_aux, 0);
      unsigned faddr8 = ab_emit(&ab, AIR_ADD, AIR_I64, faddr, ab_imm_i64(&ab, 8), 0, 0, 0);
      unsigned lane1 = ab_emit(&ab, AIR_LOAD, aty, faddr8, 0, 0, ld_aux, 0);
      ab_vset(&ab, acc_var, ab_emit_reduce_step(&ab, rprim, out_elem, lane0, lane1));
      ab_seal(&ab, b_hmerge, AIR_NEXT, 0, 0);

      unsigned b_thead = ab_begin_block(&ab);
      unsigned tmore = ab_emit(&ab, AIR_ICMP, AIR_I64, ab_vget(&ab, i_var),
                               ab_vget(&ab, n_var), 0, AIR_CC_ULT, 0);
      ab_seal(&ab, b_thead, AIR_JNZ, tmore, 0);

      unsigned b_exit = ab_begin_block(&ab);
      ab_emit(&ab, AIR_STORE, aty, ab_vget(&ab, dst_var), ab_vget(&ab, acc_var),
              0, ld_aux, 0);
      ab_seal(&ab, b_exit, AIR_RET, ab_imm_i64(&ab, 0), 0);

      unsigned b_vbody = ab_begin_block(&ab);
      unsigned iv = ab_vget(&ab, i_var);
      unsigned boff = ab_emit(&ab, AIR_SHL, AIR_I64, iv, ab_imm_i64(&ab, 3), 0, 0, 0);
      unsigned vnodes[DAG_MAX_NODES];
      (void)ab_emit_dag_v128(&ab, d, out_elem, boff, ptr_vars, splat_vars, vnodes);
      unsigned next_v = ab_emit(&ab, AIR_V128_LANE_RR, AIR_V128,
                                ab_vget(&ab, vacc_var), vnodes[root_id], 0, rlop, 8);
      ab_vset(&ab, vacc_var, next_v);
      ab_vset(&ab, i_var, ab_emit(&ab, AIR_ADD, AIR_I64, iv, ab_imm_i64(&ab, 2), 0, 0, 0));
      ab_seal(&ab, b_vbody, AIR_JMP, 0, b_vhead);

      unsigned b_tbody = ab_begin_block(&ab);
      unsigned it = ab_vget(&ab, i_var);
      unsigned snodes[DAG_MAX_NODES];
      (void)ab_emit_dag(&ab, d, it, ptr_vars, stride_vars, snodes);
      ab_vset(&ab, acc_var, ab_emit_reduce_step(&ab, rprim, out_elem,
                                                ab_vget(&ab, acc_var), snodes[root_id]));
      ab_vset(&ab, i_var, ab_emit(&ab, AIR_ADD, AIR_I64, it, ab_imm_i64(&ab, 1), 0, 0, 0));
      ab_seal(&ab, b_tbody, AIR_JMP, 0, b_thead);

      ab.f.block[b_vhead].target = b_vbody;
      ab.f.block[b_thead].target = b_tbody;
    } else {
      unsigned b_ent = ab_begin_block(&ab);
      unsigned dst_var, n_var, ptr_vars[DAG_MAX_LEAVES], stride_vars[DAG_MAX_LEAVES];
      ab_hoist_dag_params(&ab, d, &dst_var, &n_var, ptr_vars, stride_vars);
      unsigned i_var = ab_var(&ab, AIR_I64);
      unsigned acc_var = ab_var(&ab, aty);

      /* Initialize accumulator from the boundary element (index n-1 for strict
       * right-fold, index 0 for fast forward fold) to avoid spurious +0/-0. */
      unsigned nv0 = ab_vget(&ab, n_var);
      unsigned init_idx = forward ? ab_imm_i64(&ab, 0)
                                  : ab_emit(&ab, AIR_SUB, AIR_I64, nv0, ab_imm_i64(&ab, 1), 0, 0, 0);
      unsigned node_vals0[DAG_MAX_NODES];
      (void)ab_emit_dag(&ab, d, init_idx, ptr_vars, stride_vars, node_vals0);
      unsigned init_val = node_vals0[root_id];
      if (out_elem == APL_F64 && rn->elem != APL_F64)
        init_val = ab_to_f64(&ab, init_val, rn->elem);
      ab_vset(&ab, acc_var, init_val);
      unsigned start_i = forward ? ab_imm_i64(&ab, 1)
                                 : ab_emit(&ab, AIR_SUB, AIR_I64, nv0, ab_imm_i64(&ab, 1), 0, 0, 0);
      ab_vset(&ab, i_var, start_i);
      ab_seal(&ab, b_ent, AIR_NEXT, 0, 0);

      unsigned b_head = ab_begin_block(&ab);
      unsigned iv = ab_vget(&ab, i_var);
      unsigned cond = forward
          ? ab_emit(&ab, AIR_ICMP, AIR_I64, iv, ab_vget(&ab, n_var), 0, AIR_CC_ULT, 0)
          : ab_emit(&ab, AIR_ICMP, AIR_I64, iv, ab_imm_i64(&ab, 0), 0, AIR_CC_SGT, 0);
      ab_seal(&ab, b_head, AIR_JNZ, cond, 3);

      unsigned b_exit = ab_begin_block(&ab);
      unsigned dst = ab_vget(&ab, dst_var);
      unsigned final_acc = ab_vget(&ab, acc_var);
      ab_emit(&ab, AIR_STORE, aty, dst, final_acc, 0, out_elem == APL_F64 ? (8 | 32) : 8, 0);
      ab_seal(&ab, b_exit, AIR_RET, ab_imm_i64(&ab, 0), 0);

      unsigned b_body = ab_begin_block(&ab);
      unsigned ib = ab_vget(&ab, i_var);
      unsigned idx_use = forward ? ib : ab_emit(&ab, AIR_SUB, AIR_I64, ib, ab_imm_i64(&ab, 1), 0, 0, 0);
      unsigned node_vals[DAG_MAX_NODES];
      (void)ab_emit_dag(&ab, d, idx_use, ptr_vars, stride_vars, node_vals);
      unsigned elem_v = node_vals[root_id];
      if (out_elem == APL_F64 && rn->elem != APL_F64)
        elem_v = ab_to_f64(&ab, elem_v, rn->elem);
      unsigned cur_acc = ab_vget(&ab, acc_var);
      /* Right-fold combines `elem op acc`; forward fold combines `acc op elem`. */
      unsigned new_acc = forward
          ? ab_emit_reduce_step(&ab, rprim, out_elem, cur_acc, elem_v)
          : ab_emit_reduce_step(&ab, rprim, out_elem, elem_v, cur_acc);
      ab_vset(&ab, acc_var, new_acc);
      unsigned next_i = forward
          ? ab_emit(&ab, AIR_ADD, AIR_I64, ib, ab_imm_i64(&ab, 1), 0, 0, 0)
          : idx_use;
      ab_vset(&ab, i_var, next_i);
      ab_seal(&ab, b_body, AIR_JMP, 0, b_head);
      ab.f.block[b_head].target = b_body;
    }

    fn = compile_and_cache_ex(ctx, &ab, key, klen, kh, KERN_REDUCE, d->count);
    ab_dispose(&ab);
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
    AirBuilder ab;
    ab_init(&ab, 4);
    AirType aty = (out_elem == APL_F64) ? AIR_F64 : AIR_I64;
    int st_aux = (out_elem == APL_F64) ? (8 | 32) : 8;
    unsigned b_ent = ab_begin_block(&ab);
    unsigned dst_var, n_var, ptr_vars[DAG_MAX_LEAVES], stride_vars[DAG_MAX_LEAVES];
    ab_hoist_dag_params(&ab, d, &dst_var, &n_var, ptr_vars, stride_vars);
    unsigned i_var = ab_var(&ab, AIR_I64);
    unsigned acc_var = ab_var(&ab, aty);

    unsigned node_vals0[DAG_MAX_NODES];
    (void)ab_emit_dag(&ab, d, ab_imm_i64(&ab, 0), ptr_vars, stride_vars, node_vals0);
    unsigned v0 = node_vals0[root_id];
    if (out_elem == APL_F64 && rn->elem != APL_F64) v0 = ab_to_f64(&ab, v0, rn->elem);
    ab_emit(&ab, AIR_STORE, aty, ab_vget(&ab, dst_var), v0, 0, st_aux, 0);
    ab_vset(&ab, acc_var, v0);
    ab_vset(&ab, i_var, ab_imm_i64(&ab, 1));
    ab_seal(&ab, b_ent, AIR_NEXT, 0, 0);

    unsigned b_head = ab_begin_block(&ab);
    unsigned iv = ab_vget(&ab, i_var);
    unsigned more = ab_emit(&ab, AIR_ICMP, AIR_I64, iv, ab_vget(&ab, n_var), 0, AIR_CC_ULT, 0);
    ab_seal(&ab, b_head, AIR_JNZ, more, 3);

    unsigned b_exit = ab_begin_block(&ab);
    ab_seal(&ab, b_exit, AIR_RET, ab_imm_i64(&ab, 0), 0);

    unsigned b_body = ab_begin_block(&ab);
    unsigned ib = ab_vget(&ab, i_var);
    unsigned node_vals[DAG_MAX_NODES];
    (void)ab_emit_dag(&ab, d, ib, ptr_vars, stride_vars, node_vals);
    unsigned ev = node_vals[root_id];
    if (out_elem == APL_F64 && rn->elem != APL_F64) ev = ab_to_f64(&ab, ev, rn->elem);
    unsigned na = ab_emit_reduce_step(&ab, sprim, out_elem, ab_vget(&ab, acc_var), ev);
    ab_vset(&ab, acc_var, na);
    unsigned off = ab_emit(&ab, AIR_MUL, AIR_I64, ib, ab_imm_i64(&ab, 8), 0, 0, 0);
    unsigned da = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, dst_var), off, 0, 0, 0);
    ab_emit(&ab, AIR_STORE, aty, da, na, 0, st_aux, 0);
    ab_vset(&ab, i_var, ab_emit(&ab, AIR_ADD, AIR_I64, ib, ab_imm_i64(&ab, 1), 0, 0, 0));
    ab_seal(&ab, b_body, AIR_JMP, 0, b_head);
    ab.f.block[b_head].target = b_body;

    fn = compile_and_cache_ex(ctx, &ab, key, klen, kh, KERN_SCAN, d->count);
    ab_dispose(&ab);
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
    AirBuilder ab;
    ab_init(&ab, 4);
    unsigned b_ent = ab_begin_block(&ab);
    unsigned dst_var, n_var, ptr_vars[DAG_MAX_LEAVES], stride_vars[DAG_MAX_LEAVES];
    ab_hoist_dag_params(&ab, d, &dst_var, &n_var, ptr_vars, stride_vars);
    unsigned i_var = ab_var(&ab, AIR_I64);
    unsigned w_var = ab_var(&ab, AIR_I64);
    ab_vset(&ab, i_var, ab_imm_i64(&ab, 0));
    ab_vset(&ab, w_var, ab_imm_i64(&ab, 0));
    ab_seal(&ab, b_ent, AIR_NEXT, 0, 0);

    unsigned b_head = ab_begin_block(&ab);
    unsigned iv = ab_vget(&ab, i_var);
    unsigned more = ab_emit(&ab, AIR_ICMP, AIR_I64, iv, ab_vget(&ab, n_var), 0, AIR_CC_ULT, 0);
    ab_seal(&ab, b_head, AIR_JNZ, more, 3);

    unsigned b_exit = ab_begin_block(&ab);
    ab_seal(&ab, b_exit, AIR_RET, ab_vget(&ab, w_var), 0);

    /* Body: evaluate predicate and value, write to dst[w] unconditionally into
     * an upper-bound buffer (capacity = n) and bump w += pred (branchless!). */
    unsigned b_body = ab_begin_block(&ab);
    unsigned ib = ab_vget(&ab, i_var);
    unsigned node_vals[DAG_MAX_NODES];
    (void)ab_emit_dag(&ab, d, ib, ptr_vars, stride_vars, node_vals);
    unsigned pred = node_vals[mask_id];
    unsigned val = node_vals[val_id];
    unsigned wv = ab_vget(&ab, w_var);
    size_t esz = apl_elem_size(out_elem);
    unsigned off = (esz == 1) ? wv
                 : ab_emit(&ab, AIR_MUL, AIR_I64, wv, ab_imm_i64(&ab, (int64_t)esz), 0, 0, 0);
    unsigned da = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, dst_var), off, 0, 0, 0);
    int st_aux = (out_elem == APL_F64) ? (8 | 32) : (out_elem == APL_I64 ? 8 : 1);
    ab_emit(&ab, AIR_STORE, out_elem == APL_F64 ? AIR_F64 : AIR_I64, da, val, 0, st_aux, 0);
    ab_vset(&ab, w_var, ab_emit(&ab, AIR_ADD, AIR_I64, wv, pred, 0, 0, 0));
    ab_vset(&ab, i_var, ab_emit(&ab, AIR_ADD, AIR_I64, ib, ab_imm_i64(&ab, 1), 0, 0, 0));
    ab_seal(&ab, b_body, AIR_JMP, 0, b_head);
    ab.f.block[b_head].target = b_body;

    fn = compile_and_cache_ex(ctx, &ab, key, klen, kh, KERN_COMPRESS, d->count);
    ab_dispose(&ab);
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
    int64_t r0, r1, r2, r3;
    if (__builtin_mul_overflow(a->owner->lo, b->owner->lo, &r0) ||
        __builtin_mul_overflow(a->owner->lo, b->owner->hi, &r1) ||
        __builtin_mul_overflow(a->owner->hi, b->owner->lo, &r2) ||
        __builtin_mul_overflow(a->owner->hi, b->owner->hi, &r3))
      return APL_OK;
    int64_t pmax = 0;
    int64_t rs[4] = {r0, r1, r2, r3};
    for (int t = 0; t < 4; ++t) {
      int64_t av = rs[t] == INT64_MIN ? INT64_MAX : (rs[t] < 0 ? -rs[t] : rs[t]);
      if (av > pmax) pmax = av;
    }
    if (pmax > 0 && K > (uint64_t)(INT64_MAX / pmax)) return APL_OK;
  }

  uint8_t out_elem = is_f64 ? APL_F64 : APL_I64;
  bool forward = !ctx->strict_fp_fold || !is_f64;
  uint8_t key[16] = {KERN_MATMUL, out_elem, a->elem, b->elem, (uint8_t)forward};
  uint64_t kh = fnv64(key, 5);
  AplKernelFn fn = NULL;
  AplKernelEntry *ce = cache_lookup(ctx, key, 5, kh);
  if (ce) {
    fn = cache_hit_fn(ctx, ce, 4096u);
  } else {
    AirBuilder ab;
    ab_init(&ab, 6);
    AirType aty = is_f64 ? AIR_F64 : AIR_I64;
    int a_aux = a->elem == APL_F64 ? (8 | 32) : (a->elem == APL_I64 ? 8 : 1);
    int b_aux = b->elem == APL_F64 ? (8 | 32) : (b->elem == APL_I64 ? 8 : 1);

    unsigned b_ent = ab_begin_block(&ab);
    unsigned arg_dst = ab_emit(&ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 0);
    unsigned arg_ptrs = ab_emit(&ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 1);
    unsigned arg_str = ab_emit(&ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 2);
    unsigned arg_n = ab_emit(&ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 3);
    unsigned arg_m = ab_emit(&ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 4);
    unsigned arg_k = ab_emit(&ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 5);

    unsigned v_dst = ab_var(&ab, AIR_I64), v_a = ab_var(&ab, AIR_I64), v_b = ab_var(&ab, AIR_I64);
    unsigned v_as0 = ab_var(&ab, AIR_I64), v_as1 = ab_var(&ab, AIR_I64);
    unsigned v_bs0 = ab_var(&ab, AIR_I64), v_bs1 = ab_var(&ab, AIR_I64);
    unsigned v_m = ab_var(&ab, AIR_I64), v_n = ab_var(&ab, AIR_I64), v_k = ab_var(&ab, AIR_I64);
    unsigned v_i = ab_var(&ab, AIR_I64), v_j = ab_var(&ab, AIR_I64), v_kk = ab_var(&ab, AIR_I64);
    unsigned v_acc = ab_var(&ab, aty);

    ab_vset(&ab, v_dst, arg_dst);
    ab_vset(&ab, v_a, ab_emit(&ab, AIR_LOAD, AIR_I64, arg_ptrs, 0, 0, 8, 0));
    ab_vset(&ab, v_b, ab_emit(&ab, AIR_LOAD, AIR_I64, ab_emit(&ab, AIR_ADD, AIR_I64, arg_ptrs, ab_imm_i64(&ab, 8), 0, 0, 0), 0, 0, 8, 0));
    ab_vset(&ab, v_as0, ab_emit(&ab, AIR_LOAD, AIR_I64, arg_str, 0, 0, 8, 0));
    ab_vset(&ab, v_as1, ab_emit(&ab, AIR_LOAD, AIR_I64, ab_emit(&ab, AIR_ADD, AIR_I64, arg_str, ab_imm_i64(&ab, 8), 0, 0, 0), 0, 0, 8, 0));
    ab_vset(&ab, v_bs0, ab_emit(&ab, AIR_LOAD, AIR_I64, ab_emit(&ab, AIR_ADD, AIR_I64, arg_str, ab_imm_i64(&ab, 16), 0, 0, 0), 0, 0, 8, 0));
    ab_vset(&ab, v_bs1, ab_emit(&ab, AIR_LOAD, AIR_I64, ab_emit(&ab, AIR_ADD, AIR_I64, arg_str, ab_imm_i64(&ab, 24), 0, 0, 0), 0, 0, 8, 0));
    ab_vset(&ab, v_m, arg_m);
    ab_vset(&ab, v_n, arg_n);
    ab_vset(&ab, v_k, arg_k);
    ab_vset(&ab, v_i, ab_imm_i64(&ab, 0));
    ab_seal(&ab, b_ent, AIR_NEXT, 0, 0);

    /* Outer i = 0..M-1 */
    unsigned b_ihead = ab_begin_block(&ab);
    unsigned ci = ab_emit(&ab, AIR_ICMP, AIR_I64, ab_vget(&ab, v_i), ab_vget(&ab, v_m), 0, AIR_CC_ULT, 0);
    ab_seal(&ab, b_ihead, AIR_JNZ, ci, 3);

    unsigned b_done = ab_begin_block(&ab);
    ab_seal(&ab, b_done, AIR_RET, ab_imm_i64(&ab, 0), 0);

    unsigned b_ibody = ab_begin_block(&ab);
    ab_vset(&ab, v_j, ab_imm_i64(&ab, 0));
    ab_seal(&ab, b_ibody, AIR_NEXT, 0, 0);

    /* Middle j = 0..N-1 */
    unsigned b_jhead = ab_begin_block(&ab);
    unsigned cj = ab_emit(&ab, AIR_ICMP, AIR_I64, ab_vget(&ab, v_j), ab_vget(&ab, v_n), 0, AIR_CC_ULT, 0);
    ab_seal(&ab, b_jhead, AIR_JNZ, cj, 6);

    unsigned b_inext = ab_begin_block(&ab);
    ab_vset(&ab, v_i, ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_i), ab_imm_i64(&ab, 1), 0, 0, 0));
    ab_seal(&ab, b_inext, AIR_JMP, 0, b_ihead);

    /* Initialize acc from boundary k (K-1 for strict right-fold, 0 for fast). */
    unsigned b_jbody = ab_begin_block(&ab);
    unsigned ii0 = ab_vget(&ab, v_i), jj0 = ab_vget(&ab, v_j), kv0 = ab_vget(&ab, v_k);
    unsigned k0 = forward ? ab_imm_i64(&ab, 0) : ab_emit(&ab, AIR_SUB, AIR_I64, kv0, ab_imm_i64(&ab, 1), 0, 0, 0);
    unsigned a0_addr = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_a),
        ab_emit(&ab, AIR_ADD, AIR_I64,
            ab_emit(&ab, AIR_MUL, AIR_I64, ii0, ab_vget(&ab, v_as0), 0, 0, 0),
            ab_emit(&ab, AIR_MUL, AIR_I64, k0, ab_vget(&ab, v_as1), 0, 0, 0), 0, 0, 0), 0, 0, 0);
    unsigned b0_addr = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_b),
        ab_emit(&ab, AIR_ADD, AIR_I64,
            ab_emit(&ab, AIR_MUL, AIR_I64, k0, ab_vget(&ab, v_bs0), 0, 0, 0),
            ab_emit(&ab, AIR_MUL, AIR_I64, jj0, ab_vget(&ab, v_bs1), 0, 0, 0), 0, 0, 0), 0, 0, 0);
    unsigned av0 = ab_emit(&ab, AIR_LOAD, a->elem == APL_F64 ? AIR_F64 : AIR_I64, a0_addr, 0, 0, a_aux, 0);
    unsigned bv0 = ab_emit(&ab, AIR_LOAD, b->elem == APL_F64 ? AIR_F64 : AIR_I64, b0_addr, 0, 0, b_aux, 0);
    unsigned p0 = is_f64
        ? ab_emit(&ab, AIR_FMUL, AIR_F64, ab_to_f64(&ab, av0, a->elem), ab_to_f64(&ab, bv0, b->elem), 0, 0, 0)
        : ab_emit(&ab, AIR_MUL, AIR_I64, av0, bv0, 0, 0, 0);
    ab_vset(&ab, v_acc, p0);
    ab_vset(&ab, v_kk, forward ? ab_imm_i64(&ab, 1) : k0);
    ab_seal(&ab, b_jbody, AIR_NEXT, 0, 0);

    /* Inner k loop */
    unsigned b_khead = ab_begin_block(&ab);
    unsigned kkv = ab_vget(&ab, v_kk);
    unsigned ck = forward
        ? ab_emit(&ab, AIR_ICMP, AIR_I64, kkv, ab_vget(&ab, v_k), 0, AIR_CC_ULT, 0)
        : ab_emit(&ab, AIR_ICMP, AIR_I64, kkv, ab_imm_i64(&ab, 0), 0, AIR_CC_SGT, 0);
    ab_seal(&ab, b_khead, AIR_JNZ, ck, 9);

    unsigned b_jstore = ab_begin_block(&ab);
    unsigned olin = ab_emit(&ab, AIR_ADD, AIR_I64,
        ab_emit(&ab, AIR_MUL, AIR_I64, ab_vget(&ab, v_i), ab_vget(&ab, v_n), 0, 0, 0),
        ab_vget(&ab, v_j), 0, 0, 0);
    unsigned dst_a = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_dst),
        ab_emit(&ab, AIR_MUL, AIR_I64, olin, ab_imm_i64(&ab, 8), 0, 0, 0), 0, 0, 0);
    ab_emit(&ab, AIR_STORE, aty, dst_a, ab_vget(&ab, v_acc), 0, is_f64 ? (8 | 32) : 8, 0);
    ab_vset(&ab, v_j, ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_j), ab_imm_i64(&ab, 1), 0, 0, 0));
    ab_seal(&ab, b_jstore, AIR_JMP, 0, b_jhead);

    unsigned b_kbody = ab_begin_block(&ab);
    unsigned kk_cur = ab_vget(&ab, v_kk);
    unsigned ku = forward ? kk_cur : ab_emit(&ab, AIR_SUB, AIR_I64, kk_cur, ab_imm_i64(&ab, 1), 0, 0, 0);
    unsigned a_addr = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_a),
        ab_emit(&ab, AIR_ADD, AIR_I64,
            ab_emit(&ab, AIR_MUL, AIR_I64, ab_vget(&ab, v_i), ab_vget(&ab, v_as0), 0, 0, 0),
            ab_emit(&ab, AIR_MUL, AIR_I64, ku, ab_vget(&ab, v_as1), 0, 0, 0), 0, 0, 0), 0, 0, 0);
    unsigned b_addr = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_b),
        ab_emit(&ab, AIR_ADD, AIR_I64,
            ab_emit(&ab, AIR_MUL, AIR_I64, ku, ab_vget(&ab, v_bs0), 0, 0, 0),
            ab_emit(&ab, AIR_MUL, AIR_I64, ab_vget(&ab, v_j), ab_vget(&ab, v_bs1), 0, 0, 0), 0, 0, 0), 0, 0, 0);
    unsigned av = ab_emit(&ab, AIR_LOAD, a->elem == APL_F64 ? AIR_F64 : AIR_I64, a_addr, 0, 0, a_aux, 0);
    unsigned bv = ab_emit(&ab, AIR_LOAD, b->elem == APL_F64 ? AIR_F64 : AIR_I64, b_addr, 0, 0, b_aux, 0);
    unsigned pv = is_f64
        ? ab_emit(&ab, AIR_FMUL, AIR_F64, ab_to_f64(&ab, av, a->elem), ab_to_f64(&ab, bv, b->elem), 0, 0, 0)
        : ab_emit(&ab, AIR_MUL, AIR_I64, av, bv, 0, 0, 0);
    unsigned acc_old = ab_vget(&ab, v_acc);
    unsigned acc_new = is_f64
        ? (forward ? ab_emit(&ab, AIR_FADD, AIR_F64, acc_old, pv, 0, 0, 0)
                   : ab_emit(&ab, AIR_FADD, AIR_F64, pv, acc_old, 0, 0, 0))
        : ab_emit(&ab, AIR_ADD, AIR_I64, pv, acc_old, 0, 0, 0);
    ab_vset(&ab, v_acc, acc_new);
    ab_vset(&ab, v_kk, forward ? ab_emit(&ab, AIR_ADD, AIR_I64, kk_cur, ab_imm_i64(&ab, 1), 0, 0, 0) : ku);
    ab_seal(&ab, b_kbody, AIR_JMP, 0, b_khead);

    ab.f.block[b_ihead].target = b_ibody;
    ab.f.block[b_jhead].target = b_jbody;
    ab.f.block[b_khead].target = b_kbody;

    fn = compile_and_cache_ex(ctx, &ab, key, 5, kh, KERN_MATMUL, M * N * K);
    ab_dispose(&ab);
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
    fn = cache_hit_fn(ctx, ce, 4096u);
  } else {
    AirBuilder ab;
    ab_init(&ab, 6);
    AirType aty = (out_elem == APL_F64) ? AIR_F64 : AIR_I64;
    int m_aux = (m->elem == APL_F64) ? (8 | 32) : (m->elem == APL_I64 ? 8 : 1);
    int st_aux = (out_elem == APL_F64) ? (8 | 32) : 8;
    if (use_v128) ab.f.frame_size = 16;

    unsigned b_ent = ab_begin_block(&ab);
    unsigned arg_dst = ab_emit(&ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 0);
    unsigned arg_ptrs = ab_emit(&ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 1);
    unsigned arg_str = ab_emit(&ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 2);
    unsigned arg_c = ab_emit(&ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 3);
    unsigned arg_r = ab_emit(&ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 4);

    unsigned v_dst = ab_var(&ab, AIR_I64), v_base = ab_var(&ab, AIR_I64);
    unsigned v_s0 = ab_var(&ab, AIR_I64), v_s1 = ab_var(&ab, AIR_I64);
    unsigned v_r = ab_var(&ab, AIR_I64), v_c = ab_var(&ab, AIR_I64);
    unsigned v_i = ab_var(&ab, AIR_I64), v_j = ab_var(&ab, AIR_I64);
    unsigned v_row = ab_var(&ab, AIR_I64), v_acc = ab_var(&ab, aty);

    ab_vset(&ab, v_dst, arg_dst);
    ab_vset(&ab, v_base, ab_emit(&ab, AIR_LOAD, AIR_I64, arg_ptrs, 0, 0, 8, 0));
    ab_vset(&ab, v_s0, ab_emit(&ab, AIR_LOAD, AIR_I64, arg_str, 0, 0, 8, 0));
    ab_vset(&ab, v_s1, ab_emit(&ab, AIR_LOAD, AIR_I64,
                               ab_emit(&ab, AIR_ADD, AIR_I64, arg_str, ab_imm_i64(&ab, 8), 0, 0, 0),
                               0, 0, 8, 0));
    ab_vset(&ab, v_c, arg_c);
    ab_vset(&ab, v_r, arg_r);
    ab_vset(&ab, v_i, ab_imm_i64(&ab, 0));

    if (use_v128) {
      unsigned v_cvec = ab_var(&ab, AIR_I64);
      unsigned v_vacc = ab_var(&ab, AIR_V128);
      ab_vset(&ab, v_cvec, ab_emit(&ab, AIR_AND, AIR_I64, arg_c, ab_imm_i64(&ab, -2), 0, 0, 0));
      ab_seal(&ab, b_ent, AIR_NEXT, 0, 0);

      unsigned b_rhead = ab_begin_block(&ab);
      unsigned cr = ab_emit(&ab, AIR_ICMP, AIR_I64, ab_vget(&ab, v_i), ab_vget(&ab, v_r), 0, AIR_CC_ULT, 0);
      ab_seal(&ab, b_rhead, AIR_JNZ, cr, 0);

      unsigned b_done = ab_begin_block(&ab);
      ab_seal(&ab, b_done, AIR_RET, ab_imm_i64(&ab, 0), 0);

      unsigned b_rbody = ab_begin_block(&ab);
      unsigned roff = ab_emit(&ab, AIR_MUL, AIR_I64, ab_vget(&ab, v_i), ab_vget(&ab, v_s0), 0, 0, 0);
      unsigned rptr = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_base), roff, 0, 0, 0);
      ab_vset(&ab, v_row, rptr);
      ab_vset(&ab, v_vacc, ab_emit(&ab, AIR_V128_LOAD, AIR_V128, rptr, 0, 0, 0, 0));
      ab_vset(&ab, v_j, ab_imm_i64(&ab, 2));
      ab_seal(&ab, b_rbody, AIR_NEXT, 0, 0);

      unsigned b_vhead = ab_begin_block(&ab);
      unsigned cv = ab_emit(&ab, AIR_ICMP, AIR_I64, ab_vget(&ab, v_j), ab_vget(&ab, v_cvec), 0, AIR_CC_ULT, 0);
      ab_seal(&ab, b_vhead, AIR_JNZ, cv, 0);

      unsigned b_hmerge = ab_begin_block(&ab);
      unsigned faddr = ab_emit(&ab, AIR_FRAME_ADDR, AIR_I64, 0, 0, 0, 0, (uint64_t)(int64_t)-16);
      ab_emit(&ab, AIR_V128_STORE, AIR_I64, faddr, ab_vget(&ab, v_vacc), 0, 0, 0);
      unsigned l0 = ab_emit(&ab, AIR_LOAD, aty, faddr, 0, 0, st_aux, 0);
      unsigned l1 = ab_emit(&ab, AIR_LOAD, aty,
                            ab_emit(&ab, AIR_ADD, AIR_I64, faddr, ab_imm_i64(&ab, 8), 0, 0, 0),
                            0, 0, st_aux, 0);
      ab_vset(&ab, v_acc, ab_emit_reduce_step(&ab, rprim, out_elem, l0, l1));
      ab_seal(&ab, b_hmerge, AIR_NEXT, 0, 0);

      unsigned b_thead = ab_begin_block(&ab);
      unsigned ct = ab_emit(&ab, AIR_ICMP, AIR_I64, ab_vget(&ab, v_j), ab_vget(&ab, v_c), 0, AIR_CC_ULT, 0);
      ab_seal(&ab, b_thead, AIR_JNZ, ct, 0);

      unsigned b_rstore = ab_begin_block(&ab);
      unsigned ii = ab_vget(&ab, v_i);
      unsigned da = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_dst),
                            ab_emit(&ab, AIR_SHL, AIR_I64, ii, ab_imm_i64(&ab, 3), 0, 0, 0), 0, 0, 0);
      ab_emit(&ab, AIR_STORE, aty, da, ab_vget(&ab, v_acc), 0, st_aux, 0);
      ab_vset(&ab, v_i, ab_emit(&ab, AIR_ADD, AIR_I64, ii, ab_imm_i64(&ab, 1), 0, 0, 0));
      ab_seal(&ab, b_rstore, AIR_JMP, 0, b_rhead);

      unsigned b_vbody = ab_begin_block(&ab);
      unsigned jj = ab_vget(&ab, v_j);
      unsigned eptr = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_row),
                              ab_emit(&ab, AIR_SHL, AIR_I64, jj, ab_imm_i64(&ab, 3), 0, 0, 0), 0, 0, 0);
      unsigned vec = ab_emit(&ab, AIR_V128_LOAD, AIR_V128, eptr, 0, 0, 0, 0);
      ab_vset(&ab, v_vacc, ab_emit(&ab, AIR_V128_LANE_RR, AIR_V128,
                                   ab_vget(&ab, v_vacc), vec, 0, rlop, 8));
      ab_vset(&ab, v_j, ab_emit(&ab, AIR_ADD, AIR_I64, jj, ab_imm_i64(&ab, 2), 0, 0, 0));
      ab_seal(&ab, b_vbody, AIR_JMP, 0, b_vhead);

      unsigned b_tbody = ab_begin_block(&ab);
      unsigned jt = ab_vget(&ab, v_j);
      unsigned tptr = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_row),
                              ab_emit(&ab, AIR_SHL, AIR_I64, jt, ab_imm_i64(&ab, 3), 0, 0, 0), 0, 0, 0);
      unsigned tv = ab_emit(&ab, AIR_LOAD, aty, tptr, 0, 0, st_aux, 0);
      ab_vset(&ab, v_acc, ab_emit_reduce_step(&ab, rprim, out_elem, ab_vget(&ab, v_acc), tv));
      ab_vset(&ab, v_j, ab_emit(&ab, AIR_ADD, AIR_I64, jt, ab_imm_i64(&ab, 1), 0, 0, 0));
      ab_seal(&ab, b_tbody, AIR_JMP, 0, b_thead);

      ab.f.block[b_rhead].target = b_rbody;
      ab.f.block[b_vhead].target = b_vbody;
      ab.f.block[b_thead].target = b_tbody;
    } else {
      ab_seal(&ab, b_ent, AIR_NEXT, 0, 0);

      unsigned b_rhead = ab_begin_block(&ab);
      unsigned cr = ab_emit(&ab, AIR_ICMP, AIR_I64, ab_vget(&ab, v_i), ab_vget(&ab, v_r), 0, AIR_CC_ULT, 0);
      ab_seal(&ab, b_rhead, AIR_JNZ, cr, 0);

      unsigned b_done = ab_begin_block(&ab);
      ab_seal(&ab, b_done, AIR_RET, ab_imm_i64(&ab, 0), 0);

      unsigned b_rbody = ab_begin_block(&ab);
      unsigned roff = ab_emit(&ab, AIR_MUL, AIR_I64, ab_vget(&ab, v_i), ab_vget(&ab, v_s0), 0, 0, 0);
      unsigned rptr = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_base), roff, 0, 0, 0);
      ab_vset(&ab, v_row, rptr);
      unsigned j0 = forward ? ab_imm_i64(&ab, 0)
                            : ab_emit(&ab, AIR_SUB, AIR_I64, ab_vget(&ab, v_c), ab_imm_i64(&ab, 1), 0, 0, 0);
      unsigned a0 = ab_emit(&ab, AIR_ADD, AIR_I64, rptr,
                            ab_emit(&ab, AIR_MUL, AIR_I64, j0, ab_vget(&ab, v_s1), 0, 0, 0), 0, 0, 0);
      unsigned v0 = ab_emit(&ab, AIR_LOAD, m->elem == APL_F64 ? AIR_F64 : AIR_I64, a0, 0, 0, m_aux, 0);
      if (out_elem == APL_F64 && m->elem != APL_F64) v0 = ab_to_f64(&ab, v0, m->elem);
      ab_vset(&ab, v_acc, v0);
      ab_vset(&ab, v_j, forward ? ab_imm_i64(&ab, 1) : j0);
      ab_seal(&ab, b_rbody, AIR_NEXT, 0, 0);

      unsigned b_chead = ab_begin_block(&ab);
      unsigned jv = ab_vget(&ab, v_j);
      unsigned cc = forward
          ? ab_emit(&ab, AIR_ICMP, AIR_I64, jv, ab_vget(&ab, v_c), 0, AIR_CC_ULT, 0)
          : ab_emit(&ab, AIR_ICMP, AIR_I64, jv, ab_imm_i64(&ab, 0), 0, AIR_CC_SGT, 0);
      ab_seal(&ab, b_chead, AIR_JNZ, cc, 0);

      unsigned b_rstore = ab_begin_block(&ab);
      unsigned ii = ab_vget(&ab, v_i);
      unsigned da = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_dst),
                            ab_emit(&ab, AIR_SHL, AIR_I64, ii, ab_imm_i64(&ab, 3), 0, 0, 0), 0, 0, 0);
      ab_emit(&ab, AIR_STORE, aty, da, ab_vget(&ab, v_acc), 0, st_aux, 0);
      ab_vset(&ab, v_i, ab_emit(&ab, AIR_ADD, AIR_I64, ii, ab_imm_i64(&ab, 1), 0, 0, 0));
      ab_seal(&ab, b_rstore, AIR_JMP, 0, b_rhead);

      unsigned b_cbody = ab_begin_block(&ab);
      unsigned jc = ab_vget(&ab, v_j);
      unsigned ju = forward ? jc : ab_emit(&ab, AIR_SUB, AIR_I64, jc, ab_imm_i64(&ab, 1), 0, 0, 0);
      unsigned ea = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_row),
                            ab_emit(&ab, AIR_MUL, AIR_I64, ju, ab_vget(&ab, v_s1), 0, 0, 0), 0, 0, 0);
      unsigned ev = ab_emit(&ab, AIR_LOAD, m->elem == APL_F64 ? AIR_F64 : AIR_I64, ea, 0, 0, m_aux, 0);
      if (out_elem == APL_F64 && m->elem != APL_F64) ev = ab_to_f64(&ab, ev, m->elem);
      unsigned oa = ab_vget(&ab, v_acc);
      unsigned na = forward
          ? ab_emit_reduce_step(&ab, rprim, out_elem, oa, ev)
          : ab_emit_reduce_step(&ab, rprim, out_elem, ev, oa);
      ab_vset(&ab, v_acc, na);
      ab_vset(&ab, v_j, forward ? ab_emit(&ab, AIR_ADD, AIR_I64, jc, ab_imm_i64(&ab, 1), 0, 0, 0) : ju);
      ab_seal(&ab, b_cbody, AIR_JMP, 0, b_chead);

      ab.f.block[b_rhead].target = b_rbody;
      ab.f.block[b_chead].target = b_cbody;
    }

    fn = compile_and_cache_ex(ctx, &ab, key, 5, kh, KERN_RANK_RED2D, R * C);
    ab_dispose(&ab);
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
    AirBuilder ab;
    ab_init(&ab, 6);
    AirType aty = (out_elem == APL_F64) ? AIR_F64 : AIR_I64;
    int v_aux = (vec->elem == APL_F64) ? (8 | 32) : (vec->elem == APL_I64 ? 8 : 1);
    int m_aux = (mat->elem == APL_F64) ? (8 | 32) : (mat->elem == APL_I64 ? 8 : 1);
    int st_aux = (out_elem == APL_F64) ? (8 | 32) : 8;

    unsigned b_ent = ab_begin_block(&ab);
    unsigned arg_dst = ab_emit(&ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 0);
    unsigned arg_ptrs = ab_emit(&ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 1);
    unsigned arg_str = ab_emit(&ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 2);
    unsigned arg_c = ab_emit(&ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 3);
    unsigned arg_r = ab_emit(&ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, 4);

    unsigned v_dst = ab_var(&ab, AIR_I64), v_vp = ab_var(&ab, AIR_I64), v_mp = ab_var(&ab, AIR_I64);
    unsigned v_vs = ab_var(&ab, AIR_I64), v_ms0 = ab_var(&ab, AIR_I64), v_ms1 = ab_var(&ab, AIR_I64);
    unsigned v_r = ab_var(&ab, AIR_I64), v_c = ab_var(&ab, AIR_I64);
    unsigned v_i = ab_var(&ab, AIR_I64), v_j = ab_var(&ab, AIR_I64);
    unsigned v_rowm = ab_var(&ab, AIR_I64), v_rowd = ab_var(&ab, AIR_I64);
    unsigned v_sval = ab_var(&ab, aty);

    ab_vset(&ab, v_dst, arg_dst);
    ab_vset(&ab, v_vp, ab_emit(&ab, AIR_LOAD, AIR_I64, arg_ptrs, 0, 0, 8, 0));
    ab_vset(&ab, v_mp, ab_emit(&ab, AIR_LOAD, AIR_I64,
                               ab_emit(&ab, AIR_ADD, AIR_I64, arg_ptrs, ab_imm_i64(&ab, 8), 0, 0, 0),
                               0, 0, 8, 0));
    ab_vset(&ab, v_vs, ab_emit(&ab, AIR_LOAD, AIR_I64, arg_str, 0, 0, 8, 0));
    ab_vset(&ab, v_ms0, ab_emit(&ab, AIR_LOAD, AIR_I64,
                                ab_emit(&ab, AIR_ADD, AIR_I64, arg_str, ab_imm_i64(&ab, 8), 0, 0, 0),
                                0, 0, 8, 0));
    ab_vset(&ab, v_ms1, ab_emit(&ab, AIR_LOAD, AIR_I64,
                                ab_emit(&ab, AIR_ADD, AIR_I64, arg_str, ab_imm_i64(&ab, 16), 0, 0, 0),
                                0, 0, 8, 0));
    ab_vset(&ab, v_c, arg_c);
    ab_vset(&ab, v_r, arg_r);
    ab_vset(&ab, v_i, ab_imm_i64(&ab, 0));

    if (use_v128) {
      unsigned v_cvec = ab_var(&ab, AIR_I64);
      unsigned v_svec = ab_var(&ab, AIR_V128);
      ab_vset(&ab, v_cvec, ab_emit(&ab, AIR_AND, AIR_I64, arg_c, ab_imm_i64(&ab, -2), 0, 0, 0));
      ab_seal(&ab, b_ent, AIR_NEXT, 0, 0);

      unsigned b_rhead = ab_begin_block(&ab);
      unsigned cr = ab_emit(&ab, AIR_ICMP, AIR_I64, ab_vget(&ab, v_i), ab_vget(&ab, v_r), 0, AIR_CC_ULT, 0);
      ab_seal(&ab, b_rhead, AIR_JNZ, cr, 0);

      unsigned b_done = ab_begin_block(&ab);
      ab_seal(&ab, b_done, AIR_RET, ab_imm_i64(&ab, 0), 0);

      unsigned b_rbody = ab_begin_block(&ab);
      unsigned ii = ab_vget(&ab, v_i);
      unsigned va = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_vp),
                            ab_emit(&ab, AIR_MUL, AIR_I64, ii, ab_vget(&ab, v_vs), 0, 0, 0), 0, 0, 0);
      unsigned vv = ab_emit(&ab, AIR_LOAD, vec->elem == APL_F64 ? AIR_F64 : AIR_I64, va, 0, 0, v_aux, 0);
      if (out_elem == APL_F64 && vec->elem != APL_F64) vv = ab_to_f64(&ab, vv, vec->elem);
      ab_vset(&ab, v_sval, vv);
      /* Broadcast V[r] once per row into an XMM register for the 2-wide inner loop. */
      ab_vset(&ab, v_svec, ab_emit(&ab, AIR_V128_SPLAT_RR, AIR_V128, vv, 0, 0, 0, 8));
      unsigned moff = ab_emit(&ab, AIR_MUL, AIR_I64, ii, ab_vget(&ab, v_ms0), 0, 0, 0);
      ab_vset(&ab, v_rowm, ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_mp), moff, 0, 0, 0));
      unsigned doff = ab_emit(&ab, AIR_SHL, AIR_I64,
                              ab_emit(&ab, AIR_MUL, AIR_I64, ii, ab_vget(&ab, v_c), 0, 0, 0),
                              ab_imm_i64(&ab, 3), 0, 0, 0);
      ab_vset(&ab, v_rowd, ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_dst), doff, 0, 0, 0));
      ab_vset(&ab, v_j, ab_imm_i64(&ab, 0));
      ab_seal(&ab, b_rbody, AIR_NEXT, 0, 0);

      unsigned b_vhead = ab_begin_block(&ab);
      unsigned cv = ab_emit(&ab, AIR_ICMP, AIR_I64, ab_vget(&ab, v_j), ab_vget(&ab, v_cvec), 0, AIR_CC_ULT, 0);
      ab_seal(&ab, b_vhead, AIR_JNZ, cv, 0);

      unsigned b_thead = ab_begin_block(&ab);
      unsigned ct = ab_emit(&ab, AIR_ICMP, AIR_I64, ab_vget(&ab, v_j), ab_vget(&ab, v_c), 0, AIR_CC_ULT, 0);
      ab_seal(&ab, b_thead, AIR_JNZ, ct, 0);

      unsigned b_rnext = ab_begin_block(&ab);
      ab_vset(&ab, v_i, ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_i), ab_imm_i64(&ab, 1), 0, 0, 0));
      ab_seal(&ab, b_rnext, AIR_JMP, 0, b_rhead);

      unsigned b_vbody = ab_begin_block(&ab);
      unsigned jj = ab_vget(&ab, v_j);
      unsigned boff = ab_emit(&ab, AIR_SHL, AIR_I64, jj, ab_imm_i64(&ab, 3), 0, 0, 0);
      unsigned mv = ab_emit(&ab, AIR_V128_LOAD, AIR_V128,
                            ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_rowm), boff, 0, 0, 0),
                            0, 0, 0, 0);
      unsigned sv = ab_vget(&ab, v_svec);
      unsigned rv = vec_on_left
          ? ab_emit(&ab, AIR_V128_LANE_RR, AIR_V128, sv, mv, 0, lop, 8)
          : ab_emit(&ab, AIR_V128_LANE_RR, AIR_V128, mv, sv, 0, lop, 8);
      ab_emit(&ab, AIR_V128_STORE, AIR_I64,
              ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_rowd), boff, 0, 0, 0),
              rv, 0, 0, 0);
      ab_vset(&ab, v_j, ab_emit(&ab, AIR_ADD, AIR_I64, jj, ab_imm_i64(&ab, 2), 0, 0, 0));
      ab_seal(&ab, b_vbody, AIR_JMP, 0, b_vhead);

      unsigned b_tbody = ab_begin_block(&ab);
      unsigned jt = ab_vget(&ab, v_j);
      unsigned toff = ab_emit(&ab, AIR_SHL, AIR_I64, jt, ab_imm_i64(&ab, 3), 0, 0, 0);
      unsigned mt = ab_emit(&ab, AIR_LOAD, aty,
                            ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_rowm), toff, 0, 0, 0),
                            0, 0, st_aux, 0);
      unsigned stv = ab_vget(&ab, v_sval);
      unsigned res;
      if (prim == APL_P_DIV) {
        res = vec_on_left ? ab_emit(&ab, AIR_FDIV, AIR_F64, stv, mt, 0, 0, 0)
                          : ab_emit(&ab, AIR_FDIV, AIR_F64, mt, stv, 0, 0, 0);
      } else {
        res = vec_on_left ? ab_emit_reduce_step(&ab, prim, out_elem, stv, mt)
                          : ab_emit_reduce_step(&ab, prim, out_elem, mt, stv);
      }
      ab_emit(&ab, AIR_STORE, aty,
              ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_rowd), toff, 0, 0, 0),
              res, 0, st_aux, 0);
      ab_vset(&ab, v_j, ab_emit(&ab, AIR_ADD, AIR_I64, jt, ab_imm_i64(&ab, 1), 0, 0, 0));
      ab_seal(&ab, b_tbody, AIR_JMP, 0, b_thead);

      ab.f.block[b_rhead].target = b_rbody;
      ab.f.block[b_vhead].target = b_vbody;
      ab.f.block[b_thead].target = b_tbody;
    } else {
      ab_seal(&ab, b_ent, AIR_NEXT, 0, 0);

      unsigned b_rhead = ab_begin_block(&ab);
      unsigned cr = ab_emit(&ab, AIR_ICMP, AIR_I64, ab_vget(&ab, v_i), ab_vget(&ab, v_r), 0, AIR_CC_ULT, 0);
      ab_seal(&ab, b_rhead, AIR_JNZ, cr, 0);

      unsigned b_done = ab_begin_block(&ab);
      ab_seal(&ab, b_done, AIR_RET, ab_imm_i64(&ab, 0), 0);

      unsigned b_rbody = ab_begin_block(&ab);
      unsigned ii = ab_vget(&ab, v_i);
      unsigned va = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_vp),
                            ab_emit(&ab, AIR_MUL, AIR_I64, ii, ab_vget(&ab, v_vs), 0, 0, 0), 0, 0, 0);
      unsigned vv = ab_emit(&ab, AIR_LOAD, vec->elem == APL_F64 ? AIR_F64 : AIR_I64, va, 0, 0, v_aux, 0);
      if (out_elem == APL_F64 && vec->elem != APL_F64) vv = ab_to_f64(&ab, vv, vec->elem);
      ab_vset(&ab, v_sval, vv);
      ab_vset(&ab, v_rowm, ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_mp),
                                   ab_emit(&ab, AIR_MUL, AIR_I64, ii, ab_vget(&ab, v_ms0), 0, 0, 0), 0, 0, 0));
      unsigned doff = ab_emit(&ab, AIR_SHL, AIR_I64,
                              ab_emit(&ab, AIR_MUL, AIR_I64, ii, ab_vget(&ab, v_c), 0, 0, 0),
                              ab_imm_i64(&ab, 3), 0, 0, 0);
      ab_vset(&ab, v_rowd, ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_dst), doff, 0, 0, 0));
      ab_vset(&ab, v_j, ab_imm_i64(&ab, 0));
      ab_seal(&ab, b_rbody, AIR_NEXT, 0, 0);

      unsigned b_chead = ab_begin_block(&ab);
      unsigned cc = ab_emit(&ab, AIR_ICMP, AIR_I64, ab_vget(&ab, v_j), ab_vget(&ab, v_c), 0, AIR_CC_ULT, 0);
      ab_seal(&ab, b_chead, AIR_JNZ, cc, 0);

      unsigned b_rnext = ab_begin_block(&ab);
      ab_vset(&ab, v_i, ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_i), ab_imm_i64(&ab, 1), 0, 0, 0));
      ab_seal(&ab, b_rnext, AIR_JMP, 0, b_rhead);

      unsigned b_cbody = ab_begin_block(&ab);
      unsigned jj = ab_vget(&ab, v_j);
      unsigned ma = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_rowm),
                            ab_emit(&ab, AIR_MUL, AIR_I64, jj, ab_vget(&ab, v_ms1), 0, 0, 0), 0, 0, 0);
      unsigned mv = ab_emit(&ab, AIR_LOAD, mat->elem == APL_F64 ? AIR_F64 : AIR_I64, ma, 0, 0, m_aux, 0);
      if (out_elem == APL_F64 && mat->elem != APL_F64) mv = ab_to_f64(&ab, mv, mat->elem);
      unsigned sv = ab_vget(&ab, v_sval);
      unsigned res;
      if (prim == APL_P_DIV) {
        res = vec_on_left ? ab_emit(&ab, AIR_FDIV, AIR_F64, sv, mv, 0, 0, 0)
                          : ab_emit(&ab, AIR_FDIV, AIR_F64, mv, sv, 0, 0, 0);
      } else {
        res = vec_on_left ? ab_emit_reduce_step(&ab, prim, out_elem, sv, mv)
                          : ab_emit_reduce_step(&ab, prim, out_elem, mv, sv);
      }
      unsigned da = ab_emit(&ab, AIR_ADD, AIR_I64, ab_vget(&ab, v_rowd),
                            ab_emit(&ab, AIR_SHL, AIR_I64, jj, ab_imm_i64(&ab, 3), 0, 0, 0), 0, 0, 0);
      ab_emit(&ab, AIR_STORE, aty, da, res, 0, st_aux, 0);
      ab_vset(&ab, v_j, ab_emit(&ab, AIR_ADD, AIR_I64, jj, ab_imm_i64(&ab, 1), 0, 0, 0));
      ab_seal(&ab, b_cbody, AIR_JMP, 0, b_chead);

      ab.f.block[b_rhead].target = b_rbody;
      ab.f.block[b_chead].target = b_cbody;
    }

    fn = compile_and_cache_ex(ctx, &ab, key, 6, kh, KERN_RANK_MAP2D, R * C);
    ab_dispose(&ab);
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
