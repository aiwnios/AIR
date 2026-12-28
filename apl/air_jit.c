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
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <sys/mman.h>
#  include <time.h>
#endif
#include "apl.h"
#include "air_dsl.h"
#include "air/cpu.h"
#include "air/cross_source.h"
#include "air/tier.h"
#include <float.h>
#include <fenv.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define DAG_MAX_NODES 64
#define DAG_MAX_LEAVES 12
#define DAG_KEY_MAX (8u + sizeof(double) + DAG_MAX_LEAVES + 4u * DAG_MAX_NODES)

typedef enum {
  KERN_MAP = 0,
  KERN_REDUCE = 1,
  KERN_SCAN = 2,
  KERN_COMPRESS = 3,
  KERN_MATMUL = 4,
  KERN_RANK_RED2D = 5,
  KERN_RANK_MAP2D = 6,
  KERN_RANK_RED2D_DAG = 7,
  KERN_STENCIL_BIT = 8,
  KERN_RUN_STARTS = 9,
  KERN_ORDERED_PAIR = 10,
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
#ifdef _WIN32
  LARGE_INTEGER freq, cnt;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&cnt);
  return (double)cnt.QuadPart * 1000.0 / (double)freq.QuadPart;
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
#endif
}

/* ---- Native W^X publisher & flat open-addressed kernel cache ---- */

static AirTarget host_air_target(void) {
#if defined(_WIN32)
  return AIR_TARGET_X64_WIN64;
#elif defined(__aarch64__) || defined(_M_ARM64)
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
#ifdef _WIN32
  void *mem = VirtualAlloc(NULL, alloc, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
  if (!mem) return NULL;
  memcpy(mem, bytes, size);
  DWORD old_prot = 0;
  if (!VirtualProtect(mem, alloc, PAGE_EXECUTE_READ, &old_prot)) {
    VirtualFree(mem, 0, MEM_RELEASE);
    return NULL;
  }
  FlushInstructionCache(GetCurrentProcess(), mem, size);
#else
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
#ifdef _WIN32
  void *mem = VirtualAlloc(NULL, map_sz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
  if (!mem) return NULL;
  AplTierAlloc *h = (AplTierAlloc *)malloc(sizeof *h);
  if (!h) { VirtualFree(mem, 0, MEM_RELEASE); return NULL; }
#else
  void *mem = mmap(NULL, map_sz, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) return NULL;
  AplTierAlloc *h = (AplTierAlloc *)malloc(sizeof *h);
  if (!h) { munmap(mem, map_sz); return NULL; }
#endif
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
#ifdef _WIN32
  VirtualFree(h->ptr, 0, MEM_RELEASE);
#else
  munmap(h->ptr, h->size);
#endif
  free(h);
}

static void apl_tier_flush_code(void *vctx, uint8_t *rw, void *exec, size_t size) {
  (void)vctx;
  size_t map_sz = apl_page_round(size);
#ifdef _WIN32
  DWORD old_prot = 0;
  (void)VirtualProtect(rw, map_sz, PAGE_EXECUTE_READ, &old_prot);
  FlushInstructionCache(GetCurrentProcess(), exec, size);
#else
  (void)mprotect(rw, map_sz, PROT_READ | PROT_EXEC);
#if defined(__aarch64__) || defined(__riscv)
  __builtin___clear_cache((char *)exec, (char *)exec + size);
#else
  (void)exec;
#endif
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
    if (ctx->kernels[i].key_len > sizeof ctx->kernels[i].key_bytes)
      free(ctx->kernels[i].long_key);
    if (ctx->kernels[i].tier_entry)
      air_tier_entry_free(ctx->kernels[i].tier_entry);
    else if (ctx->kernels[i].code_rx)
#ifdef _WIN32
      VirtualFree(ctx->kernels[i].code_rx, 0, MEM_RELEASE);
#else
      munmap(ctx->kernels[i].code_rx, ctx->kernels[i].code_size);
#endif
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
        memcmp(klen <= sizeof e->key_bytes ? e->key_bytes : e->long_key, key, klen) == 0)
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

static bool cache_insert(AplCtx *ctx, const uint8_t *key, uint32_t klen,
                         uint64_t khash, void *rx, size_t rx_sz,
                         AirTierEntry *te, uint8_t kind) {
  if (!ctx->kernel_cap || ctx->kernel_len * 10 >= ctx->kernel_cap * 6)
    cache_grow(ctx);
  /* Leave an empty lookup sentinel even when a growth allocation fails. */
  if (!ctx->kernel_cap || ctx->kernel_len + 1 >= ctx->kernel_cap || !klen || klen > DAG_KEY_MAX)
    return false;
  ctx->kernel_bloom[kbloom_word(khash)] |= kbloom_mask(khash);
  uint32_t mask = ctx->kernel_cap - 1;
  uint32_t idx = (uint32_t)khash & mask;
  while (ctx->kernels[idx].code_rx) idx = (idx + 1) & mask;
  AplKernelEntry *e = &ctx->kernels[idx];
  if (klen > sizeof e->key_bytes) {
    e->long_key = (uint8_t *)malloc(klen);
    if (!e->long_key) return false;
    memcpy(e->long_key, key, klen);
  } else {
    memcpy(e->key_bytes, key, klen);
  }
  e->key_hash = khash;
  e->key_len = klen;
  e->code_rx = rx;
  e->code_size = rx_sz;
  e->tier_entry = te;
  e->calls = 1;
  e->kind = kind;
  ctx->kernel_len++;
  return true;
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
  /* AIR JIT targets dense byte-addressed numeric BOOL/I8..I64/F64; APL_BIT uses
   * 64-bit word ops / SWAR stencil lowering, and complex/char/big/box use eval.c. */
  if (a->elem == APL_BIT || a->elem > APL_F64) return -1;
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
  } else if (IS_INT(a->elem)) {
    if (a->owner && a->owner->range_known) {
      n->range_ok = 1; n->lo = a->owner->lo; n->hi = a->owner->hi;
    } else if (a->elem == APL_I8)  { n->range_ok = 1; n->lo = INT8_MIN;  n->hi = INT8_MAX; }
    else if (a->elem == APL_I16)   { n->range_ok = 1; n->lo = INT16_MIN; n->hi = INT16_MAX; }
    else if (a->elem == APL_I32)   { n->range_ok = 1; n->lo = INT32_MIN; n->hi = INT32_MAX; }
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
  if (a_id < 0 || b_id < 0) return -1;
  const DagNode *ca = &d->nodes[a_id], *cb = &d->nodes[b_id];
  /* Specialize `x ⋆ 0.5` -> sqrt (vsqrtpd) and `x ⋆ 2` -> x × x directly in DAG. */
  if (prim == APL_P_POW) {
    if (cb->kind != D_LEAF || !d->leaves[cb->leaf_idx].is_scalar) return -1;
    const AplArray *ea = &d->leaves[cb->leaf_idx].arr;
    double ev = apl_read_f64_at(ea, ea->origin);
    if (ev == 2.0) return dag_add_dyad(ctx, d, APL_P_MUL, a_id, a_id);
    if (ev == 0.5) {
      for (uint8_t i = 0; i < d->nnodes; ++i)
        if (d->nodes[i].kind == D_MONAD && d->nodes[i].prim == APL_P_POW &&
            d->nodes[i].a == (uint8_t)a_id)
          return (int)i;
      if (d->nnodes >= DAG_MAX_NODES) return -1;
      int nid = d->nnodes++;
      d->nodes[nid] = (DagNode){.kind = D_MONAD, .prim = APL_P_POW,
                                .elem = APL_F64, .a = (uint8_t)a_id};
      return nid;
    }
    return -1;
  }
  if (!prim_jit_supported_dyad(prim)) return -1;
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
   * emits Dyalog relative tolerance inline and the kernel cache key isolates it.
   * Comparing against exact 0.0 is mathematically invariant to 0 <= ⎕CT < 1
   * because |x - 0| <= ct * max(|x|, 0) holds iff x == 0. */
  if (is_cmp && ctx->ct > 0.0 && (ca->elem == APL_F64 || cb->elem == APL_F64)) {
    bool zero_cmp = ctx->ct < 1.0 &&
        ((ca->kind == D_LEAF && d->leaves[ca->leaf_idx].is_scalar &&
          apl_read_f64_at(&d->leaves[ca->leaf_idx].arr, d->leaves[ca->leaf_idx].arr.origin) == 0.0) ||
         (cb->kind == D_LEAF && d->leaves[cb->leaf_idx].is_scalar &&
          apl_read_f64_at(&d->leaves[cb->leaf_idx].arr, d->leaves[cb->leaf_idx].arr.origin) == 0.0));
    if (!zero_cmp) d->ct = ctx->ct;
  }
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

static int dag_build_expr_d(AplCtx *ctx, const AplAst *ast, AplExprId id, AplDag *d, int depth);
static int dag_build_expr(AplCtx *ctx, const AplAst *ast, AplExprId id, AplDag *d) {
  return dag_build_expr_d(ctx, ast, id, d, 0);
}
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
  if (fn->kind == APL_N_DERIVED2 && fn->mod == APL_OP_BEHIND) {
    int fy = dag_apply_monad(ctx, ast, fn->a, y_dag, d);
    return dag_apply_dyad(ctx, ast, fn->b, fy, y_dag, d);
  }
  if (fn->kind == APL_N_DERIVED2 && (fn->mod == APL_OP_BESIDE || fn->mod == APL_OP_OVER)) {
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
    /* The DAG domain records all registered leaves, not only those
     * reachable from its result. A dyadic selector can discard the only
     * nonsingleton and change rank/shape. Its ordinary implementation is
     * zero-copy and preserves evaluation of both operands. Do not represent
     * this shape-changing operation as a pointwise DAG alias. */
    if (fn->prim == APL_P_RIGHT || fn->prim == APL_P_LEFT) return -1;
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
  if (fn->kind == APL_N_DERIVED2 && fn->mod == APL_OP_BEHIND) {
    int fx = dag_apply_monad(ctx, ast, fn->a, x_dag, d);
    return dag_apply_dyad(ctx, ast, fn->b, fx, y_dag, d);
  }
  if (fn->kind == APL_N_DERIVED2 && !fn->flags && (fn->mod == APL_OP_BESIDE || fn->mod == APL_OP_OVER)) {
    int gy = dag_apply_monad(ctx, ast, fn->b, y_dag, d);
    if (gy < 0) return -1;
    int gx = fn->mod == APL_OP_OVER ? dag_apply_monad(ctx, ast, fn->b, x_dag, d) : x_dag;
    return dag_apply_dyad(ctx, ast, fn->a, gx, gy, d);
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

static void resolve_fn(const AplCtx *ctx, const AplAst **ast_io, AplExprId *fn_io);

/* Recognize pure, side-effect-free subexpressions guaranteed to evaluate to a
 * scalar (e.g. `((+/ d × d) ÷ ≢⍵) ⋆ 0.5` inside Z-Score or `(+/ dx × dy) ÷
 * (+/ dx × dx)` inside OLS). Used in two places:
 *  1) Case 3 skips pure-scalar roots so we never speculatively execute inner
 *     reductions inside a vector DAG only to discard them when count == 1.
 *  2) Inside a genuine vector DAG (depth > 0), dag_build_expr_d evaluates pure
 *     scalar subexpressions once via apl_eval_opt and binds them as scalar leaves. */
static bool ast_is_pure_scalar_expr(const AplCtx *ctx, const AplAst *ast,
                                    AplExprId id, int depth) {
  if (!id || id >= ast->len || depth > 12) return false;
  const AplNode *n = &ast->nodes[id];
  if (n->kind == APL_N_LITERAL) return n->lit.count == 1;
  if (n->kind == APL_N_DFN_ARG) {
    if (ctx->dfn_depth == 0) return false;
    const AplDfnFrame *fr = &ctx->dfn_stack[ctx->dfn_depth - 1];
    if (n->flags == 0) return fr->omega.count == 1;
    if (n->flags == 1 && fr->has_alpha) return fr->alpha.count == 1;
    return false;
  }
  if (n->kind == APL_N_VAR) {
    if (ctx->dfn_depth > 0) {
      const AplDfnFrame *fr = &ctx->dfn_stack[ctx->dfn_depth - 1];
      for (uint8_t i = 0; i < fr->nlocals; ++i)
        if (fr->locals[i].hash == n->name_hash && !strcmp(fr->locals[i].name, n->name))
          return !fr->locals[i].is_lazy && fr->locals[i].val.count == 1;
    }
    const AplBinding *b = apl_lookup_var(ctx, n->name, n->name_hash);
    return (b && !b->is_func && b->val.count == 1);
  }
  if (n->kind == APL_N_MONAD) {
    const AplAst *fast = ast; AplExprId fid = n->a;
    resolve_fn(ctx, &fast, &fid);
    const AplNode *fn = &fast->nodes[fid];
    if (fn->kind == APL_N_PRIM && fn->prim == APL_P_TALLY) return true;
    if (fn->kind == APL_N_DERIVED1 &&
        (fn->mod == APL_OP_REDUCE || fn->mod == APL_OP_REDUCE1))
      return true;
    if (fn->kind == APL_N_PRIM && fn->prim >= APL_P_ADD && fn->prim <= APL_P_NOT && fn->prim != APL_P_NE)
      return ast_is_pure_scalar_expr(ctx, ast, n->b, depth + 1);
    return false;
  }
  if (n->kind == APL_N_DYAD) {
    const AplAst *fast = ast; AplExprId fid = n->b;
    resolve_fn(ctx, &fast, &fid);
    const AplNode *fn = &fast->nodes[fid];
    if (fn->kind == APL_N_PRIM && fn->prim >= APL_P_ADD && fn->prim < APL_P_NOT)
      return ast_is_pure_scalar_expr(ctx, ast, n->a, depth + 1) &&
             ast_is_pure_scalar_expr(ctx, ast, n->c, depth + 1);
    return false;
  }
  return false;
}

static int dag_build_expr_d(AplCtx *ctx, const AplAst *ast, AplExprId id, AplDag *d, int depth) {
  if (!id || id >= ast->len || depth > 24) return -1;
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
            strcmp(fr->locals[i].name, n->name) == 0) {
          if (fr->locals[i].is_lazy)
            return dag_build_expr_d(ctx, fr->locals[i].lazy_ast,
                                    fr->locals[i].lazy_expr, d, depth + 1);
          return dag_add_leaf(d, &fr->locals[i].val);
        }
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
    if (depth > 0 && ast_is_pure_scalar_expr(ctx, ast, id, 0)) {
      AplArray sv;
      if (apl_eval_opt(ctx, ast, id, &sv) == APL_OK) {
        int res = (sv.count == 1) ? dag_add_leaf(d, &sv) : -1;
        apl_release(&sv);
        return res;
      }
      return -1;
    }
    int y = dag_build_expr_d(ctx, ast, n->b, d, depth + 1);
    return dag_apply_monad(ctx, ast, n->a, y, d);
  }
  if (n->kind == APL_N_DYAD) {
    if (depth > 0 && ast_is_pure_scalar_expr(ctx, ast, id, 0)) {
      AplArray sv;
      if (apl_eval_opt(ctx, ast, id, &sv) == APL_OK) {
        int res = (sv.count == 1) ? dag_add_leaf(d, &sv) : -1;
        apl_release(&sv);
        return res;
      }
      return -1;
    }
    int y = dag_build_expr_d(ctx, ast, n->c, d, depth + 1);
    int x = dag_build_expr_d(ctx, ast, n->a, d, depth + 1);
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
static unsigned ab_emit_dag_at(AirBuilder *ab, const AplDag *d, unsigned pos,
                               const unsigned *ptr_vars, const unsigned *stride_vars,
                               bool byte_offset, unsigned *nv) {
  DO(d->nnodes, {
    const DagNode *n = &d->nodes[i];
    if (n->kind == D_LEAF) {
      uint8_t l = n->leaf_idx;
      unsigned base = VG(ptr_vars[l]);
      unsigned addr = d->leaves[l].is_scalar ? base
                    : ADD(base, byte_offset ? pos : MUL(pos, VG(stride_vars[l])));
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
              : n->prim == APL_P_POW ? FSQRT(fa)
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

static unsigned ab_emit_dag(AirBuilder *ab, const AplDag *d, unsigned idx,
                            const unsigned *ptr_vars, const unsigned *stride_vars,
                            unsigned *nv) {
  return ab_emit_dag_at(ab, d, idx, ptr_vars, stride_vars, false, nv);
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

/* A native kernel is owned by a cache entry. If the table or a long key
 * cannot be allocated, release the native mapping and let the caller use
 * the ordinary evaluator rather than leaking it or using an incomplete key. */
static AplKernelFn cache_own_kernel(AplCtx *ctx, const uint8_t *key, uint32_t klen,
                                    uint64_t hash, void *rx, size_t size,
                                    AirTierEntry *tier, uint8_t kind) {
  if (rx && cache_insert(ctx, key, klen, hash, rx, size, tier, kind))
    return (AplKernelFn)(uintptr_t)rx;
  if (tier) air_tier_entry_free(tier);
  else if (rx) {
#ifdef _WIN32
    VirtualFree(rx, 0, MEM_RELEASE);
#else
    munmap(rx, size);
#endif
  }
  return NULL;
}

static AplKernelFn compile_and_cache_ex(AplCtx *ctx, AirBuilder *ab,
                                        const uint8_t *key, uint32_t klen,
                                        uint64_t khash, uint8_t kkind,
                                        uint64_t work_elems) {
  double t0 = now_ms();
  AirTarget tgt = host_air_target();
  AirCompileError err = {0};

  /* Opt-in AirCross / typed SIMD SSA compilation (`--cross-ssa`, `]cross-ssa`,
   * or AIR_CROSS_SSA{,_SIMD}=1): allocates cross-block vector/scalar SSA homes
   * directly into resident XMM/YMM/ZMM (x64 SysV) or NEON Q (AArch64) regs. */
  if (ctx->use_cross_ssa &&
      (tgt == AIR_TARGET_X64_SYSV ||
       (tgt == AIR_TARGET_AARCH64 && ctx->cross_ssa_explicit))) {
    AirFunction xf = ab->f;
    AirMachineCode mc = {0};
    xf.is_aot = 1;
    /* Avoid EGRAPH scheduling on x86-64 (OoO x64 prefers fast/full scheduling
     * for both lower compile latency and better steady-state ILP). */
    xf.native_schedule_full = 1;
    int ok = 0, applied = 0;
    if (tgt == AIR_TARGET_X64_SYSV) {
      /* Expose every private scalar AirVar to AirCross so x64_cross_alloc
       * colors both resident ZMM/YMM/XMM homes and callee-saved GPRs together
       * (without this, scalar loop counters fall back to stack homes). */
      AirCrossSource src_stack[64];
      AirCrossSource *srcs = (xf.nvars <= 64u)
          ? src_stack
          : (AirCrossSource *)calloc(xf.nvars, sizeof *srcs);
      AirCrossRequest creq = {.allocate = 1};
      if (srcs) {
        if (xf.nvars <= 64u) memset(srcs, 0, xf.nvars * sizeof *srcs);
        for (unsigned a = 0; a < xf.nvars; ++a) {
          AirType vt = xf.vars[a].type;
          if (vt == AIR_I64 || vt == AIR_U64 || vt == AIR_F64 || vt == AIR_BOOL) {
            srcs[a] = (AirCrossSource){
                .cir = a + 1u, .type = vt, .local = 1,
                .bits = (vt == AIR_BOOL) ? 1u : 64u,
                .is_unsigned = (vt == AIR_U64 || vt == AIR_BOOL) ? 1u : 0u};
          }
        }
        creq.source = srcs;
        creq.count = xf.nvars;
      }
      xf.x64_opt_flags |= AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_VECTOR_SSA |
                          AIR_X64_OPT_CFG_THREAD | AIR_X64_OPT_VIRTUAL_LICM |
                          AIR_X64_OPT_NO_EGRAPH;
      ok = ctx->use_cross_ssa_simd
               ? air_compile_cross_simd(&xf, &mc, NULL, &err, &creq)
               : air_compile_cross(&xf, &mc, NULL, &err, &creq);
      applied = creq.applied;
      if (srcs && srcs != src_stack) free(srcs);
    } else {
      ok = air_compile_detailed(tgt, &xf, &mc, NULL, &err);
      applied = ok;
    }
    if (ok && mc.bytes && mc.size) {
      size_t rx_sz = 0;
      void *rx = publish_rx_code(mc.bytes, mc.size, &rx_sz);
      free(mc.bytes);
      if (rx) {
        ctx->stats.compile_ms += now_ms() - t0;
        ctx->stats.jit_compiles++;
        if (applied) ctx->stats.cross_ssa_hits++;
        return cache_own_kernel(ctx, key, klen, khash, rx, rx_sz, NULL, kkind);
      }
    } else {
      free(mc.bytes);
    }
  }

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
      return cache_own_kernel(ctx, key, klen, khash, entry, 0, te, kkind);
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
  return cache_own_kernel(ctx, key, klen, khash, rx, rx_sz, NULL, kkind);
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
  size_t need = 8u + (d->ct > 0.0 ? sizeof d->ct : 0u)
              + d->nleaves + 4u * d->nnodes;
  if (need > cap) return 0;
  buf[pos++] = kkind;
  buf[pos++] = extra_op;
  buf[pos++] = out_elem;
  buf[pos++] = (uint8_t)((fast ? 1u : 0u) | (d->ct > 0.0 ? 2u : 0u));
  buf[pos++] = d->nnodes;
  buf[pos++] = d->nleaves;
  buf[pos++] = (uint8_t)(root_a >= 0 ? root_a : 255);
  buf[pos++] = (uint8_t)(root_b >= 0 ? root_b : 255);
  if (d->ct > 0.0) {
    memcpy(buf + pos, &d->ct, sizeof d->ct);
    pos += sizeof d->ct;
  }
  for (uint8_t l = 0; l < d->nleaves; ++l)
    buf[pos++] = (uint8_t)((d->leaves[l].elem & 7u) | (d->leaves[l].is_scalar << 3));
  for (uint8_t i = 0; i < d->nnodes; ++i) {
    const DagNode *n = &d->nodes[i];
    buf[pos++] = (uint8_t)((n->kind & 3u) | (n->elem << 2));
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
  int exp;
  return a->elem != APL_F64 || !a->owner ||
         apl_f64_magnitude_exp(a, true, &exp);
}

/* ---- Target-independent scalable SIMD (AIR_SVEC: RVV / std::simd style) ----
 * Emits one length-agnostic vector loop using SVL/SLD/SST/SSPLAT/SLANE/SFMADD/
 * SCMPM/SRED. AIR's block_svec.h specializes it to AVX2 V256 (VL=4 F64), SSE2
 * V128 (VL=2), AArch64 NEON / Wasm SIMD128 (VL=2), or scalar (VL=1) automatically. */

static inline AirType apl_to_air_elem(uint8_t elem) {
  return elem == APL_F64 ? AIR_F64 : AIR_I64;
}

static int prim_to_vec_dyad_op(uint8_t prim, uint8_t elem) {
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

static inline uint8_t rprim_code(uint8_t p) {
  return p == APL_P_ADD ? 0 : p == APL_P_SUB ? 1 : p == APL_P_MUL ? 2
       : p == APL_P_MIN ? 3 : 4;
}

/* Check whether the entire DAG can execute via portable AIR_SVEC registers
 * with zero per-iteration scalar loads or type conversions. */
static bool dag_can_vec(const AplDag *d, int root_id) {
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
            n->prim != APL_P_MOD && n->prim != APL_P_DIV &&
            n->prim != APL_P_POW)
          return false;
      } else {
        if (n->prim != APL_P_ADD && n->prim != APL_P_SUB) return false;
      }
    } else if (n->kind == D_DYAD) {
      if (prim_to_vec_dyad_op(n->prim, elem) < 0) return false;
    }
  }
  return true;
}

/* Check whether every scalar leaf used as the RHS of a floating-point division
 * in `d` is finite and nonzero, allowing loop-invariant reciprocal hoisting
 * (`x ÷ s` -> `x × (1.0 / s)` computed once in block 0, turning vdivpd into vmulpd). */
static bool dag_can_hoist_recip(const AplDag *d, uint8_t target_elem) {
  if (target_elem != APL_F64) return false;
  bool any = false;
  DO(d->nnodes, {
    const DagNode *n = &d->nodes[i];
    if (n->kind == D_DYAD && n->prim == APL_P_DIV) {
      const DagNode *rb = &d->nodes[n->b];
      if (rb->kind == D_LEAF && d->leaves[rb->leaf_idx].is_scalar) {
        double v = apl_read_f64_at(&d->leaves[rb->leaf_idx].arr,
                                   d->leaves[rb->leaf_idx].arr.origin);
        if (!isfinite(v) || v == 0.0) return false;
        any = true;
      }
    }
  });
  return any;
}

/* Hoist and splat all scalar leaves once in block 0 into scalable AIR_SVEC vars.
 * When `recip_v != NULL`, also hoist `SSPLAT(1.0 / sv)` for scalar leaves that
 * appear as divisors of `APL_P_DIV` so inner loops emit FMUL instead of FDIV. */
static void ab_hoist_svec_scalars_ex(AirBuilder *ab, const AplDag *d,
                                     uint8_t target_elem, const unsigned *ptr_v,
                                     unsigned *splat_v, unsigned *recip_v) {
  AirType et = apl_to_air_elem(target_elem);
  bool need_recip[DAG_MAX_LEAVES];
  memset(need_recip, 0, sizeof need_recip);
  if (recip_v && target_elem == APL_F64) {
    DO(d->nnodes, {
      const DagNode *n = &d->nodes[i];
      if (n->kind == D_DYAD && n->prim == APL_P_DIV &&
          d->nodes[n->b].kind == D_LEAF && d->leaves[d->nodes[n->b].leaf_idx].is_scalar)
        need_recip[d->nodes[n->b].leaf_idx] = true;
    });
  }
  DO(d->nleaves, {
    splat_v[i] = 0;
    if (recip_v) recip_v[i] = 0;
    if (!d->leaves[i].is_scalar) continue;
    uint8_t le = d->leaves[i].elem;
    unsigned sv = LD_E(le, VG(ptr_v[i]));
    if (target_elem == APL_F64) sv = TO_F64(sv, le);
    splat_v[i] = VSVEC();
    VS(splat_v[i], SSPLAT(et, sv));
    if (recip_v && need_recip[i]) {
      recip_v[i] = VSVEC();
      VS(recip_v[i], SSPLAT(AIR_F64, FDIV(F(1.0), sv)));
    }
  });
}

static void ab_hoist_svec_scalars(AirBuilder *ab, const AplDag *d,
                                  uint8_t target_elem, const unsigned *ptr_v,
                                  unsigned *splat_v) {
  ab_hoist_svec_scalars_ex(ab, d, target_elem, ptr_v, splat_v, NULL);
}

static unsigned ab_emit_dag_svec_nr(AirBuilder *ab, const AplDag *d,
                                    uint8_t te, bool allow_fma, uint8_t limit,
                                    unsigned boff, const unsigned *ptr_v,
                                    const unsigned *splat_v, const unsigned *recip_v,
                                    unsigned *nv) {
  AirType et = apl_to_air_elem(te);
  DO(limit, {
    const DagNode *n = &d->nodes[i];
    if (n->kind == D_LEAF) {
      uint8_t l = n->leaf_idx;
      if (d->leaves[l].is_scalar) nv[i] = VG(splat_v[l]);
      else nv[i] = SLD(et, boff == UINT_MAX ? VG(ptr_v[l]) : ADD(VG(ptr_v[l]), boff));
    } else if (n->kind == D_MONAD) {
      unsigned va = nv[n->a];
      if (n->prim == APL_P_ADD) nv[i] = va;
      else if (te == APL_F64 && n->prim == APL_P_SUB)
        nv[i] = SLANE(AIR_LANE_XOR, AIR_F64, va, SSPLAT(AIR_I64, U(UINT64_C(0x8000000000000000))));
      else if (te == APL_F64 && n->prim == APL_P_MOD)
        nv[i] = SLANE(AIR_LANE_AND, AIR_F64, va, SSPLAT(AIR_I64, U(UINT64_C(0x7FFFFFFFFFFFFFFF))));
      else if (te == APL_F64 && n->prim == APL_P_DIV)
        nv[i] = SLANE(AIR_LANE_FDIV, AIR_F64, SSPLAT(AIR_F64, F(1.0)), va);
      else if (te == APL_F64 && n->prim == APL_P_POW)
        nv[i] = SLANE(AIR_LANE_FSQRT, AIR_F64, va, va);
      else
        nv[i] = SLANE(AIR_LANE_SUB, AIR_I64, SSPLAT(AIR_I64, I(0)), va);
    } else if (allow_fma && te == APL_F64 && n->prim == APL_P_ADD &&
               d->nodes[n->a].kind == D_DYAD && d->nodes[n->a].prim == APL_P_MUL) {
      nv[i] = SFMADD(AIR_F64, nv[d->nodes[n->a].a], nv[d->nodes[n->a].b], nv[n->b]);
    } else if (allow_fma && te == APL_F64 && n->prim == APL_P_ADD &&
               d->nodes[n->b].kind == D_DYAD && d->nodes[n->b].prim == APL_P_MUL) {
      nv[i] = SFMADD(AIR_F64, nv[d->nodes[n->b].a], nv[d->nodes[n->b].b], nv[n->a]);
    } else if (recip_v && te == APL_F64 && n->prim == APL_P_DIV &&
               d->nodes[n->b].kind == D_LEAF && recip_v[d->nodes[n->b].leaf_idx]) {
      nv[i] = SLANE(AIR_LANE_FMUL, AIR_F64, nv[n->a], VG(recip_v[d->nodes[n->b].leaf_idx]));
    } else {
      nv[i] = SLANE(prim_to_vec_dyad_op(n->prim, te), et, nv[n->a], nv[n->b]);
    }
  });
  return limit ? nv[limit - 1] : 0;
}

static unsigned ab_emit_dag_svec_n(AirBuilder *ab, const AplDag *d,
                                   uint8_t te, bool allow_fma, uint8_t limit,
                                   unsigned boff, const unsigned *ptr_v,
                                   const unsigned *splat_v, unsigned *nv) {
  return ab_emit_dag_svec_nr(ab, d, te, allow_fma, limit, boff, ptr_v, splat_v, NULL, nv);
}

static unsigned ab_emit_dag_svec(AirBuilder *ab, const AplDag *d,
                                 uint8_t te, bool allow_fma, unsigned boff,
                                 const unsigned *ptr_v, const unsigned *splat_v,
                                 unsigned *nv) {
  return ab_emit_dag_svec_nr(ab, d, te, allow_fma, d->nnodes, boff, ptr_v, splat_v, NULL, nv);
}

/* A finite final buffer is not evidence that every primitive was finite.
 * BIGF promotion (or DOMAIN ERROR with bignum disabled) happens before the next
 * primitive. Comparisons, min/max, division and filtering can erase Inf/NaN.
 * Check only DAGs where an intermediate could disappear; common plain maps
 * retain the existing post-kernel finite check and need no extra input pass. */
static bool dag_needs_finite_proof(const AplDag *d, uint64_t discarded) {
  bool risky[DAG_MAX_NODES];
  for (uint8_t i = 0; i < d->nnodes; ++i) {
    const DagNode *n = &d->nodes[i];
    bool child = n->kind != D_LEAF &&
        (risky[n->a] || (n->kind == D_DYAD && risky[n->b]));
    bool may_mask = n->prim == APL_P_MIN || n->prim == APL_P_MAX ||
        n->prim == APL_P_DIV || (n->prim >= APL_P_LT && n->prim <= APL_P_NE) ||
        n->prim == APL_P_AND || n->prim == APL_P_OR || n->prim == APL_P_NOT;
    if (child && may_mask) return true;
    bool creates = n->kind != D_LEAF && n->elem == APL_F64 &&
        (n->prim == APL_P_DIV || n->prim == APL_P_POW ||
         (n->kind == D_DYAD && (n->prim == APL_P_ADD ||
          n->prim == APL_P_SUB || n->prim == APL_P_MUL)));
    risky[i] = child || creates;
    if (risky[i] && (discarded & (UINT64_C(1) << i))) return true;
  }
  return false;
}

/* Conservative powers-of-two magnitude bound |x| <= 2^e, e >= 0.
 * Scan only when a masked arithmetic producer or FMA requires its proof.
 * Use current owner facts (invalidated on reuse/write), not assumptions
 * about a previous invocation of this kernel. All arithmetic on exponents is small signed integer math.
 * Finite ADD/SUB and MUL with bound e <= 1023 cannot round to infinity; sign,
 * absolute value and min/max do not increase that bound. Unknown DIV/SQRT
 * domains are deliberately not proven by a magnitude upper bound alone. */
static bool array_magnitude_exp(const AplArray *a, int *out) {
  if (a->elem != APL_F64) { *out = 64; return true; }
  return apl_f64_magnitude_exp(a, true, out);
}

static bool dag_proves_finite_bound(const AplDag *d, bool scan, int root, int *out) {
  int bound[DAG_MAX_NODES];
  for (uint8_t i = 0; i < d->nnodes; ++i) {
    const DagNode *n = &d->nodes[i];
    if (n->kind == D_LEAF) {
      const AplArray *a = &d->leaves[n->leaf_idx].arr;
      if (a->elem != APL_F64) bound[i] = 64;
      else if (!apl_f64_magnitude_exp(a, scan, &bound[i])) return false;
    } else if (n->elem != APL_F64) {
      bound[i] = 64;
    } else if (n->prim == APL_P_DIV || n->prim == APL_P_POW) {
      return false;
    } else if (n->kind == D_MONAD) {
      if (n->prim != APL_P_ADD && n->prim != APL_P_SUB && n->prim != APL_P_MOD) return false;
      bound[i] = bound[n->a];
    } else {
      int a = bound[n->a], b = bound[n->b], m = MAX2(a, b);
      if (n->prim == APL_P_MUL) bound[i] = a + b;
      else if (n->prim == APL_P_ADD || n->prim == APL_P_SUB) bound[i] = m + 1;
      else if (n->prim == APL_P_MIN || n->prim == APL_P_MAX) bound[i] = m;
      else return false;
      if (bound[i] > 1023) return false;
    }
  }
  *out = bound[root];
  return true;
}

static bool dag_proves_finite(const AplDag *d) {
  int exp;
  return dag_proves_finite_bound(d, true, d->nnodes - 1, &exp);
}

static bool dag_finiteness_guard(const AplCtx *ctx, const AplDag *d, uint64_t discarded) {
  return ctx->fast_math || !dag_needs_finite_proof(d, discarded) || dag_proves_finite(d);
}

static bool dag_has_fma_candidate(const AplDag *d) {
  for (uint8_t i = 0; i < d->nnodes; ++i) {
    const DagNode *n = &d->nodes[i];
    if (n->kind == D_DYAD && n->elem == APL_F64 && n->prim == APL_P_ADD &&
        ((d->nodes[n->a].kind == D_DYAD && d->nodes[n->a].prim == APL_P_MUL) ||
         (d->nodes[n->b].kind == D_DYAD && d->nodes[n->b].prim == APL_P_MUL)))
      return true;
  }
  return false;
}

/* ---- Kernel 1: Fused Pointwise Map (Length-Agnostic AIR_SVEC) ---- */

static AplStatus run_jit_map(AplCtx *ctx, const AplDag *d, int root_id,
                             AplArray *out, bool *handled) {
  if (!d->has_domain || d->count == 0) return APL_OK;
  if (!ctx->force_jit && d->count < ctx->jit_min_elems) return APL_OK;
  if (!dag_finiteness_guard(ctx, d, 0)) return APL_OK;
  uint8_t out_elem = d->nodes[root_id].elem;
  bool use_vec = dag_can_vec(d, root_id);
  /* When all input leaves already carry cached APL_FL_F64_BOUND facts that
   * prove the DAG output finite (<= 2^1023, proved in apl/proofs/Backend.v),
   * skip the in-loop additive finiteness accumulator and post-scan completely:
   * halves FP instructions on SAXPY / linear maps with zero soundness loss. */
  int pre_exp = 0;
  bool pre_finite = !ctx->fast_math && out_elem == APL_F64 &&
                    dag_proves_finite_bound(d, false, root_id, &pre_exp);
  /* Checked pointwise maps use the same separately rounded multiply/add in
   * vector and scalar cleanup lanes. Explicit --fast permits contraction. */
  bool allow_fma = use_vec && ctx->fast_math && !ctx->strict_fp_fold;
  bool allow_recip = use_vec && ctx->fast_math && !ctx->strict_fp_fold &&
                     dag_can_hoist_recip(d, out_elem);
  uint8_t extra = (uint8_t)((use_vec ? 1 : 0) | (allow_fma ? 4 : 0) |
                            (allow_recip ? 8 : 0) | (pre_finite ? 16 : 0));
  uint8_t key[DAG_KEY_MAX];
  uint32_t klen = build_dag_key(key, sizeof key, KERN_MAP, extra,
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

    if (use_vec) {
      AirType et = apl_to_air_elem(out_elem);
      bool inline_fin = (!ctx->fast_math && !pre_finite && out_elem == APL_F64);
      unsigned spl_v[DAG_MAX_LEAVES], rec_v[DAG_MAX_LEAVES];
      ab_hoist_svec_scalars_ex(ab, d, out_elem, ptr_v, spl_v, allow_recip ? rec_v : NULL);
      const unsigned *rvp = allow_recip ? rec_v : NULL;
      unsigned vl = SVL(et), vl4 = SHL(vl, I(2));
      unsigned v_vl = VI64(), n4_v = VI64(), n1_v = VI64();
      unsigned dp_v = VI64(), dp_end_v = VI64(), lp_v[DAG_MAX_LEAVES];
      unsigned v_chk = 0, s_chk = 0;
      unsigned n4 = BAND(VG(n_v), SUB(I(0), vl4));
      VS(v_vl, vl);
      VS(n4_v, n4);
      VS(n1_v, BAND(VG(n_v), SUB(I(0), vl)));
      VS(dp_v, VG(dst_v));
      VS(dp_end_v, ADD(VG(dst_v), SHL(n4, I(3))));
      DO(d->nleaves, {
        if (!d->leaves[i].is_scalar) { lp_v[i] = VI64(); VS(lp_v[i], VG(ptr_v[i])); }
        else lp_v[i] = ptr_v[i];
      });
      if (inline_fin) {
        /* IEEE-754 additive finiteness accumulator: any ±Inf or NaN lane makes
         * the sum non-finite (rchk - rchk != 0.0) without paying 2 extra FMAs
         * per loop iteration; rare overflow on huge finite arrays falls back to
         * exact element-wise verification. */
        v_chk = VSVEC(); s_chk = VF64();
        VS(v_chk, SSPLAT(AIR_F64, F(0.0)));
        VS(s_chk, F(0.0));
      }
      END_NEXT(ent);

      BLK(vh4);   END_JNZ(vh4,   ULT(VG(dp_v), VG(dp_end_v)));
      BLK(seti);  VS(i_v, VG(n4_v)); END_NEXT(seti);
      BLK(vh1);   END_JNZ(vh1,   ULT(VG(i_v), VG(n1_v)));
      BLK(thead); END_JNZ(thead, ULT(VG(i_v), VG(n_v)));
      BLK(exit);
      if (inline_fin) {
        unsigned rchk = FADD(SRED(AIR_LANE_FADD, AIR_F64, VG(v_chk)), VG(s_chk));
        unsigned rdiff = FSUB(rchk, rchk);
        END_RET(exit, FNE(rdiff, F(0.0))); /* 1 iff rchk is ±Inf or NaN */
      } else {
        END_RET(exit, I(0));
      }

      /* 4x unrolled length-agnostic pointer-stepped vector body (4*VL elems/iter):
       * stepping base pointers by 4*vbytes lets lanes 1..3 fold constant 1x/2x/3x
       * byte displacements directly into [ptr + imm] on x64 and AArch64. */
      BLK(vb4);
      unsigned vb_c  = SHL(SVL(et), I(3));
      unsigned vb2_c = SHL(vb_c, I(1));
      unsigned vb3_c = ADD(vb2_c, vb_c);
      unsigned vb4_c = SHL(vb_c, I(2));
      unsigned dp = VG(dp_v);
      unsigned vn0[DAG_MAX_NODES], vn1[DAG_MAX_NODES], vn2[DAG_MAX_NODES], vn3[DAG_MAX_NODES];
      (void)ab_emit_dag_svec_nr(ab, d, out_elem, allow_fma, d->nnodes, UINT_MAX, lp_v, spl_v, rvp, vn0);
      SST(et, dp, vn0[root_id]);
      (void)ab_emit_dag_svec_nr(ab, d, out_elem, allow_fma, d->nnodes, vb_c, lp_v, spl_v, rvp, vn1);
      SST(et, ADD(dp, vb_c), vn1[root_id]);
      (void)ab_emit_dag_svec_nr(ab, d, out_elem, allow_fma, d->nnodes, vb2_c, lp_v, spl_v, rvp, vn2);
      SST(et, ADD(dp, vb2_c), vn2[root_id]);
      (void)ab_emit_dag_svec_nr(ab, d, out_elem, allow_fma, d->nnodes, vb3_c, lp_v, spl_v, rvp, vn3);
      SST(et, ADD(dp, vb3_c), vn3[root_id]);
      if (inline_fin) {
        unsigned p01 = SLANE(AIR_LANE_FADD, AIR_F64, vn0[root_id], vn1[root_id]);
        unsigned p23 = SLANE(AIR_LANE_FADD, AIR_F64, vn2[root_id], vn3[root_id]);
        VS(v_chk, SLANE(AIR_LANE_FADD, AIR_F64, VG(v_chk), SLANE(AIR_LANE_FADD, AIR_F64, p01, p23)));
      }
      VS(dp_v, ADD(dp, vb4_c));
      DO(d->nleaves, {
        if (!d->leaves[i].is_scalar)
          VS(lp_v[i], ADD(VG(lp_v[i]), vb4_c));
      });
      END_JMP(vb4, vh4);

      BLK(vb1);
      unsigned iv1 = VG(i_v), bo1s = SHL(iv1, I(3)), vn1s[DAG_MAX_NODES];
      (void)ab_emit_dag_svec_nr(ab, d, out_elem, allow_fma, d->nnodes, bo1s, ptr_v, spl_v, rvp, vn1s);
      SST(et, ADD(VG(dst_v), bo1s), vn1s[root_id]);
      if (inline_fin)
        VS(v_chk, SLANE(AIR_LANE_FADD, AIR_F64, VG(v_chk), vn1s[root_id]));
      VS(i_v, ADD(iv1, VG(v_vl)));
      END_JMP(vb1, vh1);

      BLK(tbody);
      unsigned it = VG(i_v), sn[DAG_MAX_NODES];
      (void)ab_emit_dag(ab, d, it, ptr_v, str_v, sn);
      ST_E(out_elem, IDX8(VG(dst_v), it), sn[root_id]);
      if (inline_fin)
        VS(s_chk, FADD(VG(s_chk), sn[root_id]));
      VS(i_v, ADD(it, I(1)));
      END_JMP(tbody, thead);

      PATCH(vh4, vb4); PATCH(vh1, vb1); PATCH(thead, tbody);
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
  int64_t nonfin = fn(out->owner->data, ptrs, strides, d->count, 0, 0);
  if (!ctx->fast_math && out_elem == APL_F64) {
    if (pre_finite) {
      apl_f64_set_bound(out, pre_exp);
    } else {
      if ((!use_vec || nonfin != 0) && !verify_f64_array_finite(out)) {
        apl_release(out);
        return APL_OK; /* replay on ref evaluator for exact DOMAIN ERROR */
      }
      if (!(out->owner->flags & APL_FL_F64_BOUND)) {
        int exp;
        if (dag_proves_finite_bound(d, false, root_id, &exp))
          apl_f64_set_bound(out, exp);
      }
    }
  }
  if (d->nodes[root_id].range_ok && out->owner && out_elem != APL_F64) {
    out->owner->range_known = 1;
    out->owner->lo = d->nodes[root_id].lo;
    out->owner->hi = d->nodes[root_id].hi;
  }
  ctx->stats.jit_runs++;
  if (use_vec) ctx->stats.simd_runs++;
  ctx->stats.fused_ops += d->nnodes;
  *handled = true;
  return APL_OK;
}

/* ---- Kernel 2: Fused Map-Reduce (`+/ A×B`, `A (+/ (×⍨ -)) B`, `+/ A>B`) ---- */

/* Unsigned magnitude handles INT64_MIN without evaluating signed -MIN. */
static uint64_t i64_magnitude(int64_t v) {
  return v < 0 ? (uint64_t)(-(v + 1)) + 1u : (uint64_t)v;
}

static bool prove_reduce_i64_safe(uint8_t rprim, const DagNode *n, uint64_t count) {
  if (!n->range_ok) return false;
  if (rprim == APL_P_MIN || rprim == APL_P_MAX) return true;
  if (rprim == APL_P_ADD || rprim == APL_P_SUB) {
    uint64_t a0 = i64_magnitude(n->lo), a1 = i64_magnitude(n->hi);
    uint64_t m = MAX2(a0, a1);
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

/* A value in Grid is an integer times 2^q, with absolute integer units <= m.
 * Bound *all* mapped values and *all* partial sums, not merely the answer.
 * Refuse subnormal intermediates and signed-zero ambiguity. A failed trial
 * only selects the normal ordered implementation, never an approximate one. */
#define GRID_MAX ((UINT64_C(1) << 53) - 1)
typedef struct { uint64_t m; int q; bool neg, zero; } SumGrid;

static bool grid_fits(SumGrid g) {
  return g.m <= GRID_MAX && g.q >= -1022 && g.q <= 1023 &&
         (!g.m || g.q + 63 - (int)__builtin_clzll(g.m) <= 1023);
}

static bool grid_leaf(const AplArray *a, SumGrid *g) {
  if (!a->owner || !a->count) return false;
  if (IS_INT(a->elem) && a->count == 1) {
    int64_t x = apl_read_i64_at(a, a->origin);
    *g = (SumGrid){i64_magnitude(x), 0, x < 0, x == 0};
    return grid_fits(*g);
  }
  if (a->elem != APL_F64 || a->owner->elem != APL_F64 || !a->contiguous ||
      a->owner->range_known || sizeof(double) != sizeof(uint64_t)) return false;
  AplBuf *b = a->owner;
  if (b->flags & APL_FL_GRID) {
    if (!b->f64_grid) return false;
    *g = (SumGrid){b->f64_grid & GRID_MAX, (int)(b->f64_grid >> 53) - 1023,
                   !!(b->flags & APL_FL_GRID_NEG), !!(b->flags & APL_FL_GRID_ZERO)};
    return true;
  }
  /* A subview can use the owner's conservative certificate. Never cache a
   * subview's facts as global, or scan outside the initialized logical view. */
  bool full = a->origin == 0 && a->count == b->nelems;
  if (!full && a->count != 1) return false;
  uint64_t max_bits = 0;
  int grid = 1023;
  bool neg = false, zero = false, ok = true;
  const uint8_t *p = b->data + a->origin;
  for (uint64_t i = 0; i < a->count; i++) {
    uint64_t bits;
    memcpy(&bits, p + 8*i, 8);
    uint64_t mag = bits & UINT64_C(0x7fffffffffffffff);
    if (!mag) {
      if (bits) { ok = false; break; } /* negative zero */
      zero = true; continue;
    }
    int biased = (int)(mag >> 52);
    if (!biased || biased == 2047) { ok = false; break; }
    uint64_t mant = (mag & (UINT64_C(0xfffffffffffff))) | (UINT64_C(1) << 52);
    int q = biased - 1075 + (int)__builtin_ctzll(mant);
    if (q < grid) grid = q;
    if (mag > max_bits) max_bits = mag;
    if (grid < -1022 || (int)(max_bits >> 52) - 1023 - grid >= 53) {
      ok = false; break;
    }
    neg |= bits >> 63;
  }
  uint64_t m = 0;
  if (ok && max_bits) {
    uint64_t mant = (max_bits & UINT64_C(0xfffffffffffff)) | (UINT64_C(1) << 52);
    /* The early bit-width check guarantees shift is in [0,52]. */
    m = mant >> (grid - ((int)(max_bits >> 52) - 1075));
  }
  if (!max_bits) grid = 0;
  if (full) {
    b->f64_grid = ok ? (((uint64_t)(grid + 1023) << 53) | m) : 0;
    b->flags |= APL_FL_GRID;
    if (neg) b->flags |= APL_FL_GRID_NEG;
    if (zero) b->flags |= APL_FL_GRID_ZERO;
  }
  *g = (SumGrid){m, grid, neg, zero};
  return ok;
}

static bool grid_add_bound(SumGrid a, SumGrid b, SumGrid *g) {
  if (!a.m) { *g=b; return true; }
  if (!b.m) { *g=a; return true; }
  if (a.q < b.q) { SumGrid tmp=a; a=b; b=tmp; }
  unsigned shift = (unsigned)(a.q - b.q);
  if (shift >= 53 || a.m > ((GRID_MAX - b.m) >> shift)) return false;
  g->m=(a.m << shift) + b.m; g->q=b.q;
  return true;
}

static bool dag_sum_grid(const AplDag *d, int root, double *post_limit) {
  *post_limit = 0.0;
#if defined(FE_TONEAREST) && FLT_RADIX == 2 && DBL_MANT_DIG == 53 && DBL_MAX_EXP == 1024 && !defined(__FAST_MATH__)
  if (d->count < 32 || !dag_can_vec(d, root) || fegetround() != FE_TONEAREST) return false;
  SumGrid gs[DAG_MAX_NODES];
  for (int i=0; i<=root; ++i) {
    const DagNode *n=&d->nodes[i];
    SumGrid *v=&gs[i];
    if (n->kind == D_LEAF) {
      if (!grid_leaf(&d->leaves[n->leaf_idx].arr, v)) return false;
    } else if (n->kind == D_MONAD && n->prim == APL_P_ADD) {
      *v=gs[n->a];
    } else if (n->kind == D_DYAD) {
      SumGrid a=gs[n->a], b=gs[n->b];
      if (n->prim == APL_P_ADD || n->prim == APL_P_SUB) {
        if (!grid_add_bound(a,b,v)) return false;
        v->neg=a.neg || (n->prim == APL_P_SUB ? b.m!=0 : b.neg);
        v->zero=true; /* cancellation possible; in round-to-nearest it yields +0 */
      } else if (n->prim == APL_P_MUL) {
        if (n->a != n->b && ((a.neg && b.zero) || (b.neg && a.zero))) return false;
        if (a.m && b.m > GRID_MAX / a.m) return false;
        *v=(SumGrid){a.m*b.m, a.q+b.q, n->a!=n->b && (a.neg||b.neg), a.zero||b.zero};
      } else return false;
      if (!grid_fits(*v)) return false;
    } else return false;
  }
  SumGrid g=gs[root];
  if (!g.m || d->count <= GRID_MAX/g.m) {
    g.m *= d->count;
    return grid_fits(g);
  }
  /* For nonnegative terms a provisional result strictly below 2^53 grid
   * units is also a complete certificate. Every subtotal is monotone: once
   * a partial computation reaches that exact cutoff, no further nonnegative
   * addition or correctly rounded merge can return below it. Therefore all
   * intermediate sums of an accepted result were representable, including
   * every left-fold prefix. Keep a factor-of-two margin against FP overflow
   * even in a rejected trial. Never publish an uncertified native result. */
  int top = g.q + 63 - (int)__builtin_clzll(g.m);
  int count_bits = 64 - (int)__builtin_clzll(d->count - 1);
  if (g.neg || g.q + 53 > 1023 || top + count_bits > 1021) return false;
  *post_limit = ldexp(1.0, g.q + 53);
  return true;
#else
  (void)d; (void)root; return false;
#endif
}

/* A provisional computation must not leak traps or sticky status to the
 * eventual ordered path (including observers in an explicitly bound FFI).
 * Save before trying feholdexcept: a failed setup need not be atomic. Keep
 * ordinary non-speculative kernels entirely outside this save/restore path. */
static AplStatus finish_grid_trial(AplCtx *ctx, bool *handled, fenv_t *original,
                                   bool held, AplStatus status) {
#if defined(FE_INEXACT) && defined(FE_TONEAREST) && !defined(AIRPL_NO_TRIAL_FENV)
  if (held && fesetenv(original) != 0) {
    *handled = true; /* Never silently retry with unknown FP controls. */
    return apl_set_err(ctx, APL_ERR_UNSUPPORTED,
                       "SYSTEM ERROR: could not restore floating-point environment");
  }
#else
  (void)ctx; (void)handled; (void)original; (void)held;
#endif
  return status;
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
  uint64_t discarded = (rprim == APL_P_MIN || rprim == APL_P_MAX)
      ? UINT64_C(1) << root_id : 0;
  if (!dag_finiteness_guard(ctx, d, discarded)) return APL_OK;

  /* Only the checked throughput policy permits reassociating rounded sums
   * and products; subtraction and strict-fp keep the previous right fold. */
  bool ordered = apl_ordered_vector_fold(ctx) && out_elem == APL_F64 &&
                 (rprim == APL_P_ADD || rprim == APL_P_MUL);
  bool forward = (!ctx->strict_fp_fold || out_elem == APL_I64) && rprim != APL_P_SUB;
  int rlop = prim_to_vec_dyad_op(rprim, out_elem);
  double post_limit = 0.0;
  bool exact_sum = ordered && rprim == APL_P_ADD && dag_sum_grid(d, root_id, &post_limit);
  fenv_t original;
  bool held = false;
  if (post_limit) {
#if defined(FE_INEXACT) && defined(FE_TONEAREST) && !defined(AIRPL_NO_TRIAL_FENV)
    if (fegetenv(&original) == 0) {
      fenv_t tmp;
      if (feholdexcept(&tmp) == 0) held = true;
      else {
        AplStatus restore = finish_grid_trial(ctx, handled, &original, true, APL_OK);
        if (restore != APL_OK) return restore;
      }
    }
#endif
    if (!held) { post_limit = 0.0; exact_sum = false; }
  }
select_fold_kernel: ;
  bool use_vec = (!ordered || exact_sum) && forward && rlop >= 0 && d->count >= 4 && dag_can_vec(d, root_id);
  /* Small pointwise maps on contiguous F64 operands can share one byte offset
   * across all leaves, including a scalar broadcast. Never use packed offsets
   * on general views. Cap unrolling to keep native code size under control. */
  bool ordered_packed = ordered && !exact_sum && d->nnodes <= 8 && d->nleaves <= 4 && dag_can_vec(d, root_id);
  bool root_mul = rn->kind == D_DYAD && rn->prim == APL_P_MUL &&
      root_id == (int)(d->nnodes - 1);
  bool allow_fma = use_vec && !ordered && !ctx->strict_fp_fold && out_elem == APL_F64 &&
      ((rprim == APL_P_ADD && root_mul) || dag_has_fma_candidate(d)) &&
      (ctx->fast_math || dag_proves_finite(d));
  bool fuse_fma = allow_fma && rprim == APL_P_ADD && root_mul;
  uint8_t extra = (uint8_t)(rprim_code(rprim) | (forward ? 8 : 0) |
                            (use_vec ? 16 : 0) | (allow_fma ? 32 : 0) |
                            (fuse_fma ? 64 : 0) | (ordered_packed ? 128 : 0));
  uint8_t key[DAG_KEY_MAX];
  uint32_t klen = build_dag_key(key, sizeof key, KERN_REDUCE, extra,
                                out_elem, ctx->fast_math, d, root_id, -1);
  if (!klen) return finish_grid_trial(ctx, handled, &original, held, APL_OK);
  uint64_t kh = fnv64(key, klen);
  AplKernelFn fn = NULL;
  AplKernelEntry *ce = cache_lookup(ctx, key, klen, kh);
  if (ce) {
    fn = cache_hit_fn(ctx, ce, d->count);
  } else {
    AB_BEGIN(4);
    AirType aty = (out_elem == APL_F64) ? AIR_F64 : AIR_I64;
    if (use_vec) {
      BLK(ent);
      unsigned dst_v, n_v, ptr_v[DAG_MAX_LEAVES], str_v[DAG_MAX_LEAVES], spl_v[DAG_MAX_LEAVES];
      ab_hoist_dag_params(ab, d, &dst_v, &n_v, ptr_v, str_v);
      ab_hoist_svec_scalars(ab, d, out_elem, ptr_v, spl_v);
      unsigned vl = SVL(aty), vl4 = SHL(vl, I(2));
      unsigned v_vl = VI64(), n4_v = VI64(), n1_v = VI64(), i_v = VI64();
      unsigned lp_v[DAG_MAX_LEAVES], end_v = VI64();
      unsigned vacc0_v = VSVEC(), vacc1_v = VSVEC(), vacc2_v = VSVEC(), vacc3_v = VSVEC();
      unsigned acc_v = VAR(aty);
      unsigned n4 = BAND(VG(n_v), SUB(I(0), vl4));
      int l0 = -1;
      VS(v_vl, vl);
      VS(n4_v, n4);
      VS(n1_v, BAND(VG(n_v), SUB(I(0), vl)));
      DO(d->nleaves, {
        if (!d->leaves[i].is_scalar) {
          lp_v[i] = VI64();
          VS(lp_v[i], VG(ptr_v[i]));
          if (l0 < 0) l0 = (int)i;
        } else lp_v[i] = ptr_v[i];
      });
      unsigned bo_v = 0;
      if (l0 >= 0) {
        VS(end_v, ADD(VG(ptr_v[l0]), SHL(n4, I(3))));
      } else {
        bo_v = VI64();
        VS(bo_v, I(0));
        VS(end_v, SHL(n4, I(3)));
      }
      /* Seed neutral identity (or element 0 for min/max) so any runtime VL works! */
      unsigned init_s;
      if (rprim == APL_P_ADD)      init_s = (out_elem == APL_F64) ? F(0.0) : I(0);
      else if (rprim == APL_P_MUL) init_s = (out_elem == APL_F64) ? F(1.0) : I(1);
      else {
        unsigned n0[DAG_MAX_NODES];
        (void)ab_emit_dag(ab, d, I(0), ptr_v, str_v, n0);
        init_s = n0[root_id];
      }
      unsigned vinit = SSPLAT(aty, init_s);
      VS(vacc0_v, vinit); VS(vacc1_v, vinit);
      VS(vacc2_v, vinit); VS(vacc3_v, vinit);
      END_NEXT(ent);

      BLK(vh4);  END_JNZ(vh4, ULT(VG(l0 >= 0 ? lp_v[l0] : bo_v), VG(end_v)));
      BLK(seti); VS(i_v, VG(n4_v)); END_NEXT(seti);
      BLK(vh1);  END_JNZ(vh1, ULT(VG(i_v), VG(n1_v)));

      BLK(hmerge);
      unsigned m01 = SLANE(rlop, aty, VG(vacc0_v), VG(vacc1_v));
      unsigned m23 = SLANE(rlop, aty, VG(vacc2_v), VG(vacc3_v));
      VS(acc_v, SRED(rlop, aty, SLANE(rlop, aty, m01, m23)));
      END_NEXT(hmerge);

      BLK(thead); END_JNZ(thead, ULT(VG(i_v), VG(n_v)));
      BLK(exit);  ST_E(out_elem, VG(dst_v), VG(acc_v)); END_RET(exit, I(0));

      /* 4-accumulator 4*VL pointer-stepped vector loop hides 4-cycle FMA/FADD
       * latency across dual SIMD pipelines while folding 1x/2x/3x byte
       * displacements directly into [ptr + imm] on x64 and AArch64. */
      BLK(vb4);
      unsigned vb_c  = SHL(SVL(aty), I(3));
      unsigned vb2_c = SHL(vb_c, I(1));
      unsigned vb3_c = ADD(vb2_c, vb_c);
      unsigned vb4_c = SHL(vb_c, I(2));
      unsigned b0[DAG_MAX_NODES], b1[DAG_MAX_NODES], b2[DAG_MAX_NODES], b3[DAG_MAX_NODES];
      if (fuse_fma) {
        (void)ab_emit_dag_svec_n(ab, d, out_elem, true, (uint8_t)root_id, UINT_MAX, lp_v, spl_v, b0);
        VS(vacc0_v, SFMADD(AIR_F64, b0[rn->a], b0[rn->b], VG(vacc0_v)));
        (void)ab_emit_dag_svec_n(ab, d, out_elem, true, (uint8_t)root_id, vb_c, lp_v, spl_v, b1);
        VS(vacc1_v, SFMADD(AIR_F64, b1[rn->a], b1[rn->b], VG(vacc1_v)));
        (void)ab_emit_dag_svec_n(ab, d, out_elem, true, (uint8_t)root_id, vb2_c, lp_v, spl_v, b2);
        VS(vacc2_v, SFMADD(AIR_F64, b2[rn->a], b2[rn->b], VG(vacc2_v)));
        (void)ab_emit_dag_svec_n(ab, d, out_elem, true, (uint8_t)root_id, vb3_c, lp_v, spl_v, b3);
        VS(vacc3_v, SFMADD(AIR_F64, b3[rn->a], b3[rn->b], VG(vacc3_v)));
      } else {
        (void)ab_emit_dag_svec(ab, d, out_elem, allow_fma, UINT_MAX, lp_v, spl_v, b0);
        VS(vacc0_v, SLANE(rlop, aty, VG(vacc0_v), b0[root_id]));
        (void)ab_emit_dag_svec(ab, d, out_elem, allow_fma, vb_c, lp_v, spl_v, b1);
        VS(vacc1_v, SLANE(rlop, aty, VG(vacc1_v), b1[root_id]));
        (void)ab_emit_dag_svec(ab, d, out_elem, allow_fma, vb2_c, lp_v, spl_v, b2);
        VS(vacc2_v, SLANE(rlop, aty, VG(vacc2_v), b2[root_id]));
        (void)ab_emit_dag_svec(ab, d, out_elem, allow_fma, vb3_c, lp_v, spl_v, b3);
        VS(vacc3_v, SLANE(rlop, aty, VG(vacc3_v), b3[root_id]));
      }
      if (l0 >= 0) {
        DO(d->nleaves, {
          if (!d->leaves[i].is_scalar)
            VS(lp_v[i], ADD(VG(lp_v[i]), vb4_c));
        });
      } else {
        VS(bo_v, ADD(VG(bo_v), vb4_c));
      }
      END_JMP(vb4, vh4);

      BLK(vb1);
      unsigned iv1 = VG(i_v), bo1s = SHL(iv1, I(3)), b1s[DAG_MAX_NODES];
      if (fuse_fma) {
        (void)ab_emit_dag_svec_n(ab, d, out_elem, true, (uint8_t)root_id, bo1s, ptr_v, spl_v, b1s);
        VS(vacc0_v, SFMADD(AIR_F64, b1s[rn->a], b1s[rn->b], VG(vacc0_v)));
      } else {
        (void)ab_emit_dag_svec(ab, d, out_elem, allow_fma, bo1s, ptr_v, spl_v, b1s);
        VS(vacc0_v, SLANE(rlop, aty, VG(vacc0_v), b1s[root_id]));
      }
      VS(i_v, ADD(iv1, VG(v_vl)));
      END_JMP(vb1, vh1);

      BLK(tbody);
      unsigned it = VG(i_v), sn[DAG_MAX_NODES];
      (void)ab_emit_dag(ab, d, it, ptr_v, str_v, sn);
      VS(acc_v, ab_emit_reduce_step(ab, rprim, out_elem, VG(acc_v), sn[root_id]));
      VS(i_v, ADD(it, I(1)));
      END_JMP(tbody, thead);

      PATCH(vh4, vb4); PATCH(vh1, vb1); PATCH(thead, tbody);
    } else if (ordered_packed) {
      /* One accumulator, four consecutive elements. Unrolling only address
       * generation and the loop branch must not produce a partial-sum tree. */
      BLK(ent);
      unsigned dst_v, n_v, ptr_v[DAG_MAX_LEAVES], str_v[DAG_MAX_LEAVES];
      ab_hoist_dag_params(ab, d, &dst_v, &n_v, ptr_v, str_v);
      unsigned pos = VI64(), end4 = VI64(), end1 = VI64(), acc = VAR(AIR_F64);
      unsigned n = VG(n_v), terms[DAG_MAX_NODES];
      ab_emit_dag_at(ab, d, I(0), ptr_v, str_v, true, terms);
      VS(acc, terms[root_id]); VS(pos, I(8));
      VS(end4, ADD(I(8), SHL(BAND(SUB(n, I(1)), I(-4)), I(3))));
      VS(end1, SHL(n, I(3))); END_NEXT(ent);
      BLK(h4); END_JNZ(h4, ULT(VG(pos), VG(end4)));
      BLK(h1); END_JNZ(h1, ULT(VG(pos), VG(end1)));
      BLK(exit); ST_E(APL_F64, VG(dst_v), VG(acc)); END_RET(exit, I(0));
      BLK(b4); unsigned p = VG(pos), a = VG(acc);
      for (unsigned j = 0; j < 4; ++j) {
        ab_emit_dag_at(ab, d, j == 0 ? p : ADD(p, I(8 * j)), ptr_v, str_v, true, terms);
        a = ab_emit_reduce_step(ab, rprim, APL_F64, a, terms[root_id]);
      }
      VS(acc, a); VS(pos, ADD(p, I(32))); END_JMP(b4, h4);
      BLK(b1); unsigned q = VG(pos);
      ab_emit_dag_at(ab, d, q, ptr_v, str_v, true, terms);
      VS(acc, ab_emit_reduce_step(ab, rprim, APL_F64, VG(acc), terms[root_id]));
      VS(pos, ADD(q, I(8))); END_JMP(b1, h1);
      PATCH(h4, b4); PATCH(h1, b1);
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
    if (!fn) return finish_grid_trial(ctx, handled, &original, held, APL_OK);
  }

  AplStatus st = apl_alloc(ctx, out_elem, 0, NULL, out);
  if (st != APL_OK) { *handled = true; return finish_grid_trial(ctx, handled, &original, held, st); }
  const void *ptrs[DAG_MAX_LEAVES];
  int64_t strides[DAG_MAX_LEAVES];
  prepare_leaf_args(d, ptrs, strides);
  (void)fn(out->owner->data, ptrs, strides, d->count, 0, 0);
  if (held) {
    double actual = PTR_F64(out)[0];
    bool accepted = actual >= 0.0 && actual < post_limit;
    st = finish_grid_trial(ctx, handled, &original, true, APL_OK);
    held = false;
    if (st != APL_OK) { apl_release(out); return st; }
    if (!accepted) {
      apl_release(out);
      post_limit = 0.0;
      exact_sum = false;
      goto select_fold_kernel; /* Retry outside hold; genuine flags/traps are retained. */
    }
  }
  if (!ctx->fast_math && !verify_f64_array_finite(out)) {
    apl_release(out);
    return APL_OK;
  }
  apl_update_i64_range(out);
  ctx->stats.jit_runs++;
  if (use_vec) ctx->stats.simd_runs++;
  ctx->stats.fused_ops += d->nnodes + 1;
  *handled = true;
  return APL_OK;
}

/* Recognize pure pointwise arithmetic without evaluating it. In particular,
 * neither foreign calls, assignments nor an arbitrary user function may run
 * while probing for a pair. Deferred locals follow the same grammar. */
static int pair_pointwise(AplCtx *ctx, const AplAst *ast, AplExprId id,
                          AplDag *d, unsigned depth) {
  if (!id || id >= ast->len || depth > 24) return -1;
  const AplNode *n = &ast->nodes[id];
  const AplArray *a = NULL;
  const AplDfnFrame *fr = ctx->dfn_depth ? &ctx->dfn_stack[ctx->dfn_depth-1] : NULL;
  if (n->kind == APL_N_LITERAL) a = &n->lit;
  else if (n->kind == APL_N_DFN_ARG && fr) {
    if (!n->flags) a = &fr->omega;
    else if (n->flags == 1 && fr->has_alpha) a = &fr->alpha;
  } else if (n->kind == APL_N_VAR) {
    if (!strncmp(n->name,"⎕",3)) return -1;
    if (fr) for (unsigned i = 0; i < fr->nlocals; ++i) {
      const AplDfnLocal *v = &fr->locals[i];
      if (v->hash != n->name_hash || strcmp(v->name, n->name)) continue;
      if (v->is_lazy) return pair_pointwise(ctx,v->lazy_ast,v->lazy_expr,d,depth+1);
      a = &v->val; break;
    }
    if (!a) {
      AplBinding *v = apl_lookup_var(ctx,n->name,n->name_hash);
      if (v && !v->is_func) a = &v->val;
    }
  } else if (n->kind == APL_N_DYAD && ast->nodes[n->b].kind == APL_N_PRIM) {
    unsigned p = ast->nodes[n->b].prim;
    if (p != APL_P_ADD && p != APL_P_SUB && p != APL_P_MUL) return -1;
    int r = pair_pointwise(ctx,ast,n->c,d,depth+1);
    if (r < 0) return -1;
    int l = pair_pointwise(ctx,ast,n->a,d,depth+1);
    return dag_add_dyad(ctx,d,p,l,r);
  }
  if (!a || a->elem != APL_F64 || !a->owner || !a->contiguous || a->rank > 1 ||
      (!a->rank ? a->count != 1 : a->count < 2)) return -1;
  return dag_add_leaf(d,a);
}

static AplExprId simple_sum_arg(const AplAst *ast, AplExprId id) {
  const AplNode *n = &ast->nodes[id];
  if (n->kind != APL_N_MONAD) return 0;
  const AplNode *f = &ast->nodes[n->a];
  if (f->kind != APL_N_DERIVED1 || (f->mod != APL_OP_REDUCE && f->mod != APL_OP_REDUCE1))
    return 0;
  const AplNode *p = &ast->nodes[f->a];
  return p->kind == APL_N_PRIM && p->prim == APL_P_ADD ? n->b : 0;
}

static AplKernelFn pair_sum_kernel(AplCtx *ctx, const AplDag *d, int rr, int lr) {
  uint8_t key[DAG_KEY_MAX];
  uint32_t len = build_dag_key(key,sizeof key,KERN_ORDERED_PAIR,0,APL_F64,false,d,rr,lr);
  if (!len) return NULL;
  uint64_t hash = fnv64(key,len);
  AplKernelEntry *ce = cache_lookup(ctx,key,len,hash);
  if (ce) return cache_hit_fn(ctx,ce,d->count);
  AB_BEGIN(4);
  BLK(ent);
  unsigned dst,n,ptr[DAG_MAX_LEAVES],str[DAG_MAX_LEAVES],val[DAG_MAX_NODES];
  ab_hoist_dag_params(ab,d,&dst,&n,ptr,str);
  unsigned pos=VI64(), end=VI64(), end4=VI64(), ar=VAR(AIR_F64), al=VAR(AIR_F64);
  ab_emit_dag_at(ab,d,I(0),ptr,str,true,val);
  VS(ar,val[rr]); VS(al,val[lr]); VS(pos,I(8)); VS(end,SHL(VG(n),I(3)));
  VS(end4,ADD(I(8),SHL(BAND(SUB(VG(n),I(1)),I(-4)),I(3)))); END_NEXT(ent);
  BLK(h4); END_JNZ(h4,ULT(VG(pos),VG(end4)));
  BLK(h1); END_JNZ(h1,ULT(VG(pos),VG(end)));
  BLK(done); ST_E(APL_F64,VG(dst),VG(ar)); ST_E(APL_F64,ADD(VG(dst),I(8)),VG(al));
  END_RET(done,I(0));
  /* Two serial chains, never eight partials: unrolling does not change
   * which rounded accumulator feeds the next term of either sum. */
  BLK(b4); unsigned p=VG(pos), ra=VG(ar),la=VG(al);
  for(unsigned j=0;j<4;++j) {
    ab_emit_dag_at(ab,d,j?ADD(p,I(8*j)):p,ptr,str,true,val);
    ra=FADD(ra,val[rr]); la=FADD(la,val[lr]);
  }
  VS(ar,ra); VS(al,la); VS(pos,ADD(p,I(32))); END_JMP(b4,h4);
  BLK(b1); unsigned q=VG(pos);
  ab_emit_dag_at(ab,d,q,ptr,str,true,val);
  VS(ar,FADD(VG(ar),val[rr])); VS(al,FADD(VG(al),val[lr]));
  VS(pos,ADD(q,I(8))); END_JMP(b1,h1); PATCH(h4,b4); PATCH(h1,b1);
  AplKernelFn fn=compile_and_cache_ex(ctx,ab,key,len,hash,KERN_ORDERED_PAIR,d->count);
  AB_END();
  return fn;
}

bool apl_jit_pair_sums(AplCtx *ctx, const AplAst *ast, AplExprId right,
                       AplExprId left, double result[2]) {
  if (!ctx->use_jit || ctx->fast_math || !apl_ordered_vector_fold(ctx)) return false;
  AplExprId ry = simple_sum_arg(ast,right), lx = simple_sum_arg(ast,left);
  if (!ry || !lx) return false;
#if defined(__x86_64__) && !defined(_MSC_VER)
  /* Avoid reordered traps and unusual rounding/subnormal modes. */
  unsigned csr; unsigned short cw;
  __asm__ volatile ("stmxcsr %0" : "=m"(csr));
  __asm__ volatile ("fnstcw %0" : "=m"(cw));
  if ((csr & 0xffc0u) != 0x1f80u || (cw & 0x0c3fu) != 0x003fu) return false;
#else
  return false;
#endif
  bool ok=false;
  AplDag d={0};
  int rr=pair_pointwise(ctx,ast,ry,&d,0);
  if (rr<0 || !d.has_domain || d.count<256 || d.count>(1u<<30) ||
      (!ctx->force_jit && d.count<ctx->jit_min_elems)) goto done;
  int lr=pair_pointwise(ctx,ast,lx,&d,0);
  if (lr<0 || d.nnodes>16 || d.nleaves>8) goto done;
  bool vector[DAG_MAX_NODES];
  for (int i=0;i<d.nnodes;++i) {
    const DagNode *v=&d.nodes[i];
    vector[i]=v->kind==D_LEAF ? !d.leaves[v->leaf_idx].is_scalar : vector[v->a]||vector[v->b];
  }
  if (!vector[lr]) goto done;
  int re,le;
  /* A finite map and at least a factor of two of rounding headroom prevent
   * overflow anywhere in either ordered chain (at most 2^30 terms). */
  int bits=64-__builtin_clzll(d.count-1);
  if (!dag_proves_finite_bound(&d,true,rr,&re) || !dag_proves_finite_bound(&d,true,lr,&le) ||
      MAX2(re,le)+bits+1>1023) goto done;
  double post;
  if (dag_sum_grid(&d,rr,&post) || dag_sum_grid(&d,lr,&post)) goto done;
  AplKernelFn fn=pair_sum_kernel(ctx,&d,rr,lr);
  if (fn) {
    const void *ptrs[DAG_MAX_LEAVES]; int64_t strides[DAG_MAX_LEAVES];
    prepare_leaf_args(&d,ptrs,strides); (void)fn(result,ptrs,strides,d.count,0,0);
    ctx->stats.jit_runs++; ctx->stats.fused_ops+=d.nnodes+2; ok=true;
  }
done:
  dag_dispose(&d);
  return ok;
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

  uint64_t discarded = (sprim == APL_P_MIN || sprim == APL_P_MAX)
      ? UINT64_C(1) << root_id : 0;
  if (!dag_finiteness_guard(ctx, d, discarded)) return APL_OK;

  /* Narrow prefix-sum output to APL_I32 when exact bounds prove INT32 fit:
   * halves output DRAM bandwidth (e.g. 200k I16 -> I32 is 1.2 MB instead of 3.2 MB). */
  if (out_elem == APL_I64 && sprim == APL_P_ADD && rn->range_ok && d->count >= 64) {
    int64_t slo = rn->lo, shi = rn->hi;
    bool ok_lo = (rn->lo >= 0) || (!ckd_mul(&slo, rn->lo, (int64_t)d->count));
    bool ok_hi = (rn->hi <= 0) || (!ckd_mul(&shi, rn->hi, (int64_t)d->count));
    if (ok_lo && ok_hi && slo >= INT32_MIN && shi <= INT32_MAX)
      out_elem = APL_I32;
  }

  /* Portable AVX2 AIR_SVEC SIMD prefix scan (`vpmovsxwd` + Hillis-Steele
   * AIR_LANE_SCAN_ADD + AIR_LANE_SPLAT_LAST) for contiguous integer `+\`:
   * processes 8xI32 or 4xI64 per iteration (~1.25 insns/elem vs 5.75 scalar!). */
  int wmode = -1;
  if (sprim == APL_P_ADD && d->nnodes == 1 && d->nodes[0].kind == D_LEAF &&
      !d->leaves[0].is_scalar && d->leaves[0].arr.contiguous && d->count >= 16) {
    uint8_t ie = d->leaves[0].elem;
    if (out_elem == APL_I32) {
      if (ie == APL_I32)      wmode = 0;
      else if (ie == APL_I8)  wmode = 1;
      else if (ie == APL_I16) wmode = 2;
      else if (ie == APL_BOOL) wmode = 4;
    } else if (out_elem == APL_I64) {
      if (ie == APL_I64)      wmode = 0;
      else if (ie == APL_I32) wmode = 3;
    }
  }
  /* Only emit AIR_LANE_SCAN_ADD SIMD scan on AVX2 targets; AArch64 and RV64
   * lower SCAN_ADD to scalar VL=1, where the 4-wide Brent-Kung tree4 kernel
   * runs ~2x faster with pointer stepping and fewer loop branches. */
  bool vec_scan = (wmode >= 0) && ((air_cpu_features() & AIR_CPU_AVX2) != 0);

  /* 4-wide zero-spill Brent-Kung scan fallback for F64 / non-AVX2 widths. */
  bool tree4 = (!vec_scan && sprim == APL_P_ADD && d->nnodes == 1 &&
                d->nodes[0].kind == D_LEAF && !d->leaves[0].is_scalar &&
                d->leaves[0].arr.contiguous &&
                ((d->leaves[0].elem == APL_F64) == (out_elem == APL_F64)) &&
                d->count >= 8 && (out_elem != APL_F64 || !ctx->strict_fp_fold));
  uint8_t key[DAG_KEY_MAX];
  uint32_t klen = build_dag_key(key, sizeof key, KERN_SCAN,
                                (uint8_t)(sprim | (vec_scan ? 128 : tree4 ? 64 : 0)),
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
    unsigned i_v = VI64(), acc_v = VAR(out_elem == APL_F64 ? AIR_F64 : AIR_I64);
    size_t osz = apl_elem_size(out_elem);
    if (vec_scan) {
      uint8_t in_elem = d->leaves[0].elem;
      size_t isz = apl_elem_size(in_elem);
      AirType et = (out_elem == APL_I32) ? AIR_I32 : AIR_I64;
      unsigned vl = SVL(et);
      unsigned v_vl = VI64(), nvec_v = VI64(), sp_v = VI64(), dp_v = VI64();
      unsigned sstep_v = VI64(), dstep_v = VI64(), carry_v = VSVEC();
      VS(v_vl, vl);
      VS(nvec_v, BAND(VG(n_v), SUB(I(0), vl)));
      VS(sp_v, VG(ptr_v[0]));
      VS(dp_v, VG(dst_v));
      VS(sstep_v, SCALE(vl, isz));
      VS(dstep_v, SCALE(vl, osz));
      VS(carry_v, SSPLAT(et, I(0)));
      VS(i_v, I(0));
      END_NEXT(ent);

      BLK(vh);   END_JNZ(vh, ULT(VG(i_v), VG(nvec_v)));
      BLK(hm);   VS(acc_v, SEXT(et, VG(carry_v), I(0))); END_NEXT(hm);
      BLK(head); END_JNZ(head, ULT(VG(i_v), VG(n_v)));
      BLK(exit); END_RET(exit, I(0));

      BLK(vb);
      unsigned sp = VG(sp_v), dp = VG(dp_v);
      unsigned vx = wmode ? SLD_W(et, wmode, sp) : SLD(et, sp);
      unsigned ps = SLANE(AIR_LANE_SCAN_ADD, et, vx, vx);
      unsigned res = SLANE(AIR_LANE_ADD, et, ps, VG(carry_v));
      SST(et, dp, res);
      VS(carry_v, SLANE(AIR_LANE_SPLAT_LAST, et, res, res));
      VS(sp_v, ADD(sp, VG(sstep_v)));
      VS(dp_v, ADD(dp, VG(dstep_v)));
      VS(i_v, ADD(VG(i_v), VG(v_vl)));
      END_JMP(vb, vh);

      BLK(body);
      unsigned it = VG(i_v);
      unsigned ev = LD_E(in_elem, ADD(VG(ptr_v[0]), SCALE(it, isz)));
      unsigned na = ADD(VG(acc_v), ev);
      VS(acc_v, na);
      ST_E(out_elem, ADD(VG(dst_v), SCALE(it, osz)), na);
      VS(i_v, ADD(it, I(1)));
      END_JMP(body, head);
      PATCH(vh, vb); PATCH(head, body);
    } else if (tree4) {
      uint8_t in_elem = d->leaves[0].elem;
      size_t isz = apl_elem_size(in_elem);
      unsigned n4_v = VI64(), sp_v = VI64(), dp_v = VI64();
      VS(n4_v, BAND(VG(n_v), I(-4)));
      VS(sp_v, VG(ptr_v[0]));
      VS(dp_v, VG(dst_v));
      VS(acc_v, out_elem == APL_F64 ? F(0.0) : I(0));
      VS(i_v, I(0));
      END_NEXT(ent);

      BLK(h4);   END_JNZ(h4,   ULT(VG(i_v), VG(n4_v)));
      BLK(head); END_JNZ(head, ULT(VG(i_v), VG(n_v)));
      BLK(exit); END_RET(exit, I(0));

      BLK(b4);
      unsigned sp = VG(sp_v), dp = VG(dp_v), a0 = VG(acc_v);
      unsigned x0 = LD_E(in_elem, sp);
      unsigned x1 = LD_E(in_elem, ADD(sp, I((int64_t)(1 * isz))));
      unsigned x2 = LD_E(in_elem, ADD(sp, I((int64_t)(2 * isz))));
      unsigned x3 = LD_E(in_elem, ADD(sp, I((int64_t)(3 * isz))));
      #define SADD(a, b) (out_elem == APL_F64 ? FADD((a), (b)) : ADD((a), (b)))
      unsigned t01 = SADD(x0, x1);
      unsigned t23 = SADD(x2, x3);
      unsigned t03 = SADD(t01, t23);
      unsigned d3  = SADD(a0, t03);
      VS(acc_v, d3);
      unsigned d0  = SADD(a0, x0);
      unsigned d1  = SADD(a0, t01);
      unsigned d2  = SADD(d1, x2);
      ST_E(out_elem, dp, d0);
      ST_E(out_elem, ADD(dp, I((int64_t)(1 * osz))), d1);
      ST_E(out_elem, ADD(dp, I((int64_t)(2 * osz))), d2);
      ST_E(out_elem, ADD(dp, I((int64_t)(3 * osz))), d3);
      #undef SADD
      VS(sp_v, ADD(sp, I((int64_t)(4 * isz))));
      VS(dp_v, ADD(dp, I((int64_t)(4 * osz))));
      VS(i_v, ADD(VG(i_v), I(4)));
      END_JMP(b4, h4);

      BLK(body);
      unsigned it = VG(i_v);
      unsigned ev = LD_E(in_elem, ADD(VG(ptr_v[0]), SCALE(it, isz)));
      unsigned na = ab_emit_reduce_step(ab, sprim, out_elem == APL_F64 ? APL_F64 : APL_I64, VG(acc_v), ev);
      VS(acc_v, na);
      ST_E(out_elem, ADD(VG(dst_v), SCALE(it, osz)), na);
      VS(i_v, ADD(it, I(1)));
      END_JMP(body, head);
      PATCH(h4, b4); PATCH(head, body);
    } else {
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
      unsigned na = ab_emit_reduce_step(ab, sprim, out_elem == APL_F64 ? APL_F64 : APL_I64, VG(acc_v), ev);
      VS(acc_v, na);
      ST_E(out_elem, ADD(VG(dst_v), SCALE(ib, osz)), na);
      VS(i_v, ADD(ib, I(1)));
      END_JMP(body, head);
      PATCH(head, body);
    }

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
  /* O(1) range for monotonic `+\`: avoids a 2nd full-array DRAM scan. */
  if (IS_INT(out_elem) && sprim == APL_P_ADD && rn->range_ok && out->owner &&
      (rn->lo >= 0 || rn->hi <= 0)) {
    J v0 = apl_read_i64_at(out, 0);
    J vn = apl_read_i64_at(out, (J)((d->count - 1) * apl_elem_size(out_elem)));
    out->owner->range_known = 1;
    if (rn->lo >= 0) { out->owner->lo = v0; out->owner->hi = vn; }
    else             { out->owner->lo = vn; out->owner->hi = v0; }
  } else {
    apl_update_i64_range(out);
  }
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

  /* A rejected lane may contain an overflowing value; inspecting the
   * compacted output cannot detect it. Check before dropping any lanes. */
  if (!dag_finiteness_guard(ctx, d, (UINT64_C(1) << mask_id) |
                                      (UINT64_C(1) << val_id))) return APL_OK;

  /* Length-agnostic AIR_SVEC compare-mask compress: vectorizes `lhs OP rhs`
   * on contiguous 64-bit leaves for ANY target VL via SCMPM (1 bit per lane),
   * including exact Dyalog ⎕CT relative tolerance (`|a - b| <= ct * max(|a|, |b|)`). */
  const DagNode *mn = &d->nodes[mask_id], *vn = &d->nodes[val_id];
  bool use_vec = false;
  uint8_t cmp_elem = 0;
  if (d->count >= 4 &&
      (out_elem == APL_F64 || out_elem == APL_I64) &&
      mn->kind == D_DYAD && mn->prim >= APL_P_LT && mn->prim <= APL_P_NE &&
      vn->kind == D_LEAF && !d->leaves[vn->leaf_idx].is_scalar &&
      d->leaves[vn->leaf_idx].arr.contiguous &&
      d->nodes[mn->a].kind == D_LEAF && d->nodes[mn->b].kind == D_LEAF) {
    uint8_t la = d->nodes[mn->a].leaf_idx, lb = d->nodes[mn->b].leaf_idx;
    cmp_elem = (d->leaves[la].elem == APL_F64 || d->leaves[lb].elem == APL_F64)
               ? APL_F64 : APL_I64;
    if ((d->leaves[la].is_scalar || (d->leaves[la].arr.contiguous && d->leaves[la].elem == cmp_elem)) &&
        (d->leaves[lb].is_scalar || (d->leaves[lb].arr.contiguous && d->leaves[lb].elem == cmp_elem)))
      use_vec = true;
  }

  uint8_t key[DAG_KEY_MAX];
  uint32_t klen = build_dag_key(key, sizeof key, KERN_COMPRESS, use_vec ? 1 : 0, out_elem,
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

    if (use_vec) {
      uint8_t la = d->nodes[mn->a].leaf_idx, lb = d->nodes[mn->b].leaf_idx;
      uint8_t lv = vn->leaf_idx;
      AirType cmp_et = apl_to_air_elem(cmp_elem), out_et = apl_to_air_elem(out_elem);
      unsigned spl_v[DAG_MAX_LEAVES];
      ab_hoist_svec_scalars(ab, d, cmp_elem, ptr_v, spl_v);
      unsigned vl = SVL(cmp_et);
      unsigned vl2 = SHL(vl, I(1));
      unsigned v_vl = VI64(), v_vl2 = VI64(), v_vlb = VI64();
      unsigned nvec_v = VI64(), allm_v = VI64(), m_v = VI64(), k_v = VI64();
      bool vec_ct = (cmp_elem == APL_F64 && d->ct > 0.0);
      /* Algebraic threshold hoisting for tolerant order comparisons against a
       * scalar constant (`0 < ct < 0.5`): `a - b > ct * max(|a|, |b|)` reduces
       * to a single compare against `b / (1 - ct)` or `b * (1 - ct)` (bit-exact
       * for b == 0.0!), replacing 6 vector FP ops per chunk with 1 compare. */
      bool scalar_b = d->leaves[lb].is_scalar && !d->leaves[la].is_scalar;
      bool scalar_a = d->leaves[la].is_scalar && !d->leaves[lb].is_scalar;
      bool ct_hoist = vec_ct && d->ct < 0.5 && (scalar_b || scalar_a) &&
                      (mn->prim == APL_P_GT || mn->prim == APL_P_LT ||
                       mn->prim == APL_P_GE || mn->prim == APL_P_LE);
      uint8_t hoist_prim = mn->prim;
      uint8_t h_vec_leaf = la, h_scl_leaf = lb;
      if (ct_hoist && scalar_a) {
        h_vec_leaf = lb; h_scl_leaf = la;
        hoist_prim = (mn->prim == APL_P_GT) ? APL_P_LT
                   : (mn->prim == APL_P_LT) ? APL_P_GT
                   : (mn->prim == APL_P_GE) ? APL_P_LE : APL_P_GE;
      }
      unsigned v_absm = 0, v_ct = 0, v_absa = 0, v_absb = 0, v_thresh = 0;
      VS(v_vl, vl);
      VS(v_vl2, vl2);
      VS(v_vlb, SHL(vl, I(3)));
      VS(nvec_v, BAND(VG(n_v), SUB(I(0), vl2)));
      VS(allm_v, SUB(SHL(I(1), vl2), I(1)));
      if (ct_hoist) {
        uint8_t se = d->leaves[h_scl_leaf].elem;
        unsigned sb = TO_F64(LD_E(se, VG(ptr_v[h_scl_leaf])), se);
        unsigned one_m_ct = F(1.0 - d->ct);
        unsigned hi_t = FDIV(sb, one_m_ct), lo_t = FMUL(sb, one_m_ct);
        unsigned thr = (hoist_prim == APL_P_GT || hoist_prim == APL_P_LE)
                     ? SELF(FC(AIR_CC_SGT, sb, F(0.0)), hi_t, lo_t)
                     : SELF(FC(AIR_CC_SGE, sb, F(0.0)), lo_t, hi_t);
        v_thresh = VSVEC();
        VS(v_thresh, SSPLAT(AIR_F64, thr));
      } else if (vec_ct) {
        v_absm = VSVEC(); v_ct = VSVEC();
        unsigned am0 = SSPLAT(AIR_I64, U(UINT64_C(0x7FFFFFFFFFFFFFFF)));
        VS(v_absm, am0);
        VS(v_ct,   SSPLAT(AIR_F64, F(d->ct)));
        /* Hoist |scalar| out of the vector loop when either operand is scalar. */
        if (d->leaves[la].is_scalar) { v_absa = VSVEC(); VS(v_absa, SLANE(AIR_LANE_AND, AIR_F64, VG(spl_v[la]), am0)); }
        if (d->leaves[lb].is_scalar) { v_absb = VSVEC(); VS(v_absb, SLANE(AIR_LANE_AND, AIR_F64, VG(spl_v[lb]), am0)); }
      }
      END_JNZ(ent, ULT(I(0), VG(nvec_v)));

      /* 2x-unrolled bottom-tested vector filter (2*VL elements per iteration):
       * halves taken-branch rate on all-false/all-true runs and keeps two
       * independent SIMD load/compare chains in flight for OoO hiding. */
      BLK(thead); END_JNZ(thead, ULT(VG(i_v), VG(n_v)));
      BLK(exit);  END_RET(exit, VG(w_v));

      /* Vector compare 2*VL elements -> combined 2*VL-bit mask `m0 | (m1 << vl)`. */
      BLK(vb);
      unsigned iv = VG(i_v), bo0 = SHL(iv, I(3)), bo1 = ADD(bo0, VG(v_vlb));
      unsigned m_pair[2];
      for (int u = 0; u < 2; ++u) {
        unsigned bou = (u == 0) ? bo0 : bo1;
        if (ct_hoist) {
          unsigned vv = SLD(AIR_F64, ADD(VG(ptr_v[h_vec_leaf]), bou));
          m_pair[u] = SCMPM(prim_to_air_cc(hoist_prim), AIR_F64, vv, VG(v_thresh));
          continue;
        }
        unsigned va = d->leaves[la].is_scalar ? VG(spl_v[la]) : SLD(cmp_et, ADD(VG(ptr_v[la]), bou));
        unsigned vbv = d->leaves[lb].is_scalar ? VG(spl_v[lb]) : SLD(cmp_et, ADD(VG(ptr_v[lb]), bou));
        if (vec_ct) {
          /* Exact Dyalog tolerant vector compare: tol = ct * max(|a|, |b|).
           *   a > b  <=> a - b > tol     a < b  <=> b - a > tol
           *   a >= b <=> b - a <= tol    a <= b <=> a - b <= tol
           *   a = b  <=> |a - b| <= tol  a != b <=> |a - b| > tol */
          unsigned am = VG(v_absm);
          unsigned aa = v_absa ? VG(v_absa) : SLANE(AIR_LANE_AND, AIR_F64, va, am);
          unsigned ab_v = v_absb ? VG(v_absb) : SLANE(AIR_LANE_AND, AIR_F64, vbv, am);
          unsigned tol = SLANE(AIR_LANE_FMUL, AIR_F64, VG(v_ct),
                               SLANE(AIR_LANE_FMAX, AIR_F64, aa, ab_v));
          if (mn->prim == APL_P_GT)
            m_pair[u] = SCMPM(AIR_CC_SGT, AIR_F64, SLANE(AIR_LANE_FSUB, AIR_F64, va, vbv), tol);
          else if (mn->prim == APL_P_LT)
            m_pair[u] = SCMPM(AIR_CC_SGT, AIR_F64, SLANE(AIR_LANE_FSUB, AIR_F64, vbv, va), tol);
          else if (mn->prim == APL_P_GE)
            m_pair[u] = SCMPM(AIR_CC_SLE, AIR_F64, SLANE(AIR_LANE_FSUB, AIR_F64, vbv, va), tol);
          else if (mn->prim == APL_P_LE)
            m_pair[u] = SCMPM(AIR_CC_SLE, AIR_F64, SLANE(AIR_LANE_FSUB, AIR_F64, va, vbv), tol);
          else {
            unsigned ad = SLANE(AIR_LANE_AND, AIR_F64, SLANE(AIR_LANE_FSUB, AIR_F64, va, vbv), am);
            m_pair[u] = SCMPM(mn->prim == APL_P_EQ ? AIR_CC_SLE : AIR_CC_SGT, AIR_F64, ad, tol);
          }
        } else {
          m_pair[u] = SCMPM(prim_to_air_cc(mn->prim), cmp_et, va, vbv);
        }
      }
      unsigned m = BOR(m_pair[0], SHL(m_pair[1], VG(v_vl)));
      VS(m_v, m);
      END_JNZ(vb, INE(m, I(0)));

      /* All-false fast path: skip 2*VL elements with direct back-edge to vb. */
      BLK(vzero);
      unsigned iz = ADD(VG(i_v), VG(v_vl2));
      VS(i_v, iz);
      END_JNZ(vzero, ULT(iz, VG(nvec_v)));
      BLK(vzero_end); END_JMP(vzero_end, thead);

      /* Non-zero mask: fall through straight into all-true 2x vector copy! */
      BLK(vchk);  END_JNZ(vchk, INE(VG(m_v), VG(allm_v)));

      /* All-true fast path: 2x vector load+store and direct back-edge to vb. */
      BLK(vall);
      unsigned ia = VG(i_v), wa = VG(w_v), ia_next = ADD(ia, VG(v_vl2));
      unsigned s0 = ADD(VG(ptr_v[lv]), SHL(ia, I(3))), d0 = IDX8(VG(dst_v), wa);
      unsigned vlb = VG(v_vlb);
      unsigned ld0 = SLD(out_et, s0), ld1 = SLD(out_et, ADD(s0, vlb));
      SST(out_et, d0, ld0);
      SST(out_et, ADD(d0, vlb), ld1);
      VS(w_v, ADD(wa, VG(v_vl2)));
      VS(i_v, ia_next);
      END_JNZ(vall, ULT(ia_next, VG(nvec_v)));
      BLK(vall_end); END_JMP(vall_end, thead);

      /* Mixed block (cold for clustered masks): branchlessly scatter 2*VL lanes. */
      BLK(vmix_init); VS(k_v, I(0)); END_NEXT(vmix_init);
      BLK(vmix_h);    END_JNZ(vmix_h, ULT(VG(k_v), VG(v_vl2)));
      BLK(vmix_done);
      unsigned im_next = ADD(VG(i_v), VG(v_vl2));
      VS(i_v, im_next);
      END_JNZ(vmix_done, ULT(im_next, VG(nvec_v)));
      BLK(vmix_end); END_JMP(vmix_end, thead);

      BLK(vmix_b);
      unsigned kv = VG(k_v), mv = VG(m_v), wv = VG(w_v);
      unsigned elem_v = LD_E(out_elem, IDX8(VG(ptr_v[lv]), ADD(VG(i_v), kv)));
      ST_E(out_elem, IDX8(VG(dst_v), wv), elem_v);
      VS(w_v, ADD(wv, BAND(mv, I(1))));
      VS(m_v, SHR(mv, I(1)));
      VS(k_v, ADD(kv, I(1)));
      END_JMP(vmix_b, vmix_h);

      BLK(tbody);
      unsigned it = VG(i_v), wt = VG(w_v), sn[DAG_MAX_NODES];
      (void)ab_emit_dag(ab, d, it, ptr_v, str_v, sn);
      ST_E(out_elem, IDX8(VG(dst_v), wt), sn[val_id]);
      VS(w_v, ADD(wt, sn[mask_id]));
      VS(i_v, ADD(it, I(1)));
      END_JMP(tbody, thead);

      PATCH(ent, vb); PATCH(vb, vchk); PATCH(vchk, vmix_init);
      PATCH(vzero, vb); PATCH(vall, vb); PATCH(vmix_done, vb);
      PATCH(vmix_h, vmix_b); PATCH(thead, tbody);
    } else {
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
    }

    fn = compile_and_cache_ex(ctx, ab, key, klen, kh, KERN_COMPRESS, d->count);
    AB_END();
    if (!fn) return APL_OK;
  }

  /* Allocate upper-bound buffer (n+8 slots so AVX-512 64B stores / trailing
   * branchless stores never write out of bounds), then slice to exact w. */
  uint64_t cap_ext[1] = {d->count + 8};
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
    /* Filtering an existing finite leaf cannot synthesize Inf/NaN. */
    if (!ctx->fast_math && vn->kind != D_LEAF && !verify_f64_array_finite(out)) {
      apl_release(out);
      return APL_OK;
    }
    if (out_elem == APL_I64 && vn->range_ok && out->owner) {
      out->owner->range_known = 1;
      out->owner->lo = vn->lo;
      out->owner->hi = vn->hi;
    } else {
      apl_update_i64_range(out);
    }
  }
  ctx->stats.jit_runs++;
  if (use_vec) ctx->stats.simd_runs++;
  ctx->stats.fused_ops += d->nnodes + 1;
  *handled = true;
  return APL_OK;
}

/* ---- Kernel 5: Fused Dense 2D Inner Product `A +.× B` (Scalable AIR_SVEC) ---- */

static AplStatus run_jit_matmul(AplCtx *ctx, const AplArray *a, const AplArray *b,
                                AplArray *out, bool *handled) {
  if (a->rank != 2 || b->rank != 2 ||
      a->elem == APL_BIT || b->elem == APL_BIT ||
      a->elem > APL_F64 || b->elem > APL_F64) return APL_OK;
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
    uint64_t pmax = MAX2(i64_magnitude(plo), i64_magnitude(phi));
    if (pmax > 0 && K > (uint64_t)(INT64_MAX / pmax)) return APL_OK;
  }

  uint8_t out_elem = is_f64 ? APL_F64 : APL_I64;
  bool forward = !ctx->strict_fp_fold || !is_f64;
  /* Select optimal length-agnostic AIR_SVEC FMA loop order:
   *  mode 1 (i-k-j): B has contiguous rows (stride[1]==8) -> broadcast A[i,k], SFMADD B[k, j..]
   *  mode 2 (i-j-k): A & B have contiguous k (e.g. `X +.× ⍉X`) -> dual-accum SFMADD dot! */
  uint8_t mode = 0;
  if (forward && is_f64 && a->elem == APL_F64 && b->elem == APL_F64) {
    if (b->stride[1] == 8 && N >= 4) mode = 1;
    else if (a->stride[1] == 8 && b->stride[0] == 8 && K >= 4) mode = 2;
  }

  /* FMA can avoid overflow in the unrounded product. Keep the scalar
   * multiply/add path if we cannot establish that the products are finite. */
  if (mode && !ctx->fast_math) {
    int ea, eb;
    if (!array_magnitude_exp(a, &ea) || !array_magnitude_exp(b, &eb) ||
        ea + eb > 1023) mode = 0;
  }

  uint8_t key[16] = {KERN_MATMUL, out_elem, a->elem, b->elem, (uint8_t)(forward | (mode << 1))};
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
    VS(v_dst, a_dst); VS(v_a, LD_TAB(a_ptrs, 0)); VS(v_b, LD_TAB(a_ptrs, 1));
    VS(v_as0, LD_TAB(a_str, 0)); VS(v_as1, LD_TAB(a_str, 1));
    VS(v_bs0, LD_TAB(a_str, 2)); VS(v_bs1, LD_TAB(a_str, 3));
    VS(v_m, a_m); VS(v_n, a_n); VS(v_k, a_k); VS(v_i, I(0));

    if (mode == 1) {
      /* Mode 1: 4-row x VL register-blocked i-j-k microkernel.
       * Holds 4 row accumulators (c0..c3) in resident ZMM/NEON Q registers
       * across the entire K loop (zero C loads/stores in k-loop, 4x B reuse). */
      unsigned vl = SVL(AIR_F64);
      unsigned v_vl = VI64(), v_m4 = VI64(), v_n1 = VI64(), v_n8 = VI64();
      unsigned v_a0 = VI64(), v_c0 = VI64(), v_ak = VI64(), v_bp = VI64();
      unsigned v_vc0 = VSVEC(), v_vc1 = VSVEC(), v_vc2 = VSVEC(), v_vc3 = VSVEC();
      unsigned v_sc0 = VF64(), v_sc1 = VF64(), v_sc2 = VF64(), v_sc3 = VF64();
      VS(v_vl, vl);
      VS(v_m4, BAND(a_m, SUB(I(0), I(4))));
      VS(v_n1, BAND(a_n, SUB(I(0), vl)));
      VS(v_n8, SHL(a_n, I(3)));
      END_NEXT(ent);

      /* ---- 4-row blocked main loop: i = 0, 4, 8, ... < m4 ---- */
      BLK(i4head); END_JNZ(i4head, ULT(VG(v_i), VG(v_m4)));
      /* Remainder < 4 rows fall through to single-row ihead below. */
      BLK(ihead);  END_JNZ(ihead, ULT(VG(v_i), VG(v_m)));
      BLK(done);   END_RET(done, I(0));

      BLK(i4body);
      unsigned ii4 = VG(v_i);
      VS(v_a0, ADD(VG(v_a), MUL(ii4, VG(v_as0))));
      VS(v_c0, MUL(ii4, VG(v_n8)));
      VS(v_j, I(0));
      END_NEXT(i4body);

      BLK(j4head); END_JNZ(j4head, ULT(VG(v_j), VG(v_n1)));
      BLK(j4thead); END_JNZ(j4thead, ULT(VG(v_j), VG(v_n)));
      BLK(i4next); VS(v_i, ADD(VG(v_i), I(4))); END_JMP(i4next, i4head);

      /* Vector 4xVL tile: 4 resident vector accumulators across k = 0..K-1. */
      BLK(j4body);
      unsigned z4 = SSPLAT(AIR_F64, F(0.0));
      VS(v_vc0, z4); VS(v_vc1, z4); VS(v_vc2, z4); VS(v_vc3, z4);
      VS(v_ak, VG(v_a0));
      VS(v_bp, ADD(VG(v_b), SHL(VG(v_j), I(3))));
      VS(v_kk, I(0));
      END_NEXT(j4body);

      BLK(k4head); END_JNZ(k4head, ULT(VG(v_kk), VG(v_k)));

      BLK(j4store);
      unsigned cp0 = ADD(VG(v_dst), ADD(VG(v_c0), SHL(VG(v_j), I(3))));
      unsigned n8s = VG(v_n8);
      unsigned cp1 = ADD(cp0, n8s), cp2 = ADD(cp1, n8s), cp3 = ADD(cp2, n8s);
      SST(AIR_F64, cp0, VG(v_vc0));
      SST(AIR_F64, cp1, VG(v_vc1));
      SST(AIR_F64, cp2, VG(v_vc2));
      SST(AIR_F64, cp3, VG(v_vc3));
      VS(v_j, ADD(VG(v_j), VG(v_vl)));
      END_JMP(j4store, j4head);

      BLK(k4body);
      unsigned ak0 = VG(v_ak), as0 = VG(v_as0);
      unsigned ak1 = ADD(ak0, as0), ak2 = ADD(ak1, as0), ak3 = ADD(ak2, as0);
      unsigned bp = VG(v_bp);
      unsigned vb = SLD(AIR_F64, bp);
      VS(v_vc0, SFMADD(AIR_F64, SSPLAT(AIR_F64, LDF(ak0)), vb, VG(v_vc0)));
      VS(v_vc1, SFMADD(AIR_F64, SSPLAT(AIR_F64, LDF(ak1)), vb, VG(v_vc1)));
      VS(v_vc2, SFMADD(AIR_F64, SSPLAT(AIR_F64, LDF(ak2)), vb, VG(v_vc2)));
      VS(v_vc3, SFMADD(AIR_F64, SSPLAT(AIR_F64, LDF(ak3)), vb, VG(v_vc3)));
      VS(v_ak, ADD(ak0, VG(v_as1)));
      VS(v_bp, ADD(bp, VG(v_bs0)));
      VS(v_kk, ADD(VG(v_kk), I(1)));
      END_JMP(k4body, k4head);

      /* Scalar column tail for 4-row block when N % VL != 0. */
      BLK(j4tbody);
      VS(v_sc0, F(0.0)); VS(v_sc1, F(0.0)); VS(v_sc2, F(0.0)); VS(v_sc3, F(0.0));
      VS(v_ak, VG(v_a0));
      VS(v_bp, ADD(VG(v_b), SHL(VG(v_j), I(3))));
      VS(v_kk, I(0));
      END_NEXT(j4tbody);

      BLK(k4thead); END_JNZ(k4thead, ULT(VG(v_kk), VG(v_k)));

      BLK(j4tstore);
      unsigned tp0 = ADD(VG(v_dst), ADD(VG(v_c0), SHL(VG(v_j), I(3))));
      unsigned tn8 = VG(v_n8);
      unsigned tp1 = ADD(tp0, tn8), tp2 = ADD(tp1, tn8), tp3 = ADD(tp2, tn8);
      STF(tp0, VG(v_sc0)); STF(tp1, VG(v_sc1)); STF(tp2, VG(v_sc2)); STF(tp3, VG(v_sc3));
      VS(v_j, ADD(VG(v_j), I(1)));
      END_JMP(j4tstore, j4thead);

      BLK(k4tbody);
      unsigned tak0 = VG(v_ak), tas0 = VG(v_as0);
      unsigned tak1 = ADD(tak0, tas0), tak2 = ADD(tak1, tas0), tak3 = ADD(tak2, tas0);
      unsigned tbp = VG(v_bp), sb = LDF(tbp);
      VS(v_sc0, FADD(VG(v_sc0), FMUL(LDF(tak0), sb)));
      VS(v_sc1, FADD(VG(v_sc1), FMUL(LDF(tak1), sb)));
      VS(v_sc2, FADD(VG(v_sc2), FMUL(LDF(tak2), sb)));
      VS(v_sc3, FADD(VG(v_sc3), FMUL(LDF(tak3), sb)));
      VS(v_ak, ADD(tak0, VG(v_as1)));
      VS(v_bp, ADD(tbp, VG(v_bs0)));
      VS(v_kk, ADD(VG(v_kk), I(1)));
      END_JMP(k4tbody, k4thead);

      /* ---- Remainder < 4 rows: 1-row x VL register-blocked loop ---- */
      BLK(ibody);
      unsigned ii1 = VG(v_i);
      VS(v_a0, ADD(VG(v_a), MUL(ii1, VG(v_as0))));
      VS(v_c0, MUL(ii1, VG(v_n8)));
      VS(v_j, I(0));
      END_NEXT(ibody);

      BLK(j1head);  END_JNZ(j1head, ULT(VG(v_j), VG(v_n1)));
      BLK(j1thead); END_JNZ(j1thead, ULT(VG(v_j), VG(v_n)));
      BLK(inext);   VS(v_i, ADD(VG(v_i), I(1))); END_JMP(inext, ihead);

      BLK(j1body);
      VS(v_vc0, SSPLAT(AIR_F64, F(0.0)));
      VS(v_ak, VG(v_a0));
      VS(v_bp, ADD(VG(v_b), SHL(VG(v_j), I(3))));
      VS(v_kk, I(0));
      END_NEXT(j1body);

      BLK(k1head); END_JNZ(k1head, ULT(VG(v_kk), VG(v_k)));

      BLK(j1store);
      SST(AIR_F64, ADD(VG(v_dst), ADD(VG(v_c0), SHL(VG(v_j), I(3)))), VG(v_vc0));
      VS(v_j, ADD(VG(v_j), VG(v_vl)));
      END_JMP(j1store, j1head);

      BLK(k1body);
      unsigned rak = VG(v_ak), rbp = VG(v_bp);
      VS(v_vc0, SFMADD(AIR_F64, SSPLAT(AIR_F64, LDF(rak)), SLD(AIR_F64, rbp), VG(v_vc0)));
      VS(v_ak, ADD(rak, VG(v_as1)));
      VS(v_bp, ADD(rbp, VG(v_bs0)));
      VS(v_kk, ADD(VG(v_kk), I(1)));
      END_JMP(k1body, k1head);

      BLK(j1tbody);
      VS(v_sc0, F(0.0));
      VS(v_ak, VG(v_a0));
      VS(v_bp, ADD(VG(v_b), SHL(VG(v_j), I(3))));
      VS(v_kk, I(0));
      END_NEXT(j1tbody);

      BLK(k1thead); END_JNZ(k1thead, ULT(VG(v_kk), VG(v_k)));

      BLK(j1tstore);
      STF(ADD(VG(v_dst), ADD(VG(v_c0), SHL(VG(v_j), I(3)))), VG(v_sc0));
      VS(v_j, ADD(VG(v_j), I(1)));
      END_JMP(j1tstore, j1thead);

      BLK(k1tbody);
      unsigned rtak = VG(v_ak), rtbp = VG(v_bp);
      VS(v_sc0, FADD(VG(v_sc0), FMUL(LDF(rtak), LDF(rtbp))));
      VS(v_ak, ADD(rtak, VG(v_as1)));
      VS(v_bp, ADD(rtbp, VG(v_bs0)));
      VS(v_kk, ADD(VG(v_kk), I(1)));
      END_JMP(k1tbody, k1thead);

      PATCH(i4head, i4body); PATCH(j4head, j4body); PATCH(k4head, k4body);
      PATCH(j4thead, j4tbody); PATCH(k4thead, k4tbody);
      PATCH(ihead, ibody); PATCH(j1head, j1body); PATCH(k1head, k1body);
      PATCH(j1thead, j1tbody); PATCH(k1thead, k1tbody);
    } else if (mode == 2) {
      /* Mode 2 (i-j-k): A[i,:] and B[:,j] are contiguous along k (e.g. `X +.× ⍉X`). */
      unsigned vl = SVL(AIR_F64), vl2 = SHL(vl, I(1)), vbytes = SHL(vl, I(3));
      unsigned v_vl = VI64(), v_vl2 = VI64(), v_vb = VI64();
      unsigned v_k2 = VI64(), v_k1 = VI64(), v_arow = VI64(), v_bcol = VI64();
      unsigned v_va0 = VSVEC(), v_va1 = VSVEC(), v_acc = VF64();
      VS(v_vl, vl); VS(v_vl2, vl2); VS(v_vb, vbytes);
      VS(v_k2, BAND(a_k, SUB(I(0), vl2))); VS(v_k1, BAND(a_k, SUB(I(0), vl)));
      END_NEXT(ent);

      BLK(ihead); END_JNZ(ihead, ULT(VG(v_i), VG(v_m)));
      BLK(done);  END_RET(done, I(0));
      BLK(ibody);
      VS(v_arow, ADD(VG(v_a), MUL(VG(v_i), VG(v_as0))));
      VS(v_j, I(0));
      END_NEXT(ibody);
      BLK(jhead); END_JNZ(jhead, ULT(VG(v_j), VG(v_n)));
      BLK(inext); VS(v_i, ADD(VG(v_i), I(1))); END_JMP(inext, ihead);

      BLK(jbody);
      unsigned bcol = ADD(VG(v_b), MUL(VG(v_j), VG(v_bs1)));
      unsigned z = SSPLAT(AIR_F64, F(0.0));
      VS(v_bcol, bcol); VS(v_va0, z); VS(v_va1, z); VS(v_kk, I(0));
      END_NEXT(jbody);

      BLK(kh2); END_JNZ(kh2, ULT(VG(v_kk), VG(v_k2)));
      BLK(kh1); END_JNZ(kh1, ULT(VG(v_kk), VG(v_k1)));
      BLK(hmerge);
      VS(v_acc, SRED(AIR_LANE_FADD, AIR_F64, SLANE(AIR_LANE_FADD, AIR_F64, VG(v_va0), VG(v_va1))));
      END_NEXT(hmerge);
      BLK(kht); END_JNZ(kht, ULT(VG(v_kk), VG(v_k)));

      BLK(jstore);
      unsigned olin = ADD(MUL(VG(v_i), VG(v_n)), VG(v_j));
      STF(IDX8(VG(v_dst), olin), VG(v_acc));
      VS(v_j, ADD(VG(v_j), I(1)));
      END_JMP(jstore, jhead);

      BLK(kb2);
      unsigned kk = VG(v_kk), b0 = SHL(kk, I(3)), b1 = ADD(b0, VG(v_vb));
      unsigned ar = VG(v_arow), bc = VG(v_bcol);
      VS(v_va0, SFMADD(AIR_F64, SLD(AIR_F64, ADD(ar, b0)), SLD(AIR_F64, ADD(bc, b0)), VG(v_va0)));
      VS(v_va1, SFMADD(AIR_F64, SLD(AIR_F64, ADD(ar, b1)), SLD(AIR_F64, ADD(bc, b1)), VG(v_va1)));
      VS(v_kk, ADD(kk, VG(v_vl2)));
      END_JMP(kb2, kh2);

      BLK(kb1);
      unsigned k1 = VG(v_kk), b1s = SHL(k1, I(3));
      VS(v_va0, SFMADD(AIR_F64, SLD(AIR_F64, ADD(VG(v_arow), b1s)), SLD(AIR_F64, ADD(VG(v_bcol), b1s)), VG(v_va0)));
      VS(v_kk, ADD(k1, VG(v_vl)));
      END_JMP(kb1, kh1);

      BLK(kbt);
      unsigned kt = VG(v_kk), bt = SHL(kt, I(3));
      VS(v_acc, FADD(VG(v_acc), FMUL(LDF(ADD(VG(v_arow), bt)), LDF(ADD(VG(v_bcol), bt)))));
      VS(v_kk, ADD(kt, I(1)));
      END_JMP(kbt, kht);

      PATCH(ihead, ibody); PATCH(jhead, jbody);
      PATCH(kh2, kb2); PATCH(kh1, kb1); PATCH(kht, kbt);
    } else {
      unsigned v_acc = VAR(is_f64 ? AIR_F64 : AIR_I64);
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
    }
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
  if (mode) ctx->stats.simd_runs++;
  ctx->stats.fused_ops += 2;
  *handled = true;
  return APL_OK;
}

/* ---- Kernel 6: Rank-Cell Fused 2D Row Reduce (`op/⍤1 M`, `op/ M`) ---- */

static AplStatus run_jit_rank_red2d(AplCtx *ctx, uint8_t rprim, const AplArray *m,
                                    AplArray *out, bool *handled) {
  if (m->rank != 2 || m->elem == APL_BIT || m->elem > APL_F64 || m->extent[0] == 0 || m->extent[1] < 2) return APL_OK;
  uint64_t nr = m->extent[0], nc = m->extent[1];
  if (!ctx->force_jit && nr * nc < ctx->jit_min_elems) return APL_OK;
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
      if (mv > 0 && nc > (uint64_t)(INT64_MAX / mv)) return APL_OK;
    }
  }

  bool forward = (!ctx->strict_fp_fold || out_elem == APL_I64) && rprim != APL_P_SUB;
  int rlop = prim_to_vec_dyad_op(rprim, out_elem);
  bool use_vec = forward && rlop >= 0 && m->contiguous && m->elem == out_elem && nc >= 4;

  uint8_t key[16] = {KERN_RANK_RED2D, rprim, out_elem, m->elem,
                     (uint8_t)((forward ? 1 : 0) | (use_vec ? 2 : 0))};
  uint64_t kh = fnv64(key, 5);
  AplKernelFn fn = NULL;
  AplKernelEntry *ce = cache_lookup(ctx, key, 5, kh);
  if (ce) {
    fn = cache_hit_fn(ctx, ce, nr * nc);
  } else {
    AB_BEGIN(6);
    BLK(ent);
    unsigned a_dst = ARG(0), a_ptrs = ARG(1), a_str = ARG(2), a_c = ARG(3), a_r = ARG(4);
    unsigned v_dst = VI64(), v_base = VI64(), v_s0 = VI64(), v_s1 = VI64();
    unsigned v_r = VI64(), v_c = VI64(), v_i = VI64(), v_j = VI64(), v_row = VI64();
    AirType aty = apl_to_air_elem(out_elem);
    unsigned v_acc = VAR(aty);
    VS(v_dst, a_dst); VS(v_base, LD_TAB(a_ptrs, 0));
    VS(v_s0, LD_TAB(a_str, 0)); VS(v_s1, LD_TAB(a_str, 1));
    VS(v_c, a_c); VS(v_r, a_r); VS(v_i, I(0));

    if (use_vec) {
      unsigned vl = SVL(aty), vl4 = SHL(vl, I(2));
      unsigned v_vl = VI64(), v_c4b = VI64(), v_c4 = VI64(), v_c1 = VI64();
      unsigned v_p = VI64(), v_pend = VI64();
      unsigned v_va0 = VSVEC(), v_va1 = VSVEC(), v_va2 = VSVEC(), v_va3 = VSVEC();
      VS(v_vl, vl);
      unsigned c4 = BAND(a_c, SUB(I(0), vl4));
      VS(v_c4, c4); VS(v_c4b, SHL(c4, I(3))); VS(v_c1, BAND(a_c, SUB(I(0), vl)));
      END_NEXT(ent);

      BLK(rhead); END_JNZ(rhead, ULT(VG(v_i), VG(v_r)));
      BLK(done);  END_RET(done, I(0));

      BLK(rbody);
      unsigned rptr = ADD(VG(v_base), MUL(VG(v_i), VG(v_s0)));
      VS(v_row, rptr);
      VS(v_p, rptr);
      VS(v_pend, ADD(rptr, VG(v_c4b)));
      unsigned init_s = (rprim == APL_P_ADD) ? (out_elem == APL_F64 ? F(0.0) : I(0))
                      : (rprim == APL_P_MUL) ? (out_elem == APL_F64 ? F(1.0) : I(1))
                                             : LD_E(out_elem, rptr);
      unsigned vinit = SSPLAT(aty, init_s);
      VS(v_va0, vinit); VS(v_va1, vinit); VS(v_va2, vinit); VS(v_va3, vinit);
      VS(v_j, VG(v_c4));
      END_NEXT(rbody);

      BLK(vh4); END_JNZ(vh4, ULT(VG(v_p), VG(v_pend)));
      BLK(vh1); END_JNZ(vh1, ULT(VG(v_j), VG(v_c1)));

      BLK(hmerge);
      unsigned m01 = SLANE(rlop, aty, VG(v_va0), VG(v_va1));
      unsigned m23 = SLANE(rlop, aty, VG(v_va2), VG(v_va3));
      VS(v_acc, SRED(rlop, aty, SLANE(rlop, aty, m01, m23)));
      END_NEXT(hmerge);

      BLK(thead); END_JNZ(thead, ULT(VG(v_j), VG(v_c)));

      BLK(rstore);
      unsigned ii = VG(v_i);
      ST_E(out_elem, IDX8(VG(v_dst), ii), VG(v_acc));
      VS(v_i, ADD(ii, I(1)));
      END_JMP(rstore, rhead);

      /* Pointer-stepped 4-accumulator inner loop with constant-foldable strides. */
      BLK(vb4);
      unsigned vb_c  = SHL(SVL(aty), I(3));
      unsigned vb2_c = SHL(vb_c, I(1));
      unsigned vb3_c = ADD(vb2_c, vb_c);
      unsigned vb4_c = SHL(vb_c, I(2));
      unsigned rp = VG(v_p);
      VS(v_va0, SLANE(rlop, aty, VG(v_va0), SLD(aty, rp)));
      VS(v_va1, SLANE(rlop, aty, VG(v_va1), SLD(aty, ADD(rp, vb_c))));
      VS(v_va2, SLANE(rlop, aty, VG(v_va2), SLD(aty, ADD(rp, vb2_c))));
      VS(v_va3, SLANE(rlop, aty, VG(v_va3), SLD(aty, ADD(rp, vb3_c))));
      VS(v_p, ADD(rp, vb4_c));
      END_JMP(vb4, vh4);

      BLK(vb1);
      unsigned j1 = VG(v_j);
      VS(v_va0, SLANE(rlop, aty, VG(v_va0), SLD(aty, IDX8(VG(v_row), j1))));
      VS(v_j, ADD(j1, VG(v_vl)));
      END_JMP(vb1, vh1);

      BLK(tbody);
      unsigned jt = VG(v_j);
      VS(v_acc, ab_emit_reduce_step(ab, rprim, out_elem, VG(v_acc),
                                    LD_E(out_elem, IDX8(VG(v_row), jt))));
      VS(v_j, ADD(jt, I(1)));
      END_JMP(tbody, thead);

      PATCH(rhead, rbody); PATCH(vh4, vb4); PATCH(vh1, vb1); PATCH(thead, tbody);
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

    fn = compile_and_cache_ex(ctx, ab, key, 5, kh, KERN_RANK_RED2D, nr * nc);
    AB_END();
    if (!fn) return APL_OK;
  }

  uint64_t oext[1] = {nr};
  AplStatus st = apl_alloc(ctx, out_elem, 1, oext, out);
  if (st != APL_OK) { *handled = true; return st; }
  const void *ptrs[1] = {m->owner->data + m->origin};
  int64_t strides[2] = {m->stride[0], m->stride[1]};
  (void)fn(out->owner->data, ptrs, strides, nc, nr, 0);
  if (!ctx->fast_math && !verify_f64_array_finite(out)) {
    apl_release(out);
    return APL_OK;
  }
  apl_update_i64_range(out);
  ctx->stats.jit_runs++;
  ctx->stats.rank_runs++;
  if (use_vec) ctx->stats.simd_runs++;
  ctx->stats.fused_ops += 2;
  *handled = true;
  return APL_OK;
}

/* Fused 2D DAG Row Reduce (`+/⍤1 (D × D)`, `+/⍤1 (X × X)`): avoids materializing
 * an entire R×C intermediate matrix by fusing the pointwise 2D DAG directly into
 * a dual-accumulator AVX2 FMA row-reduction loop! */
static AplStatus run_jit_rank_red2d_dag(AplCtx *ctx, uint8_t rprim, const AplDag *d,
                                        int root_id, AplArray *out, bool *handled) {
  if (!d->has_domain || d->rank != 2 || d->nnodes < 2) return APL_OK;
  uint64_t nr = d->extent[0], nc = d->extent[1];
  if (nr == 0 || nc < 4) return APL_OK;
  if (!ctx->force_jit && nr * nc < ctx->jit_min_elems) return APL_OK;
  if (rprim != APL_P_ADD && rprim != APL_P_MUL && rprim != APL_P_MIN && rprim != APL_P_MAX)
    return APL_OK;
  const DagNode *rn = &d->nodes[root_id];
  uint8_t out_elem = (rn->elem == APL_F64) ? APL_F64 : APL_I64;
  if (out_elem == APL_I64 && !ctx->fast_math && !prove_reduce_i64_safe(rprim, rn, nc))
    return APL_OK;
  uint64_t discarded = (rprim == APL_P_MIN || rprim == APL_P_MAX)
      ? UINT64_C(1) << root_id : 0;
  if (!dag_finiteness_guard(ctx, d, discarded)) return APL_OK;
  if (ctx->strict_fp_fold && out_elem == APL_F64) return APL_OK;
  int rlop = prim_to_vec_dyad_op(rprim, out_elem);
  if (rlop < 0 || !dag_can_vec(d, root_id)) return APL_OK;

  bool root_mul = rn->kind == D_DYAD && rn->prim == APL_P_MUL &&
      root_id == (int)(d->nnodes - 1);
  bool allow_fma = out_elem == APL_F64 &&
      ((rprim == APL_P_ADD && root_mul) || dag_has_fma_candidate(d)) &&
      (ctx->fast_math || dag_proves_finite(d));
  bool fuse_fma = allow_fma && rprim == APL_P_ADD && root_mul;
  uint8_t extra = (uint8_t)(rprim_code(rprim) | (allow_fma ? 32 : 0) |
                            (fuse_fma ? 64 : 0));
  uint8_t key[DAG_KEY_MAX];
  uint32_t klen = build_dag_key(key, sizeof key, KERN_RANK_RED2D_DAG, extra,
                                out_elem, ctx->fast_math, d, root_id, -1);
  if (!klen) return APL_OK;
  uint64_t kh = fnv64(key, klen);
  AplKernelFn fn = NULL;
  AplKernelEntry *ce = cache_lookup(ctx, key, klen, kh);
  if (ce) {
    fn = cache_hit_fn(ctx, ce, nr * nc);
  } else {
    AB_BEGIN(6);
    BLK(ent);
    AirType aty = apl_to_air_elem(out_elem);
    unsigned a_dst = ARG(0), a_ptrs = ARG(1), a_str = ARG(2), a_c = ARG(3), a_r = ARG(4);
    unsigned vl = SVL(aty), vl2 = SHL(vl, I(1)), vbytes = SHL(vl, I(3));
    unsigned v_dst = VI64(), v_c = VI64(), v_r = VI64();
    unsigned v_vl = VI64(), v_vl2 = VI64(), v_vb = VI64(), v_c2 = VI64(), v_c1 = VI64();
    unsigned v_i = VI64(), v_j = VI64(), v_roff = VI64();
    unsigned v_va0 = VSVEC(), v_va1 = VSVEC(), v_acc = VAR(aty);
    unsigned ptr_v[DAG_MAX_LEAVES], str_v[DAG_MAX_LEAVES], spl_v[DAG_MAX_LEAVES];
    VS(v_dst, a_dst); VS(v_c, a_c); VS(v_r, a_r);
    VS(v_vl, vl); VS(v_vl2, vl2); VS(v_vb, vbytes);
    VS(v_c2, BAND(a_c, SUB(I(0), vl2))); VS(v_c1, BAND(a_c, SUB(I(0), vl))); VS(v_i, I(0));
    DO(d->nleaves, {
      ptr_v[i] = VI64(); VS(ptr_v[i], LD_TAB(a_ptrs, i));
      str_v[i] = VI64(); VS(str_v[i], LD_TAB(a_str, i));
    });
    ab_hoist_svec_scalars(ab, d, out_elem, ptr_v, spl_v);
    END_NEXT(ent);

    BLK(rhead); END_JNZ(rhead, ULT(VG(v_i), VG(v_r)));
    BLK(done);  END_RET(done, I(0));

    BLK(rbody);
    unsigned rbase = MUL(VG(v_i), VG(v_c)), roff = SHL(rbase, I(3));
    VS(v_roff, roff);
    unsigned init_s;
    if (rprim == APL_P_ADD)      init_s = out_elem == APL_F64 ? F(0.0) : I(0);
    else if (rprim == APL_P_MUL) init_s = out_elem == APL_F64 ? F(1.0) : I(1);
    else {
      unsigned sn0[DAG_MAX_NODES];
      (void)ab_emit_dag(ab, d, rbase, ptr_v, str_v, sn0);
      init_s = sn0[root_id];
    }
    unsigned vinit = SSPLAT(aty, init_s);
    VS(v_va0, vinit); VS(v_va1, vinit); VS(v_j, I(0));
    END_NEXT(rbody);

    BLK(vh2); END_JNZ(vh2, ULT(VG(v_j), VG(v_c2)));
    BLK(vh1); END_JNZ(vh1, ULT(VG(v_j), VG(v_c1)));

    BLK(hmerge);
    VS(v_acc, SRED(rlop, aty, SLANE(rlop, aty, VG(v_va0), VG(v_va1))));
    END_NEXT(hmerge);

    BLK(thead); END_JNZ(thead, ULT(VG(v_j), VG(v_c)));

    BLK(rstore);
    unsigned ii = VG(v_i);
    ST_E(out_elem, IDX8(VG(v_dst), ii), VG(v_acc));
    VS(v_i, ADD(ii, I(1)));
    END_JMP(rstore, rhead);

    BLK(vb2);
    unsigned jj = VG(v_j), b0 = ADD(VG(v_roff), SHL(jj, I(3))), b1 = ADD(b0, VG(v_vb));
    unsigned v0[DAG_MAX_NODES], v1[DAG_MAX_NODES];
    if (fuse_fma) {
      (void)ab_emit_dag_svec_n(ab, d, out_elem, true, (uint8_t)root_id, b0, ptr_v, spl_v, v0);
      (void)ab_emit_dag_svec_n(ab, d, out_elem, true, (uint8_t)root_id, b1, ptr_v, spl_v, v1);
      VS(v_va0, SFMADD(AIR_F64, v0[rn->a], v0[rn->b], VG(v_va0)));
      VS(v_va1, SFMADD(AIR_F64, v1[rn->a], v1[rn->b], VG(v_va1)));
    } else {
      (void)ab_emit_dag_svec(ab, d, out_elem, allow_fma, b0, ptr_v, spl_v, v0);
      (void)ab_emit_dag_svec(ab, d, out_elem, allow_fma, b1, ptr_v, spl_v, v1);
      VS(v_va0, SLANE(rlop, aty, VG(v_va0), v0[root_id]));
      VS(v_va1, SLANE(rlop, aty, VG(v_va1), v1[root_id]));
    }
    VS(v_j, ADD(jj, VG(v_vl2)));
    END_JMP(vb2, vh2);

    BLK(vb1);
    unsigned j1 = VG(v_j), b1s = ADD(VG(v_roff), SHL(j1, I(3))), v1s[DAG_MAX_NODES];
    if (fuse_fma) {
      (void)ab_emit_dag_svec_n(ab, d, out_elem, true, (uint8_t)root_id, b1s, ptr_v, spl_v, v1s);
      VS(v_va0, SFMADD(AIR_F64, v1s[rn->a], v1s[rn->b], VG(v_va0)));
    } else {
      (void)ab_emit_dag_svec(ab, d, out_elem, allow_fma, b1s, ptr_v, spl_v, v1s);
      VS(v_va0, SLANE(rlop, aty, VG(v_va0), v1s[root_id]));
    }
    VS(v_j, ADD(j1, VG(v_vl)));
    END_JMP(vb1, vh1);

    BLK(tbody);
    unsigned jt = VG(v_j), lin = ADD(MUL(VG(v_i), VG(v_c)), jt), sn[DAG_MAX_NODES];
    (void)ab_emit_dag(ab, d, lin, ptr_v, str_v, sn);
    VS(v_acc, ab_emit_reduce_step(ab, rprim, out_elem, VG(v_acc), sn[root_id]));
    VS(v_j, ADD(jt, I(1)));
    END_JMP(tbody, thead);

    PATCH(rhead, rbody); PATCH(vh2, vb2); PATCH(vh1, vb1); PATCH(thead, tbody);
    fn = compile_and_cache_ex(ctx, ab, key, klen, kh, KERN_RANK_RED2D_DAG, nr * nc);
    AB_END();
    if (!fn) return APL_OK;
  }

  uint64_t oext[1] = {nr};
  AplStatus st = apl_alloc(ctx, out_elem, 1, oext, out);
  if (st != APL_OK) { *handled = true; return st; }
  const void *ptrs[DAG_MAX_LEAVES];
  int64_t strides[DAG_MAX_LEAVES];
  prepare_leaf_args(d, ptrs, strides);
  (void)fn(out->owner->data, ptrs, strides, nc, nr, 0);
  if (!ctx->fast_math && !verify_f64_array_finite(out)) {
    apl_release(out);
    return APL_OK;
  }
  apl_update_i64_range(out);
  ctx->stats.jit_runs++;
  ctx->stats.rank_runs++;
  ctx->stats.simd_runs++;
  ctx->stats.fused_ops += d->nnodes + 1;
  *handled = true;
  return APL_OK;
}

/* ---- Kernel 7: Rank-Cell Fused 2D Row Broadcast (`V (op⍤0 1) M`, `M (op⍤1 0) V`) ---- */

static AplStatus run_jit_rank_map2d(AplCtx *ctx, uint8_t prim, const AplArray *vec,
                                    const AplArray *mat, bool vec_on_left,
                                    AplArray *out, bool *handled) {
  if (vec->rank != 1 || mat->rank != 2 ||
      vec->elem == APL_BIT || mat->elem == APL_BIT ||
      vec->elem > APL_F64 || mat->elem > APL_F64) return APL_OK;
  uint64_t nr = mat->extent[0], nc = mat->extent[1];
  if (vec->extent[0] != nr || nr == 0 || nc == 0) return APL_OK;
  if (!ctx->force_jit && nr * nc < ctx->jit_min_elems) return APL_OK;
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

  int lop = prim_to_vec_dyad_op(prim, out_elem);
  bool use_vec = lop >= 0 && mat->contiguous && mat->elem == out_elem && nc >= 2;

  uint8_t key[16] = {KERN_RANK_MAP2D, prim, out_elem, vec->elem, mat->elem,
                     (uint8_t)((vec_on_left ? 1 : 0) | (use_vec ? 2 : 0) |
                               (!ctx->fast_math && out_elem == APL_F64 ? 4 : 0))};
  uint64_t kh = fnv64(key, 6);
  AplKernelFn fn = NULL;
  AplKernelEntry *ce = cache_lookup(ctx, key, 6, kh);
  if (ce) {
    fn = cache_hit_fn(ctx, ce, nr * nc);
  } else {
    AB_BEGIN(6);
    BLK(ent);
    AirType aty = apl_to_air_elem(out_elem);
    unsigned a_dst = ARG(0), a_ptrs = ARG(1), a_str = ARG(2), a_c = ARG(3), a_r = ARG(4);
    unsigned v_dst = VI64(), v_vp = VI64(), v_mp = VI64();
    unsigned v_vs = VI64(), v_ms0 = VI64(), v_ms1 = VI64();
    unsigned v_r = VI64(), v_c = VI64(), v_i = VI64(), v_j = VI64();
    unsigned v_rowm = VI64(), v_rowd = VI64(), v_sval = VAR(aty);
    VS(v_dst, a_dst); VS(v_vp, LD_TAB(a_ptrs, 0)); VS(v_mp, LD_TAB(a_ptrs, 1));
    VS(v_vs, LD_TAB(a_str, 0)); VS(v_ms0, LD_TAB(a_str, 1)); VS(v_ms1, LD_TAB(a_str, 2));
    VS(v_c, a_c); VS(v_r, a_r); VS(v_i, I(0));

    if (use_vec) {
      bool inline_fin = (!ctx->fast_math && out_elem == APL_F64);
      unsigned vl = SVL(aty), vl2 = SHL(vl, I(1)), vbytes = SHL(vl, I(3));
      unsigned v_vl = VI64(), v_vl2 = VI64(), v_vb = VI64();
      unsigned v_c2 = VI64(), v_c1 = VI64(), v_svec = VSVEC();
      unsigned v_z = 0, v_chk = 0, s_chk = 0;
      VS(v_vl, vl); VS(v_vl2, vl2); VS(v_vb, vbytes);
      VS(v_c2, BAND(a_c, SUB(I(0), vl2))); VS(v_c1, BAND(a_c, SUB(I(0), vl)));
      if (inline_fin) {
        v_z = VSVEC(); v_chk = VSVEC(); s_chk = VF64();
        unsigned zv = SSPLAT(AIR_F64, F(0.0));
        VS(v_z, zv); VS(v_chk, zv); VS(s_chk, F(0.0));
      }
      END_NEXT(ent);

      BLK(rhead); END_JNZ(rhead, ULT(VG(v_i), VG(v_r)));
      BLK(done);
      if (inline_fin) {
        unsigned rchk = FADD(SRED(AIR_LANE_FADD, AIR_F64, VG(v_chk)), VG(s_chk));
        END_RET(done, FNE(rchk, rchk));
      } else {
        END_RET(done, I(0));
      }

      BLK(rbody);
      unsigned ii = VG(v_i);
      unsigned vv = LD_E(vec->elem, ADD(VG(v_vp), MUL(ii, VG(v_vs))));
      if (out_elem == APL_F64) vv = TO_F64(vv, vec->elem);
      VS(v_sval, vv);
      VS(v_svec, SSPLAT(aty, vv)); /* broadcast V[r] once per row */
      VS(v_rowm, ADD(VG(v_mp), MUL(ii, VG(v_ms0))));
      VS(v_rowd, IDX8(VG(v_dst), MUL(ii, VG(v_c))));
      VS(v_j, I(0));
      END_NEXT(rbody);

      BLK(vh2);   END_JNZ(vh2,   ULT(VG(v_j), VG(v_c2)));
      BLK(vh1);   END_JNZ(vh1,   ULT(VG(v_j), VG(v_c1)));
      BLK(thead); END_JNZ(thead, ULT(VG(v_j), VG(v_c)));
      BLK(rnext); VS(v_i, ADD(VG(v_i), I(1))); END_JMP(rnext, rhead);

      BLK(vb2);
      unsigned jj = VG(v_j), b0 = SHL(jj, I(3)), b1 = ADD(b0, VG(v_vb));
      unsigned rm = VG(v_rowm), rd = VG(v_rowd), sv = VG(v_svec);
      unsigned m0 = SLD(aty, ADD(rm, b0)), m1 = SLD(aty, ADD(rm, b1));
      unsigned r0 = SLANE(lop, aty, vec_on_left ? sv : m0, vec_on_left ? m0 : sv);
      unsigned r1 = SLANE(lop, aty, vec_on_left ? sv : m1, vec_on_left ? m1 : sv);
      SST(aty, ADD(rd, b0), r0);
      SST(aty, ADD(rd, b1), r1);
      if (inline_fin) {
        unsigned zv = VG(v_z);
        unsigned c0 = SFMADD(AIR_F64, r0, zv, VG(v_chk));
        VS(v_chk, SFMADD(AIR_F64, r1, zv, c0));
      }
      VS(v_j, ADD(jj, VG(v_vl2)));
      END_JMP(vb2, vh2);

      BLK(vb1);
      unsigned j1 = VG(v_j), b1s = SHL(j1, I(3));
      unsigned mv1 = SLD(aty, ADD(VG(v_rowm), b1s)), sv1 = VG(v_svec);
      unsigned r1s = SLANE(lop, aty, vec_on_left ? sv1 : mv1, vec_on_left ? mv1 : sv1);
      SST(aty, ADD(VG(v_rowd), b1s), r1s);
      if (inline_fin)
        VS(v_chk, SFMADD(AIR_F64, r1s, VG(v_z), VG(v_chk)));
      VS(v_j, ADD(j1, VG(v_vl)));
      END_JMP(vb1, vh1);

      BLK(tbody);
      unsigned jt = VG(v_j), toff = SHL(jt, I(3));
      unsigned mt = LD_E(out_elem, ADD(VG(v_rowm), toff)), stv = VG(v_sval);
      unsigned lhs = vec_on_left ? stv : mt, rhs = vec_on_left ? mt : stv;
      unsigned res = (prim == APL_P_DIV) ? FDIV(lhs, rhs)
                                         : ab_emit_reduce_step(ab, prim, out_elem, lhs, rhs);
      ST_E(out_elem, ADD(VG(v_rowd), toff), res);
      if (inline_fin)
        VS(s_chk, FADD(VG(s_chk), FMUL(res, F(0.0))));
      VS(v_j, ADD(jt, I(1)));
      END_JMP(tbody, thead);

      PATCH(rhead, rbody); PATCH(vh2, vb2); PATCH(vh1, vb1); PATCH(thead, tbody);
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

    fn = compile_and_cache_ex(ctx, ab, key, 6, kh, KERN_RANK_MAP2D, nr * nc);
    AB_END();
    if (!fn) return APL_OK;
  }

  uint64_t oext[2] = {nr, nc};
  AplStatus st = apl_alloc(ctx, out_elem, 2, oext, out);
  if (st != APL_OK) { *handled = true; return st; }
  const void *ptrs[2] = {vec->owner->data + vec->origin, mat->owner->data + mat->origin};
  int64_t strides[3] = {vec->stride[0], mat->stride[0], mat->stride[1]};
  int64_t nonfin = fn(out->owner->data, ptrs, strides, nc, nr, 0);
  if (!ctx->fast_math && out_elem == APL_F64) {
    if (use_vec ? (nonfin != 0) : !verify_f64_array_finite(out)) {
      apl_release(out);
      return APL_OK;
    }
  }
  apl_update_i64_range(out);
  ctx->stats.jit_runs++;
  ctx->stats.rank_runs++;
  if (use_vec) ctx->stats.simd_runs++;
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

/* ---- General 2D Boolean Stencil Sum Fusion via SWAR Carry-Save Adder ----
 * Matches any additive tree `e1 + e2 + ... + ek` (2 <= k <= 15) whose leaves
 * are 2D contiguous 64-bit-aligned APL_BIT matrices or toroidal axis-0/axis-1
 * shifts (`dr ⊖ M`, `dc ⌽ M`, or compositions thereof). Sums 64 cells per cycle
 * using a 4-bit bit-sliced vertical adder and unpacks directly into APL_I8. */

typedef struct {
  const UJ *words;
  UJ dr, dc;
} BitStencilTerm;

static bool collect_bit_stencil_leaf(AplCtx *ctx, const AplAst *ast, AplExprId id,
                                     J dr, J dc, UJ *nr_io, UJ *nc_io,
                                     BitStencilTerm *terms, int *nterms, int depth) {
  if (depth > 16 || *nterms >= 15) R false;
  const AplNode *n = &ast->nodes[id];
  if (n->kind == APL_N_DYAD) {
    const AplAst *fast = ast; AplExprId fid = n->b;
    resolve_fn(ctx, &fast, &fid);
    const AplNode *fn = &fast->nodes[fid];
    if (fn->kind == APL_N_PRIM && (fn->prim == APL_P_REVERSE || fn->prim == APL_P_REVERSE1)) {
      const AplNode *kn = &ast->nodes[n->a];
      J k = 0;
      if (kn->kind == APL_N_LITERAL && kn->lit.count == 1 && IS_INT(kn->lit.elem)) {
        k = apl_read_i64_at(&kn->lit, kn->lit.origin);
      } else {
        AplArray ka;
        if (apl_eval_ref(ctx, ast, n->a, &ka) != APL_OK) R false;
        bool ok = (ka.count == 1 && IS_INT(ka.elem));
        if (ok) k = apl_read_i64_at(&ka, ka.origin);
        apl_release(&ka);
        if (!ok) R false;
      }
      if (fn->prim == APL_P_REVERSE1) dr += k; else dc += k;
      R collect_bit_stencil_leaf(ctx, ast, n->c, dr, dc, nr_io, nc_io, terms, nterms, depth + 1);
    }
    R false;
  }
  const AplArray *a = NULL;
  if (n->kind == APL_N_VAR) {
    if (ctx->dfn_depth > 0) {
      const AplDfnFrame *fr = &ctx->dfn_stack[ctx->dfn_depth - 1];
      for (uint8_t li = 0; li < fr->nlocals; ++li) {
        if (fr->locals[li].hash == n->name_hash &&
            strcmp(fr->locals[li].name, n->name) == 0) {
          if (fr->locals[li].is_lazy) R false;
          a = &fr->locals[li].val;
          break;
        }
      }
    }
    if (!a) {
      AplBinding *b = apl_lookup_var(ctx, n->name, n->name_hash);
      if (b && !b->is_func) a = &b->val;
    }
  } else if (n->kind == APL_N_DFN_ARG && ctx->dfn_depth > 0) {
    const AplDfnFrame *f = &ctx->dfn_stack[ctx->dfn_depth - 1];
    a = (n->flags == 0) ? &f->omega : (f->has_alpha ? &f->alpha : NULL);
  }
  if (!a || a->elem != APL_BIT || a->rank != 2 || !a->contiguous ||
      (a->origin & 63) != 0 || a->extent[0] == 0 || a->extent[1] < 64 ||
      (a->extent[1] & 63u) != 0)
    R false;
  UJ nr = a->extent[0], nc = a->extent[1];
  if (*nr_io == 0) { *nr_io = nr; *nc_io = nc; }
  else if (*nr_io != nr || *nc_io != nc) R false;
  J rm = dr % (J)nr; if (rm < 0) rm += (J)nr;
  J cm = dc % (J)nc; if (cm < 0) cm += (J)nc;
  terms[(*nterms)++] = (BitStencilTerm){
      .words = PTR_BIT(a) + (a->origin >> 6), .dr = (UJ)rm, .dc = (UJ)cm};
  R true;
}

static bool collect_bit_stencil_sum(AplCtx *ctx, const AplAst *ast, AplExprId id,
                                    UJ *nr_io, UJ *nc_io,
                                    BitStencilTerm *terms, int *nterms, int depth) {
  if (depth > 32 || *nterms >= 15) R false;
  const AplNode *n = &ast->nodes[id];
  if (n->kind == APL_N_DYAD) {
    const AplAst *fast = ast; AplExprId fid = n->b;
    resolve_fn(ctx, &fast, &fid);
    const AplNode *fn = &fast->nodes[fid];
    if (fn->kind == APL_N_PRIM && fn->prim == APL_P_ADD) {
      R collect_bit_stencil_sum(ctx, ast, n->a, nr_io, nc_io, terms, nterms, depth + 1) &&
        collect_bit_stencil_sum(ctx, ast, n->c, nr_io, nc_io, terms, nterms, depth + 1);
    }
  }
  R collect_bit_stencil_leaf(ctx, ast, id, 0, 0, nr_io, nc_io, terms, nterms, 0);
}

static UJ g_bit8_to_bytes[256];
static bool g_bit8_init = false;

static AplStatus try_eval_bit_stencil_sum(AplCtx *ctx, const AplAst *ast,
                                          AplExprId id, AplArray *out,
                                          bool *handled) {
  const AplNode *n = &ast->nodes[id];
  if (n->kind != APL_N_DYAD) R APL_OK;
  const AplAst *fast = ast; AplExprId fid = n->b;
  resolve_fn(ctx, &fast, &fid);
  if (fast->nodes[fid].kind != APL_N_PRIM || fast->nodes[fid].prim != APL_P_ADD)
    R APL_OK;

  UJ nr = 0, nc = 0;
  BitStencilTerm terms[15];
  int nt = 0;
  if (!collect_bit_stencil_sum(ctx, ast, id, &nr, &nc, terms, &nt, 0) || nt < 2)
    R APL_OK;

  if (!g_bit8_init) {
    DOK(m, 256, {
      UJ v = 0;
      DOK(j, 8, if ((m >> j) & 1u) v |= UINT64_C(1) << (j * 8u));
      g_bit8_to_bytes[m] = v;
    });
    g_bit8_init = true;
  }

  UJ oext[2] = {nr, nc};
  AplStatus st = apl_alloc(ctx, APL_I8, 2, oext, out);
  if (st != APL_OK) { *handled = true; R st; }
  B *dst = out->owner->data;
  UJ nw = nc >> 6;

  if (nw == 1) {
    /* Fast 64-col path: 1 uint64_t per row, 1 ror64 per horizontal shift! */
    DOK(r, nr, {
      UJ b0 = 0, b1 = 0, b2 = 0, b3 = 0;
      for (int t = 0; t < nt; ++t) {
        UJ sr = r + terms[t].dr; if (sr >= nr) sr -= nr;
        UJ w = terms[t].words[sr];
        unsigned sh = (unsigned)terms[t].dc;
        if (sh) w = (w >> sh) | (w << (64u - sh));
        UJ c0 = b0 & w; b0 ^= w;
        UJ c1 = b1 & c0; b1 ^= c0;
        UJ c2 = b2 & c1; b2 ^= c1;
        b3 ^= c2;
      }
      B *row_dst = dst + r * 64u;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
      for (unsigned g = 0; g < 8; ++g) {
        unsigned sh = g * 8u;
        UJ w8 = g_bit8_to_bytes[(b0 >> sh) & 255u]
              | (g_bit8_to_bytes[(b1 >> sh) & 255u] << 1)
              | (g_bit8_to_bytes[(b2 >> sh) & 255u] << 2)
              | (g_bit8_to_bytes[(b3 >> sh) & 255u] << 3);
        memcpy(row_dst + sh, &w8, 8);
      }
#else
      DOK(c, 64, row_dst[c] = (B)(((b0>>c)&1) | (((b1>>c)&1)<<1) | (((b2>>c)&1)<<2) | (((b3>>c)&1)<<3)));
#endif
    });
  } else {
    /* General multi-word (nc = 64 * nw) toroidal 2D stencil sum. */
    DOK(r, nr, {
      B *row_dst = dst + r * nc;
      DOK(wi, nw, {
        UJ b0 = 0, b1 = 0, b2 = 0, b3 = 0;
        for (int t = 0; t < nt; ++t) {
          UJ sr = r + terms[t].dr; if (sr >= nr) sr -= nr;
          const UJ *srow = terms[t].words + sr * nw;
          UJ ws = terms[t].dc >> 6;
          unsigned bs = (unsigned)(terms[t].dc & 63u);
          UJ w0 = wi + ws; if (w0 >= nw) w0 -= nw;
          UJ v = srow[w0];
          if (bs) {
            UJ w1 = w0 + 1u; if (w1 >= nw) w1 = 0;
            v = (v >> bs) | (srow[w1] << (64u - bs));
          }
          UJ c0 = b0 & v; b0 ^= v;
          UJ c1 = b1 & c0; b1 ^= c0;
          UJ c2 = b2 & c1; b2 ^= c1;
          b3 ^= c2;
        }
        B *wdst = row_dst + (wi << 6);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        for (unsigned g = 0; g < 8; ++g) {
          unsigned sh = g * 8u;
          UJ w8 = g_bit8_to_bytes[(b0 >> sh) & 255u]
                | (g_bit8_to_bytes[(b1 >> sh) & 255u] << 1)
                | (g_bit8_to_bytes[(b2 >> sh) & 255u] << 2)
                | (g_bit8_to_bytes[(b3 >> sh) & 255u] << 3);
          memcpy(wdst + sh, &w8, 8);
        }
#else
        DOK(c, 64, wdst[c] = (B)(((b0>>c)&1) | (((b1>>c)&1)<<1) | (((b2>>c)&1)<<2) | (((b3>>c)&1)<<3)));
#endif
      });
    });
  }
  out->owner->range_known = 1;
  out->owner->lo = 0;
  out->owner->hi = nt;
  ctx->stats.jit_runs++;
  ctx->stats.fused_ops += (uint64_t)nt;
  *handled = true;
  R APL_OK;
}

/* ---- Halide-Style 2D Bit-Stencil Dfn AIR JIT Compiler ----
 *
 * Analyzes ANY monadic 2D boolean cellular automaton / morphological filter dfn
 * (e.g. Conway's Game of Life, HighLife, Day&Night, 3x3/5x5 bit stencils) on a
 * packed APL_BIT matrix (nc = 64 * nw) and compiles it into ONE cached native
 * AIR JIT kernel with ZERO intermediate buffers and ZERO APL_I8 unpack:
 *   1. Halide Inline: symbolic (dr, dc) shift tracking for `k⊖` / `k⌽` locals.
 *   2. Wallace 3:2 CSA tree: sums 2..15 bit planes into 4 bit planes (b0..b3).
 *   3. Bit-plane predicates: compiles `n = c`, `<`, `≤`, `>`, `≥`, `~`, `∧`, `∨`
 *      directly to 64-bit word ops on (b0..b3) and shifted input planes.
 *   4. Halide PartitionLoops + RotateRegisters: splits row loop into prologue,
 *      branch-free modulo-free steady-state interior (rotating 3 row words in
 *      registers for radius-1 nw==1 -> 1 load/64 cells!), and epilogue. */

enum { STV_SHIFT = 1, STV_SUM = 2, STV_EXPR = 3 };
enum { STE_SHIFT = 1, STE_CMP = 2, STE_NOT = 3, STE_AND = 4, STE_OR = 5, STE_EQ = 6, STE_NE = 7 };

typedef struct { uint8_t nt; int8_t dr[15], dc[15]; } StSum;
typedef struct { uint8_t op, a, b, c; int8_t dr, dc; } StExpr;
typedef struct {
  const char *name; uint32_t hash;
  uint8_t kind, idx; int8_t dr, dc;
} StVar;

typedef struct {
  StSum sums[4]; uint8_t nsums;
  StExpr exprs[32]; uint8_t nexprs;
  StVar vars[16]; uint8_t nvars;
  int8_t udr[16], udc[16]; uint8_t nsh;
} StPlan;

static int st_find_var(const StPlan *P, const char *name, uint32_t h) {
  DO(P->nvars, if (P->vars[i].hash == h && strcmp(P->vars[i].name, name) == 0) R (int)i);
  R -1;
}

static int st_add_shift(StPlan *P, int8_t dr, int8_t dc) {
  DO(P->nsh, if (P->udr[i] == dr && P->udc[i] == dc) R (int)i);
  if (P->nsh >= 16) R -1;
  P->udr[P->nsh] = dr; P->udc[P->nsh] = dc;
  R (int)P->nsh++;
}

static int st_add_expr(StPlan *P, StExpr e) {
  DO(P->nexprs, {
    const StExpr *x = &P->exprs[i];
    if (x->op == e.op && x->a == e.a && x->b == e.b && x->c == e.c &&
        x->dr == e.dr && x->dc == e.dc) R (int)i;
  });
  if (P->nexprs >= 32) R -1;
  P->exprs[P->nexprs] = e;
  R (int)P->nexprs++;
}

static bool st_const_int(const AplAst *ast, AplExprId id, int *out_k) {
  if (!id || id >= ast->len) R false;
  const AplNode *n = &ast->nodes[id];
  if (n->kind == APL_N_LITERAL && n->lit.count == 1 && IS_INT(n->lit.elem)) {
    J v = apl_read_i64_at(&n->lit, n->lit.origin);
    if (v >= -64 && v <= 64) { *out_k = (int)v; R true; }
  }
  R false;
}

static bool st_eval_shift(const AplCtx *ctx, const AplAst *ast, AplExprId id,
                          const StPlan *P, int8_t *dr, int8_t *dc, int dep) {
  if (!id || id >= ast->len || dep > 12) R false;
  const AplNode *n = &ast->nodes[id];
  if (n->kind == APL_N_DFN_ARG && n->flags == 0) { *dr = 0; *dc = 0; R true; }
  if (n->kind == APL_N_VAR) {
    int vi = st_find_var(P, n->name, n->name_hash);
    if (vi >= 0 && P->vars[vi].kind == STV_SHIFT) {
      *dr = P->vars[vi].dr; *dc = P->vars[vi].dc; R true;
    }
    R false;
  }
  if (n->kind == APL_N_DYAD) {
    const AplAst *fast = ast; AplExprId fid = n->b;
    resolve_fn(ctx, &fast, &fid);
    const AplNode *fn = &fast->nodes[fid];
    if (fn->kind == APL_N_PRIM && (fn->prim == APL_P_REVERSE1 || fn->prim == APL_P_REVERSE)) {
      int k = 0; int8_t r0 = 0, c0 = 0;
      if (!st_const_int(ast, n->a, &k)) R false;
      if (!st_eval_shift(ctx, ast, n->c, P, &r0, &c0, dep + 1)) R false;
      int nr = r0 + (fn->prim == APL_P_REVERSE1 ? k : 0);
      int nc = c0 + (fn->prim == APL_P_REVERSE  ? k : 0);
      if (nr < -2 || nr > 2 || nc < -2 || nc > 2) R false;
      *dr = (int8_t)nr; *dc = (int8_t)nc; R true;
    }
  }
  R false;
}

static bool st_collect_sum(const AplCtx *ctx, const AplAst *ast, AplExprId id,
                           const StPlan *P, StSum *s, int dep) {
  if (!id || id >= ast->len || dep > 20 || s->nt >= 15) R false;
  int8_t dr = 0, dc = 0;
  if (st_eval_shift(ctx, ast, id, P, &dr, &dc, 0)) {
    s->dr[s->nt] = dr; s->dc[s->nt] = dc; s->nt++;
    R true;
  }
  const AplNode *n = &ast->nodes[id];
  if (n->kind == APL_N_VAR) {
    int vi = st_find_var(P, n->name, n->name_hash);
    if (vi >= 0 && P->vars[vi].kind == STV_SUM) {
      const StSum *sub = &P->sums[P->vars[vi].idx];
      if ((unsigned)s->nt + sub->nt > 15u) R false;
      DO(sub->nt, { s->dr[s->nt] = sub->dr[i]; s->dc[s->nt] = sub->dc[i]; s->nt++; });
      R true;
    }
    R false;
  }
  if (n->kind == APL_N_DYAD) {
    const AplAst *fast = ast; AplExprId fid = n->b;
    resolve_fn(ctx, &fast, &fid);
    if (fast->nodes[fid].kind == APL_N_PRIM && fast->nodes[fid].prim == APL_P_ADD)
      R st_collect_sum(ctx, ast, n->a, P, s, dep + 1) &&
        st_collect_sum(ctx, ast, n->c, P, s, dep + 1);
  }
  R false;
}

static int st_parse_sum_ref(const AplCtx *ctx, const AplAst *ast, AplExprId id, StPlan *P) {
  if (!id || id >= ast->len) R -1;
  const AplNode *n = &ast->nodes[id];
  if (n->kind == APL_N_VAR) {
    int vi = st_find_var(P, n->name, n->name_hash);
    if (vi >= 0 && P->vars[vi].kind == STV_SUM) R (int)P->vars[vi].idx;
    R -1;
  }
  if (n->kind == APL_N_DYAD) {
    StSum tmp = {0};
    if (st_collect_sum(ctx, ast, id, P, &tmp, 0) && tmp.nt >= 2 && P->nsums < 4) {
      DO(tmp.nt, if (st_add_shift(P, tmp.dr[i], tmp.dc[i]) < 0) R -1);
      P->sums[P->nsums] = tmp;
      R (int)P->nsums++;
    }
  }
  R -1;
}

static int st_build_expr(const AplCtx *ctx, const AplAst *ast, AplExprId id,
                         StPlan *P, int dep) {
  if (!id || id >= ast->len || dep > 24) R -1;
  int8_t dr = 0, dc = 0;
  if (st_eval_shift(ctx, ast, id, P, &dr, &dc, 0)) {
    if (st_add_shift(P, dr, dc) < 0) R -1;
    R st_add_expr(P, (StExpr){.op = STE_SHIFT, .dr = dr, .dc = dc});
  }
  const AplNode *n = &ast->nodes[id];
  if (n->kind == APL_N_VAR) {
    int vi = st_find_var(P, n->name, n->name_hash);
    if (vi >= 0 && P->vars[vi].kind == STV_EXPR) R (int)P->vars[vi].idx;
    R -1;
  }
  if (n->kind == APL_N_MONAD) {
    const AplAst *fast = ast; AplExprId fid = n->a;
    resolve_fn(ctx, &fast, &fid);
    if (fast->nodes[fid].kind == APL_N_PRIM && fast->nodes[fid].prim == APL_P_NOT) {
      int a = st_build_expr(ctx, ast, n->b, P, dep + 1);
      R (a < 0) ? -1 : st_add_expr(P, (StExpr){.op = STE_NOT, .a = (B)a});
    }
    R -1;
  }
  if (n->kind == APL_N_DYAD) {
    const AplAst *fast = ast; AplExprId fid = n->b;
    resolve_fn(ctx, &fast, &fid);
    if (fast->nodes[fid].kind != APL_N_PRIM) R -1;
    B p = fast->nodes[fid].prim;
    if (p >= APL_P_LT && p <= APL_P_NE) {
      int k = 0, si = -1;
      B p2 = p;
      if (st_const_int(ast, n->c, &k) && k >= 0 && k <= 15) {
        si = st_parse_sum_ref(ctx, ast, n->a, P);
      } else if (st_const_int(ast, n->a, &k) && k >= 0 && k <= 15) {
        si = st_parse_sum_ref(ctx, ast, n->c, P);
        p2 = (p == APL_P_LT) ? APL_P_GT : (p == APL_P_LE) ? APL_P_GE
           : (p == APL_P_GT) ? APL_P_LT : (p == APL_P_GE) ? APL_P_LE : p;
      }
      if (si >= 0)
        R st_add_expr(P, (StExpr){.op = STE_CMP, .a = (B)si, .b = p2, .c = (B)k});
    }
    if (p == APL_P_AND || p == APL_P_OR || p == APL_P_EQ || p == APL_P_NE) {
      int a = st_build_expr(ctx, ast, n->a, P, dep + 1);
      int b = st_build_expr(ctx, ast, n->c, P, dep + 1);
      if (a < 0 || b < 0) R -1;
      B op = (p == APL_P_AND) ? STE_AND : (p == APL_P_OR) ? STE_OR
           : (p == APL_P_EQ)  ? STE_EQ  : STE_NE;
      R st_add_expr(P, (StExpr){.op = op, .a = (B)a, .b = (B)b});
    }
  }
  R -1;
}

static bool st_flatten_seq(const AplAst *ast, AplExprId id,
                           AplExprId *stmts, int *nstmts) {
  if (!id || id >= ast->len || *nstmts >= 24) R false;
  const AplNode *n = &ast->nodes[id];
  if (n->kind == APL_N_SEQ)
    R st_flatten_seq(ast, n->a, stmts, nstmts) &&
      st_flatten_seq(ast, n->b, stmts, nstmts);
  stmts[(*nstmts)++] = id;
  R true;
}

/* Emit a 3:2 Wallace Full-Adder / Half-Adder Carry-Save Adder tree in AIR IR
 * summing `nt` (2..15) 64-bit bit-planes into 4 exact bit-planes `out_b[0..3]`. */
static void st_emit_csa(AirBuilder *ab, const unsigned *terms, int nt,
                        unsigned out_b[4]) {
  unsigned col[4][16];
  int cnt[4] = {0, 0, 0, 0};
  for (int i = 0; i < nt; ++i) col[0][cnt[0]++] = terms[i];
  for (int p = 0; p < 4; ++p) {
    while (cnt[p] >= 3) {
      unsigned x = col[p][--cnt[p]], y = col[p][--cnt[p]], z = col[p][--cnt[p]];
      unsigned t = BXOR(x, y);
      col[p][cnt[p]++] = BXOR(t, z);
      if (p + 1 < 4) col[p + 1][cnt[p + 1]++] = BOR(BAND(x, y), BAND(t, z));
    }
    if (cnt[p] == 2) {
      unsigned x = col[p][0], y = col[p][1];
      col[p][0] = BXOR(x, y);
      cnt[p] = 1;
      if (p + 1 < 4) col[p + 1][cnt[p + 1]++] = BAND(x, y);
    }
    out_b[p] = cnt[p] ? col[p][0] : I(0);
  }
}

/* Emit exact 64-bit bitwise predicate `b[0..nb-1] OP c` with zero I8 unpack. */
static unsigned st_emit_ge(AirBuilder *ab, const unsigned b[4], unsigned nb,
                           unsigned c, unsigned all1) {
  if (c == 0) R all1;
  if (c >= (1u << nb)) R I(0);
  unsigned r = (c & 1u) ? b[0] : all1;
  for (unsigned k = 1; k < nb; ++k) {
    if ((c >> k) & 1u) r = (r == all1) ? b[k] : BAND(r, b[k]);
    else if (r != all1) r = BOR(r, b[k]);
  }
  R r;
}

static unsigned st_emit_cmp(AirBuilder *ab, const unsigned b[4], unsigned nt,
                            B prim, unsigned c, unsigned all1) {
  unsigned nb = (nt >= 8u) ? 4u : (nt >= 4u) ? 3u : 2u;
  if (prim == APL_P_EQ || prim == APL_P_NE) {
    unsigned eq;
    if (c > nt) {
      eq = I(0);
    } else {
      eq = ((c & 1u) ? b[0] : BXOR(b[0], all1));
      for (unsigned k = 1; k < nb; ++k) {
        unsigned bk = ((c >> k) & 1u) ? b[k] : BXOR(b[k], all1);
        eq = BAND(eq, bk);
      }
    }
    R (prim == APL_P_EQ) ? eq : BXOR(eq, all1);
  }
  if (prim == APL_P_GE) R st_emit_ge(ab, b, nb, c, all1);
  if (prim == APL_P_GT) R st_emit_ge(ab, b, nb, c + 1u, all1);
  if (prim == APL_P_LT) R BXOR(st_emit_ge(ab, b, nb, c, all1), all1);
  R BXOR(st_emit_ge(ab, b, nb, c + 1u, all1), all1); /* APL_P_LE */
}

/* Evaluate the entire stencil expression DAG on one 64-bit word given the
 * already-shifted word values `sh_v[0..P->nsh-1]` for each unique (dr, dc). */
static unsigned st_emit_word_body(AirBuilder *ab, const StPlan *P,
                                  const unsigned *sh_v, int root_expr) {
  unsigned all1 = U(~UINT64_C(0));
  unsigned sum_b[4][4];
  DO(P->nsums, {
    const StSum *sm = &P->sums[i];
    unsigned tv[15];
    DOK(t, sm->nt, {
      int si = 0;
      DOK(u, P->nsh, if (P->udr[u] == sm->dr[t] && P->udc[u] == sm->dc[t]) { si = (int)u; break; });
      tv[t] = sh_v[si];
    });
    st_emit_csa(ab, tv, sm->nt, sum_b[i]);
  });
  unsigned ev[32];
  DO(P->nexprs, {
    const StExpr *e = &P->exprs[i];
    if (e->op == STE_SHIFT) {
      int si = 0;
      DOK(u, P->nsh, if (P->udr[u] == e->dr && P->udc[u] == e->dc) { si = (int)u; break; });
      ev[i] = sh_v[si];
    } else if (e->op == STE_CMP) {
      ev[i] = st_emit_cmp(ab, sum_b[e->a], P->sums[e->a].nt, e->b, e->c, all1);
    } else if (e->op == STE_NOT) {
      ev[i] = BXOR(ev[e->a], all1);
    } else if (e->op == STE_AND) {
      ev[i] = BAND(ev[e->a], ev[e->b]);
    } else if (e->op == STE_OR) {
      ev[i] = BOR(ev[e->a], ev[e->b]);
    } else if (e->op == STE_EQ) {
      ev[i] = BXOR(BXOR(ev[e->a], ev[e->b]), all1);
    } else {
      ev[i] = BXOR(ev[e->a], ev[e->b]);
    }
  });
  R ev[root_expr];
}

/* Compute horizontally rotated 64-bit words for nw==1 from row words rw[0..2] (dr=-1,0,+1). */
static void st_emit_shifts_nw1(AirBuilder *ab, const StPlan *P,
                               const unsigned rw[3], unsigned *sh_v) {
  DO(P->nsh, {
    unsigned w = rw[P->udr[i] + 1];
    unsigned sh = (unsigned)((P->udc[i] % 64) + 64) & 63u;
    sh_v[i] = sh ? BOR(SHR(w, I(sh)), SHL(w, I(64u - sh))) : w;
  });
}

static AplStatus try_eval_bit_stencil_dfn(AplCtx *ctx, const AplAst *ast,
                                          AplExprId body, const AplArray *om,
                                          AplArray *out, bool *handled) {
  UJ nr = om->extent[0], nc = om->extent[1], nw = nc >> 6;
  if (nr < 3 || nw == 0 || (nc & 63u) != 0) R APL_OK;

  AplExprId stmts[24];
  int nstmts = 0;
  if (!st_flatten_seq(ast, body, stmts, &nstmts) || nstmts < 1) R APL_OK;

  StPlan P;
  memset(&P, 0, sizeof P);
  for (int i = 0; i < nstmts - 1; ++i) {
    const AplNode *sn = &ast->nodes[stmts[i]];
    /* Only local assignments are compiled into the stencil plan. System
     * assignments (including quad output) have observable effects. */
    if (sn->kind != APL_N_ASSIGN || sn->flags != 0 ||
        strncmp(sn->name, "⎕", 3) == 0) R APL_OK;
    int8_t dr = 0, dc = 0;
    StVar nv = {.name = sn->name, .hash = sn->name_hash};
    if (st_eval_shift(ctx, ast, sn->a, &P, &dr, &dc, 0)) {
      nv.kind = STV_SHIFT; nv.dr = dr; nv.dc = dc;
    } else {
      int si = st_parse_sum_ref(ctx, ast, sn->a, &P);
      if (si >= 0) {
        nv.kind = STV_SUM; nv.idx = (B)si;
      } else {
        int ei = st_build_expr(ctx, ast, sn->a, &P, 0);
        if (ei < 0) R APL_OK;
        nv.kind = STV_EXPR; nv.idx = (B)ei;
      }
    }
    int ex = st_find_var(&P, sn->name, sn->name_hash);
    if (ex >= 0) P.vars[ex] = nv;
    else if (P.nvars < 16) P.vars[P.nvars++] = nv;
    else R APL_OK;
  }

  int root_expr = st_build_expr(ctx, ast, stmts[nstmts - 1], &P, 0);
  if (root_expr < 0 || P.nsh == 0) R APL_OK;

  int min_dr = 0, max_dr = 0;
  DO(P.nsh, { if (P.udr[i] < min_dr) min_dr = P.udr[i]; if (P.udr[i] > max_dr) max_dr = P.udr[i]; });
  int r_top = -min_dr, r_bot = max_dr;
  if (r_top < 0) r_top = 0;
  if (r_bot < 0) r_bot = 0;
  if ((UJ)(r_top + r_bot + 1) > nr) R APL_OK;

  /* Fast register-rotated AIR JIT path for nw == 1 and radius <= 1 (e.g. 64x64). */
  bool fast_nw1 = (nw == 1 && r_top <= 1 && r_bot <= 1);

  /* Serialize canonical structural cache key (independent of matrix extents). */
  uint8_t key[96];
  uint32_t klen = 0;
  key[klen++] = KERN_STENCIL_BIT;
  key[klen++] = (B)(fast_nw1 ? 1 : 0);
  key[klen++] = (B)P.nsums;
  key[klen++] = (B)P.nexprs;
  key[klen++] = (B)root_expr;
  DO(P.nsums, {
    const StSum *sm = &P.sums[i];
    if (klen + 1u + (uint32_t)sm->nt * 2u > sizeof key) R APL_OK;
    key[klen++] = sm->nt;
    DOK(t, sm->nt, { key[klen++] = (B)sm->dr[t]; key[klen++] = (B)sm->dc[t]; });
  });
  DO(P.nexprs, {
    if (klen + 6u > sizeof key) R APL_OK;
    const StExpr *e = &P.exprs[i];
    key[klen++] = e->op; key[klen++] = e->a; key[klen++] = e->b;
    key[klen++] = e->c;  key[klen++] = (B)e->dr; key[klen++] = (B)e->dc;
  });

  uint64_t kh = fnv64(key, klen);
  AplKernelFn fn = NULL;
  AplKernelEntry *ce = cache_lookup(ctx, key, klen, kh);
  if (ce) {
    fn = cache_hit_fn(ctx, ce, om->count);
  } else {
    AB_BEGIN(4);
    BLK(ent);
    unsigned v_dst = VI64(), v_src = VI64(), v_nr = VI64(), v_nw = VI64();
    VS(v_dst, ARG(0)); VS(v_src, ARG(1)); VS(v_nr, ARG(2)); VS(v_nw, ARG(3));
    if (fast_nw1) {
      /* Halide PartitionLoops + RotateRegisters (nw == 1, radius <= 1):
       * Prologue (r=0) -> steady-state interior (r=1..nr-2, 1 load/64 cells,
       * zero modulo, zero wrap branches) -> Epilogue (r=nr-1). */
      unsigned v_wp = VI64(), v_wc = VI64(), v_wn = VI64(), v_r = VI64(), v_lim = VI64();
      unsigned src0 = VG(v_src), dst0 = VG(v_dst), nr0 = VG(v_nr);
      unsigned lim = SUB(nr0, I(1));
      unsigned wp0 = LD64(IDX8(src0, lim));
      unsigned wc0 = LD64(src0);
      unsigned wn0 = LD64(ADD(src0, I(8)));
      unsigned rw0[3] = {wp0, wc0, wn0}, sh0[16];
      st_emit_shifts_nw1(ab, &P, rw0, sh0);
      ST64(dst0, st_emit_word_body(ab, &P, sh0, root_expr));
      VS(v_wp, wp0); VS(v_wc, wc0); VS(v_wn, wn0);
      VS(v_r, I(1)); VS(v_lim, lim);
      END_NEXT(ent);

      BLK(head); END_JNZ(head, ULT(VG(v_r), VG(v_lim)));

      BLK(epi);
      unsigned rwe[3] = {VG(v_wc), VG(v_wn), LD64(VG(v_src))}, she[16];
      st_emit_shifts_nw1(ab, &P, rwe, she);
      ST64(IDX8(VG(v_dst), VG(v_lim)), st_emit_word_body(ab, &P, she, root_expr));
      END_RET(epi, I(0));

      BLK(body);
      unsigned r = VG(v_r);
      unsigned wpb = VG(v_wc), wcb = VG(v_wn);
      unsigned wnb = LD64(IDX8(VG(v_src), ADD(r, I(1))));
      VS(v_wp, wpb); VS(v_wc, wcb); VS(v_wn, wnb);
      unsigned rwb[3] = {wpb, wcb, wnb}, shb[16];
      st_emit_shifts_nw1(ab, &P, rwb, shb);
      ST64(IDX8(VG(v_dst), r), st_emit_word_body(ab, &P, shb, root_expr));
      VS(v_r, ADD(r, I(1)));
      END_JMP(body, head);
      PATCH(head, body);
    } else {
      /* General multi-word (nw > 1 or radius 2) Halide 3-region row loop:
       * wrapped prologue/epilogue + zero-modulo interior row pointers. */
      unsigned v_r = VI64(), v_wi = VI64(), v_rtop = VI64(), v_rlim = VI64();
      unsigned v_row_b = VI64();
      VS(v_rtop, I(r_top));
      VS(v_rlim, SUB(VG(v_nr), I(r_bot)));
      VS(v_row_b, SHL(VG(v_nw), I(3)));
      VS(v_r, I(0));
      END_NEXT(ent);

      BLK(rhead); END_JNZ(rhead, ULT(VG(v_r), VG(v_nr)));
      BLK(done);  END_RET(done, I(0));

      BLK(rbody);
      VS(v_wi, I(0));
      END_NEXT(rbody);

      BLK(whead); END_JNZ(whead, ULT(VG(v_wi), VG(v_nw)));
      BLK(rnext); VS(v_r, ADD(VG(v_r), I(1))); END_JMP(rnext, rhead);

      BLK(wbody);
      unsigned r = VG(v_r), wi = VG(v_wi), nrv = VG(v_nr), nwv = VG(v_nw);
      unsigned srcb = VG(v_src), rb = VG(v_row_b);
      unsigned sh_v[16];
      DO(P.nsh, {
        int dr = P.udr[i], dc = P.udc[i];
        unsigned sr = (dr == 0) ? r : ADD(r, I(dr));
        if (dr < 0) sr = SELI(SLT(sr, I(0)), ADD(sr, nrv), sr);
        else if (dr > 0) sr = SELI(SLT(sr, nrv), sr, SUB(sr, nrv));
        unsigned srow = ADD(srcb, MUL(sr, rb));
        if (dc == 0) {
          sh_v[i] = LD64(IDX8(srow, wi));
        } else if (dc > 0) {
          unsigned bs = (unsigned)dc;
          unsigned w0 = LD64(IDX8(srow, wi));
          unsigned wi1 = ADD(wi, I(1));
          wi1 = SELI(ULT(wi1, nwv), wi1, I(0));
          unsigned w1 = LD64(IDX8(srow, wi1));
          sh_v[i] = BOR(SHR(w0, I(bs)), SHL(w1, I(64u - bs)));
        } else {
          unsigned bs = (unsigned)(-dc);
          unsigned w0 = LD64(IDX8(srow, wi));
          unsigned wm1 = SELI(INE(wi, I(0)), SUB(wi, I(1)), SUB(nwv, I(1)));
          unsigned wp = LD64(IDX8(srow, wm1));
          sh_v[i] = BOR(SHL(w0, I(bs)), SHR(wp, I(64u - bs)));
        }
      });
      unsigned res_w = st_emit_word_body(ab, &P, sh_v, root_expr);
      ST64(IDX8(ADD(VG(v_dst), MUL(r, rb)), wi), res_w);
      VS(v_wi, ADD(wi, I(1)));
      END_JMP(wbody, whead);

      PATCH(rhead, rbody); PATCH(whead, wbody);
    }

    fn = compile_and_cache_ex(ctx, ab, key, klen, kh, KERN_STENCIL_BIT, om->count);
    AB_END();
    if (!fn) R APL_OK;
  }

  UJ oext[2] = {nr, nc};
  AplStatus st = apl_alloc(ctx, APL_BIT, 2, oext, out);
  if (st != APL_OK) { *handled = true; R st; }
  const UJ *sw = PTR_BIT(om) + (om->origin >> 6);
  (void)fn(out->owner->data, (const void *const *)sw, (const int64_t *)(uintptr_t)nr, nw, 0, 0);
  out->owner->range_known = 1; out->owner->lo = 0; out->owner->hi = 1;
  ctx->stats.jit_runs++;
  ctx->stats.fused_ops += (uint64_t)P.nexprs + (uint64_t)P.nsh;
  *handled = true;
  R APL_OK;
}

AplStatus apl_try_eval_jit(AplCtx *ctx, const AplAst *ast, AplExprId id,
                           AplArray *out, bool *handled) {
  *handled = false;
  if (!id || id >= ast->len) return APL_OK;
  const AplNode *n = &ast->nodes[id];

  /* Case 0: Halide-style 2D bit-stencil dfn JIT compiler (any monadic cellular
   * automaton / morphological filter on a packed APL_BIT matrix). */
  if (ctx->dfn_depth > 0) {
    const AplDfnFrame *fr = &ctx->dfn_stack[ctx->dfn_depth - 1];
    if (!fr->has_alpha && fr->omega.elem == APL_BIT && fr->omega.rank == 2 &&
        fr->omega.contiguous && (fr->omega.origin & 63) == 0 &&
        fr->omega.extent[0] >= 3 && fr->omega.extent[1] >= 64 &&
        (fr->omega.extent[1] & 63u) == 0) {
      AplStatus st = try_eval_bit_stencil_dfn(ctx, ast, id, &fr->omega, out, handled);
      if (*handled) return st;
    }
  }

  /* All other probes may evaluate arbitrary subexpressions and replay on
   * fallback. Reject effects before any such evaluation. The stencil plan
   * above processes only validated local assignments and pure bit operations. */
  if (!apl_probe_safe(ctx, ast, id)) return APL_OK;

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

    /* Rank-cell fused 2D row reduction: `op/⍤1 M` or fused `op/⍤1 (expr)`! */
    if (fn->kind == APL_N_DERIVED2 && fn->mod == APL_OP_RANK) {
      const AplAst *last = fast; AplExprId lid = fn->a;
      resolve_fn(ctx, &last, &lid);
      const AplNode *lfn = &last->nodes[lid];
      if (lfn->kind == APL_N_DERIVED1 && lfn->mod == APL_OP_REDUCE &&
          last->nodes[lfn->a].kind == APL_N_PRIM) {
        AplArray rspec;
        if (apl_eval_ref(ctx, fast, fn->b, &rspec) == APL_OK) {
          bool is_rank1 = (rspec.rank <= 1 && rspec.count == 1 &&
                           apl_read_i64_at(&rspec, rspec.origin) == 1);
          apl_release(&rspec);
          if (is_rank1) {
            AplDag d2;
            memset(&d2, 0, sizeof d2);
            int r2 = dag_build_expr(ctx, ast, n->b, &d2);
            AplStatus st = APL_OK;
            if (r2 >= 0 && d2.rank == 2 && d2.nnodes >= 2)
              st = run_jit_rank_red2d_dag(ctx, last->nodes[lfn->a].prim, &d2, r2, out, handled);
            dag_dispose(&d2);
            if (*handled) return st;
            AplArray my;
            if (apl_eval_opt(ctx, ast, n->b, &my) == APL_OK) {
              st = run_jit_rank_red2d(ctx, last->nodes[lfn->a].prim, &my, out, handled);
              apl_release(&my);
              if (*handled) return st;
            }
          }
        }
      }
    }

    if (fn->kind == APL_N_DERIVED1 &&
        (fn->mod == APL_OP_REDUCE || fn->mod == APL_OP_REDUCE1 || fn->mod == APL_OP_SCAN) &&
        fast->nodes[fn->a].kind == APL_N_PRIM) {
      AplDag d;
      memset(&d, 0, sizeof d);
      int r = dag_build_expr(ctx, ast, n->b, &d);
      AplStatus st = APL_OK;
      if (r >= 0) {
        if (fn->mod == APL_OP_REDUCE1) {
          /* First and last axis coincide only on a vector. */
          if (d.rank == 1) st = run_jit_reduce(ctx, fast->nodes[fn->a].prim, &d, r, out, handled);
        } else if (fn->mod == APL_OP_REDUCE) {
          if (d.rank == 2 && d.nnodes >= 2)
            st = run_jit_rank_red2d_dag(ctx, fast->nodes[fn->a].prim, &d, r, out, handled);
          else
            st = run_jit_reduce(ctx, fast->nodes[fn->a].prim, &d, r, out, handled);
        } else {
          st = run_jit_scan(ctx, fast->nodes[fn->a].prim, &d, r, out, handled);
        }
      }
      dag_dispose(&d);
      if (*handled) return st;
      /* Also fuse 2D matrix row reduction `+/ M` via KERN_RANK_RED2D! */
      if (fn->mod == APL_OP_REDUCE) {
        AplArray my;
        if (apl_eval_opt(ctx, ast, n->b, &my) == APL_OK) {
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
      if (apl_eval_opt(ctx, ast, n->c, &ay) == APL_OK) {
        if (apl_eval_opt(ctx, ast, n->a, &ax) == APL_OK) {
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
          if (rspec.rank <= 1 && rspec.count == 2) {
            lr = apl_read_i64_at(&rspec, (int64_t)apl_linear_to_offset(&rspec, 0));
            rr = apl_read_i64_at(&rspec, (int64_t)apl_linear_to_offset(&rspec, 1));
          } else if (rspec.rank <= 1 && rspec.count == 3) {
            lr = apl_read_i64_at(&rspec, (int64_t)apl_linear_to_offset(&rspec, 1));
            rr = apl_read_i64_at(&rspec, (int64_t)apl_linear_to_offset(&rspec, 2));
          }
          apl_release(&rspec);
          if ((lr == 0 && rr == 1) || (lr == 1 && rr == 0)) {
            AplArray ax, ay;
            if (apl_eval_opt(ctx, ast, n->c, &ay) == APL_OK) {
              if (apl_eval_opt(ctx, ast, n->a, &ax) == APL_OK) {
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

  /* Case 2.5: General 2D boolean stencil sum (`u + d + (¯1⌽⍵) + ...`) via SWAR CSA. */
  {
    AplStatus st = try_eval_bit_stencil_sum(ctx, ast, id, out, handled);
    if (*handled) return st;
  }

  /* Case 3: General fused pointwise map DAG (covers arbitrary `A + B × C`,
   * trains like `((⊢ + 1) × (⊢ - 1)) X`, `B × (A > 0)`, etc.).
   * Skip pure-scalar roots (`(+/⍵) ÷ ≢⍵`, `(+/ dx × dy) ÷ (+/ dx × dx)`) BEFORE
   * dag_build_expr so pure-scalar subexpressions are never evaluated twice!
   * Keep standalone integer comparisons (`n = 3`, `(1↓s) ≠ ¯1↓s`) on eval.c's
   * SWAR path so they produce 1-bit packed APL_BIT instead of 1-byte APL_BOOL. */
  if (!ast_is_pure_scalar_expr(ctx, ast, id, 0)) {
    AplDag d;
    memset(&d, 0, sizeof d);
    int r = dag_build_expr(ctx, ast, id, &d);
    AplStatus st = APL_OK;
    bool simple_int_cmp = (r >= 0 && d.nnodes <= 3 &&
        d.nodes[r].kind == D_DYAD &&
        d.nodes[r].prim >= APL_P_LT && d.nodes[r].prim <= APL_P_NE &&
        IS_INT(d.nodes[d.nodes[r].a].elem) && IS_INT(d.nodes[d.nodes[r].b].elem));
    if (r >= 0 && d.nnodes >= 2 && !simple_int_cmp)
      st = run_jit_map(ctx, &d, r, out, handled);
    dag_dispose(&d);
    return st;
  }
  return APL_OK;
}

/* ---- Kernel 9: Portable AIR_SVEC Run-Starts Scanner (`(1,(1↓X)≠¯1↓X)/⍳≢X`) ----
 * Compares adjacent 64-bit chunks across the host's native vector width
 * (AVX-512F ZMM 64B = 32xI16 / AVX2 YMM 32B / SSE2 & AArch64 NEON 16B / RV64)
 * via SCMPM(NE, I64), skipping identical runs in a single branch and scanning
 * only differing 8-byte words branchlessly with zero target-specific #ifdefs. */
bool apl_jit_run_starts(AplCtx *ctx, const AplArray *x, AplArray *out,
                        uint64_t *k_out) {
  if (!ctx || !ctx->use_jit || !x || !out || !k_out || !x->contiguous || x->count < 2)
    return false;
  uint8_t se = x->elem, oe = out->elem;
  if (se < APL_I8 || se > APL_I64 || oe < APL_I8 || oe > APL_I64)
    return false;

  uint8_t key[8] = {KERN_RUN_STARTS, se, oe, 0, 0, 0, 0, 0};
  uint64_t kh = fnv64(key, 3);
  AplKernelFn fn = NULL;
  AplKernelEntry *ce = cache_lookup(ctx, key, 3, kh);
  if (ce) {
    fn = cache_hit_fn(ctx, ce, x->count);
  } else {
    unsigned esz = (unsigned)apl_elem_size(se);
    unsigned esh = (se == APL_I8) ? 0u : (se == APL_I16) ? 1u : (se == APL_I32) ? 2u : 3u;
    unsigned osh = (oe == APL_I8) ? 0u : (oe == APL_I16) ? 1u : (oe == APL_I32) ? 2u : 3u;
    unsigned per8 = 8u / esz;

    AB_BEGIN(5);
    BLK(ent);
    unsigned a_dst = ARG(0), a_src = ARG(1), a_n = ARG(3), a_io = ARG(4);
    unsigned dst_v = VI64(), src_v = VI64(), n_v = VI64(), io_v = VI64();
    unsigned i_v = VI64(), k_v = VI64(), m_v = VI64();
    unsigned v_vstep = VI64(), nvec_v = VI64();
    VS(dst_v, a_dst); VS(src_v, a_src); VS(n_v, a_n); VS(io_v, a_io);
    unsigned vl8 = SVL(AIR_I64);
    unsigned vstep = (esh < 3u) ? SHL(vl8, I((int64_t)(3u - esh))) : vl8;
    VS(v_vstep, vstep);
    ST_E(oe, a_dst, a_io);
    VS(k_v, I(1));
    VS(i_v, I(1));
    END_JNZ(ent, ULT(vstep, a_n));

    BLK(skip_vec); ab_seal(ab, b_skip_vec, AIR_JMP, 0, 0);

    BLK(vprep);
    VS(nvec_v, SUB(ADD(VG(n_v), I(1)), VG(v_vstep)));
    END_NEXT(vprep);

    /* Hot vector compare: 1x SCMPM(NE, I64) checks a full vector width (up to 64B). */
    BLK(vb);
    unsigned iv = VG(i_v);
    unsigned bo = esh ? SHL(iv, I(esh)) : iv;
    unsigned sptr = VG(src_v);
    unsigned vprev = SLD(AIR_I64, ADD(sptr, SUB(bo, I(esz))));
    unsigned vcur  = SLD(AIR_I64, ADD(sptr, bo));
    unsigned m = SCMPM(AIR_CC_NE, AIR_I64, vprev, vcur);
    VS(m_v, m);
    END_JNZ(vb, INE(m, I(0)));

    /* All-equal fast path: advance by full vector step directly back to vb. */
    BLK(vzero);
    unsigned iz = ADD(VG(i_v), VG(v_vstep));
    VS(i_v, iz);
    END_JNZ(vzero, ULT(iz, VG(nvec_v)));
    BLK(vzero_end); ab_seal(ab, b_vzero_end, AIR_JMP, 0, 0);

    /* Transition hit: jump straight to each set bit of the 8-bit lane mask via
     * portable branchless CTZ (lsb = m & -m) and clear with m &= m - 1, so a
     * single transition per 64B cache line executes exactly 1 iteration. */
    BLK(vh_word);
    unsigned mv = VG(m_v);
    unsigned lsb = BAND(mv, SUB(I(0), mv));
    unsigned tz = BOR(BOR(SHL(INE(BAND(lsb, I(0xF0)), I(0)), I(2)),
                          SHL(INE(BAND(lsb, I(0xCC)), I(0)), I(1))),
                      INE(BAND(lsb, I(0xAA)), I(0)));
    unsigned w_base = ADD(VG(i_v), (esh < 3u) ? SHL(tz, I((int64_t)(3u - esh))) : tz);
    unsigned w_dst = VG(dst_v), w_src = VG(src_v), w_io = VG(io_v);
    if (per8 == 1u) {
      /* For 64-bit elements, a set bit proves src[w_base] != src[w_base - 1]. */
      unsigned kv = VG(k_v);
      ST_E(oe, ADD(w_dst, osh ? SHL(kv, I(osh)) : kv), ADD(w_io, w_base));
      VS(k_v, ADD(kv, I(1)));
    } else {
      for (unsigned j = 0; j < per8; ++j) {
        unsigned idx_j = j ? ADD(w_base, I(j)) : w_base;
        unsigned off_j = esh ? SHL(idx_j, I(esh)) : idx_j;
        unsigned a_j = LD_E(se, ADD(w_src, SUB(off_j, I(esz))));
        unsigned b_j = LD_E(se, ADD(w_src, off_j));
        unsigned ne_j = INE(a_j, b_j);
        unsigned kv = VG(k_v);
        ST_E(oe, ADD(w_dst, osh ? SHL(kv, I(osh)) : kv), ADD(w_io, idx_j));
        VS(k_v, ADD(kv, ne_j));
      }
    }
    unsigned m_next = BAND(mv, SUB(mv, I(1)));
    VS(m_v, m_next);
    END_JNZ(vh_word, INE(m_next, I(0)));

    BLK(vh_done);
    unsigned inext = ADD(VG(i_v), VG(v_vstep));
    VS(i_v, inext);
    END_JNZ(vh_done, ULT(inext, VG(nvec_v)));
    BLK(vh_end); ab_seal(ab, b_vh_end, AIR_JMP, 0, 0);

    /* Branchless scalar tail for remaining < vstep elements. */
    BLK(thead); END_JNZ(thead, ULT(VG(i_v), VG(n_v)));
    BLK(exit);  END_RET(exit, VG(k_v));

    BLK(tbody);
    unsigned it = VG(i_v);
    unsigned toff = esh ? SHL(it, I(esh)) : it;
    unsigned ts = VG(src_v);
    unsigned ta = LD_E(se, ADD(ts, SUB(toff, I(esz))));
    unsigned tb = LD_E(se, ADD(ts, toff));
    unsigned tne = INE(ta, tb);
    unsigned tk = VG(k_v);
    ST_E(oe, ADD(VG(dst_v), osh ? SHL(tk, I(osh)) : tk), ADD(VG(io_v), it));
    VS(k_v, ADD(tk, tne));
    VS(i_v, ADD(it, I(1)));
    END_JMP(tbody, thead);

    PATCH(ent, vprep);
    PATCH(skip_vec, thead);
    PATCH(vb, vh_word);
    PATCH(vzero, vb);
    PATCH(vzero_end, thead);
    PATCH(vh_word, vh_word);
    PATCH(vh_done, vb);
    PATCH(vh_end, thead);
    PATCH(thead, tbody);

    fn = compile_and_cache_ex(ctx, ab, key, 3, kh, KERN_RUN_STARTS, x->count);
    AB_END();
    if (!fn) return false;
  }

  const void *src_ptr = x->owner->data + x->origin;
  int64_t k = fn(out->owner->data, (const void *const *)src_ptr, NULL,
                 x->count, (uint64_t)(int64_t)ctx->io, 0);
  *k_out = (uint64_t)k;
  ctx->stats.jit_runs++;
  ctx->stats.simd_runs++;
  return true;
}
