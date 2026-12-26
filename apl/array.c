/* Dense rectangular array runtime, workspace bindings, and Dyalog structural
 * array views/operations for AIRPL.
 *
 * Views (transpose, reverse, contiguous reshape, scalar broadcast) share the
 * underlying refcounted AplBuf via signed byte strides rather than copying.
 * Integer buffers track exact [lo, hi] bounds when constructed from known
 * sources (iota, literals, bool) so the AIR JIT can prove overflow-free I64
 * loops without per-element checks. */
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
#include "foreign.h"
#include "air/sort.h"
#include <math.h>
#include <float.h>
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

/* Hoist AIR_CROSS_SSA / AIR_CROSS_SSA_SIMD once per process so context init
 * and hot JIT compilation never repeat getenv() lookups.
 * Return bitmask: bit 0 = cross_ssa, bit 1 = cross_ssa_simd, bit 2 = explicit.
 * Default is opt-out (enabled on x86-64 SysV: 1.6x faster JIT compile and
 * faster SIMD reductions; disable with AIR_CROSS_SSA=0 or --no-cross-ssa). */
static unsigned apl_env_cross_ssa_mask(void) {
  static int cached = -1;
  int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
  if (v < 0) {
    unsigned m = 3u; /* default ON (x64 SysV opt-out; AArch64 requires explicit) */
    const char *e1 = getenv("AIR_CROSS_SSA");
    const char *e2 = getenv("AIR_CROSS_SSA_SIMD");
    if (e1) {
      if (!strcmp(e1, "0")) m = 4u;
      else if (!strcmp(e1, "1")) m = 5u | ((e2 && !strcmp(e2, "0")) ? 0u : 2u);
    }
    if (e2) {
      if (!strcmp(e2, "0")) m &= ~2u;
      else if (!strcmp(e2, "1")) m |= 7u;
    }
    v = (int)m;
    __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
  }
  return (unsigned)v;
}

void apl_ctx_init(AplCtx *ctx) {
  memset(ctx, 0, sizeof *ctx);
  ctx->io = 1;           /* Dyalog APL default index origin (⎕IO←1) */
  ctx->ct = 1e-14;       /* Dyalog default comparison tolerance (⎕CT) */
  ctx->bigf_prec = 256u; /* 256-bit BigFloat precision (~77 decimal digits) */
  ctx->fast_math = false;
  ctx->strict_fp_fold = false;
  ctx->dyalog_vector_fold = true;
  ctx->auto_bignum = true;
  ctx->dyalog_promote = true;
  ctx->use_jit = true;
  ctx->use_tiered_jit = true;
  {
    unsigned xm = apl_env_cross_ssa_mask();
    ctx->use_cross_ssa = (xm & 1u) != 0;
    ctx->use_cross_ssa_simd = (xm & 2u) != 0;
    ctx->cross_ssa_explicit = (xm & 4u) != 0;
  }
  ctx->use_idioms = true;
  ctx->force_jit = false;
  ctx->jit_min_elems = 2; /* drop interpreted tier for dense arrays: compile straight to AIR T1-T3 */
}

void apl_pool_drain(AplCtx *ctx) {
  if (!ctx) return;
  DO(APL_POOL_BUCKETS,
    DOK(j, ctx->pool.count[i], free(ctx->pool.slots[i][j]));
    ctx->pool.count[i] = 0);
}

void apl_ctx_dispose(AplCtx *ctx) {
  if (!ctx) return;
  apl_foreign_dispose(ctx);
  apl_jit_cache_dispose(ctx);
  DO(ctx->var_cap, {
    if (!ctx->vars[i].name) continue;
    free((void *)ctx->vars[i].name);
    if (ctx->vars[i].is_func) apl_ast_dispose(&ctx->vars[i].fn_ast);
    else apl_release(&ctx->vars[i].val);
  });
  free(ctx->vars);
  free(ctx->dfn_stack);
  apl_pool_drain(ctx);
  memset(ctx, 0, sizeof *ctx);
}

size_t apl_elem_size(uint8_t elem) {
  switch (elem) {
#define X_SZ(EN, CTY, SZ, NM) case EN: return (SZ);
    APL_ELEM_X(X_SZ)
#undef X_SZ
  default: return 8;
  }
}

const char *apl_elem_name(uint8_t elem) {
  switch (elem) {
#define X_NM(EN, CTY, SZ, NM) case EN: return (NM);
    APL_ELEM_X(X_NM)
#undef X_NM
  default: return "?";
  }
}

/* Map byte request to power-of-2 pool bucket [0..APL_POOL_BUCKETS-1],
 * or 0xFF if larger than 2^(MIN_SHIFT + BUCKETS - 1) (32 MB). */
static uint8_t apl_pool_bucket(size_t bytes, size_t *cap_out) {
  size_t min_b = (size_t)1u << APL_POOL_MIN_SHIFT;
  if (bytes <= min_b) { *cap_out = min_b; return 0; }
  size_t cap = min_b;
  DO(APL_POOL_BUCKETS, {
    if (bytes <= cap) { *cap_out = cap; return (uint8_t)i; }
    cap <<= 1;
  });
  *cap_out = bytes;
  return 0xFFu;
}

void apl_pool_prewarm(AplCtx *ctx, size_t bytes, uint8_t slots) {
  if (!ctx || bytes == 0 || slots == 0) return;
  size_t cap = 0;
  uint8_t b = apl_pool_bucket(bytes, &cap);
  if (b >= APL_POOL_BUCKETS) return;
  if (slots > APL_POOL_SLOTS) slots = APL_POOL_SLOTS;
  while (ctx->pool.count[b] < slots) {
    AplBuf *buf = (AplBuf *)malloc(sizeof(AplBuf) + cap);
    if (!buf) break;
    buf->cap_bytes = cap;
    buf->pool_bucket = b;
    buf->pool_ctx = ctx;
    ctx->pool.slots[b][ctx->pool.count[b]++] = buf;
  }
}

size_t apl_buf_bytes(B elem, UJ count) {
  if (elem == APL_BIT) R count ? (size_t)(apl_bit_words(count) << 3) : 0u;
  R (size_t)count * apl_elem_size(elem);
}

void apl_write_i64_at(AplArray *dst, UJ di, J v) {
  SW(dst->elem) {
    CS(APL_BIT,  apl_set_bit(dst->owner->data, di, (B)(v != 0)));
    CS(APL_BOOL, PTR_BOOL(dst)[di] = (B)v);
    CS(APL_I8,   PTR_I8(dst)[di]   = (I8)v);
    CS(APL_I16,  PTR_I16(dst)[di]  = (H)v);
    CS(APL_I32,  PTR_I32(dst)[di]  = (W)v);
    CS(APL_I64,  PTR_I64(dst)[di]  = v);
    default: break;
  }
}

ZI void apl_copy_elem(B elem, void *dst, const void *src) {
  size_t esz = apl_elem_size(elem);
  memcpy(dst, src, esz);
  if (elem == APL_BIG) {
    AplBig *b = NULL; memcpy(&b, dst, sizeof b);
    apl_big_retain(b);
  } else if (elem == APL_BIGF) {
    AplBigFloat *bf = NULL; memcpy(&bf, dst, sizeof bf);
    apl_bigf_retain(bf);
  } else if (elem == APL_BOX) {
    apl_retain((AplArray *)dst);
  }
}

/* Writers to an already published F64 owner must invalidate both cached
 * facts before changing any element. Fresh/reused slabs reset all flags. */
static void invalidate_f64_facts(AplBuf *b) {
  b->flags &= (uint8_t)~(APL_FL_F64_BOUND | APL_FL_GRID | APL_FL_GRID_NEG | APL_FL_GRID_ZERO);
  b->f64_bound = 0;
}

void apl_copy_at(AplArray *dst, UJ di, const AplArray *src, J soff) {
  if (dst->elem == APL_BIT) {
    apl_set_bit(dst->owner->data, di, AT_BIT(src, soff));
    R;
  }
  if (dst->elem == APL_F64) invalidate_f64_facts(dst->owner);
  size_t esz = apl_elem_size(dst->elem);
  apl_copy_elem(dst->elem, dst->owner->data + di * esz, src->owner->data + soff);
}

/* Bounds belong to the initialized owner, not to an arbitrary view or a
 * cached JIT kernel. Positive facts remain valid under any view; a failed
 * scan (including NaN/Inf) is never cached, so a finite subview can succeed.
 * AIRPL buffers have single-threaded, non-atomic ownership. */
static bool f64_full_owner(const AplArray *a) {
  return a->owner && a->elem == APL_F64 && a->owner->elem == APL_F64 &&
         a->contiguous && a->origin == 0 && a->count == a->owner->nelems;
}

void apl_f64_set_bound(const AplArray *a, int exp) {
  if (f64_full_owner(a) && !a->owner->range_known && exp >= 0 && exp <= 1024) {
    a->owner->f64_bound = exp + 1;
    a->owner->flags |= APL_FL_F64_BOUND;
  }
}

bool apl_f64_magnitude_exp(const AplArray *a, bool scan, int *out) {
  if (!a->count) { *out = 0; return true; }
  if (!a->owner || a->elem != APL_F64) return false;
  if (a->owner->elem == APL_F64 && !a->owner->range_known &&
      (a->owner->flags & APL_FL_F64_BOUND) &&
      a->owner->f64_bound > 0 && a->owner->f64_bound <= 1025) {
    *out = (int)a->owner->f64_bound - 1;
    return true;
  }
  if (!scan && a->count != 1) return false;
  int e = 0;
#if FLT_RADIX == 2 && DBL_MANT_DIG == 53 && DBL_MAX_EXP == 1024
  /* The unsigned biased exponent (sign and fraction discarded) is
   * monotone in magnitude. Max=2047 detects every NaN/Inf without a
   * data-dependent branch in the unit-stride loop. Exponent 1023 gives
   * a slightly loose but safe bound of 2 even for exactly 1. */
  if (sizeof(double) == sizeof(uint64_t) && a->contiguous) {
    const uint8_t *p = a->owner->data + a->origin;
    uint32_t max_exp = 0;
    for (uint64_t i = 0; i < a->count; ++i) {
      uint64_t bits;
      memcpy(&bits, p + i * sizeof(double), sizeof bits);
      uint32_t b = (uint32_t)((bits >> 52) & 2047u);
      if (b > max_exp) max_exp = b;
    }
    if (max_exp == 2047) return false;
    e = max_exp > 1022 ? (int)max_exp - 1022 : 0;
  } else
#endif
  {
    double max_abs = 0;
    for (uint64_t i = 0; i < a->count; ++i) {
      double v = fabs(apl_read_f64_at(a, (int64_t)apl_linear_to_offset(a, i)));
      if (!(v <= DBL_MAX)) return false;
      if (v > max_abs) max_abs = v;
    }
    if (max_abs > 1.0) (void)frexp(max_abs, &e);
  }
  apl_f64_set_bound(a, e);
  *out = e;
  return true;
}

Z void apl_fill_proto(B elem, void *dst, UJ count) {
  if (count == 0) R;
  if (elem == APL_BIT) {
    memset(dst, 0, (size_t)(apl_bit_words(count) << 3));
  } else if (elem == APL_CHAR) {
    C *p = (C *)dst;
    DO(count, p[i] = ' '); /* Dyalog character prototype is space U+0020 */
  } else if (elem == APL_BIG) {
    AplBig **p = (AplBig **)dst;
    AplBig *z = apl_big_from_i64(0);
    DO(count, p[i] = apl_big_retain(z));
    apl_big_release(z);
  } else if (elem == APL_BIGF) {
    AplBigFloat **p = (AplBigFloat **)dst;
    AplBigFloat *z = apl_bigf_from_f64(0.0, 256u);
    DO(count, p[i] = apl_bigf_retain(z));
    apl_bigf_release(z);
  } else if (elem == APL_BOX) {
    AplArray *p = (AplArray *)dst;
    DO(count, p[i] = apl_empty_array());
  } else {
    memset(dst, 0, (size_t)count * apl_elem_size(elem));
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
  if (!a || !a->owner) return;
  if (--a->owner->refs == 0) {
    AplBuf *buf = a->owner;
    if (buf->elem == APL_BIG) {
      AplBig **p = (AplBig **)buf->data;
      DO(buf->nelems, apl_big_release(p[i]));
    } else if (buf->elem == APL_BIGF) {
      AplBigFloat **p = (AplBigFloat **)buf->data;
      DO(buf->nelems, apl_bigf_release(p[i]));
    } else if (buf->elem == APL_BOX) {
      AplArray *p = (AplArray *)buf->data;
      DO(buf->nelems, apl_release(&p[i]));
    }
    AplCtx *pc = buf->pool_ctx;
    uint8_t b = buf->pool_bucket;
    if (pc && b < APL_POOL_BUCKETS && pc->pool.count[b] < APL_POOL_SLOTS) {
      pc->pool.slots[b][pc->pool.count[b]++] = buf;
    } else {
      free(buf);
    }
  }
  a->owner = NULL;
}

static void apl_init_array_desc(AplArray *out, AplBuf *buf, uint8_t elem,
                                uint8_t rank, const uint64_t *extent,
                                uint64_t count) {
  size_t esz = apl_elem_size(elem);
  memset(out, 0, sizeof *out);
  out->owner = buf;
  out->origin = 0;
  out->count = count;
  out->rank = rank;
  out->elem = elem;
  out->contiguous = 1;
  int64_t s = (int64_t)esz;
  DO_REV(rank, {
    out->extent[i] = extent[i];
    out->stride[i] = s;
    if (extent[i] > 0 && s <= INT64_MAX / (int64_t)extent[i])
      s *= (int64_t)extent[i];
  });
}

/* Guard against multi-GB/TB allocations crashing under sanitizers or triggering
 * the OS OOM killer: allocations <= 4 MiB take the zero-overhead fast path,
 * while larger allocations verify against 75% of free physical RAM (capped at
 * 2 GiB) and report exact MB needed vs available on WS FULL. */
#define APL_ARRAY_FAST_BYTES ((size_t)4u * 1024u * 1024u)
#define APL_ARRAY_MAX_BYTES  ((size_t)2u * 1024u * 1024u * 1024u)

static size_t apl_array_mem_limit_bytes(void) {
  size_t hard = APL_ARRAY_MAX_BYTES;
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
    size_t budget = (avail / 4u) * 3u;
    if (budget < hard) return budget;
  }
  return hard;
}

AplStatus apl_alloc(AplCtx *ctx, uint8_t elem, uint8_t rank,
                    const uint64_t *extent, AplArray *out) {
  CHECK(rank <= APL_MAX_RANK, APL_ERR_LIMIT, "RANK LIMIT: rank %u exceeds %u",
        rank, APL_MAX_RANK);
  uint64_t count = 1;
  DO(rank, {
    if (extent[i] == 0) { count = 0; break; }
    CHECK(count <= UINT64_MAX / extent[i], APL_ERR_LIMIT, "WS FULL: array count overflow");
    count *= extent[i];
  });
  size_t esz = apl_elem_size(elem);
  CHECK(count <= (SIZE_MAX - sizeof(AplBuf)) / esz, APL_ERR_LIMIT, "WS FULL: allocation too large");
  size_t bytes = apl_buf_bytes(elem, count);
  if (bytes > APL_ARRAY_FAST_BYTES) {
    size_t lim = apl_array_mem_limit_bytes();
    if (bytes > lim) {
      double need_mb = (double)bytes / (1024.0 * 1024.0);
      double lim_mb  = (double)lim   / (1024.0 * 1024.0);
      double miss_mb = (double)(bytes - lim) / (1024.0 * 1024.0);
      return apl_set_err(ctx, APL_ERR_LIMIT,
                         "WS FULL: array requires %.1f MB (limit %.1f MB, short by %.1f MB)",
                         need_mb, lim_mb, miss_mb);
    }
  }
  AplBuf *buf = NULL;
  if (bytes > 0) {
    size_t cap = bytes;
    uint8_t b = ctx ? apl_pool_bucket(bytes, &cap) : 0xFFu;
    bool managed = (elem == APL_BIG || elem == APL_BIGF || elem == APL_BOX);
    if (ctx && b < APL_POOL_BUCKETS && ctx->pool.count[b] > 0) {
      /* O(1) pool hit: recycle an already-allocated size-class slab! */
      buf = ctx->pool.slots[b][--ctx->pool.count[b]];
      if (managed) memset(buf->data, 0, bytes);
      ctx->stats.pool_hits++;
    } else {
      buf = managed ? (AplBuf *)calloc(1, sizeof(AplBuf) + cap)
                    : (AplBuf *)malloc(sizeof(AplBuf) + cap);
      CHECK_OOM(buf);
      buf->cap_bytes = cap;
      buf->pool_bucket = b;
      buf->pool_ctx = (b < APL_POOL_BUCKETS) ? ctx : NULL;
    }
    if (elem == APL_BIT) memset(buf->data + bytes - 8, 0, 8); /* keep tail padding zero */
    buf->refs = 1;
    buf->elem = elem;
    buf->range_known = 0;
    buf->flags = 0;
    buf->nelems = count;
    buf->lo = 0;
    buf->hi = 0;
  }
  apl_init_array_desc(out, buf, elem, rank, extent, count);
  return APL_OK;
}

/* Refcount-1 in-place buffer reuse (ngn/k `rc==1` / J `ACIPISOK` style):
 * when `reuse_cand` is exclusively owned, unmanaged, and large enough for the
 * target output, steal its backing slab directly with zero allocation! */
AplStatus apl_alloc_reuse(AplCtx *ctx, uint8_t elem, uint8_t rank,
                          const uint64_t *extent, AplArray *reuse_cand,
                          AplArray *out) {
  if (reuse_cand && IS_OWNED(reuse_cand) &&
      reuse_cand->elem < APL_BIG && elem < APL_BIG) {
    uint64_t count = 1;
    bool ok = (rank <= APL_MAX_RANK);
    if (ok) DO(rank, {
      if (extent[i] == 0) { count = 0; break; }
      if (count > UINT64_MAX / extent[i]) { ok = false; break; }
      count *= extent[i];
    });
    size_t bytes = ok ? apl_buf_bytes(elem, count) : 0;
    if (ok && bytes > 0 && reuse_cand->owner->cap_bytes >= bytes) {
      AplBuf *buf = reuse_cand->owner;
      B prev_elem = reuse_cand->elem;
      reuse_cand->owner = NULL; /* transfer exclusive ownership */
      /* Never clobber live input words when reusing an APL_BIT buffer in place;
       * only clear tail padding if repurposing a non-bit slab. */
      if (elem == APL_BIT && prev_elem != APL_BIT) memset(buf->data + bytes - 8, 0, 8);
      buf->elem = elem;
      buf->range_known = 0;
      buf->f64_bound = 0;
      buf->flags = 0;
      buf->nelems = count;
      apl_init_array_desc(out, buf, elem, rank, extent, count);
      if (ctx) ctx->stats.inplace_reuses++;
      return APL_OK;
    }
  }
  return apl_alloc(ctx, elem, rank, extent, out);
}

/* Auto-unboxing & type squeezing (CBQN / Dyalog style):
 *  1) APL_BOX where every child is a simple scalar with compatible types ->
 *     unbox into a flat contiguous dense array so downstream ops hit AIR JIT.
 *  2) APL_BIG where every value fits in int64_t -> narrow to APL_I64 (or
 *     APL_BOOL if all values are 0/1). */
AplStatus apl_squeeze(AplCtx *ctx, AplArray *a) {
  if (!a || a->count == 0 || HAS_FL(a, APL_FL_SQUEEZED)) return APL_OK;
  if (a->elem == APL_BIG) {
    /* CBQN squeeze.c branchless OR-mask: single pass detects both I64-fit and BOOL-fit! */
    bool all_i64 = true;
    uint64_t or_mask = 0;
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    DO(a->count, {
      AplBig *b = AT_BIG(a, APL_OFF(a, i));
      int64_t v = 0;
      if (RARE(!apl_big_to_i64(b, &v))) { all_i64 = false; break; }
      or_mask |= ((uint64_t)v & ~UINT64_C(1)) ^ (uint64_t)(v >> 63);
      if (v < lo) lo = v;
      if (v > hi) hi = v;
    });
    if (!all_i64) { SET_FL(a, APL_FL_SQUEEZED); return APL_OK; }
    uint8_t tgt = (or_mask == 0) ? APL_BOOL : APL_I64;
    AplArray narrowed;
    TRY(apl_alloc(ctx, tgt, a->rank, a->extent, &narrowed));
    if (tgt == APL_BOOL) {
      uint8_t *dst = PTR_BOOL(&narrowed);
      DO(a->count, { int64_t v = 0; apl_big_to_i64(AT_BIG(a, APL_OFF(a, i)), &v); dst[i] = (uint8_t)v; });
    } else {
      int64_t *dst = PTR_I64(&narrowed);
      DO(a->count, { int64_t v = 0; apl_big_to_i64(AT_BIG(a, APL_OFF(a, i)), &v); dst[i] = v; });
    }
    narrowed.owner->range_known = 1;
    narrowed.owner->lo = lo;
    narrowed.owner->hi = hi;
    SET_FL(&narrowed, APL_FL_SQUEEZED);
    apl_release(a);
    *a = narrowed;
    if (ctx) ctx->stats.squeezes++;
    return APL_OK;
  }
  if (a->elem == APL_BOX) {
    bool all_char = true, all_num = true;
    uint8_t join = APL_BOOL;
    DO(a->count, {
      const AplArray *c = &AT_BOX(a, APL_OFF(a, i));
      if (c->rank != 0 || c->elem == APL_BOX) return APL_OK;
      if (c->elem == APL_CHAR) { all_num = false; }
      else {
        all_char = false;
        if (c->elem == APL_C128) join = APL_C128;
        else if (join != APL_C128) {
          if (c->elem == APL_BIGF) join = APL_BIGF;
          else if (join != APL_BIGF) {
            if (c->elem == APL_F64) join = (join == APL_BIG) ? APL_BIGF : APL_F64;
            else if (c->elem == APL_BIG) join = (join == APL_F64) ? APL_BIGF : APL_BIG;
            else if (IS_INT(c->elem) && c->elem > join) join = c->elem;
          }
        }
      }
    });
    if (!all_char && !all_num) return APL_OK;
    uint8_t tgt = all_char ? APL_CHAR : join;
    AplArray flat;
    TRY(apl_alloc(ctx, tgt, a->rank, a->extent, &flat));
    if (tgt == APL_CHAR) {
      uint32_t *dst = PTR_CHAR(&flat);
      DO(a->count, const AplArray *c = &AT_BOX(a, APL_OFF(a, i)); dst[i] = AT_CHAR(c, c->origin));
    } else if (IS_INT(tgt)) {
      DO(a->count, const AplArray *c = &AT_BOX(a, APL_OFF(a, i)); apl_write_i64_at(&flat, i, apl_read_i64_at(c, c->origin)));
    } else if (tgt == APL_F64) {
      double *dst = PTR_F64(&flat);
      DO(a->count, const AplArray *c = &AT_BOX(a, APL_OFF(a, i)); dst[i] = apl_read_f64_at(c, c->origin));
    } else if (tgt == APL_C128) {
      AplC128 *dst = PTR_C128(&flat);
      DO(a->count, const AplArray *c = &AT_BOX(a, APL_OFF(a, i)); dst[i] = apl_read_c128_at(c, c->origin));
    } else if (tgt == APL_BIG) {
      AplBig **dst = PTR_BIG(&flat);
      DO(a->count, {
        const AplArray *c = &AT_BOX(a, APL_OFF(a, i));
        dst[i] = apl_read_big_at(c, c->origin);
        if (!dst[i]) { apl_release(&flat); return apl_set_err(ctx, APL_ERR_OOM, "WS FULL"); }
      });
    } else if (tgt == APL_BIGF) {
      AplBigFloat **dst = PTR_BIGF(&flat);
      uint32_t prec = ctx ? ctx->bigf_prec : 256u;
      DO(a->count, {
        const AplArray *c = &AT_BOX(a, APL_OFF(a, i));
        dst[i] = apl_read_bigf_at(c, c->origin, prec);
        if (!dst[i]) { apl_release(&flat); return apl_set_err(ctx, APL_ERR_OOM, "WS FULL"); }
      });
    }
    apl_update_i64_range(&flat);
    apl_release(a);
    *a = flat;
    if (ctx) ctx->stats.squeezes++;
  }
  return APL_OK;
}

#define DEF_SCALAR_VAL(fn, ELEM, CTY) \
  AplStatus fn(AplCtx *ctx, CTY v, AplArray *out) { \
    TRY(apl_alloc(ctx, (ELEM), 0, NULL, out)); \
    memcpy(out->owner->data, &v, sizeof v); \
    return APL_OK; \
  }

DEF_SCALAR_VAL(apl_scalar_f64,  APL_F64,  double)
DEF_SCALAR_VAL(apl_scalar_c128, APL_C128, AplC128)
DEF_SCALAR_VAL(apl_scalar_char, APL_CHAR, uint32_t)

AplStatus apl_scalar_bool(AplCtx *ctx, B v, AplArray *out) {
  TRY(apl_alloc(ctx, APL_BOOL, 0, NULL, out));
  B b = v ? 1u : 0u; out->owner->data[0] = b; RANGE_SET(out, b, b);
  R APL_OK;
}
AplStatus apl_scalar_i64(AplCtx *ctx, J v, AplArray *out) {
  TRY(apl_alloc(ctx, APL_I64, 0, NULL, out));
  memcpy(out->owner->data, &v, 8); RANGE_SET(out, v, v);
  R APL_OK;
}
AplStatus apl_scalar_big(AplCtx *ctx, AplBig *b, AplArray *out) {
  TRY(apl_alloc(ctx, APL_BIG, 0, NULL, out));
  AplBig *r = apl_big_retain(b); memcpy(out->owner->data, &r, sizeof r);
  R APL_OK;
}
AplStatus apl_scalar_bigf(AplCtx *ctx, AplBigFloat *bf, AplArray *out) {
  TRY(apl_alloc(ctx, APL_BIGF, 0, NULL, out));
  AplBigFloat *r = apl_bigf_retain(bf); memcpy(out->owner->data, &r, sizeof r);
  R APL_OK;
}

UJ apl_linear_to_offset(const AplArray *a, UJ idx) {
  P(a->contiguous, (UJ)(a->origin + (J)(idx * apl_elem_size(a->elem))));
  J off = a->origin; UJ rem = idx;
  DOK_REV(d, a->rank, { UJ ext = a->extent[d]; off += (J)(rem % ext) * a->stride[d]; rem /= ext; });
  R (UJ)off;
}

double apl_read_f64_at(const AplArray *a, int64_t off) {
  if (a->elem == APL_BIT) return (double)AT_BIT(a, off);
  const uint8_t *p = a->owner->data + off;
  SW(a->elem) {
    CS(APL_F64,  E v; memcpy(&v, p, 8); R v);
    CS(APL_I64,  J v; memcpy(&v, p, 8); R (E)v);
    CS(APL_I32,  W v; memcpy(&v, p, 4); R (E)v);
    CS(APL_I16,  H v; memcpy(&v, p, 2); R (E)v);
    CS(APL_I8,   I8 v; memcpy(&v, p, 1); R (E)v);
    CS(APL_BOOL, R (E)p[0]);
    CS(APL_BIG,  AplBig *b; memcpy(&b, p, sizeof b); R apl_big_to_f64(b));
    CS(APL_BIGF, AplBigFloat *bf; memcpy(&bf, p, sizeof bf); R apl_bigf_to_f64(bf));
    CS(APL_C128, AplC128 c; memcpy(&c, p, sizeof c); R c.re);
    CS(APL_CHAR, C c; memcpy(&c, p, 4); R (E)c);
    default: R 0.0;
  }
}

int64_t apl_read_i64_at(const AplArray *a, int64_t off) {
  if (a->elem == APL_BIT) R (J)AT_BIT(a, off);
  const uint8_t *p = a->owner->data + off;
  SW(a->elem) {
    CS(APL_I64,  J v; memcpy(&v, p, 8); R v);
    CS(APL_I32,  W v; memcpy(&v, p, 4); R (J)v);
    CS(APL_I16,  H v; memcpy(&v, p, 2); R (J)v);
    CS(APL_I8,   I8 v; memcpy(&v, p, 1); R (J)v);
    CS(APL_BOOL, R (J)p[0]);
    CS(APL_CHAR, C c; memcpy(&c, p, 4); R (J)c);
    CS(APL_BIG,  AplBig *b; memcpy(&b, p, sizeof b);
                 J v = 0; R apl_big_to_i64(b, &v) ? v : (J)apl_big_to_f64(b));
    CS(APL_BIGF, R (J)apl_read_f64_at(a, off));
    default: { E v; memcpy(&v, p, 8); R (J)v; }
  }
}

AplC128 apl_read_c128_at(const AplArray *a, int64_t byte_off) {
  const uint8_t *p = a->owner->data + byte_off;
  if (a->elem == APL_C128) { AplC128 c; memcpy(&c, p, sizeof c); return c; }
  return c128_make(apl_read_f64_at(a, byte_off), 0.0);
}

AplBig *apl_read_big_at(const AplArray *a, int64_t byte_off) {
  const uint8_t *p = a->owner->data + byte_off;
  if (a->elem == APL_BIG) { AplBig *b; memcpy(&b, p, sizeof b); return apl_big_retain(b); }
  return apl_big_from_i64(apl_read_i64_at(a, byte_off));
}

AplBigFloat *apl_read_bigf_at(const AplArray *a, int64_t byte_off, uint32_t prec) {
  const uint8_t *p = a->owner->data + byte_off;
  if (a->elem == APL_BIGF) {
    AplBigFloat *bf; memcpy(&bf, p, sizeof bf);
    return apl_bigf_retain(bf);
  }
  if (a->elem == APL_BIG) {
    AplBig *b; memcpy(&b, p, sizeof b);
    return apl_bigf_from_big(b, prec);
  }
  return apl_bigf_from_f64(apl_read_f64_at(a, byte_off), prec);
}

V apl_update_i64_range(AplArray *a) {
  if (!a || !a->owner || !a->contiguous || !a->count) R;
  if (IS_BOOL(a->elem)) { RANGE_BOOL(a); R; }
  if (!IS_INT(a->elem)) R;
  J lo = INT64_MAX, hi = INT64_MIN;
  const B *base = a->owner->data + a->origin;
  #define APL_MM(T) const T *p = (const T *)base; lo = hi = p[0]; \
    DO_RANGE(i, 1, a->count, { if (p[i] < lo) lo = p[i]; if (p[i] > hi) hi = p[i]; })
  DISPATCH_NARROW(a->elem, APL_MM);
  #undef APL_MM
  RANGE_SET(a, lo, hi);
}

AplStatus apl_clone_contiguous(AplCtx *ctx, const AplArray *in, AplArray *out) {
  TRY(apl_alloc(ctx, in->elem, in->rank, in->extent, out));
  P(!in->count, APL_OK);
  if (in->elem == APL_BIT) {
    if (in->contiguous && (in->origin & 7) == 0) {
      memcpy(out->owner->data, in->owner->data + (in->origin >> 3), (size_t)((in->count + 7u) >> 3));
      if (in->count & 63u) PTR_BIT(out)[in->count >> 6] &= BIT_TAIL(in->count);
    } else {
      memset(out->owner->data, 0, apl_buf_bytes(APL_BIT, in->count));
      DO(in->count, if (AT_BIT(in, APL_OFF(in, i))) apl_set_bit(out->owner->data, i, 1));
    }
  } else if (in->contiguous && in->elem != APL_BIG && in->elem != APL_BIGF && in->elem != APL_BOX) {
    memcpy(out->owner->data, in->owner->data + in->origin, (size_t)in->count * apl_elem_size(in->elem));
  } else {
    DO(in->count, apl_copy_at(out, i, in, APL_OFF(in, i)));
  }
  if (in->owner && in->owner->range_known) RANGE_SET(out, in->owner->lo, in->owner->hi);
  if (in->elem == APL_F64 && in->owner && !in->owner->range_known &&
      (in->owner->flags & APL_FL_F64_BOUND))
    apl_f64_set_bound(out, (int)in->owner->f64_bound - 1);
  R APL_OK;
}

AplStatus apl_promote_elem(AplCtx *ctx, const AplArray *in, B te, AplArray *out) {
  if (in->elem == te) { *out = *in; apl_retain(out); R APL_OK; }
  TRY(apl_alloc(ctx, te, in->rank, in->extent, out));
  P(!in->count, APL_OK);
  if (IS_INT(te)) {
    if (te == APL_BIT) memset(out->owner->data, 0, apl_buf_bytes(APL_BIT, in->count));
    J lo = INT64_MAX, hi = INT64_MIN;
    DO(in->count, { J v = apl_read_i64_at(in, APL_OFF(in, i)); apl_write_i64_at(out, i, v);
                    if (v < lo) lo = v; if (v > hi) hi = v; });
    RANGE_SET(out, lo, hi);
  } else if (te == APL_F64)  { E *dp = PTR_F64(out);  DO(in->count, dp[i] = apl_read_f64_at(in, APL_OFF(in, i))); }
  else if (te == APL_C128)   { AplC128 *dp = PTR_C128(out); DO(in->count, dp[i] = apl_read_c128_at(in, APL_OFF(in, i))); }
  else if (te == APL_BIG)    { AplBig **dp = PTR_BIG(out); DO(in->count, { dp[i] = apl_read_big_at(in, APL_OFF(in, i)); if (!dp[i]) FAIL_OUT(out, APL_ERR_OOM, "WS FULL"); }); }
  else if (te == APL_BIGF)   { AplBigFloat **dp = PTR_BIGF(out); UW pr = ctx ? ctx->bigf_prec : 256u; DO(in->count, { dp[i] = apl_read_bigf_at(in, APL_OFF(in, i), pr); if (!dp[i]) FAIL_OUT(out, APL_ERR_OOM, "WS FULL"); }); }
  R APL_OK;
}

bool apl_is_same_shape(const AplArray *a, const AplArray *b) {
  P(a->rank != b->rank, false);
  FOR_RANK(a, P(a->extent[d] != b->extent[d], false));
  R true;
}

static bool apl_elems_equal(const AplArray *a, int64_t oa,
                            const AplArray *b, int64_t ob, double tol) {
  if (a->elem == APL_BOX || b->elem == APL_BOX) {
    if (a->elem != APL_BOX || b->elem != APL_BOX) return false;
    const AplArray *ia = (const AplArray *)(a->owner->data + oa);
    const AplArray *ib = (const AplArray *)(b->owner->data + ob);
    return apl_arrays_equal(ia, ib, tol);
  }
  if (a->elem == APL_CHAR || b->elem == APL_CHAR) {
    if (a->elem != APL_CHAR || b->elem != APL_CHAR) return false;
    uint32_t ca = 0, cb = 0;
    memcpy(&ca, a->owner->data + oa, 4);
    memcpy(&cb, b->owner->data + ob, 4);
    return ca == cb;
  }
  if (a->elem == APL_C128 || b->elem == APL_C128) {
    AplC128 ca = apl_read_c128_at(a, oa), cb = apl_read_c128_at(b, ob);
    return c128_ct_eq(ca, cb, tol);
  }
  if (a->elem == APL_BIGF || b->elem == APL_BIGF) {
    AplBigFloat *fa = apl_read_bigf_at(a, oa, 256u);
    AplBigFloat *fb = apl_read_bigf_at(b, ob, 256u);
    bool eq = (fa && fb) ? apl_bigf_ct_eq(fa, fb, tol) : false;
    apl_bigf_release(fa); apl_bigf_release(fb);
    return eq;
  }
  if (a->elem == APL_BIG || b->elem == APL_BIG) {
    if (a->elem == APL_F64 || b->elem == APL_F64)
      return apl_ct_eq(apl_read_f64_at(a, oa), apl_read_f64_at(b, ob), tol);
    AplBig *ba = apl_read_big_at(a, oa), *bb = apl_read_big_at(b, ob);
    bool eq = (ba && bb && apl_big_cmp(ba, bb) == 0);
    apl_big_release(ba); apl_big_release(bb);
    return eq;
  }
  if (a->elem == APL_F64 || b->elem == APL_F64) {
    double va = apl_read_f64_at(a, oa), vb = apl_read_f64_at(b, ob);
    if (tol == 0.0) {
      if (va != vb) return false;
      if (va == 0.0 && signbit(va) != signbit(vb)) return false;
      return true;
    }
    return apl_ct_eq(va, vb, tol);
  }
  return apl_read_i64_at(a, oa) == apl_read_i64_at(b, ob);
}

bool apl_arrays_equal(const AplArray *a, const AplArray *b, double tol) {
  if (!apl_is_same_shape(a, b)) return false;
  if (a->count == 0) return (a->elem == APL_CHAR) == (b->elem == APL_CHAR);
  DO(a->count, {
    if (!apl_elems_equal(a, APL_OFF(a, i), b, APL_OFF(b, i), tol))
      return false;
  });
  return true;
}

bool apl_arrays_match(const AplArray *a, const AplArray *b, double ct) {
  return apl_arrays_equal(a, b, ct);
}

int64_t apl_array_depth(const AplArray *a) {
  if (a->elem != APL_BOX) return (a->rank == 0) ? 0 : 1;
  int64_t max_d = 0;
  bool ragged = false;
  int64_t first_d = -1;
  DO(a->count, {
    const AplArray *inner = (const AplArray *)(a->owner->data + APL_OFF(a, i));
    int64_t d = apl_array_depth(inner);
    if (d < 0) { ragged = true; d = -d; }
    if (first_d < 0) first_d = d;
    else if (d != first_d) ragged = true;
    if (d > max_d) max_d = d;
  });
  int64_t res = max_d + 1;
  return ragged ? -res : res;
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

/* Axis arguments must denote integral numeric values, not character codes or
 * boxed descriptor bytes. Preserve exact BIG conversion at the representation
 * boundary; other exact-valued real scalars follow the ordinary F64 rule. */
static bool read_axis_integer(const AplArray *a, uint64_t i, int64_t *out) {
  if (IS_INT(a->elem) || a->elem == APL_F64) return read_exact_int(a, i, out);
  int64_t off = APL_OFF(a, i);
  if (a->elem == APL_BIG) return apl_big_to_i64(AT_BIG(a, off), out);
  if (a->elem == APL_C128) {
    AplC128 v = apl_read_c128_at(a, off);
    if (v.im != 0.0 || !isfinite(v.re) || trunc(v.re) != v.re ||
        v.re < -0x1p63 || v.re >= 0x1p63) return false;
    *out = (int64_t)v.re;
    return true;
  }
  return false;
}

/* Where replicates each row-major coordinate by the multiplicity in Y.
 * Rank-one coordinates are simple indices; other ranks use enclosed vectors
 * of coordinates (including an empty coordinate for a scalar). */
AplStatus apl_op_where(AplCtx *ctx, const AplArray *y, AplArray *out) {
  CHECK_DOMAIN(y->elem != APL_CHAR && y->elem != APL_BOX,
               "DOMAIN ERROR: Where expects non-negative integer counts");
  bool bitvec = y->rank == 1 && y->elem == APL_BIT && y->contiguous &&
                (y->origin & 63) == 0 && y->count;
  const uint64_t *bits = bitvec ? PTR_BIT(y) + (y->origin >> 6) : NULL;
  uint64_t total = 0;
  if (bits) {
    uint64_t nw = apl_bit_words(y->count);
    for (uint64_t w = 0; w < nw; ++w)
      total += (unsigned)__builtin_popcountll(bits[w] & (w+1 == nw ? BIT_TAIL(y->count) : ~UINT64_C(0)));
  } else {
    for (uint64_t i = 0; i < y->count; ++i) {
      int64_t n;
      CHECK_DOMAIN(read_axis_integer(y, i, &n) && n >= 0,
                   "DOMAIN ERROR: Where expects non-negative integer counts");
      CHECK(!ckd_add(&total, total, (uint64_t)n), APL_ERR_LIMIT, "WS FULL: Where result too large");
    }
  }
  TRY(apl_alloc(ctx, y->rank == 1 ? APL_I64 : APL_BOX, 1, &total, out));
  if (!total) return APL_OK;
  uint64_t dst = 0;
  if (bits) {
    uint64_t nw = apl_bit_words(y->count);
    for (uint64_t w = 0; w < nw; ++w) {
      uint64_t v = bits[w] & (w+1 == nw ? BIT_TAIL(y->count) : ~UINT64_C(0));
      while (v) {
        PTR_I64(out)[dst++] = ctx->io + (int64_t)(w*64 + (unsigned)__builtin_ctzll(v));
        v &= v-1;
      }
    }
  } else {
    for (uint64_t i = 0; i < y->count; ++i) {
      int64_t n = 0;
      (void)read_axis_integer(y, i, &n);  /* validated in the size pass */
      if (n == 0) continue;
      if (y->rank == 1) {
        for (int64_t k = 0; k < n; ++k) PTR_I64(out)[dst++] = (int64_t)i + ctx->io;
      } else {
        uint64_t len = y->rank, pos = i;
        AplArray coord;
        AplStatus st = apl_alloc(ctx, APL_I64, 1, &len, &coord);
        if (st != APL_OK) { apl_release(out); return st; }
        for (int d = (int)y->rank-1; d >= 0; --d) {
          PTR_I64(&coord)[d] = (int64_t)(pos % y->extent[d]) + ctx->io;
          pos /= y->extent[d];
        }
        PTR_BOX(out)[dst++] = coord; /* transfer the first reference */
        for (int64_t k = 1; k < n; ++k) { PTR_BOX(out)[dst++] = coord; apl_retain(&coord); }
      }
    }
  }
  if (y->rank == 1) {
    SET_FL(out, APL_FL_ASC);
    RANGE_SET(out, PTR_I64(out)[0], PTR_I64(out)[dst-1]);
  }
  return APL_OK;
}

AplStatus apl_op_iota(AplCtx *ctx, const AplArray *y, AplArray *out) {
  if (y->rank != 0 && !(y->rank == 1 && y->count == 1))
    return apl_set_err(ctx, APL_ERR_RANK, "RANK ERROR: iota expects non-negative scalar integer");
  int64_t n = 0;
  if (!read_exact_int(y, 0, &n) || n < 0)
    return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: iota expects non-negative integer");
  uint64_t ext[1] = {(uint64_t)n};
  J base = (J)ctx->io;
  B elem = (n >= 64) ? apl_narrow_int_elem(base, base + n - 1, (UJ)n) : APL_I64;
  if (elem < APL_I8) elem = APL_I8;
  AplStatus st = apl_alloc(ctx, elem, 1, ext, out);
  if (st != APL_OK) return st;
  if (n > 0) {
    SW(elem) {
      CS(APL_I8,  I8 *p = PTR_I8(out);  DO((UJ)n, p[i] = (I8)(base + (J)i)));
      CS(APL_I16, H  *p = PTR_I16(out); DO((UJ)n, p[i] = (H)(base + (J)i)));
      CS(APL_I32, W  *p = PTR_I32(out); DO((UJ)n, p[i] = (W)(base + (J)i)));
      default:  { J  *p = PTR_I64(out); DO((UJ)n, p[i] = base + (J)i); } break;
    }
    out->owner->range_known = 1;
    out->owner->lo = base;
    out->owner->hi = base + n - 1;
    SET_FL(out, APL_FL_ASC | APL_FL_SQUEEZED);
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
  if (y->count == 0) {
    /* Dyalog: reshaping an empty array fills with its type prototype (0 or ' '). */
    apl_fill_proto(y->elem, out->owner->data, out->count);
    if (IS_INT(y->elem)) {
      out->owner->range_known = 1;
      out->owner->lo = 0;
      out->owner->hi = 0;
    }
    return APL_OK;
  }
  /* Cyclic row-major repetition/truncation per Dyalog specification. */
  DO(out->count, {
    uint64_t off = apl_linear_to_offset(y, i % y->count);
    apl_copy_at(out, i, y, (J)off);
  });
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
  DO(y->count, {
    uint64_t off = apl_linear_to_offset(y, i);
    apl_copy_at(out, i, y, (J)off);
  });
  if (y->owner && y->owner->range_known) {
    out->owner->range_known = 1;
    out->owner->lo = y->owner->lo;
    out->owner->hi = y->owner->hi;
  }
  return APL_OK;
}

static uint8_t catenate_elem(uint8_t a, uint8_t b) {
  if (a == b) return a;
  if (a == APL_BOX || b == APL_BOX) return APL_BOX;
  if (a == APL_CHAR || b == APL_CHAR) return APL_BOX; /* mixed char+num -> nested */
  if (a == APL_C128 || b == APL_C128) return APL_C128;
  if (a == APL_BIGF || b == APL_BIGF) return APL_BIGF;
  if ((a == APL_BIG && b == APL_F64) || (a == APL_F64 && b == APL_BIG)) return APL_BIGF;
  if (a == APL_F64 || b == APL_F64) return APL_F64;
  if (a == APL_BIG || b == APL_BIG) return APL_BIG;
  return MAX2(a, b);
}

static AplStatus write_converted_elem(AplCtx *ctx, AplArray *dst, uint64_t di,
                                      const AplArray *src, int64_t soff) {
  if (dst->elem == src->elem) {
    apl_copy_at(dst, di, src, soff);
    return APL_OK;
  }
  if (dst->elem == APL_BOX) {
    AplArray elem_arr;
    if (src->elem == APL_CHAR) {
      TRY(apl_scalar_char(ctx, AT_CHAR(src, soff), &elem_arr));
    } else if (src->elem == APL_F64) {
      TRY(apl_scalar_f64(ctx, apl_read_f64_at(src, soff), &elem_arr));
    } else if (src->elem == APL_C128) {
      TRY(apl_scalar_c128(ctx, apl_read_c128_at(src, soff), &elem_arr));
    } else if (src->elem == APL_BIG) {
      AplBig *b = apl_read_big_at(src, soff);
      AplStatus st = apl_scalar_big(ctx, b, &elem_arr);
      apl_big_release(b);
      TRY(st);
    } else if (src->elem == APL_BIGF) {
      AplBigFloat *bf = apl_read_bigf_at(src, soff, ctx ? ctx->bigf_prec : 256u);
      AplStatus st = apl_scalar_bigf(ctx, bf, &elem_arr);
      apl_bigf_release(bf);
      TRY(st);
    } else {
      TRY(apl_scalar_i64(ctx, apl_read_i64_at(src, soff), &elem_arr));
    }
    PTR_BOX(dst)[di] = elem_arr;
    return APL_OK;
  }
  if (dst->elem == APL_C128)      PTR_C128(dst)[di] = apl_read_c128_at(src, soff);
  else if (dst->elem == APL_BIGF) PTR_BIGF(dst)[di] = apl_read_bigf_at(src, soff, ctx ? ctx->bigf_prec : 256u);
  else if (dst->elem == APL_F64) {
    invalidate_f64_facts(dst->owner);
    PTR_F64(dst)[di] = apl_read_f64_at(src, soff);
  }
  else if (dst->elem == APL_BIG)  PTR_BIG(dst)[di]  = apl_read_big_at(src, soff);
  else                            apl_write_i64_at(dst, di, apl_read_i64_at(src, soff));
  return APL_OK;
}

AplStatus apl_op_catenate(AplCtx *ctx, const AplArray *x, const AplArray *y,
                          AplArray *out) {
  /* Dyalog `,` catenates along the last axis; scalars extend to match other rank. */
  uint8_t elem = catenate_elem(x->elem, y->elem);
  if (x->rank <= 1 && y->rank <= 1) {
    /* Fast path: scalar bool/bit prepended to contiguous APL_BIT (`1 , (1↓s) ≠ (¯1↓s)`!). */
    if (x->count == 1 && IS_INT(x->elem) && y->elem == APL_BIT &&
        y->contiguous && (y->origin & 63) == 0 && y->count >= 64) {
      J xv = apl_read_i64_at(x, x->origin);
      if (xv == 0 || xv == 1) {
        UJ tot = 1 + y->count;
        UJ ext[1] = {tot};
        TRY(apl_alloc(ctx, APL_BIT, 1, ext, out));
        const UJ *sw = (const UJ *)(y->owner->data + (y->origin >> 3));
        UJ *dw = PTR_BIT(out);
        UJ nw = apl_bit_words(y->count), carry = (UJ)xv;
        DO(nw, { UJ w = sw[i]; dw[i] = (w << 1) | carry; carry = w >> 63; });
        if (apl_bit_words(tot) > nw) dw[nw] = carry;
        UJ rem = tot & 63u;
        if (rem) dw[tot >> 6] &= (UINT64_C(1) << rem) - 1u;
        out->owner->range_known = 1; out->owner->lo = 0; out->owner->hi = 1;
        R APL_OK;
      }
    }
    /* Preserve narrow int width when appending a scalar whose value fits (`w , ≢s`). */
    if (y->count == 1 && IS_INT(x->elem) && x->elem >= APL_I8 && x->elem < APL_I64 &&
        IS_INT(y->elem) && x->count >= 64) {
      J yv = apl_read_i64_at(y, y->origin);
      if ((x->elem == APL_I8  && yv >= INT8_MIN  && yv <= INT8_MAX)  ||
          (x->elem == APL_I16 && yv >= INT16_MIN && yv <= INT16_MAX) ||
          (x->elem == APL_I32 && yv >= INT32_MIN && yv <= INT32_MAX))
        elem = x->elem;
    }
    /* Fast path: append/prepend scalar or contiguous same-elem unmanaged vector (`w , ≢s`). */
    if (elem != APL_BIT && elem < APL_BIG &&
        (x->count == 0 || (x->elem == elem && x->contiguous)) &&
        (y->count == 0 || (y->elem == elem && y->contiguous) ||
         (y->count == 1 && IS_INT(elem) && IS_INT(y->elem)))) {
      UJ tot = x->count + y->count;
      UJ ext[1] = {tot};
      TRY(apl_alloc(ctx, elem, 1, ext, out));
      size_t esz = apl_elem_size(elem);
      if (x->count) memcpy(out->owner->data, x->owner->data + x->origin, (size_t)x->count * esz);
      if (y->count == 1 && y->elem != elem)
        apl_write_i64_at(out, x->count, apl_read_i64_at(y, y->origin));
      else if (y->count)
        memcpy(out->owner->data + (size_t)x->count * esz, y->owner->data + y->origin, (size_t)y->count * esz);
      if (IS_INT(elem) && x->owner && y->owner && x->owner->range_known && y->owner->range_known) {
        out->owner->range_known = 1;
        out->owner->lo = MIN2(x->owner->lo, y->owner->lo);
        out->owner->hi = MAX2(x->owner->hi, y->owner->hi);
      } else {
        apl_update_i64_range(out);
      }
      R APL_OK;
    }
    uint64_t ext[1] = {x->count + y->count};
    TRY(apl_alloc(ctx, elem, 1, ext, out));
    if (elem == APL_BIT) memset(out->owner->data, 0, apl_buf_bytes(APL_BIT, out->count));
    DO(x->count, TRY_OR(write_converted_elem(ctx, out, i, x, APL_OFF(x, i)), apl_release(out)));
    DO(y->count, TRY_OR(write_converted_elem(ctx, out, x->count + i, y, APL_OFF(y, i)), apl_release(out)));
    apl_update_i64_range(out);
    return APL_OK;
  }
  CHECK(x->rank == y->rank, APL_ERR_RANK, "RANK ERROR: catenate rank mismatch");
  uint64_t ext[APL_MAX_RANK];
  DO(x->rank - 1, {
    CHECK(x->extent[i] == y->extent[i], APL_ERR_LENGTH, "LENGTH ERROR: catenate leading axes mismatch");
    ext[i] = x->extent[i];
  });
  uint64_t lx = x->extent[x->rank - 1], ly = y->extent[y->rank - 1];
  ext[x->rank - 1] = lx + ly;
  TRY(apl_alloc(ctx, elem, x->rank, ext, out));
  uint64_t rows = (lx + ly) ? (out->count / (lx + ly)) : 0;
  DOK(r, rows, {
    DOK(j, lx, TRY_OR(write_converted_elem(ctx, out, r * (lx + ly) + j, x, APL_OFF(x, r * lx + j)), apl_release(out)));
    DOK(j, ly, TRY_OR(write_converted_elem(ctx, out, r * (lx + ly) + lx + j, y, APL_OFF(y, r * ly + j)), apl_release(out)));
  });
  apl_update_i64_range(out);
  return APL_OK;
}

AplStatus apl_op_table(AplCtx *ctx, const AplArray *y, AplArray *out) {
  /* Dyalog monadic `⍪ Y`: coerce any array to a 2D matrix [rows, cols]. */
  uint64_t ext[2] = {1, 1};
  if (y->rank == 1) { ext[0] = y->extent[0]; ext[1] = 1; }
  else if (y->rank >= 2) {
    ext[0] = y->extent[0];
    uint64_t cols = 1;
    DO_RANGE(d, 1, y->rank, cols *= y->extent[d]);
    ext[1] = cols;
  }
  if (y->contiguous) {
    *out = *y; apl_retain(out);
    out->rank = 2; out->extent[0] = ext[0]; out->extent[1] = ext[1];
    int64_t esz = (int64_t)apl_elem_size(y->elem);
    out->stride[1] = esz; out->stride[0] = (int64_t)ext[1] * esz;
    return APL_OK;
  }
  TRY(apl_alloc(ctx, y->elem, 2, ext, out));
  DO(y->count, apl_copy_at(out, i, y, (J)APL_OFF(y, i)));
  apl_update_i64_range(out);
  return APL_OK;
}

AplStatus apl_op_catenate_first(AplCtx *ctx, const AplArray *x, const AplArray *y,
                                AplArray *out) {
  /* Dyalog dyadic `X ⍪ Y`: catenate along leading axis (0). */
  if (x->rank <= 1 && y->rank <= 1) return apl_op_catenate(ctx, x, y, out);
  uint8_t elem = catenate_elem(x->elem, y->elem);
  uint8_t r = MAX2(x->rank, y->rank);
  bool x_sc = (x->rank == 0), y_sc = (y->rank == 0);
  CHECK(x_sc || y_sc || x->rank == y->rank ||
        x->rank + 1 == y->rank || y->rank + 1 == x->rank,
        APL_ERR_RANK, "RANK ERROR: catenate-first rank mismatch");
  const AplArray *hi = (x->rank >= y->rank) ? x : y;
  uint64_t ext[APL_MAX_RANK], cell = 1;
  DO_RANGE(d, 1, r, { ext[d] = hi->extent[d]; cell *= ext[d]; });
  uint64_t rx = x_sc ? 1 : (x->rank == r ? x->extent[0] : 1);
  uint64_t ry = y_sc ? 1 : (y->rank == r ? y->extent[0] : 1);
  if (!x_sc) {
    uint8_t xoff = (x->rank == r) ? 1 : 0;
    DO_RANGE(d, 1, r, CHECK_LENGTH(x->extent[xoff + d - 1] == ext[d],
                                   "LENGTH ERROR: catenate-first trailing axes mismatch"));
  }
  if (!y_sc) {
    uint8_t yoff = (y->rank == r) ? 1 : 0;
    DO_RANGE(d, 1, r, CHECK_LENGTH(y->extent[yoff + d - 1] == ext[d],
                                   "LENGTH ERROR: catenate-first trailing axes mismatch"));
  }
  ext[0] = rx + ry;
  TRY(apl_alloc(ctx, elem, r, ext, out));
  uint64_t nx = rx * cell, ny = ry * cell;
  DO(nx, TRY_OR(write_converted_elem(ctx, out, i, x, x_sc ? x->origin : APL_OFF(x, i)), apl_release(out)));
  DO(ny, TRY_OR(write_converted_elem(ctx, out, nx + i, y, y_sc ? y->origin : APL_OFF(y, i)), apl_release(out)));
  apl_update_i64_range(out);
  return APL_OK;
}

static uint64_t enlist_count(const AplArray *a, int depth) {
  if (depth > 64) return 0;
  if (a->elem != APL_BOX) return a->count;
  uint64_t n = 0;
  DO(a->count, n += enlist_count(&AT_BOX(a, APL_OFF(a, i)), depth + 1));
  return n;
}

static uint8_t enlist_elem(const AplArray *a, uint8_t cur, bool *has_any, int depth) {
  if (depth > 64) return cur;
  if (a->elem != APL_BOX) {
    if (a->count == 0) return cur;
    if (!*has_any) { *has_any = true; return a->elem; }
    return catenate_elem(cur, a->elem);
  }
  DO(a->count, cur = enlist_elem(&AT_BOX(a, APL_OFF(a, i)), cur, has_any, depth + 1));
  return cur;
}

static AplStatus enlist_write(AplCtx *ctx, const AplArray *a, AplArray *out,
                              uint64_t *pos, int depth) {
  CHECK(depth <= 64, APL_ERR_LIMIT, "LIMIT ERROR: enlist nesting too deep");
  if (a->elem != APL_BOX) {
    DO(a->count, TRY(write_converted_elem(ctx, out, (*pos)++, a, APL_OFF(a, i))));
    return APL_OK;
  }
  DO(a->count, TRY(enlist_write(ctx, &AT_BOX(a, APL_OFF(a, i)), out, pos, depth + 1)));
  return APL_OK;
}

AplStatus apl_op_enlist(AplCtx *ctx, const AplArray *y, AplArray *out) {
  /* Dyalog monadic `∊ Y`: recursively flatten all simple leaves into a 1D vector. */
  if (y->elem != APL_BOX) return apl_op_ravel(ctx, y, out);
  uint64_t total = enlist_count(y, 0);
  bool has_any = false;
  uint8_t elem = enlist_elem(y, APL_I64, &has_any, 0);
  uint64_t ext[1] = {total};
  TRY(apl_alloc(ctx, elem, 1, ext, out));
  uint64_t pos = 0;
  TRY_OR(enlist_write(ctx, y, out, &pos, 0), apl_release(out));
  apl_update_i64_range(out);
  return APL_OK;
}

AplStatus apl_op_member(AplCtx *ctx, const AplArray *x, const AplArray *y,
                        AplArray *out) {
  /* Dyalog dyadic `X ∊ Y`: `(,Y) ⍳ X < ≢ ,Y`, inheriting sorted O(log n)
   * binary search, Bloom-filtered hashing, and full ⎕CT tolerance. */
  AplArray yf, idx;
  TRY(apl_op_ravel(ctx, y, &yf));
  TRY_REL(apl_op_index_of(ctx, &yf, x, &idx), &yf);
  int64_t miss = (int64_t)yf.count + (int64_t)ctx->io;
  REL(yf);
  TRY_REL(apl_alloc(ctx, APL_BOOL, x->rank, x->extent, out), &idx);
  const int64_t *ip = PTR_I64(&idx);
  uint8_t *dst = PTR_BOOL(out);
  DO(x->count, dst[i] = (ip[i] < miss) ? 1u : 0u);
  REL(idx);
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

/* X[i] names the destination axis of source axis i. Repeated labels select
 * a diagonal: same coordinate on both axes, hence min extent and summed
 * strides (in bits for APL_BIT and bytes otherwise). */
AplStatus apl_op_transpose_axes(AplCtx *ctx, const AplArray *x,
                                const AplArray *y, AplArray *out) {
  CHECK_RANK(x->rank <= 1, "RANK ERROR: transpose axes must be scalar or vector");
  CHECK_LENGTH(x->count == y->rank, "LENGTH ERROR: one label per axis required");
  uint8_t axes[APL_MAX_RANK], rank = 0;
  unsigned seen = 0;
  bool identity = true;
  for (uint8_t i = 0; i < y->rank; i++) {
    int64_t label;
    CHECK_DOMAIN(read_axis_integer(x, i, &label) &&
                 label >= ctx->io && label < (int)y->rank + ctx->io,
                 "DOMAIN ERROR: invalid transpose axis");
    uint8_t ax = (uint8_t)(label - ctx->io);
    axes[i] = ax;
    seen |= 1u << ax;
    if (ax >= rank) rank = ax + 1;
    if (ax != i) identity = false;
  }
  CHECK_DOMAIN(seen == (1u << rank) - 1u, "DOMAIN ERROR: missing transpose axis");
  if (identity) { *out = *y; apl_retain(out); return APL_OK; }
  uint64_t ext[APL_MAX_RANK] = {0};
  int64_t strides[APL_MAX_RANK] = {0};
  seen = 0;
  for (uint8_t i = 0; i < y->rank; i++) {
    uint8_t ax = axes[i];
    if (!(seen & (1u << ax)) || y->extent[i] < ext[ax]) ext[ax] = y->extent[i];
    seen |= 1u << ax;
  }
  if (!y->count) return apl_alloc(ctx, y->elem, rank, ext, out);
  for (uint8_t i = 0; i < y->rank; i++) {
    uint8_t ax = axes[i];
    /* Singleton axes never contribute to an address. */
    if (ext[ax] > 1) strides[ax] += y->stride[i];
  }
  *out = *y;
  apl_retain(out);
  out->rank = rank;
  out->count = 1;
  out->contiguous = 0;
  for (uint8_t i = 0; i < rank; i++) {
    out->extent[i] = ext[i]; out->stride[i] = strides[i]; out->count *= ext[i];
  }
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

  /* Fast paths for contiguous unmanaged 2D matrices (`k ⊖ M` and `k ⌽ M`):
   *  - Axis-0 rotate is 2 bulk memcpys (~20ns for 64×64 APL_BIT!).
   *  - Axis-1 rotate on 64-col APL_BIT is 1 ror64 per row (~15ns!). */
  bool unmanaged = (y->elem < APL_BIG);
  if (unmanaged && y->contiguous && y->rank == 2) {
    UJ nr = y->extent[0], nc = y->extent[1];
    if (y->elem == APL_BIT && (y->origin & 7) == 0 && (nc & 7u) == 0) {
      const B *src = y->owner->data + (y->origin >> 3);
      B *dst = out->owner->data;
      UJ rb = nc >> 3;
      if (ax == 0) {
        UJ split = (nr - (UJ)k) * rb;
        if (split) memcpy(dst, src + (UJ)k * rb, (size_t)split);
        if (k)     memcpy(dst + split, src, (size_t)((UJ)k * rb));
        goto rot_done;
      } else if (nc == 64 && (y->origin & 63) == 0) {
        const UJ *sw = (const UJ *)src;
        UJ *dw = (UJ *)dst;
        unsigned sh = (unsigned)k;
        if (sh == 0) memcpy(dw, sw, (size_t)(nr * 8));
        else { DO(nr, dw[i] = (sw[i] >> sh) | (sw[i] << (64u - sh))); }
        goto rot_done;
      }
    } else if (y->elem != APL_BIT) {
      const B *src = y->owner->data + y->origin;
      B *dst = out->owner->data;
      size_t esz = apl_elem_size(y->elem), rb = (size_t)nc * esz;
      if (ax == 0) {
        size_t split = (size_t)(nr - (UJ)k) * rb;
        if (split) memcpy(dst, src + (size_t)k * rb, split);
        if (k)     memcpy(dst + split, src, (size_t)k * rb);
        goto rot_done;
      } else {
        size_t tail = (size_t)(nc - (UJ)k) * esz, head = (size_t)k * esz;
        DO(nr, {
          const B *sr = src + i * rb; B *dr = dst + i * rb;
          if (tail) memcpy(dr, sr + head, tail);
          if (head) memcpy(dr + tail, sr, head);
        });
        goto rot_done;
      }
    }
  }

  if (y->elem == APL_BIT) memset(out->owner->data, 0, apl_buf_bytes(APL_BIT, out->count));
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
    apl_copy_at(out, i, y, src_off);
  }
rot_done:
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

AplStatus apl_op_enclose(AplCtx *ctx, const AplArray *y, AplArray *out) {
  /* Dyalog rule: enclosing a simple (non-boxed) scalar is a no-op (`⊂ 5 ≡ 5`). */
  if (y->rank == 0 && y->elem != APL_BOX) {
    *out = *y;
    apl_retain(out);
    return APL_OK;
  }
  TRY(apl_alloc(ctx, APL_BOX, 0, NULL, out));
  AplArray inner = *y;
  apl_retain(&inner);
  ((AplArray *)out->owner->data)[0] = inner;
  return APL_OK;
}

AplStatus apl_op_first(AplCtx *ctx, const AplArray *y, AplArray *out) {
  if (y->count == 0) {
    if (y->elem == APL_CHAR) return apl_scalar_char(ctx, ' ', out);
    if (y->elem == APL_F64)  return apl_scalar_f64(ctx, 0.0, out);
    if (y->elem == APL_C128) return apl_scalar_c128(ctx, c128_make(0.0, 0.0), out);
    if (IS_BOOL(y->elem)) return apl_scalar_bool(ctx, 0, out);
    return apl_scalar_i64(ctx, 0, out);
  }
  if (y->elem == APL_BOX) {
    const AplArray *inner = (const AplArray *)(y->owner->data + y->origin);
    *out = *inner;
    apl_retain(out);
    return APL_OK;
  }
  if (y->elem == APL_CHAR) {
    uint32_t cp = 0; memcpy(&cp, y->owner->data + y->origin, 4);
    return apl_scalar_char(ctx, cp, out);
  }
  if (y->elem == APL_C128) return apl_scalar_c128(ctx, apl_read_c128_at(y, y->origin), out);
  if (y->elem == APL_BIG) {
    AplBig *b = apl_read_big_at(y, y->origin);
    AplStatus st = apl_scalar_big(ctx, b, out);
    apl_big_release(b);
    return st;
  }
  if (y->elem == APL_BIGF) {
    AplBigFloat *bf = apl_read_bigf_at(y, y->origin, ctx->bigf_prec);
    AplStatus st = apl_scalar_bigf(ctx, bf, out);
    apl_bigf_release(bf);
    return st;
  }
  if (y->elem == APL_F64) return apl_scalar_f64(ctx, apl_read_f64_at(y, y->origin), out);
  if (IS_BOOL(y->elem)) return apl_scalar_bool(ctx, (uint8_t)apl_read_i64_at(y, y->origin), out);
  return apl_scalar_i64(ctx, apl_read_i64_at(y, y->origin), out);
}

/* Derive a fill item from a *present* nested item, keeping shape and
 * character vs numeric leaves. Empty boxed arrays currently carry no
 * independent prototype descriptor; that representation is outside this path. */
static AplStatus prototype_like(AplCtx *ctx, const AplArray *src, unsigned depth, AplArray *out) {
  CHECK(depth <= 64, APL_ERR_LIMIT, "LIMIT ERROR: nested take fill too deep");
  TRY(apl_alloc(ctx, src->elem, src->rank, src->extent, out));
  if (!out->count) return APL_OK;
  if (src->elem == APL_BOX) {
    for (uint64_t i = 0; i < src->count; i++) {
      AplStatus st = prototype_like(ctx, &AT_BOX(src, APL_OFF(src, i)), depth + 1,
                                    &PTR_BOX(out)[i]);
      if (st != APL_OK) { apl_release(out); return st; }
    }
  } else {
    apl_fill_proto(src->elem, out->owner->data, out->count);
    if (IS_INT(src->elem)) RANGE_SET(out, 0, 0);
  }
  return APL_OK;
}

AplStatus apl_op_take(AplCtx *ctx, const AplArray *x, const AplArray *y, AplArray *out) {
  CHECK_RANK(x->rank <= 1, "RANK ERROR: take left arg must be scalar or vector");
  CHECK(x->count <= APL_MAX_RANK, APL_ERR_LIMIT, "RANK LIMIT: too many take axes");
  if (x->count == 0) { *out = *y; apl_retain(out); return APL_OK; }
  AplArray yv = *y;
  if (!yv.rank) {
    yv.rank = (B)x->count;
    FOR_RANK(&yv, { yv.extent[d] = 1; yv.stride[d] = 0; });
    yv.contiguous = 0;
  }
  CHECK_LENGTH(x->count <= yv.rank, "LENGTH ERROR: too many take counts");
  J req[APL_MAX_RANK]; UJ ext[APL_MAX_RANK];
  bool within = true, full_trailing = true, empty = false;
  FOR_RANK(&yv, {
    req[d] = (J)yv.extent[d];
    if (d < x->count) {
      CHECK_DOMAIN(read_axis_integer(x, d, &req[d]), "DOMAIN ERROR: take requires integer count");
      CHECK(req[d] != INT64_MIN, APL_ERR_LIMIT, "WS FULL: take extent too large");
    }
    ext[d] = (UJ)(req[d] < 0 ? -req[d] : req[d]);
    if (ext[d] > yv.extent[d]) within = false;
    if (d && ext[d] != yv.extent[d]) full_trailing = false;
    if (!ext[d]) empty = true;
  });
  if (empty) return apl_alloc(ctx, yv.elem, yv.rank, ext, out);
  if (within) {
    *out = yv; apl_retain(out); out->count = 1;
    FOR_RANK(&yv, {
      if (req[d] < 0) out->origin += (J)(yv.extent[d] - ext[d]) * yv.stride[d];
      out->extent[d] = ext[d]; out->count *= ext[d];
    });
    out->contiguous = yv.contiguous && full_trailing;
    if (ctx) ctx->stats.zcopy_slices++;
    R APL_OK;
  }
  TRY(apl_alloc(ctx, yv.elem, yv.rank, ext, out));
  P(!out->count, APL_OK);
  AplArray box_fill = {0};
  if (yv.elem == APL_BOX && yv.count) {
    AplStatus st = prototype_like(ctx, &AT_BOX(&yv, yv.origin), 0, &box_fill);
    if (st != APL_OK) { apl_release(out); return st; }
  }
  DO(out->count, {
    UJ rem = i; bool ok = true; J off = yv.origin;
    DOK_REV(d, yv.rank, {
      UJ c = rem % ext[d]; rem /= ext[d];
      J sc = req[d] >= 0 ? (J)c : (J)yv.extent[d] - (J)ext[d] + (J)c;
      if (sc < 0 || (UJ)sc >= yv.extent[d]) { ok = false; break; }
      off += sc * yv.stride[d];
    });
    if (ok && yv.owner) apl_copy_at(out, i, &yv, off);
    else if (yv.elem == APL_BIT) apl_set_bit(out->owner->data, i, 0);
    else if (yv.elem == APL_BOX && yv.count) {
      PTR_BOX(out)[i] = box_fill; apl_retain(&PTR_BOX(out)[i]);
    }
    else apl_fill_proto(yv.elem, out->owner->data + i * apl_elem_size(yv.elem), 1);
  });
  apl_release(&box_fill);
  apl_update_i64_range(out);
  R APL_OK;
}

AplStatus apl_op_drop(AplCtx *ctx, const AplArray *x, const AplArray *y, AplArray *out) {
  CHECK_RANK(x->rank <= 1, "RANK ERROR: drop left arg must be scalar or vector");
  CHECK(x->count <= APL_MAX_RANK, APL_ERR_LIMIT, "RANK LIMIT: too many drop axes");
  if (x->count == 0) { *out = *y; apl_retain(out); return APL_OK; }
  AplArray yv = *y;
  if (!yv.rank) {
    yv.rank = (B)x->count;
    FOR_RANK(&yv, { yv.extent[d] = 1; yv.stride[d] = 0; });
    yv.contiguous = 0;
  }
  CHECK_LENGTH(x->count <= yv.rank, "LENGTH ERROR: too many drop counts");
  UJ ext[APL_MAX_RANK], tot = 1; J st[APL_MAX_RANK];
  bool full_trailing = true;
  FOR_RANK(&yv, {
    J k = 0;
    if (d < x->count) {
      CHECK_DOMAIN(read_axis_integer(x, d, &k), "DOMAIN ERROR: drop requires integer count");
    }
    UJ dr = k < 0 ? 0u - (UJ)k : (UJ)k;
    ext[d] = dr >= yv.extent[d] ? 0 : yv.extent[d] - dr;
    st[d] = k > 0 ? k : 0; tot *= ext[d];
    if (d && ext[d] != yv.extent[d]) full_trailing = false;
  });
  P(!tot, apl_alloc(ctx, yv.elem, yv.rank, ext, out));
  *out = yv; apl_retain(out);
  out->count = tot; out->contiguous = yv.contiguous && full_trailing;
  FOR_RANK(&yv, { out->origin += st[d] * yv.stride[d]; out->extent[d] = ext[d]; });
  if (ctx) ctx->stats.zcopy_slices++;
  R APL_OK;
}

/* A simple bracket indexes one axis per selector. Nested (choose/reach)
 * indexing is a different operation and must not interpret a boxed descriptor
 * or a character code as an integer coordinate. */
static AplStatus index_coord(AplCtx *ctx, const AplArray *s, uint64_t i,
                             uint64_t extent, uint64_t *coord) {
  int64_t k;
  CHECK_DOMAIN(read_axis_integer(s, i, &k), "DOMAIN ERROR: subscript must be an integer");
  CHECK(k >= ctx->io && (uint64_t)(k - ctx->io) < extent, APL_ERR_INDEX,
        "INDEX ERROR: subscript %lld out of range", (long long)k);
  *coord = (uint64_t)(k - ctx->io);
  return APL_OK;
}

typedef struct {
  uint8_t rank;
  uint64_t ext[APL_MAX_RANK];  /* concatenated shapes of the selectors */
  uint64_t items[APL_MAX_RANK]; /* flattened size of each selector */
  bool all_omitted;
} AplIndexPlan;

static AplStatus index_plan(AplCtx *ctx, const AplArray *y, unsigned n,
                            const AplArray *const *subs, AplIndexPlan *p) {
  CHECK_RANK(n == y->rank, "RANK ERROR: one subscript required per axis");
  memset(p, 0, sizeof *p);
  p->all_omitted = true;
  for (unsigned d = 0; d < n; ++d) {
    const AplArray *s = subs[d];
    unsigned nr = s ? s->rank : 1;
    CHECK(nr + p->rank <= APL_MAX_RANK, APL_ERR_LIMIT, "RANK LIMIT: index result rank exceeds %d", APL_MAX_RANK);
    if (!s) {
      p->ext[p->rank++] = p->items[d] = y->extent[d];
      continue;
    }
    p->all_omitted = false;
    CHECK_DOMAIN(s->elem != APL_CHAR && s->elem != APL_BOX, "DOMAIN ERROR: expected simple numeric subscript");
    for (unsigned k = 0; k < nr; ++k) p->ext[p->rank++] = s->extent[k];
    p->items[d] = s->count;
    DO(s->count, { uint64_t k; TRY(index_coord(ctx, s, i, y->extent[d], &k)); });
  }
  return APL_OK;
}

/* The prevalidated mixed-radix gather drives both selection and (on a
 * detached row-major destination) indexed replacement.  Signed strides
 * correctly include reversed views and packed-bit origins are in bits. */
static int64_t index_offset(AplCtx *ctx, const AplArray *y,
                            const AplIndexPlan *p, const AplArray *const *subs,
                            uint64_t linear) {
  int64_t off = y->origin;
  for (unsigned d = y->rank; d-- > 0;) {
    uint64_t q = linear % p->items[d]; linear /= p->items[d];
    if (subs[d]) {
      int64_t k = 0;
      (void)read_axis_integer(subs[d], q, &k);
      q = (uint64_t)(k - ctx->io);
    }
    off += (int64_t)q * y->stride[d];
  }
  return off;
}

AplStatus apl_op_index_axes(AplCtx *ctx, const AplArray *y, unsigned n,
                            const AplArray *const *subs, AplArray *out) {
  AplIndexPlan p;
  TRY(index_plan(ctx, y, n, subs, &p));
  if (p.all_omitted) { *out = *y; apl_retain(out); return APL_OK; }
  TRY(apl_alloc(ctx, y->elem, p.rank, p.ext, out));
  DO(out->count, apl_copy_at(out, i, y, index_offset(ctx, y, &p, subs, i)));
  if (IS_INT(y->elem) && y->owner && y->owner->range_known) RANGE_SET(out, y->owner->lo, y->owner->hi);
  return APL_OK;
}

/* Choose: each enclosed simple coordinate selects one element. This covers
 * the coordinate vectors returned by Where on higher-rank arrays, not reach
 * paths through nested elements. */
static AplStatus choose_offset(AplCtx *ctx, const AplArray *y, const AplArray *coord,
                               int64_t *off) {
  CHECK_RANK(coord->rank <= 1, "RANK ERROR: coordinate must be a scalar or vector");
  CHECK_LENGTH(coord->count == y->rank, "LENGTH ERROR: coordinate must address every axis");
  CHECK_DOMAIN(coord->elem != APL_BOX && coord->elem != APL_CHAR,
               "DOMAIN ERROR: expected a simple numeric coordinate");
  *off = y->origin;
  for (unsigned d = 0; d < y->rank; ++d) {
    uint64_t k; TRY(index_coord(ctx, coord, d, y->extent[d], &k));
    *off += (int64_t)k * y->stride[d];
  }
  return APL_OK;
}

AplStatus apl_op_index(AplCtx *ctx, const AplArray *y, const AplArray *idx, AplArray *out) {
  if (idx->elem == APL_BOX) {
    TRY(apl_alloc(ctx, y->elem, idx->rank, idx->extent, out));
    DO(idx->count, {
      int64_t off = 0;
      AplStatus st = choose_offset(ctx, y, &AT_BOX(idx, APL_OFF(idx, i)), &off);
      if (st != APL_OK) { apl_release(out); return st; }
      apl_copy_at(out, i, y, off);
    });
    if (IS_INT(y->elem) && y->owner && y->owner->range_known) RANGE_SET(out, y->owner->lo, y->owner->hi);
    return APL_OK;
  }
  CHECK_RANK(IS_VEC(y), "RANK ERROR: one subscript required per axis");
  CHECK_DOMAIN(idx->elem != APL_CHAR && idx->elem != APL_BOX, "DOMAIN ERROR: expected simple numeric subscript");
  TRY(apl_alloc(ctx, y->elem, idx->rank, idx->extent, out));
  DO(idx->count, {
    uint64_t k;
    AplStatus st = index_coord(ctx, idx, i, y->extent[0], &k);
    if (st != APL_OK) { apl_release(out); return st; }
    apl_copy_at(out, i, y, y->origin + (int64_t)k * y->stride[0]);
  });
  if (IS_INT(y->elem) && y->owner && y->owner->range_known) RANGE_SET(out, y->owner->lo, y->owner->hi);
  return APL_OK;
}

/* Replace one already-initialized element in a detached array. Managed
 * slots are released before overwriting (including repeated indices). */
static AplStatus index_write(AplCtx *ctx, AplArray *dst, uint64_t di,
                             const AplArray *src, int64_t off) {
  if (dst->elem == APL_BIG) { apl_big_release(PTR_BIG(dst)[di]); PTR_BIG(dst)[di] = NULL; }
  else if (dst->elem == APL_BIGF) { apl_bigf_release(PTR_BIGF(dst)[di]); PTR_BIGF(dst)[di] = NULL; }
  else if (dst->elem == APL_BOX) apl_release(&PTR_BOX(dst)[di]);
  TRY(write_converted_elem(ctx, dst, di, src, off));
  CHECK((dst->elem != APL_BIG || PTR_BIG(dst)[di]) &&
        (dst->elem != APL_BIGF || PTR_BIGF(dst)[di]), APL_ERR_OOM, "WS FULL: number conversion");
  return APL_OK;
}

AplStatus apl_index_replace(AplCtx *ctx, const AplArray *y, unsigned n,
                            const AplArray *const *subs, const AplArray *rhs, AplArray *out) {
  bool choose = n == 1 && subs[0] && subs[0]->elem == APL_BOX;
  AplIndexPlan p = {0};
  if (choose) {
    const AplArray *idx = subs[0]; p.rank = idx->rank;
    memcpy(p.ext, idx->extent, sizeof p.ext);
    DO(idx->count, { int64_t off; TRY(choose_offset(ctx, y, &AT_BOX(idx, APL_OFF(idx, i)), &off)); });
  } else {
    TRY(index_plan(ctx, y, n, subs, &p));
  }
  bool scalar = rhs->rank == 0 || (rhs->rank == 1 && rhs->count == 1);
  if (!scalar) {
    CHECK_RANK(rhs->rank == p.rank, "RANK ERROR: replacement rank must match selection");
    for (unsigned i = 0; i < p.rank; ++i)
      CHECK_LENGTH(rhs->extent[i] == p.ext[i], "LENGTH ERROR: replacement shape must match selection");
  }
  uint64_t count = 1;
  for (unsigned i = 0; i < p.rank; ++i) {
    if (!p.ext[i]) { count = 0; break; }
    CHECK(count <= UINT64_MAX / p.ext[i], APL_ERR_LIMIT, "WS FULL: indexed replacement too large");
    count *= p.ext[i];
  }
  if (!count) { *out = *y; apl_retain(out); return APL_OK; }
  uint8_t elem = catenate_elem(y->elem, rhs->elem);
  TRY(apl_alloc(ctx, elem, y->rank, y->extent, out));
  if (elem == APL_BIT) memset(out->owner->data, 0, apl_buf_bytes(elem, out->count));
  DO(y->count, {
    AplStatus st = index_write(ctx, out, i, y, APL_OFF(y, i));
    if (st != APL_OK) { apl_release(out); return st; }
  });
  DO(count, {
    int64_t off;
    if (choose) {
      const AplArray *idx = subs[0];
      AplStatus st = choose_offset(ctx, out, &AT_BOX(idx, APL_OFF(idx, i)), &off);
      if (st != APL_OK) { apl_release(out); return st; }
    } else off = index_offset(ctx, out, &p, subs, i);
    uint64_t di = (uint64_t)off / apl_elem_size(elem);
    AplStatus st = index_write(ctx, out, di, rhs, scalar ? rhs->origin : APL_OFF(rhs, i));
    if (st != APL_OK) { apl_release(out); return st; }
  });
  apl_update_i64_range(out);
  return APL_OK;
}

AplStatus apl_op_compress(AplCtx *ctx, const AplArray *mask, const AplArray *y,
                          int axis, AplArray *out) {
  CHECK_RANK(mask->rank <= 1, "RANK ERROR: replicate mask must be scalar or vector");
  if (!y->rank) {
    UJ tot = 0;
    DO(mask->count, { J r = 0; CHECK_DOMAIN(read_exact_int(mask, i, &r) && r >= 0, "DOMAIN ERROR: replicate count must be non-negative integer"); tot += (UJ)r; });
    UJ ext[1] = {tot}; TRY(apl_alloc(ctx, y->elem, 1, ext, out));
    DO(tot, apl_copy_at(out, i, y, y->origin));
    if (y->owner && y->owner->range_known) RANGE_SET(out, y->owner->lo, y->owner->hi);
    R APL_OK;
  }
  int ax = axis < 0 ? (int)y->rank - 1 : axis;
  CHECK_RANK(ax >= 0 && ax < (int)y->rank, "RANK ERROR: invalid compress axis");
  UJ len = y->extent[ax], nlen = 0;
  CHECK_LENGTH(mask->rank != 1 || mask->count == len, "LENGTH ERROR: mask length %llu != axis %llu",
               (unsigned long long)mask->count, (unsigned long long)len);
  /* Fast 1D packed APL_BIT compress via popcountll + ctzll (zero per-bit read_exact_int!). */
  if (IS_VEC(y) && IS_VEC(mask) && mask->elem == APL_BIT && mask->contiguous &&
      (mask->origin & 63) == 0 && y->contiguous && y->elem >= APL_BOOL && y->elem <= APL_F64) {
    const UJ *mw = PTR_BIT(mask) + (mask->origin >> 6);
    UJ nw = apl_bit_words(len), tm = BIT_TAIL(len);
    DO(nw, nlen += (UJ)__builtin_popcountll(i + 1 == nw ? (mw[i] & tm) : mw[i]));
    UJ ext[1] = {nlen}, w = 0; TRY(apl_alloc(ctx, y->elem, 1, ext, out));
    if (nlen) {
      size_t esz = apl_elem_size(y->elem);
      const B *sp = y->owner->data + y->origin; B *dp = out->owner->data;
      DO(nw, { UJ m = i + 1 == nw ? (mw[i] & tm) : mw[i], base = i << 6;
               while (m) { UJ k = base + (UJ)__builtin_ctzll(m); memcpy(dp + w++ * esz, sp + k * esz, esz); m &= m - 1; } });
    }
    if (y->owner && y->owner->range_known) RANGE_SET(out, y->owner->lo, y->owner->hi);
    R APL_OK;
  }
  DO(len, { J r = 0; CHECK_DOMAIN(read_exact_int(mask, mask->rank ? i : 0, &r) && r >= 0, "DOMAIN ERROR: replicate count must be non-negative integer"); nlen += (UJ)r; });
  UJ ext[APL_MAX_RANK]; COPY_SHAPE(ext, y); ext[ax] = nlen;
  TRY(apl_alloc(ctx, y->elem, y->rank, ext, out));
  P(!out->count, APL_OK);
  if (IS_VEC(y)) {
    UJ w = 0;
    DO(len, { J r = 0; (V)read_exact_int(mask, mask->rank ? i : 0, &r);
              J off = y->origin + (J)i * y->stride[0];
              DOK(k, (UJ)r, apl_copy_at(out, w++, y, off)); });
  } else {
    UJ outer = 1, inner = 1, w = 0;
    DOK(d, (UJ)ax, outer *= y->extent[d]);
    DO_RANGE(d, ax + 1, y->rank, inner *= y->extent[d]);
    DOK(o, outer, DO(len, {
      J r = 0; (V)read_exact_int(mask, mask->rank ? i : 0, &r);
      DOK(k, (UJ)r, DOK(j, inner, apl_copy_at(out, w++, y, (J)apl_linear_to_offset(y, (o * len + i) * inner + j))));
    }));
  }
  if (y->owner && y->owner->range_known) RANGE_SET(out, y->owner->lo, y->owner->hi);
  R APL_OK;
}

/* ---- Grade Up (⍋) & Grade Down (⍒) via stable AIR_DEFINE_SORT ---- */

typedef struct { int64_t v; uint64_t idx; } AplGradeI64;
typedef struct { double  v; uint64_t idx; } AplGradeF64;
typedef struct { const AplBig *v; uint64_t idx; } AplGradeBig;
typedef struct { const AplBigFloat *v; uint64_t idx; } AplGradeBigF;
typedef struct {
  const AplArray *arr;
  uint64_t row_len;
  uint64_t idx;
} AplGradeRow;

#define APL_GI64_ASC(a, b)   ((a).v < (b).v)
#define APL_GI64_DESC(a, b)  ((a).v > (b).v)
#define APL_GF64_ASC(a, b)   ((a).v < (b).v)
#define APL_GF64_DESC(a, b)  ((a).v > (b).v)
#define APL_GBIG_ASC(a, b)   (apl_big_cmp((a).v, (b).v) < 0)
#define APL_GBIG_DESC(a, b)  (apl_big_cmp((a).v, (b).v) > 0)
#define APL_GBIGF_ASC(a, b)  (apl_bigf_cmp((a).v, (b).v) < 0)
#define APL_GBIGF_DESC(a, b) (apl_bigf_cmp((a).v, (b).v) > 0)

static inline int apl_grade_row_cmp(const AplGradeRow *a, const AplGradeRow *b) {
  const AplArray *arr = a->arr;
  uint64_t rl = a->row_len;
  uint64_t ba = a->idx * rl, bb = b->idx * rl;
  if (arr->elem == APL_F64) {
    DOK(j, rl, {
      double va = apl_read_f64_at(arr, APL_OFF(arr, ba + j));
      double vb = apl_read_f64_at(arr, APL_OFF(arr, bb + j));
      if (va < vb) return -1;
      if (va > vb) return 1;
    });
  } else if (arr->elem == APL_BIG) {
    DOK(j, rl, {
      int c = apl_big_cmp(AT_BIG(arr, APL_OFF(arr, ba + j)), AT_BIG(arr, APL_OFF(arr, bb + j)));
      if (c != 0) return c;
    });
  } else if (arr->elem == APL_BIGF) {
    DOK(j, rl, {
      int c = apl_bigf_cmp(AT_BIGF(arr, APL_OFF(arr, ba + j)), AT_BIGF(arr, APL_OFF(arr, bb + j)));
      if (c != 0) return c;
    });
  } else {
    DOK(j, rl, {
      int64_t va = apl_read_i64_at(arr, APL_OFF(arr, ba + j));
      int64_t vb = apl_read_i64_at(arr, APL_OFF(arr, bb + j));
      if (va < vb) return -1;
      if (va > vb) return 1;
    });
  }
  return 0;
}

#define APL_GROW_ASC(a, b)  (apl_grade_row_cmp(&(a), &(b)) < 0)
#define APL_GROW_DESC(a, b) (apl_grade_row_cmp(&(a), &(b)) > 0)

AIR_DEFINE_SORT(apl_sort_i64_asc,   AplGradeI64,  APL_GI64_ASC)
AIR_DEFINE_SORT(apl_sort_i64_desc,  AplGradeI64,  APL_GI64_DESC)
AIR_DEFINE_SORT(apl_sort_f64_asc,   AplGradeF64,  APL_GF64_ASC)
AIR_DEFINE_SORT(apl_sort_f64_desc,  AplGradeF64,  APL_GF64_DESC)
AIR_DEFINE_SORT(apl_sort_big_asc,   AplGradeBig,  APL_GBIG_ASC)
AIR_DEFINE_SORT(apl_sort_big_desc,  AplGradeBig,  APL_GBIG_DESC)
AIR_DEFINE_SORT(apl_sort_bigf_asc,  AplGradeBigF, APL_GBIGF_ASC)
AIR_DEFINE_SORT(apl_sort_bigf_desc, AplGradeBigF, APL_GBIGF_DESC)
AIR_DEFINE_SORT(apl_sort_row_asc,   AplGradeRow,  APL_GROW_ASC)
AIR_DEFINE_SORT(apl_sort_row_desc,  AplGradeRow,  APL_GROW_DESC)

/* O(n + span) stable counting grade for bounded integer/char/bool vectors.
 * Ascending prefix-sums left-to-right; descending prefix-sums right-to-left,
 * and both scatter in forward index order so equal keys preserve original order. */
Z bool apl_grade_count(const AplArray *y, bool desc, J io, J *dst) {
  UJ n = y->extent[0];
  P(n < 64u, false);
  J lo = 0, hi = 0;
  if (y->owner && y->owner->range_known) {
    lo = y->owner->lo; hi = y->owner->hi;
  } else {
    lo = hi = apl_read_i64_at(y, APL_OFF(y, 0));
    DO(n, {
      J v = apl_read_i64_at(y, APL_OFF(y, i));
      if (v < lo) lo = v;
      if (v > hi) hi = v;
    });
  }
  UJ span = (UJ)hi - (UJ)lo + 1u;
  P(span == 0u || span > 262144u, false);
  uint32_t stk[4096];
  uint32_t *cnt = span <= 4096u ? stk : (uint32_t *)calloc((size_t)span, sizeof *cnt);
  P(!cnt, false);
  if (span <= 4096u) memset(stk, 0, (size_t)span * sizeof *stk);
  if (y->contiguous && y->elem == APL_I64) {
    const J *p = PTR_I64(y);
    DO(n, cnt[(UJ)p[i] - (UJ)lo]++);
  } else if (y->contiguous && y->elem == APL_I32) {
    const int32_t *p = PTR_I32(y);
    DO(n, cnt[(UJ)(J)p[i] - (UJ)lo]++);
  } else if (y->contiguous && y->elem == APL_I16) {
    const int16_t *p = PTR_I16(y);
    DO(n, cnt[(UJ)(J)p[i] - (UJ)lo]++);
  } else if (y->contiguous && y->elem == APL_I8) {
    const int8_t *p = PTR_I8(y);
    DO(n, cnt[(UJ)(J)p[i] - (UJ)lo]++);
  } else {
    DO(n, cnt[(UJ)apl_read_i64_at(y, APL_OFF(y, i)) - (UJ)lo]++);
  }
  uint32_t acc = 0;
  if (!desc) {
    DO(span, { uint32_t c = cnt[i]; cnt[i] = acc; acc += c; });
  } else {
    for (UJ i = span; i-- > 0u;) { uint32_t c = cnt[i]; cnt[i] = acc; acc += c; }
  }
  if (y->contiguous && y->elem == APL_I64) {
    const J *p = PTR_I64(y);
    DO(n, dst[cnt[(UJ)p[i] - (UJ)lo]++] = (J)i + io);
  } else if (y->contiguous && y->elem == APL_I32) {
    const int32_t *p = PTR_I32(y);
    DO(n, dst[cnt[(UJ)(J)p[i] - (UJ)lo]++] = (J)i + io);
  } else if (y->contiguous && y->elem == APL_I16) {
    const int16_t *p = PTR_I16(y);
    DO(n, dst[cnt[(UJ)(J)p[i] - (UJ)lo]++] = (J)i + io);
  } else if (y->contiguous && y->elem == APL_I8) {
    const int8_t *p = PTR_I8(y);
    DO(n, dst[cnt[(UJ)(J)p[i] - (UJ)lo]++] = (J)i + io);
  } else {
    DO(n, dst[cnt[(UJ)apl_read_i64_at(y, APL_OFF(y, i)) - (UJ)lo]++] = (J)i + io);
  }
  if (cnt != stk) free(cnt);
  R true;
}

/* Stable 8-bit LSD radix grade for general I8..I64, CHAR, and finite F64.
 * Single pre-scan builds all 8 byte histograms and skips invariant byte passes
 * (e.g. 32-bit ranges run 2-4 passes instead of 8). Bitwise inversion (~key)
 * reverses descending key order while preserving ascending index stability. */
Z bool apl_grade_radix(const AplArray *y, bool desc, J io, J *dst) {
  UJ n = y->extent[0];
  P(n < 128u || n > (UJ)UINT32_MAX, false);
  bool is_f64 = (y->elem == APL_F64);
  UJ bytes = n * (2u * sizeof(UJ) + 2u * sizeof(uint32_t));
  B *raw = (B *)malloc((size_t)bytes);
  P(!raw, false);
  UJ *k0 = (UJ *)raw;
  UJ *k1 = k0 + n;
  uint32_t *id0 = (uint32_t *)(k1 + n);
  uint32_t *id1 = id0 + n;
  uint32_t hist[8][256];
  memset(hist, 0, sizeof hist);
  UJ flip = desc ? ~UINT64_C(0) : UINT64_C(0);

  if (is_f64) {
    DO(n, {
      double d = apl_read_f64_at(y, APL_OFF(y, i));
      if (isnan(d)) { free(raw); R false; }
      if (d == 0.0) d = 0.0; /* canonicalize -0.0 == +0.0 for stability */
      UJ b = 0; memcpy(&b, &d, sizeof b);
      UJ mask = (b >> 63) ? ~UINT64_C(0) : (UINT64_C(1) << 63);
      UJ k = (b ^ mask) ^ flip;
      k0[i] = k; id0[i] = (uint32_t)i;
      hist[0][k & 255u]++;         hist[1][(k >> 8) & 255u]++;
      hist[2][(k >> 16) & 255u]++; hist[3][(k >> 24) & 255u]++;
      hist[4][(k >> 32) & 255u]++; hist[5][(k >> 40) & 255u]++;
      hist[6][(k >> 48) & 255u]++; hist[7][(k >> 56) & 255u]++;
    });
  } else {
    DO(n, {
      J v = apl_read_i64_at(y, APL_OFF(y, i));
      UJ k = ((UJ)v ^ (UINT64_C(1) << 63)) ^ flip;
      k0[i] = k; id0[i] = (uint32_t)i;
      hist[0][k & 255u]++;         hist[1][(k >> 8) & 255u]++;
      hist[2][(k >> 16) & 255u]++; hist[3][(k >> 24) & 255u]++;
      hist[4][(k >> 32) & 255u]++; hist[5][(k >> 40) & 255u]++;
      hist[6][(k >> 48) & 255u]++; hist[7][(k >> 56) & 255u]++;
    });
  }

  UJ *ck = k0, *nk = k1;
  uint32_t *ci = id0, *ni = id1;
  DO(8, {
    unsigned sh = (unsigned)(i * 8u);
    if (hist[i][(ck[0] >> sh) & 255u] == (uint32_t)n) continue;
    uint32_t acc = 0;
    uint32_t *hp = hist[i];
    for (unsigned b = 0; b < 256u; b++) { uint32_t c = hp[b]; hp[b] = acc; acc += c; }
    for (UJ j = 0; j < n; j++) {
      UJ k = ck[j];
      uint32_t pos = hp[(k >> sh) & 255u]++;
      nk[pos] = k;
      ni[pos] = ci[j];
    }
    UJ *tk = ck; ck = nk; nk = tk;
    uint32_t *ti = ci; ci = ni; ni = ti;
  });
  DO(n, dst[i] = (J)ci[i] + io);
  free(raw);
  R true;
}

AplStatus apl_op_grade(AplCtx *ctx, const AplArray *y, bool descending,
                       AplArray *out) {
  CHECK_RANK(y->rank > 0, "RANK ERROR: grade requires rank >= 1");
  CHECK_DOMAIN(y->elem != APL_C128 && y->elem != APL_BOX,
               "DOMAIN ERROR: grade requires ordered real, integer, or character elements");
  uint64_t n = y->extent[0];
  uint64_t ext[1] = {n};
  TRY(apl_alloc(ctx, APL_I64, 1, ext, out));
  if (n == 0) return APL_OK;
  int64_t *dst = PTR_I64(out);
  int64_t io = (int64_t)ctx->io;

#define APL_GRADE_RUN(T, asc_fn, desc_fn, load_expr) do { \
    T *_tmp = (T *)malloc((size_t)n * sizeof *_tmp); \
    if (!_tmp) { apl_release(out); return apl_set_err(ctx, APL_ERR_OOM, "WS FULL"); } \
    DO(n, _tmp[i] = (T){(load_expr), i}); \
    if (descending) desc_fn(_tmp, (size_t)n); else asc_fn(_tmp, (size_t)n); \
    DO(n, dst[i] = (int64_t)_tmp[i].idx + io); \
    free(_tmp); \
  } while (0)

  if (IS_VEC(y)) {
    /* Uiua/CBQN sorted-flag O(n) shortcut: already ascending -> identity iota! */
    if (!descending && HAS_FL(y, APL_FL_ASC)) {
      DO(n, dst[i] = (int64_t)i + io);
      SET_FL(out, APL_FL_ASC | APL_FL_SQUEEZED);
      out->owner->range_known = 1;
      out->owner->lo = io;
      out->owner->hi = io + (int64_t)n - 1;
      if (ctx) ctx->stats.sorted_hits++;
      return APL_OK;
    }
    if (y->elem == APL_F64) {
      if (!apl_grade_radix(y, descending, io, dst))
        APL_GRADE_RUN(AplGradeF64, apl_sort_f64_asc, apl_sort_f64_desc, apl_read_f64_at(y, APL_OFF(y, i)));
    } else if (y->elem == APL_BIG)
      APL_GRADE_RUN(AplGradeBig, apl_sort_big_asc, apl_sort_big_desc, AT_BIG(y, APL_OFF(y, i)));
    else if (y->elem == APL_BIGF)
      APL_GRADE_RUN(AplGradeBigF, apl_sort_bigf_asc, apl_sort_bigf_desc, AT_BIGF(y, APL_OFF(y, i)));
    else if (!apl_grade_count(y, descending, io, dst) &&
             !apl_grade_radix(y, descending, io, dst))
      APL_GRADE_RUN(AplGradeI64, apl_sort_i64_asc, apl_sort_i64_desc, apl_read_i64_at(y, APL_OFF(y, i)));
  } else {
    uint64_t row_len = y->count / n;
    AplGradeRow *tmp = (AplGradeRow *)malloc((size_t)n * sizeof *tmp);
    if (!tmp) { apl_release(out); return apl_set_err(ctx, APL_ERR_OOM, "WS FULL"); }
    DO(n, tmp[i] = (AplGradeRow){y, row_len, i});
    if (descending) apl_sort_row_desc(tmp, (size_t)n);
    else apl_sort_row_asc(tmp, (size_t)n);
    DO(n, dst[i] = (int64_t)tmp[i].idx + io);
    free(tmp);
  }
#undef APL_GRADE_RUN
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

/* A mixed vector is stored as boxes even for its simple scalar items. Do
 * not confuse representation with nesting when comparing an item from a
 * heterogeneous vector to a simple scalar from a homogeneous vector. */
static bool set_items_equal(const AplArray *a, int64_t oa, const AplArray *b, int64_t ob, double ct) {
  if (a->elem == APL_BOX && b->elem == APL_BOX) {
    const AplArray *u = &AT_BOX(a, oa), *v = &AT_BOX(b, ob);
    if (!apl_is_same_shape(u, v)) return false;
    if (!u->count) return (u->elem == APL_CHAR) == (v->elem == APL_CHAR);
    for (uint64_t i = 0; i < u->count; ++i)
      if (!set_items_equal(u, APL_OFF(u, i), v, APL_OFF(v,i), ct)) return false;
    return true;
  }
  if ((a->elem == APL_BOX) != (b->elem == APL_BOX)) {
    if (b->elem == APL_BOX) return set_items_equal(b, ob, a, oa, ct);
    const AplArray *v = &AT_BOX(a, oa);
    if (v->rank || !v->count || v->elem == APL_BOX) return false;
    return set_items_equal(v, v->origin, b, ob, ct);
  }
  /* Match for set membership treats negative and positive zero alike. */
  if (ct == 0.0 && (a->elem == APL_F64 || b->elem == APL_F64) &&
      a->elem <= APL_F64 && b->elem <= APL_F64)
    return apl_read_f64_at(a, oa) == apl_read_f64_at(b, ob);
  return apl_elems_equal(a, oa, b, ob, ct);
}

/* Compare major cells without materializing either cell. Two nonempty
 * arrays can be different signed-stride views of the same backing store. */
static bool same_major(const AplArray *a, uint64_t row_a,
                       const AplArray *b, uint64_t row_b, uint64_t items, double ct) {
  for (uint64_t k = 0; k < items; ++k) {
    int64_t oa = APL_OFF(a, row_a*items+k), ob = APL_OFF(b, row_b*items+k);
    if (!set_items_equal(a, oa, b, ob, ct)) return false;
  }
  return true;
}

/* Stable classification of exact integer and character major cells. The
 * hash only selects candidates, never decides equality. Keep indices in
 * the table, not full row copies. General tolerant equality is not an
 * equivalence relation, so it must compare *all* earlier rows instead. */
static AplStatus unique_mask(AplCtx *ctx, const AplArray *y, AplArray *mask) {
  uint64_t rows = y->rank ? y->extent[0] : 1;
  TRY(apl_alloc(ctx, APL_BOOL, 1, &rows, mask));
  if (!rows) return APL_OK;
  uint8_t *dst = PTR_BOOL(mask);
  uint64_t items = y->count/rows;
  if (!items) {
    memset(dst, 0, (size_t)rows); dst[0] = 1;
  } else if (rows >= 16 && (IS_INT(y->elem) || y->elem == APL_CHAR)) {
    size_t cap = 32;
    /* A mask is already live; don't build a table that exceeds the ordinary
     * per-array workspace budget, even for narrow/packed input. */
    while (rows > cap/2) {
      if (cap > SIZE_MAX / 2 / sizeof(uint64_t)) {
        apl_release(mask); return apl_set_err(ctx, APL_ERR_LIMIT, "WS FULL: unique index too large");
      }
      cap *= 2;
    }
    if (cap > APL_ARRAY_FAST_BYTES/sizeof(uint64_t) &&
        cap > apl_array_mem_limit_bytes()/sizeof(uint64_t)) {
      apl_release(mask); return apl_set_err(ctx, APL_ERR_LIMIT, "WS FULL: unique index too large");
    }
    uint64_t *slots = calloc(cap, sizeof(*slots));
    if (!slots) { apl_release(mask); return apl_set_err(ctx, APL_ERR_OOM, "WS FULL: unique index"); }
    for (uint64_t i = 0; i < rows; ++i) {
      uint64_t hash = 0;
      for (uint64_t k = 0; k < items; ++k)
        hash = apl_mix64(hash ^ (uint64_t)apl_read_i64_at(y, APL_OFF(y,i*items+k)));
      size_t pos = (size_t)hash & (cap-1);
      while (slots[pos] && !same_major(y, i, y, slots[pos]-1, items, ctx->ct))
        pos = (pos+1) & (cap-1);
      dst[i] = !slots[pos];
      if (dst[i]) slots[pos] = i+1;
    }
    free(slots);
  } else {
    for (uint64_t i = 0; i < rows; ++i) {
      uint64_t j = 0;
      while (j < i && !same_major(y, i, y, j, items, ctx->ct)) ++j;
      dst[i] = j == i;
    }
  }
  RANGE_BOOL(mask);
  return APL_OK;
}

AplStatus apl_op_unique(AplCtx *ctx, const AplArray *y, bool mask_only, AplArray *out) {
  if (mask_only) return unique_mask(ctx, y, out);
  AplArray mask;
  TRY(unique_mask(ctx, y, &mask));
  AplStatus st = apl_op_compress(ctx, &mask, y, 0, out);
  apl_release(&mask);
  return st;
}

/* Dyalog vector set operations are stable filters, not mathematical sets:
 * X∪Y keeps every item of X plus each item of Y that was absent from X
 * (including repeated new items in Y). X∩Y and X~Y filter X in place-order. */
AplStatus apl_op_set(AplCtx *ctx, uint8_t prim, const AplArray *x,
                     const AplArray *y, AplArray *out) {
  CHECK_RANK(x->rank <= 1 && (y->rank <= 1 || prim == APL_P_NOT),
             "RANK ERROR: set operation expects scalar/vector arguments");
  bool join = prim == APL_P_UNIQUE, exclude = prim != APL_P_INTERSECTION;
  const AplArray *src = join ? y : x, *domain = join ? x : y;
  AplArray mask;
  /* The exact homogeneous fast path uses the established index-of table.
   * For mixed boxed/simple data compare item descriptors instead; homogeneous
   * storage choices must not change whether a scalar item is found. */
  if ((IS_INT(src->elem) && IS_INT(domain->elem)) ||
      (src->elem == APL_CHAR && domain->elem == APL_CHAR)) {
    TRY(apl_op_member(ctx, src, domain, &mask));
    if (exclude) for (uint64_t i = 0; i < src->count; ++i) PTR_BOOL(&mask)[i] ^= 1;
  } else {
    TRY(apl_alloc(ctx, APL_BOOL, 1, &src->count, &mask));
    for (uint64_t i = 0; i < src->count; ++i) {
      uint64_t j = 0;
      int64_t ofs = APL_OFF(src, i);
      while (j < domain->count && !set_items_equal(src, ofs, domain, APL_OFF(domain,j), ctx->ct)) ++j;
      PTR_BOOL(&mask)[i] = (j < domain->count) != exclude;
    }
  }
  AplArray kept;
  AplStatus st = apl_op_compress(ctx, &mask, src, 0, &kept);
  apl_release(&mask);
  if (st != APL_OK) return st;
  if (kept.elem == APL_BOX) {
    st = apl_squeeze(ctx, &kept);
    if (st != APL_OK) { apl_release(&kept); return st; }
  }
  if (!join || !x->count) { *out = kept; return APL_OK; }
  if (!kept.count) st = apl_op_ravel(ctx, x, out);
  else st = apl_op_catenate(ctx, x, &kept, out);
  apl_release(&kept);
  return st;
}

/* Extended Count In: for equal positive ranks, count occurrences of each
 * left major cell among the right major cells. In the vector domain scalar
 * arguments count as singleton vectors. Other mixed ranks involve upstream
 * rank-extension rules; reject rather than silently flattening. */
AplStatus apl_op_count_in(AplCtx *ctx, const AplArray *x, const AplArray *y, AplArray *out) {
  CHECK_RANK(x->rank == y->rank || (x->rank <= 1 && y->rank <= 1),
             "RANK ERROR: Count In supports equal ranks or scalars/vectors");
  uint64_t nx = x->rank ? x->extent[0] : 1, ny = y->rank ? y->extent[0] : 1;
  TRY(apl_alloc(ctx, APL_I64, 1, &nx, out));
  if (!nx) return APL_OK;
  uint64_t items = x->count/nx;
  bool conform = true;
  for (uint8_t d = 1; d < x->rank; ++d)
    if (x->extent[d] != y->extent[d]) conform = false;
  /* Match distinguishes empty character cells from empty numeric cells. */
  if (!items && (x->elem == APL_CHAR) != (y->elem == APL_CHAR)) conform = false;
  int64_t *dst = PTR_I64(out);
  for (uint64_t i = 0; i < nx; ++i) {
    int64_t n = 0;
    if (conform) {
      if (!items) n = (int64_t)ny;
      else for (uint64_t j = 0; j < ny; ++j)
        n += same_major(x, i, y, j, items, ctx->ct);
    }
    dst[i] = n;
  }
  RANGE_SET(out, 0, (int64_t)ny);
  return APL_OK;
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
    DO(y->count, dst[i] = miss);
    out->owner->range_known = 1;
    out->owner->lo = miss;
    out->owner->hi = miss;
    return APL_OK;
  }

  /* Disjoint char vs numeric domains can never match. */
  if ((x->elem == APL_CHAR) != (y->elem == APL_CHAR) &&
      x->elem != APL_BOX && y->elem != APL_BOX) {
    DO(y->count, dst[i] = miss);
    out->owner->range_known = 1;
    out->owner->lo = miss;
    out->owner->hi = miss;
    return APL_OK;
  }

  /* General fallback for nested boxes, complex, bignums, or tolerant F64 ⎕CT > 0. */
  bool exact_fast =
      (IS_INT(x->elem) || x->elem == APL_CHAR || (x->elem == APL_F64 && ctx->ct == 0.0)) &&
      (IS_INT(y->elem) || y->elem == APL_CHAR || (y->elem == APL_F64 && ctx->ct == 0.0));
  if (!exact_fast) {
    DO(y->count, {
      int64_t oy = APL_OFF(y, i);
      int64_t found = miss;
      DOK(j, nx, {
        if (apl_elems_equal(x, APL_OFF(x, j), y, oy, ctx->ct)) {
          found = (int64_t)j + io;
          break;
        }
      });
      dst[i] = found;
    });
    out->owner->range_known = 1;
    out->owner->lo = io;
    out->owner->hi = miss;
    return APL_OK;
  }

  /* Uiua/CBQN sorted-flag O(log n) binary search for sorted integer X (zero hash table)! */
  if (HAS_FL(x, APL_FL_ASC) && IS_INT(x->elem) && IS_INT(y->elem) && nx >= 16) {
    DO(y->count, {
      int64_t target = apl_read_i64_at(y, APL_OFF(y, i));
      uint64_t lo = 0, hi = nx;
      while (lo < hi) {
        uint64_t mid = lo + ((hi - lo) >> 1);
        if (apl_read_i64_at(x, APL_OFF(x, mid)) < target) lo = mid + 1;
        else hi = mid;
      }
      dst[i] = (lo < nx && apl_read_i64_at(x, APL_OFF(x, lo)) == target)
             ? ((int64_t)lo + io) : miss;
    });
    out->owner->range_known = 1;
    out->owner->lo = io;
    out->owner->hi = miss;
    if (ctx) ctx->stats.sorted_hits++;
    return APL_OK;
  }

  /* Integer/char-exact mode when neither operand is F64; otherwise canonical
   * double bits (ct == 0) so 3 and 3.0 match identically. */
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

static void put_utf8_cp(FILE *out, uint32_t cp) {
  if (cp < 0x80) {
    fputc((int)cp, out);
  } else if (cp < 0x800) {
    fputc((int)(0xC0 | (cp >> 6)), out);
    fputc((int)(0x80 | (cp & 0x3F)), out);
  } else if (cp < 0x10000) {
    fputc((int)(0xE0 | (cp >> 12)), out);
    fputc((int)(0x80 | ((cp >> 6) & 0x3F)), out);
    fputc((int)(0x80 | (cp & 0x3F)), out);
  } else {
    fputc((int)(0xF0 | (cp >> 18)), out);
    fputc((int)(0x80 | ((cp >> 12) & 0x3F)), out);
    fputc((int)(0x80 | ((cp >> 6) & 0x3F)), out);
    fputc((int)(0x80 | (cp & 0x3F)), out);
  }
}

static void print_f64_val(FILE *out, double v) {
  if (v == 0.0 && signbit(v)) fputs("¯0", out);
  else if (v < 0.0) fprintf(out, "¯%.10g", -v);
  else fprintf(out, "%.10g", v);
}

static void print_compact_array(FILE *out, const AplArray *a);

static void print_elem(FILE *out, const AplArray *a, int64_t off) {
  if (a->elem == APL_CHAR) {
    uint32_t cp = 0; memcpy(&cp, a->owner->data + off, 4);
    put_utf8_cp(out, cp);
  } else if (a->elem == APL_F64) {
    print_f64_val(out, apl_read_f64_at(a, off));
  } else if (a->elem == APL_C128) {
    AplC128 c = apl_read_c128_at(a, off);
    print_f64_val(out, c.re);
    if (c.im != 0.0) {
      fputc('J', out);
      print_f64_val(out, c.im);
    }
  } else if (a->elem == APL_BIG) {
    apl_big_print(out, AT_BIG(a, off));
  } else if (a->elem == APL_BIGF) {
    apl_bigf_print(out, AT_BIGF(a, off));
  } else if (a->elem == APL_BOX) {
    const AplArray *inner = (const AplArray *)(a->owner->data + off);
    fputc('[', out);
    print_compact_array(out, inner);
    fputc(']', out);
  } else {
    int64_t v = apl_read_i64_at(a, off);
    if (v < 0) fprintf(out, "¯%llu", (unsigned long long)(-(uint64_t)v));
    else fprintf(out, "%lld", (long long)v);
  }
}

static void print_compact_array(FILE *out, const AplArray *a) {
  if (a->count == 0) {
    fputs(a->elem == APL_CHAR ? "''" : "⍬", out);
    return;
  }
  if (a->elem == APL_CHAR) {
    DO(a->count, print_elem(out, a, APL_OFF(a, i)));
    return;
  }
  DO(a->count, {
    if (i > 0) fputc(' ', out);
    print_elem(out, a, APL_OFF(a, i));
  });
}

/* Measure UTF-8 visual width of a string for Unicode box drawing. */
static size_t box_utf8_cols(const char *s) {
  size_t c = 0;
  for (; *s; ++s) if (((unsigned char)*s & 0xC0) != 0x80) c++;
  return c;
}

static void print_boxed_1d(FILE *out, const AplArray *a) {
  uint64_t n = a->count;
  char **cells = (char **)calloc((size_t)n, sizeof(char *));
  size_t *widths = (size_t *)calloc((size_t)n, sizeof(size_t));
  if (!cells || !widths) { free(cells); free(widths); return; }
  DO(n, {
    const AplArray *inner = (const AplArray *)(a->owner->data + APL_OFF(a, i));
#ifdef _WIN32
    FILE *mf = tmpfile();
    if (mf) {
      print_compact_array(mf, inner);
      long sz = ftell(mf);
      if (sz > 0) {
        cells[i] = (char *)malloc((size_t)sz + 1u);
        if (cells[i]) {
          rewind(mf);
          size_t rd = fread(cells[i], 1, (size_t)sz, mf);
          cells[i][rd] = 0;
        }
      }
      fclose(mf);
    }
#else
    size_t sz = 0;
    FILE *mf = open_memstream(&cells[i], &sz);
    if (mf) {
      print_compact_array(mf, inner);
      fclose(mf);
    }
#endif
    widths[i] = cells[i] ? box_utf8_cols(cells[i]) : 0;
    if (widths[i] == 0) widths[i] = 1;
  });
  /* Top border: ┌───┬───┐ */
  fputs("┌", out);
  DO(n, {
    if (i > 0) fputs("┬", out);
    DOK(k, widths[i] + 2, fputs("─", out));
  });
  fputs("┐\n│", out);
  DO(n, {
    if (i > 0) fputs("│", out);
    fputc(' ', out);
    if (cells[i]) fputs(cells[i], out);
    size_t w = cells[i] ? box_utf8_cols(cells[i]) : 0;
    DOK(k, widths[i] - w + 1, fputc(' ', out));
  });
  fputs("│\n└", out);
  DO(n, {
    if (i > 0) fputs("┴", out);
    DOK(k, widths[i] + 2, fputs("─", out));
  });
  fputs("┘\n", out);
  DO(n, free(cells[i]));
  free(cells);
  free(widths);
}

void apl_print(FILE *out, const AplArray *a) {
  if (a->count == 0) {
    fputc('\n', out);
    return;
  }
  if (a->elem == APL_BOX && a->rank <= 1) {
    print_boxed_1d(out, a);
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
  bool is_char = (a->elem == APL_CHAR);
  DOK(r, rows, {
    if (a->rank >= 3 && r > 0 && (r % plane) == 0) fputc('\n', out);
    DOK(c, cols, {
      if (c > 0 && !is_char) fputc(' ', out);
      print_elem(out, a, APL_OFF(a, r * cols + c));
    });
    fputc('\n', out);
  });
}
