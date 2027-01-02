/* Opt-in VPlan-lite counted-loop vectorizer over contiguous memory.
 *
 * Architecture: clean plan/execute split in four phases:
 *   1. Discovery & Legality (air_vp_analyze_loop):
 *      Matches natural counted loops (canonical, rotated, and if-converted
 *      1- or 2-sided diamonds), collects every memory access, and proves
 *      pairwise non-aliasing via air_aa_access_disjoint(). Unproven pairs
 *      are queued for the preheader runtime overlap guard.
 *   2. Recipe Construction (air_vp_build_recipes):
 *      Lowers the loop body into an explicit flat list of AirVpRecipe
 *      operations: fills, copies, bitwise/lane arithmetic, mixed-width
 *      widening/narrowing maps, multi-statement expression DAGs and
 *      multiple stores, conditional stores via if-conversion (CMP +
 *      AND/ANDN/OR blend), reductions (including ADDW32 and MADDW),
 *      any/all mask reductions, and early-exit searches.
 *   3. Per-Target Cost Model & VF/UF Selection (air_vp_select_vf_uf):
 *      Evaluates candidate (vec_bytes, VF, UF) pairs against a per-target
 *      throughput model (x86-64 Zen4/Agner costs for SSE2/SSE4.1/AVX2,
 *      AArch64 NEON, Wasm SIMD128), respecting per-loop and per-function
 *      code-size budgets and rejecting unprofitable candidates.
 *   4. Execution (air_vp_execute):
 *      Mechanically emits guard -> [init] -> vec -> [cont] -> [fold] blocks
 *      and wires them into a cloned AirFunction (inserting before header
 *      when call/switch-free, or appending at function end to preserve
 *      borrowed call/switch tables when calls/switches live outside the
 *      loop).
 */
#pragma once
#include "small_fill.h"
#include "block_vectorize.h"
#include "air.h"
#include "block_aa.h"
#include "block_loop_info.h"
#include "cpu.h"
#include "x64_scale.h"
#include <stdio.h>
#include <stdlib.h>

enum {
  AIR_CV_MAX_BODY = 128,
  AIR_CV_MAX_FUNCTION = 32768,
  AIR_CV_MAX_NEW_VALUES = 4096,
  AIR_CV_MIN_CHUNKS = 2,
  AIR_CV_UNROLL = 4,

  AIR_VP_MAX_BLOCKS = 2048,
  AIR_VP_MAX_LOOP_BLKS = 10,
  AIR_VP_MAX_ACCESSES = 16,
  AIR_VP_MAX_RT_CHECKS = 24,
  AIR_VP_MAX_BCASTS = 16,
  AIR_VP_MAX_TEMPS = 16,
  AIR_VP_MAX_REDS = 4,
  AIR_VP_MAX_RECIPES = 32,
  AIR_VP_MAX_LOCAL_SLOTS = 16
};

typedef struct {
  unsigned unroll;           /* Max independent chunks per vector iteration. */
  unsigned max_new_values;   /* Reject one transform that grows the IR more. */
  unsigned max_loops;        /* Vectorize at most this many loops per function. */
  unsigned max_total_values; /* Per-function code-growth budget. */
} AirCvPolicy;

/* ---------------------------------------------------------------------------
 * Per-target cost & capability model
 *
 * Throughput numbers are in quarter-cycles (4 = 1 cycle), matching the Agner
 * Fog Zen 4 scale in src/sched.c (docs/air-sched-model.md). Vector costs
 * reflect AIR's actual memory-form lowering (unaligned loads + vector op +
 * unaligned store + address updates).
 * ------------------------------------------------------------------------- */
typedef struct {
  AirTarget target;
  unsigned features;
  unsigned max_vec_bytes;
  int is_x64;
  int has_avx512f;
  int has_avx2;
  int has_sse41;
  int has_mul32;
  int has_lane_ops;
  int has_ifconv_cmp;
  int has_cmp_mask;
  int has_neon_mask;
  int has_hreduce;
  unsigned sc_load, sc_store, sc_alu, sc_shift, sc_mul, sc_cmp, sc_sel, sc_branch, sc_loop;
  unsigned vec_fill, vec_bin, vec_lane, vec_mul, vec_shift, vec_min_emul;
  unsigned vec_widen, vec_narrow, vec_cmp, vec_movemask, vec_andn;
  unsigned vec_loop_ovh, guard_base, guard_pair;
} AirVpTargetModel;

static AirVpTargetModel air_vp_target_model(AirTarget target, unsigned features) {
  AirVpTargetModel m = {0};
  AirTargetSimdCaps caps = air_target_simd_caps_from_cpu(target, features);
  m.target = target;
  m.features = features;
  m.is_x64 = caps.has_cmp_mask;
  m.has_sse41 = caps.has_sse41;
  m.has_avx2 = caps.max_vec_bytes >= 32u;
  m.has_avx512f = caps.max_vec_bytes >= 64u;
  m.max_vec_bytes = caps.max_vec_bytes ? (unsigned)caps.max_vec_bytes : 16u;
  m.has_lane_ops = caps.has_lane_ops;
  m.has_ifconv_cmp = caps.has_ifconv_cmp;
  m.has_cmp_mask = caps.has_cmp_mask;
  m.has_neon_mask = caps.has_neon_mask;
  m.has_hreduce = caps.has_hreduce;
  m.has_mul32 = caps.has_mul32;
  if (caps.has_cmp_mask) {
    m.sc_load = 2; m.sc_store = 2; m.sc_alu = 1; m.sc_shift = 2;
    m.sc_mul = 4; m.sc_cmp = 2; m.sc_sel = 2; m.sc_branch = 4; m.sc_loop = 4;
    m.vec_fill = 8; m.vec_bin = 10; m.vec_lane = 10; m.vec_mul = 12;
    m.vec_shift = 10; m.vec_min_emul = m.has_sse41 ? 10 : 28;
    m.vec_widen = 12; m.vec_narrow = 14; m.vec_cmp = 10;
    m.vec_movemask = 6; m.vec_andn = 10;
    m.vec_loop_ovh = 4; m.guard_base = 32; m.guard_pair = 16;
  } else if (caps.has_neon_mask) {
    m.sc_load = 2; m.sc_store = 2; m.sc_alu = 2; m.sc_shift = 2;
    m.sc_mul = 4; m.sc_cmp = 2; m.sc_sel = 2; m.sc_branch = 4; m.sc_loop = 5;
    m.vec_fill = 8; m.vec_bin = 10; m.vec_lane = 10; m.vec_mul = 12;
    m.vec_shift = 12; m.vec_min_emul = 10;
    m.vec_widen = 12; m.vec_narrow = 12; m.vec_cmp = 10;
    m.vec_movemask = 8; m.vec_andn = 10;
    m.vec_loop_ovh = 5; m.guard_base = 32; m.guard_pair = 16;
  } else {
    /* Wasm SIMD128 */
    m.sc_load = 4; m.sc_store = 4; m.sc_alu = 2; m.sc_shift = 2;
    m.sc_mul = 4; m.sc_cmp = 3; m.sc_sel = 3; m.sc_branch = 5; m.sc_loop = 6;
    m.vec_fill = 10; m.vec_bin = 12; m.vec_lane = 12; m.vec_mul = 14;
    m.vec_shift = 14; m.vec_min_emul = 12;
    m.vec_widen = 14; m.vec_narrow = 16; m.vec_cmp = 12;
    m.vec_movemask = 10; m.vec_andn = 12;
    m.vec_loop_ovh = 6; m.guard_base = 36; m.guard_pair = 18;
  }
  return m;
}

/* ---------------------------------------------------------------------------
 * VPlan-lite IR
 * ------------------------------------------------------------------------- */
typedef enum {
  AIR_VPO_NONE = 0,
  AIR_VPO_MEM,   /* base[access] + i*width + u*vf*width */
  AIR_VPO_BCAST, /* private scratch broadcast slot */
  AIR_VPO_TEMP,  /* private per-chunk temporary vector slot */
  AIR_VPO_IV,    /* descending packed unsigned induction lanes */
  AIR_VPO_ACC    /* private per-unroll reduction accumulator slot */
} AirVpOpndKind;

typedef struct {
  AirVpOpndKind kind;
  unsigned idx;
} AirVpOpnd;

typedef enum {
  AIR_VPR_FILL = 0,
  AIR_VPR_COPY,
  AIR_VPR_BIN,
  AIR_VPR_WIDEN,
  AIR_VPR_NARROW,
  AIR_VPR_CMP,
  AIR_VPR_REDUCE,
  AIR_VPR_MASK,
  AIR_VPR_SEARCH,
  AIR_VPR_SPLAT_LOAD,
  AIR_VPR_I2F,
  AIR_VPR_FMA /* Explicit fused operation with producer nontrapping witness */
} AirVpRecipeKind;

typedef struct {
  unsigned base_id;    /* Cloneable base pointer expression in f. */
  unsigned width;      /* Element byte width: 1, 2, 4, or 8. */
  int is_signed;       /* Load sign-extension bit. */
  int is_store;        /* 1 for store, 0 for load. */
  int cond_only;       /* 1 if only touched inside a 1-sided conditional arm. */
  int is_inv_vec;      /* 1 = loop-invariant 16-byte vector address (base_id). */
  int is_scalar_splat; /* 1 = per-iteration scalar load splatted across lanes. */
  uint32_t type_tag;   /* Source type class from load/store imm. */
  int frame_clean;     /* 1 if non-escaping local stack frame base. */
  int non_frame;       /* 1 if provably derived from caller/global root only. */
  AirAaAccess aa;      /* Folded AirAaAccess for air_aa_access_disjoint(). */
} AirVpAccess;

typedef struct {
  unsigned write_acc;
  unsigned other_acc;
} AirVpRtCheck;

typedef struct {
  unsigned val_id;      /* Cloneable value id in f, or UINT_MAX for imm_val. */
  uint64_t imm_val;     /* Used when val_id == UINT_MAX. */
  unsigned width;       /* Lane width in bytes. */
  int is_shift_count;   /* Store once into low 64 bits (packed shift count). */
  int xor_signbit;      /* XOR value with (1 << (width*8 - 1)) in init. */
  int is_float;         /* 1 for AIR_F32 / AIR_F64 runtime scalar broadcast. */
  int clamp_max;        /* 1 to clamp unsigned scalar to (1<<(width*8))-1 in init. */
  int64_t scratch_off;  /* Offset from plan->scratch, assigned before execute. */
} AirVpBcast;

typedef struct {
  unsigned acc_slot;    /* Scalar AirVar slot for the reduction accumulator. */
  unsigned width;       /* Element width in bytes. */
  int lane;             /* AirVecLaneOp (XOR, ADD, MIN_*, MAX_*, ADDW32, MADDW). */
  int is_signed;
  int widen_sum;        /* 32-bit unsigned -> 64-bit lanes (ADDW32). */
  int wrap32_sum;       /* Restore the low 32 bits with the scalar extension. */
  int madd;             /* 16-bit masked dot product (PMADDWD). */
  int64_t scratch_off;  /* Base offset from plan->scratch. */
  unsigned bytes_total; /* Total scratch bytes for this accumulator. */
} AirVpRed;

typedef struct {
  AirVpRecipeKind kind;
  AirVpOpnd dst, lhs, rhs;
  unsigned width;       /* Operating lane width (for WIDEN/NARROW: dst_w). */
  unsigned src_width;   /* Source width for WIDEN/NARROW and widening REDUCE. */
  int is_signed;        /* For WIDEN (SEXT vs ZEXT) or REDUCE. */
  int lane;             /* AirVecLaneOp, or -1 for AIR_V128_BIN_MEM. */
  AirVecBitOp bit;      /* Bitwise op when lane < 0. */
  unsigned cmp_aux;     /* For AIR_VPR_CMP: 0..9. */
  int mask_any, mask_ne, mask_count, mask_wrap32;
  unsigned search_flip;
  unsigned acc_slot;    /* For MASK. */
  union {
    struct { unsigned eq_expr, eq_load; }; /* MASK/SEARCH */
    AirVpOpnd addend; /* FMA only; avoid growing every recipe */
  };
  unsigned eq_key; /* MASK/SEARCH */
  int const_mul32;     /* Fixed low-dword multiply, eligible for SSE2 emulation. */
} AirVpRecipe;

typedef struct {
  /* Loop CFG structure */
  unsigned head, body, latch, pre, index;
  unsigned then_blk, else_blk, merge_blk; /* UINT_MAX when absent. */
  int has_if_conv;     /* 1 = 1-sided, 2 = 2-sided diamond. */
  int cond_invert;     /* 1 when then_blk is the false/fallthrough arm. */
  int is_search;       /* 1 for early-exit search loop. */
  int is_countdown;    /* 1 for post-tested `do { ... } while (--n)` pointer loop. */
  int iv_only;         /* pure word induction expression; resident trial only */
  int reverse_index;   /* Pre-tested --n followed by base[n]. */
  int columns;         /* Four interleaved byte sums, count is in bytes. */
  unsigned column_slot[4];
  int ptr_backward;    /* 1 for `*--p` backward pointer stride in countdown loop. */
  unsigned ptr_slot;   /* Pointer IV AirVar slot in countdown loop. */
  unsigned loop_exit;  /* Post-loop exit block (taken when countdown hits 0). */
  int signed_header;   /* Header predicate is signed (< or >=). */
  int iv_narrow_sign;  /* 0 = 64-bit, 1 = 32-bit signed wrap, 2 = 32-bit unsigned. */
  unsigned limit_id;   /* Cloneable header limit expression. */
  int limit_is_const;  /* 1 when exclusive limit is const_trip (e.g., i <= C -> C+1). */
  int limit_inclusive; /* 1 when runtime limit is inclusive (trip = limit + 1). */
  int has_start;       /* 1 when IV starts at runtime `start_id` (not constant 0). */
  int direct_fill;     /* Constant single-range fill uses one local SIMD splat, no frame. */
  unsigned start_id;   /* Cloneable initial IV value when has_start == 1. */
  int has_const_trip;
  uint64_t const_trip;
  unsigned members[AIR_VP_MAX_LOOP_BLKS];
  unsigned nmembers;

  /* Accesses & alias-proved runtime checks */
  AirVpAccess accesses[AIR_VP_MAX_ACCESSES];
  unsigned naccesses;
  AirVpRtCheck rt_checks[AIR_VP_MAX_RT_CHECKS];
  unsigned nrt_checks;
  unsigned aa_elided;  /* Count of overlap checks proved disjoint by AirAA. */
  unsigned max_width;  /* Max element width across all accesses/recipes. */
  unsigned min_width;  /* Min element width across all accesses/recipes. */
  unsigned unroll_lanes; /* 1 = unit-stride; 2 or 4 = hand-unrolled contiguous lanes per iter. */

  /* Broadcasts, scratch temps, reductions, recipes */
  AirVpBcast bcasts[AIR_VP_MAX_BCASTS];
  unsigned nbcasts;
  unsigned ntemps;
  int64_t temp_off[AIR_VP_MAX_TEMPS];
  AirVpRed reds[AIR_VP_MAX_REDS];
  unsigned nreds;
  AirVpRecipe recipes[AIR_VP_MAX_RECIPES];
  unsigned nrecipes;
  /* Base roots already written by an emitted recipe. A later recipe reading
   * memory with one of these roots could observe the stored value while the
   * scalar value it stands for was loaded before the store, so it is rejected.
   * Roots are compared with air_vp_same_root() against `fn`. */
  const AirFunction *fn;
  unsigned written_base[AIR_VP_MAX_ACCESSES];
  unsigned nwritten;

  /* Scalar body cost estimate (quarter-cycles per scalar iteration) */
  unsigned scalar_iter_cost;

  /* Selected vectorization parameters (filled by cost model) */
  unsigned vector_bytes; /* 16 or 32 */
  int wide;              /* vector_bytes == 32 */
  unsigned vf;           /* Logical elements per vector chunk (vector_bytes / max_width) */
  unsigned uf;           /* Unroll factor (chunks per vector iteration) */
  unsigned step;         /* vf * uf */
  unsigned min_trip;     /* Runtime guard minimum trip count */
  int is_x64;            /* x86-64 target (allows AIR_X64_V128/V256 ops) */
  int is_a64;            /* AArch64 NEON target (register-SSA AIR_SVEC 16B) */
  int is_wasm;           /* Wasm32/64 target (memory-form V128 ops, no NEON RR) */
  int hreduce;           /* Horizontal vector fold supported */
  int sse2_const_mul;    /* SSE2-only planning: expand inexpensive constants. */
  int sse41;             /* SSE4.1 available */
  int needs_scratch;
  unsigned scratch_bytes;
  int64_t scratch;
  int64_t fold_off;      /* 32-byte horizontal fold buffer offset from scratch */
  int64_t mask_tmp_off;  /* Scratch for MASK/SEARCH compare result */
  unsigned max_new_values;
  unsigned est_new_values;
  uint64_t scalar_cost;
  uint64_t vec_cost;
  int append_mode;       /* 1 = append new blocks at end (preserves call/switch tables) */
  int append_trampoline; /* 1 = append mode with JNZ fallthrough pre->head via trampoline */
  const char *reject_reason;
} AirVpPlan;

static inline int air_cv_reject_trace_on(void) {
  static int enabled = -1;
  if (enabled < 0) enabled = getenv("AIR_CV_REJECT_TRACE") != NULL;
  return enabled;
}

static inline int air_cv_trace_on(void) {
  static int enabled = -1;
  if (enabled < 0) enabled = getenv("AIR_CV_TRACE") != NULL;
  return enabled;
}

static int air_vp_in_loop(const AirVpPlan *p, unsigned blk) {
  for (unsigned i = 0; i < p->nmembers; ++i)
    if (p->members[i] == blk) return 1;
  return 0;
}

/* ---------------------------------------------------------------------------
 * Arbitrary-nb CFG & natural-loop discovery backed by shared AirFlow + AirLoopInfo
 * ------------------------------------------------------------------------- */
typedef struct {
  unsigned nb;
  AirFlow flow;
  AirLoopInfo li;
} AirVpCfg;

static void air_vp_cfg_dispose(AirVpCfg *c) {
  air_loop_info_free(&c->li);
  air_flow_free(&c->flow);
  *c = (AirVpCfg){0};
}

static int air_vp_cfg_build(const AirFunction *f, AirVpCfg *c) {
  *c = (AirVpCfg){0};
  if (!f->nb || f->nb > AIR_VP_MAX_BLOCKS) return 0;
  for (unsigned k = 0; k < f->nb; ++k)
    if (f->block[k].exit == AIR_JMPI) return 0;
  if (!air_flow_build(f, &c->flow, NULL, 0) || !air_flow_index(&c->flow) ||
      !air_loop_info_build(f, &c->flow, &c->li)) {
    air_vp_cfg_dispose(c);
    return 0;
  }
  c->nb = f->nb;
  return 1;
}

/* Collect up to `cap` unique predecessors of block `blk`. Returns total unique
 * count (capped at cap + 1 so caller can detect overflow). */
static unsigned air_vp_cfg_preds(const AirVpCfg *c, unsigned blk,
                                 unsigned *out, unsigned cap) {
  unsigned n = 0;
  if (blk >= c->flow.n) return 0;
  for (unsigned i = c->flow.roff[blk]; i < c->flow.roff[blk + 1]; ++i) {
    unsigned p = c->flow.from[i];
    int dup = 0;
    for (unsigned j = 0; j < n && j < cap; ++j)
      if (out[j] == p) { dup = 1; break; }
    if (dup) continue;
    if (n < cap) out[n] = p;
    n++;
    if (n > cap) return n;
  }
  return n;
}

static int air_vp_cfg_pred_is1(const AirVpCfg *c, unsigned blk, unsigned a) {
  unsigned ps[2];
  return air_vp_cfg_preds(c, blk, ps, 2) == 1 && ps[0] == a;
}

static int air_vp_cfg_pred_is2(const AirVpCfg *c, unsigned blk,
                               unsigned a, unsigned b) {
  unsigned ps[3];
  if (a == b) return air_vp_cfg_pred_is1(c, blk, a);
  return air_vp_cfg_preds(c, blk, ps, 3) == 2 &&
         ((ps[0] == a && ps[1] == b) || (ps[0] == b && ps[1] == a));
}

/* O(1) exact dominance check via shared Lengauer-Tarjan AirFlow index. */
static int air_vp_cfg_dominates(const AirVpCfg *c, const AirFunction *f,
                                unsigned dom, unsigned node) {
  (void)f;
  return air_flow_dominates(&c->flow, dom, node);
}

/* Compute natural loop members for backedge `latch -> head`. Returns 0 if
 * loop exceeds AIR_VP_MAX_LOOP_BLKS or `head` does not dominate `latch`. */
static int air_vp_cfg_natural_loop(const AirVpCfg *c, const AirFunction *f,
                                   unsigned head, unsigned latch,
                                   unsigned *members, unsigned *nmembers_out) {
  (void)f;
  if (!air_flow_dominates(&c->flow, head, latch)) return 0;
  /* Fast path: single-latch loop already collected in shared AirLoopInfo. */
  if (c->li.is_header && head < c->li.nb && c->li.is_header[head]) {
    int32_t lid = air_loop_of(&c->li, head);
    if (lid >= 0) {
      const AirLoop *lp = &c->li.loops[lid];
      if (lp->header == head && lp->single_latch &&
          c->li.latches[lp->latch_off] == latch) {
        if (lp->block_cnt > AIR_VP_MAX_LOOP_BLKS) return 0;
        memcpy(members, c->li.blocks + lp->block_off,
               (size_t)lp->block_cnt * sizeof *members);
        *nmembers_out = lp->block_cnt;
        return 1;
      }
    }
  }
  unsigned n = 0;
  members[n++] = head;
  if (latch != head) members[n++] = latch;
  unsigned q[AIR_VP_MAX_LOOP_BLKS];
  unsigned qh = 0, qt = 0;
  if (latch != head) q[qt++] = latch;
  while (qh < qt) {
    unsigned u = q[qh++];
    for (unsigned i = c->flow.roff[u]; i < c->flow.roff[u + 1]; ++i) {
      unsigned pr = c->flow.from[i];
      int seen = 0;
      for (unsigned j = 0; j < n; ++j)
        if (members[j] == pr) { seen = 1; break; }
      if (seen) continue;
      if (pr == 0 && head != 0) return 0;
      if (n >= AIR_VP_MAX_LOOP_BLKS) return 0;
      members[n++] = pr;
      q[qt++] = pr;
    }
  }
  *nmembers_out = n;
  return 1;
}

/* ---------------------------------------------------------------------------
 * Basic IR value inspection & cloning helpers
 * ------------------------------------------------------------------------- */
static int air_cv_width(const AirValue *v) {
  return v->op == AIR_IMM && air_int_width(v->type) >= 32;
}

[[maybe_unused]]
static int air_cv_imm(const AirFunction *f, unsigned id, uint64_t imm) {
  const AirValue *v = &f->v[id];
  return air_cv_width(v) && v->imm == imm;
}

static unsigned air_cv_core(const AirFunction *f, unsigned id) {
  for (unsigned k = 0; k < 8; ++k) {
    const AirValue *v = &f->v[id];
    if (v->op == AIR_SEXT || v->op == AIR_ZEXT || v->op == AIR_COPY) {
      id = v->a;
      continue;
    }
    break;
  }
  return id;
}

/* Evaluate a pure constant integer expression (unfolded C constants like
 * `1 << (14 - 2)` before air_optimize runs). */
static int air_vp_eval_const_rec(const AirFunction *f, unsigned id,
                                 uint64_t *imm, unsigned depth) {
  if (depth > 8 || id >= f->nv) return 0;
  const AirValue *v = &f->v[id];
  unsigned bits = air_int_width(v->type);
  if ((!bits && v->type != AIR_BOOL) || v->symbol_kind) return 0;
  uint64_t result;
  switch (v->op) {
  case AIR_IMM:
    result = v->imm;
    break;
  case AIR_COPY: case AIR_ZEXT: case AIR_SEXT: {
    uint64_t a;
    if (!air_vp_eval_const_rec(f, v->a, &a, depth + 1) ||
        !air_eval_un(v->op, v->aux, a, &result)) return 0;
    break;
  }
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_AND: case AIR_OR: case AIR_XOR:
  case AIR_SHL: case AIR_SHR: case AIR_SAR: {
    uint64_t a, b;
    if (!air_vp_eval_const_rec(f, v->a, &a, depth + 1) ||
        !air_vp_eval_const_rec(f, v->b, &b, depth + 1) ||
        !air_eval_bin_width(v->op, bits, a, b, 0, &result)) return 0;
    break;
  }
  default:
    return 0;
  }
  /* Canonicalize at every producer, not just at the root. A wrapped U32
   * value may feed an extension or right shift in a folded loop bound. */
  if (bits && bits < 64u) {
    uint64_t mask = air_width_mask(bits);
    result &= mask;
    if (air_int_signed(v->type) && (result & (UINT64_C(1) << (bits - 1u))))
      result |= ~mask;
  } else if (v->type == AIR_BOOL) {
    if (result > 1u) return 0;
  }
  *imm = result;
  return 1;
}

static int air_cv_const(const AirFunction *f, unsigned id, uint64_t *imm) {
  return air_vp_eval_const_rec(f, id, imm, 0);
}

static int air_cv_is_index(const AirFunction *f, unsigned id, unsigned index) {
  id = air_cv_core(f, id);
  const AirValue *v = &f->v[id];
  return v->op == AIR_VGET && v->imm == index;
}

[[maybe_unused]]
static unsigned air_cv_block_of(const AirFunction *f, unsigned id) {
  for (unsigned k = 0; k < f->nb; ++k)
    if (id >= f->block[k].start && id < f->block[k].end) return k;
  return UINT_MAX;
}

static int air_vp_slot_written_in_loop(const AirFunction *f, const AirVpPlan *p,
                                       unsigned slot) {
  for (unsigned mi = 0; mi < p->nmembers; ++mi) {
    const AirBlock *b = &f->block[p->members[mi]];
    for (unsigned i = b->start; i < b->end; ++i)
      if (f->v[i].op == AIR_VSET && f->v[i].imm == slot) return 1;
  }
  return 0;
}

/* True iff frame range [off, off+width) never has its address taken/escaped
 * anywhere in `f` AND is never written inside `p->members`. */
static int air_vp_frame_slot_invariant(const AirFunction *f, const AirVpPlan *p,
                                       int64_t off, unsigned width) {
  AirFrameRange r = {off, width, 1};
  for (unsigned k = 0; k < f->nb; ++k) {
    const AirBlock *b = &f->block[k];
    int in_loop = air_vp_in_loop(p, k);
    for (unsigned i = b->start; i < b->end; ++i) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_FRAME_ADDR || v->op == AIR_COPY || v->op == AIR_NOP)
        continue;
      if (v->op == AIR_LOAD || v->op == AIR_STORE) {
        int64_t fo;
        if (air_aa_frame_offset(f, v->a, &fo)) {
          AirFrameRange o = {fo, (unsigned)v->aux & 15u, 1};
          if (air_aa_ranges_overlap(r, o) && v->op == AIR_STORE && in_loop)
            return 0;
        }
        if (v->op == AIR_STORE && air_aa_frame_offset(f, v->b, &fo) &&
            air_aa_ranges_overlap(r, (AirFrameRange){fo, 1, 1}))
          return 0;
        continue;
      }
      if ((v->op == AIR_V128_LANE_MEM || v->op == AIR_V256_LANE_MEM) &&
          (air_lane_mem_kind((unsigned)v->aux)) == AIR_LANE_SPLAT)
        continue;
      if (v->op == AIR_CALL) {
        const AirCall *c = &f->calls[v->aux];
        int64_t fo;
        if ((!c->is_short && air_aa_frame_offset(f, v->a, &fo) &&
             air_aa_ranges_overlap(r, (AirFrameRange){fo, 1, 1})) ||
            (c->has_vargc_val && air_aa_frame_offset(f, c->vargc_val, &fo) &&
             air_aa_ranges_overlap(r, (AirFrameRange){fo, 1, 1})))
          return 0;
        for (unsigned j = 0; j < c->nargs; ++j)
          if (air_aa_frame_offset(f, f->call_args[c->arg_start + j].val, &fo) &&
              air_aa_ranges_overlap(r, (AirFrameRange){fo, 1, 1}))
            return 0;
        continue;
      }
      int ar = air_mode_arity(v->op, v->aux);
      int64_t fo;
      if ((ar >= 1 && air_aa_frame_offset(f, v->a, &fo) &&
           air_aa_ranges_overlap(r, (AirFrameRange){fo, 1, 1})) ||
          (ar >= 2 && air_aa_frame_offset(f, v->b, &fo) &&
           air_aa_ranges_overlap(r, (AirFrameRange){fo, 1, 1})) ||
          (ar == 3 && air_aa_frame_offset(f, v->c, &fo) &&
           air_aa_ranges_overlap(r, (AirFrameRange){fo, 1, 1})))
        return 0;
    }
    if (air_exit_has_value(b->exit)) {
      int64_t fo;
      if (air_aa_frame_offset(f, b->result, &fo) &&
          air_aa_ranges_overlap(r, (AirFrameRange){fo, 1, 1}))
        return 0;
    }
  }
  return 1;
}

/* Values that can be re-emitted in the guard/init/vector blocks without
 * moving their definition. Supports pure roots, loop-invariant VGET slots,
 * extension/copy wrappers, float scalars, loop-invariant private frame loads,
 * and pure loop-invariant arithmetic. */
static int air_vp_cloneable_iv(const AirFunction *f, unsigned id,
                               const AirVpPlan *p, int allow_iv, unsigned depth) {
  if (depth > 8 || id >= f->nv) return 0;
  const AirValue *v = &f->v[id];
  if (v->op == AIR_LOAD) {
    if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) || !p->nmembers)
      return 0;
    unsigned lw = (unsigned)v->aux & 15u;
    int64_t fo;
    if ((lw == 1 || lw == 2 || lw == 4 || lw == 8) &&
        air_aa_frame_offset(f, v->a, &fo) &&
        air_vp_frame_slot_invariant(f, p, fo, lw))
      return 1;
    return 0;
  }
  if (v->type == AIR_F32 || v->type == AIR_F64) {
    switch (v->op) {
    case AIR_IMM: case AIR_ARG:
      return 1;
    case AIR_VGET:
      if (p->nmembers && air_vp_slot_written_in_loop(f, p, (unsigned)v->imm))
        return 0;
      return 1;
    case AIR_COPY: case AIR_FCONVERT: case AIR_FNEG:
      return air_vp_cloneable_iv(f, v->a, p, allow_iv, depth + 1);
    default:
      return 0;
    }
  }
  uint64_t cv;
  if (air_vp_eval_const_rec(f, id, &cv, 0)) return air_int_width(v->type) >= 32;
  switch (v->op) {
  case AIR_FRAME_ADDR: case AIR_ARG: case AIR_IMM:
  case AIR_DATA_ADDR: case AIR_SHORT_ADDR: case AIR_PIN_GET: case AIR_PIN_ADDR:
    return air_int_width(v->type) >= 32;
  case AIR_VGET:
    if (air_int_width(v->type) < 32) return 0;
    if (v->imm == p->index) return allow_iv;
    if (p->nmembers && air_vp_slot_written_in_loop(f, p, (unsigned)v->imm))
      return 0;
    return 1;
  case AIR_SEXT: case AIR_ZEXT: case AIR_COPY:
    return air_vp_cloneable_iv(f, v->a, p, allow_iv, depth + 1);
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_SHL:
    if (air_int_width(v->type) < 32) return 0;
    return air_vp_cloneable_iv(f, v->a, p, allow_iv, depth + 1) &&
           air_vp_cloneable_iv(f, v->b, p, allow_iv, depth + 1);
  default:
    return 0;
  }
}

static int air_vp_cloneable(const AirFunction *f, unsigned id,
                            const AirVpPlan *p, unsigned depth) {
  return air_vp_cloneable_iv(f, id, p, 0, depth);
}

static unsigned air_vp_clone_iv(AirFunction *w, const AirFunction *f, unsigned id,
                                const AirVpPlan *p, unsigned iv_val, unsigned depth) {
  if (depth > 8 || id >= f->nv) return UINT_MAX;
  const AirValue *v = &f->v[id];
  if (v->type != AIR_F32 && v->type != AIR_F64) {
    uint64_t cv;
    if (v->op != AIR_IMM && air_vp_eval_const_rec(f, id, &cv, 0))
      return air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = v->type, .imm = cv});
  }
  switch (v->op) {
  case AIR_FRAME_ADDR: case AIR_ARG: case AIR_IMM:
  case AIR_DATA_ADDR: case AIR_SHORT_ADDR: case AIR_PIN_GET: case AIR_PIN_ADDR:
    return air_vec_emit(w, *v);
  case AIR_VGET:
    if (v->type != AIR_F32 && v->type != AIR_F64 && v->imm == p->index) {
      if (air_int_width(v->type) == 32 && air_int_width(w->v[iv_val].type) == 64)
        return air_vec_emit(w, (AirValue){.op = AIR_COPY, .type = v->type, .a = iv_val});
      return iv_val;
    }
    return air_vec_emit(w, *v);
  case AIR_SEXT: case AIR_ZEXT: case AIR_COPY:
  case AIR_FCONVERT: case AIR_FNEG: case AIR_LOAD: {
    unsigned a = air_vp_clone_iv(w, f, v->a, p, iv_val, depth + 1);
    if (a == UINT_MAX) return UINT_MAX;
    AirValue out = *v;
    out.a = a;
    return air_vec_emit(w, out);
  }
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_SHL: {
    unsigned a = air_vp_clone_iv(w, f, v->a, p, iv_val, depth + 1);
    unsigned b = air_vp_clone_iv(w, f, v->b, p, iv_val, depth + 1);
    if (a == UINT_MAX || b == UINT_MAX) return UINT_MAX;
    AirValue out = *v;
    out.a = a; out.b = b;
    return air_vec_emit(w, out);
  }
  default:
    return UINT_MAX;
  }
}

static unsigned air_vp_clone(AirFunction *w, const AirFunction *f, unsigned id,
                             const AirVpPlan *p, unsigned depth) {
  return air_vp_clone_iv(w, f, id, p, UINT_MAX, depth);
}

/* Decompose a cloneable address into (canonical root id, constant byte offset). */
static void air_vp_root_and_off(const AirFunction *f, unsigned id,
                                unsigned *root_out, int64_t *off_out) {
  int64_t off = 0;
  for (unsigned k = 0; k < 8 && id < f->nv; ++k) {
    const AirValue *v = &f->v[id];
    if (v->op == AIR_COPY || v->op == AIR_SEXT || v->op == AIR_ZEXT) {
      id = v->a;
      continue;
    }
    if (v->op == AIR_ADD) {
      if (f->v[v->b].op == AIR_IMM) { off += (int64_t)f->v[v->b].imm; id = v->a; continue; }
      if (f->v[v->a].op == AIR_IMM) { off += (int64_t)f->v[v->a].imm; id = v->b; continue; }
    } else if (v->op == AIR_SUB && f->v[v->b].op == AIR_IMM) {
      off -= (int64_t)f->v[v->b].imm; id = v->a; continue;
    }
    break;
  }
  *root_out = id;
  *off_out = off;
}

static int air_vp_same_expr(const AirFunction *f, unsigned a, unsigned b,
                            unsigned depth) {
  if (a == b) return 1;
  if (depth > 6) return 0;
  const AirValue *x = &f->v[a], *y = &f->v[b];
  if (x->op != y->op || x->type != y->type) return 0;
  switch (x->op) {
  case AIR_ARG: case AIR_VGET: case AIR_FRAME_ADDR:
  case AIR_DATA_ADDR: case AIR_SHORT_ADDR: case AIR_IMM:
    return x->imm == y->imm && x->aux == y->aux;
  case AIR_COPY: case AIR_SEXT: case AIR_ZEXT: case AIR_FCONVERT: case AIR_FNEG:
  case AIR_LOAD:
    return x->aux == y->aux && air_vp_same_expr(f, x->a, y->a, depth + 1);
  case AIR_ADD: case AIR_MUL:
    return (air_vp_same_expr(f, x->a, y->a, depth + 1) &&
            air_vp_same_expr(f, x->b, y->b, depth + 1)) ||
           (air_vp_same_expr(f, x->a, y->b, depth + 1) &&
            air_vp_same_expr(f, x->b, y->a, depth + 1));
  case AIR_SUB: case AIR_SHL:
    return air_vp_same_expr(f, x->a, y->a, depth + 1) &&
           air_vp_same_expr(f, x->b, y->b, depth + 1);
  default:
    return 0;
  }
}

static int air_vp_same_root(const AirFunction *f, unsigned a, unsigned b) {
  if (a == b) return 1;
  unsigned ra, rb;
  int64_t oa, ob;
  air_vp_root_and_off(f, a, &ra, &oa);
  air_vp_root_and_off(f, b, &rb, &ob);
  if (oa != ob) return 0;
  return air_vp_same_expr(f, ra, rb, 0);
}

/* An index narrowed to byte/word precision wraps at its own boundary,
 * independently of the loop IV. It cannot describe a unit-stride stream
 * without a separate range proof. Keep existing 32-bit IV admission and
 * runtime guards; never silently peel a smaller address conversion. */
static int air_vp_address_wrapper_ok(const AirFunction *f, const AirValue *v) {
  return air_int_width(v->type) >= 32 &&
         air_int_width(f->v[v->a].type) >= 32 &&
         (v->op == AIR_COPY || v->aux >= 4);
}

static unsigned air_vp_address_core(const AirFunction *f, unsigned id) {
  for (unsigned k = 0; k < 8; ++k) {
    const AirValue *v = &f->v[id];
    if (v->op != AIR_COPY && v->op != AIR_SEXT && v->op != AIR_ZEXT) break;
    if (!air_vp_address_wrapper_ok(f, v)) return UINT_MAX;
    id = v->a;
  }
  return id;
}

static int air_vp_scaled_index(const AirFunction *f, unsigned id, unsigned index,
                               unsigned width) {
  unsigned core = air_vp_address_core(f, id);
  if (core == UINT_MAX) return 0;
  const AirValue *v = &f->v[core];
  if (v->op == AIR_VGET && v->imm == index) return width == 1;
  if (v->op == AIR_SHL) {
    unsigned a = air_vp_address_core(f, v->a);
    uint64_t sh;
    return a != UINT_MAX && f->v[a].op == AIR_VGET && f->v[a].imm == index &&
           air_cv_const(f, v->b, &sh) && sh == (unsigned)__builtin_ctz(width);
  }
  if (v->op == AIR_MUL) {
    unsigned a = air_vp_address_core(f, v->a), b = air_vp_address_core(f, v->b);
    uint64_t imm;
    if (a != UINT_MAX && f->v[a].op == AIR_VGET && f->v[a].imm == index &&
        air_cv_const(f, v->b, &imm) && imm == width)
      return 1;
    if (b != UINT_MAX && f->v[b].op == AIR_VGET && f->v[b].imm == index &&
        air_cv_const(f, v->a, &imm) && imm == width)
      return 1;
  }
  return 0;
}

static int air_vp_address(const AirFunction *f, unsigned id, unsigned index,
                          unsigned width, const AirVpPlan *plan, unsigned *base) {
  const AirValue *addr = &f->v[id];
  if (addr->op != AIR_ADD || air_int_width(addr->type) != 64) return 0;
  for (unsigned swap = 0; swap < 2; ++swap) {
    unsigned scaled = swap ? addr->b : addr->a;
    unsigned root = swap ? addr->a : addr->b;
    if (!air_vp_scaled_index(f, scaled, index, width)) continue;
    if (!air_vp_cloneable(f, root, plan, 0)) continue;
    *base = root;
    return 1;
  }
  return 0;
}

static int air_cv_relation(const AirFunction *f, unsigned result,
                           unsigned *rel, int *invert) {
  unsigned id = result;
  *invert = 0;
  for (unsigned pass = 0; pass < 4; ++pass) {
    const AirValue *v = &f->v[id];
    if (v->op == AIR_ZERO) { id = v->a; *invert ^= 1; continue; }
    if (v->op == AIR_ICMP && (v->aux == AIR_CC_EQ || v->aux == AIR_CC_NE)) {
      unsigned other;
      const AirValue *z = air_vec_immediate_operand(f, v, &other);
      uint64_t zv;
      if (!z || !air_cv_const(f, (unsigned)(z - f->v), &zv) || zv != 0) break;
      *invert ^= v->aux == AIR_CC_EQ;
      id = other;
      continue;
    }
    break;
  }
  const AirValue *v = &f->v[id];
  if (v->op != AIR_ICMP) return 0;
  *rel = id;
  return 1;
}

/* Check if a value `id` is a non-escaping stack frame base (either direct
 * AIR_FRAME_ADDR or a single-def VGET of an AIR_FRAME_ADDR) and return its
 * frame offset. Used to give air_aa_access_disjoint() exact stack ranges. */
static int air_vp_base_frame_off(const AirFunction *f, unsigned base_id,
                                 int64_t *off_out, int *non_escaping_out) {
  int64_t fo = 0;
  unsigned slot = UINT_MAX;
  unsigned def_vset = UINT_MAX;
  if (air_aa_frame_offset(f, base_id, &fo)) {
    /* Direct frame address in current block. */
  } else {
    unsigned core = air_cv_core(f, base_id);
    if (f->v[core].op != AIR_VGET) return 0;
    slot = (unsigned)f->v[core].imm;
    for (unsigned i = 0; i < f->nv; ++i) {
      if (f->v[i].op == AIR_VSET && f->v[i].imm == slot) {
        if (def_vset != UINT_MAX) return 0;
        def_vset = i;
      }
    }
    if (def_vset == UINT_MAX || !air_aa_frame_offset(f, f->v[def_vset].a, &fo))
      return 0;
  }
  *off_out = fo;
  if (!non_escaping_out) return 1;

  /* Verify no address derived from `fo` (or `slot`) escapes to memory/calls. */
  uint8_t *der = (uint8_t *)calloc(f->nv, 1);
  if (!der) { *non_escaping_out = 0; return 1; }
  int escaped = 0;
  for (unsigned i = 0; i < f->nv && !escaped; ++i) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_FRAME_ADDR && (int64_t)v->imm == fo) { der[i] = 1; continue; }
    if (slot != UINT_MAX && v->op == AIR_VGET && v->imm == slot) { der[i] = 1; continue; }
    if (v->op == AIR_CALL) {
      const AirCall *c = &f->calls[v->aux];
      if ((!c->is_short && v->a < f->nv && der[v->a]) ||
          (c->has_vargc_val && c->vargc_val < f->nv && der[c->vargc_val]))
        escaped = 1;
      for (unsigned j = 0; j < c->nargs && !escaped; ++j)
        if (f->call_args[c->arg_start + j].val < f->nv &&
            der[f->call_args[c->arg_start + j].val])
          escaped = 1;
      continue;
    }
    int ar = air_mode_arity(v->op, v->aux);
    int da = ar >= 1 && v->a < f->nv && der[v->a];
    int db = ar >= 2 && v->b < f->nv && der[v->b];
    int dc = ar == 3 && v->c < f->nv && der[v->c];
    if (!da && !db && !dc) continue;
    if (v->op == AIR_ICMP) continue;
    if (v->op == AIR_VSET && i == def_vset && da) continue;
    AirAaUse u = air_aa_derive_use(v, da, db, dc);
    if (u == AIR_AA_USE_DERIVED) der[i] = 1;
    else if (u == AIR_AA_USE_ESCAPE) escaped = 1;
  }
  for (unsigned k = 0; k < f->nb && !escaped; ++k)
    if (air_exit_has_value(f->block[k].exit) && f->block[k].result < f->nv &&
        der[f->block[k].result])
      escaped = 1;
  free(der);
  *non_escaping_out = !escaped;
  return 1;
}

/* True iff `id` is provably derived solely from caller/global roots
 * (AIR_ARG, AIR_DATA_ADDR, AIR_SHORT_ADDR) and never from AIR_FRAME_ADDR. */
static int air_vp_base_is_non_frame(const AirFunction *f, unsigned id, unsigned depth) {
  if (depth > 8 || id >= f->nv) return 0;
  const AirValue *v = &f->v[id];
  switch (v->op) {
  case AIR_ARG: case AIR_DATA_ADDR: case AIR_SHORT_ADDR:
    return 1;
  case AIR_COPY: case AIR_SEXT: case AIR_ZEXT:
    return air_vp_base_is_non_frame(f, v->a, depth + 1);
  case AIR_ADD: case AIR_SUB:
    /* Caller/global-derived only while the other addend is not a private
     * frame address: `arg + &frame` can point back into our own frame, so it
     * must not be assumed disjoint from frame accesses. */
    if (air_vp_base_is_non_frame(f, v->a, depth + 1) &&
        !air_aa_frame_offset(f, v->b, NULL)) return 1;
    if (v->op == AIR_ADD && air_vp_base_is_non_frame(f, v->b, depth + 1) &&
        !air_aa_frame_offset(f, v->a, NULL)) return 1;
    return 0;
  case AIR_VGET: {
    unsigned slot = (unsigned)v->imm;
    unsigned found = 0;
    for (unsigned i = 0; i < f->nv; ++i) {
      if (f->v[i].op == AIR_VSET && f->v[i].imm == slot) {
        found++;
        if (found > 8 || !air_vp_base_is_non_frame(f, f->v[i].a, depth + 1))
          return 0;
      }
    }
    return found > 0;
  }
  default:
    return 0;
  }
}

/* Describe an array base for air_aa_access_disjoint(). Frame bases use exact
 * span when const_trip is known (else full frame extent) so disjoint stack
 * arrays like `float a[4], b[4]` prove disjoint statically. */
static AirAaAccess air_vp_aa_access(const AirAaFacts *facts, const AirFunction *f,
                                    const AirVpPlan *p, unsigned base_id,
                                    unsigned elem_width, unsigned mem_id, int store,
                                    int *frame_clean_out, int *non_frame_out) {
  uint32_t tag = (mem_id < f->nv) ? (uint32_t)f->v[mem_id].imm : 0u;
  AirAaAccess acc = {
    .frame = air_aa_unknown(),
    .width = 1,
    .is_store = store,
    .type_tag = tag
  };
  int64_t off;
  int fclean = 0;
  if (air_vp_base_frame_off(f, base_id, &off, &fclean)) {
    unsigned ul = p && p->unroll_lanes ? p->unroll_lanes : 1u;
    unsigned width = f->frame_size > 0 ? (unsigned)f->frame_size : 16u;
    if (p && p->has_const_trip && p->const_trip > 0 &&
        p->const_trip <= 1024u && elem_width * ul <= 64u) {
      width = (unsigned)(p->const_trip * elem_width * ul);
    }
    acc.frame = (AirFrameRange){off, width, 1};
    acc.width = width;
  }
  if (frame_clean_out) *frame_clean_out = fclean;
  if (non_frame_out) *non_frame_out = acc.frame.known ? 0 : air_vp_base_is_non_frame(f, base_id, 0);
  acc.root = air_aa_facts_root(facts, base_id);
  acc.exact = air_aa_facts_exact(facts, base_id);
  acc.offset = air_aa_facts_offset(facts, base_id);
  acc.root_clean = air_aa_facts_clean(facts, acc.root);
  return acc;
}

/* ---------------------------------------------------------------------------
 * Plan construction helpers (accesses, broadcasts, temps, recipes)
 * ------------------------------------------------------------------------- */
static unsigned air_vp_add_access(AirVpPlan *p, const AirFunction *f,
                                  const AirAaFacts *facts, int have_aa,
                                  unsigned base_id, unsigned width, int is_signed,
                                  int is_store, int cond_only, unsigned mem_id) {
  for (unsigned i = 0; i < p->naccesses; ++i) {
    AirVpAccess *a = &p->accesses[i];
    if (a->is_store == is_store && a->width == width &&
        air_vp_same_root(f, a->base_id, base_id)) {
      if (!cond_only) a->cond_only = 0;
      return i;
    }
  }
  if (p->naccesses >= AIR_VP_MAX_ACCESSES) return UINT_MAX;
  unsigned idx = p->naccesses++;
  AirVpAccess *a = &p->accesses[idx];
  a->base_id = base_id;
  a->width = width;
  a->is_signed = is_signed;
  a->is_store = is_store;
  a->cond_only = cond_only;
  a->type_tag = (mem_id < f->nv) ? (uint32_t)f->v[mem_id].imm : 0u;
  int fclean = 0, nframe = 0;
  a->aa = have_aa ? air_vp_aa_access(facts, f, p, base_id, width, mem_id, is_store, &fclean, &nframe)
                  : (AirAaAccess){.frame = air_aa_unknown(), .width = 1,
                                  .is_store = is_store, .type_tag = a->type_tag};
  a->frame_clean = fclean;
  a->non_frame = nframe;
  if (width > p->max_width) p->max_width = width;
  if (!p->min_width || width < p->min_width) p->min_width = width;
  return idx;
}

static unsigned air_vp_add_bcast_ex(AirVpPlan *p, const AirFunction *f,
                                    unsigned val_id, uint64_t imm_val,
                                    unsigned width, int is_shift_count,
                                    int xor_signbit, int is_float) {
  for (unsigned i = 0; i < p->nbcasts; ++i) {
    const AirVpBcast *b = &p->bcasts[i];
    if (b->width != width || b->is_shift_count != is_shift_count ||
        b->xor_signbit != xor_signbit || b->is_float != is_float) continue;
    if (val_id == UINT_MAX && b->val_id == UINT_MAX && b->imm_val == imm_val)
      return i;
    if (val_id != UINT_MAX && b->val_id != UINT_MAX &&
        air_vp_same_root(f, b->val_id, val_id))
      return i;
  }
  if (p->nbcasts >= AIR_VP_MAX_BCASTS) return UINT_MAX;
  unsigned idx = p->nbcasts++;
  p->bcasts[idx] = (AirVpBcast){
    .val_id = val_id, .imm_val = imm_val, .width = width,
    .is_shift_count = is_shift_count, .xor_signbit = xor_signbit,
    .is_float = is_float
  };
  p->needs_scratch = 1;
  return idx;
}

static unsigned air_vp_add_bcast(AirVpPlan *p, const AirFunction *f,
                                 unsigned val_id, uint64_t imm_val,
                                 unsigned width, int is_shift_count,
                                 int xor_signbit) {
  return air_vp_add_bcast_ex(p, f, val_id, imm_val, width, is_shift_count,
                             xor_signbit, 0);
}

static unsigned air_vp_alloc_temp(AirVpPlan *p) {
  if (p->ntemps >= AIR_VP_MAX_TEMPS) return UINT_MAX;
  p->needs_scratch = 1;
  return p->ntemps++;
}

static int air_vp_emit_recipe(AirVpPlan *p, AirVpRecipe r) {
  if (p->nrecipes >= AIR_VP_MAX_RECIPES) return 0;
  /* A MEM operand is an address, not a loaded value: every use re-reads
   * memory. Once memory with a root has been written, a later recipe reading
   * that root may see the stored value although the scalar value it
   * represents was loaded before the store (e.g.
   * `old = a[i]; a[i] = 7; b[i] = old;`). Rejecting the plan keeps the
   * scalar loop, which is always correct. A recipe that both reads and
   * writes the same address is fine: lane ops read all operands before
   * writing the destination, so the write is only recorded afterwards. */
  unsigned dst_acc = r.dst.kind == AIR_VPO_MEM ? r.dst.idx : UINT_MAX;
  unsigned reads[3] = {
    r.lhs.kind == AIR_VPO_MEM ? r.lhs.idx : UINT_MAX,
    r.rhs.kind == AIR_VPO_MEM ? r.rhs.idx : UINT_MAX,
    r.kind==AIR_VPR_FMA&&r.addend.kind == AIR_VPO_MEM ? r.addend.idx : UINT_MAX
  };
  for (unsigned k = 0; k < 2u+(r.kind==AIR_VPR_FMA); ++k) {
    unsigned a = reads[k];
    if (a == UINT_MAX || !p->fn) continue;
    for (unsigned j = 0; j < p->nwritten; ++j)
      if (air_vp_same_root(p->fn, p->accesses[a].base_id, p->written_base[j]))
        return 0;
  }
  if (dst_acc != UINT_MAX && p->fn) {
    unsigned root = p->accesses[dst_acc].base_id, seen = 0;
    for (unsigned j = 0; j < p->nwritten; ++j)
      if (air_vp_same_root(p->fn, p->written_base[j], root)) { seen = 1; break; }
    if (!seen && p->nwritten < AIR_VP_MAX_ACCESSES)
      p->written_base[p->nwritten++] = root;
  }
  if (r.width > p->max_width) p->max_width = r.width;
  if (r.width && (!p->min_width || r.width < p->min_width)) p->min_width = r.width;
  p->recipes[p->nrecipes++] = r;
  return 1;
}

/* Check if block k is an empty or NOP-only forwarder to `dst`. */
static int air_vp_is_forwarder(const AirFunction *f, unsigned k, unsigned *dst) {
  const AirBlock *b = &f->block[k];
  for (unsigned i = b->start; i < b->end; ++i)
    if (f->v[i].op != AIR_NOP) return 0;
  if (b->exit == AIR_JMP) { *dst = b->target; return 1; }
  if (b->exit == AIR_NEXT) { *dst = k + 1; return 1; }
  return 0;
}

/* Check if all operations in block k belong to the pure/memory subset
 * allowed inside a vectorizable loop. */
static int air_vp_block_ops_ok(const AirFunction *f, unsigned k,
                               int allow_mem, int allow_vset) {
  const AirBlock *b = &f->block[k];
  if (b->end - b->start > AIR_CV_MAX_BODY) return 0;
  unsigned fma = UINT_MAX;
  for (unsigned i = b->start; i < b->end; ++i) {
    const AirValue *v = &f->v[i];
    switch (v->op) {
    case AIR_NOP: case AIR_VGET: case AIR_IMM: case AIR_FRAME_ADDR:
    case AIR_ARG: case AIR_DATA_ADDR: case AIR_SHORT_ADDR:
    case AIR_ADD: case AIR_MUL: case AIR_SHL: case AIR_SHR: case AIR_SAR:
    case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SUB:
    case AIR_NEG: case AIR_BNOT:
    case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV: case AIR_FNEG:
    case AIR_I2F: case AIR_U2F: case AIR_FCONVERT:
    case AIR_COPY: case AIR_ICMP: case AIR_SELECT: case AIR_ZERO:
    case AIR_ZEXT: case AIR_SEXT:
      break;
    case AIR_FMA:
      if(fma!=UINT_MAX||!allow_mem||v->imm!=AIR_FMA_ALLOW_PACK||v->aux||
         !f->is_aot||!(f->target_features&AIR_FEATURE_X64_FMA3_AOT))return 0;
      fma=i;break;
    case AIR_LOAD:
    case AIR_STORE:
      if (!allow_mem || air_mem_is_volatile(v) || air_mem_has_unknown_mode(v))
        return 0;
      break;
    case AIR_VSET:
      if (!allow_vset) return 0;
      break;
    default:
      return 0;
    }
  }
  if(fma!=UINT_MAX) {
    unsigned uses=0,stores=0,fma_store=0;
    for(unsigned i=b->start;i<b->end;i++) {
      const AirValue *v=&f->v[i];
      if(v->op==AIR_STORE){++stores;fma_store+=v->b==fma;}
      if(i>fma){int ar=air_mode_arity(v->op, v->aux);
        uses+=(ar>=1&&v->a==fma)+(ar>=2&&v->b==fma)+(ar==3&&v->c==fma);}
    }
    if(stores!=1||fma_store!=1||uses!=1||
       (air_exit_has_value(b->exit)&&b->result==fma))return 0;
  }
  return 1;
}

/* Is `slot` read anywhere outside the loop or in the header/latch? */
static int air_vp_slot_used_outside_block(const AirFunction *f, unsigned blk,
                                          unsigned slot) {
  for (unsigned k = 0; k < f->nb; ++k) {
    if (k == blk) continue;
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; ++i)
      if (f->v[i].op == AIR_VGET && f->v[i].imm == slot) return 1;
  }
  return 0;
}

/* ---------------------------------------------------------------------------
 * Phase 1: Loop Discovery & CFG Classification (arbitrary f->nb)
 * ------------------------------------------------------------------------- */
static int air_vp_members_match(const unsigned *members, unsigned nmembers,
                                const unsigned *expected, unsigned nexp) {
  /* Deduplicate `expected` and verify exact set equality with `members`. */
  unsigned uniq[AIR_VP_MAX_LOOP_BLKS];
  unsigned nu = 0;
  for (unsigned i = 0; i < nexp; ++i) {
    if (expected[i] == UINT_MAX) continue;
    int seen = 0;
    for (unsigned j = 0; j < nu; ++j)
      if (uniq[j] == expected[i]) { seen = 1; break; }
    if (!seen) uniq[nu++] = expected[i];
  }
  if (nu != nmembers) return 0;
  for (unsigned i = 0; i < nu; ++i) {
    int found = 0;
    for (unsigned j = 0; j < nmembers; ++j)
      if (members[j] == uniq[i]) { found = 1; break; }
    if (!found) return 0;
  }
  return 1;
}

static int air_vp_match_cfg(const AirFunction *f, const AirVpCfg *cfg,
                            unsigned head, AirVpPlan *p) {
#define AIR_VP_REJ(r) do { p->reject_reason = (r); return 0; } while (0)
  p->reject_reason = "cfg_unknown";
  const AirBlock *h = &f->block[head];
  unsigned h_ft = h->exit == AIR_JNZ ? air_jnz_false(h, head) : UINT_MAX;
  if (h->exit != AIR_JNZ || h->target == h_ft || h->end - h->start > 24)
    AIR_VP_REJ("cfg_header_exit");
  unsigned rel_id;
  int invert;
  if (!air_cv_relation(f, h->result, &rel_id, &invert)) AIR_VP_REJ("cfg_header_rel");
  const AirValue *cmp = &f->v[rel_id];
  if (cmp->op != AIR_ICMP || (cmp->type != AIR_BOOL && air_int_width(cmp->type) != 64))
    AIR_VP_REJ("cfg_header_cmp");
  unsigned body;
  int inclusive = 0;
  switch (cmp->aux) {
  case AIR_CC_SLT: case AIR_CC_ULT: body = h->target; break;
  case AIR_CC_SGE: case AIR_CC_UGE: body = h_ft; break;
  case AIR_CC_SLE: case AIR_CC_ULE: body = h->target; inclusive = 1; break;
  case AIR_CC_SGT: case AIR_CC_UGT: body = h_ft; inclusive = 1; break;
  default: AIR_VP_REJ("cfg_header_cc");
  }
  if (invert) body = body == h->target ? h_ft : h->target;
  if (!body || body == head || !air_vp_cfg_pred_is1(cfg, body, head)) AIR_VP_REJ("cfg_body_pred");

  /* `head` must have exactly two unique predecessors: unique dominating `pre`
   * and unique backedge `latch` dominated by `head`. */
  unsigned hpreds[3];
  if (air_vp_cfg_preds(cfg, head, hpreds, 3) != 2) AIR_VP_REJ("cfg_head_npreds");
  unsigned latch = UINT_MAX, pre = UINT_MAX;
  for (unsigned i = 0; i < 2; ++i) {
    unsigned pr = hpreds[i];
    if (f->block[pr].exit == AIR_JMP && f->block[pr].target == head &&
        air_vp_cfg_dominates(cfg, f, head, pr)) {
      if (latch != UINT_MAX) AIR_VP_REJ("cfg_multi_latch");
      latch = pr;
    } else {
      pre = pr;
    }
  }
  if (latch == UINT_MAX || pre == UINT_MAX || pre == head ||
      !air_vp_cfg_dominates(cfg, f, pre, head))
    AIR_VP_REJ("cfg_pre_or_latch");

  unsigned members[AIR_VP_MAX_LOOP_BLKS];
  unsigned nmembers = 0;
  if (!air_vp_cfg_natural_loop(cfg, f, head, latch, members, &nmembers))
    AIR_VP_REJ("cfg_loop_size");
  {
    int body_in = 0;
    for (unsigned i = 0; i < nmembers; ++i)
      if (members[i] == body) { body_in = 1; break; }
    if (!body_in) AIR_VP_REJ("cfg_body_outside");
  }

  /* Classify the loop interior:
   *   - Canonical: {head, body} (latch == body)
   *   - Rotated:   {head, body, latch} (body -> latch, or JNZ for SEARCH)
   *   - 1-sided diamond: {head, body, then, [merge,] latch}
   *   - 2-sided diamond: {head, body, then, else, [merge,] latch} */
  unsigned then_blk = UINT_MAX, else_blk = UINT_MAX, merge_blk = UINT_MAX;
  int has_if_conv = 0, cond_invert = 0, is_search_cfg = 0;
  const AirBlock *b = &f->block[body];
  unsigned exp3[3] = {head, body, latch};
  if (air_vp_members_match(members, nmembers, exp3, 3)) {
    if (latch == body) {
      if (b->exit != AIR_JMP || b->target != head) AIR_VP_REJ("cfg_interior_canon");
    } else {
      int to_latch = (b->exit == AIR_JMP && b->target == latch) ||
                     (b->exit == AIR_NEXT && body + 1 == latch) ||
                     (b->exit == AIR_JNZ && (b->target == latch || air_jnz_false(b, body) == latch));
      if (!to_latch || !air_vp_cfg_pred_is1(cfg, latch, body)) AIR_VP_REJ("cfg_interior_rot");
      is_search_cfg = b->exit == AIR_JNZ;
    }
  } else if (b->exit == AIR_JNZ && b->target != air_jnz_false(b, body) && latch != body) {
    unsigned t_edge = b->target, fl_edge = air_jnz_false(b, body);
    int t_in = 0, fl_in = 0;
    for (unsigned i = 0; i < nmembers; ++i) {
      if (members[i] == t_edge) t_in = 1;
      if (members[i] == fl_edge) fl_in = 1;
    }
    if (!t_in || !fl_in) AIR_VP_REJ("cfg_interior_exit");
    /* Peel optional empty forwarder trampoline blocks (emitted by the C23
     * frontend when a JNZ fallthrough is not physically adjacent to its target). */
    unsigned t = t_edge, fl = fl_edge;
    unsigned t_tramp = UINT_MAX, fl_tramp = UINT_MAX;
    unsigned dst_tmp;
    if (air_vp_cfg_pred_is1(cfg, t_edge, body) &&
        air_vp_is_forwarder(f, t_edge, &dst_tmp) && dst_tmp != fl_edge) {
      for (unsigned i = 0; i < nmembers; ++i)
        if (members[i] == dst_tmp) { t_tramp = t_edge; t = dst_tmp; break; }
    }
    if (air_vp_cfg_pred_is1(cfg, fl_edge, body) &&
        air_vp_is_forwarder(f, fl_edge, &dst_tmp) && dst_tmp != t_edge) {
      for (unsigned i = 0; i < nmembers; ++i)
        if (members[i] == dst_tmp) { fl_tramp = fl_edge; fl = dst_tmp; break; }
    }
    unsigned t_pred_want = t_tramp != UINT_MAX ? t_tramp : body;
    unsigned fl_pred_want = fl_tramp != UINT_MAX ? fl_tramp : body;
    unsigned t_next = UINT_MAX, f_next = UINT_MAX;
    if (f->block[t].exit == AIR_JMP) t_next = f->block[t].target;
    else if (f->block[t].exit == AIR_NEXT) t_next = t + 1;
    if (f->block[fl].exit == AIR_JMP) f_next = f->block[fl].target;
    else if (f->block[fl].exit == AIR_NEXT) f_next = fl + 1;

    if (t != fl && t_next != UINT_MAX && t_next == f_next &&
        air_vp_cfg_pred_is1(cfg, t, t_pred_want) &&
        air_vp_cfg_pred_is1(cfg, fl, fl_pred_want) &&
        air_vp_cfg_pred_is2(cfg, t_next, t, fl)) {
      /* 2-sided diamond: body -> [tramp] -> {t, fl} -> merge -> [latch] */
      then_blk = t; else_blk = fl; merge_blk = t_next;
      has_if_conv = 2;
    } else if (t_next == fl && air_vp_cfg_pred_is1(cfg, t, t_pred_want) &&
               air_vp_cfg_pred_is2(cfg, fl, fl_pred_want, t)) {
      /* 1-sided diamond: taken arm is `then`, fallthrough is `merge`. */
      then_blk = t; merge_blk = fl; has_if_conv = 1; cond_invert = 0;
    } else if (f_next == t && air_vp_cfg_pred_is1(cfg, fl, fl_pred_want) &&
               air_vp_cfg_pred_is2(cfg, t, t_pred_want, fl)) {
      /* 1-sided diamond: fallthrough arm is `then`, taken is `merge`. */
      then_blk = fl; merge_blk = t; has_if_conv = 1; cond_invert = 1;
    } else {
      AIR_VP_REJ("cfg_interior_diamond");
    }
    unsigned expected[8] = {head, body, then_blk, else_blk, merge_blk,
                            latch, t_tramp, fl_tramp};
    if (!air_vp_members_match(members, nmembers, expected, 8)) AIR_VP_REJ("cfg_interior_members");
    if (merge_blk != latch) {
      unsigned after_merge;
      if (!air_vp_is_forwarder(f, merge_blk, &after_merge) ||
          after_merge != latch || !air_vp_cfg_pred_is1(cfg, latch, merge_blk))
        AIR_VP_REJ("cfg_interior_merge");
    }
  } else {
    AIR_VP_REJ("cfg_interior_shape");
  }

  /* Induction variable in header compare. */
  unsigned idx_core = air_cv_core(f, cmp->a);
  const AirValue *index = &f->v[idx_core];
  if (index->op != AIR_VGET || air_int_width(index->type) < 32 ||
      air_int_width(f->vars[index->imm].type) < 32) AIR_VP_REJ("cfg_iv_not_vget");
  unsigned slot = (unsigned)index->imm;
  unsigned init = air_vec_find_set(f, pre, slot);
  if (init == UINT_MAX) {
    /* Walk up unique straight-line predecessors (up to 4 blocks) to find `i = 0`. */
    unsigned cur_p = pre;
    for (unsigned step = 0; step < 4 && init == UINT_MAX; ++step) {
      unsigned pp[2];
      if (air_vp_cfg_preds(cfg, cur_p, pp, 2) != 1) break;
      cur_p = pp[0];
      init = air_vec_find_set(f, cur_p, slot);
    }
  }
  uint64_t iv0;
  int has_start = 0;
  if (init == UINT_MAX) AIR_VP_REJ("cfg_iv_no_init");
  if (air_cv_const(f, init, &iv0)) {
    if (iv0 != 0) AIR_VP_REJ("cfg_iv_nonzero_const");
  } else {
    has_start = 1;
  }

  /* Check ops in all interior blocks. */
  if (!air_vp_block_ops_ok(f, body, 1, 1)) AIR_VP_REJ("cfg_body_ops");
  if (latch != body && !air_vp_block_ops_ok(f, latch, 0, 1)) AIR_VP_REJ("cfg_latch_ops");
  if (then_blk != UINT_MAX && !air_vp_block_ops_ok(f, then_blk, 1, 0)) AIR_VP_REJ("cfg_then_ops");
  if (else_blk != UINT_MAX && !air_vp_block_ops_ok(f, else_blk, 1, 0)) AIR_VP_REJ("cfg_else_ops");

  /* Verify header limit is loop-invariant and cloneable. */
  *p = (AirVpPlan){0};
  p->fn = f;
  p->head = head; p->body = body; p->latch = latch; p->pre = pre; p->index = slot;
  p->then_blk = then_blk; p->else_blk = else_blk; p->merge_blk = merge_blk;
  p->has_if_conv = has_if_conv; p->cond_invert = cond_invert;
  p->is_search = is_search_cfg;
  p->limit_id = cmp->b;
  p->has_start = has_start;
  p->start_id = init;
  p->nmembers = nmembers;
  memcpy(p->members, members, nmembers * sizeof(unsigned));
  p->signed_header = cmp->aux == AIR_CC_SLT || cmp->aux == AIR_CC_SLE ||
                     cmp->aux == AIR_CC_SGT || cmp->aux == AIR_CC_SGE;

  if (has_start && (has_if_conv || is_search_cfg ||
                    air_int_width(f->v[init].type) < 32 ||
                    !air_vp_cloneable(f, init, p, 0)))
    AIR_VP_REJ("cfg_start_uncloneable");
  if (air_int_width(f->v[cmp->b].type) < 32 ||
      !air_vp_cloneable(f, cmp->b, p, 0)) AIR_VP_REJ("cfg_limit_uncloneable");
  uint64_t lim_const;
  if (!has_start && air_cv_const(f, cmp->b, &lim_const)) {
    if (inclusive) {
      if (p->signed_header && (int64_t)lim_const < 0) AIR_VP_REJ("cfg_limit_neg");
      if (lim_const >= (uint64_t)INT64_MAX) AIR_VP_REJ("cfg_limit_max");
      p->has_const_trip = 1;
      p->const_trip = lim_const + 1u;
      p->limit_is_const = 1;
    } else {
      p->has_const_trip = 1;
      p->const_trip = lim_const;
    }
  } else if (inclusive) {
    p->limit_inclusive = 1;
  }

  /* Verify the unique induction update i = i + 1 (possibly wrapped in SEXT/ZEXT). */
  unsigned iv_set = UINT_MAX;
  for (unsigned mi = 0; mi < nmembers; ++mi) {
    unsigned k = members[mi];
    if (k == head) continue;
    const AirBlock *q = &f->block[k];
    for (unsigned i = q->start; i < q->end; ++i)
      if (f->v[i].op == AIR_VSET && f->v[i].imm == slot) {
        if (iv_set != UINT_MAX) AIR_VP_REJ("cfg_iv_multi_set");
        iv_set = i;
      }
  }
  if (iv_set == UINT_MAX) AIR_VP_REJ("cfg_iv_no_set");
  {
    /* Detect 32-bit wrap on IV update so the guard can cap max_count safely. */
    unsigned cur = f->v[iv_set].a;
    for (unsigned k = 0; k < 8; ++k) {
      const AirValue *v = &f->v[cur];
      if (v->op == AIR_SEXT && v->aux == 4) { p->iv_narrow_sign = 1; cur = v->a; continue; }
      if (v->op == AIR_ZEXT && v->aux == 4) { p->iv_narrow_sign = 2; cur = v->a; continue; }
      if (v->op == AIR_SEXT || v->op == AIR_ZEXT || v->op == AIR_COPY) { cur = v->a; continue; }
      break;
    }
    if (f->vars[slot].type == AIR_I32) p->iv_narrow_sign = 1;
    else if (f->vars[slot].type == AIR_U32) p->iv_narrow_sign = 2;
    const AirValue *inc = &f->v[cur];
    if (inc->op != AIR_ADD || air_int_width(inc->type) < 32) AIR_VP_REJ("cfg_iv_not_add");
    unsigned one = UINT_MAX;
    if (air_cv_is_index(f, inc->a, slot)) one = inc->b;
    else if (air_cv_is_index(f, inc->b, slot)) one = inc->a;
    else AIR_VP_REJ("cfg_iv_not_self");
    uint64_t step;
    if (!air_cv_const(f, one, &step) || step != 1) AIR_VP_REJ("cfg_iv_step_ne_1");
  }
#undef AIR_VP_REJ
  p->reject_reason = NULL;
  return 1;
}

/* Check if AirVar `slot` is ever read on any path reachable from `start_blk`
 * before being overwritten by an AIR_VSET to `slot`. */
static int air_vp_slot_live_at(const AirFunction *f, const AirVpCfg *cfg,
                               unsigned start_blk, unsigned slot) {
  const AirFlow *g = &cfg->flow;
  if (start_blk >= g->n) return 0;
  unsigned qh = 0, qt = 0;
  int found = 0;
  g->queued[start_blk] = 1;
  g->queue[qt++] = start_blk;
  while (qh < qt) {
    unsigned u = g->queue[qh++];
    const AirBlock *b = &f->block[u];
    int killed = 0;
    for (unsigned i = b->start; i < b->end; ++i) {
      if (f->v[i].op == AIR_VGET && f->v[i].imm == slot) { found = 1; break; }
      if (f->v[i].op == AIR_VSET && f->v[i].imm == slot) { killed = 1; break; }
    }
    if (found) break;
    if (killed) continue;
    for (unsigned e = g->off[u]; e < g->off[u + 1]; ++e) {
      unsigned dst = g->to[e];
      if (dst < g->n && !g->queued[dst]) {
        g->queued[dst] = 1;
        g->queue[qt++] = dst;
      }
    }
  }
  for (unsigned i = 0; i < qt; ++i) g->queued[g->queue[i]] = 0;
  return found;
}

/* A promoted countdown merge must preserve the accessed lane's low bits.
 * Do not interpret a narrower cast as the original unsigned lane value. */
static int air_vp_countdown_zext_at_least(const AirFunction *f,unsigned id,unsigned width) {
  for(unsigned k=0;k<8;++k){
    const AirValue *v=&f->v[id];
    if(v->op==AIR_COPY){id=v->a;continue;}
    if(v->op==AIR_ZEXT){if(v->aux<(int)width)return 0;id=v->a;continue;}
    if(v->op==AIR_SEXT)return 0;
    return 1;
  }
  return 0;
}

/* Match post-tested countdown pointer loops:
 *   do { m = *--p; *p = (Pos)(m >= k ? m - k : 0); } while (--n);
 * (e.g. zlib/deflate.c slide_hash). Populates `p` directly with recipes! */
static int air_vp_match_countdown(const AirFunction *f, const AirVpCfg *cfg,
                                  const AirAaFacts *facts, int have_aa,
                                  unsigned head, AirVpPlan *p) {
  unsigned hpreds[3];
  if (air_vp_cfg_preds(cfg, head, hpreds, 3) != 2) return 0;
  unsigned latch = UINT_MAX, pre = UINT_MAX;
  for (unsigned i = 0; i < 2; ++i) {
    unsigned pr = hpreds[i];
    if (f->block[pr].exit == AIR_JNZ && f->block[pr].target == head &&
        air_vp_cfg_dominates(cfg, f, head, pr)) {
      if (latch != UINT_MAX) return 0;
      latch = pr;
    } else {
      pre = pr;
    }
  }
  if (latch == UINT_MAX || pre == UINT_MAX || pre == head ||
      !air_vp_cfg_dominates(cfg, f, pre, head))
    return 0;
  unsigned loop_exit = air_jnz_false(&f->block[latch], latch);
  if (loop_exit >= f->nb || loop_exit == head) return 0;

  unsigned members[AIR_VP_MAX_LOOP_BLKS];
  unsigned nmembers = 0;
  if (!air_vp_cfg_natural_loop(cfg, f, head, latch, members, &nmembers))
    return 0;
  if (nmembers < 4) return 0; /* need diamond head -> {then, else} -> merge -> latch */

  /* Verify latch: `--n != 0` branching to `head` (fallthrough to `loop_exit`). */
  const AirBlock *lb = &f->block[latch];
  if (lb->end - lb->start > 16 || !air_vp_block_ops_ok(f, latch, 0, 1)) return 0;
  unsigned n_set = UINT_MAX;
  for (unsigned i = lb->start; i < lb->end; ++i) {
    if (f->v[i].op == AIR_VSET) {
      if (n_set != UINT_MAX) return 0;
      n_set = i;
    }
  }
  if (n_set == UINT_MAX) return 0;
  unsigned n_slot = (unsigned)f->v[n_set].imm;
  if (air_int_width(f->vars[n_slot].type) < 32) return 0;
  int iv_narrow = 0;
  unsigned dec_id = f->v[n_set].a;
  for (unsigned k = 0; k < 6; ++k) {
    const AirValue *v = &f->v[dec_id];
    if (v->op == AIR_ZEXT && v->aux == 4) { iv_narrow = 2; dec_id = v->a; continue; }
    if (v->op == AIR_SEXT && v->aux == 4) { iv_narrow = 1; dec_id = v->a; continue; }
    if (v->op == AIR_COPY || v->op == AIR_ZEXT || v->op == AIR_SEXT) { dec_id = v->a; continue; }
    break;
  }
  const AirValue *dec = &f->v[dec_id];
  uint64_t one = 0;
  if (dec->op == AIR_SUB) {
    if (!air_cv_is_index(f, dec->a, n_slot) || !air_cv_const(f, dec->b, &one) || one != 1)
      return 0;
  } else if (dec->op == AIR_ADD) {
    if (!((air_cv_is_index(f, dec->a, n_slot) && air_cv_const(f, dec->b, &one) && one == UINT64_MAX) ||
          (air_cv_is_index(f, dec->b, n_slot) && air_cv_const(f, dec->a, &one) && one == UINT64_MAX)))
      return 0;
  } else {
    return 0;
  }
  /* Latch exit condition must test `n_new != 0` (taken -> head). */
  unsigned lres = lb->result;
  int linv = 0;
  for (unsigned step = 0; step < 4; ++step) {
    if (f->v[lres].op == AIR_ZERO) { lres = f->v[lres].a; linv ^= 1; continue; }
    if (f->v[lres].op == AIR_COPY) { lres = f->v[lres].a; continue; }
    break;
  }
  const AirValue *lcmp = &f->v[lres];
  if (lcmp->op == AIR_ICMP && (lcmp->aux == AIR_CC_NE || lcmp->aux == AIR_CC_EQ)) {
    int take_nonzero = (lcmp->aux == AIR_CC_NE) ^ linv;
    if (!take_nonzero) return 0;
    unsigned lother = UINT_MAX;
    uint64_t lzero = 1;
    if (air_cv_const(f, lcmp->b, &lzero) && lzero == 0) lother = lcmp->a;
    else if (air_cv_const(f, lcmp->a, &lzero) && lzero == 0) lother = lcmp->b;
    if (lother == UINT_MAX || air_cv_core(f, lother) != dec_id) return 0;
  } else if (air_cv_core(f, lres) == dec_id && !linv) {
    /* Direct JNZ on decremented counter (nonzero -> head). */
  } else {
    return 0;
  }

  /* Verify `head` is a 2-sided diamond feeding `merge -> latch`:
   *   head (JNZ) -> [tramp] -> {then_blk, else_blk} -> merge_blk -> latch. */
  const AirBlock *hb = &f->block[head];
  unsigned fl_edge = hb->exit == AIR_JNZ ? air_jnz_false(hb, head) : UINT_MAX;
  if (hb->exit != AIR_JNZ || hb->target == fl_edge ||
      !air_vp_block_ops_ok(f, head, 1, 1))
    return 0;
  unsigned t_edge = hb->target;
  unsigned t = t_edge, fl = fl_edge;
  unsigned t_tramp = UINT_MAX, fl_tramp = UINT_MAX, dst_tmp;
  if (air_vp_cfg_pred_is1(cfg, t_edge, head) && air_vp_is_forwarder(f, t_edge, &dst_tmp)) {
    t_tramp = t_edge; t = dst_tmp;
  }
  if (air_vp_cfg_pred_is1(cfg, fl_edge, head) && air_vp_is_forwarder(f, fl_edge, &dst_tmp)) {
    fl_tramp = fl_edge; fl = dst_tmp;
  }
  unsigned t_pred = t_tramp != UINT_MAX ? t_tramp : head;
  unsigned fl_pred = fl_tramp != UINT_MAX ? fl_tramp : head;
  unsigned t_next = f->block[t].exit == AIR_JMP ? f->block[t].target :
                    f->block[t].exit == AIR_NEXT ? t + 1 : UINT_MAX;
  unsigned fl_next = f->block[fl].exit == AIR_JMP ? f->block[fl].target :
                     f->block[fl].exit == AIR_NEXT ? fl + 1 : UINT_MAX;
  if (t == fl || t_next == UINT_MAX || t_next != fl_next ||
      !air_vp_cfg_pred_is1(cfg, t, t_pred) ||
      !air_vp_cfg_pred_is1(cfg, fl, fl_pred) ||
      !air_vp_cfg_pred_is2(cfg, t_next, t, fl))
    return 0;
  unsigned merge_blk = t_next;
  unsigned m_next = f->block[merge_blk].exit == AIR_JMP ? f->block[merge_blk].target :
                    f->block[merge_blk].exit == AIR_NEXT ? merge_blk + 1 : UINT_MAX;
  if (m_next != latch || !air_vp_cfg_pred_is1(cfg, latch, merge_blk)) return 0;
  unsigned expected[7] = {head, t, fl, merge_blk, latch, t_tramp, fl_tramp};
  if (!air_vp_members_match(members, nmembers, expected, 7)) return 0;
  if (!air_vp_block_ops_ok(f, t, 1, 1) || !air_vp_block_ops_ok(f, fl, 1, 1) ||
      !air_vp_block_ops_ok(f, merge_blk, 1, 0))
    return 0;

  /* Inspect `head`: find `*--p` load (width 1 or 2, unsigned), pointer VSET,
   * optional local temp VSETs (`m_slot`, `dst_slot`, `tmp_addr_slot`), and
   * compare `m >= k` (or `m > k`). */
  unsigned load_id = UINT_MAX;
  for (unsigned i = hb->start; i < hb->end; ++i) {
    if (f->v[i].op == AIR_STORE) return 0;
    if (f->v[i].op == AIR_LOAD) {
      if (load_id != UINT_MAX) return 0;
      load_id = i;
    }
  }
  if (load_id == UINT_MAX) return 0;
  const AirValue *ld = &f->v[load_id];
  unsigned width = (unsigned)ld->aux & 15u;
  if ((width != 1 && width != 2) || ((unsigned)ld->aux & (16u | 32u)) != 0)
    return 0;

  /* Verify `ld->a` is `p_new = p - width` and `VSET(ptr_slot, p_new)` exists in `head`. */
  unsigned p_new = ld->a;
  const AirValue *p_expr = &f->v[p_new];
  unsigned ptr_slot = UINT_MAX;
  if (p_expr->op == AIR_ADD) {
    uint64_t delta = 0;
    if (f->v[air_cv_core(f, p_expr->a)].op == AIR_VGET &&
        air_cv_const(f, p_expr->b, &delta) && delta == (uint64_t)-(int64_t)width)
      ptr_slot = (unsigned)f->v[air_cv_core(f, p_expr->a)].imm;
    else if (f->v[air_cv_core(f, p_expr->b)].op == AIR_VGET &&
             air_cv_const(f, p_expr->a, &delta) && delta == (uint64_t)-(int64_t)width)
      ptr_slot = (unsigned)f->v[air_cv_core(f, p_expr->b)].imm;
  } else if (p_expr->op == AIR_SUB) {
    uint64_t delta = 0;
    if (f->v[air_cv_core(f, p_expr->a)].op == AIR_VGET &&
        air_cv_const(f, p_expr->b, &delta) && delta == width)
      ptr_slot = (unsigned)f->v[air_cv_core(f, p_expr->a)].imm;
  }
  if (ptr_slot == UINT_MAX || ptr_slot == n_slot ||
      air_int_width(f->vars[ptr_slot].type) != 64)
    return 0;

  /* Track VSETs in `head`: must update `ptr_slot = p_new`; other VSETs must be
   * dead at `loop_exit` and record `m_slot`, `dst_slot`, `tmp_slot`. */
  int saw_ptr_set = 0;
  unsigned m_slot = UINT_MAX, dst_slot = UINT_MAX, tmp_slot = UINT_MAX, m_rhs=UINT_MAX;
  int64_t tmp_frame_off = 0;
  for (unsigned i = hb->start; i < hb->end; ++i) {
    if (f->v[i].op != AIR_VSET) continue;
    unsigned sl = (unsigned)f->v[i].imm;
    unsigned rhs = f->v[i].a;
    if (sl == n_slot) return 0;
    if (sl == ptr_slot) {
      if (saw_ptr_set || rhs != p_new) return 0;
      saw_ptr_set = 1;
      continue;
    }
    if (air_vp_slot_live_at(f, cfg, loop_exit, sl)) return 0;
    if (air_cv_core(f, rhs) == load_id) {
      m_slot = sl; m_rhs=rhs;
    } else if (rhs == p_new || (f->v[air_cv_core(f, rhs)].op == AIR_VGET &&
                                f->v[air_cv_core(f, rhs)].imm == ptr_slot)) {
      dst_slot = sl;
    } else if (air_aa_frame_offset(f, rhs, &tmp_frame_off)) {
      tmp_slot = sl;
    } else {
      return 0;
    }
  }
  if (!saw_ptr_set) return 0;

  /* Verify `head` branch condition: `m >= k` or `m > k` (unsigned). */
  unsigned hrel;
  int hinv;
  if (!air_cv_relation(f, hb->result, &hrel, &hinv)) return 0;
  const AirValue *hcmp = &f->v[hrel];
  if (hcmp->op != AIR_ICMP) return 0;
  int cond_is_ge = 0, swap_arms = hinv;
  unsigned lhs_c = air_cv_core(f, hcmp->a), rhs_c = air_cv_core(f, hcmp->b);
  unsigned k_id = UINT_MAX;
  int a_is_m = (lhs_c == load_id) ||
               (m_slot != UINT_MAX && f->v[lhs_c].op == AIR_VGET && f->v[lhs_c].imm == m_slot);
  int b_is_m = (rhs_c == load_id) ||
               (m_slot != UINT_MAX && f->v[rhs_c].op == AIR_VGET && f->v[rhs_c].imm == m_slot);
  if (a_is_m && !b_is_m) {
    k_id = hcmp->b;
    if (hcmp->aux == AIR_CC_UGE || hcmp->aux == AIR_CC_UGT) cond_is_ge = 1;
    else if (hcmp->aux == AIR_CC_ULT || hcmp->aux == AIR_CC_ULE) { cond_is_ge = 1; swap_arms ^= 1; }
  } else if (b_is_m && !a_is_m) {
    k_id = hcmp->a;
    if (hcmp->aux == AIR_CC_ULE || hcmp->aux == AIR_CC_ULT) cond_is_ge = 1;
    else if (hcmp->aux == AIR_CC_UGT || hcmp->aux == AIR_CC_UGE) { cond_is_ge = 1; swap_arms ^= 1; }
  }
  if (!cond_is_ge || k_id == UINT_MAX) return 0;

  /* Verify `k_id` is loop-invariant and cloneable. */
  *p = (AirVpPlan){0};
  p->fn = f;
  p->head = head; p->body = head; p->latch = latch; p->pre = pre;
  p->index = n_slot; p->ptr_slot = ptr_slot; p->loop_exit = loop_exit;
  p->then_blk = swap_arms ? fl : t;
  p->else_blk = swap_arms ? t : fl;
  p->merge_blk = merge_blk;
  p->is_countdown = 1; p->ptr_backward = 1;
  p->iv_narrow_sign = iv_narrow;
  p->nmembers = nmembers;
  memcpy(p->members, members, nmembers * sizeof(unsigned));
  if (!air_vp_cloneable(f, k_id, p, 0)) return 0;

  /* Verify `then_blk` stores `m - k` into `tmp_slot`, `else_blk` stores `0` into
   * `tmp_slot`, and `merge_blk` loads from `tmp_slot` and stores `width` bytes
   * to `dst_slot`/`ptr_slot`. */
  const AirBlock *tb = &f->block[p->then_blk];
  const AirBlock *eb = &f->block[p->else_blk];
  const AirBlock *mb = &f->block[merge_blk];
  unsigned t_st = UINT_MAX, e_st = UINT_MAX, m_ld = UINT_MAX, m_st = UINT_MAX;
  /* Native CIR now places fixed temporary storage in the entry block;
     scoped promotion may turn the diamond's private frame temporary into
     one virtual slot. Prove the same closed two-arm definition and merge
     read in that case, rather than forcing it back through memory. */
  bool virt_tmp = tmp_slot == UINT_MAX;
  for (unsigned i = tb->start; i < tb->end; ++i) {
    AirOp op=f->v[i].op;
    if (op == AIR_LOAD || op == (virt_tmp ? AIR_STORE : AIR_VSET)) return 0;
    if (op == (virt_tmp ? AIR_VSET : AIR_STORE)) { if (t_st != UINT_MAX) return 0; t_st = i; }
  }
  for (unsigned i = eb->start; i < eb->end; ++i) {
    AirOp op=f->v[i].op;
    if (op == AIR_LOAD || op == (virt_tmp ? AIR_STORE : AIR_VSET)) return 0;
    if (op == (virt_tmp ? AIR_VSET : AIR_STORE)) { if (e_st != UINT_MAX) return 0; e_st = i; }
  }
  if (t_st == UINT_MAX || e_st == UINT_MAX) return 0;
  if (virt_tmp) {
    tmp_slot=(unsigned)f->v[t_st].imm;
    if (tmp_slot>=f->nvars || f->v[e_st].imm!=tmp_slot ||
        tmp_slot==n_slot || tmp_slot==ptr_slot || tmp_slot==m_slot || tmp_slot==dst_slot ||
        air_int_width(f->vars[tmp_slot].type)<32 ||
        air_vp_slot_live_at(f,cfg,loop_exit,tmp_slot)) return 0;
    /* The only loop-local accesses are the two definitions and the merge
       read. In particular neither arm reads any old value of the slot. */
    for (unsigned j=0;j<nmembers;++j) {
      const AirBlock *b=&f->block[members[j]];
      for (unsigned i=b->start;i<b->end;++i) {
        const AirValue *v=&f->v[i];
        if ((v->op!=AIR_VGET&&v->op!=AIR_VSET)||v->imm!=tmp_slot) continue;
        if (i==t_st||i==e_st) continue;
        if (members[j]!=merge_blk||v->op!=AIR_VGET||m_ld!=UINT_MAX) return 0;
        m_ld=i;
      }
    }
  }
  for (unsigned i = mb->start; i < mb->end; ++i) {
    if (f->v[i].op == AIR_LOAD) {
      if (virt_tmp || m_ld != UINT_MAX) return 0;
      m_ld = i;
    }
    if (f->v[i].op == AIR_STORE) { if (m_st != UINT_MAX) return 0; m_st = i; }
  }
  if (m_ld == UINT_MAX || m_st == UINT_MAX) return 0;
  if (!virt_tmp) {
    /* Check addresses: t_st, e_st, m_ld all use VGET(tmp_slot) at matching width. */
    unsigned tw = (unsigned)f->v[t_st].aux & 15u;
    if (((unsigned)f->v[e_st].aux & 15u) != tw || ((unsigned)f->v[m_ld].aux & 15u) != tw ||
        tw < width)
      return 0;
    if (f->v[air_cv_core(f, f->v[t_st].a)].op != AIR_VGET ||
        f->v[air_cv_core(f, f->v[t_st].a)].imm != tmp_slot ||
        f->v[air_cv_core(f, f->v[e_st].a)].op != AIR_VGET ||
        f->v[air_cv_core(f, f->v[e_st].a)].imm != tmp_slot ||
        f->v[air_cv_core(f, f->v[m_ld].a)].op != AIR_VGET ||
        f->v[air_cv_core(f, f->v[m_ld].a)].imm != tmp_slot)
      return 0;
  }
  unsigned then_value=virt_tmp?f->v[t_st].a:f->v[t_st].b;
  unsigned else_value=virt_tmp?f->v[e_st].a:f->v[e_st].b;
  /* Check `else_blk` stores 0. */
  uint64_t ez = 1;
  if (!air_cv_const(f, else_value, &ez) || ez != 0) return 0;
  /* Check `then_blk` stores `m - k`. */
  const AirValue *subv = &f->v[air_cv_core(f, then_value)];
  if (subv->op != AIR_SUB) return 0;
  unsigned sa = air_cv_core(f, subv->a);
  if (!(m_slot != UINT_MAX && f->v[sa].op == AIR_VGET && f->v[sa].imm == m_slot))
    return 0;
  if (virt_tmp) {
    /* The comparison and subtraction must see the same full unsigned lane
       and the same threshold expression, not merely the same cast core. */
    unsigned cmp_m=a_is_m?hcmp->a:hcmp->b;
    if(m_rhs==UINT_MAX || !air_vp_countdown_zext_at_least(f,m_rhs,width) ||
       !air_vp_countdown_zext_at_least(f,cmp_m,width) ||
       !air_vp_countdown_zext_at_least(f,subv->a,width) ||
       !air_vp_countdown_zext_at_least(f,then_value,width) ||
       !air_vp_countdown_zext_at_least(f,f->v[m_st].b,width) ||
       !air_vp_countdown_zext_at_least(f,f->v[m_st].a,8) ||
       !air_vp_same_expr(f,subv->b,k_id,0)) return 0;
  } else if (!air_vp_same_expr(f, air_cv_core(f, subv->b), air_cv_core(f, k_id), 0))
    return 0;
  /* Check `merge_blk` stores `m_ld` (width bytes) to `dst_slot` or `ptr_slot`. */
  if (((unsigned)f->v[m_st].aux & 15u) != width) return 0;
  if (air_cv_core(f, f->v[m_st].b) != m_ld) return 0;
  const AirValue *mst_a = &f->v[air_cv_core(f, f->v[m_st].a)];
  if (mst_a->op != AIR_VGET ||
      (mst_a->imm != ptr_slot && (dst_slot == UINT_MAX || mst_a->imm != dst_slot)))
    return 0;

  /* Build the single AIR_LANE_SUBUS recipe! */
  unsigned ai = air_vp_add_access(p, f, facts, have_aa, p_new, width, 0, 1, 0, m_st);
  uint64_t k_imm = 0;
  unsigned bi;
  if (air_cv_const(f, k_id, &k_imm)) {
    uint64_t max_l = (UINT64_C(1) << (width * 8)) - 1;
    if (k_imm > max_l) k_imm = max_l;
    bi = air_vp_add_bcast(p, f, UINT_MAX, k_imm, width, 0, 0);
  } else {
    bi = air_vp_add_bcast(p, f, k_id, 0, width, 0, 0);
    if (bi != UINT_MAX) p->bcasts[bi].clamp_max = 1;
  }
  if (ai == UINT_MAX || bi == UINT_MAX) return 0;
  if (!air_vp_emit_recipe(p, (AirVpRecipe){
        .kind = AIR_VPR_BIN, .dst = {AIR_VPO_MEM, ai},
        .lhs = {AIR_VPO_MEM, ai}, .rhs = {AIR_VPO_BCAST, bi},
        .width = width, .lane = AIR_LANE_SUBUS}))
    return 0;
  if (p->nrecipes == 0) return 0;
  p->nrt_checks = 0;
  p->aa_elided = 0;
  return 1;
}
typedef struct {
  const AirFunction *f;
  const AirAaFacts *facts;
  int have_aa;
  AirVpPlan *p;
  unsigned blk;
  unsigned blk_start;
  /* Memoized lowering of SSA values in `blk` (at their lowered width). */
  AirVpOpnd val_opnd[AIR_CV_MAX_BODY];
  unsigned val_width[AIR_CV_MAX_BODY];
  /* Loop-local VSET forwarding within `blk`. */
  unsigned local_slots[AIR_VP_MAX_LOCAL_SLOTS];
  unsigned local_vals[AIR_VP_MAX_LOCAL_SLOTS];
  unsigned nlocals;
  /* Loop-local private frame slot forwarding (unpromoted body locals). */
  int64_t local_frame_off[AIR_VP_MAX_LOCAL_SLOTS];
  unsigned local_frame_w[AIR_VP_MAX_LOCAL_SLOTS];
  unsigned local_frame_val[AIR_VP_MAX_LOCAL_SLOTS];
  unsigned nlocal_frames;
  /* Restrict loads inside conditional arms to unconditionally-accessed bases. */
  int in_cond_arm;
  unsigned uncond_bases[AIR_VP_MAX_ACCESSES];
  unsigned nuncond_bases;
  /* Arm store bases whose address is materialized unconditionally (and
   * NULL-checked) by the blend, with the first store id per base.  A load
   * from such a base is safe only if it precedes every store to it, so the
   * arm's program order is preserved. */
  unsigned arm_store_bases[AIR_VP_MAX_ACCESSES];
  unsigned arm_store_first[AIR_VP_MAX_ACCESSES];
  unsigned narm_store_bases;
  /* Expected element stride per loop iteration (1 = unit, 2/4 = unrolled lanes). */
  unsigned stride_elems;
  /* Minimum compute width for the current expression (0 = no constraint).
   * Set for store values so a byte tree containing a multiply/shift is
   * computed in wider lanes and truncated once at the store. */
  unsigned floor_w;
} AirVpLowerCtx;

static int air_vp_frame_private_to_block(const AirFunction *f, unsigned blk,
                                         int64_t off, unsigned width) {
  AirFrameRange r = {off, width, 1};
  for (unsigned k = 0; k < f->nb; ++k) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; ++i) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_FRAME_ADDR || v->op == AIR_COPY || v->op == AIR_NOP)
        continue;
      if (v->op == AIR_LOAD || v->op == AIR_STORE) {
        int64_t fo;
        if (air_aa_frame_offset(f, v->a, &fo)) {
          AirFrameRange o = {fo, (unsigned)v->aux & 15u, 1};
          if (air_aa_ranges_overlap(r, o)) {
            if (k != blk || fo != off || o.width != width) return 0;
          }
        }
        if (v->op == AIR_STORE && air_aa_frame_offset(f, v->b, &fo) && fo == off)
          return 0;
        continue;
      }
      if ((v->op == AIR_V128_LANE_MEM || v->op == AIR_V256_LANE_MEM) &&
          (air_lane_mem_kind((unsigned)v->aux)) == AIR_LANE_SPLAT)
        continue;
      if (v->op == AIR_CALL) {
        const AirCall *c = &f->calls[v->aux];
        int64_t fo;
        if ((!c->is_short && air_aa_frame_offset(f, v->a, &fo) && fo == off) ||
            (c->has_vargc_val && air_aa_frame_offset(f, c->vargc_val, &fo) && fo == off))
          return 0;
        for (unsigned j = 0; j < c->nargs; ++j)
          if (air_aa_frame_offset(f, f->call_args[c->arg_start + j].val, &fo) && fo == off)
            return 0;
        continue;
      }
      int ar = air_mode_arity(v->op, v->aux);
      int64_t fo;
      if ((ar >= 1 && air_aa_frame_offset(f, v->a, &fo) && fo == off) ||
          (ar >= 2 && air_aa_frame_offset(f, v->b, &fo) && fo == off) ||
          (ar == 3 && air_aa_frame_offset(f, v->c, &fo) && fo == off))
        return 0;
    }
    if (air_exit_has_value(b->exit)) {
      int64_t fo;
      if (air_aa_frame_offset(f, b->result, &fo) && fo == off) return 0;
    }
  }
  return 1;
}

static unsigned air_vp_resolve_local(const AirVpLowerCtx *ctx, unsigned id) {
  for (unsigned step = 0; step < 8; ++step) {
    const AirValue *v = &ctx->f->v[id];
    if (v->op == AIR_VGET) {
      for (unsigned j = 0; j < ctx->nlocals; ++j)
        if (ctx->local_slots[j] == v->imm) { id = ctx->local_vals[j]; goto next; }
    } else if (v->op == AIR_LOAD) {
      int64_t fo;
      if (air_aa_frame_offset(ctx->f, v->a, &fo)) {
        unsigned lw = (unsigned)v->aux & 15u;
        for (unsigned j = 0; j < ctx->nlocal_frames; ++j)
          if (ctx->local_frame_off[j] == fo && ctx->local_frame_w[j] == lw) {
            id = ctx->local_frame_val[j];
            goto next;
          }
      }
    }
    break;
  next:;
  }
  return id;
}

/* Infer the natural element width & signedness of an expression in `ctx->blk`
 * (0 if unknown / invariant). */
static unsigned air_vp_infer_width(const AirVpLowerCtx *ctx, unsigned id,
                                   int *is_signed_out, unsigned depth) {
  if (depth > 8) return 0;
  id = air_vp_resolve_local(ctx, id);
  const AirFunction *f = ctx->f;
  uint64_t cv;
  if (air_cv_const(f, id, &cv)) return 0;
  const AirValue *v = &f->v[id];
  if (v->op == AIR_LOAD) {
    unsigned w = (unsigned)v->aux & 15u;
    if (is_signed_out) *is_signed_out = ((unsigned)v->aux & 16u) != 0;
    return w;
  }
  if (v->op == AIR_FADD || v->op == AIR_FSUB || v->op == AIR_FMUL ||
      v->op == AIR_FDIV || v->op == AIR_FNEG || v->op == AIR_FMA ||
      v->op == AIR_I2F || v->op == AIR_U2F || v->op == AIR_FCONVERT)
    return v->type == AIR_F32 ? 4u : v->type == AIR_F64 ? 8u : 0u;
  if (v->op == AIR_COPY)
    return air_vp_infer_width(ctx, v->a, is_signed_out, depth + 1);
  if (v->op == AIR_ZEXT || v->op == AIR_SEXT) {
    unsigned ew = (unsigned)v->aux;
    unsigned iw = air_vp_infer_width(ctx, v->a, is_signed_out, depth + 1);
    if (is_signed_out) *is_signed_out = v->op == AIR_SEXT;
    if (ew == 1 || ew == 2 || ew == 4 || ew == 8)
      return (iw && iw < ew) ? iw : ew;
    return iw;
  }
  if (v->op == AIR_AND || v->op == AIR_OR || v->op == AIR_XOR ||
      v->op == AIR_ADD || v->op == AIR_SUB || v->op == AIR_MUL ||
      v->op == AIR_SHL || v->op == AIR_SHR || v->op == AIR_SAR) {
    int sa = 0, sb = 0;
    unsigned wa = air_vp_infer_width(ctx, v->a, &sa, depth + 1);
    unsigned wb = air_vp_infer_width(ctx, v->b, &sb, depth + 1);
    unsigned w = wa > wb ? wa : wb;
    if (is_signed_out) *is_signed_out = (wa >= wb) ? sa : sb;
    return w;
  }
  if (v->op == AIR_SELECT) {
    int sb = 0, sc = 0;
    unsigned wb = air_vp_infer_width(ctx, v->b, &sb, depth + 1);
    unsigned wc = air_vp_infer_width(ctx, v->c, &sc, depth + 1);
    if (is_signed_out) *is_signed_out = (wb >= wc) ? sb : sc;
    return wb > wc ? wb : wc;
  }
  return 0;
}

/* Check whether value `id` is provably zero-extended (want_signed==0) or
 * sign-extended (want_signed==1) from `w` bytes (w < 8). */
static int air_vp_has_ext(const AirVpLowerCtx *ctx, unsigned id, unsigned w,
                          int want_signed, unsigned depth) {
  if (w == 8) return 1;
  if (depth > 8) return 0;
  id = air_vp_resolve_local(ctx, id);
  const AirFunction *f = ctx->f;
  const AirValue *v = &f->v[id];
  if (v->op == AIR_COPY)
    return air_vp_has_ext(ctx, v->a, w, want_signed, depth + 1);
  if (w == 4 && ((v->type == AIR_U32 && !want_signed) ||
                 (v->type == AIR_I32 && want_signed)))
    return 1;
  if (v->op == AIR_LOAD) {
    unsigned lw = (unsigned)v->aux & 15u;
    int ls = ((unsigned)v->aux & 16u) != 0;
    if (lw > w) return 0;
    if (ls == want_signed) return 1; /* same extension kind at any wider w */
    if (lw < w && !ls) return 1; /* narrower unsigned fits in both signed & unsigned w */
    return 0;
  }
  if (v->op == AIR_ZEXT) {
    unsigned ew = (unsigned)v->aux;
    if (!want_signed && ew <= w) return 1;
    if (want_signed && ew < w) return 1;
    return air_vp_has_ext(ctx, v->a, w, want_signed, depth + 1);
  }
  if (v->op == AIR_SEXT) {
    unsigned ew = (unsigned)v->aux;
    if (want_signed && ew <= w) return 1;
    if (ew > w) return air_vp_has_ext(ctx, v->a, w, want_signed, depth + 1);
    return 0;
  }
  if (v->op == AIR_VGET && v->imm != ctx->p->index &&
      !air_vp_slot_written_in_loop(f, ctx->p, (unsigned)v->imm)) {
    /* Check if this loop-invariant slot has a single VSET whose RHS proves the extension. */
    unsigned def = UINT_MAX;
    int multi = 0;
    for (unsigned k = 0; k < f->nb && !multi; ++k) {
      const AirBlock *bk = &f->block[k];
      for (unsigned i = bk->start; i < bk->end; ++i)
        if (f->v[i].op == AIR_VSET && f->v[i].imm == v->imm) {
          if (def != UINT_MAX) { multi = 1; break; }
          def = f->v[i].a;
        }
    }
    if (!multi && def != UINT_MAX)
      return air_vp_has_ext(ctx, def, w, want_signed, depth + 1);
  }
  uint64_t u;
  if (air_cv_const(f, id, &u)) {
    if (!want_signed) return u < (UINT64_C(1) << (w * 8));
    int64_t s = (int64_t)u;
    int64_t lo = -(INT64_C(1) << (w * 8 - 1));
    int64_t hi = (INT64_C(1) << (w * 8 - 1)) - 1;
    return s >= lo && s <= hi;
  }
  if (v->op == AIR_AND && !want_signed) {
    uint64_t mask;
    if ((air_cv_const(f, v->b, &mask) && mask < (UINT64_C(1) << (w * 8))) ||
        (air_cv_const(f, v->a, &mask) && mask < (UINT64_C(1) << (w * 8))))
      return 1;
  }
  return 0;
}

static int air_vp_base_is_uncond(const AirVpLowerCtx *ctx, unsigned base_id) {
  for (unsigned i = 0; i < ctx->nuncond_bases; ++i)
    if (air_vp_same_root(ctx->f, ctx->uncond_bases[i], base_id)) return 1;
  return 0;
}

static int air_vp_lower_expr(AirVpLowerCtx *ctx, unsigned id, unsigned target_w,
                             AirVpOpnd pref_dst, AirVpOpnd *out, unsigned depth);

/* Minimum lane width an expression needs: multiplies and shifts have no byte
 * lane form, so a byte-valued tree containing them is computed in 16-bit lanes
 * and truncated once at its use.  Wrapping ops keep the low bytes exact, so
 * only the op set matters, not the operand signedness. */
static unsigned air_vp_min_compute_width(const AirVpLowerCtx *ctx, unsigned id,
                                         unsigned depth) {
  if (depth > 8) return 1;
  id = air_vp_resolve_local(ctx, id);
  const AirValue *v = &ctx->f->v[id];
  switch (v->op) {
  case AIR_MUL: case AIR_SHL: case AIR_SHR: case AIR_SAR:
    return 2;
  case AIR_COPY: case AIR_ZEXT: case AIR_SEXT:
    return air_vp_min_compute_width(ctx, v->a, depth + 1);
  case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_ADD: case AIR_SUB: {
    unsigned a = air_vp_min_compute_width(ctx, v->a, depth + 1);
    unsigned b = air_vp_min_compute_width(ctx, v->b, depth + 1);
    return a > b ? a : b;
  }
  case AIR_SELECT: {
    unsigned b = air_vp_min_compute_width(ctx, v->b, depth + 1);
    unsigned c = air_vp_min_compute_width(ctx, v->c, depth + 1);
    return b > c ? b : c;
  }
  default:
    return 1;
  }
}

/* Lower a scalar condition into a vector mask operand (all-1s where true at
 * lane width `mask_w`), setting *swap_arms = 1 when the mask is inverted. */
static int air_vp_lower_cond(AirVpLowerCtx *ctx, unsigned cond_id,
                             unsigned target_w, AirVpOpnd *mask_out,
                             int *swap_arms_out, unsigned depth) {
  if (depth > 8) return 0;
  const AirFunction *f = ctx->f;
  AirVpPlan *p = ctx->p;
  unsigned rel_id;
  int inv;
  if (!air_cv_relation(f, cond_id, &rel_id, &inv)) {
    /* Boolean truthiness: peel ZERO / (x EQ|NE 0) wrappers down to a value
     * and produce a zero-mask.  cond == (raw != 0) XOR truth_inv. */
    unsigned raw = cond_id;
    int truth_inv = 0;
    for (unsigned pass = 0; pass < 4; ++pass) {
      const AirValue *rv = &f->v[raw];
      if (rv->op == AIR_ZERO) { raw = rv->a; truth_inv ^= 1; continue; }
      if (rv->op == AIR_ICMP && (rv->aux == AIR_CC_EQ || rv->aux == AIR_CC_NE)) {
        unsigned other;
        const AirValue *z = air_vec_immediate_operand(f, rv, &other);
        uint64_t zv;
        if (z && air_cv_const(f, (unsigned)(z - f->v), &zv) && zv == 0) {
          truth_inv ^= rv->aux == AIR_CC_EQ;
          raw = other;
          continue;
        }
      }
      break;
    }
    if (f->v[raw].op == AIR_ICMP || air_vp_cloneable(f, raw, p, 0)) return 0;
    /* Zero test at target_w is exact when the value is representable in
     * target_w bytes either unsigned or signed: a nonzero multiple of
     * 2^(8w) fits neither range. */
    if (!air_vp_has_ext(ctx, raw, target_w, 0, 0) &&
        !air_vp_has_ext(ctx, raw, target_w, 1, 0)) return 0;
    AirVpOpnd lo;
    if (!air_vp_lower_expr(ctx, raw, target_w, (AirVpOpnd){0}, &lo, depth + 1))
      return 0;
    unsigned zb = air_vp_add_bcast(p, f, UINT_MAX, 0, target_w, 0, 0);
    unsigned mt = air_vp_alloc_temp(p);
    if (zb == UINT_MAX || mt == UINT_MAX) return 0;
    AirVpOpnd mask = {AIR_VPO_TEMP, mt};
    if (!air_vp_emit_recipe(p, (AirVpRecipe){
          .kind = AIR_VPR_CMP, .dst = mask, .lhs = lo,
          .rhs = {AIR_VPO_BCAST, zb}, .width = target_w, .lane = -1,
          .cmp_aux = target_w == 8 ? 9u : (unsigned)__builtin_ctz(target_w)}))
      return 0;
    *mask_out = mask;
    *swap_arms_out = truth_inv ? 0 : 1;
    return 1;
  }
  const AirValue *c = &f->v[rel_id];
  if (c->op != AIR_ICMP) return 0;

  int is_eq = c->aux == AIR_CC_EQ || c->aux == AIR_CC_NE;
  int is_s = c->aux == AIR_CC_SLT || c->aux == AIR_CC_SGT ||
             c->aux == AIR_CC_SLE || c->aux == AIR_CC_SGE;
  int is_u = c->aux == AIR_CC_ULT || c->aux == AIR_CC_UGT ||
             c->aux == AIR_CC_ULE || c->aux == AIR_CC_UGE;
  if (!is_eq && !is_s && !is_u) return 0;

  /* Require at least one loop-varying side. */
  int a_inv = air_vp_cloneable(f, c->a, p, 0);
  int b_inv = air_vp_cloneable(f, c->b, p, 0);
  if (a_inv && b_inv) return 0;

  /* Choose comparison lane width: must match target_w so masks align lane-for-lane. */
  unsigned cmp_w = target_w;
  if (!is_eq && cmp_w == 8) return 0; /* 64-bit ordered compare not in SSE2 */

  /* Validate signedness/zero-extension of operands when cmp_w < 8.
   * Note C integer promotion: comparing two unsigned 8/16-bit values uses a
   * signed 32-bit ICMP, which is mathematically identical to unsigned cmp_w. */
  if (is_s && cmp_w < 8) {
    int ok_s = air_vp_has_ext(ctx, c->a, cmp_w, 1, 0) &&
               air_vp_has_ext(ctx, c->b, cmp_w, 1, 0);
    if (!ok_s) {
      if (cmp_w < 4 &&
          air_vp_has_ext(ctx, c->a, cmp_w, 0, 0) &&
          air_vp_has_ext(ctx, c->b, cmp_w, 0, 0)) {
        is_s = 0;
        is_u = 1;
      } else {
        return 0;
      }
    }
  } else if (is_u && cmp_w < 8) {
    if (!air_vp_has_ext(ctx, c->a, cmp_w, 0, 0) ||
        !air_vp_has_ext(ctx, c->b, cmp_w, 0, 0)) return 0;
  } else if (is_eq && cmp_w < 8) {
    int ok_u = air_vp_has_ext(ctx, c->a, cmp_w, 0, 0) &&
               air_vp_has_ext(ctx, c->b, cmp_w, 0, 0);
    int ok_s = air_vp_has_ext(ctx, c->a, cmp_w, 1, 0) &&
               air_vp_has_ext(ctx, c->b, cmp_w, 1, 0);
    if (!ok_u && !ok_s) return 0;
  }

  /* Map relational predicate to {EQ, SGT} + operand swap + arm swap. */
  int swap_op = 0, swap_arms = inv;
  unsigned cmp_aux = 0;
  if (is_eq) {
    cmp_aux = cmp_w == 8 ? 9u : (unsigned)__builtin_ctz(cmp_w);
    if (c->aux == AIR_CC_NE) swap_arms ^= 1;
  } else {
    cmp_aux = 6u + (unsigned)__builtin_ctz(cmp_w); /* SGT */
    switch (c->aux) {
    case AIR_CC_SGT: case AIR_CC_UGT: break;
    case AIR_CC_SLT: case AIR_CC_ULT: swap_op = 1; break;
    case AIR_CC_SLE: case AIR_CC_ULE: swap_arms ^= 1; break;
    case AIR_CC_SGE: case AIR_CC_UGE: swap_op = 1; swap_arms ^= 1; break;
    default: return 0;
    }
  }

  unsigned lhs_id = swap_op ? c->b : c->a;
  unsigned rhs_id = swap_op ? c->a : c->b;
  AirVpOpnd lo, ro;
  /* For unsigned ordered compare, fold XOR signbit into broadcast operands for free! */
  if (is_u) {
    uint64_t sbit = UINT64_C(1) << (cmp_w * 8 - 1);
    if (air_vp_cloneable(f, lhs_id, p, 0)) {
      unsigned bi = air_vp_add_bcast(p, f, lhs_id, 0, cmp_w, 0, 1);
      if (bi == UINT_MAX) return 0;
      lo = (AirVpOpnd){AIR_VPO_BCAST, bi};
    } else {
      if (!air_vp_lower_expr(ctx, lhs_id, cmp_w, (AirVpOpnd){0}, &lo, depth + 1))
        return 0;
      unsigned sb = air_vp_add_bcast(p, f, UINT_MAX, sbit, cmp_w, 0, 0);
      unsigned t = air_vp_alloc_temp(p);
      if (sb == UINT_MAX || t == UINT_MAX) return 0;
      AirVpOpnd to = {AIR_VPO_TEMP, t};
      if (!air_vp_emit_recipe(p, (AirVpRecipe){
            .kind = AIR_VPR_BIN, .dst = to, .lhs = lo,
            .rhs = {AIR_VPO_BCAST, sb}, .width = cmp_w,
            .lane = -1, .bit = AIR_VEC_XOR}))
        return 0;
      lo = to;
    }
    if (air_vp_cloneable(f, rhs_id, p, 0)) {
      unsigned bi = air_vp_add_bcast(p, f, rhs_id, 0, cmp_w, 0, 1);
      if (bi == UINT_MAX) return 0;
      ro = (AirVpOpnd){AIR_VPO_BCAST, bi};
    } else {
      if (!air_vp_lower_expr(ctx, rhs_id, cmp_w, (AirVpOpnd){0}, &ro, depth + 1))
        return 0;
      unsigned sb = air_vp_add_bcast(p, f, UINT_MAX, sbit, cmp_w, 0, 0);
      unsigned t = air_vp_alloc_temp(p);
      if (sb == UINT_MAX || t == UINT_MAX) return 0;
      AirVpOpnd to = {AIR_VPO_TEMP, t};
      if (!air_vp_emit_recipe(p, (AirVpRecipe){
            .kind = AIR_VPR_BIN, .dst = to, .lhs = ro,
            .rhs = {AIR_VPO_BCAST, sb}, .width = cmp_w,
            .lane = -1, .bit = AIR_VEC_XOR}))
        return 0;
      ro = to;
    }
  } else {
    if (!air_vp_lower_expr(ctx, lhs_id, cmp_w, (AirVpOpnd){0}, &lo, depth + 1) ||
        !air_vp_lower_expr(ctx, rhs_id, cmp_w, (AirVpOpnd){0}, &ro, depth + 1))
      return 0;
  }

  unsigned mt = air_vp_alloc_temp(p);
  if (mt == UINT_MAX) return 0;
  AirVpOpnd mask = {AIR_VPO_TEMP, mt};
  if (!air_vp_emit_recipe(p, (AirVpRecipe){
        .kind = AIR_VPR_CMP, .dst = mask, .lhs = lo, .rhs = ro,
        .width = cmp_w, .lane = -1, .cmp_aux = cmp_aux}))
    return 0;
  *mask_out = mask;
  *swap_arms_out = swap_arms;
  return 1;
}

/* Emit a branchless blend: dst = (mask & t_op) | (~mask & f_op).
 * Exploits zero arms to emit a single ANDN or AND recipe. */
static int air_vp_emit_blend(AirVpPlan *p, AirVpOpnd dst, AirVpOpnd mask,
                             AirVpOpnd t_op, int t_is_zero,
                             AirVpOpnd f_op, int f_is_zero, unsigned width) {
  if (t_is_zero && f_is_zero) {
    unsigned zb = air_vp_add_bcast(p, NULL, UINT_MAX, 0, width, 0, 0);
    if (zb == UINT_MAX) return 0;
    return air_vp_emit_recipe(p, (AirVpRecipe){
      .kind = AIR_VPR_FILL, .dst = dst, .lhs = {AIR_VPO_BCAST, zb},
      .width = width, .lane = -1, .bit = AIR_VEC_OR});
  }
  if (t_is_zero) {
    return air_vp_emit_recipe(p, (AirVpRecipe){
      .kind = AIR_VPR_BIN, .dst = dst, .lhs = mask, .rhs = f_op,
      .width = width, .lane = AIR_LANE_ANDN});
  }
  if (f_is_zero) {
    return air_vp_emit_recipe(p, (AirVpRecipe){
      .kind = AIR_VPR_BIN, .dst = dst, .lhs = mask, .rhs = t_op,
      .width = width, .lane = -1, .bit = AIR_VEC_AND});
  }
  unsigned t1 = air_vp_alloc_temp(p), t2 = air_vp_alloc_temp(p);
  if (t1 == UINT_MAX || t2 == UINT_MAX) return 0;
  AirVpOpnd o1 = {AIR_VPO_TEMP, t1}, o2 = {AIR_VPO_TEMP, t2};
  if (!air_vp_emit_recipe(p, (AirVpRecipe){
        .kind = AIR_VPR_BIN, .dst = o1, .lhs = mask, .rhs = t_op,
        .width = width, .lane = -1, .bit = AIR_VEC_AND})) return 0;
  if (!air_vp_emit_recipe(p, (AirVpRecipe){
        .kind = AIR_VPR_BIN, .dst = o2, .lhs = mask, .rhs = f_op,
        .width = width, .lane = AIR_LANE_ANDN})) return 0;
  return air_vp_emit_recipe(p, (AirVpRecipe){
    .kind = AIR_VPR_BIN, .dst = dst, .lhs = o1, .rhs = o2,
    .width = width, .lane = -1, .bit = AIR_VEC_OR});
}

static int air_vp_decompose_iv_off(const AirVpLowerCtx *ctx, unsigned id,
                                   unsigned index, int64_t *stride_out,
                                   int64_t *off_out, unsigned depth) {
  if (depth > 8 || id >= ctx->f->nv) return 0;
  id = air_vp_resolve_local(ctx, id);
  const AirFunction *f = ctx->f;
  const AirValue *v = &f->v[id];
  if (v->op == AIR_VGET && v->imm == index) {
    *stride_out = 1; *off_out = 0;
    return 1;
  }
  uint64_t cv;
  if (air_cv_const(f, id, &cv)) {
    *stride_out = 0; *off_out = (int64_t)cv;
    return 1;
  }
  if (v->op == AIR_COPY || v->op == AIR_SEXT || v->op == AIR_ZEXT)
    return air_vp_address_wrapper_ok(f, v) &&
           air_vp_decompose_iv_off(ctx, v->a, index, stride_out, off_out, depth + 1);
  if (v->op == AIR_ADD) {
    int64_t sa, oa, sb, ob;
    if (!air_vp_decompose_iv_off(ctx, v->a, index, &sa, &oa, depth + 1) ||
        !air_vp_decompose_iv_off(ctx, v->b, index, &sb, &ob, depth + 1))
      return 0;
    *stride_out = sa + sb;
    *off_out = oa + ob;
    return 1;
  }
  if (v->op == AIR_SUB) {
    int64_t sa, oa, sb, ob;
    if (!air_vp_decompose_iv_off(ctx, v->a, index, &sa, &oa, depth + 1) ||
        !air_vp_decompose_iv_off(ctx, v->b, index, &sb, &ob, depth + 1) || sb != 0)
      return 0;
    *stride_out = sa;
    *off_out = oa - ob;
    return 1;
  }
  if (v->op == AIR_SHL) {
    uint64_t sh;
    int64_t sa, oa;
    if (!air_cv_const(f, v->b, &sh) || sh >= 16) return 0;
    if (!air_vp_decompose_iv_off(ctx, v->a, index, &sa, &oa, depth + 1)) return 0;
    *stride_out = sa << sh;
    *off_out = oa << sh;
    return 1;
  }
  if (v->op == AIR_MUL) {
    uint64_t c;
    int64_t sa, oa;
    if (air_cv_const(f, v->b, &c) && c <= 256 &&
        air_vp_decompose_iv_off(ctx, v->a, index, &sa, &oa, depth + 1)) {
      *stride_out = sa * (int64_t)c;
      *off_out = oa * (int64_t)c;
      return 1;
    }
    if (air_cv_const(f, v->a, &c) && c <= 256 &&
        air_vp_decompose_iv_off(ctx, v->b, index, &sa, &oa, depth + 1)) {
      *stride_out = sa * (int64_t)c;
      *off_out = oa * (int64_t)c;
      return 1;
    }
  }
  return 0;
}

/* Match `base + (index * stride_elems + lane_elems) * width` (byte-level affine
 * address). Supports both `base + ((x*K + l) * w)` and `(base + x*K*w) + l*w`. */
static int air_vp_affine_addr(const AirVpLowerCtx *ctx, unsigned id,
                              unsigned index, unsigned width,
                              unsigned *base_out, unsigned *stride_elems_out,
                              unsigned *lane_elems_out, unsigned depth) {
  if (depth > 4 || id >= ctx->f->nv) return 0;
  id = air_vp_resolve_local(ctx, id);
  const AirFunction *f = ctx->f;
  const AirValue *addr = &f->v[id];
  if (addr->op != AIR_ADD || air_int_width(addr->type) != 64) return 0;
  for (unsigned swap = 0; swap < 2; ++swap) {
    unsigned iv_part = swap ? addr->b : addr->a;
    unsigned root = swap ? addr->a : addr->b;
    int64_t bstride = 0, boff = 0;
    if (air_vp_decompose_iv_off(ctx, iv_part, index, &bstride, &boff, 0) &&
        bstride > 0 && (bstride % (int64_t)width) == 0 &&
        boff >= 0 && (boff % (int64_t)width) == 0 &&
        air_vp_cloneable(f, root, ctx->p, 0)) {
      *base_out = root;
      *stride_elems_out = (unsigned)(bstride / (int64_t)width);
      *lane_elems_out = (unsigned)(boff / (int64_t)width);
      return 1;
    }
  }
  /* Peel trailing constant byte displacement: (base + x*K*w) + l*w. */
  for (unsigned swap = 0; swap < 2; ++swap) {
    unsigned cpart = swap ? addr->a : addr->b;
    unsigned inner = swap ? addr->b : addr->a;
    uint64_t cv;
    if (air_cv_const(f, cpart, &cv) && cv < 256 && (cv % width) == 0) {
      unsigned b, se, le;
      if (air_vp_affine_addr(ctx, inner, index, width, &b, &se, &le, depth + 1)) {
        *base_out = b;
        *stride_elems_out = se;
        *lane_elems_out = le + (unsigned)(cv / width);
        return 1;
      }
    }
  }
  return 0;
}

/* Compute exact byte stride wrt `index` for any expression whose non-IV
 * subexpressions are loop-invariant cloneable. Returns 1 iff linear in `index`. */
static int air_vp_iv_byte_stride(const AirVpLowerCtx *ctx, unsigned id,
                                 unsigned index, int64_t *stride_out,
                                 unsigned depth) {
  if (depth > 8 || id >= ctx->f->nv) return 0;
  id = air_vp_resolve_local(ctx, id);
  const AirFunction *f = ctx->f;
  const AirValue *v = &f->v[id];
  if (v->op == AIR_VGET && v->imm == index) { *stride_out = 1; return 1; }
  if (air_vp_cloneable(f, id, ctx->p, 0)) { *stride_out = 0; return 1; }
  if (v->op == AIR_COPY || v->op == AIR_SEXT || v->op == AIR_ZEXT)
    return air_vp_address_wrapper_ok(f, v) &&
           air_vp_iv_byte_stride(ctx, v->a, index, stride_out, depth + 1);
  if (v->op == AIR_ADD) {
    int64_t sa, sb;
    if (!air_vp_iv_byte_stride(ctx, v->a, index, &sa, depth + 1) ||
        !air_vp_iv_byte_stride(ctx, v->b, index, &sb, depth + 1)) return 0;
    *stride_out = sa + sb;
    return 1;
  }
  if (v->op == AIR_SUB) {
    int64_t sa, sb;
    if (!air_vp_iv_byte_stride(ctx, v->a, index, &sa, depth + 1) ||
        !air_vp_iv_byte_stride(ctx, v->b, index, &sb, depth + 1) || sb != 0) return 0;
    *stride_out = sa;
    return 1;
  }
  if (v->op == AIR_SHL) {
    uint64_t sh; int64_t sa;
    if (!air_cv_const(f, v->b, &sh) || sh >= 16 ||
        !air_vp_iv_byte_stride(ctx, v->a, index, &sa, depth + 1)) return 0;
    *stride_out = sa << sh;
    return 1;
  }
  if (v->op == AIR_MUL) {
    uint64_t c; int64_t sa;
    if (air_cv_const(f, v->b, &c) && c <= 256 &&
        air_vp_iv_byte_stride(ctx, v->a, index, &sa, depth + 1)) {
      *stride_out = sa * (int64_t)c; return 1;
    }
    if (air_cv_const(f, v->a, &c) && c <= 256 &&
        air_vp_iv_byte_stride(ctx, v->b, index, &sa, depth + 1)) {
      *stride_out = sa * (int64_t)c; return 1;
    }
  }
  return 0;
}

/* Match loop-invariant contiguous lane address: `base + (inv_idx + lane) * width`. */
static int air_vp_inv_lane_addr(const AirVpLowerCtx *ctx, unsigned id,
                                unsigned width, unsigned *base_out,
                                unsigned *idx_out, unsigned *lane_out) {
  id = air_vp_resolve_local(ctx, id);
  const AirFunction *f = ctx->f;
  if (!air_vp_cloneable(f, id, ctx->p, 0)) return 0;
  const AirValue *addr = &f->v[id];
  if (addr->op != AIR_ADD || air_int_width(addr->type) != 64) return 0;
  for (unsigned swap = 0; swap < 2; ++swap) {
    unsigned root = swap ? addr->a : addr->b;
    unsigned scaled = air_cv_core(f, swap ? addr->b : addr->a);
    const AirValue *sv = &f->v[scaled];
    unsigned inner = UINT_MAX;
    uint64_t c;
    if (width == 1) {
      inner = scaled;
    } else if (sv->op == AIR_MUL) {
      if (air_cv_const(f, sv->b, &c) && c == width) inner = sv->a;
      else if (air_cv_const(f, sv->a, &c) && c == width) inner = sv->b;
    } else if (sv->op == AIR_SHL && air_cv_const(f, sv->b, &c) &&
               c == (unsigned)__builtin_ctz(width)) {
      inner = sv->a;
    }
    if (inner == UINT_MAX) continue;
    inner = air_cv_core(f, inner);
    const AirValue *iv = &f->v[inner];
    if (iv->op == AIR_ADD) {
      if (air_cv_const(f, iv->b, &c) && c < 16) {
        *base_out = root; *idx_out = air_cv_core(f, iv->a); *lane_out = (unsigned)c;
        return 1;
      }
      if (air_cv_const(f, iv->a, &c) && c < 16) {
        *base_out = root; *idx_out = air_cv_core(f, iv->b); *lane_out = (unsigned)c;
        return 1;
      }
    }
    *base_out = root; *idx_out = inner; *lane_out = 0;
    return 1;
  }
  return 0;
}

static int air_vp_isomorphic_lane(const AirVpLowerCtx *ctx, unsigned a_id,
                                  unsigned b_id, unsigned stride_k,
                                  unsigned lane_l, unsigned depth) {
  if (depth > 10) return 0;
  a_id = air_vp_resolve_local(ctx, a_id);
  b_id = air_vp_resolve_local(ctx, b_id);
  const AirFunction *f = ctx->f;
  const AirValue *va = &f->v[a_id], *vb = &f->v[b_id];
  if (air_vp_cloneable(f, a_id, ctx->p, 0) && air_vp_cloneable(f, b_id, ctx->p, 0))
    return air_vp_same_expr(f, a_id, b_id, 0);
  if (va->op != vb->op || va->type != vb->type || va->aux != vb->aux) return 0;
  if (va->op == AIR_LOAD) {
    unsigned lw = (unsigned)va->aux & 15u;
    /* Shared per-iteration scalar load splatted across all K lanes (e.g., coeff[k]). */
    if (a_id == b_id && stride_k == 4 && lw == 4) {
      int64_t bs = 0;
      if (air_vp_cloneable_iv(f, va->a, ctx->p, 1, 0) &&
          air_vp_iv_byte_stride(ctx, va->a, ctx->p->index, &bs, 0) &&
          bs == (int64_t)lw)
        return 1;
    }
    /* Loop-invariant contiguous K-lane vector load (e.g., decode[in_idx + 0..3]). */
    if (stride_k == 4 && lw == 4) {
      unsigned ba, ia, la, bb, ib, lb;
      if (air_vp_inv_lane_addr(ctx, va->a, lw, &ba, &ia, &la) &&
          air_vp_inv_lane_addr(ctx, vb->a, lw, &bb, &ib, &lb) &&
          la == 0 && lb == lane_l &&
          air_vp_same_root(f, ba, bb) && air_vp_same_expr(f, ia, ib, 0))
        return 1;
    }
    unsigned ba, sa, la, bb, sb, lb;
    if (!air_vp_affine_addr(ctx, va->a, ctx->p->index, lw, &ba, &sa, &la, 0) ||
        !air_vp_affine_addr(ctx, vb->a, ctx->p->index, lw, &bb, &sb, &lb, 0))
      return 0;
    return sa == stride_k && sb == stride_k && la == 0 && lb == lane_l &&
           air_vp_same_root(f, ba, bb);
  }
  int ar = air_mode_arity(va->op, va->aux);
  if (ar == 1)
    return air_vp_isomorphic_lane(ctx, va->a, vb->a, stride_k, lane_l, depth + 1);
  if (ar == 2) {
    if (air_vp_isomorphic_lane(ctx, va->a, vb->a, stride_k, lane_l, depth + 1) &&
        air_vp_isomorphic_lane(ctx, va->b, vb->b, stride_k, lane_l, depth + 1))
      return 1;
    if (va->op == AIR_ADD || va->op == AIR_MUL || va->op == AIR_AND ||
        va->op == AIR_OR || va->op == AIR_XOR || va->op == AIR_FADD ||
        va->op == AIR_FMUL) {
      return air_vp_isomorphic_lane(ctx, va->a, vb->b, stride_k, lane_l, depth + 1) &&
             air_vp_isomorphic_lane(ctx, va->b, vb->a, stride_k, lane_l, depth + 1);
    }
  }
  return 0;
}

static int air_vp_lower_expr(AirVpLowerCtx *ctx, unsigned id, unsigned target_w,
                             AirVpOpnd pref_dst, AirVpOpnd *out, unsigned depth) {
  if (depth > 10) return 0;
  id = air_vp_resolve_local(ctx, id);
  const AirFunction *f = ctx->f;
  AirVpPlan *p = ctx->p;
  const AirValue *v = &f->v[id];

  /* Check memoized result in current block if width matches. */
  if (id >= ctx->blk_start && id - ctx->blk_start < AIR_CV_MAX_BODY) {
    unsigned rel = id - ctx->blk_start;
    if (ctx->val_opnd[rel].kind != AIR_VPO_NONE && ctx->val_width[rel] == target_w) {
      *out = ctx->val_opnd[rel];
      return 1;
    }
  }

  /* Loop-invariant value -> broadcast slot (integer or float). */
  if (air_vp_cloneable(f, id, p, 0)) {
    int is_flt = v->type == AIR_F32 || v->type == AIR_F64;
    if (is_flt) {
      unsigned fw = v->type == AIR_F32 ? 4u : 8u;
      if (fw != target_w) return 0;
      unsigned bi = (v->op == AIR_IMM)
          ? air_vp_add_bcast_ex(p, f, UINT_MAX, v->imm, target_w, 0, 0, 1)
          : air_vp_add_bcast_ex(p, f, id, 0, target_w, 0, 0, 1);
      if (bi == UINT_MAX) return 0;
      *out = (AirVpOpnd){AIR_VPO_BCAST, bi};
      return 1;
    }
    uint64_t imm;
    unsigned bi;
    if (air_cv_const(f, id, &imm))
      bi = air_vp_add_bcast(p, f, UINT_MAX, imm, target_w, 0, 0);
    else
      bi = air_vp_add_bcast(p, f, id, 0, target_w, 0, 0);
    if (bi == UINT_MAX) return 0;
    *out = (AirVpOpnd){AIR_VPO_BCAST, bi};
    return 1;
  }

  /* Direct memory load (integer or float). */
  if (v->op == AIR_LOAD) {
    unsigned lw = (unsigned)v->aux & 15u;
    int ls = ((unsigned)v->aux & 16u) != 0;
    int is_flt = ((unsigned)v->aux & 32u) != 0;
    if (lw != 1 && lw != 2 && lw != 4 && lw != 8) return 0;
    if (is_flt && lw != target_w) return 0;
    unsigned base;
    unsigned want_se = ctx->stride_elems > 1 ? ctx->stride_elems : 1u;
    unsigned se = 0, le = 0;
    if (!air_vp_affine_addr(ctx, v->a, p->index, lw, &base, &se, &le, 0) ||
        se != want_se || le != 0) {
      /* In 4-lane RGBA mode (`stride_elems == 4, lw == 4`), also recognize:
       *   1. Loop-invariant contiguous 4-lane vector (`decode[in_idx + 0..3]`),
       *   2. Per-iteration scalar load splatted across all 4 lanes (`coeff[k]`). */
      if (ctx->stride_elems == 4 && lw == 4 && lw == target_w && !ctx->in_cond_arm) {
        unsigned iba, iidx, ila;
        if (air_vp_inv_lane_addr(ctx, v->a, lw, &iba, &iidx, &ila) && ila == 0) {
          unsigned ai = air_vp_add_access(p, f, ctx->facts, ctx->have_aa, v->a, lw,
                                          ls, 0, 0, id);
          if (ai == UINT_MAX) return 0;
          p->accesses[ai].is_inv_vec = 1;
          *out = (AirVpOpnd){AIR_VPO_MEM, ai};
          return 1;
        }
        int64_t bs = 0;
        if (air_vp_cloneable_iv(f, v->a, p, 1, 0) &&
            air_vp_iv_byte_stride(ctx, v->a, p->index, &bs, 0) && bs == 4) {
          unsigned ai = air_vp_add_access(p, f, ctx->facts, ctx->have_aa, v->a, lw,
                                          ls, 0, 0, id);
          unsigned t = air_vp_alloc_temp(p);
          if (ai == UINT_MAX || t == UINT_MAX) return 0;
          p->accesses[ai].is_scalar_splat = 1;
          AirVpOpnd dst = {AIR_VPO_TEMP, t};
          if (!air_vp_emit_recipe(p, (AirVpRecipe){
                .kind = AIR_VPR_SPLAT_LOAD, .dst = dst, .lhs = {AIR_VPO_MEM, ai},
                .width = lw, .lane = AIR_LANE_SPLAT}))
            return 0;
          if (id >= ctx->blk_start && id - ctx->blk_start < AIR_CV_MAX_BODY) {
            ctx->val_opnd[id - ctx->blk_start] = dst;
            ctx->val_width[id - ctx->blk_start] = target_w;
          }
          *out = dst;
          return 1;
        }
      }
      return 0;
    }
    if (ctx->in_cond_arm && !air_vp_base_is_uncond(ctx, base)) {
      int ok = 0;
      for (unsigned k = 0; k < ctx->narm_store_bases; ++k)
        if (id < ctx->arm_store_first[k] &&
            air_vp_same_root(f, ctx->arm_store_bases[k], base)) { ok = 1; break; }
      if (!ok) return 0;
    }
    unsigned ai = air_vp_add_access(p, f, ctx->facts, ctx->have_aa, base, lw,
                                    ls, 0, 0, id);
    if (ai == UINT_MAX) return 0;
    AirVpOpnd mem = {AIR_VPO_MEM, ai};
    if (lw == target_w) {
      *out = mem;
      return 1;
    }
    AirVpOpnd dst = pref_dst;
    if (dst.kind == AIR_VPO_NONE) {
      unsigned t = air_vp_alloc_temp(p);
      if (t == UINT_MAX) return 0;
      dst = (AirVpOpnd){AIR_VPO_TEMP, t};
    }
    if (lw < target_w) {
      if (!air_vp_emit_recipe(p, (AirVpRecipe){
            .kind = AIR_VPR_WIDEN, .dst = dst, .lhs = mem,
            .width = target_w, .src_width = lw, .is_signed = ls,
            .lane = ls ? AIR_LANE_WIDEN_S : AIR_LANE_WIDEN_Z}))
        return 0;
    } else {
      if (!air_vp_emit_recipe(p, (AirVpRecipe){
            .kind = AIR_VPR_NARROW, .dst = dst, .lhs = mem,
            .width = target_w, .src_width = lw, .lane = AIR_LANE_NARROW}))
        return 0;
    }
    *out = dst;
    return 1;
  }

  if (v->op == AIR_COPY)
    return air_vp_lower_expr(ctx, v->a, target_w, pref_dst, out, depth + 1);

  if (v->op == AIR_ZEXT || v->op == AIR_SEXT) {
    unsigned ew = (unsigned)v->aux;
    if (ew == 1 || ew == 2 || ew == 4 || ew == 8) {
      if (ew >= target_w) {
        /* Extension above target_w does not affect the low target_w bytes. */
        return air_vp_lower_expr(ctx, v->a, target_w, pref_dst, out, depth + 1);
      }
      /* True widening conversion from ew -> target_w. */
      int is_s = v->op == AIR_SEXT;
      AirVpOpnd inner;
      if (!air_vp_lower_expr(ctx, v->a, ew, (AirVpOpnd){0}, &inner, depth + 1))
        return 0;
      AirVpOpnd dst = pref_dst;
      if (dst.kind == AIR_VPO_NONE) {
        unsigned t = air_vp_alloc_temp(p);
        if (t == UINT_MAX) return 0;
        dst = (AirVpOpnd){AIR_VPO_TEMP, t};
      }
      if (!air_vp_emit_recipe(p, (AirVpRecipe){
            .kind = AIR_VPR_WIDEN, .dst = dst, .lhs = inner,
            .width = target_w, .src_width = ew, .is_signed = is_s,
            .lane = is_s ? AIR_LANE_WIDEN_S : AIR_LANE_WIDEN_Z}))
        return 0;
      *out = dst;
      return 1;
    }
    return air_vp_lower_expr(ctx, v->a, target_w, pref_dst, out, depth + 1);
  }

  /* Unary integer negate / bitwise not (wrapping at the target width). */
  if (v->op == AIR_NEG || v->op == AIR_BNOT) {
    AirVpOpnd lo;
    if (!air_vp_lower_expr(ctx, v->a, target_w, (AirVpOpnd){0}, &lo, depth + 1))
      return 0;
    uint64_t imm = v->op == AIR_BNOT ? UINT64_MAX : 0;
    unsigned bi = air_vp_add_bcast(p, f, UINT_MAX, imm, target_w, 0, 0);
    if (bi == UINT_MAX) return 0;
    AirVpOpnd dst = pref_dst;
    if (dst.kind == AIR_VPO_NONE) {
      unsigned t = air_vp_alloc_temp(p);
      if (t == UINT_MAX) return 0;
      dst = (AirVpOpnd){AIR_VPO_TEMP, t};
    }
    AirVpOpnd bb = {AIR_VPO_BCAST, bi};
    int ok = v->op == AIR_NEG
        ? air_vp_emit_recipe(p, (AirVpRecipe){
              .kind = AIR_VPR_BIN, .dst = dst, .lhs = bb, .rhs = lo,
              .width = target_w, .lane = AIR_LANE_SUB})
        : air_vp_emit_recipe(p, (AirVpRecipe){
              .kind = AIR_VPR_BIN, .dst = dst, .lhs = lo, .rhs = bb,
              .width = target_w, .lane = -1, .bit = AIR_VEC_XOR});
    if (!ok) return 0;
    if (id >= ctx->blk_start && id - ctx->blk_start < AIR_CV_MAX_BODY &&
        dst.kind == AIR_VPO_TEMP) {
      ctx->val_opnd[id - ctx->blk_start] = dst;
      ctx->val_width[id - ctx->blk_start] = target_w;
    }
    *out = dst;
    return 1;
  }

  /* Ternary / AIR_SELECT inside body. */
  if (v->op == AIR_SELECT) {
    /* Integer min/max is exact when the selected values are the same two
     * ordered comparison inputs, and their extension proves dword order.
     * Neither a costed source select (aux=0) nor an explicit branchless
     * select (aux=1) changes integer lane semantics.  Keep other select
     * expressions on the existing mask/blend path. */
    if(target_w==4 && (unsigned)v->aux<=1 && !air_is_float_type(v->type) &&
       (f->target_features&AIR_FEATURE_SSE4_1)) {
      unsigned rel; int inv;
      if(air_cv_relation(f,v->a,&rel,&inv)) {
        const AirValue *cmp=&f->v[rel];
        int lt=cmp->aux==AIR_CC_SLT||cmp->aux==AIR_CC_SLE||cmp->aux==AIR_CC_ULT||cmp->aux==AIR_CC_ULE;
        int gt=cmp->aux==AIR_CC_SGT||cmp->aux==AIR_CC_SGE||cmp->aux==AIR_CC_UGT||cmp->aux==AIR_CC_UGE;
        int sign=cmp->aux==AIR_CC_SLT||cmp->aux==AIR_CC_SLE||cmp->aux==AIR_CC_SGT||cmp->aux==AIR_CC_SGE;
        unsigned ca=air_vp_resolve_local(ctx,cmp->a),cb=air_vp_resolve_local(ctx,cmp->b);
        unsigned va=air_vp_resolve_local(ctx,inv?v->c:v->b),vb=air_vp_resolve_local(ctx,inv?v->b:v->c);
        int direct=va==ca&&vb==cb,reverse=va==cb&&vb==ca;
        if((lt||gt)&&(direct||reverse)&&air_vp_has_ext(ctx,ca,4,sign,0)&&air_vp_has_ext(ctx,cb,4,sign,0)&&
           getenv("AIR_EXPERIMENTAL_C_MINMAX_SELECT")) {
          AirVpOpnd a,b,dst=pref_dst;
          if(!air_vp_lower_expr(ctx,ca,4,(AirVpOpnd){0},&a,depth+1)||
             !air_vp_lower_expr(ctx,cb,4,(AirVpOpnd){0},&b,depth+1))return 0;
          if(dst.kind==AIR_VPO_NONE) {
            unsigned tmp=air_vp_alloc_temp(p);if(tmp==UINT_MAX)return 0;
            dst=(AirVpOpnd){AIR_VPO_TEMP,tmp};
          }
          int min=(lt&&direct)||(gt&&reverse);
          int lane=min?(sign?AIR_LANE_MIN_S:AIR_LANE_MIN_U):(sign?AIR_LANE_MAX_S:AIR_LANE_MAX_U);
          if(!air_vp_emit_recipe(p,(AirVpRecipe){.kind=AIR_VPR_BIN,.dst=dst,.lhs=a,.rhs=b,.width=4,.lane=lane}))return 0;
          *out=dst;return 1;
        }
      }
    }
    AirVpOpnd mask;
    int swap_arms = 0;
    if (!air_vp_lower_cond(ctx, v->a, target_w, &mask, &swap_arms, depth + 1))
      return 0;
    unsigned tid = swap_arms ? v->c : v->b;
    unsigned fid = swap_arms ? v->b : v->c;
    uint64_t ti = 1, fi = 1;
    int tz = air_cv_const(f, tid, &ti) && ti == 0;
    int fz = air_cv_const(f, fid, &fi) && fi == 0;
    AirVpOpnd to = {0}, fo = {0};
    if (!tz && !air_vp_lower_expr(ctx, tid, target_w, (AirVpOpnd){0}, &to, depth + 1))
      return 0;
    if (!fz && !air_vp_lower_expr(ctx, fid, target_w, (AirVpOpnd){0}, &fo, depth + 1))
      return 0;
    AirVpOpnd dst = pref_dst;
    if (dst.kind == AIR_VPO_NONE) {
      unsigned t = air_vp_alloc_temp(p);
      if (t == UINT_MAX) return 0;
      dst = (AirVpOpnd){AIR_VPO_TEMP, t};
    }
    if (!air_vp_emit_blend(p, dst, mask, to, tz, fo, fz, target_w)) return 0;
    *out = dst;
    return 1;
  }

  /* Unary floating-point negation: XOR with IEEE-754 sign bit. */
  if (v->op == AIR_FNEG) {
    unsigned fw = v->type == AIR_F32 ? 4u : v->type == AIR_F64 ? 8u : 0u;
    if (fw != target_w) return 0;
    AirVpOpnd lo;
    if (!air_vp_lower_expr(ctx, v->a, fw, (AirVpOpnd){0}, &lo, depth + 1)) return 0;
    uint64_t sbit = fw == 4 ? UINT64_C(0x80000000) : (UINT64_C(1) << 63);
    unsigned sb = air_vp_add_bcast(p, f, UINT_MAX, sbit, fw, 0, 0);
    if (sb == UINT_MAX) return 0;
    AirVpOpnd dst = pref_dst;
    if (dst.kind == AIR_VPO_NONE) {
      unsigned t = air_vp_alloc_temp(p);
      if (t == UINT_MAX) return 0;
      dst = (AirVpOpnd){AIR_VPO_TEMP, t};
    }
    if (!air_vp_emit_recipe(p, (AirVpRecipe){
          .kind = AIR_VPR_BIN, .dst = dst, .lhs = lo,
          .rhs = {AIR_VPO_BCAST, sb}, .width = fw,
          .lane = -1, .bit = AIR_VEC_XOR}))
      return 0;
    if (id >= ctx->blk_start && id - ctx->blk_start < AIR_CV_MAX_BODY &&
        dst.kind == AIR_VPO_TEMP) {
      ctx->val_opnd[id - ctx->blk_start] = dst;
      ctx->val_width[id - ctx->blk_start] = target_w;
    }
    *out = dst;
    return 1;
  }

  /* Integer-to-F32 widening conversion (e.g. stb u8/i8/u16/i16/i32 -> f32). */
  if ((v->op == AIR_I2F || v->op == AIR_U2F || v->op == AIR_FCONVERT) &&
      v->type == AIR_F32 && target_w == 4u) {
    unsigned cvt_id = id;
    int via_f64 = 0;
    if (v->op == AIR_FCONVERT) {
      if (v->a < ctx->blk_start || v->a >= f->nv) return 0;
      const AirValue *iv = &f->v[v->a];
      if ((iv->op != AIR_I2F && iv->op != AIR_U2F) || iv->type != AIR_F64)
        return 0;
      cvt_id = v->a;
      via_f64 = 1;
    }
    const AirValue *cv = &f->v[cvt_id];
    unsigned src_id = cv->a;
    int explicit_sext = 0, explicit_zext = 0;
    for (unsigned step = 0; step < 6u && src_id >= ctx->blk_start && src_id < f->nv; ++step) {
      const AirValue *sv = &f->v[src_id];
      if (sv->op == AIR_COPY) { src_id = sv->a; continue; }
      if (sv->op == AIR_SEXT && (sv->aux == 1 || sv->aux == 2 || sv->aux == 4)) {
        explicit_sext = 1; explicit_zext = 0; src_id = sv->a; continue;
      }
      if (sv->op == AIR_ZEXT && (sv->aux == 1 || sv->aux == 2 || sv->aux == 4)) {
        explicit_zext = 1; explicit_sext = 0; src_id = sv->a; continue;
      }
      break;
    }
    if (src_id >= ctx->blk_start && src_id < f->nv && f->v[src_id].op == AIR_LOAD) {
      const AirValue *ld = &f->v[src_id];
      unsigned lw = (unsigned)ld->aux & 15u;
      int ls = ((unsigned)ld->aux & 16u) != 0;
      int is_flt = ((unsigned)ld->aux & 32u) != 0;
      int is_s = explicit_sext ? 1 : (explicit_zext ? 0 : ls);
      int exact = !is_flt &&
                  ((lw == 1u || lw == 2u) ||
                   (lw == 4u && !via_f64 && cv->op == AIR_I2F && is_s));
      if (exact) {
        unsigned base, se = 0, le = 0;
        unsigned want_se = ctx->stride_elems > 1 ? ctx->stride_elems : 1u;
        if (air_vp_affine_addr(ctx, ld->a, p->index, lw, &base, &se, &le, 0) &&
            se == want_se && le == 0) {
          if (ctx->in_cond_arm && !air_vp_base_is_uncond(ctx, base)) return 0;
          unsigned ai = air_vp_add_access(p, f, ctx->facts, ctx->have_aa, base,
                                          lw, is_s, 0, 0, src_id);
          if (ai == UINT_MAX) return 0;
          AirVpOpnd dst = pref_dst;
          if (dst.kind == AIR_VPO_NONE) {
            unsigned t = air_vp_alloc_temp(p);
            if (t == UINT_MAX) return 0;
            dst = (AirVpOpnd){AIR_VPO_TEMP, t};
          }
          if (!air_vp_emit_recipe(p, (AirVpRecipe){
                .kind = AIR_VPR_I2F, .dst = dst, .lhs = {AIR_VPO_MEM, ai},
                .width = 4u, .src_width = lw, .is_signed = is_s,
                .lane = AIR_LANE_I32_TO_F32}))
            return 0;
          if (id >= ctx->blk_start && id - ctx->blk_start < AIR_CV_MAX_BODY &&
              dst.kind == AIR_VPO_TEMP) {
            ctx->val_opnd[id - ctx->blk_start] = dst;
            ctx->val_width[id - ctx->blk_start] = target_w;
          }
          *out = dst;
          return 1;
        }
      }
    }
    return 0;
  }

  /* Preserve the scalar source's explicit fused operation, including the
   * scalar tail. Never infer contraction from ordinary FMUL/FADD (two roundings).
   * Start with an unconditional direct store and three ordinary memory
   * operands; no deferred/shared expression or effect duplication. */
  if(v->op==AIR_FMA) {
    unsigned fw=v->type==AIR_F32?4u:v->type==AIR_F64?8u:0u;
    AirVpOpnd a,b,c;
    if(v->imm!=AIR_FMA_ALLOW_PACK||fw!=target_w||!(f->target_features&AIR_FEATURE_X64_FMA3_AOT)||p->has_if_conv||
       ctx->in_cond_arm||pref_dst.kind!=AIR_VPO_MEM||p->nrecipes||
       !air_vp_lower_expr(ctx,v->a,fw,(AirVpOpnd){0},&a,depth+1)||
       !air_vp_lower_expr(ctx,v->b,fw,(AirVpOpnd){0},&b,depth+1)||
       !air_vp_lower_expr(ctx,v->c,fw,(AirVpOpnd){0},&c,depth+1)||p->nrecipes||
       (a.kind!=AIR_VPO_MEM&&a.kind!=AIR_VPO_BCAST)||
       (b.kind!=AIR_VPO_MEM&&b.kind!=AIR_VPO_BCAST)||
       (c.kind!=AIR_VPO_MEM&&c.kind!=AIR_VPO_BCAST))return 0;
    if(!air_vp_emit_recipe(p,(AirVpRecipe){.kind=AIR_VPR_FMA,.dst=pref_dst,
       .lhs=a,.rhs=b,.addend=c,.width=fw}))return 0;
    *out=pref_dst;return 1;
  }

  /* Binary floating-point arithmetic (IEEE-754 packed f32 / f64). */
  if (v->op == AIR_FADD || v->op == AIR_FSUB ||
      v->op == AIR_FMUL || v->op == AIR_FDIV) {
    unsigned fw = v->type == AIR_F32 ? 4u : v->type == AIR_F64 ? 8u : 0u;
    if (fw != target_w) return 0;
    AirVpOpnd lo, ro;
    if (!air_vp_lower_expr(ctx, v->a, fw, (AirVpOpnd){0}, &lo, depth + 1) ||
        !air_vp_lower_expr(ctx, v->b, fw, (AirVpOpnd){0}, &ro, depth + 1))
      return 0;
    int lane = v->op == AIR_FADD ? AIR_LANE_FADD
             : v->op == AIR_FSUB ? AIR_LANE_FSUB
             : v->op == AIR_FMUL ? AIR_LANE_FMUL : AIR_LANE_FDIV;
    AirVpOpnd dst = pref_dst;
    if (dst.kind == AIR_VPO_NONE) {
      unsigned t = air_vp_alloc_temp(p);
      if (t == UINT_MAX) return 0;
      dst = (AirVpOpnd){AIR_VPO_TEMP, t};
    }
    if (!air_vp_emit_recipe(p, (AirVpRecipe){
          .kind = AIR_VPR_BIN, .dst = dst, .lhs = lo, .rhs = ro,
          .width = fw, .lane = lane}))
      return 0;
    if (id >= ctx->blk_start && id - ctx->blk_start < AIR_CV_MAX_BODY &&
        dst.kind == AIR_VPO_TEMP) {
      ctx->val_opnd[id - ctx->blk_start] = dst;
      ctx->val_width[id - ctx->blk_start] = target_w;
    }
    *out = dst;
    return 1;
  }

  /* Binary ALU / bitwise / shift operations. */
  if (v->op == AIR_AND || v->op == AIR_OR || v->op == AIR_XOR ||
      v->op == AIR_ADD || v->op == AIR_SUB || v->op == AIR_MUL ||
      v->op == AIR_SHL || v->op == AIR_SHR || v->op == AIR_SAR) {
    int is_shift = v->op == AIR_SHL || v->op == AIR_SHR || v->op == AIR_SAR;
    int sa = 0, sb = 0;
    unsigned wa = air_vp_infer_width(ctx, v->a, &sa, 0);
    unsigned wb = is_shift ? 0 : air_vp_infer_width(ctx, v->b, &sb, 0);
    unsigned comp_w = target_w;
    if (ctx->floor_w > comp_w) comp_w = ctx->floor_w;
    if (wa > comp_w) comp_w = wa;
    if (wb > comp_w) comp_w = wb;
    if (comp_w != 1 && comp_w != 2 && comp_w != 4 && comp_w != 8) return 0;
    /* Byte lanes have no multiply or shift lane op.  Compute in 16-bit lanes
     * and truncate back: for the wrapping ops the low target_w bytes do not
     * depend on the extra bits, and the extension checks below run at the
     * promoted width. */
    if ((v->op == AIR_MUL || is_shift) && comp_w == 1) comp_w = 2;

    /* Low dword multiplication is modulo 2^32, regardless of the
     * scalar signedness. On SSE2, very cheap constant products can use
     * normal shift/add/sub recipes rather than a multi-instruction multiply.
     * Each added recipe is charged normally by the VF/UF cost model. */
    unsigned mul_src = UINT_MAX;
    uint64_t mul_imm = 0;
    if (v->op == AIR_MUL && comp_w == 4 && target_w == 4) {
      if (air_cv_const(f, v->b, &mul_imm)) mul_src = v->a;
      else if (air_cv_const(f, v->a, &mul_imm)) mul_src = v->b;
    }
    if (p->sse2_const_mul && mul_src != UINT_MAX) {
      uint32_t c = (uint32_t)mul_imm;
      uint32_t pow2 = 0;
      int combine = -1;
      if (c > 1 && !(c & (c - 1))) pow2 = c;
      else if (c > 2 && !((c - 1) & (c - 2))) {
        pow2 = c - 1; combine = AIR_LANE_ADD;
      } else if (c > 1 && c != UINT32_MAX && !((c + 1) & c)) {
        pow2 = c + 1; combine = AIR_LANE_SUB;
      }
      if (pow2) {
        AirVpOpnd val;
        if (!air_vp_lower_expr(ctx, mul_src, 4, (AirVpOpnd){0}, &val, depth + 1)) return 0;
        unsigned bi = air_vp_add_bcast(p, f, UINT_MAX, (unsigned)__builtin_ctz(pow2), 4, 1, 0);
        if (bi == UINT_MAX) return 0;
        AirVpOpnd dst = pref_dst;
        if (dst.kind == AIR_VPO_NONE) {
          unsigned t = air_vp_alloc_temp(p);
          if (t == UINT_MAX) return 0;
          dst = (AirVpOpnd){AIR_VPO_TEMP, t};
        }
        AirVpOpnd shifted = dst;
        if (combine >= 0) {
          unsigned t = air_vp_alloc_temp(p);
          if (t == UINT_MAX) return 0;
          shifted = (AirVpOpnd){AIR_VPO_TEMP, t};
        }
        if (!air_vp_emit_recipe(p, (AirVpRecipe){.kind = AIR_VPR_BIN,
              .dst = shifted, .lhs = val, .rhs = {AIR_VPO_BCAST, bi},
              .width = 4, .lane = AIR_LANE_SHL})) return 0;
        if (combine >= 0 && !air_vp_emit_recipe(p, (AirVpRecipe){.kind = AIR_VPR_BIN,
              .dst = dst, .lhs = shifted, .rhs = val,
              .width = 4, .lane = combine})) return 0;
        if (id >= ctx->blk_start && id - ctx->blk_start < AIR_CV_MAX_BODY &&
            dst.kind == AIR_VPO_TEMP) {
          ctx->val_opnd[id - ctx->blk_start] = dst;
          ctx->val_width[id - ctx->blk_start] = 4;
        }
        *out = dst;
        return 1;
      }
    }

    AirVpOpnd lo, ro;
    if (is_shift) {
      if (comp_w == 1) return 0;
      /* A wider packed right shift is not a modular extension of a narrow
       * scalar shift. In particular a typed U32 COPY can discard the high
       * half of a U64 load before SHR. The widened recipe must not let
       * those bits shift back into the low half. Keep the scalar path
       * until the planner can explicitly preserve the producer width. */
      unsigned shift_bits = air_int_width(v->type);
      if ((v->op == AIR_SHR || v->op == AIR_SAR) &&
          shift_bits && comp_w * 8 > shift_bits) return 0;
      int native_shift32 = (comp_w == 4 && air_int_width(v->type) == 32);
      if (v->op == AIR_SAR && (comp_w == 8 || (!native_shift32 && !air_vp_has_ext(ctx, v->a, comp_w, 1, 0))))
        return 0;
      if (v->op == AIR_SHR && comp_w < 8 && !native_shift32 && !air_vp_has_ext(ctx, v->a, comp_w, 0, 0))
        return 0;
      if (!air_vp_cloneable(f, v->b, p, 0)) return 0;
      if (!air_vp_lower_expr(ctx, v->a, comp_w, (AirVpOpnd){0}, &lo, depth + 1))
        return 0;
      uint64_t sh;
      unsigned bi = air_cv_const(f, v->b, &sh)
          ? air_vp_add_bcast(p, f, UINT_MAX, sh, comp_w, 1, 0)
          : air_vp_add_bcast(p, f, v->b, 0, comp_w, 1, 0);
      if (bi == UINT_MAX) return 0;
      ro = (AirVpOpnd){AIR_VPO_BCAST, bi};
    } else {
      if (!air_vp_lower_expr(ctx, v->a, comp_w, (AirVpOpnd){0}, &lo, depth + 1) ||
          !air_vp_lower_expr(ctx, v->b, comp_w, (AirVpOpnd){0}, &ro, depth + 1))
        return 0;
    }

    int lane = -1;
    AirVecBitOp bit = AIR_VEC_AND;
    switch (v->op) {
    case AIR_AND: bit = AIR_VEC_AND; break;
    case AIR_OR:  bit = AIR_VEC_OR; break;
    case AIR_XOR: bit = AIR_VEC_XOR; break;
    case AIR_ADD: lane = AIR_LANE_ADD; break;
    case AIR_SUB: lane = AIR_LANE_SUB; break;
    case AIR_MUL: lane = AIR_LANE_MUL; break;
    case AIR_SHL: lane = AIR_LANE_SHL; break;
    case AIR_SHR: lane = AIR_LANE_SHR; break;
    case AIR_SAR: lane = AIR_LANE_SAR; break;
    default: return 0;
    }

    AirVpOpnd op_dst = (comp_w == target_w && pref_dst.kind != AIR_VPO_NONE)
        ? pref_dst : (AirVpOpnd){0};
    if (op_dst.kind == AIR_VPO_NONE) {
      unsigned t = air_vp_alloc_temp(p);
      if (t == UINT_MAX) return 0;
      op_dst = (AirVpOpnd){AIR_VPO_TEMP, t};
    }
    if (!air_vp_emit_recipe(p, (AirVpRecipe){
          .kind = AIR_VPR_BIN, .dst = op_dst, .lhs = lo, .rhs = ro,
          .width = comp_w, .lane = lane, .bit = bit, .const_mul32 = mul_src != UINT_MAX}))
      return 0;

    if (comp_w > target_w) {
      AirVpOpnd ndst = pref_dst;
      if (ndst.kind == AIR_VPO_NONE) {
        unsigned t = air_vp_alloc_temp(p);
        if (t == UINT_MAX) return 0;
        ndst = (AirVpOpnd){AIR_VPO_TEMP, t};
      }
      if (!air_vp_emit_recipe(p, (AirVpRecipe){
            .kind = AIR_VPR_NARROW, .dst = ndst, .lhs = op_dst,
            .width = target_w, .src_width = comp_w, .lane = AIR_LANE_NARROW}))
        return 0;
      op_dst = ndst;
    }

    if (id >= ctx->blk_start && id - ctx->blk_start < AIR_CV_MAX_BODY &&
        op_dst.kind == AIR_VPO_TEMP) {
      ctx->val_opnd[id - ctx->blk_start] = op_dst;
      ctx->val_width[id - ctx->blk_start] = target_w;
    }
    *out = op_dst;
    return 1;
  }

  return 0;
}

/* Estimate scalar iteration cost (quarter-cycles) from the actual IR ops in
 * the loop blocks, using the target model. */
static unsigned air_vp_estimate_scalar_cost(const AirFunction *f,
                                            const AirVpPlan *p,
                                            const AirVpTargetModel *tm) {
  unsigned cost = tm->sc_loop;
  for (unsigned mi = 0; mi < p->nmembers; ++mi) {
    unsigned k = p->members[mi];
    if (k == p->head && !p->is_countdown) continue;
    const AirBlock *b = &f->block[k];
    int in_arm = (k == p->then_blk || k == p->else_blk);
    unsigned blk_cost = 0;
    /* Identify address-calculation & IV-bump values (folded into addressing modes). */
    uint8_t is_addr[AIR_CV_MAX_BODY] = {0};
    for (unsigned i = b->start; i < b->end; ++i) {
      const AirValue *v = &f->v[i];
      if ((v->op == AIR_LOAD || v->op == AIR_STORE) && v->a >= b->start && v->a < b->end) {
        is_addr[v->a - b->start] = 1;
        const AirValue *av = &f->v[v->a];
        if (av->op == AIR_ADD) {
          /* Charge the scalar multiply/shift when it survives selection.
           * For example, an explicit IMUL by one is not an x64 SIB scale. */
          unsigned terms[2] = {av->a, av->b};
          for (unsigned j = 0; j < 2; j++) {
            unsigned id = terms[j], src, scale;
            if (id < b->start || id >= b->end) continue;
            AirOp op = f->v[id].op;
            if (op == AIR_ADD || ((op == AIR_SHL || op == AIR_MUL) &&
                (!tm->is_x64 || x64_addr_extract_scale(f, id, &src, &scale))))
              is_addr[id - b->start] = 1;
          }
        }
      } else if (v->op == AIR_VSET && v->imm == p->index) {
        unsigned iv_inc = air_cv_core(f, v->a);
        if (iv_inc >= b->start && iv_inc < b->end) is_addr[iv_inc - b->start] = 1;
      }
    }
    for (unsigned i = b->start; i < b->end; ++i) {
      if (is_addr[i - b->start]) continue;
      const AirValue *v = &f->v[i];
      switch (v->op) {
      case AIR_LOAD: blk_cost += tm->sc_load; break;
      case AIR_STORE: blk_cost += tm->sc_store; break;
      case AIR_ADD: case AIR_SUB: case AIR_AND: case AIR_OR: case AIR_XOR:
        blk_cost += tm->sc_alu; break;
      case AIR_SHL: case AIR_SHR: case AIR_SAR:
        blk_cost += tm->sc_shift; break;
      case AIR_MUL: blk_cost += tm->sc_mul; break;
      case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FMA: blk_cost += 4; break;
      case AIR_I2F: case AIR_U2F: case AIR_FCONVERT: blk_cost += 4; break;
      case AIR_FDIV: blk_cost += 12; break;
      case AIR_FNEG: blk_cost += 2; break;
      case AIR_ICMP: case AIR_ZERO: blk_cost += tm->sc_cmp; break;
      case AIR_SELECT: blk_cost += tm->sc_sel; break;
      default: break;
      }
    }
    if (k == p->body && p->has_if_conv) blk_cost += tm->sc_branch;
    cost += in_arm ? (blk_cost + 1) / 2 : blk_cost;
  }
  return cost;
}

/* A recipe's vector operand touches a whole 16/32-byte register, but one chunk
 * only owns vf = vector_bytes / max_width elements.  For every MEM operand the
 * touched bytes must fit the bytes the chunk owns for that access:
 *   - full-width ops (BIN/FILL/COPY/CMP/MASK/SEARCH/REDUCE) touch vector_bytes,
 *     so the access width must equal max_width;
 *   - WIDEN and widening REDUCE read (vec_bytes/width)*src_width, so the
 *     width must equal max_width and src_width must fit the source access;
 *   - NARROW reads vector_bytes (lhs width == max_width) and writes
 *     (vec_bytes/src_width)*dst_width, which is exactly vf*dst_width iff
 *     src_width == max_width.
 * SPLAT_LOAD reads a single element and is exempt.  Without this check, a plan
 * mixing widths could read or write outside the elements it owns. */
static int air_vp_mem_coverage_ok(const AirVpPlan *p) {
  unsigned mw = p->max_width;
  for (unsigned i = 0; i < p->nrecipes; ++i) {
    const AirVpRecipe *r = &p->recipes[i];
    if (r->kind == AIR_VPR_SPLAT_LOAD) continue;
    AirVpOpnd ops[4] = {r->dst, r->lhs, r->rhs, {0}};
    if(r->kind==AIR_VPR_FMA)ops[3]=r->addend;
    for (unsigned k = 0; k < 3u+(r->kind==AIR_VPR_FMA); ++k) {
      if (ops[k].kind != AIR_VPO_MEM) continue;
      unsigned aw = p->accesses[ops[k].idx].width;
      if (r->kind == AIR_VPR_REDUCE && r->src_width && k == 1) {
        /* The fused widening load owns exactly VF source elements. */
        if (r->width != mw || r->src_width != aw || aw >= mw) return 0;
      } else if (r->kind == AIR_VPR_WIDEN && k == 1) {
        if (r->width != mw || r->src_width > aw) return 0;
      } else if (r->kind == AIR_VPR_I2F && k == 1) {
        if (r->width != mw || r->src_width != aw || aw > mw) return 0;
      } else if (r->kind == AIR_VPR_NARROW && k == 0) {
        if (r->src_width != mw) return 0;
      } else if (r->kind == AIR_VPR_NARROW && k == 1) {
        if (aw != mw) return 0;
      } else if (aw != mw) {
        return 0;
      }
    }
  }
  return 1;
}

/* Pairwise legality check using air_aa_access_disjoint(). Any pair where at
 * least one access is a store and they are not the exact same (root, width)
 * is checked via air_aa_access_disjoint(); unproven pairs are queued for the
 * runtime overlap guard. */
static int air_vp_check_legality(const AirFunction *f, AirVpPlan *p) {
  if (!air_vp_mem_coverage_ok(p)) return 0;
  p->nrt_checks = 0;
  p->aa_elided = 0;
  for (unsigned i = 0; i < p->naccesses; ++i) {
    if (!p->accesses[i].is_store) continue;
    for (unsigned j = 0; j < p->naccesses; ++j) {
      if (i == j) continue;
      /* Avoid duplicate (write_i, write_j) checks. */
      if (p->accesses[j].is_store && j < i) continue;
      const AirVpAccess *wi = &p->accesses[i];
      const AirVpAccess *oj = &p->accesses[j];
      /* Exact element-wise in-place at matching width is safe lane-for-lane. */
      if (wi->width == oj->width && air_vp_same_root(f, wi->base_id, oj->base_id))
        continue;
      /* Same root with different widths (e.g., u32* and u8* on same base):
       * overlapping lanes cannot vectorize safely. */
      if (air_vp_same_root(f, wi->base_id, oj->base_id))
        return 0;
      /* Same base root with small constant offset (e.g. a[i] and a[i-1]):
       * loop-carried dependence! */
      {
        unsigned ri, rj;
        int64_t oi, oj_off;
        air_vp_root_and_off(f, wi->base_id, &ri, &oi);
        air_vp_root_and_off(f, oj->base_id, &rj, &oj_off);
        if (ri == rj && oi != oj_off) {
          int64_t diff = oi > oj_off ? oi - oj_off : oj_off - oi;
          if (diff < 64) return 0; /* potential cross-lane dependence */
        }
      }
      /* A restrict root identifies the allocation, not separation between
       * streams derived from that same root. Non-frame facts describe only
       * one byte at each base; distinct offsets do not prove disjoint loop
       * spans. Keep a runtime interval guard for these pairs even when the
       * scalar access query proves the two base bytes disjoint. Frame facts
       * already carry conservative whole-stream spans. */
      int same_aa_root = wi->aa.root && wi->aa.root == oj->aa.root;
      int both_frames = wi->aa.frame.known && oj->aa.frame.known;
      if (((!same_aa_root || both_frames) &&
           air_aa_access_disjoint(&wi->aa, &oj->aa)) ||
          (wi->frame_clean && oj->non_frame) || (oj->frame_clean && wi->non_frame)) {
        p->aa_elided++;
        continue;
      }
      if (p->nrt_checks >= AIR_VP_MAX_RT_CHECKS) return 0;
      p->rt_checks[p->nrt_checks++] = (AirVpRtCheck){i, j};
    }
  }
  return 1;
}

/* Recognize only a complete adjacent-pair group. XOR is not affine: the
 * destination sequence is 1,0,3,2,..., rather than a constant stride.
 * We never feed it through the ordinary per-lane memory-dependence shortcut.
 * All arithmetic is unsigned modulo 2^64. Exact unit-stride addressing,
 * zero start, bounded positive even trip, and the unchanged scalar fallback
 * on any alias/range guard failure make each two-iteration group independent.
 * X and Y may alias one another; neither may overlap D anywhere in its span.
 * Four exact nonvolatile loads and two exact RMW stores are the only memory
 * effects; no other observable events may be reordered. */
static int air_vp_pair_literal(const AirFunction *f,unsigned id,uint64_t n) {
  return id<f->nv && f->v[id].op==AIR_IMM && f->v[id].imm==n &&
         air_int_width(f->v[id].type)==64;
}

static unsigned air_vp_pair_core(const AirVpLowerCtx *ctx,unsigned id) {
  const AirFunction *f=ctx->f;
  for(unsigned n=0;n<8 && id<f->nv;n++){
    unsigned next=air_vp_resolve_local(ctx,id);
    if(next!=id){id=next;continue;}
    if(f->v[id].op==AIR_COPY && air_int_width(f->v[id].type)==64 &&
       air_int_width(f->v[f->v[id].a].type)==64){id=f->v[id].a;continue;}
    break;
  }
  return id;
}

static int air_vp_pair_index(const AirVpLowerCtx *ctx,unsigned id,int swapped) {
  const AirFunction *f=ctx->f;
  id=air_vp_pair_core(ctx,id);
  if(id>=f->nv||air_int_width(f->v[id].type)!=64)return 0;
  const AirValue *v=&f->v[id];
  if(!swapped)return v->op==AIR_VGET&&v->imm==ctx->p->index;
  if(v->op!=AIR_XOR)return 0;
  return (air_vp_pair_literal(f,v->a,1)&&air_vp_pair_index(ctx,v->b,0))||
         (air_vp_pair_literal(f,v->b,1)&&air_vp_pair_index(ctx,v->a,0));
}

static int air_vp_pair_scale(const AirVpLowerCtx *ctx,unsigned id,unsigned scale,
                             int swapped,unsigned depth) {
  if(depth>4||!scale)return 0;
  if(scale==1&&air_vp_pair_index(ctx,id,swapped))return 1;
  const AirFunction *f=ctx->f;
  id=air_vp_pair_core(ctx,id);
  if(id>=f->nv||air_int_width(f->v[id].type)!=64)return 0;
  const AirValue *v=&f->v[id];
  if(v->op==AIR_SHL){
    const AirValue *q=&f->v[v->b];
    if(q->op!=AIR_IMM||q->imm>3||air_int_width(q->type)!=64)return 0;
    unsigned factor=1u<<(unsigned)q->imm;
    return scale%factor==0&&air_vp_pair_scale(ctx,v->a,scale/factor,swapped,depth+1);
  }
  if(v->op!=AIR_MUL)return 0;
  for(unsigned k=0;k<2;k++){
    const AirValue *q=&f->v[k?v->a:v->b];
    if(q->op!=AIR_IMM||!q->imm||q->imm>8||air_int_width(q->type)!=64)continue;
    unsigned factor=(unsigned)q->imm;
    if(scale%factor==0&&air_vp_pair_scale(ctx,k?v->b:v->a,scale/factor,swapped,depth+1))return 1;
  }
  return 0;
}

static int air_vp_pair_address(const AirVpLowerCtx *ctx,unsigned id,int swapped,unsigned *base) {
  const AirFunction *f=ctx->f;
  id=air_vp_pair_core(ctx,id);
  if(id>=f->nv||f->v[id].op!=AIR_ADD||air_int_width(f->v[id].type)!=64)return 0;
  const AirValue *v=&f->v[id];
  for(unsigned k=0;k<2;k++){
    unsigned root=air_vp_pair_core(ctx,k?v->a:v->b);
    const AirValue *r=&f->v[root];
    /* Do not clone a memory-derived base or an arbitrary expression. */
    if((r->op!=AIR_VGET&&r->op!=AIR_ARG&&r->op!=AIR_FRAME_ADDR)||
       air_int_width(r->type)!=64||!air_vp_cloneable(f,root,ctx->p,0))continue;
    if(air_vp_pair_scale(ctx,k?v->b:v->a,8,swapped,0)){*base=root;return 1;}
  }
  return 0;
}

static int air_vp_pair_load(const AirVpLowerCtx *ctx,unsigned id,int swapped,unsigned *base) {
  const AirFunction *f=ctx->f;
  if(id>=f->nv||id<ctx->blk_start||id>=f->block[ctx->blk].end)return 0;
  const AirValue *v=&f->v[id];
  return v->op==AIR_LOAD&&v->type==AIR_U64&&v->aux==8&&
         air_vp_pair_address(ctx,v->a,swapped,base);
}

static int air_vp_pair_rmw(const AirVpLowerCtx *ctx,unsigned sid,int swapped,
                           unsigned *base,unsigned *ld,unsigned *contribution) {
  const AirFunction *f=ctx->f;
  const AirValue *st=&f->v[sid];
  if(st->op!=AIR_STORE||st->type!=AIR_U64||st->aux!=8||
     !air_vp_pair_address(ctx,st->a,swapped,base))return 0;
  unsigned sum=air_vp_pair_core(ctx,st->b);
  const AirValue *v=&f->v[sum];
  if(v->op!=AIR_ADD||v->type!=AIR_U64)return 0;
  for(unsigned k=0;k<2;k++){
    unsigned x=air_vp_pair_core(ctx,k?v->a:v->b),root;
    if(air_vp_pair_load(ctx,x,swapped,&root)&&air_vp_same_root(f,root,*base)){
      *ld=x;*contribution=air_vp_pair_core(ctx,k?v->b:v->a);return 1;
    }
  }
  return 0;
}

static int air_vp_pair_literal_any(const AirFunction *f,unsigned id,uint64_t n) {
  if(id>=f->nv || f->v[id].op!=AIR_IMM)return 0;
  unsigned w=air_int_width(f->v[id].type);
  if(w==64u)return f->v[id].imm==n;
  if(w==32u)return (uint32_t)f->v[id].imm==n;
  return 0;
}

static int air_vp_pair_zext32_src(const AirVpLowerCtx *ctx,unsigned id,int allow_shr32,
                                  unsigned *src_out) {
  const AirFunction *f=ctx->f;
  id=air_vp_pair_core(ctx,id);
  if(id>=f->nv||f->v[id].type!=AIR_U64)return 0;
  const AirValue *v=&f->v[id];
  if(v->op==AIR_ZEXT && v->aux==4){
    unsigned s=v->a;
    for(unsigned n=0;n<6 && s<f->nv;n++){
      unsigned next=air_vp_resolve_local(ctx,s);
      if(next!=s){s=next;continue;}
      if(f->v[s].op==AIR_COPY &&
         (air_int_width(f->v[s].type)==32u || air_int_width(f->v[s].type)==64u)){
        s=f->v[s].a;continue;
      }
      break;
    }
    *src_out=air_vp_pair_core(ctx,s);
    return 1;
  }
  if(v->op==AIR_AND){
    for(unsigned k=0;k<2;k++){
      if(air_vp_pair_literal(f,k?v->a:v->b,0xffffffffULL)){
        *src_out=air_vp_pair_core(ctx,k?v->b:v->a);
        return 1;
      }
    }
  }
  if(allow_shr32 && v->op==AIR_SHR && air_vp_pair_literal_any(f,v->b,32)){
    *src_out=id;
    return 1;
  }
  return 0;
}

static int air_vp_pair_mul_key(const AirVpLowerCtx *ctx,unsigned id,unsigned x,unsigned *y) {
  const AirFunction *f=ctx->f;
  const AirValue *v=&f->v[id];
  if(v->op!=AIR_MUL||v->type!=AIR_U64)return 0;
  for(unsigned k=0;k<2;k++){
    unsigned lo_src=0,hi_src=0;
    if(!air_vp_pair_zext32_src(ctx,k?v->a:v->b,0,&lo_src))continue;
    if(!air_vp_pair_zext32_src(ctx,k?v->b:v->a,1,&hi_src))continue;
    const AirValue *sh=&f->v[hi_src];
    if(sh->op!=AIR_SHR||sh->type!=AIR_U64||!air_vp_pair_literal_any(f,sh->b,32)||
       air_vp_pair_core(ctx,sh->a)!=lo_src)continue;
    const AirValue *xorv=&f->v[lo_src];
    if(xorv->op!=AIR_XOR||xorv->type!=AIR_U64)continue;
    unsigned a=air_vp_pair_core(ctx,xorv->a),b=air_vp_pair_core(ctx,xorv->b);
    if(a==x){*y=b;return 1;}
    if(b==x){*y=a;return 1;}
  }
  return 0;
}

/* No unaccounted loads, stores, floating-point environment effects, traps,
 * or state mutations may disappear when the header/latch are bypassed. */
static int air_vp_pair_pure(const AirValue *v) {
  switch(v->op){
  case AIR_NOP: case AIR_ARG: case AIR_VGET: case AIR_IMM: case AIR_FRAME_ADDR:
  case AIR_COPY: case AIR_SEXT: case AIR_ZEXT: case AIR_ADD: case AIR_SUB:
  case AIR_MUL: case AIR_SHL: case AIR_SHR: case AIR_SAR:
  case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_NEG: case AIR_BNOT:
  case AIR_ICMP: case AIR_SELECT: case AIR_ZERO: return 1;
  default: return 0;
  }
}
static int air_vp_pair_increment(const AirVpLowerCtx *ctx,const AirValue *v) {
  const AirFunction *f=ctx->f;
  if(v->type!=AIR_U64&&v->type!=AIR_I64)return 0;
  const AirValue *inc=&f->v[v->a];
  return inc->op==AIR_ADD&&air_int_width(inc->type)==64&&
    ((air_vp_pair_index(ctx,inc->a,0)&&air_vp_pair_literal(f,inc->b,1))||
     (air_vp_pair_index(ctx,inc->b,0)&&air_vp_pair_literal(f,inc->a,1)));
}
static int air_vp_build_pair(const AirFunction *f,const AirAaFacts *facts,int have_aa,AirVpPlan *p) {
  if(p->has_start||p->has_if_conv||p->is_search||p->is_countdown||p->iv_narrow_sign||
     !p->has_const_trip||p->const_trip<2||p->const_trip>1048576u||(p->const_trip&1u))return 0;
  const AirBlock *h=&f->block[p->head],*b=&f->block[p->body];
  for(unsigned i=h->start;i<h->end;i++)if(!air_vp_pair_pure(&f->v[i]))return 0;
  if(!air_vp_pair_literal(f,p->limit_id,p->const_trip-(unsigned)p->limit_is_const))return 0;
  AirVpLowerCtx ctx={.f=f,.facts=facts,.have_aa=have_aa,.p=p,.blk=p->body,.blk_start=b->start};
  unsigned loads[4],stores[2],nl=0,ns=0;
  for(unsigned i=b->start;i<b->end;i++){
    const AirValue *v=&f->v[i];
    if(v->op==AIR_LOAD){if(nl==4)return 0;loads[nl++]=i;}
    else if(v->op==AIR_STORE){if(ns==2)return 0;stores[ns++]=i;}
    else if(v->op==AIR_VSET&&v->imm!=p->index){
      /* Only an immutable local copy of the exact IV, initialized before use. */
      if(ctx.nlocals==AIR_VP_MAX_LOCAL_SLOTS||air_int_width(v->type)!=64||
         air_int_width(f->vars[v->imm].type)!=64||!air_vp_pair_index(&ctx,v->a,0)||
         air_vp_slot_used_outside_block(f,p->body,(unsigned)v->imm))return 0;
      for(unsigned j=b->start;j<i;j++)if((f->v[j].op==AIR_VGET||f->v[j].op==AIR_VSET)&&
                                         f->v[j].imm==v->imm)return 0;
      ctx.local_slots[ctx.nlocals]=(unsigned)v->imm;ctx.local_vals[ctx.nlocals++]=v->a;
    }else if(v->op==AIR_VSET&&v->imm==p->index){
      /* No later address/value use may observe the updated IV. */
      if(!air_vp_pair_increment(&ctx,v))return 0;
      for(unsigned j=i+1;j<b->end;j++)if(f->v[j].op!=AIR_NOP)return 0;
    }else if(!air_vp_pair_pure(v))return 0;
  }
  if(nl!=4||ns!=2)return 0;
  /* The normal counted-loop matcher already checks header/latch op subset;
   * reject any non-IV latch write (including a surviving local state). */
  if(p->latch!=p->body){
    const AirBlock *l=&f->block[p->latch];
    for(unsigned i=l->start;i<l->end;i++){
      const AirValue *v=&f->v[i];
      if(v->op==AIR_VSET){if(v->imm!=p->index||!air_vp_pair_increment(&ctx,v))return 0;}
      else if(!air_vp_pair_pure(v))return 0;
    }
  }
  unsigned d0,d1,ld0,ld1,x,expr;
  if(!air_vp_pair_rmw(&ctx,stores[0],1,&d0,&ld0,&x)||
     !air_vp_pair_rmw(&ctx,stores[1],0,&d1,&ld1,&expr)||!air_vp_same_root(f,d0,d1))return 0;
  unsigned xb,yb,y=expr;
  if(!air_vp_pair_load(&ctx,x,0,&xb))return 0;
  int lane=AIR_LANE_PAIR_ADD64;
  if(!air_vp_pair_load(&ctx,y,0,&yb)){
    if(!air_vp_pair_mul_key(&ctx,expr,x,&y)||!air_vp_pair_load(&ctx,y,0,&yb))return 0;
    lane=AIR_LANE_PAIR_MUL32;
  }
  /* Exact coverage of every memory load, no same-root external reads. */
  unsigned ids[4]={ld0,ld1,x,y};
  for(unsigned k=0;k<4;k++){
    unsigned matches=0;
    for(unsigned j=0;j<4;j++)matches+=loads[k]==ids[j];
    if(matches!=1)return 0;
  }
  if(air_vp_same_root(f,d0,xb)||air_vp_same_root(f,d0,yb))return 0;
  unsigned dst=air_vp_add_access(p,f,facts,have_aa,d0,8,0,1,0,stores[0]);
  unsigned src=air_vp_add_access(p,f,facts,have_aa,xb,8,0,0,0,x);
  unsigned rhs=air_vp_add_access(p,f,facts,have_aa,yb,8,0,0,0,y);
  if(dst==UINT_MAX||src==UINT_MAX||rhs==UINT_MAX)return 0;
  if(!air_vp_emit_recipe(p,(AirVpRecipe){.kind=AIR_VPR_BIN,.dst={AIR_VPO_MEM,dst},
       .lhs={AIR_VPO_MEM,src},.rhs={AIR_VPO_MEM,rhs},.width=8,.lane=lane})||!air_vp_mem_coverage_ok(p))return 0;
  /* Intentionally require the existing full-range runtime overlap check even
   * when scalar TBAA says disjoint. This grouped reordering has stronger
   * obligations than ordinary lane-wise in-place operations. */
  p->nrt_checks=1;p->rt_checks[0]=(AirVpRtCheck){dst,src};
  if(src!=rhs)p->rt_checks[p->nrt_checks++]=(AirVpRtCheck){dst,rhs};
  if(air_cv_trace_on())fprintf(stderr,"AIR_CV_PAIR_PROOF head=%u trip=%llu lane=%d rt=%u\n",
           p->head,(unsigned long long)p->const_trip,lane,p->nrt_checks);
  return 1;
}

/* Lower one conditional arm to temporaries. Collect all roots and their
 * first writes before lowering expressions so alias and store-order proofs
 * are unchanged, irrespective of which side of the diamond is present. */
static int air_vp_lower_if_arm(const AirFunction *f, const AirAaFacts *facts,
                               int have_aa, AirVpPlan *p, unsigned arm,
                               unsigned store_w, const unsigned *uncond_bases,
                               unsigned nuncond, const unsigned *stores,
                               unsigned nstores, unsigned *bases,
                               AirVpOpnd *values, int *zero) {
  AirVpLowerCtx ctx = {
    .f = f, .facts = facts, .have_aa = have_aa, .p = p,
    .blk = arm, .blk_start = f->block[arm].start,
    .in_cond_arm = 1, .nuncond_bases = nuncond
  };
  memcpy(ctx.uncond_bases, uncond_bases, nuncond * sizeof(unsigned));
  for (unsigned j = 0; j < nstores; ++j) {
    const AirValue *st = &f->v[stores[j]];
    if (!air_vp_address(f, st->a, p->index, store_w, p, &bases[j])) return 0;
    unsigned slot = ctx.narm_store_bases;
    for (unsigned k = 0; k < ctx.narm_store_bases; ++k)
      if (air_vp_same_root(f, ctx.arm_store_bases[k], bases[j])) {
        slot = k;
        if (stores[j] < ctx.arm_store_first[k]) ctx.arm_store_first[k] = stores[j];
        break;
      }
    if (slot == ctx.narm_store_bases) {
      ctx.arm_store_bases[slot] = bases[j];
      ctx.arm_store_first[slot] = stores[j];
      ctx.narm_store_bases++;
    }
  }
  for (unsigned j = 0; j < nstores; ++j) {
    const AirValue *st = &f->v[stores[j]];
    uint64_t imm;
    zero[j] = air_cv_const(f, st->b, &imm) && imm == 0;
    if (!zero[j]) {
      if (!air_vp_lower_expr(&ctx, st->b, store_w, (AirVpOpnd){0}, &values[j], 0))
        return 0;
    } else {
      values[j] = (AirVpOpnd){0};
    }
  }
  return 1;
}

/* Build recipes for an if-converted diamond loop (1- or 2-sided conditional
 * stores). */
static int air_vp_build_if_conv(const AirFunction *f, const AirAaFacts *facts,
                                int have_aa, AirVpPlan *p) {
  const AirBlock *b = &f->block[p->body];
  /* Collect body loads/stores (must have no non-local VSETs, and no stores in
   * body itself to keep arm-vs-body ordering clean). */
  unsigned uncond_bases[AIR_VP_MAX_ACCESSES], nuncond = 0;
  for (unsigned i = b->start; i < b->end; ++i) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_STORE) return 0;
    if (v->op == AIR_VSET && v->imm != p->index) return 0;
    if (v->op == AIR_LOAD) {
      unsigned lw = (unsigned)v->aux & 15u, base;
      if ((lw == 1 || lw == 2 || lw == 4 || lw == 8) &&
          air_vp_address(f, v->a, p->index, lw, p, &base) &&
          nuncond < AIR_VP_MAX_ACCESSES)
        uncond_bases[nuncond++] = base;
    }
  }

  /* Collect stores in then_blk and (if 2-sided) else_blk. */
  const AirBlock *tb = &f->block[p->then_blk];
  unsigned t_stores[4], nt = 0;
  for (unsigned i = tb->start; i < tb->end; ++i)
    if (f->v[i].op == AIR_STORE) {
      if (nt == 4) return 0;
      t_stores[nt++] = i;
    }
  unsigned e_stores[4], ne = 0;
  if (p->has_if_conv == 2) {
    const AirBlock *eb = &f->block[p->else_blk];
    for (unsigned i = eb->start; i < eb->end; ++i)
      if (f->v[i].op == AIR_STORE) {
        if (ne == 4) return 0;
        e_stores[ne++] = i;
      }
  }
  if (nt == 0 && ne == 0) return 0;

  /* Require uniform store width across the diamond so the mask width matches. */
  unsigned store_w = (unsigned)f->v[nt ? t_stores[0] : e_stores[0]].aux;
  if (store_w != 1 && store_w != 2 && store_w != 4 && store_w != 8) return 0;
  for (unsigned j = 0; j < nt; ++j)
    if ((unsigned)f->v[t_stores[j]].aux != store_w) return 0;
  for (unsigned j = 0; j < ne; ++j)
    if ((unsigned)f->v[e_stores[j]].aux != store_w) return 0;

  /* Lower the branch condition in `body` to a vector mask at `store_w`. */
  AirVpLowerCtx bctx = {
    .f = f, .facts = facts, .have_aa = have_aa, .p = p,
    .blk = p->body, .blk_start = b->start
  };
  AirVpOpnd mask;
  int swap_arms = 0;
  if (!air_vp_lower_cond(&bctx, b->result, store_w, &mask, &swap_arms, 0))
    return 0;
  if (p->cond_invert) swap_arms ^= 1;

  /* Lower arm values into temps (never writing dst until blend). */
  unsigned t_base[4], e_base[4];
  AirVpOpnd t_val[4], e_val[4];
  int t_zero[4], e_zero[4], t_matched[4] = {0}, e_matched[4] = {0};
  if (!air_vp_lower_if_arm(f, facts, have_aa, p, p->then_blk, store_w,
                           uncond_bases, nuncond, t_stores, nt,
                           t_base, t_val, t_zero)) return 0;
  if (p->has_if_conv == 2 &&
      !air_vp_lower_if_arm(f, facts, have_aa, p, p->else_blk, store_w,
                          uncond_bases, nuncond, e_stores, ne,
                          e_base, e_val, e_zero)) return 0;

  /* Pair up matching stores across then & else (2-sided unconditional write). */
  for (unsigned j = 0; j < nt; ++j) {
    for (unsigned k = 0; k < ne; ++k) {
      if (e_matched[k]) continue;
      if (!air_vp_same_root(f, t_base[j], e_base[k])) continue;
      unsigned ai = air_vp_add_access(p, f, facts, have_aa, t_base[j], store_w,
                                      0, 1, 0, t_stores[j]);
      if (ai == UINT_MAX) return 0;
      AirVpOpnd dst = {AIR_VPO_MEM, ai};
      if (swap_arms) {
        if (!air_vp_emit_blend(p, dst, mask, e_val[k], e_zero[k],
                               t_val[j], t_zero[j], store_w)) return 0;
      } else {
        if (!air_vp_emit_blend(p, dst, mask, t_val[j], t_zero[j],
                               e_val[k], e_zero[k], store_w)) return 0;
      }
      t_matched[j] = 1;
      e_matched[k] = 1;
      break;
    }
  }

  /* Unmatched stores in `then`: 1-sided conditional store via read-modify-write blend. */
  for (unsigned j = 0; j < nt; ++j) {
    if (t_matched[j]) continue;
    unsigned ai = air_vp_add_access(p, f, facts, have_aa, t_base[j], store_w,
                                    0, 1, 1, t_stores[j]);
    if (ai == UINT_MAX) return 0;
    AirVpOpnd dst = {AIR_VPO_MEM, ai};
    if (swap_arms) {
      if (!air_vp_emit_blend(p, dst, mask, dst, 0, t_val[j], t_zero[j], store_w))
        return 0;
    } else {
      if (!air_vp_emit_blend(p, dst, mask, t_val[j], t_zero[j], dst, 0, store_w))
        return 0;
    }
  }

  /* Unmatched stores in `else`: 1-sided conditional store under ~mask. */
  for (unsigned k = 0; k < ne; ++k) {
    if (e_matched[k]) continue;
    unsigned ai = air_vp_add_access(p, f, facts, have_aa, e_base[k], store_w,
                                    0, 1, 1, e_stores[k]);
    if (ai == UINT_MAX) return 0;
    AirVpOpnd dst = {AIR_VPO_MEM, ai};
    if (swap_arms) {
      if (!air_vp_emit_blend(p, dst, mask, e_val[k], e_zero[k], dst, 0, store_w))
        return 0;
    } else {
      if (!air_vp_emit_blend(p, dst, mask, dst, 0, e_val[k], e_zero[k], store_w))
        return 0;
    }
  }

  return p->nrecipes > 0 && air_vp_check_legality(f, p);
}

/* Strip only copies and exact low-32-bit zero extensions. Repeated
 * frontend canonicalizations have the same low bits and zero high bits;
 * no other extension (including SEXT or a smaller truncation) is accepted. */
static unsigned air_vp_wrap32_core(const AirFunction *f, unsigned id, int *wrapped) {
  for (unsigned k = 0; k < 8; ++k) {
    const AirValue *v = &f->v[id];
    if (air_int_width(v->type) != 64) break;
    if (v->op == AIR_ZEXT && v->aux == 4) {
      if (wrapped) *wrapped = 1;
    } else if (v->op != AIR_COPY) {
      break;
    }
    id = v->a;
  }
  return id;
}

/* Recognize the frontend's exact promotion chains for one load and one
 * integer accumulator. The outer extension defines the visible high bits
 * after the nonempty vector prefix. Only strip inner extensions preserving
 * the low 32 bits. A full 64-bit sum must retain every carry instead. */
static unsigned air_vp_typed_sum(const AirFunction *f, unsigned set, unsigned acc,
                                 unsigned load, unsigned width, int sign) {
  const AirValue *ld = f->v + load;
  AirType type64 = sign ? AIR_I64 : AIR_U64;
  AirType type32 = sign ? AIR_I32 : AIR_U32;
  AirType acc_ty = f->vars[f->v[set].imm].type;
  int native32 = (acc_ty == type32);
  if ((width != 1 && width != 2 && width != 4) || (sign && width != 4))
    return 0;
  if (!native32 && acc_ty != type64) return 0;
  if (f->v[acc].type != acc_ty || f->v[set].type != acc_ty) return 0;
  if (width == 4 ? (ld->type != type64 && ld->type != type32)
                 : (ld->type != type64))
    return 0;
  unsigned id = f->v[set].a;
  int full = !sign && width == 4 && !native32;
  if (!full && !native32) {
    AirOp ext = sign ? AIR_SEXT : AIR_ZEXT;
    if (f->v[id].op != ext) return 0;
    for (unsigned i = 0; i < 8 && f->v[id].op == ext; ++i) {
      if (f->v[id].aux != 4 || f->v[id].type != acc_ty) return 0;
      id = f->v[id].a;
    }
  }
  const AirValue *add = f->v + id;
  if (add->op != AIR_ADD || add->type != acc_ty) return 0;
  unsigned src = add->a == acc ? add->b : add->a;
  if (add->a != acc && add->b != acc) return 0;
  for (unsigned i = 0; i < 8 && src != load; ++i) {
    const AirValue *v = f->v + src;
    if (air_int_width(v->type) < 32) return 0;
    if (v->op == AIR_COPY)
      src = v->a;
    else if (v->op == AIR_ZEXT && !sign && v->aux == (int)width && v->a == load)
      src = load;
    else if (!full && (v->op == AIR_ZEXT || v->op == AIR_SEXT) && v->aux == 4)
      src = v->a;
    else
      return 0;
  }
  return src == load ? (full ? 8u : 4u) : 0;
}

/* Typed reduction trials only. Require block-local integer expressions and
 * ordinary AirVars. In particular, even an unused trapping operation, store,
 * volatile access or call would make skipping scalar prefixes observable. */
static int air_vp_sum_ops(const AirFunction *f, unsigned blk, int header) {
  const AirBlock *b = f->block + blk;
  if (b->end - b->start > (header ? 24u : 256u)) return 0;
  for (unsigned i = b->start; i < b->end; ++i) {
    const AirValue *v = f->v + i;
    if (v->symbol_kind || air_int_width(v->type) < 32) return 0;
    switch (v->op) {
    case AIR_IMM:
      if (v->aux) return 0;
      break;
    case AIR_VGET: case AIR_VSET:
      if (v->aux || v->imm >= f->nvars || f->vars[v->imm].type != v->type ||
          (v->op == AIR_VSET && (header || v->a < b->start || v->a >= i))) return 0;
      break;
    case AIR_ICMP:
      if (!header || v->a < b->start || v->a >= i || v->b < b->start || v->b >= i)
        return 0;
      break;
    case AIR_ADD: case AIR_SUB: case AIR_MUL:
      if (header || v->aux || v->a < b->start || v->a >= i || v->b < b->start || v->b >= i)
        return 0;
      break;
    case AIR_LOAD: case AIR_ZEXT: case AIR_SEXT: case AIR_COPY:
      if (header || v->a < b->start || v->a >= i ||
          (v->op == AIR_LOAD && (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v))))
        return 0;
      break;
    default: return 0;
    }
  }
  return 1;
}

static int air_vp_sum_update(const AirFunction *f, unsigned set, AirOp op, uint64_t step) {
  const AirValue *s = f->v + set, *v = f->v + s->a;
  uint64_t delta;
  return s->type == AIR_U64 && v->op == op && v->type == AIR_U64 &&
         f->v[v->a].op == AIR_VGET && f->v[v->a].imm == s->imm &&
         air_cv_const(f, v->b, &delta) && delta == step;
}

/* Return the exact set of byte offsets in a modulo-32 sum. Each subtree
 * must be disjoint, including across terms of a single column. */
static int air_vp_column_terms(const AirFunction *f, const AirVpPlan *p,
                               unsigned id, unsigned update, unsigned *mask,
                               unsigned depth) {
  if (depth > 24) return 0;
  const AirValue *v = f->v + id;
  if (v->op == AIR_ADD)
    return air_vp_column_terms(f, p, v->a, update, mask, depth + 1) &&
           air_vp_column_terms(f, p, v->b, update, mask, depth + 1);
  if (((v->op == AIR_ZEXT || v->op == AIR_SEXT) && v->aux == 4) ||
      v->op == AIR_COPY ||
      (v->op == AIR_ZEXT && v->aux == 1 && f->v[v->a].op == AIR_LOAD))
    return air_vp_column_terms(f, p, v->a, update, mask, depth + 1);
  if (v->op != AIR_LOAD || v->aux != 1 || air_int_width(v->type) < 32) return 0;
  const AirValue *addr = f->v + v->a;
  uint64_t offset;
  if (addr->op != AIR_ADD || !air_cv_const(f, addr->b, &offset) || offset >= 16)
    return 0;
  if (!(p->ptr_backward && addr->a == f->v[update].a) &&
      (f->v[addr->a].op != AIR_VGET || f->v[addr->a].imm != p->ptr_slot ||
       (addr->a > update) != p->ptr_backward)) return 0;
  unsigned bit = 1u << offset;
  if (*mask & bit) return 0;
  *mask |= bit;
  return 1;
}

/* Four interleaved byte streams cover the whole group. Eight widened lanes
 * preserve residue modulo four across every unroll and backedge. */
static int air_vp_build_columns(const AirFunction *f, AirVpPlan *p, const unsigned *sets,
                                unsigned load) {
  /* The C frontend canonicalizes p -= 16 to p + (-16). */
  p->ptr_backward = air_vp_sum_update(f, sets[0], AIR_SUB, 16) ||
                    air_vp_sum_update(f, sets[0], AIR_ADD, UINT64_C(0) - 16);
  unsigned ptr_set = sets[p->ptr_backward ? 0 : 4];
  if (!p->ptr_backward && !air_vp_sum_update(f, ptr_set, AIR_ADD, 16)) return 0;
  p->ptr_slot = f->v[ptr_set].imm;
  unsigned covered = 0;
  for (unsigned j = 0; j < 4; ++j) {
    const AirValue *s = f->v + sets[j + p->ptr_backward];
    int wrapped = s->type == AIR_U32;
    const AirValue *add = f->v + air_vp_wrap32_core(f, s->a, &wrapped);
    if (!wrapped || (s->type != AIR_U64 && s->type != AIR_U32) || add->op != AIR_ADD ||
        f->v[add->a].op != AIR_VGET || f->v[add->a].imm != s->imm) return 0;
    unsigned mask = 0;
    if (!air_vp_column_terms(f, p, add->b, ptr_set, &mask, 0) ||
        (covered & mask) || !(mask & 15u)) return 0;
    unsigned col = __builtin_ctz(mask);
    if (mask != (0x1111u << col)) return 0;
    p->column_slot[col] = s->imm;
    covered |= mask;
  }
  if (covered != 0xffffu) return 0;
  unsigned base = f->v[f->v[ptr_set].a].a;
  unsigned ai = air_vp_add_access(p, f, NULL, 0, base, 1, 0, 0, 0, load);
  if (ai == UINT_MAX) return 0;
  p->nreds = p->needs_scratch = 1;
  p->reds[0] = (AirVpRed){.acc_slot = p->column_slot[0], .width = 4, .lane = AIR_LANE_ADD};
  return air_vp_emit_recipe(p, (AirVpRecipe){
      .kind = AIR_VPR_REDUCE, .dst = {AIR_VPO_ACC, 0}, .lhs = {AIR_VPO_MEM, ai},
      .width = 4, .src_width = 1, .lane = AIR_LANE_ADD}) && air_vp_check_legality(f, p);
}

/* One load per sum, no dependence through another accumulator, limit or
 * address. Read-only streams may overlap. All recipes own the same VF. */
static int air_vp_indexed_sums(const AirFunction *f, const AirAaFacts *facts, int have_aa,
                               AirVpPlan *p, const unsigned *sets, const unsigned *loads,
                               unsigned count, unsigned decrement) {
  for (unsigned j = 0; j < count; ++j) {
    unsigned set = sets[j], slot = f->v[set].imm, ld = loads[j];
    unsigned width = (unsigned)f->v[ld].aux & 15u;
    int sign = (f->v[ld].aux & 16) != 0;
    if ((width != 1 && width != 2 && width != 4 && width != 8) ||
        f->v[ld].aux != (int)(width + 16 * sign)) return 0;
    const AirValue *addr = f->v + f->v[ld].a;
    if (addr->op != AIR_ADD || f->v[addr->a].op != AIR_VGET ||
        f->v[addr->a].type != AIR_U64 || !air_vp_cloneable(f, addr->a, p, 0)) return 0;
    unsigned ix = addr->b;
    if (f->v[ix].op == AIR_MUL && f->v[f->v[ix].b].op == AIR_IMM &&
        f->v[f->v[ix].b].imm == width) ix = f->v[ix].a;
    else if (width != 1) return 0;
    /* SSA edge copies can publish --i after the load. The load must
     * consume the very same decrement or a subsequent read of its slot. */
    if (!(p->reverse_index && ix == f->v[decrement].a) &&
        ((p->reverse_index && ix <= decrement) || f->v[ix].op != AIR_VGET ||
         f->v[ix].imm != p->index)) return 0;

    unsigned acc = UINT_MAX;
    for (unsigned i = f->block[p->body].start; i < set; ++i)
      if (f->v[i].op == AIR_VGET && f->v[i].imm == slot) acc = i;
    if (acc == UINT_MAX) return 0;
    unsigned sw = air_vp_typed_sum(f, set, acc, ld, width, sign);
    if (!sw && !sign && (width == 4 || width == 8) &&
        f->v[ld].type == AIR_U64 && f->v[set].type == AIR_U64) {
      int wrapped = 0;
      const AirValue *add = f->v + air_vp_wrap32_core(f, f->v[set].a, &wrapped);
      if (wrapped != (width == 4) || add->op != AIR_ADD || add->a != acc ||
          (wrapped ? air_vp_wrap32_core(f, add->b, NULL) : add->b) != ld) return 0;
      sw = width;
    }
    if (!sw || (j && p->reds[0].width != sw)) return 0;
    unsigned ai = air_vp_add_access(p, f, facts, have_aa, addr->a, width, sign, 0, 0, ld);
    if (ai == UINT_MAX) return 0;
    p->reds[j] = (AirVpRed){.acc_slot = slot, .width = sw, .lane = AIR_LANE_ADD,
                             .is_signed = sign, .wrap32_sum = sw == 4};
    ++p->nreds;
    if (!air_vp_emit_recipe(p, (AirVpRecipe){
          .kind = AIR_VPR_REDUCE, .dst = {AIR_VPO_ACC, j}, .lhs = {AIR_VPO_MEM, ai},
          .width = sw, .src_width = width < sw ? width : 0,
          .lane = AIR_LANE_ADD, .is_signed = sign})) return 0;
  }
  p->needs_scratch = 1;
  return air_vp_check_legality(f, p);
}

static int air_vp_match_sums(const AirFunction *f, const AirVpCfg *cfg,
                             const AirAaFacts *facts, int have_aa, unsigned head,
                             AirVpPlan *p, int forward) {
  const AirBlock *h = f->block + head;
  unsigned rel;
  int invert;
  if (h->exit != AIR_JNZ || !h->target || h->target == air_jnz_false(h, head) ||
      !air_vp_sum_ops(f, head, 1) || !air_cv_relation(f, h->result, &rel, &invert) ||
      invert) return 0;
  const AirValue *cmp = f->v + rel, *idx = f->v + cmp->a, *limit = f->v + cmp->b;
  if (idx->op != AIR_VGET || idx->type != AIR_U64) return 0;
  /* Test the continuation predicate independently of physical layout. */
  AirCc cc = (AirCc)cmp->aux;
  unsigned body = h->target;
  if ((forward && cc == AIR_CC_UGE) ||
      (!forward && (cc == AIR_CC_ULT || cc == AIR_CC_ULE))) {
    cc = air_scev_invert_cc(cc);
    body = air_jnz_false(h, head);
  }
  const AirBlock *b = f->block + body;
  if (forward) {
    if (cc != AIR_CC_ULT || limit->op != AIR_VGET || limit->type != AIR_U64 ||
        p->has_start || p->has_if_conv || p->is_search || p->iv_narrow_sign ||
        p->index != idx->imm || p->body != body || p->latch == body ||
        p->nmembers != 3 || !air_vp_sum_ops(f, p->latch, 0)) return 0;
    unsigned init = air_vec_find_set(f, p->pre, p->index);
    if (init == UINT_MAX || f->v[init].op != AIR_IMM || f->v[init].imm ||
        f->v[init].symbol_kind) return 0;
    const AirBlock *l = f->block + p->latch;
    for (unsigned i = l->start; i < l->end; ++i)
      if (f->v[i].op == AIR_LOAD || (f->v[i].op == AIR_VSET &&
          (f->v[i].imm != p->index || !air_vp_sum_update(f, i, AIR_ADD, 1)))) return 0;
  } else {
    unsigned preds[3];
    int columns = cc == AIR_CC_UGE && limit->imm == 16;
    if (limit->op != AIR_IMM || (!columns && !(cc == AIR_CC_UGT && !limit->imm)) ||
        b->exit != AIR_JMP || b->target != head || !air_vp_cfg_pred_is1(cfg, body, head) ||
        air_vp_cfg_preds(cfg, head, preds, 3) != 2) return 0;
    unsigned pre = preds[0] == body ? preds[1] : preds[0];
    if (pre == head || f->block[pre].exit != AIR_JMP || f->block[pre].target != head ||
        !air_vp_cfg_dominates(cfg, f, pre, head)) return 0;
    *p = (AirVpPlan){.fn = f, .head = head, .body = body, .latch = body, .pre = pre,
                     .index = idx->imm, .columns = columns, .reverse_index = !columns};
    if (!air_vp_cfg_natural_loop(cfg, f, head, body, p->members, &p->nmembers) ||
        p->nmembers != 2) return 0;
  }
  /* Only the column plan bypasses the fixed-size scalar cost scratch. */
  if ((!p->columns && b->end - b->start > AIR_CV_MAX_BODY) ||
      !air_vp_sum_ops(f, body, 0)) return 0;
  unsigned sets[6], loads[16], ns = 0, nl = 0;
  for (unsigned i = b->start; i < b->end; ++i) {
    const AirValue *v = f->v + i;
    if (v->op == AIR_VSET) {
      if (ns == 6 || (forward && v->imm == p->index)) return 0;
      for (unsigned j = 0; j < ns; ++j)
        if (f->v[sets[j]].imm == v->imm) return 0;
      sets[ns++] = i;
    } else if (v->op == AIR_LOAD) {
      if (nl == 16) return 0;
      loads[nl++] = i;
    }
  }
  /* Parallel copies follow PHI column order. Recover the order of the
   * scalar updates before pairing independent accumulators with loads. */
  for (unsigned i = 1; i < ns; i++) {
    unsigned id = sets[i], j = i;
    while (j && f->v[sets[j-1]].a > f->v[id].a) {
      sets[j] = sets[j-1];
      j--;
    }
    sets[j] = id;
  }
  if (p->columns)
    return ns == 6 && nl == 16 && f->v[sets[5]].imm == p->index &&
           air_vp_sum_update(f, sets[5], AIR_SUB, 16) && air_vp_build_columns(f, p, sets, loads[0]);
  if (nl < (forward ? 2u : 1u) || nl > AIR_VP_MAX_REDS || ns != nl + !forward) return 0;
  if (!forward && (f->v[sets[0]].imm != p->index ||
                   !air_vp_sum_update(f, sets[0], AIR_SUB, 1))) return 0;
  return air_vp_indexed_sums(f, facts, have_aa, p, sets + !forward, loads, nl,
                             forward ? 0 : sets[0]);
}

/* Build recipes for a straight-line loop body (multi-statement maps, fills,
 * mixed-width conversions, reductions, any/all masks, early-exit search). */
static int air_vp_build_straight(const AirFunction *f, const AirAaFacts *facts,
                                 int have_aa, AirVpPlan *p, int typed) {
  const AirBlock *b = &f->block[p->body];
  unsigned loads[48], stores[16], sets[16];
  unsigned nloads = 0, nstores = 0, nsets = 0;

  for (unsigned i = b->start; i < b->end; ++i) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_LOAD) {
      if (nloads == 48) return 0;
      loads[nloads++] = i;
    } else if (v->op == AIR_STORE) {
      if (nstores == 16) return 0;
      stores[nstores++] = i;
    } else if (v->op == AIR_VSET && v->imm != p->index) {
      if (nsets == 16) return 0;
      sets[nsets++] = i;
    }
  }
  if (p->latch != p->body) {
    const AirBlock *lb = &f->block[p->latch];
    for (unsigned i = lb->start; i < lb->end; ++i)
      if (f->v[i].op == AIR_VSET && f->v[i].imm != p->index) return 0;
  }

  /* Early-exit search loop: cond_body with 1 load, 0 stores, 0 data VSETs. */
  if (p->is_search) {
    if (nstores != 0 || nloads != 1 || nsets != 0) return 0;
    const AirValue *ld = &f->v[loads[0]];
    unsigned width = (unsigned)ld->aux & 15u;
    if (width != 1 && width != 2 && width != 4) return 0;
    unsigned base;
    if (!air_vp_address(f, ld->a, p->index, width, p, &base)) return 0;
    unsigned rel;
    int inv;
    if (!air_cv_relation(f, b->result, &rel, &inv)) return 0;
    const AirValue *sc = &f->v[rel];
    if (sc->op != AIR_ICMP || (sc->aux != AIR_CC_EQ && sc->aux != AIR_CC_NE))
      return 0;
    unsigned other = UINT_MAX;
    if (air_cv_core(f, sc->a) == loads[0]) other = sc->b;
    else if (air_cv_core(f, sc->b) == loads[0]) other = sc->a;
    if (other == UINT_MAX || !air_vp_cloneable(f, other, p, 0)) return 0;
    int exit_false = air_vp_in_loop(p, b->target);
    unsigned ai = air_vp_add_access(p, f, facts, have_aa, base, width, 0, 0, 0, loads[0]);
    uint64_t imm;
    unsigned bi = air_cv_const(f, other, &imm)
        ? air_vp_add_bcast(p, f, UINT_MAX, imm, width, 0, 0)
        : air_vp_add_bcast(p, f, other, 0, width, 0, 0);
    if (ai == UINT_MAX || bi == UINT_MAX) return 0;
    unsigned flip = (unsigned)((sc->aux == AIR_CC_NE) ^ (inv ^ exit_false));
    if (!air_vp_emit_recipe(p, (AirVpRecipe){
          .kind = AIR_VPR_SEARCH, .lhs = {AIR_VPO_MEM, ai},
          .rhs = {AIR_VPO_BCAST, bi}, .width = width, .lane = -1,
          .search_flip = flip, .eq_expr = other == sc->a ? sc->b : sc->a,
          .eq_load = loads[0], .eq_key = other}))
      return 0;
    return air_vp_check_legality(f, p);
  }

  /* Separate loop-local temporary VSETs (never read before their VSET and
   * never read outside `body`) from reduction accumulators. */
  AirVpLowerCtx ctx = {
    .f = f, .facts = facts, .have_aa = have_aa, .p = p,
    .blk = p->body, .blk_start = b->start
  };
  unsigned red_sets[4], nred_sets = 0;
  for (unsigned j = 0; j < nsets; ++j) {
    unsigned sid = sets[j];
    unsigned slot = (unsigned)f->v[sid].imm;
    int read_before = 0;
    for (unsigned i = b->start; i < sid; ++i)
      if (f->v[i].op == AIR_VGET && f->v[i].imm == slot) { read_before = 1; break; }
    int used_out = air_vp_slot_used_outside_block(f, p->body, slot);
    if (!read_before && !used_out) {
      /* Pure loop-local temporary variable (e.g., `uint32_t t = a[i] + b[i];`). */
      int updated = 0;
      for (unsigned k = 0; k < ctx.nlocals; ++k)
        if (ctx.local_slots[k] == slot) { ctx.local_vals[k] = f->v[sid].a; updated = 1; break; }
      if (!updated) {
        if (ctx.nlocals >= AIR_VP_MAX_LOCAL_SLOTS) return 0;
        ctx.local_slots[ctx.nlocals] = slot;
        ctx.local_vals[ctx.nlocals] = f->v[sid].a;
        ctx.nlocals++;
      }
    } else {
      if (nred_sets == 4) return 0;
      red_sets[nred_sets++] = sid;
    }
  }

  /* Pure store-free loops: reductions (XOR/ADD/MIN/MAX/ADDW32/MADDW) or MASK (any/all). */
  if (nstores == 0 && nred_sets == 1) {
    unsigned acc_set = red_sets[0];
    unsigned acc_slot = (unsigned)f->v[acc_set].imm;
    unsigned acc_read = UINT_MAX;
    for (unsigned i = f->v[acc_set].a; i-- > b->start;)
      if (f->v[i].op == AIR_VGET && f->v[i].imm == acc_slot) { acc_read = i; break; }
    if (acc_read == UINT_MAX) return 0;

    /* PMADDWD dot product: 2 loads of width 2 masked <= 0x7fff. */
    if (nloads == 2) {
      for (unsigned j = 0; j < 2; ++j)
        if (((unsigned)f->v[loads[j]].aux & 15u) != 2) return 0;
      unsigned base_a, base_b;
      if (!air_vp_address(f, f->v[loads[0]].a, p->index, 2, p, &base_a) ||
          !air_vp_address(f, f->v[loads[1]].a, p->index, 2, p, &base_b)) return 0;
      if (air_int_width(f->vars[acc_slot].type) < 32) return 0;
      const AirValue *sum = &f->v[air_cv_core(f, f->v[acc_set].a)];
      if (sum->op != AIR_ADD) return 0;
      unsigned prod_id;
      if (air_cv_core(f, sum->a) == acc_read) prod_id = sum->b;
      else if (air_cv_core(f, sum->b) == acc_read) prod_id = sum->a;
      else return 0;
      const AirValue *prod = &f->v[air_cv_core(f, prod_id)];
      if (prod->op != AIR_MUL) return 0;
      unsigned mul[2] = {prod->a, prod->b}, seen[2] = {0, 0};
      uint64_t masks[2] = {0, 0};
      for (unsigned j = 0; j < 2; ++j) {
        const AirValue *andv = &f->v[air_cv_core(f, mul[j])];
        if (andv->op != AIR_AND) return 0;
        unsigned loadside = UINT_MAX, maskid = UINT_MAX;
        for (unsigned k = 0; k < 2; ++k) {
          if (air_cv_core(f, andv->a) == loads[k]) { loadside = k; maskid = andv->b; }
          else if (air_cv_core(f, andv->b) == loads[k]) { loadside = k; maskid = andv->a; }
        }
        uint64_t mask;
        if (loadside == UINT_MAX || !air_cv_const(f, maskid, &mask) ||
            !mask || mask > 0x7fffu || seen[loadside]) return 0;
        seen[loadside] = 1;
        masks[loadside] = mask;
      }
      if (!seen[0] || !seen[1]) return 0;
      unsigned aa = air_vp_add_access(p, f, facts, have_aa, base_a, 2, 0, 0, 0, loads[0]);
      unsigned ab = air_vp_add_access(p, f, facts, have_aa, base_b, 2, 0, 0, 0, loads[1]);
      unsigned ba = air_vp_add_bcast(p, f, UINT_MAX, masks[0], 2, 0, 0);
      unsigned bb = air_vp_add_bcast(p, f, UINT_MAX, masks[1], 2, 0, 0);
      unsigned ta = air_vp_alloc_temp(p), tb = air_vp_alloc_temp(p);
      if (aa == UINT_MAX || ab == UINT_MAX || ba == UINT_MAX || bb == UINT_MAX ||
          ta == UINT_MAX || tb == UINT_MAX) return 0;
      p->reds[0] = (AirVpRed){
        .acc_slot = acc_slot, .width = 2, .lane = AIR_LANE_MADDW_LO, .madd = 1
      };
      p->nreds = 1;
      p->needs_scratch = 1;
      if (!air_vp_emit_recipe(p, (AirVpRecipe){
            .kind = AIR_VPR_BIN, .dst = {AIR_VPO_TEMP, ta},
            .lhs = {AIR_VPO_MEM, aa}, .rhs = {AIR_VPO_BCAST, ba},
            .width = 2, .lane = -1, .bit = AIR_VEC_AND}) ||
          !air_vp_emit_recipe(p, (AirVpRecipe){
            .kind = AIR_VPR_BIN, .dst = {AIR_VPO_TEMP, tb},
            .lhs = {AIR_VPO_MEM, ab}, .rhs = {AIR_VPO_BCAST, bb},
            .width = 2, .lane = -1, .bit = AIR_VEC_AND}) ||
          !air_vp_emit_recipe(p, (AirVpRecipe){
            .kind = AIR_VPR_REDUCE, .dst = {AIR_VPO_ACC, 0},
            .lhs = {AIR_VPO_TEMP, ta}, .rhs = {AIR_VPO_TEMP, tb},
            .width = 2, .lane = AIR_LANE_MADDW_LO}))
        return 0;
      return air_vp_check_legality(f, p);
    }

    if (nloads != 1) return 0;
    const AirValue *ld = &f->v[loads[0]];
    unsigned width = (unsigned)ld->aux & 15u;
    int load_signed = ((unsigned)ld->aux & 16u) != 0;
    if (width != 1 && width != 2 && width != 4 && width != 8) return 0;
    unsigned base;
    if (!air_vp_address(f, ld->a, p->index, width, p, &base)) return 0;

    /* any/all/count mask reduction:
     *   acc = acc OR/AND (a[i] EQ/NE k)   (width 1, 2, 4)
     *   acc = acc + (a[i] EQ/NE k)        (width 1, optional 32-bit wrap) */
    {
      int saw_mw = 0;
      unsigned mcore = air_vp_wrap32_core(f, f->v[acc_set].a, &saw_mw);
      const AirValue *count_raw = &f->v[mcore];
      int is_count = (count_raw->op == AIR_ADD && width == 1 &&
                      air_int_width(count_raw->type) >= 32 &&
                      air_int_width(f->vars[acc_slot].type) >= 32);
      if (is_count && air_int_width(f->vars[acc_slot].type) == 32) saw_mw = 1;
      /* Only the count recognizer needs the exact modulo-32 peeling.
       * Keep the existing any/all recognizer on its original path: the
       * C frontend may zero-extend a boolean OR/AND to 32 bits. */
      const AirValue *raw = is_count ? count_raw :
          &f->v[air_cv_core(f, f->v[acc_set].a)];
      if (is_count || ((raw->op == AIR_OR || raw->op == AIR_AND) && width != 8)) {
        unsigned cid = UINT_MAX;
        unsigned ra = is_count && saw_mw ? air_vp_wrap32_core(f, raw->a, NULL) : air_cv_core(f, raw->a);
        unsigned rb = is_count && saw_mw ? air_vp_wrap32_core(f, raw->b, NULL) : air_cv_core(f, raw->b);
        if (ra == acc_read) cid = rb;
        else if (rb == acc_read) cid = ra;
        if (cid != UINT_MAX) {
          const AirValue *cond = &f->v[air_cv_core(f, cid)];
          if (cond->op == AIR_ICMP &&
              (cond->aux == AIR_CC_EQ || cond->aux == AIR_CC_NE)) {
            unsigned other = UINT_MAX;
            if (air_cv_core(f, cond->a) == loads[0]) other = cond->b;
            else if (air_cv_core(f, cond->b) == loads[0]) other = cond->a;
            if (other != UINT_MAX && air_vp_cloneable(f, other, p, 0)) {
              unsigned ai = air_vp_add_access(p, f, facts, have_aa, base, width,
                                              load_signed, 0, 0, loads[0]);
              uint64_t imm;
              unsigned bi = air_cv_const(f, other, &imm)
                  ? air_vp_add_bcast(p, f, UINT_MAX, imm, width, 0, 0)
                  : air_vp_add_bcast(p, f, other, 0, width, 0, 0);
              if (ai == UINT_MAX || bi == UINT_MAX) return 0;
              if (!air_vp_emit_recipe(p, (AirVpRecipe){
                    .kind = AIR_VPR_MASK, .lhs = {AIR_VPO_MEM, ai},
                    .rhs = {AIR_VPO_BCAST, bi}, .width = width, .lane = -1,
                    .mask_any = raw->op == AIR_OR,
                    .mask_ne = cond->aux == AIR_CC_NE,
                    .mask_count = is_count,
                    .mask_wrap32 = is_count && saw_mw,
                    .acc_slot = acc_slot, .eq_expr = other == cond->a ? cond->b : cond->a,
                    .eq_load = loads[0], .eq_key = other}))
                return 0;
              return air_vp_check_legality(f, p);
            }
          }
        }
      }
    }

    unsigned sum_width = typed && nsets == 1
        ? air_vp_typed_sum(f, acc_set, acc_read, loads[0], width, load_signed) : 0;
    if (sum_width) {
      unsigned ai = air_vp_add_access(p, f, facts, have_aa, base, width,
                                      load_signed, 0, 0, loads[0]);
      if (ai == UINT_MAX) return 0;
      p->reds[0] = (AirVpRed){.acc_slot = acc_slot, .width = sum_width,
          .lane = AIR_LANE_ADD, .is_signed = load_signed, .wrap32_sum = sum_width == 4};
      p->nreds = p->needs_scratch = 1;
      return air_vp_emit_recipe(p, (AirVpRecipe){
          .kind = AIR_VPR_REDUCE, .dst = {AIR_VPO_ACC, 0}, .lhs = {AIR_VPO_MEM, ai},
          .width = sum_width, .src_width = width < sum_width ? width : 0,
          .lane = AIR_LANE_ADD, .is_signed = load_signed}) && air_vp_check_legality(f, p);
    }

    /* Direct reduction: XOR / ADD / MIN / MAX. */
    const AirValue *x = &f->v[f->v[acc_set].a];
    int lane = -1, widen_sum = 0, red_signed = 0, wrap32_sum = 0;
    /* The C frontend stores a modulo-32 sum as an explicit zero extension
     * of a 64-bit add. It is safe to reassociate the low 32 bits, but not
     * to retain carries in the scalar accumulator across the vector/tail
     * boundary. Never strip arbitrary extensions: e.g. a 16-bit intermediate
     * truncation or sign extension has different observable semantics. */
    int saw_wrap = 0;
    unsigned core = air_vp_wrap32_core(f, f->v[acc_set].a, &saw_wrap);
    if ((saw_wrap || air_int_width(f->vars[acc_slot].type) == 32) &&
        width == 4 && !load_signed &&
        air_int_width(f->vars[acc_slot].type) >= 32 &&
        f->v[core].op == AIR_ADD && air_int_width(f->v[core].type) >= 32) {
      x = &f->v[core];
      wrap32_sum = 1;
    }
    if (x->op == AIR_XOR || x->op == AIR_ADD) {
      unsigned lhs = x->a, rhs = x->b;
      if (wrap32_sum) {
        lhs = air_vp_wrap32_core(f, lhs, NULL);
        rhs = air_vp_wrap32_core(f, rhs, NULL);
      }
      if (!((lhs == loads[0] && rhs == acc_read) ||
            (rhs == loads[0] && lhs == acc_read))) return 0;
      lane = x->op == AIR_ADD ? AIR_LANE_ADD : AIR_LANE_XOR;
      if (x->op == AIR_ADD && width != 8 && !wrap32_sum) {
        if (width != 4 || load_signed) return 0;
        widen_sum = 1;
        lane = AIR_LANE_ADDW32_LO;
      }
      if (x->op == AIR_XOR && width != 8 && load_signed) return 0;
    } else if (x->op == AIR_SELECT) {
      const AirValue *cond = &f->v[x->a];
      if (cond->op != AIR_ICMP) return 0;
      unsigned a = cond->a, bb = cond->b;
      if (!((a == loads[0] && bb == acc_read) || (a == acc_read && bb == loads[0])))
        return 0;
      int gt = cond->aux == AIR_CC_SGT || cond->aux == AIR_CC_UGT;
      int lt = cond->aux == AIR_CC_SLT || cond->aux == AIR_CC_ULT;
      if (!gt && !lt) return 0;
      int csigned = cond->aux == AIR_CC_SGT || cond->aux == AIR_CC_SLT;
      if (width != 8 && csigned != load_signed) return 0;
      int sel_load_true = x->b == loads[0];
      int sel_acc_true = x->b == acc_read;
      if (!sel_load_true && !sel_acc_true) return 0;
      int cond_means_first_less = lt;
      int load_is_first = a == loads[0];
      int result_is_min = sel_load_true ? (load_is_first == cond_means_first_less)
                                        : !(load_is_first == cond_means_first_less);
      lane = result_is_min ? (csigned ? AIR_LANE_MIN_S : AIR_LANE_MIN_U)
                           : (csigned ? AIR_LANE_MAX_S : AIR_LANE_MAX_U);
      red_signed = csigned;
    } else {
      return 0;
    }

    unsigned ai = air_vp_add_access(p, f, facts, have_aa, base, width,
                                    load_signed, 0, 0, loads[0]);
    if (ai == UINT_MAX) return 0;
    p->reds[0] = (AirVpRed){
      .acc_slot = acc_slot, .width = width, .lane = lane,
      .is_signed = red_signed, .widen_sum = widen_sum, .wrap32_sum = wrap32_sum
    };
    p->nreds = 1;
    p->needs_scratch = 1;
    if (!air_vp_emit_recipe(p, (AirVpRecipe){
          .kind = AIR_VPR_REDUCE, .dst = {AIR_VPO_ACC, 0},
          .lhs = {AIR_VPO_MEM, ai}, .width = width, .lane = lane,
          .is_signed = red_signed}))
      return 0;
    return air_vp_check_legality(f, p);
  }

  /* Single- or multi-statement store body (fills, copies, maps, expression
   * DAGs, mixed-width widening/narrowing, multiple stores). */
  if (nstores == 0 || nred_sets != 0) return 0;

  /* Walk statements in program order so loop-local VSETs and private frame
   * locals are resolved at the exact point each store executes! */
  ctx.nlocals = 0;
  ctx.nlocal_frames = 0;
  ctx.stride_elems = 1;
  unsigned real_store_ids[16], nreal_stores = 0;
  int unit_ok = 1;
  for (unsigned i = b->start; i < b->end; ++i) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_VSET && v->imm != p->index) {
      unsigned slot = (unsigned)v->imm;
      int updated = 0;
      for (unsigned k = 0; k < ctx.nlocals; ++k)
        if (ctx.local_slots[k] == slot) { ctx.local_vals[k] = v->a; updated = 1; break; }
      if (!updated) {
        if (ctx.nlocals >= AIR_VP_MAX_LOCAL_SLOTS) return 0;
        ctx.local_slots[ctx.nlocals] = slot;
        ctx.local_vals[ctx.nlocals] = v->a;
        ctx.nlocals++;
      }
      continue;
    }
    if (v->op != AIR_STORE) continue;
    unsigned sw = (unsigned)v->aux & 15u;
    if (sw != 1 && sw != 2 && sw != 4 && sw != 8) return 0;
    /* Check if this is a store to a loop-local private scalar frame temporary. */
    {
      int64_t fo;
      if (air_aa_frame_offset(f, v->a, &fo) &&
          air_vp_frame_private_to_block(f, p->body, fo, sw)) {
        int read_before = 0;
        for (unsigned u = b->start; u < i; ++u) {
          int64_t lfo;
          if (f->v[u].op == AIR_LOAD && air_aa_frame_offset(f, f->v[u].a, &lfo) &&
              lfo == fo) { read_before = 1; break; }
        }
        int already = 0;
        for (unsigned k = 0; k < ctx.nlocal_frames; ++k)
          if (ctx.local_frame_off[k] == fo && ctx.local_frame_w[k] == sw) {
            ctx.local_frame_val[k] = v->b; already = 1; break;
          }
        if (!already && !read_before) {
          if (ctx.nlocal_frames >= AIR_VP_MAX_LOCAL_SLOTS) return 0;
          ctx.local_frame_off[ctx.nlocal_frames] = fo;
          ctx.local_frame_w[ctx.nlocal_frames] = sw;
          ctx.local_frame_val[ctx.nlocal_frames] = v->b;
          ctx.nlocal_frames++;
          continue;
        }
        if (already) continue;
      }
    }
    if (nreal_stores < 16) real_store_ids[nreal_stores] = i;
    nreal_stores++;
    if (!unit_ok) continue;
    unsigned dst_base, dse = 0, dle = 0;
    if (!air_vp_affine_addr(&ctx, v->a, p->index, sw, &dst_base, &dse, &dle, 0) ||
        dse != 1 || dle != 0) { unit_ok = 0; continue; }
    unsigned dst_ai = air_vp_add_access(p, f, facts, have_aa, dst_base, sw,
                                        0, 1, 0, i);
    if (dst_ai == UINT_MAX) { unit_ok = 0; continue; }
    AirVpOpnd dst = {AIR_VPO_MEM, dst_ai};

    /* Check if the stored expression can write directly into `dst` (safe when
     * no later store or expression reuses this SSA value as a temp). */
    unsigned val_id = air_vp_resolve_local(&ctx, v->b);
    unsigned val_uses = 0;
    for (unsigned u = i + 1; u < b->end; ++u) {
      const AirValue *uv = &f->v[u];
      int ar = air_mode_arity(uv->op, uv->aux);
      if ((ar >= 1 && uv->a == val_id) || (ar >= 2 && uv->b == val_id) ||
          (ar == 3 && uv->c == val_id))
        val_uses++;
    }
    AirVpOpnd pref = val_uses == 0 ? dst : (AirVpOpnd){0};
    AirVpOpnd res;
    ctx.floor_w = air_vp_min_compute_width(&ctx, val_id, 0);
    if (!air_vp_lower_expr(&ctx, val_id, sw, pref, &res, 0)) { unit_ok = 0; continue; }
    ctx.floor_w = 0;

    if (res.kind == AIR_VPO_BCAST) {
      if (!air_vp_emit_recipe(p, (AirVpRecipe){
            .kind = AIR_VPR_FILL, .dst = dst, .lhs = res,
            .width = sw, .lane = -1, .bit = AIR_VEC_OR}))
        { unit_ok = 0; continue; }
    } else if (res.kind == AIR_VPO_MEM && res.idx == dst.idx) {
      /* Already written directly to dst by pref! */
    } else {
      /* Copy from MEM or TEMP to dst. */
      if (!air_vp_emit_recipe(p, (AirVpRecipe){
            .kind = AIR_VPR_COPY, .dst = dst, .lhs = res,
            .width = sw, .lane = -1, .bit = AIR_VEC_OR}))
        { unit_ok = 0; continue; }
    }
  }

  /* The existing start-relative vector guard and scalar tail already
     serve started hand-unrolled loops. Admit the strict single-range,
     constant-byte fill subset without another CFG or alias recognizer. */
  if (p->has_start && unit_ok && nreal_stores == 1 && nloads == 0 &&
      nsets == 0 && p->nrecipes == 1 && p->naccesses == 1 && p->nbcasts == 1 &&
      p->recipes[0].kind == AIR_VPR_FILL && p->recipes[0].lhs.kind == AIR_VPO_BCAST &&
      p->recipes[0].lhs.idx == 0 && p->bcasts[0].val_id == UINT_MAX &&
      !p->bcasts[0].is_float && !p->bcasts[0].xor_signbit &&
      !p->bcasts[0].is_shift_count && !p->bcasts[0].clamp_max &&
      p->bcasts[0].width == p->accesses[0].width &&
      p->accesses[0].is_store && !p->accesses[0].cond_only &&
      f->is_aot && (f->target_features & (AIR_FEATURE_AVX2 | AIR_FEATURE_AVX512F))) {
    unsigned byte;
    const char *trial = getenv("AIR_CV_STARTED_FILL_TRIAL");
    if (trial && trial[0] == '1' && !trial[1] &&
        air_small_fill_byte(p->bcasts[0].imm_val, p->bcasts[0].width, &byte) &&
        air_vp_check_legality(f, p)) {
      p->direct_fill=1;
      p->needs_scratch=0;
      return 1;
    }
  }

  if (!p->has_start && unit_ok && nreal_stores > 0 && p->nrecipes > 0)
    return air_vp_check_legality(f, p);

  /* Fallback: detect hand-unrolled strided-K contiguous loops (K = 4 or 2),
   * e.g. `dst[x*4 + 0..3] += src[x*4 + 0..3] * coeff`. */
  if (nreal_stores == 4 || (!p->has_start && nreal_stores == 2)) {
    unsigned K = nreal_stores;
    const AirValue *s0 = &f->v[real_store_ids[0]];
    unsigned sw = (unsigned)s0->aux & 15u;
    if (sw && K * sw <= 16u && ((K * sw) & (K * sw - 1u)) == 0) {
      unsigned base0 = 0, se0 = 0, le0 = 0;
      int match = air_vp_affine_addr(&ctx, s0->a, p->index, sw, &base0, &se0, &le0, 0) &&
                  se0 == K && le0 == 0;
      for (unsigned l = 1; l < K && match; ++l) {
        const AirValue *sl = &f->v[real_store_ids[l]];
        unsigned bl = 0, sel = 0, lel = 0;
        if (sl->aux != s0->aux ||
            !air_vp_affine_addr(&ctx, sl->a, p->index, sw, &bl, &sel, &lel, 0) ||
            sel != K || lel != l || !air_vp_same_root(f, base0, bl) ||
            !air_vp_isomorphic_lane(&ctx, s0->b, sl->b, K, l, 0))
          match = 0;
      }
      if (match) {
        /* Reset partial plan state and lower lane 0 with stride_elems = K. */
        p->naccesses = p->nrt_checks = p->aa_elided = 0;
        p->nbcasts = p->ntemps = p->nrecipes = 0;
        p->nwritten = 0;
        p->max_width = p->min_width = 0;
        p->needs_scratch = 0;
        p->unroll_lanes = K;
        memset(ctx.val_opnd, 0, sizeof(ctx.val_opnd));
        memset(ctx.val_width, 0, sizeof(ctx.val_width));
        ctx.stride_elems = K;
        ctx.floor_w = 0;
        unsigned dst_ai = air_vp_add_access(p, f, facts, have_aa, base0, sw,
                                            0, 1, 0, real_store_ids[0]);
        if (dst_ai != UINT_MAX) {
          AirVpOpnd dst = {AIR_VPO_MEM, dst_ai};
          AirVpOpnd res;
          if (air_vp_lower_expr(&ctx, air_vp_resolve_local(&ctx, s0->b), sw, dst, &res, 0)) {
            int ok = 1;
            if (res.kind == AIR_VPO_BCAST)
              ok = air_vp_emit_recipe(p, (AirVpRecipe){
                  .kind = AIR_VPR_FILL, .dst = dst, .lhs = res,
                  .width = sw, .lane = -1, .bit = AIR_VEC_OR});
            else if (!(res.kind == AIR_VPO_MEM && res.idx == dst.idx))
              ok = air_vp_emit_recipe(p, (AirVpRecipe){
                  .kind = AIR_VPR_COPY, .dst = dst, .lhs = res,
                  .width = sw, .lane = -1, .bit = AIR_VEC_OR});
            if (ok && p->nrecipes > 0 && air_vp_check_legality(f, p))
              return 1;
          }
        }
      }
    }
  }
  return 0;
}

/* ---------------------------------------------------------------------------
 * Phase 3: Per-Target Legality, Cost Model & (VF, UF) Selection
 * ------------------------------------------------------------------------- */
static int air_vp_recipe_supported(const AirVpTargetModel *tm,
                                   const AirVpRecipe *r, unsigned vec_bytes) {
  int wide = vec_bytes == 32;
  int zmm = vec_bytes == 64;
  if (wide && !tm->has_avx2) return 0;
  if(r->kind==AIR_VPR_FMA)return tm->target==AIR_TARGET_X64_SYSV&&!zmm&&
    (tm->features&AIR_CPU_FMA3)&&(r->width==4u||r->width==8u);
  if (r->kind == AIR_VPR_REDUCE && r->src_width) {
    /* Only the YMM LOAD form has VPMOVZXBD/WD/DQ in fixed-width AIR. */
    return tm->is_x64 && wide && !r->is_signed && r->lane == AIR_LANE_ADD &&
           ((r->width == 4 && (r->src_width == 1 || r->src_width == 2)) ||
            (r->width == 8 && r->src_width == 4));
  }
  if (zmm) {
    if (!tm->has_avx512f) return 0;
    /* 64B AVX-512F ZMM path lowers via register-SSA AIR_SVEC (vec_bytes=64):
     * supports full-width 64B fill/copy, 32/64-bit lane binary ops (including
     * vpmulld and FP arithmetic), and direct 32/64-bit reductions. Ops needing
     * AVX2-only byte/16-bit/widen/narrow/cmp-mask forms stay on 32B/16B. */
    if (r->kind == AIR_VPR_FILL || r->kind == AIR_VPR_COPY)
      return 1;
    if (r->kind == AIR_VPR_I2F)
      return r->width == 4 && r->src_width == 4 && r->is_signed;
    if (r->kind == AIR_VPR_BIN) {
      if (r->width != 4 && r->width != 8) return 0;
      if (r->lane < 0) return 1;
      switch (r->lane) {
      case AIR_LANE_AND: case AIR_LANE_OR: case AIR_LANE_XOR: case AIR_LANE_ANDN:
      case AIR_LANE_ADD: case AIR_LANE_SUB:
      case AIR_LANE_FADD: case AIR_LANE_FSUB:
      case AIR_LANE_FMUL: case AIR_LANE_FDIV:
        return 1;
      case AIR_LANE_MUL:
        return r->width == 4;
      default:
        return 0;
      }
    }
    if (r->kind == AIR_VPR_REDUCE) {
      if (r->width != 4 && r->width != 8) return 0;
      if (r->lane < 0) return 1;
      return r->lane == AIR_LANE_ADD || r->lane == AIR_LANE_XOR ||
             r->lane == AIR_LANE_AND || r->lane == AIR_LANE_OR ||
             r->lane == AIR_LANE_FADD;
    }
    return 0;
  }

  switch (r->kind) {
  case AIR_VPR_FILL:
  case AIR_VPR_COPY:
    return 1; /* V128_BIN_MEM OR on all targets; V256_LANE_MEM OR on AVX2. */
  case AIR_VPR_SPLAT_LOAD:
    return tm->has_lane_ops && !wide && r->width == 4;
  case AIR_VPR_MASK:
    return (tm->has_cmp_mask || (tm->has_neon_mask && !wide)) && r->width < 8;
  case AIR_VPR_SEARCH:
    return tm->has_cmp_mask && r->width < 8;
  case AIR_VPR_CMP:
    if (!tm->has_ifconv_cmp) return 0;
    if (r->cmp_aux > 9) return 0;
    /* EQ64 is PCMPEQQ on x64, which is SSE4.1 (no SSE2 form). NEON and
     * SIMD128 have native 64-bit lane equality. */
    if (tm->is_x64 && r->cmp_aux == 9 && !tm->has_sse41) return 0;
    return 1;
  case AIR_VPR_WIDEN:
    if (!tm->has_lane_ops || tm->target == AIR_TARGET_RV64 || tm->target == AIR_TARGET_S390X) return 0;
    if (r->src_width >= r->width) return 0;
    if ((vec_bytes / r->width) * r->src_width < 4) return 0;
    return 1;
  case AIR_VPR_I2F:
    return (tm->is_x64 || tm->has_neon_mask) && r->width == 4u &&
           (r->src_width == 1u || r->src_width == 2u ||
            (r->src_width == 4u && r->is_signed));
  case AIR_VPR_NARROW:
    if (!tm->has_lane_ops || tm->target == AIR_TARGET_RV64 || tm->target == AIR_TARGET_S390X) return 0;
    if (r->src_width <= r->width) return 0;
    if ((16u / r->src_width) * r->width < 4) return 0;
    return 1;
  case AIR_VPR_BIN:
  case AIR_VPR_REDUCE: {
    if (r->lane < 0) return 1; /* BIN_MEM works on all vector targets. */
    if (!tm->has_lane_ops) {
      /* Non-x64 targets lower XOR reduce via BIN_MEM. */
      return r->kind == AIR_VPR_REDUCE && r->lane == AIR_LANE_XOR && !wide;
    }
    switch (r->lane) {
    case AIR_LANE_AND: case AIR_LANE_OR: case AIR_LANE_XOR: case AIR_LANE_ANDN:
    case AIR_LANE_ADD: case AIR_LANE_SUB:
      return 1;
    case AIR_LANE_SHL: case AIR_LANE_SHR: case AIR_LANE_SAR:
      return r->width > 1 && (r->lane != AIR_LANE_SAR || r->width < 8);
    case AIR_LANE_ADDW32_LO: case AIR_LANE_ADDW32_HI:
      return r->width == 4 && tm->target != AIR_TARGET_RV64 && tm->target != AIR_TARGET_S390X;
    case AIR_LANE_MADDW_LO: case AIR_LANE_MADDW_HI:
      return !wide && r->width == 2 && tm->target != AIR_TARGET_RV64 && tm->target != AIR_TARGET_S390X;
    case AIR_LANE_PAIR_ADD64: case AIR_LANE_PAIR_MUL32:
      return tm->is_x64 && (tm->features&AIR_CPU_SSE2) && !wide && r->width==8;
    case AIR_LANE_MUL:
      return r->width == 2 || (r->width == 4 && (tm->has_mul32 ||
               (tm->is_x64 && !wide && r->const_mul32)));
    case AIR_LANE_MIN_U: case AIR_LANE_MAX_U:
      return r->width == 1 || (!tm->is_x64 && (r->width == 2 || r->width == 4)) ||
             (tm->is_x64 && tm->has_sse41 && r->kind==AIR_VPR_BIN && r->width==4);
    case AIR_LANE_MIN_S: case AIR_LANE_MAX_S:
      return r->width == 2 || r->width == 4;
    case AIR_LANE_SUBUS:
      return (r->width == 1 || r->width == 2) &&
             tm->target != AIR_TARGET_RV64 && tm->target != AIR_TARGET_S390X;
    case AIR_LANE_FADD: case AIR_LANE_FSUB:
    case AIR_LANE_FMUL: case AIR_LANE_FDIV:
      if (tm->target == AIR_TARGET_S390X && r->width == 4 && !(tm->features & AIR_CPU_S390_VXE))
        return 0;
      return r->width == 4 || r->width == 8;
    default:
      return 0;
    }
  }
  default:
    return 0;
  }
}

static unsigned air_vp_recipe_cost(const AirVpTargetModel *tm,
                                   const AirVpRecipe *r, unsigned vec_bytes) {
  int wide = vec_bytes == 32;
  switch (r->kind) {
  case AIR_VPR_FMA: return tm->vec_mul + tm->vec_fill + 2;
  case AIR_VPR_FILL:
  case AIR_VPR_COPY:
    return tm->vec_fill;
  case AIR_VPR_SPLAT_LOAD:
    return tm->vec_fill;
  case AIR_VPR_WIDEN:
    return wide ? (tm->vec_widen > 2 ? tm->vec_widen - 2 : tm->vec_widen) : tm->vec_widen;
  case AIR_VPR_I2F:
    return (r->src_width < 4u ? tm->vec_widen : 0u) + tm->vec_lane;
  case AIR_VPR_NARROW:
    return wide ? tm->vec_narrow + 4 : tm->vec_narrow;
  case AIR_VPR_CMP:
    return tm->vec_cmp;
  case AIR_VPR_MASK:
    return tm->vec_cmp + tm->vec_movemask + 4;
  case AIR_VPR_SEARCH:
    return tm->vec_cmp + tm->vec_movemask + 6;
  case AIR_VPR_BIN:
  case AIR_VPR_REDUCE:
    /* The widening load feeds the lane op directly, saving one transfer. */
    if (r->kind == AIR_VPR_REDUCE && r->src_width)
      return tm->vec_lane + tm->vec_widen - tm->vec_fill;
    if (r->lane < 0) return tm->vec_bin;
    switch (r->lane) {
    case AIR_LANE_AND: case AIR_LANE_OR: case AIR_LANE_XOR:
      return tm->vec_bin;
    case AIR_LANE_ANDN:
      return tm->vec_andn;
    case AIR_LANE_ADD: case AIR_LANE_SUB: case AIR_LANE_SUBUS:
    case AIR_LANE_FADD: case AIR_LANE_FSUB:
      return tm->vec_lane;
    case AIR_LANE_PAIR_ADD64: return tm->vec_lane + 8; /* 3 loads + swap + 2 adds + store */
    case AIR_LANE_PAIR_MUL32: return tm->vec_lane + tm->vec_mul + 10; /* extra XOR/shuffle/product */
    case AIR_LANE_MUL:
      /* SSE2 fallback has two PMULUDQ, shuffles, a GPR round trip,
       * two extra input loads and no unaligned memory-form multiply. */
      return r->width == 4 && !tm->has_mul32 ? tm->vec_mul * 3u : tm->vec_mul;
    case AIR_LANE_FMUL:
      return tm->vec_mul;
    case AIR_LANE_FDIV:
      return tm->vec_mul * 3;
    case AIR_LANE_SHL: case AIR_LANE_SHR: case AIR_LANE_SAR:
      return tm->vec_shift;
    case AIR_LANE_ADDW32_LO: case AIR_LANE_ADDW32_HI:
      return tm->vec_lane * 2;
    case AIR_LANE_MADDW_LO: case AIR_LANE_MADDW_HI:
      return tm->vec_mul * 2;
    case AIR_LANE_MIN_S: case AIR_LANE_MAX_S:
      return r->width == 4 ? tm->vec_min_emul : tm->vec_lane;
    default:
      return tm->vec_lane;
    }
  default:
    return tm->vec_lane;
  }
}

/* Estimate IR values emitted for a candidate (vec_bytes, UF) to enforce
 * per-loop and per-function code-size budgets BEFORE executing the plan. */
static unsigned air_vp_estimate_values(const AirVpPlan *p, unsigned vec_bytes,
                                       unsigned uf) {
  unsigned vf = vec_bytes / p->max_width;
  unsigned v = 16 + p->naccesses * 6 + p->nrt_checks * 10; /* guard */
  /* Key clone, load's promotions, and one invariant round-trip check. */
  if (p->nrecipes == 1 &&
      (p->recipes[0].kind == AIR_VPR_MASK || p->recipes[0].kind == AIR_VPR_SEARCH))
    v += 2 + 8 + 16;
  /* init block */
  for (unsigned i = 0; i < p->nbcasts; ++i)
    v += p->bcasts[i].is_shift_count ? 6 : 3 * (vec_bytes / p->bcasts[i].width);
  for (unsigned i = 0; i < p->nreds; ++i) {
    if (p->reds[i].widen_sum || p->reds[i].madd)
      v += 4 * uf * (vec_bytes / 8) + 8;
    else
      v += 3 * (vec_bytes / p->reds[i].width) * uf;
  }
  /* vec loop body: per unroll chunk */
  unsigned per_chunk = 2 + p->naccesses * 3;
  for (unsigned r = 0; r < p->nrecipes; ++r) {
    switch (p->recipes[r].kind) {
    case AIR_VPR_MASK: per_chunk += p->recipes[r].mask_count ? 28 : 14; break;
    case AIR_VPR_SEARCH: per_chunk += 18; break;
    case AIR_VPR_REDUCE: per_chunk += (p->nreds && (p->reds[0].widen_sum || p->reds[0].madd)) ? 10 : 6; break;
    default: per_chunk += 5; break;
    }
  }
  v += uf * per_chunk + 12;
  /* fold block */
  for (unsigned i = 0; i < p->nreds; ++i)
    v += 16 + 10 * uf * (vec_bytes / 16) + p->reds[i].wrap32_sum;
  if (p->iv_only) v += 5u*vf + 6u*uf + 14u;
  return v;
}

/* Evaluate all legal (vec_bytes, VF, UF) candidates and pick the most
 * profitable one that fits within the code-size budget. Returns 1 iff a
 * profitable candidate exists. */
static int air_vp_select_vf_uf(AirVpPlan *p, const AirVpTargetModel *tm,
                               const AirCvPolicy *policy,
                               unsigned rem_func_budget) {
  if (!p->max_width || !p->nrecipes) return 0;

  unsigned max_uf = p->is_search ? 1u : (policy->unroll ? policy->unroll : AIR_CV_UNROLL);
  if (p->iv_only && max_uf > 2u) max_uf=2u;
  if (p->nrecipes >= 4u && max_uf > 2u) max_uf = 2u;
  if (max_uf > 4u) max_uf = 4u;
  unsigned max_val_cap = policy->max_new_values ? policy->max_new_values : AIR_CV_MAX_NEW_VALUES;
  if (rem_func_budget && rem_func_budget < max_val_cap) max_val_cap = rem_func_budget;

  unsigned widths[3] = {16u, 32u, 64u};
  unsigned nwidths = tm->max_vec_bytes >= 64u ? 3u : (tm->max_vec_bytes >= 32u ? 2u : 1u);
  unsigned ufs[3] = {1u, 2u, 4u};

  int found = 0;
  uint64_t best_score = UINT64_MAX;
  unsigned best_vb = 16, best_uf = 1, best_min_trip = 0, best_est = 0;
  uint64_t best_sc = 0, best_vc = 0;

  unsigned ul = p->unroll_lanes ? p->unroll_lanes : 1u;
  int single_iter_vec = p->has_start && ul == 4u && p->max_width == 4u;
  for (unsigned wi = 0; wi < nwidths; ++wi) {
    unsigned vb = widths[wi];
    if (p->iv_only && vb>32u) continue; /* SSE2/AVX2 qword lane contract */
    if (single_iter_vec && vb != 16u) continue;
    unsigned elem_vf = vb / p->max_width;
    if (elem_vf < 2u || (elem_vf % ul) != 0) continue;
    unsigned vf = elem_vf / ul;
    /* Check all recipes are legal at this vector width. */
    int legal = 1;
    unsigned chunk_cost = 0;
    for (unsigned r = 0; r < p->nrecipes; ++r) {
      if (!air_vp_recipe_supported(tm, &p->recipes[r], vb)) { legal = 0; break; }
      chunk_cost += air_vp_recipe_cost(tm, &p->recipes[r], vb);
    }
    if (!legal) continue;
    /* Register-only operations and one vector induction step, not the
     * memory-to-memory recipe cost. Account for two-operand copies on SSE2. */
    if (p->iv_only) chunk_cost=(p->nrecipes+1u)*(vb==16u?2u:1u);

    /* For mixed-width loops, require each access spans a whole byte count >= 1
     * and stays consistent with VF. */
    for (unsigned ui = 0; ui < 3; ++ui) {
      unsigned uf = ufs[ui];
      if (uf > max_uf) continue;
      /* Consume whole 16-byte groups with the eight-lane widening load.
       * Bound the total number of loop-carried SIMD registers. */
      if (p->columns && (vf != 8 || uf < 2)) continue;
      if (p->nreds * uf > 4u) continue;
      /* XMM8..13 are the six call-free cross-block SIMD homes. The
       * packed induction, its stride and each broadcast also live there. */
      if (p->iv_only && p->nbcasts + uf + 2u > 6u) continue;
      if (single_iter_vec && uf != 1u) continue;
      unsigned step = vf * uf;
      unsigned est_vals = air_vp_estimate_values(p, vb, uf);
      if (est_vals > max_val_cap) continue;

      /* Model one-time setup cost (guard + init + fold). */
      unsigned guard_c = tm->guard_base + tm->guard_pair * p->nrt_checks;
      unsigned init_c = 0;
      for (unsigned b = 0; b < p->nbcasts; ++b)
        init_c += p->bcasts[b].is_shift_count ? 4u : 2u * (vb / p->bcasts[b].width);
      unsigned fold_c = 0;
      for (unsigned r = 0; r < p->nreds; ++r)
        fold_c += 10u + 8u * uf * (vb / 16u);
      unsigned setup_c = guard_c + init_c + fold_c;
      if (p->iv_only) setup_c += 8u + 4u*vf;

      /* Compute steady-state cost per step elements. */
      unsigned vec_iter_c = uf * chunk_cost + tm->vec_loop_ovh;
      unsigned sc_iter_c = p->scalar_iter_cost ? p->scalar_iter_cost : 8u;
      unsigned sc_step_c = step * sc_iter_c;

      /* Steady state must strictly beat scalar (at least ~18% faster). */
      if (vec_iter_c * 100u > sc_step_c * 82u) continue;

      /* Compute minimum profitable runtime trip count (multiple of step). */
      unsigned saved_per_iter = sc_step_c - vec_iter_c;
      unsigned break_iters = (setup_c + saved_per_iter - 1u) / saved_per_iter;
      if (break_iters < 1u) break_iters = 1u;
      /* Keep at least 2 chunks for unknown trip counts (amortizes guard);
       * allow 1-2 vector iterations for constant trip counts if total wins. */
      unsigned min_chunks = p->has_const_trip ? 1u : AIR_CV_MIN_CHUNKS;
      unsigned min_trip = (break_iters > min_chunks ? break_iters : min_chunks) * step;
      if (!p->has_const_trip && min_trip < step * AIR_CV_MIN_CHUNKS)
        min_trip = step * AIR_CV_MIN_CHUNKS;
      if (p->columns && min_trip < 64) min_trip = 64;
      if (single_iter_vec) min_trip = 2u;

      uint64_t N = p->has_const_trip ? p->const_trip : 256u;
      if (p->has_const_trip && (N < step || (N < 2u * vf && p->nrecipes < 3u))) continue;
      uint64_t n_vec = N / step;
      uint64_t n_tail = p->has_const_trip ? (N % step) : ((step - 1u) / 2u);
      uint64_t sc_total = N * (uint64_t)sc_iter_c;
      uint64_t vc_total = (uint64_t)setup_c + n_vec * (uint64_t)vec_iter_c +
                          n_tail * (uint64_t)sc_iter_c;

      /* Require meaningful net win (at least 18% reduction for constant trip,
       * or 15% for unknown trip at N=256). */
      if (p->has_const_trip) {
        if (vc_total * 100u > sc_total * 82u) continue;
        min_trip = step;
      } else {
        if (vc_total * 100u > sc_total * 85u) continue;
      }

      /* Ranking score: prefer lowest modeled runtime + gentle code-size penalty
       * so multi-statement bodies don't blindly unroll 4x for <2% gain. */
      uint64_t size_pen = (p->nrecipes > 2) ? (uint64_t)est_vals * 2u : (uint64_t)est_vals / 4u;
      uint64_t score = vc_total + size_pen;
      if (!found || score < best_score) {
        found = 1;
        best_score = score;
        best_vb = vb;
        best_uf = uf;
        best_min_trip = min_trip;
        best_est = est_vals;
        best_sc = sc_total;
        best_vc = vc_total;
      }
    }
  }

  if (!found) return 0;

  p->vector_bytes = best_vb;
  p->wide = best_vb == 32u;
  p->vf = (best_vb / p->max_width) / ul;
  p->uf = best_uf;
  p->step = p->vf * p->uf;
  p->min_trip = best_min_trip;
  p->est_new_values = best_est;
  p->scalar_cost = best_sc;
  p->vec_cost = best_vc;
  p->is_x64 = tm->is_x64;
  p->is_a64 = tm->target == AIR_TARGET_AARCH64;
  p->is_wasm = tm->target == AIR_TARGET_WASM32 || tm->target == AIR_TARGET_WASM64;
  p->hreduce = tm->has_hreduce;
  p->sse41 = tm->has_sse41;
  p->max_new_values = max_val_cap;

  /* Lay out private frame scratch (all 16/32-byte aligned offsets from scratch). */
  unsigned off = 0;
  for (unsigned i = 0; i < p->nbcasts && !p->direct_fill; ++i) {
    p->bcasts[i].scratch_off = (int64_t)off;
    off += p->vector_bytes;
  }
  for (unsigned i = 0; i < p->ntemps; ++i) {
    p->temp_off[i] = (int64_t)off;
    off += p->vector_bytes;
  }
  int need_mask_tmp = 0;
  for (unsigned r = 0; r < p->nrecipes; ++r)
    if (p->recipes[r].kind == AIR_VPR_MASK || p->recipes[r].kind == AIR_VPR_SEARCH)
      need_mask_tmp = 1;
  if (need_mask_tmp) {
    p->mask_tmp_off = (int64_t)off;
    off += p->vector_bytes * p->uf;
    p->needs_scratch = 1;
  }
  for (unsigned i = 0; i < p->nreds; ++i) {
    AirVpRed *rd = &p->reds[i];
    rd->scratch_off = (int64_t)off;
    if (rd->madd) {
      rd->bytes_total = 32u * p->uf;
    } else if (rd->widen_sum) {
      /* zero vector + 2 halves * uf accumulators */
      rd->bytes_total = p->vector_bytes + 2u * p->vector_bytes * p->uf;
    } else {
      rd->bytes_total = p->vector_bytes * p->uf;
    }
    off += rd->bytes_total;
    p->needs_scratch = 1;
  }
  if (p->nreds && p->hreduce) {
    p->fold_off = (int64_t)off;
    off += 32u; /* 16B working vector + 16B identity pad for unaligned halving */
  }
  p->scratch_bytes = off;
  return 1;
}

/* ---------------------------------------------------------------------------
 * Phase 4: Plan Execution (Guard, Init, Vector Body, Fold, CFG Wiring)
 * ------------------------------------------------------------------------- */
static unsigned air_vp_scaled(AirFunction *w, unsigned i, unsigned width) {
  if (width == 1) return i;
  unsigned k = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                          .imm = (unsigned)__builtin_ctz(width)});
  return air_vec_emit(w, (AirValue){.op = AIR_SHL, .type = AIR_U64, .a = i, .b = k});
}

static unsigned air_vp_emit_ext(AirFunction *w, unsigned n, unsigned stride,
                                unsigned ext_cache[5]) {
  unsigned slot = (unsigned)__builtin_ctz(stride);
  if (ext_cache[slot] != UINT_MAX) return ext_cache[slot];
  unsigned wv = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = stride});
  ext_cache[slot] = air_vec_emit(w, (AirValue){.op = AIR_MUL, .type = AIR_U64,
                                               .a = n, .b = wv});
  return ext_cache[slot];
}

static unsigned air_vp_widen_u64(AirFunction *w, unsigned id, AirType ty) {
  if (id == UINT_MAX || air_int_width(ty) != 32) return id;
  return air_vec_emit(w, (AirValue){
      .op = air_int_signed(ty) ? AIR_SEXT : AIR_ZEXT,
      .type = air_int_signed(ty) ? AIR_I64 : AIR_U64,
      .a = id, .aux = 4});
}

static unsigned air_vp_vget_u64(AirFunction *w, unsigned slot) {
  AirType st = w->vars[slot].type;
  unsigned v = air_vec_emit(w, (AirValue){.op = AIR_VGET, .type = st, .imm = slot});
  return air_vp_widen_u64(w, v, st);
}

static void air_vp_vset_u64(AirFunction *w, unsigned slot, unsigned val) {
  AirType st = w->vars[slot].type;
  if (air_int_width(st) == 32 && air_int_width(w->v[val].type) == 64)
    val = air_vec_emit(w, (AirValue){.op = AIR_COPY, .type = st, .a = val});
  air_vec_emit(w, (AirValue){.op = AIR_VSET, .type = st, .a = val, .imm = slot});
}

static void air_vp_emit_guard(AirFunction *w, const AirFunction *f,
                              const AirVpPlan *p, unsigned *fail_out) {
  int forced = 0;
  unsigned n;
  if (p->is_countdown || p->columns || p->reverse_index) {
    n = air_vp_vget_u64(w, p->index);
    if (p->iv_narrow_sign == 2 && air_int_width(w->vars[p->index].type) == 64)
      n = air_vec_emit(w, (AirValue){.op = AIR_ZEXT, .type = AIR_U64, .a = n, .aux = 4});
  } else {
    n = p->limit_is_const
        ? air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = p->const_trip})
        : air_vp_widen_u64(w, air_vp_clone(w, f, p->limit_id, p, 0), f->v[p->limit_id].type);
  }
  if (n == UINT_MAX) { n = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}); forced = 1; }
  if (p->iv_only) {
    unsigned min=air_vec_emit(w,(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=p->min_trip});
    *fail_out=air_vec_emit(w,(AirValue){.op=AIR_ICMP,.type=AIR_BOOL,.aux=AIR_CC_ULT,.a=n,.b=min});
    return; /* No scaled addresses or overflow bounds for a countdown. */
  }
  unsigned fail = UINT_MAX;
#define VP_OR_FAIL(cond) do { \
    unsigned _c = (cond); \
    if (fail == UINT_MAX) fail = _c; \
    else fail = air_vec_emit(w, (AirValue){.op = AIR_OR, .type = AIR_BOOL, \
                                           .a = fail, .b = _c}); \
  } while (0)

  if (p->is_countdown || p->columns) {
    unsigned stride = p->columns ? 1u : p->max_width;
    uint64_t max_count = UINT64_MAX / stride;
    if (p->iv_narrow_sign == 1 && max_count > (uint64_t)INT32_MAX)
      max_count = (uint64_t)INT32_MAX;
    if (p->iv_narrow_sign == 2 && max_count > (uint64_t)UINT32_MAX)
      max_count = (uint64_t)UINT32_MAX;
    VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
        .a = n, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = p->min_trip}),
        .aux = AIR_CC_ULT}));
    VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
        .a = n, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = max_count}),
        .aux = AIR_CC_UGT}));
    unsigned ptr = air_vec_emit(w, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = p->ptr_slot});
    unsigned ext = air_vec_emit(w, (AirValue){.op = AIR_MUL, .type = AIR_U64, .a = n,
        .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = stride})});
    if (p->ptr_backward) {
      VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
          .a = ptr, .b = ext, .aux = AIR_CC_ULT}));
    } else {
      unsigned hi = air_vec_emit(w, (AirValue){.op = AIR_SUB, .type = AIR_U64,
          .a = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = UINT64_MAX}),
          .b = ext});
      VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
          .a = ptr, .b = hi, .aux = AIR_CC_UGT}));
    }
    *fail_out = fail;
    return;
  }

  unsigned start_v = UINT_MAX;
  if (p->has_start) {
    start_v = air_vp_vget_u64(w, p->index);
    if (p->signed_header) {
      VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
          .a = start_v, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}),
          .aux = AIR_CC_SLT}));
      VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
          .a = n, .b = start_v, .aux = AIR_CC_SLT}));
    } else {
      VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
          .a = n, .b = start_v, .aux = AIR_CC_ULT}));
    }
  } else if (p->signed_header) {
    VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
        .a = n, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}),
        .aux = AIR_CC_SLT}));
  }

  if (p->limit_inclusive && !p->limit_is_const) {
    uint64_t hi_lim = p->signed_header ? (uint64_t)INT64_MAX : UINT64_MAX;
    VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
        .a = n, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = hi_lim}),
        .aux = AIR_CC_UGE}));
    n = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = n,
        .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 1})});
  }

  unsigned ul = p->unroll_lanes ? p->unroll_lanes : 1u;
  uint64_t max_count = UINT64_MAX / (p->max_width * ul);
  if (p->signed_header && max_count > (uint64_t)INT64_MAX / ul)
    max_count = (uint64_t)INT64_MAX / ul;
  if (p->iv_narrow_sign == 1 && max_count > (uint64_t)INT32_MAX / ul)
    max_count = (uint64_t)INT32_MAX / ul;
  if (p->iv_narrow_sign == 2 && max_count > (uint64_t)UINT32_MAX / ul)
    max_count = (uint64_t)UINT32_MAX / ul;

  unsigned trip = n;
  if (p->has_start) {
    /* Also cap `n` (exclusive end) so `k * ul` never overflows 32-bit IV. */
    VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
        .a = n, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = max_count}),
        .aux = AIR_CC_UGT}));
    trip = air_vec_emit(w, (AirValue){.op = AIR_SUB, .type = AIR_U64, .a = n, .b = start_v});
  }

  /* When const_trip is known and fits [min_trip, max_count], omit dead scalar
   * bounds checks in the guard. */
  int exact_const = p->has_const_trip && p->const_trip >= p->min_trip &&
                    p->const_trip <= max_count;
  if (!exact_const) {
    unsigned minv = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                               .imm = p->min_trip});
    VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
        .a = trip, .b = minv, .aux = AIR_CC_ULT}));
    unsigned maxn = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                               .imm = max_count});
    VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
        .a = trip, .b = maxn, .aux = AIR_CC_UGT}));
  }

  unsigned ext_cache[5] = {UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX};
  unsigned maxv = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                             .imm = UINT64_MAX});
  int need_align16 = 0;
  if (p->is_x64)
    for (unsigned r = 0; r < p->nrecipes; ++r)
      if ((p->recipes[r].kind!=AIR_VPR_BIN||!(f->target_features&AIR_FEATURE_SSE4_1)) &&
          (p->recipes[r].lane == AIR_LANE_MIN_S || p->recipes[r].lane == AIR_LANE_MAX_S) &&
          p->recipes[r].width == 4)
        need_align16 = 1;

  /* Compute effective (start_addr, byte_extent) for every access. */
  unsigned acc_base[AIR_VP_MAX_ACCESSES];
  unsigned acc_ext[AIR_VP_MAX_ACCESSES];
  for (unsigned j = 0; j < p->naccesses; ++j) {
    const AirVpAccess *acc = &p->accesses[j];
    unsigned stride = acc->width * ul;
    unsigned base, ext;
    if (acc->is_inv_vec) {
      base = air_vp_clone(w, f, acc->base_id, p, 0);
      ext = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 16});
    } else if (acc->is_scalar_splat) {
      unsigned iv0 = p->has_start ? start_v : air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64});
      base = air_vp_clone_iv(w, f, acc->base_id, p, iv0, 0);
      ext = air_vp_emit_ext(w, trip, acc->width, ext_cache);
    } else {
      base = air_vp_clone(w, f, acc->base_id, p, 0);
      if (base != UINT_MAX && p->has_start) {
        unsigned soff = air_vp_scaled(w, start_v, stride);
        base = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = base, .b = soff});
      }
      ext = air_vp_emit_ext(w, trip, stride, ext_cache);
    }
    if (base == UINT_MAX) { base = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}); forced = 1; }
    acc_base[j] = base;
    acc_ext[j] = ext;
  }

  /* Address-wrap, NULL (for 1-sided conditional stores), and alignment checks. */
  unsigned checked_base[AIR_VP_MAX_ACCESSES];
  unsigned checked_w[AIR_VP_MAX_ACCESSES];
  unsigned nchecked = 0;
  for (unsigned j = 0; j < p->naccesses; ++j) {
    const AirVpAccess *acc = &p->accesses[j];
    unsigned stride = acc->is_inv_vec ? 16u : acc->is_scalar_splat ? acc->width : acc->width * ul;
    int dup = 0;
    for (unsigned k = 0; k < nchecked; ++k)
      if (!acc->is_inv_vec && !acc->is_scalar_splat && checked_w[k] == stride &&
          air_vp_same_root(f, checked_base[k], acc->base_id)) {
        dup = 1; break;
      }
    if (dup && !acc->cond_only) continue;
    unsigned base = acc_base[j];
    if (!dup) {
      checked_base[nchecked] = acc->base_id;
      checked_w[nchecked] = stride;
      nchecked++;
      if (!acc->frame_clean || need_align16) {
        if (!acc->frame_clean) {
          unsigned hi = air_vec_emit(w, (AirValue){.op = AIR_SUB, .type = AIR_U64,
                                                   .a = maxv, .b = acc_ext[j]});
          VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
              .a = base, .b = hi, .aux = AIR_CC_UGT}));
        }
        if (need_align16) {
          unsigned low = air_vec_emit(w, (AirValue){.op = AIR_AND, .type = AIR_U64,
              .a = base, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 15})});
          VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
              .a = low, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}),
              .aux = AIR_CC_NE}));
        }
      }
    }
    if (acc->cond_only) {
      /* Guard against NULL destination on a 1-sided conditional store. */
      VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
          .a = base, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}),
          .aux = AIR_CC_EQ}));
    }
  }
  if (need_align16 && p->needs_scratch) {
    unsigned sbase = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                                                .imm = (uint64_t)p->scratch});
    unsigned low = air_vec_emit(w, (AirValue){.op = AIR_AND, .type = AIR_U64,
        .a = sbase, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 15})});
    VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
        .a = low, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}),
        .aux = AIR_CC_NE}));
  }

  /* Runtime overlap checks for pairs NOT proved disjoint by air_aa_access_disjoint().
   * Exact single-compare asymmetric interval overlap:
   *   [wv, wv+ext_w) overlaps [ov, ov+ext_o) iff (uint64_t)(wv - ov + ext_w - 1) < ext_w + ext_o - 1
   * (valid since trip >= vf*uf >= 1 guarantees ext_w >= 1, ext_o >= 1, and wrap
   * checks above bound ext_w + ext_o well below UINT64_MAX). */
  unsigned one_u64 = p->nrt_checks
      ? air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 1})
      : 0;
  for (unsigned k = 0; k < p->nrt_checks; ++k) {
    unsigned wi = p->rt_checks[k].write_acc;
    unsigned oi = p->rt_checks[k].other_acc;
    unsigned wv = acc_base[wi], ov = acc_base[oi];
    unsigned ext_w = acc_ext[wi], ext_o = acc_ext[oi];
    unsigned diff = air_vec_emit(w, (AirValue){.op = AIR_SUB, .type = AIR_U64, .a = wv, .b = ov});
    unsigned sh = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = diff, .b = ext_w});
    unsigned lhs = air_vec_emit(w, (AirValue){.op = AIR_SUB, .type = AIR_U64, .a = sh, .b = one_u64});
    unsigned span = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = ext_w, .b = ext_o});
    unsigned rhs = air_vec_emit(w, (AirValue){.op = AIR_SUB, .type = AIR_U64, .a = span, .b = one_u64});
    VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
        .a = lhs, .b = rhs, .aux = AIR_CC_ULT}));
  }
#undef VP_OR_FAIL
  if (forced) fail = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 1});
  else if (fail == UINT_MAX) fail = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0});
  *fail_out = fail;
}

static uint64_t air_vp_identity(int lane, unsigned width) {
  uint64_t mask = width == 8 ? ~UINT64_C(0)
                             : (UINT64_C(1) << (width * 8)) - 1;
  switch (lane) {
  case AIR_LANE_MIN_S: return mask >> 1;
  case AIR_LANE_MAX_S: return mask ^ (mask >> 1);
  case AIR_LANE_MIN_U: return mask;
  default: return 0;
  }
}

/* Lane equality can replace the scalar equality iff converting the scalar
 * key to a loaded lane and replaying the compared element's promotions gives
 * the original key back. Check once after the trip/alias guard (the invariant
 * key may live in a frame slot), never once per vector iteration. A conversion
 * that discards element bits is not injective: decline that plan entirely. */
static int air_vp_eq_key_mismatch(AirFunction *w, const AirFunction *f,
                                  const AirVpPlan *p, const AirVpRecipe *r,
                                  unsigned *mismatch) {
  unsigned path[8], n = 0, id = r->eq_expr;
  while (id != r->eq_load) {
    if (n == 8 || id >= f->nv) return 0;
    const AirValue *v = &f->v[id];
    if (air_int_width(v->type) < 32 ||
        (v->op != AIR_COPY && v->op != AIR_SEXT && v->op != AIR_ZEXT) ||
        (v->op != AIR_COPY && (unsigned)v->aux < r->width)) return 0;
    path[n++] = id;
    id = v->a;
  }
  unsigned key = air_vp_clone(w, f, r->eq_key, p, 0);
  if (key == UINT_MAX) return 0;
  AirType key_ty = w->v[key].type;
  AirType ld_ty = f->v[id].type;
  unsigned ext_in = key;
  if (air_int_width(ld_ty) != air_int_width(key_ty))
    ext_in = air_vec_emit(w, (AirValue){.op = AIR_COPY, .type = ld_ty, .a = key});
  unsigned x = air_vec_emit(w, (AirValue){
      .op = f->v[id].aux & 16 ? AIR_SEXT : AIR_ZEXT, .type = ld_ty,
      .a = ext_in, .aux = (int)r->width});
  while (n) {
    AirValue v = f->v[path[--n]];
    v.a = x;
    x = air_vec_emit(w, v);
  }
  if (air_int_width(w->v[x].type) != air_int_width(key_ty))
    x = air_vec_emit(w, (AirValue){.op = AIR_COPY, .type = key_ty, .a = x});
  *mismatch = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
      .a = x, .b = key, .aux = AIR_CC_NE});
  return 1;
}

static int air_vp_lane_rr_ok(int lane, unsigned width) {
  if (lane == AIR_LANE_FADD || lane == AIR_LANE_FSUB ||
      lane == AIR_LANE_FMUL || lane == AIR_LANE_FDIV ||
      lane == AIR_LANE_FMIN || lane == AIR_LANE_FMAX)
    return width == 4 || width == 8;
  if (lane == AIR_LANE_ADD || lane == AIR_LANE_SUB ||
      lane == AIR_LANE_AND || lane == AIR_LANE_OR ||
      lane == AIR_LANE_XOR || lane == AIR_LANE_ANDN)
    return width == 1 || width == 2 || width == 4 || width == 8;
  if (lane == AIR_LANE_MUL)
    return width == 2 || width == 4;
  return 0;
}

/* A selected plan already owns the guard, overlap proof, trip policy
 * and scalar tail. Only change the representation of complete private
 * vectors. Reject a mixed recipe graph instead of letting a memory
 * consumer read a temporary that was never stored. */
static int air_vp_resident_ok(const AirVpPlan *p) {
  if (p->iv_only) return p->is_x64 && p->vector_bytes<=32 && p->nreds==1;
  if (!p->is_x64 || !p->needs_scratch || p->is_search || p->is_countdown ||
      (!p->nbcasts && !p->nreds) || p->uf > 4)
    return 0;
  for (unsigned i = 0; i < p->nbcasts; ++i) {
    const AirVpBcast *bc = p->bcasts + i;
    if (bc->is_shift_count || bc->clamp_max || bc->xor_signbit ||
        (bc->width < 4 && bc->val_id != UINT_MAX))
      return 0;
  }
  for (unsigned i = 0; i < p->nrecipes; ++i) {
    const AirVpRecipe *r = p->recipes + i;
    if (r->kind == AIR_VPR_REDUCE) {
      const AirVpRed *rd = p->reds + r->dst.idx;
      if (rd->madd || rd->widen_sum || r->lhs.kind != AIR_VPO_MEM ||
          (rd->lane == AIR_LANE_ADD ? !(rd->width == 8 ||
                                       (rd->width == 4 && (rd->wrap32_sum || p->columns)))
                                    : rd->lane != AIR_LANE_XOR))
        return 0;
    } else if (r->kind == AIR_VPR_FILL) {
      if (r->lhs.kind != AIR_VPO_BCAST || r->dst.kind != AIR_VPO_MEM) return 0;
    } else if (r->kind == AIR_VPR_I2F) {
      if (r->lhs.kind != AIR_VPO_MEM) return 0;
    } else if (r->kind != AIR_VPR_BIN ||
               (r->lane >= 0 && !air_vp_lane_rr_ok(r->lane, r->width) &&
                !(p->vector_bytes == 64 && r->lane == AIR_LANE_MUL && r->width == 4)))
      return 0;
  }
  return 1;
}

static unsigned air_vp_slot(AirFunction *w, AirOp op, unsigned slot, unsigned value) {
  AirVar *var = w->vars + slot;
  ++var->uses;
  return air_vec_emit(w, (AirValue){.op = op, .type = AIR_SVEC, .vec_bytes = var->vec_bytes,
                                    .imm = slot, .a = value});
}

#include "block_vectorize_iv.h"

static int air_vp_emit_init(AirFunction *w, const AirFunction *f,
                            const AirVpPlan *p, unsigned *mismatch, int resident) {
  /* MASK and SEARCH are single-recipe plans. */
  if (p->nrecipes == 1 &&
      (p->recipes[0].kind == AIR_VPR_MASK || p->recipes[0].kind == AIR_VPR_SEARCH) &&
      !air_vp_eq_key_mismatch(w, f, p, &p->recipes[0], mismatch)) return 0;
  /* Initialize broadcasts (including shift counts and unsigned sign-bit biases). */
  for (unsigned i = 0; i < p->nbcasts; ++i) {
    const AirVpBcast *bc = &p->bcasts[i];
    int64_t base_off = p->scratch + bc->scratch_off;
    /* This memory-based splat writes at most 32 bytes. On x64/AArch64 use the
     * register-SSA AIR_V128_SPLAT_RR path below instead of legacy *_LANE_MEM. */
    if (!resident && !p->is_x64 && !p->is_a64 && p->vector_bytes != 64u &&
        p->hreduce && !bc->is_shift_count &&
        !bc->clamp_max && bc->val_id != UINT_MAX &&
        !bc->xor_signbit && f->v[bc->val_id].op == AIR_LOAD &&
        ((unsigned)f->v[bc->val_id].aux & 15u) == bc->width) {
      unsigned src_addr = air_vp_clone(w, f, f->v[bc->val_id].a, p, 0);
      if (src_addr == UINT_MAX) return 0;
      unsigned dst_addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)base_off});
      air_vec_emit(w, (AirValue){.op = p->wide ? AIR_V256_LANE_MEM : AIR_V128_LANE_MEM,
          .type = AIR_U64, .a = dst_addr, .b = src_addr, .c = src_addr,
          .aux = AIR_LANE_SPLAT, .imm = bc->width});
      continue;
    }
    unsigned val = 0;
    if (bc->val_id == UINT_MAX) {
      if (bc->is_shift_count) {
        uint64_t v = bc->imm_val;
        if (bc->xor_signbit) v ^= UINT64_C(1) << (bc->width * 8 - 1);
        val = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = v});
      }
    } else {
      val = air_vp_clone(w, f, bc->val_id, p, 0);
      if (val == UINT_MAX) return 0;
      if (bc->clamp_max) {
        uint64_t max_l = (UINT64_C(1) << (bc->width * 8)) - 1;
        unsigned mv = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = max_l});
        unsigned gt = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                                 .a = val, .b = mv, .aux = AIR_CC_UGT});
        val = air_vec_emit(w, (AirValue){.op = AIR_SELECT, .type = AIR_U64,
                                         .a = gt, .b = mv, .c = val});
      }
      if (bc->xor_signbit) {
        unsigned sb = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
            .imm = UINT64_C(1) << (bc->width * 8 - 1)});
        val = air_vec_emit(w, (AirValue){.op = AIR_XOR, .type = AIR_U64, .a = val, .b = sb});
      }
    }
    if (resident) {
      unsigned width = bc->width;
      if (bc->val_id == UINT_MAX) {
        uint64_t bits = bc->imm_val & (UINT64_MAX >> (64 - 8 * width));
        uint64_t rep = 0;
        for (unsigned k = 0; k < 8; k += width) rep |= bits << (k * 8);
        val = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = rep});
        width = 8;
      }
      unsigned sv = air_vec_emit(w, (AirValue){.op = AIR_V128_SPLAT_RR, .type = AIR_SVEC,
          .vec_bytes = p->vector_bytes, .a = val, .imm = width});
      air_vp_slot(w, AIR_VSET, f->nvars + i, sv);
    } else if (bc->is_shift_count) {
      unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                                                 .imm = (uint64_t)base_off});
      air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
          .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}), .aux = 8});
      air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
                                 .b = val, .aux = (int)bc->width});
    } else if (bc->val_id == UINT_MAX) {
      /* Constant broadcast: pack into 8-byte word and splat via one vector store
       * on x64 to avoid partial-store-to-load forwarding stalls. */
      uint64_t lane_v = bc->imm_val;
      if (bc->xor_signbit) lane_v ^= UINT64_C(1) << (bc->width * 8 - 1);
      uint64_t mask = bc->width == 8 ? ~UINT64_C(0) : (UINT64_C(1) << (bc->width * 8)) - 1;
      lane_v &= mask;
      uint64_t rep = 0;
      for (unsigned k = 0; k < 8; k += bc->width) rep |= lane_v << (k * 8);
      unsigned rv = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = rep});
      if ((p->is_x64 && !f->x64_no_sse) || p->is_a64) {
        unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
            .imm = (uint64_t)base_off});
        unsigned sv = air_vec_emit(w, (AirValue){.op = AIR_V128_SPLAT_RR, .type = AIR_SVEC,
            .vec_bytes = (uint8_t)p->vector_bytes, .a = rv, .imm = 8});
        air_vec_emit(w, (AirValue){.op = AIR_V128_STORE, .type = AIR_SVEC,
            .vec_bytes = (uint8_t)p->vector_bytes, .a = addr, .b = sv});
      } else if (p->hreduce) {
        unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
            .imm = (uint64_t)base_off});
        air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
                                   .b = rv, .aux = 8});
        air_vec_emit(w, (AirValue){.op = p->wide ? AIR_V256_LANE_MEM : AIR_V128_LANE_MEM,
            .type = AIR_U64, .a = addr, .b = addr, .c = addr,
            .aux = AIR_LANE_SPLAT, .imm = 8});
      } else {
        for (unsigned off = 0; off < p->vector_bytes; off += 8) {
          unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
              .imm = (uint64_t)(base_off + (int64_t)off)});
          air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
                                     .b = rv, .aux = 8});
        }
      }
    } else if (((p->is_x64 && !f->x64_no_sse) || p->is_a64) &&
               (bc->width == 8 || bc->width == 4 ||
                (p->vector_bytes <= 32u && (bc->width == 2 || bc->width == 1))) &&
               ((bc->width == 8 && (w->v[val].type == AIR_F64 || air_int_width(w->v[val].type) == 64)) ||
                (bc->width == 4 && (w->v[val].type == AIR_F32 || air_int_width(w->v[val].type) >= 32)) ||
                (bc->width <= 2 && air_int_width(w->v[val].type) != 0))) {
      unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)base_off});
      unsigned sv = air_vec_emit(w, (AirValue){.op = AIR_V128_SPLAT_RR, .type = AIR_SVEC,
          .vec_bytes = (uint8_t)p->vector_bytes, .a = val, .imm = bc->width});
      air_vec_emit(w, (AirValue){.op = AIR_V128_STORE, .type = AIR_SVEC,
          .vec_bytes = (uint8_t)p->vector_bytes, .a = addr, .b = sv});
    } else if (p->vector_bytes != 64u && p->hreduce && !bc->xor_signbit && f->v[bc->val_id].op == AIR_LOAD &&
               ((unsigned)f->v[bc->val_id].aux & 15u) == bc->width) {
      /* Direct memory-to-vector splat from the invariant frame/scalar address! */
      unsigned src_addr = air_vp_clone(w, f, f->v[bc->val_id].a, p, 0);
      if (src_addr == UINT_MAX) return 0;
      unsigned dst_addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)base_off});
      air_vec_emit(w, (AirValue){.op = p->wide ? AIR_V256_LANE_MEM : AIR_V128_LANE_MEM,
          .type = AIR_U64, .a = dst_addr, .b = src_addr, .c = src_addr,
          .aux = AIR_LANE_SPLAT, .imm = bc->width});
    } else if (p->vector_bytes != 64u && p->hreduce) {
      /* Single scalar store + full-width vector splat: zero partial STLF stall. */
      unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)base_off});
      int st_aux = (int)bc->width | (bc->is_float ? 32 : 0);
      air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
                                 .b = val, .aux = st_aux});
      air_vec_emit(w, (AirValue){.op = p->wide ? AIR_V256_LANE_MEM : AIR_V128_LANE_MEM,
          .type = AIR_U64, .a = addr, .b = addr, .c = addr,
          .aux = AIR_LANE_SPLAT, .imm = bc->width});
    } else {
      unsigned nlanes = p->vector_bytes / bc->width;
      int st_aux = (int)bc->width | (bc->is_float ? 32 : 0);
      for (unsigned j = 0; j < nlanes; ++j) {
        unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
            .imm = (uint64_t)(base_off + (int64_t)j * bc->width)});
        air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
                                   .b = val, .aux = st_aux});
      }
    }
  }

  if (p->iv_only) air_vp_iv_init(w,p);
  /* Initialize reduction accumulators. */
  for (unsigned i = 0; i < p->nreds; ++i) {
    const AirVpRed *rd = &p->reds[i];
    int64_t base_off = p->scratch + rd->scratch_off;
    uint64_t idv = (rd->widen_sum || rd->madd) ? 0u : air_vp_identity(rd->lane, rd->width);
    uint64_t rep = 0;
    unsigned rw = (rd->widen_sum || rd->madd) ? 8u : rd->width;
    for (unsigned k = 0; k < 8; k += rw) rep |= idv << (k * 8);
    unsigned rv = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = rep});
    if (resident) {
      unsigned sv = air_vec_emit(w, (AirValue){.op = AIR_V128_SPLAT_RR, .type = AIR_SVEC,
          .vec_bytes = p->vector_bytes, .a = rv, .imm = 8});
      for (unsigned u = 0; u < p->uf; ++u)
        air_vp_slot(w, AIR_VSET, f->nvars + p->nbcasts + i * p->uf + u, sv);
      continue;
    }
    for (unsigned off = 0; off < rd->bytes_total; off += 8) {
      unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)(base_off + (int64_t)off)});
      air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
                                 .b = rv, .aux = 8});
    }
  }
  return 1;
}

static unsigned air_vp_opnd_addr_ex(AirFunction *w, const AirFunction *f,
                                    const AirVpPlan *p, AirVpOpnd op,
                                    unsigned u, unsigned idx_off[5],
                                    const unsigned *acc_ptr) {
  switch (op.kind) {
  case AIR_VPO_MEM: {
    const AirVpAccess *acc = &p->accesses[op.idx];
    if (acc->is_inv_vec)
      return air_vp_clone(w, f, acc->base_id, p, 0);
    unsigned ul = p->unroll_lanes ? p->unroll_lanes : 1u;
    unsigned stride = acc->width * ul;
    unsigned slot = (unsigned)__builtin_ctz(stride);
    unsigned ptr = (acc_ptr && acc_ptr[op.idx] != UINT_MAX) ? acc_ptr[op.idx] : UINT_MAX;
    if (ptr == UINT_MAX) {
      unsigned base = air_vp_clone(w, f, acc->base_id, p, 0);
      if (base == UINT_MAX) return UINT_MAX;
      ptr = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64,
                                       .a = base, .b = idx_off[slot]});
    }
    if (u) {
      /* Emit (base + idx) + u*vf*stride so x64/ARM64 [reg+disp] and Wasm64
       * v128.load/store offset=16/32/48 fold the unroll displacement cleanly
       * without repeating base+idx adds, directly feeding V8 wasm-revec. */
      unsigned delta = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
          .imm = (uint64_t)u * p->vf * stride});
      ptr = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = ptr, .b = delta});
    }
    return ptr;
  }
  case AIR_VPO_BCAST:
    return air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
        .imm = (uint64_t)(p->scratch + p->bcasts[op.idx].scratch_off)});
  case AIR_VPO_TEMP:
    return air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
        .imm = (uint64_t)(p->scratch + p->temp_off[op.idx])});
  case AIR_VPO_ACC:
    return air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
        .imm = (uint64_t)(p->scratch + p->reds[op.idx].scratch_off +
                          (int64_t)u * p->vector_bytes)});
  default:
    return UINT_MAX;
  }
}

static unsigned air_vp_opnd_addr(AirFunction *w, const AirFunction *f,
                                 const AirVpPlan *p, AirVpOpnd op,
                                 unsigned u, unsigned idx_off[5]) {
  return air_vp_opnd_addr_ex(w, f, p, op, u, idx_off, NULL);
}

static int air_cv_lane_of_bit(AirVecBitOp bit) {
  return bit == AIR_VEC_AND ? AIR_LANE_AND :
         bit == AIR_VEC_OR ? AIR_LANE_OR : AIR_LANE_XOR;
}

static unsigned air_vp_emit_chunk(AirFunction *w, const AirFunction *f,
                                  const AirVpPlan *p, int resident) {
  if (p->iv_only) return resident ? air_vp_iv_chunk(w,f,p) : UINT_MAX;
  unsigned i = air_vp_vget_u64(w, p->index);
  /* A complete descending chunk owns [remaining-step, remaining).
   * Addition modulo the lane width permits visiting those elements in
   * ascending address order. Leave the low tail for the scalar header. */
  unsigned ptr = UINT_MAX, next_ptr = UINT_MAX;
  if (p->reverse_index || p->columns) {
    unsigned step = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = p->step});
    i = air_vec_emit(w, (AirValue){.op = AIR_SUB, .type = AIR_U64, .a = i, .b = step});
    if (p->columns) {
      ptr = air_vec_emit(w, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = p->ptr_slot});
      next_ptr = air_vec_emit(w, (AirValue){.op = p->ptr_backward ? AIR_SUB : AIR_ADD,
                                            .type = AIR_U64, .a = ptr, .b = step});
    }
  }
  /* Precompute scaled index i * (width * unroll_lanes) for every access stride. */
  unsigned ul = p->unroll_lanes ? p->unroll_lanes : 1u;
  unsigned idx_off[5] = {UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX};
  unsigned acc_ptr[AIR_VP_MAX_ACCESSES];
  for (unsigned a = 0; a < p->naccesses; ++a) {
    if (p->columns) {
      acc_ptr[a] = p->ptr_backward ? next_ptr : ptr;
      continue;
    }
    acc_ptr[a] = UINT_MAX;
    if (p->accesses[a].is_inv_vec || p->accesses[a].is_scalar_splat) continue;
    unsigned stride = p->accesses[a].width * ul;
    unsigned slot = (unsigned)__builtin_ctz(stride);
    if (idx_off[slot] == UINT_MAX)
      idx_off[slot] = air_vp_scaled(w, i, stride);
    unsigned base = air_vp_clone(w, f, p->accesses[a].base_id, p, 0);
    if (base == UINT_MAX) return UINT_MAX;
    acc_ptr[a] = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64,
                                            .a = base, .b = idx_off[slot]});
  }

  /* On x86-64 (16B XMM / 32B YMM / 64B ZMM) and AArch64 (16B NEON Q),
   * emit register-SSA AIR_SVEC ops (AIR_V128_LOAD -> LANE_RR -> STORE),
   * keeping legacy *_MEM fallback intact for Wasm / s390x / RV64 / E2K. */
  int is_zmm = p->vector_bytes == 64u;
  int is_a64 = p->is_a64 && !p->wide && p->vector_bytes == 16u;
  uint8_t rr_vb = (uint8_t)p->vector_bytes;
  int use_rr = resident || is_zmm || is_a64 || (p->is_x64 && !f->x64_no_sse);
  uint8_t temp_need_mem[AIR_VP_MAX_TEMPS] = {0};
  if (use_rr) {
    for (unsigned ri = 0; ri < p->nrecipes; ++ri) {
      const AirVpRecipe *r = &p->recipes[ri];
      int ln = r->lane < 0 ? air_cv_lane_of_bit(r->bit) : r->lane;
      int rr_bin = (r->kind == AIR_VPR_BIN) &&
                   (air_vp_lane_rr_ok(ln, r->width) &&
                    (!is_zmm || (r->width >= 4 && (ln != AIR_LANE_MUL || r->width == 4))));
      int rr_i2f = (r->kind == AIR_VPR_I2F) &&
                   (!is_zmm || (r->src_width == 4 && r->is_signed));
      int rr_splat = (r->kind == AIR_VPR_SPLAT_LOAD) && !is_zmm &&
                     (r->width == 4 || r->width == 8) && r->dst.kind == AIR_VPO_TEMP;
      if (!rr_bin && !rr_i2f && !rr_splat) {
        if (r->dst.kind == AIR_VPO_TEMP && r->dst.idx < AIR_VP_MAX_TEMPS) temp_need_mem[r->dst.idx] = 1;
        if (r->lhs.kind == AIR_VPO_TEMP && r->lhs.idx < AIR_VP_MAX_TEMPS) temp_need_mem[r->lhs.idx] = 1;
        if (r->rhs.kind == AIR_VPO_TEMP && r->rhs.idx < AIR_VP_MAX_TEMPS) temp_need_mem[r->rhs.idx] = 1;
      }
    }
  }

  unsigned direct_splat=UINT_MAX;
  if(p->direct_fill){
    if(!use_rr||resident||p->nbcasts!=1||p->nrecipes!=1)return UINT_MAX;
    unsigned byte;
    if(!air_small_fill_byte(p->bcasts[0].imm_val,p->bcasts[0].width,&byte))return UINT_MAX;
    unsigned word=air_vec_emit(w,(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=air_small_fill_word(byte)});
    direct_splat=air_vec_emit(w,(AirValue){.op=AIR_V128_SPLAT_RR,.type=AIR_SVEC,
       .vec_bytes=rr_vb,.a=word,.imm=8});
  }
  for (unsigned u = 0; u < p->uf; ++u) {
    unsigned temp_reg[AIR_VP_MAX_TEMPS];
    for (unsigned t = 0; t < AIR_VP_MAX_TEMPS; ++t) temp_reg[t] = UINT_MAX;
    for (unsigned ri = 0; ri < p->nrecipes; ++ri) {
      const AirVpRecipe *r = &p->recipes[ri];
      switch (r->kind) {
      case AIR_VPR_FMA: {
        if(!use_rr||resident||is_zmm||!p->is_x64)return UINT_MAX;
        /* In-place accumulation already has an exact native packed-memory
         * opcode. Avoid unnecessary temporary accumulator copies; the same
         * alias/width guards above prove lane-for-lane identity. */
        if(r->addend.kind==AIR_VPO_MEM) {
          const AirVpAccess *d=p->accesses+r->dst.idx,*c=p->accesses+r->addend.idx;
          if(d->base_id==c->base_id&&d->width==c->width&&d->is_inv_vec==c->is_inv_vec&&
             d->is_scalar_splat==c->is_scalar_splat) {
            unsigned dst=air_vp_opnd_addr_ex(w,f,p,r->dst,u,idx_off,acc_ptr);
            unsigned a=air_vp_opnd_addr_ex(w,f,p,r->lhs,u,idx_off,acc_ptr);
            unsigned b=air_vp_opnd_addr_ex(w,f,p,r->rhs,u,idx_off,acc_ptr);
            if(dst==UINT_MAX||a==UINT_MAX||b==UINT_MAX)return UINT_MAX;
            air_vec_emit(w,(AirValue){.op=AIR_V128_FMA_ACCUM_MEM,.type=AIR_U64,
              .a=dst,.b=a,.c=b,.aux=(int)r->width,.imm=p->wide?32u:0u});
            break;
          }
        }
        AirVpOpnd operands[3]={r->lhs,r->rhs,r->addend};
        unsigned vv[3];
        for(unsigned j=0;j<3;j++) {
          unsigned addr=air_vp_opnd_addr_ex(w,f,p,operands[j],u,idx_off,acc_ptr);
          if(addr==UINT_MAX)return UINT_MAX;
          vv[j]=air_vec_emit(w,(AirValue){.op=AIR_V128_LOAD,.type=AIR_SVEC,
            .vec_bytes=rr_vb,.a=addr});
        }
        unsigned res=air_vec_emit(w,(AirValue){.op=AIR_V256_FMADD_RR,.type=AIR_SVEC,
          .vec_bytes=rr_vb,.a=vv[0],.b=vv[1],.c=vv[2],.aux=AIR_LANE_FMA_EXACT,.imm=r->width});
        unsigned dst=air_vp_opnd_addr_ex(w,f,p,r->dst,u,idx_off,acc_ptr);
        if(dst==UINT_MAX)return UINT_MAX;
        air_vec_emit(w,(AirValue){.op=AIR_V128_STORE,.type=AIR_SVEC,.vec_bytes=rr_vb,.a=dst,.b=res});
        break;
      }
      case AIR_VPR_SPLAT_LOAD: {
        const AirVpAccess *acc = &p->accesses[r->lhs.idx];
        unsigned iv_u = i;
        if (u) {
          iv_u = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = i,
              .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                              .imm = (uint64_t)u * p->vf})});
        }
        unsigned src = air_vp_clone_iv(w, f, acc->base_id, p, iv_u, 0);
        if (src == UINT_MAX) return UINT_MAX;
        if (use_rr && !is_zmm && (r->width == 4 || r->width == 8) &&
            r->dst.kind == AIR_VPO_TEMP && r->dst.idx < AIR_VP_MAX_TEMPS &&
            !temp_need_mem[r->dst.idx]) {
          unsigned sv_ld = air_vec_emit(w, (AirValue){.op = AIR_LOAD,
              .type = r->width == 4 ? AIR_F32 : AIR_F64,
              .a = src, .aux = 32 | (int)r->width});
          temp_reg[r->dst.idx] = air_vec_emit(w, (AirValue){.op = AIR_V128_SPLAT_RR,
              .type = AIR_SVEC, .vec_bytes = rr_vb, .a = sv_ld, .imm = r->width});
          break;
        }
        unsigned dst = air_vp_opnd_addr_ex(w, f, p, r->dst, u, idx_off, acc_ptr);
        if (dst == UINT_MAX) return UINT_MAX;
        air_vec_emit(w, (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64,
            .a = dst, .b = src, .c = src, .aux = AIR_LANE_SPLAT, .imm = r->width});
        break;
      }
      case AIR_VPR_FILL:
      case AIR_VPR_COPY: {
        unsigned dst = air_vp_opnd_addr_ex(w, f, p, r->dst, u, idx_off, acc_ptr);
        if(direct_splat!=UINT_MAX){
          if(dst==UINT_MAX||r->kind!=AIR_VPR_FILL)return UINT_MAX;
          air_vec_emit(w,(AirValue){.op=AIR_V128_STORE,.type=AIR_SVEC,
            .vec_bytes=rr_vb,.a=dst,.b=direct_splat});
          break;
        }
        if (resident) {
          if (dst == UINT_MAX) return UINT_MAX;
          unsigned sv = air_vp_slot(w, AIR_VGET, f->nvars + r->lhs.idx, 0);
          air_vec_emit(w, (AirValue){.op = AIR_V128_STORE, .type = AIR_SVEC,
              .vec_bytes = rr_vb, .a = dst, .b = sv});
          break;
        }
        unsigned src = air_vp_opnd_addr_ex(w, f, p, r->lhs, u, idx_off, acc_ptr);
        if (dst == UINT_MAX || src == UINT_MAX) return UINT_MAX;
        if (use_rr) {
          unsigned lv = air_vec_emit(w, (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC,
              .vec_bytes = rr_vb, .a = src});
          air_vec_emit(w, (AirValue){.op = AIR_V128_STORE, .type = AIR_SVEC,
              .vec_bytes = rr_vb, .a = dst, .b = lv});
        } else if (p->wide)
          air_vec_emit(w, (AirValue){.op = AIR_V256_LANE_MEM, .type = AIR_U64,
              .a = dst, .b = src, .c = src, .aux = AIR_LANE_OR, .imm = r->width});
        else
          air_vec_emit(w, (AirValue){.op = AIR_V128_BIN_MEM, .type = AIR_U64,
              .a = dst, .b = src, .c = src, .aux = AIR_VEC_OR});
        break;
      }
      case AIR_VPR_BIN: {
        int lane = r->lane < 0 ? air_cv_lane_of_bit(r->bit) : r->lane;
        int lhs_in_reg = use_rr && r->lhs.kind == AIR_VPO_TEMP &&
                         r->lhs.idx < AIR_VP_MAX_TEMPS && temp_reg[r->lhs.idx] != UINT_MAX;
        int rhs_in_reg = use_rr && r->rhs.kind == AIR_VPO_TEMP &&
                         r->rhs.idx < AIR_VP_MAX_TEMPS && temp_reg[r->rhs.idx] != UINT_MAX;
        /* Fuse FMUL(temp, lhs, rhs) + FADD(dst_mem, dst_mem, temp) into a single
         * strict-IEEE (imm |= 1) AIR_V128_FMA_ACCUM_MEM when operands are in memory. */
        int fma_ok = !use_rr && !resident && !is_zmm && (p->is_x64 || (!p->is_wasm && !p->wide && p->vector_bytes == 16 &&
                                   !(f->target_features & AIR_FEATURE_SIMD128)));
        if (fma_ok && !lhs_in_reg && !rhs_in_reg && r->lane == AIR_LANE_FMUL &&
            (r->width == 4 || r->width == 8) &&
            r->dst.kind == AIR_VPO_TEMP && ri + 1 < p->nrecipes) {
          const AirVpRecipe *r2 = &p->recipes[ri + 1];
          if (r2->kind == AIR_VPR_BIN && r2->lane == AIR_LANE_FADD &&
              r2->width == r->width && r2->dst.kind == AIR_VPO_MEM) {
            const AirVpAccess *da = &p->accesses[r2->dst.idx];
            int l_tmp = r2->lhs.kind == AIR_VPO_TEMP && r2->lhs.idx == r->dst.idx &&
                        r2->rhs.kind == AIR_VPO_MEM &&
                        p->accesses[r2->rhs.idx].base_id == da->base_id &&
                        p->accesses[r2->rhs.idx].width == da->width &&
                        p->accesses[r2->rhs.idx].is_inv_vec == da->is_inv_vec;
            int r_tmp = r2->rhs.kind == AIR_VPO_TEMP && r2->rhs.idx == r->dst.idx &&
                        r2->lhs.kind == AIR_VPO_MEM &&
                        p->accesses[r2->lhs.idx].base_id == da->base_id &&
                        p->accesses[r2->lhs.idx].width == da->width &&
                        p->accesses[r2->lhs.idx].is_inv_vec == da->is_inv_vec;
            if (l_tmp || r_tmp) {
              int temp_reused = 0;
              for (unsigned k = ri + 2; k < p->nrecipes; ++k) {
                const AirVpRecipe *rk = &p->recipes[k];
                if ((rk->lhs.kind == AIR_VPO_TEMP && rk->lhs.idx == r->dst.idx) ||
                    (rk->rhs.kind == AIR_VPO_TEMP && rk->rhs.idx == r->dst.idx)) {
                  temp_reused = 1;
                  break;
                }
              }
              if (!temp_reused) {
                unsigned fdst = air_vp_opnd_addr_ex(w, f, p, r2->dst, u, idx_off, acc_ptr);
                unsigned flhs = air_vp_opnd_addr_ex(w, f, p, r->lhs, u, idx_off, acc_ptr);
                unsigned frhs = air_vp_opnd_addr_ex(w, f, p, r->rhs, u, idx_off, acc_ptr);
                if (fdst == UINT_MAX || flhs == UINT_MAX || frhs == UINT_MAX) return UINT_MAX;
                air_vec_emit(w, (AirValue){.op = AIR_V128_FMA_ACCUM_MEM, .type = AIR_U64,
                    .a = fdst, .b = flhs, .c = frhs, .aux = (int)r->width,
                    .imm = (p->wide ? 32u : 0u) | 1u});
                ++ri;
                break;
              }
            }
          }
        }
        /* Register-SSA x86-64 (16B/32B/64B) & AArch64 (16B): eliminate stack temp round-trips! */
        if (use_rr && air_vp_lane_rr_ok(lane, r->width) &&
            (!is_zmm || (r->width >= 4 && (lane != AIR_LANE_MUL || r->width == 4)))) {
          unsigned lv = lhs_in_reg ? temp_reg[r->lhs.idx] : UINT_MAX;
          unsigned rv = rhs_in_reg ? temp_reg[r->rhs.idx] : UINT_MAX;
          if (resident) {
            if (r->lhs.kind == AIR_VPO_BCAST)
              lv = air_vp_slot(w, AIR_VGET, f->nvars + r->lhs.idx, 0);
            if (r->rhs.kind == AIR_VPO_BCAST)
              rv = air_vp_slot(w, AIR_VGET, f->nvars + r->rhs.idx, 0);
            if ((lv == UINT_MAX && r->lhs.kind != AIR_VPO_MEM) ||
                (rv == UINT_MAX && r->rhs.kind != AIR_VPO_MEM)) return UINT_MAX;
          }
          if (lv == UINT_MAX) {
            unsigned la = air_vp_opnd_addr_ex(w, f, p, r->lhs, u, idx_off, acc_ptr);
            if (la == UINT_MAX) return UINT_MAX;
            lv = air_vec_emit(w, (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC, .vec_bytes = rr_vb, .a = la});
          }
          if (rv == UINT_MAX) {
            unsigned ra = air_vp_opnd_addr_ex(w, f, p, r->rhs, u, idx_off, acc_ptr);
            if (ra == UINT_MAX) return UINT_MAX;
            rv = air_vec_emit(w, (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC, .vec_bytes = rr_vb, .a = ra});
          }
          unsigned res = air_vec_emit(w, (AirValue){.op = AIR_V128_LANE_RR, .type = AIR_SVEC, .vec_bytes = rr_vb,
              .a = lv, .b = rv, .aux = lane, .imm = r->width});
          if (r->dst.kind == AIR_VPO_TEMP && r->dst.idx < AIR_VP_MAX_TEMPS) {
            temp_reg[r->dst.idx] = res;
            if (temp_need_mem[r->dst.idx]) {
              unsigned da = air_vp_opnd_addr_ex(w, f, p, r->dst, u, idx_off, acc_ptr);
              if (da == UINT_MAX) return UINT_MAX;
              air_vec_emit(w, (AirValue){.op = AIR_V128_STORE, .type = AIR_SVEC, .vec_bytes = rr_vb, .a = da, .b = res});
            }
          } else {
            unsigned da = air_vp_opnd_addr_ex(w, f, p, r->dst, u, idx_off, acc_ptr);
            if (da == UINT_MAX) return UINT_MAX;
            air_vec_emit(w, (AirValue){.op = AIR_V128_STORE, .type = AIR_SVEC, .vec_bytes = rr_vb, .a = da, .b = res});
          }
          break;
        }
        unsigned dst = air_vp_opnd_addr_ex(w, f, p, r->dst, u, idx_off, acc_ptr);
        unsigned lhs = air_vp_opnd_addr_ex(w, f, p, r->lhs, u, idx_off, acc_ptr);
        unsigned rhs = air_vp_opnd_addr_ex(w, f, p, r->rhs, u, idx_off, acc_ptr);
        if (dst == UINT_MAX || lhs == UINT_MAX || rhs == UINT_MAX) return UINT_MAX;
        if (p->wide)
          air_vec_emit(w, (AirValue){.op = AIR_V256_LANE_MEM, .type = AIR_U64,
              .a = dst, .b = lhs, .c = rhs, .aux = lane, .imm = r->width});
        else if (r->lane < 0)
          air_vec_emit(w, (AirValue){.op = AIR_V128_BIN_MEM, .type = AIR_U64,
              .a = dst, .b = lhs, .c = rhs, .aux = r->bit});
        else
          air_vec_emit(w, (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64,
              .a = dst, .b = lhs, .c = rhs,
              .aux = r->lane | ((r->lane==AIR_LANE_PAIR_ADD64||r->lane==AIR_LANE_PAIR_MUL32)?AIR_LANE_ACCUMULATE:0),
              .imm = r->width});
        break;
      }
      case AIR_VPR_I2F: {
        unsigned src = air_vp_opnd_addr_ex(w, f, p, r->lhs, u, idx_off, acc_ptr);
        if (src == UINT_MAX) return UINT_MAX;
        int waux = (r->src_width == 4u) ? 0
                 : (r->is_signed ? (r->src_width == 1u ? 1 : 2)
                                 : (r->src_width == 1u ? 4 : 5));
        unsigned lv = air_vec_emit(w, (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC,
            .vec_bytes = rr_vb, .a = src, .aux = waux});
        unsigned fv = air_vec_emit(w, (AirValue){.op = AIR_V128_LANE_RR, .type = AIR_SVEC,
            .vec_bytes = rr_vb, .a = lv, .b = lv, .aux = AIR_LANE_I32_TO_F32, .imm = 4u});
        if (r->dst.kind == AIR_VPO_TEMP && r->dst.idx < AIR_VP_MAX_TEMPS) {
          temp_reg[r->dst.idx] = fv;
          if (temp_need_mem[r->dst.idx]) {
            unsigned da = air_vp_opnd_addr_ex(w, f, p, r->dst, u, idx_off, acc_ptr);
            if (da == UINT_MAX) return UINT_MAX;
            air_vec_emit(w, (AirValue){.op = AIR_V128_STORE, .type = AIR_SVEC,
                .vec_bytes = rr_vb, .a = da, .b = fv});
          }
        } else {
          unsigned da = air_vp_opnd_addr_ex(w, f, p, r->dst, u, idx_off, acc_ptr);
          if (da == UINT_MAX) return UINT_MAX;
          air_vec_emit(w, (AirValue){.op = AIR_V128_STORE, .type = AIR_SVEC,
              .vec_bytes = rr_vb, .a = da, .b = fv});
        }
        break;
      }
      case AIR_VPR_WIDEN:
      case AIR_VPR_NARROW: {
        unsigned dst = air_vp_opnd_addr_ex(w, f, p, r->dst, u, idx_off, acc_ptr);
        unsigned src = air_vp_opnd_addr_ex(w, f, p, r->lhs, u, idx_off, acc_ptr);
        if (dst == UINT_MAX || src == UINT_MAX) return UINT_MAX;
        uint64_t enc = (uint64_t)r->src_width | ((uint64_t)r->width << 4);
        air_vec_emit(w, (AirValue){.op = p->wide ? AIR_V256_LANE_MEM : AIR_V128_LANE_MEM,
            .type = AIR_U64, .a = dst, .b = src, .c = src,
            .aux = r->lane, .imm = enc});
        break;
      }
      case AIR_VPR_CMP: {
        unsigned dst = air_vp_opnd_addr_ex(w, f, p, r->dst, u, idx_off, acc_ptr);
        unsigned lhs = air_vp_opnd_addr_ex(w, f, p, r->lhs, u, idx_off, acc_ptr);
        unsigned rhs = air_vp_opnd_addr_ex(w, f, p, r->rhs, u, idx_off, acc_ptr);
        if (dst == UINT_MAX || lhs == UINT_MAX || rhs == UINT_MAX) return UINT_MAX;
        air_vec_emit(w, (AirValue){.op = p->wide ? AIR_V256_LANE_MEM : AIR_V128_LANE_MEM,
            .type = AIR_U64, .a = dst, .b = lhs, .c = rhs,
            .aux = (int)(air_lane_compare_kind(r->cmp_aux) | (p->is_x64 ? AIR_LANE_MEM_LE : 0)),
            .imm = air_lane_compare_width(r->cmp_aux)});
        break;
      }
      case AIR_VPR_MASK: {
        unsigned src = air_vp_opnd_addr_ex(w, f, p, r->lhs, u, idx_off, acc_ptr);
        unsigned bcast = air_vp_opnd_addr_ex(w, f, p, r->rhs, u, idx_off, acc_ptr);
        if (src == UINT_MAX || bcast == UINT_MAX) return UINT_MAX;
        unsigned full = p->wide ? 0xffffffffu : 0xffffu;
        unsigned maskaddr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
            .type = AIR_U64, .imm = (uint64_t)(p->scratch + p->mask_tmp_off +
                                               (int64_t)u * p->vector_bytes)});
        if (!p->is_x64) {
          /* AArch64 NEON: cmeq + ushr #7 + addv + umov directly yields the
           * count of matching bytes (0..16), avoiding SWAR popcount. */
          air_vec_emit(w, (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64,
              .a = maskaddr, .b = src, .c = bcast,
              .aux = AIR_LANE_CMPEQ, .imm = r->width});
          unsigned cnt = air_vec_emit(w, (AirValue){
              .op = AIR_X64_V128_MOVEMASK, .type = AIR_U64,
              .a = maskaddr, .aux = 1});
          if (r->mask_ne)
            cnt = air_vec_emit(w, (AirValue){.op = AIR_SUB, .type = AIR_U64,
                .a = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 16}),
                .b = cnt});
          if (r->mask_count) {
            if (r->width > 1)
              cnt = air_vec_emit(w, (AirValue){.op = AIR_SHR, .type = AIR_U64, .a = cnt,
                  .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                                  .imm = (uint64_t)__builtin_ctz(r->width)})});
            unsigned acc = air_vp_vget_u64(w, r->acc_slot);
            unsigned merged = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64,
                                                         .a = acc, .b = cnt});
            if (r->mask_wrap32 && air_int_width(w->vars[r->acc_slot].type) == 64)
              merged = air_vec_emit(w, (AirValue){.op = AIR_ZEXT, .type = AIR_U64,
                                                  .a = merged, .aux = 4});
            air_vp_vset_u64(w, r->acc_slot, merged);
            break;
          }
          unsigned cond = r->mask_any
              ? air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                  .a = cnt, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}),
                  .aux = AIR_CC_NE})
              : air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                  .a = cnt, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                                            .imm = 16}),
                  .aux = AIR_CC_EQ});
          unsigned acc = air_vp_vget_u64(w, r->acc_slot);
          unsigned merged = air_vec_emit(w, (AirValue){
              .op = r->mask_any ? AIR_OR : AIR_AND, .type = AIR_U64, .a = acc, .b = cond});
          air_vp_vset_u64(w, r->acc_slot, merged);
          break;
        }
        unsigned aux = (unsigned)__builtin_ctz(r->width);
        air_vec_emit(w, (AirValue){.op = p->wide ? AIR_V256_LANE_MEM : AIR_V128_LANE_MEM,
            .type = AIR_U64, .a = maskaddr, .b = src, .c = bcast,
            .aux = (int)(air_lane_compare_kind(aux)|AIR_LANE_MEM_LE), .imm = air_lane_compare_width(aux)});
        unsigned mm = air_vec_emit(w, (AirValue){
            .op = p->wide ? AIR_X64_V256_MOVEMASK : AIR_X64_V128_MOVEMASK,
            .type = AIR_U64, .a = maskaddr});
        if (r->mask_ne)
          mm = air_vec_emit(w, (AirValue){.op = AIR_XOR, .type = AIR_U64, .a = mm,
              .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = full})});
        if (r->mask_count) {
          /* Branchless 32-bit SWAR popcount on the 16/32-bit byte match mask
           * from pmovmskb/vpmovmskb (no POPCNT ISA requirement):
           *   x = mm - ((mm >> 1) & 0x55555555)
           *   x = (x & 0x33333333) + ((x >> 2) & 0x33333333)
           *   cnt = (((x + (x >> 4)) & 0x0f0f0f0f) * 0x01010101 >> 24) & 0x3f */
          unsigned s1 = air_vec_emit(w, (AirValue){.op = AIR_SHR, .type = AIR_U64, .a = mm,
              .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 1})});
          unsigned m1 = air_vec_emit(w, (AirValue){.op = AIR_AND, .type = AIR_U64, .a = s1,
              .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0x55555555u})});
          unsigned x1 = air_vec_emit(w, (AirValue){.op = AIR_SUB, .type = AIR_U64, .a = mm, .b = m1});
          unsigned c33 = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0x33333333u});
          unsigned x2a = air_vec_emit(w, (AirValue){.op = AIR_AND, .type = AIR_U64, .a = x1, .b = c33});
          unsigned s2 = air_vec_emit(w, (AirValue){.op = AIR_SHR, .type = AIR_U64, .a = x1,
              .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 2})});
          unsigned x2b = air_vec_emit(w, (AirValue){.op = AIR_AND, .type = AIR_U64, .a = s2, .b = c33});
          unsigned x2 = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = x2a, .b = x2b});
          unsigned s4 = air_vec_emit(w, (AirValue){.op = AIR_SHR, .type = AIR_U64, .a = x2,
              .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 4})});
          unsigned x4 = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = x2, .b = s4});
          unsigned x4m = air_vec_emit(w, (AirValue){.op = AIR_AND, .type = AIR_U64, .a = x4,
              .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0x0f0f0f0fu})});
          unsigned prod = air_vec_emit(w, (AirValue){.op = AIR_MUL, .type = AIR_U64, .a = x4m,
              .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0x01010101u})});
          unsigned sh24 = air_vec_emit(w, (AirValue){.op = AIR_SHR, .type = AIR_U64, .a = prod,
              .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 24})});
          unsigned cnt = air_vec_emit(w, (AirValue){.op = AIR_AND, .type = AIR_U64, .a = sh24,
              .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0x3fu})});
          unsigned acc = air_vp_vget_u64(w, r->acc_slot);
          unsigned merged = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64,
                                                       .a = acc, .b = cnt});
          if (r->mask_wrap32 && air_int_width(w->vars[r->acc_slot].type) == 64)
            merged = air_vec_emit(w, (AirValue){.op = AIR_ZEXT, .type = AIR_U64,
                                                .a = merged, .aux = 4});
          air_vp_vset_u64(w, r->acc_slot, merged);
          break;
        }
        unsigned zero = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64});
        unsigned cond = r->mask_any
            ? air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                         .a = mm, .b = zero, .aux = AIR_CC_NE})
            : air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                .a = mm, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                                         .imm = full}), .aux = AIR_CC_EQ});
        unsigned acc = air_vp_vget_u64(w, r->acc_slot);
        unsigned merged = air_vec_emit(w, (AirValue){
            .op = r->mask_any ? AIR_OR : AIR_AND, .type = AIR_U64, .a = acc, .b = cond});
        air_vp_vset_u64(w, r->acc_slot, merged);
        break;
      }
      case AIR_VPR_REDUCE: {
        const AirVpRed *rd = &p->reds[r->dst.idx];
        if (rd->madd) {
          unsigned src_a = air_vp_opnd_addr_ex(w, f, p, r->lhs, u, idx_off, acc_ptr);
          unsigned src_b = air_vp_opnd_addr_ex(w, f, p, r->rhs, u, idx_off, acc_ptr);
          if (src_a == UINT_MAX || src_b == UINT_MAX) return UINT_MAX;
          for (unsigned half = 0; half < 2; ++half) {
            unsigned acc = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                .imm = (uint64_t)(p->scratch + rd->scratch_off +
                                  (int64_t)u * 32 + (int64_t)half * 16)});
            unsigned aux = (unsigned)(half ? AIR_LANE_MADDW_HI : AIR_LANE_MADDW_LO) |
                           AIR_LANE_ACCUMULATE;
            air_vec_emit(w, (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64,
                .a = acc, .b = src_a, .c = src_b, .aux = (int)aux, .imm = 2});
          }
        } else if (rd->widen_sum) {
          unsigned src = air_vp_opnd_addr_ex(w, f, p, r->lhs, u, idx_off, acc_ptr);
          if (src == UINT_MAX) return UINT_MAX;
          unsigned ab = p->vector_bytes;
          unsigned zero = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
              .imm = (uint64_t)(p->scratch + rd->scratch_off)});
          for (unsigned half = 0; half < 2; ++half) {
            unsigned acc = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                .imm = (uint64_t)(p->scratch + rd->scratch_off + (int64_t)ab +
                                  (int64_t)u * 2 * ab + (int64_t)half * ab)});
            unsigned aux = (unsigned)(half ? AIR_LANE_ADDW32_HI : AIR_LANE_ADDW32_LO) |
                           AIR_LANE_ACCUMULATE;
            air_vec_emit(w, (AirValue){.op = p->wide ? AIR_V256_LANE_MEM : AIR_V128_LANE_MEM,
                .type = AIR_U64, .a = acc, .b = src, .c = zero, .aux = (int)aux, .imm = 4});
          }
        } else {
          unsigned src = air_vp_opnd_addr_ex(w, f, p, r->lhs, u, idx_off, acc_ptr);
          if (resident) {
            if (src == UINT_MAX) return UINT_MAX;
            unsigned slot = f->nvars + p->nbcasts + r->dst.idx * p->uf + u;
            unsigned av = air_vp_slot(w, AIR_VGET, slot, 0);
            unsigned sv = air_vec_emit(w, (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC,
                .vec_bytes = rr_vb, .a = src,
                .aux = r->src_width ? 4 + __builtin_ctz(r->src_width) : 0});
            unsigned rv = air_vec_emit(w, (AirValue){.op = AIR_V128_LANE_RR, .type = AIR_SVEC,
                .vec_bytes = rr_vb, .a = av, .b = sv, .aux = rd->lane, .imm = rd->width});
            air_vp_slot(w, AIR_VSET, slot, rv);
            break;
          }
          unsigned acc = air_vp_opnd_addr_ex(w, f, p, r->dst, u, idx_off, acc_ptr);
          if (src == UINT_MAX || acc == UINT_MAX) return UINT_MAX;
          if (is_zmm) {
            unsigned av = air_vec_emit(w, (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC,
                .vec_bytes = 64, .a = acc});
            unsigned sv = air_vec_emit(w, (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC,
                .vec_bytes = 64, .a = src});
            unsigned rv = air_vec_emit(w, (AirValue){.op = AIR_V128_LANE_RR, .type = AIR_SVEC,
                .vec_bytes = 64, .a = av, .b = sv, .aux = rd->lane, .imm = rd->width});
            air_vec_emit(w, (AirValue){.op = AIR_V128_STORE, .type = AIR_SVEC,
                .vec_bytes = 64, .a = acc, .b = rv});
          } else if (p->wide) {
            unsigned aux = (unsigned)rd->lane | AIR_LANE_ACCUMULATE;
            air_vec_emit(w, (AirValue){.op = AIR_V256_LANE_MEM, .type = AIR_U64,
                .a = acc, .b = src, .c = src, .aux = (int)aux, .imm = rd->width});
          } else if (rd->lane == AIR_LANE_XOR) {
            air_vec_emit(w, (AirValue){.op = AIR_V128_BIN_MEM, .type = AIR_U64,
                .a = acc, .b = acc, .c = src, .aux = AIR_VEC_XOR});
          } else {
            unsigned aux = (unsigned)rd->lane | AIR_LANE_ACCUMULATE;
            air_vec_emit(w, (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64,
                .a = acc, .b = src, .c = src, .aux = (int)aux, .imm = rd->width});
          }
        }
        break;
      }
      default:
        return UINT_MAX;
      }
    }
  }
  if (p->reverse_index || p->columns) {
    if (p->columns)
      air_vec_emit(w, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = next_ptr, .imm = p->ptr_slot});
    air_vp_vset_u64(w, p->index, i);
    return i;
  }
  unsigned step = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                             .imm = p->step});
  unsigned next = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64,
                                             .a = i, .b = step});
  air_vp_vset_u64(w, p->index, next);
  return next;
}

static unsigned air_vp_emit_search_chunk(AirFunction *w, const AirFunction *f,
                                         const AirVpPlan *p, unsigned *has) {
  const AirVpRecipe *r = &p->recipes[0];
  unsigned i = air_vp_vget_u64(w, p->index);
  unsigned idx_off[5] = {UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX};
  unsigned slot = (unsigned)__builtin_ctz(r->width);
  idx_off[slot] = air_vp_scaled(w, i, r->width);
  unsigned src = air_vp_opnd_addr(w, f, p, r->lhs, 0, idx_off);
  unsigned bcast = air_vp_opnd_addr(w, f, p, r->rhs, 0, idx_off);
  if (src == UINT_MAX || bcast == UINT_MAX) return UINT_MAX;
  unsigned maskaddr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
      .imm = (uint64_t)(p->scratch + p->mask_tmp_off)});
  air_vec_emit(w, (AirValue){.op = p->wide ? AIR_V256_LANE_MEM : AIR_V128_LANE_MEM,
      .type = AIR_U64, .a = maskaddr, .b = src, .c = bcast,
      .aux = (int)(air_lane_compare_kind(slot)|AIR_LANE_MEM_LE), .imm = air_lane_compare_width(slot)});
  unsigned mm = air_vec_emit(w, (AirValue){
      .op = p->wide ? AIR_X64_V256_MOVEMASK : AIR_X64_V128_MOVEMASK,
      .type = AIR_U64, .a = maskaddr});
  unsigned bits = mm;
  if (r->search_flip)
    bits = air_vec_emit(w, (AirValue){.op = AIR_XOR, .type = AIR_U64, .a = mm,
        .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
            .imm = p->wide ? 0xffffffffu : 0xffffu})});
  *has = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = bits,
      .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}),
      .aux = AIR_CC_NE});
  unsigned tz = air_vec_emit(w, (AirValue){.op = AIR_WORD_BUILTIN, .type = AIR_U64,
                                           .a = bits, .aux = air_word_builtin_mode(AIR_WORD_OP_CTZ,8,0)});
  unsigned laneoff = tz;
  if (r->width > 1)
    laneoff = air_vec_emit(w, (AirValue){.op = AIR_SHR, .type = AIR_U64, .a = tz,
        .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                        .imm = (unsigned)__builtin_ctz(r->width)})});
  unsigned first = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64,
                                              .a = i, .b = laneoff});
  unsigned next = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = i,
      .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = p->vf})});
  unsigned chosen = air_vec_emit(w, (AirValue){.op = AIR_SELECT, .type = AIR_U64,
      .a = *has, .b = first, .c = next});
  air_vp_vset_u64(w, p->index, chosen);
  return next;
}

static void air_vp_emit_fold_one_scalar(AirFunction *w, const AirVpPlan *p,
                                        const AirVpRed *rd, unsigned chunks) {
  AirType type = rd->wrap32_sum && rd->is_signed ? AIR_I64 : AIR_U64;
  unsigned acc = air_vp_vget_u64(w, rd->acc_slot);
  int64_t base = p->scratch + rd->scratch_off;
  if (rd->madd) {
    for (unsigned off = 0; off + 8 <= rd->bytes_total; off += 8) {
      unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)(base + (int64_t)off)});
      unsigned lane = air_vec_emit(w, (AirValue){.op = AIR_LOAD, .type = AIR_U64,
                                                 .a = addr, .aux = 8});
      acc = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = acc, .b = lane});
    }
  } else if (rd->widen_sum) {
    for (unsigned off = p->vector_bytes; off < rd->bytes_total; off += 8) {
      unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)(base + (int64_t)off)});
      unsigned lane = air_vec_emit(w, (AirValue){.op = AIR_LOAD, .type = AIR_U64,
                                                 .a = addr, .aux = 8});
      acc = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = acc, .b = lane});
    }
  } else {
    unsigned nlanes = (p->vector_bytes / rd->width) * chunks;
    for (unsigned j = 0; j < nlanes; ++j) {
      unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)(base + (int64_t)j * rd->width)});
      int aux = (int)rd->width | (rd->is_signed ? 16 : 0);
      unsigned lane = air_vec_emit(w, (AirValue){.op = AIR_LOAD, .type = AIR_U64,
                                                 .a = addr, .aux = aux});
      if (rd->lane == AIR_LANE_XOR)
        acc = air_vec_emit(w, (AirValue){.op = AIR_XOR, .type = AIR_U64, .a = acc, .b = lane});
      else if (rd->lane == AIR_LANE_ADD)
        acc = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = acc, .b = lane});
      else {
        int cc = rd->lane == AIR_LANE_MIN_S ? AIR_CC_SLT :
                 rd->lane == AIR_LANE_MAX_S ? AIR_CC_SGT :
                 rd->lane == AIR_LANE_MIN_U ? AIR_CC_ULT : AIR_CC_UGT;
        unsigned cmp = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                                  .a = acc, .b = lane, .aux = cc});
        acc = air_vec_emit(w, (AirValue){.op = AIR_SELECT, .type = AIR_U64,
                                         .a = cmp, .b = acc, .c = lane});
      }
    }
  }
  if (rd->wrap32_sum && air_int_width(w->vars[rd->acc_slot].type) == 64)
    acc = air_vec_emit(w, (AirValue){.op = rd->is_signed ? AIR_SEXT : AIR_ZEXT,
                                     .type = type, .a = acc, .aux = 4});
  air_vp_vset_u64(w, rd->acc_slot, acc);
}

/* Only the exit crosses from vector to scalar. Lane j and lane j+4
 * contribute to the same seed. Never reduce across different columns. */
static void air_vp_emit_columns(AirFunction *w, const AirVpPlan *p) {
  for (unsigned j = 0; j < 4; ++j) {
    unsigned slot = p->column_slot[j];
    unsigned sum = air_vp_vget_u64(w, slot);
    for (unsigned k = j; k < 8; k += 4) {
      unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)(p->scratch + 4 * (int64_t)k)});
      unsigned val = air_vec_emit(w, (AirValue){.op = AIR_LOAD, .type = AIR_U64,
                                                 .a = addr, .aux = 4});
      sum = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = sum, .b = val});
    }
    if (air_int_width(w->vars[slot].type) == 64)
      sum = air_vec_emit(w, (AirValue){.op = AIR_ZEXT, .type = AIR_U64, .a = sum, .aux = 4});
    air_vp_vset_u64(w, slot, sum);
  }
}

static void air_vp_emit_fold(AirFunction *w, const AirVpPlan *p, int resident) {
  for (unsigned ri = 0; ri < p->nreds; ++ri) {
    const AirVpRed *rd = &p->reds[ri];
    if (resident) {
      /* Combine independent accumulators at full width. Only the final
       * reduction needs to communicate with a scalar register. */
      unsigned base = w->nvars - 2u*p->iv_only - p->nreds * p->uf + ri * p->uf;
      unsigned av = air_vp_slot(w, AIR_VGET, base, 0);
      for (unsigned u = 1; u < p->uf; ++u) {
        unsigned next = air_vp_slot(w, AIR_VGET, base + u, 0);
        av = air_vec_emit(w, (AirValue){.op = AIR_V128_LANE_RR, .type = AIR_SVEC,
            .vec_bytes = p->vector_bytes, .a = av, .b = next, .aux = rd->lane, .imm = rd->width});
      }
      /* The column plan represents four independent modulo-32 partial sums,
       * not one horizontal sum. Materialize only the final vector, then
       * combine matching residue lanes into their own scalar seeds. */
      if (p->columns) {
        unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
            .imm = (uint64_t)(p->scratch + rd->scratch_off)});
        air_vec_emit(w, (AirValue){.op = AIR_V128_STORE, .type = AIR_SVEC,
            .vec_bytes = p->vector_bytes, .a = addr, .b = av});
        air_vp_emit_columns(w, p);
        continue;
      }
      AirType type = rd->is_signed ? AIR_I64 : AIR_U64;
      AirType elem = rd->width == 8 ? AIR_U64 : rd->width == 4 ? AIR_U32 :
                     rd->width == 2 ? AIR_U16 : AIR_U8;
      unsigned part = air_vec_emit(w, (AirValue){.op = AIR_SVEC_REDUCE, .type = AIR_U64,
          .a = av, .aux = rd->lane, .imm = elem});
      unsigned seed = air_vp_vget_u64(w, rd->acc_slot);
      unsigned result = air_vec_emit(w, (AirValue){
          .op = rd->lane == AIR_LANE_XOR ? AIR_XOR : AIR_ADD, .type = AIR_U64, .a = seed, .b = part});
      if (rd->wrap32_sum && air_int_width(w->vars[rd->acc_slot].type) == 64)
        result = air_vec_emit(w, (AirValue){.op = rd->is_signed ? AIR_SEXT : AIR_ZEXT,
                                            .type = type, .a = result, .aux = 4});
      air_vp_vset_u64(w, rd->acc_slot, result);
      continue;
    }
    int aligned_mem_ops = (rd->lane == AIR_LANE_MIN_S || rd->lane == AIR_LANE_MAX_S) &&
                          rd->width == 4;
    if (!p->hreduce || rd->madd || aligned_mem_ops) {
      air_vp_emit_fold_one_scalar(w, p, rd, p->uf);
      continue;
    }
    unsigned acc = air_vp_vget_u64(w, rd->acc_slot);
    int64_t fold = p->scratch + p->fold_off;
    unsigned width = rd->widen_sum ? 8u : rd->width;
    unsigned lane = rd->widen_sum ? (unsigned)AIR_LANE_ADD : (unsigned)rd->lane;
    uint64_t identity = air_vp_identity((int)lane, width);
    uint64_t repeated = 0;
    for (unsigned k = 0; k < 8; k += width) repeated |= identity << (k * 8);
    for (unsigned j = 0; j < 2; ++j) {
      unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)(fold + 16 + j * 8)});
      air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
          .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = repeated}),
          .aux = 8});
    }
    int64_t blocks[64];
    unsigned nblocks = 0;
    int64_t base = p->scratch + rd->scratch_off;
    if (rd->widen_sum) {
      unsigned ab = p->vector_bytes;
      for (unsigned u = 0; u < p->uf; ++u)
        for (unsigned half = 0; half < 2; ++half)
          for (unsigned sub = 0; sub < ab / 16u; ++sub)
            blocks[nblocks++] = base + (int64_t)ab + (int64_t)u * 2 * ab +
                                (int64_t)half * ab + (int64_t)sub * 16;
    } else {
      for (unsigned u = 0; u < p->uf; ++u)
        for (unsigned sub = 0; sub < p->vector_bytes / 16u; ++sub)
          blocks[nblocks++] = base + (int64_t)u * p->vector_bytes + (int64_t)sub * 16;
    }
    for (unsigned j = 0; j < nblocks; ++j) {
      unsigned fold_addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)fold});
      unsigned acc_addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)blocks[j]});
      air_vec_emit(w, (AirValue){.op = AIR_V128_BIN_MEM, .type = AIR_U64,
          .a = fold_addr, .b = acc_addr, .c = acc_addr, .aux = AIR_VEC_OR});
      for (unsigned step = 8; step >= width; step /= 2) {
        unsigned other = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
            .imm = (uint64_t)(fold + (int64_t)step)});
        unsigned dst = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
            .imm = (uint64_t)fold});
        air_vec_emit(w, (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64,
            .a = dst, .b = dst, .c = other, .aux = (int)lane, .imm = width});
        if (step == width) break;
      }
      unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)fold});
      unsigned v = air_vec_emit(w, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = addr,
          .aux = (int)width | (rd->is_signed ? 16 : 0)});
      if (lane == AIR_LANE_XOR)
        acc = air_vec_emit(w, (AirValue){.op = AIR_XOR, .type = AIR_U64, .a = acc, .b = v});
      else if (lane == AIR_LANE_ADD)
        acc = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = acc, .b = v});
      else {
        int cc = lane == AIR_LANE_MIN_S ? AIR_CC_SLT :
                 lane == AIR_LANE_MAX_S ? AIR_CC_SGT :
                 lane == AIR_LANE_MIN_U ? AIR_CC_ULT : AIR_CC_UGT;
        unsigned cmp = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                                  .a = acc, .b = v, .aux = cc});
        acc = air_vec_emit(w, (AirValue){.op = AIR_SELECT, .type = AIR_U64,
                                         .a = cmp, .b = acc, .c = v});
      }
    }
    if (rd->wrap32_sum && air_int_width(w->vars[rd->acc_slot].type) == 64)
      acc = air_vec_emit(w, (AirValue){.op = AIR_ZEXT, .type = AIR_U64, .a = acc, .aux = 4});
    air_vp_vset_u64(w, rd->acc_slot, acc);
  }
}

static unsigned air_vp_emit_countdown_chunk(AirFunction *w, const AirVpPlan *p) {
  unsigned ptr = air_vec_emit(w, (AirValue){.op = AIR_VGET, .type = AIR_U64,
                                            .imm = p->ptr_slot});
  unsigned n = air_vp_vget_u64(w, p->index);
  if (p->iv_narrow_sign == 2)
    n = air_vec_emit(w, (AirValue){.op = AIR_ZEXT, .type = AIR_U64, .a = n, .aux = 4});
  unsigned step_bytes = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
      .imm = (uint64_t)p->step * p->max_width});
  unsigned p_next = air_vec_emit(w, (AirValue){
      .op = p->ptr_backward ? AIR_SUB : AIR_ADD, .type = AIR_U64,
      .a = ptr, .b = step_bytes});
  unsigned base_ptr = p->ptr_backward ? p_next : ptr;

  for (unsigned u = 0; u < p->uf; ++u) {
    unsigned addr = base_ptr;
    if (u) {
      addr = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = base_ptr,
          .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                          .imm = (uint64_t)u * p->vector_bytes})});
    }
    for (unsigned ri = 0; ri < p->nrecipes; ++ri) {
      const AirVpRecipe *r = &p->recipes[ri];
      if (r->kind != AIR_VPR_BIN) return UINT_MAX;
      unsigned rhs = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)(p->scratch + p->bcasts[r->rhs.idx].scratch_off)});
      air_vec_emit(w, (AirValue){.op = p->wide ? AIR_V256_LANE_MEM : AIR_V128_LANE_MEM,
          .type = AIR_U64, .a = addr, .b = addr, .c = rhs,
          .aux = r->lane, .imm = r->width});
    }
  }
  air_vec_emit(w, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = p_next, .imm = p->ptr_slot});
  unsigned n_next = air_vec_emit(w, (AirValue){.op = AIR_SUB, .type = AIR_U64, .a = n,
      .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = p->step})});
  air_vp_vset_u64(w, p->index, n_next);
  return n_next;
}

static int air_vp_emit_vec_blocks(AirFunction *w, const AirFunction *f,
                                  const AirVpPlan *p, unsigned guard,
                                  unsigned scalar_header, unsigned target_loop_exit, int resident) {
  unsigned init = guard + 1;
  unsigned vec = init + (p->needs_scratch ? 1 : 0);

  unsigned start = w->nv;
  unsigned fail;
  air_vp_emit_guard(w, f, p, &fail);
  w->block[w->nb++] = (AirBlock){.start=start, .end=w->nv, .result=fail, .target=scalar_header, .exit=AIR_JNZ};

  if (p->needs_scratch) {
    start = w->nv;
    unsigned mismatch = UINT_MAX;
    if (!air_vp_emit_init(w, f, p, &mismatch, resident)) return 0;
    w->block[w->nb++] = mismatch == UINT_MAX
        ? (AirBlock){.start=start, .end=w->nv, .result=0, .target=vec, .exit=AIR_JMP}
        : (AirBlock){.start=start, .end=w->nv, .result=mismatch, .target=scalar_header, .exit=AIR_JNZ};
  }

  start = w->nv;
  if (p->is_countdown) {
    unsigned n_next = air_vp_emit_countdown_chunk(w, p);
    if (n_next == UINT_MAX) return 0;
    unsigned cond = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
        .a = n_next,
        .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = p->step}),
        .aux = AIR_CC_UGE});
    w->block[w->nb++] = (AirBlock){.start=start, .end=w->nv, .result=cond, .target=vec, .exit=AIR_JNZ};
    /* If remaining count > 0, finish in scalar_header; else skip to loop_exit! */
    start = w->nv;
    unsigned rem = air_vp_vget_u64(w, p->index);
    unsigned has_rem = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
        .a = rem, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}),
        .aux = AIR_CC_NE});
    w->block[w->nb++] = (AirBlock){.start=start, .end=w->nv, .result=has_rem, .target=scalar_header, .exit=AIR_JNZ};
    start = w->nv;
    w->block[w->nb++] = (AirBlock){.start=start, .end=w->nv, .result=0, .target=target_loop_exit, .exit=AIR_JMP};
    return 1;
  }
  if (p->is_search) {
    unsigned has;
    unsigned next = air_vp_emit_search_chunk(w, f, p, &has);
    if (next == UINT_MAX) return 0;
    w->block[w->nb++] = (AirBlock){.start=start, .end=w->nv, .result=has, .target=scalar_header, .exit=AIR_JNZ};
    start = w->nv;
    unsigned j = air_vp_vget_u64(w, p->index);
    unsigned n = p->limit_is_const
        ? air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = p->const_trip})
        : air_vp_widen_u64(w, air_vp_clone(w, f, p->limit_id, p, 0), f->v[p->limit_id].type);
    if (n == UINT_MAX) n = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64});
    else if (p->limit_inclusive && !p->limit_is_const)
      n = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = n,
          .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 1})});
    unsigned mask = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
        .imm = ~((uint64_t)p->step - 1)});
    unsigned bulk = air_vec_emit(w, (AirValue){.op = AIR_AND, .type = AIR_U64, .a = n, .b = mask});
    unsigned cond = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                               .a = j, .b = bulk, .aux = AIR_CC_ULT});
    w->block[w->nb++] = (AirBlock){.start=start, .end=w->nv, .result=cond, .target=vec, .exit=AIR_JNZ};
    if (p->append_mode) {
      /* Fallthrough after cont must reach scalar_header. */
      start = w->nv;
      w->block[w->nb++] = (AirBlock){.start=start, .end=w->nv, .result=0, .target=scalar_header, .exit=AIR_JMP};
    }
  } else {
    unsigned next = air_vp_emit_chunk(w, f, p, resident);
    if (next == UINT_MAX) return 0;
    if (p->reverse_index || p->columns) {
      unsigned more = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
          .a = next, .aux = AIR_CC_UGE,
          .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = p->step})});
      w->block[w->nb++] = (AirBlock){.start=start, .end=w->nv, .result=more, .target=vec, .exit=AIR_JNZ};
      start = w->nv;
      air_vp_emit_fold(w, p, resident);
      w->block[w->nb++] = (AirBlock){.start=start, .end=w->nv, .result=0, .target=scalar_header, .exit=AIR_JMP};
    } else if (p->has_const_trip && p->const_trip == p->step) {
      /* Exact single vector execution: no backedge loop needed! */
      unsigned after = p->nreds ? (w->nb + 1) : scalar_header;
      if (!p->nreds && p->append_mode) {
        /* Jump directly to the loop exit block, skipping scalar_header. */
        const AirBlock *hb = &f->block[p->head];
        after = (hb->target == p->body) ? (p->head + 1) : hb->target;
      }
      w->block[w->nb++] = (AirBlock){.start=start, .end=w->nv, .result=0, .target=after, .exit=AIR_JMP};
      if (p->nreds) {
        start = w->nv;
        air_vp_emit_fold(w, p, resident);
        w->block[w->nb++] = (AirBlock){.start=start, .end=w->nv, .result=0, .target=scalar_header, .exit=AIR_JMP};
      } else if (p->append_mode) {
        /* Preserve expected block count (unreachable empty block). */
        w->block[w->nb++] = (AirBlock){.start=w->nv, .end=w->nv, .result=0, .target=scalar_header, .exit=AIR_JMP};
      }
    } else {
      unsigned n = p->limit_is_const
          ? air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = p->const_trip})
          : air_vp_widen_u64(w, air_vp_clone(w, f, p->limit_id, p, 0), f->v[p->limit_id].type);
      if (n == UINT_MAX) n = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64});
      else if (p->limit_inclusive && !p->limit_is_const)
        n = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = n,
            .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 1})});
      unsigned bulk = n;
      int bound_cc = AIR_CC_ULT;
      if (!p->has_start) {
        unsigned mask = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
            .imm = ~((uint64_t)p->step - 1)});
        bulk = air_vec_emit(w, (AirValue){.op = AIR_AND, .type = AIR_U64, .a = n, .b = mask});
      } else {
        /* The next chunk touches next .. next+step-1, so it only fits while
         * next+step <= n, i.e. next <= n-step. `trip >= min_trip >= step` in
         * the guard makes n >= step, and n-step >= 0 for the signed header
         * too (start and n are both non-negative there). */
        bulk = air_vec_emit(w, (AirValue){.op = AIR_SUB, .type = AIR_U64, .a = n,
            .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                           .imm = p->step})});
        bound_cc = p->signed_header ? AIR_CC_SLE : AIR_CC_ULE;
      }
      unsigned cond = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
          .a = next, .b = bulk, .aux = bound_cc});
      w->block[w->nb++] = (AirBlock){.start=start, .end=w->nv, .result=cond, .target=vec, .exit=AIR_JNZ};
      if (p->nreds) {
        start = w->nv;
        air_vp_emit_fold(w, p, resident);
        w->block[w->nb++] = (AirBlock){.start=start, .end=w->nv, .result=0, .target=scalar_header, .exit=AIR_JMP};
      } else if (p->append_mode) {
        /* In append mode, the block after `vec` is not `scalar_header`; jump explicitly. */
        start = w->nv;
        w->block[w->nb++] = (AirBlock){.start=start, .end=w->nv, .result=0, .target=scalar_header, .exit=AIR_JMP};
      }
    }
  }
  return 1;
}

static unsigned air_cv_shift(unsigned head, unsigned k, unsigned inserted) {
  return k < head ? k : k + inserted;
}

/* Only publish the selected-plan trace if the backend commits this trial.
 * Bound both the private slot reserve and the number of pending records. */
enum { AIR_VP_TRIAL_LOOPS = 16,
       AIR_VP_TRIAL_SLOTS = AIR_VP_TRIAL_LOOPS * (AIR_VP_MAX_BCASTS + 4 * AIR_VP_MAX_REDS) };
typedef struct {
  unsigned count;
  char lines[AIR_VP_TRIAL_LOOPS][256];
} AirVpTrial;

#include "block_vectorize_pair_tile.h"

static int air_vp_execute(const AirFunction *f, AirFunction *w, const AirVpPlan *p,
                          int resident, AirVpTrial *trial) {
  unsigned vec_blks = p->is_countdown
      ? (4u + (p->needs_scratch ? 1u : 0u))
      : (2u + (p->nreds ? 1u : 0u) + (p->is_search ? 1u : 0u) +
         (p->needs_scratch ? 1u : 0u) + (p->append_mode && !p->nreds ? 1u : 0u));
  unsigned inserted = vec_blks + (p->append_trampoline ? 2u : 0u);
  if (f->nb + inserted > AIR_VP_MAX_BLOCKS) return 0;

  *w = *f;
  w->block_lines = NULL;
  w->block_line_cap = 0;
  if (p->vector_bytes == 64u)
    w->target_features |= AIR_FEATURE_AVX512F | AIR_FEATURE_AVX2;
  for (unsigned r = 0; r < p->nrecipes; ++r)
    if (p->recipes[r].lane == AIR_LANE_MUL && p->recipes[r].width == 4 && p->sse41)
      w->target_features |= AIR_FEATURE_SSE4_1;
  w->nv = w->nb = 0;
  w->vcap = f->nv + (p->max_new_values ? p->max_new_values + 256u : AIR_CV_MAX_NEW_VALUES);
  if (w->vcap < f->nv + AIR_CV_MAX_NEW_VALUES) w->vcap = f->nv + AIR_CV_MAX_NEW_VALUES;
  w->bcap = f->nb + inserted;
  w->frame_size = f->frame_size + (p->needs_scratch ? (int)p->scratch_bytes : 0);
  if (resident) {
    unsigned count = p->nbcasts + p->nreds * p->uf + 2u*p->iv_only;
    if (f->varcap < f->nvars || count > f->varcap - f->nvars) return 0;
    for (unsigned j = 0; j < count; ++j)
      w->vars[w->nvars++] = (AirVar){.type = AIR_SVEC, .vec_bytes = p->vector_bytes};
  }
  w->block_counts = NULL;
  w->branch_prob = NULL;
  w->v = (AirValue *)malloc(w->vcap * sizeof *w->v);
  w->block = (AirBlock *)malloc(w->bcap * sizeof *w->block);
  if (!w->v || !w->block) goto fail;

  if (p->append_mode) {
    /* Append-mode: every original block and value keeps its exact index so
     * borrowed f->calls/call_args/switches/switch_cases remain valid! */
    unsigned guard = f->nb;
    unsigned scalar_header = p->append_trampoline ? (guard + vec_blks) : p->head;
    for (unsigned k = 0; k < f->nb; ++k) {
      const AirBlock *b = &f->block[k];
      if (p->append_trampoline && k == p->head) {
        /* Keep exact value count via NOPs so call_args indices never shift. */
        unsigned st = w->nv;
        for (unsigned i = b->start; i < b->end; ++i)
          w->v[w->nv++] = (AirValue){.op = AIR_NOP, .type = AIR_I64};
        w->block[w->nb++] = (AirBlock){.start=st, .end=w->nv, .result=0, .target=guard, .exit=AIR_JMP};
        continue;
      }
      for (unsigned i = b->start; i < b->end; ++i)
        w->v[w->nv++] = f->v[i];
      AirBlock out = *b;
      if (!p->append_trampoline && k == p->pre) {
        if (out.exit == AIR_NEXT && k + 1 == p->head) {
          out.exit = AIR_JMP;
          out.target = guard;
        } else if ((out.exit == AIR_JMP || out.exit == AIR_JNZ) &&
                   out.target == p->head) {
          out.target = guard;
        } else if (out.exit == AIR_JNZ && (out.flags & AIR_BLOCK_EXPLICIT_FALSE) &&
                   out.target_false == p->head) {
          out.target_false = guard;
        } else {
          goto fail;
        }
      }
      if (p->append_trampoline && k == p->latch &&
          (out.exit == AIR_JMP || out.exit == AIR_JNZ) &&
          out.target == p->head)
        out.target = scalar_header;
      if (p->append_trampoline && k == p->latch &&
          out.exit == AIR_JNZ && (out.flags & AIR_BLOCK_EXPLICIT_FALSE) &&
          out.target_false == p->head)
        out.target_false = scalar_header;
      w->block[w->nb++] = out;
    }
    if (!air_vp_emit_vec_blocks(w, f, p, guard, scalar_header, p->loop_exit, resident)) goto fail;
    if (p->append_trampoline) {
      const AirBlock *hb = &f->block[p->head];
      unsigned st = w->nv;
      for (unsigned i = hb->start; i < hb->end; ++i) {
        AirValue v = f->v[i];
        int arity = air_mode_arity(v.op, v.aux);
        if (arity >= 1) v.a = st + (v.a - hb->start);
        if (arity >= 2) v.b = st + (v.b - hb->start);
        if (arity >= 3) v.c = st + (v.c - hb->start);
        w->v[w->nv++] = v;
      }
      AirBlock out = *hb;
      out.start = st;
      out.end = w->nv;
      if (air_exit_has_value(out.exit)) out.result = st + (out.result - hb->start);
      w->block[w->nb++] = out;
      /* Fallthrough forwarder from cloned scalar_header to original false target. */
      w->block[w->nb++] = (AirBlock){.start=w->nv, .end=w->nv, .result=0, .target=air_jnz_false(hb, p->head), .exit=AIR_JMP};
    }
  } else {
    /* Insert-before-header mode: guard sits at block[p->head]. */
    unsigned scalar_header = p->head + inserted;
    unsigned guard = p->head;
    unsigned target_exit = p->is_countdown ? air_cv_shift(p->head, p->loop_exit, inserted) : 0;
    for (unsigned k = 0; k < f->nb; ++k) {
      if (k == p->head) {
        if (!air_vp_emit_vec_blocks(w, f, p, guard, scalar_header, target_exit, resident)) goto fail;
      }
      const AirBlock *b = &f->block[k];
      unsigned start = w->nv;
      for (unsigned i = b->start; i < b->end; ++i) {
        AirValue v = f->v[i];
        int arity = air_mode_arity(v.op, v.aux);
        if (arity >= 1) v.a = start + (v.a - b->start);
        if (arity >= 2) v.b = start + (v.b - b->start);
        if (arity >= 3) v.c = start + (v.c - b->start);
        w->v[w->nv++] = v;
      }
      AirBlock out = *b;
      out.start = start;
      out.end = w->nv;
      if (air_exit_has_value(out.exit)) out.result = start + (out.result - b->start);
      if (out.exit == AIR_JMP || out.exit == AIR_JNZ) {
        if (k == p->pre && out.target == p->head) out.target = guard;
        else out.target = air_cv_shift(p->head, out.target, inserted);
      }
      if (out.exit == AIR_JNZ && (b->flags & AIR_BLOCK_EXPLICIT_FALSE)) {
        if (k == p->pre && b->target_false == p->head)
          air_block_set_jnz_false(&out, guard);
        else
          air_block_set_jnz_false(&out, air_cv_shift(p->head, b->target_false, inserted));
      }
      w->block[w->nb++] = out;
    }
  }

  if (w->nb != w->bcap || w->nv > w->vcap || w->nv - f->nv > p->max_new_values)
    goto fail;

  /* Preserve & remap PGO block counts and branch probabilities across VPlan
   * cloning (b.txt §4): unchanged blocks inherit exact counts; synthesized
   * vector/guard/tail blocks receive conservative derived weights so register
   * allocation and i-cache layout keep hot vector paths prioritized. */
  if (f->block_counts && f->nb > 0) {
    uint32_t *nbc = (uint32_t *)calloc(w->nb, sizeof *nbc);
    uint16_t *nbp = f->branch_prob ? (uint16_t *)malloc(w->nb * sizeof *nbp) : NULL;
    if (nbc && (!f->branch_prob || nbp)) {
      if (nbp)
        for (unsigned k = 0; k < w->nb; ++k) nbp[k] = 32768u;
      uint32_t pre_w = p->pre < f->nb ? f->block_counts[p->pre] : 0u;
      uint32_t head_w = p->head < f->nb ? f->block_counts[p->head] : 0u;
      uint32_t body_w = p->body < f->nb ? f->block_counts[p->body] : 0u;
      uint32_t entry_w = pre_w && head_w ? (pre_w < head_w ? pre_w : head_w)
                                         : (pre_w ? pre_w : head_w);
      unsigned step = p->vf * p->uf * (p->unroll_lanes ? p->unroll_lanes : 1u);
      if (!step) step = 1u;
      uint32_t vec_w = body_w / step;
      if (body_w > 0 && vec_w == 0) vec_w = 1u;
      uint64_t tail_cap = (uint64_t)entry_w * (uint64_t)(step > 1u ? step / 2u : 1u);
      uint32_t tail_w = body_w < tail_cap ? body_w : (uint32_t)(tail_cap > UINT32_MAX ? UINT32_MAX : tail_cap);

      /* Copy unchanged original blocks to their new positions. */
      for (unsigned k = 0; k < f->nb; ++k) {
        unsigned dst = p->append_mode ? k : air_cv_shift(p->head, k, inserted);
        if (dst < w->nb) {
          nbc[dst] = f->block_counts[k];
          if (nbp) nbp[dst] = f->branch_prob[k];
        }
      }
      /* Cap scalar tail loop blocks so hot vector loop dominates layout/RA. */
      for (unsigned mi = 0; mi < p->nmembers; ++mi) {
        unsigned orig = p->members[mi];
        unsigned dst = p->append_mode ? orig : air_cv_shift(p->head, orig, inserted);
        if (dst < w->nb && nbc[dst] > tail_w) nbc[dst] = tail_w;
      }
      /* Assign derived weights to synthesized vector region [vbase, vbase + vec_blks). */
      unsigned vbase = p->append_mode ? f->nb : p->head;
      for (unsigned vi = 0; vi < vec_blks && vbase + vi < w->nb; ++vi) {
        unsigned bk = vbase + vi;
        const AirBlock *vb = &w->block[bk];
        int is_vec_loop = (vb->exit == AIR_JNZ && vb->target == bk);
        if (vi == 0) {
          nbc[bk] = entry_w;
        } else if (is_vec_loop) {
          nbc[bk] = vec_w;
          if (nbp && (vec_w + entry_w) > 0) {
            uint64_t q16 = ((uint64_t)vec_w * 65535u) / ((uint64_t)vec_w + entry_w);
            nbp[bk] = (uint16_t)(q16 > 65535u ? 65535u : q16);
          }
        } else {
          nbc[bk] = entry_w;
        }
      }
      if (p->append_mode && p->append_trampoline) {
        if (p->head < w->nb) nbc[p->head] = entry_w;
        if (vbase + vec_blks < w->nb) {
          nbc[vbase + vec_blks] = tail_w;
          if (nbp && p->head < f->nb) nbp[vbase + vec_blks] = f->branch_prob[p->head];
        }
        if (vbase + vec_blks + 1u < w->nb) nbc[vbase + vec_blks + 1u] = entry_w;
      }
      w->block_counts = nbc;
      w->branch_prob = nbp;
    } else {
      free(nbc);
      free(nbp);
    }
  }

  if (air_valid(w)) {
    if (air_cv_trace_on()) {
      const char *shape = p->is_countdown ? "countdown" :
                          p->is_search ? "search" :
                          p->has_if_conv ? "ifconv" :
                          p->columns ? (p->ptr_backward ? "reverse-columns" : "columns") :
                          p->iv_only ? "induction-reduce" :
                          p->reverse_index ? "reverse-reduce" :
                          p->nreds > 1 ? "multi-reduce" :
                          p->nreds ? "reduce" :
                          (p->nrecipes==1&&(p->recipes[0].lane==AIR_LANE_PAIR_ADD64||p->recipes[0].lane==AIR_LANE_PAIR_MUL32)) ? "paired-reduce" :
                          (p->max_width != p->min_width) ? "mixed" :
                          (p->nrecipes > 1) ? "multi" :
                          (p->recipes[0].kind == AIR_VPR_FILL ? "fill" :
                           p->recipes[0].kind == AIR_VPR_MASK ? "mask" : "map");
      char line[256];
      snprintf(line, sizeof line,
              "AIR_CV_VEC shape=%s vf=%u uf=%u vb=%u rec=%u rt=%u aa_elided=%u "
              "sc=%llu vc=%llu grow=%u append=%d\n",
              shape, p->vf, p->uf, p->vector_bytes, p->nrecipes, p->nrt_checks,
              p->aa_elided, (unsigned long long)p->scalar_cost,
              (unsigned long long)p->vec_cost, w->nv - f->nv, p->append_mode);
      if (trial)
        strcpy(trial->lines[trial->count++], line);
      else
        fputs(line, stderr);
    }
    return 1;
  }
fail:
  free(w->v);
  free(w->block);
  if (w->block_counts && w->block_counts != f->block_counts) free((void *)w->block_counts);
  if (w->branch_prob && w->branch_prob != f->branch_prob) free((void *)w->branch_prob);
  *w = (AirFunction){0};
  return 0;
}

static inline void air_vectorize_dispose(const AirFunction *orig, AirFunction *w) {
  if (!w) return;
  free(w->v);
  free(w->block);
  if (w->vars && (!orig || w->vars != orig->vars)) free(w->vars);
  if (w->calls && (!orig || w->calls != orig->calls)) free(w->calls);
  if (w->call_args && (!orig || w->call_args != orig->call_args)) free(w->call_args);
  if (w->block_counts && (!orig || w->block_counts != orig->block_counts))
    free((void *)w->block_counts);
  if (w->branch_prob && (!orig || w->branch_prob != orig->branch_prob))
    free((void *)w->branch_prob);
  w->v = NULL;
  w->block = NULL;
  w->vars = NULL;
  w->calls = NULL;
  w->call_args = NULL;
  w->block_counts = NULL;
  w->branch_prob = NULL;
}

#include "block_vectorize_lane4.h"

/* ---------------------------------------------------------------------------
 * Top-level multi-loop driver with code-size budget
 * ------------------------------------------------------------------------- */
static int air_cv_try_one(const AirFunction *f, AirFunction *w,
                          AirTarget target, unsigned features,
                          const AirCvPolicy *policy, unsigned rem_func_budget, AirVpTrial *trial) {
  if (!f || !w || !f->loop_vectorize) return 0;
  if (!air_target_simd_caps_from_cpu(target, features).max_vec_bytes) return 0;
  if (f->nb < 4 || f->nb > AIR_VP_MAX_BLOCKS || f->nv > AIR_CV_MAX_FUNCTION ||
      f->nasms || f->npins || f->bc_fail_fn || f->is_vararg) return 0;
  /* Guard against malformed synthetic tests with ncalls>0 && calls==NULL. */
  if ((f->ncalls && !f->calls) || (f->nswitches && !f->switches)) return 0;

  for (unsigned i = 0; i < f->nv; ++i)
    switch (f->v[i].op) {
    case AIR_WASM_TRY: case AIR_WASM_LONGJMP: case AIR_WASM_AOT_YIELD:
    case AIR_RAW_ASM: case AIR_X64_PAUSE: case AIR_BOUNDS_CHECK: case AIR_LADDR:
      return 0;
    default:
      break;
    }

  AirVpCfg cfg;
  if (!air_vp_cfg_build(f, &cfg)) return 0;

  AirVpTargetModel tm = air_vp_target_model(target, features);
  /* 64B AVX-512F ZMM register-SSA values fall back to block-local RA when
   * global/graph RA is requested, so enable 64B ZMM on functions where local
   * RA is optimal (nb <= 12 or non-global RA) and keep 32B AVX2 on larger CFGs. */
  if (tm.has_avx512f && (f->x64_no_sse ||
      ((f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_GRAPH_REGALLOC)) &&
       f->nb > 12))) {
    tm.has_avx512f = 0;
    tm.max_vec_bytes = tm.has_avx2 ? 32u : 16u;
  }
  AirAaFacts aa_facts;
  int have_aa = air_aa_facts_build(f, &aa_facts);
  int need_append = f->ncalls != 0 || f->nswitches != 0 ||
                    f->nb + 8u > AIR_CFG_MAX_BLOCKS;

  /* Plan every legal, profitable loop in the function and pick the highest
   * benefit-per-code-size candidate that fits the remaining budget. */
  AirVpPlan best = {0};
  int have_best = 0;
  uint64_t best_rank = 0;

  int trace_rej = air_cv_reject_trace_on();
  for (unsigned h = 1; h < f->nb; ++h) {
    if (!cfg.li.is_header || !cfg.li.is_header[h]) continue;
    AirVpPlan p = {0};
    int prebuilt = 0;
    if (!air_vp_match_cfg(f, &cfg, h, &p)) {
      const char *why=p.reject_reason;
      if (air_vp_match_countdown(f, &cfg, &aa_facts, have_aa, h, &p) ||
          (trial && air_vp_match_sums(f, &cfg, &aa_facts, have_aa, h, &p, 0)) ||
          (trial && f->is_aot && target==AIR_TARGET_X64_SYSV &&
           (f->x64_opt_flags&AIR_X64_OPT_AGGRESSIVE_AOT) && air_vp_match_iv(f,&cfg,h,&p))) {
        prebuilt = 1;
      } else {
        p.reject_reason=why;
        if (trace_rej) {
          unsigned hpreds[8], np = air_vp_cfg_preds(&cfg, h, hpreds, 8);
          int is_loop = 0;
          for (unsigned pi = 0; pi < np; ++pi)
            if (air_vp_cfg_dominates(&cfg, f, h, hpreds[pi])) { is_loop = 1; break; }
          if (is_loop)
            fprintf(stderr, "AIR_CV_REJECT reason=%s head=%u nb=%u nv=%u\n",
                    p.reject_reason ? p.reject_reason : "cfg_other", h, f->nb, f->nv);
        }
        continue;
      }
    }
    int use_append = need_append;
    int use_tramp = 0;
    if (use_append) {
      const AirBlock *pb = &f->block[p.pre];
      if (pb->exit == AIR_JNZ && pb->target != p.head) {
        if (air_jnz_false(pb, p.pre) != p.head) {
          if (trace_rej) fprintf(stderr, "AIR_CV_REJECT reason=append_pre_exit head=%u nb=%u nv=%u\n", h, f->nb, f->nv);
          continue;
        }
        if (!(pb->flags & AIR_BLOCK_EXPLICIT_FALSE)) use_tramp = 1;
      } else if (pb->exit != AIR_NEXT && pb->exit != AIR_JMP && pb->exit != AIR_JNZ) {
        if (trace_rej) fprintf(stderr, "AIR_CV_REJECT reason=append_pre_switch head=%u nb=%u nv=%u\n", h, f->nb, f->nv);
        continue;
      }
    }
    p.sse2_const_mul = tm.is_x64 && !tm.has_mul32;
    int ok = prebuilt;
    if (trial && !ok && !p.has_if_conv && !p.is_search) {
      AirVpPlan sums = p;
      if (air_vp_match_sums(f, &cfg, &aa_facts, have_aa, h, &sums, 1)) {
        p = sums;
        ok = 1;
      }
    }
    if(!ok&&(f->loop_vectorize&2u)&&tm.is_x64&&(tm.features&AIR_CPU_SSE2)){
      AirVpPlan pair=p;
      if(air_vp_build_pair(f,&aa_facts,have_aa,&pair)){p=pair;ok=1;}
    }
    if(!ok)ok=p.has_if_conv ? air_vp_build_if_conv(f, &aa_facts, have_aa, &p)
                          : air_vp_build_straight(f, &aa_facts, have_aa, &p, trial != NULL);
    if (!ok) {
      if (trace_rej)
        fprintf(stderr, "AIR_CV_REJECT reason=%s head=%u nb=%u nv=%u body=%u\n",
                p.has_if_conv ? "build_if_conv" : "build_straight",
                h, f->nb, f->nv, f->block[p.body].end - f->block[p.body].start);
      continue;
    }
    /* A fused operation is effectful even if its numerical value is unused.
     * Refuse every specialized planner that did not account for it exactly
     * once, and refuse conditional/vector-search/countdown admissions. */
    if(f->target_features&AIR_FEATURE_X64_FMA3_AOT) {
      unsigned nfma=0,npacked=0;
      for(unsigned k=0;k<p.nmembers;k++) {
        const AirBlock *bb=&f->block[p.members[k]];
        for(unsigned j=bb->start;j<bb->end;j++)nfma+=f->v[j].op==AIR_FMA;
      }
      for(unsigned r=0;r<p.nrecipes;r++)npacked+=p.recipes[r].kind==AIR_VPR_FMA;
      if(nfma!=npacked||(nfma&&(nfma!=1||p.nrecipes!=1||p.has_if_conv||p.is_search||p.is_countdown)))continue;
    }
    /* Column VF and trip count use bytes, one load and add per byte. */
    p.scalar_iter_cost = p.columns ? tm.sc_load + tm.sc_alu
                                   : air_vp_estimate_scalar_cost(f, &p, &tm);
    if (!air_vp_select_vf_uf(&p, &tm, policy, rem_func_budget)) {
      if (trace_rej)
        fprintf(stderr, "AIR_CV_REJECT reason=cost_or_budget head=%u nb=%u nv=%u recipes=%u\n",
                h, f->nb, f->nv, p.nrecipes);
      if(air_cv_trace_on()&&p.nrecipes==1&&
         (p.recipes[0].lane==AIR_LANE_PAIR_ADD64||p.recipes[0].lane==AIR_LANE_PAIR_MUL32))
        fprintf(stderr,"AIR_CV_PAIR_COST_REJECT head=%u trip=%llu sc_iter=%u rt=%u\n",p.head,
                (unsigned long long)p.const_trip,p.scalar_iter_cost,p.nrt_checks);
      continue;
    }
    if (trace_rej)
      fprintf(stderr, "AIR_CV_ACCEPT head=%u nb=%u nv=%u recipes=%u vf=%u uf=%u\n",
              h, f->nb, f->nv, p.nrecipes, p.vf, p.uf);
    p.append_mode = use_append;
    p.append_trampoline = use_tramp;
    if (p.needs_scratch) p.scratch = -(int64_t)(f->frame_size + (int)p.scratch_bytes);

    uint64_t gain = p.scalar_cost > p.vec_cost ? p.scalar_cost - p.vec_cost : 0;
    uint64_t rank = (gain * 1024u) / (p.est_new_values ? p.est_new_values : 1u);
    if (!have_best || rank > best_rank) {
      have_best = 1;
      best_rank = rank;
      best = p;
    }
  }

  if (!have_best) {
    int l4_ok = air_vp_try_lane4(f, w, &cfg, &tm, trial);
    air_vp_cfg_dispose(&cfg);
    if (have_aa) air_aa_facts_dispose(&aa_facts);
    return l4_ok;
  }
  air_vp_cfg_dispose(&cfg);
  if (have_aa) air_aa_facts_dispose(&aa_facts);
  int resident = trial && air_vp_resident_ok(&best);
  /* The legacy memory fold cannot implement a typed widening load or
   * restore a signed accumulator. Never send these recipes to it. */
  if (!resident && (best.columns || best.reverse_index || best.nreds > 1)) return 0;
  if (!resident && best.nreds &&
      (best.recipes[0].src_width || (best.reds[0].wrap32_sum && best.reds[0].is_signed)))
    return 0;
  if (resident) {
    /* Ordinary resident folds need no frame. The four-column fold alone
     * needs one final 32-byte store; its independent seeds must not alias
     * the existing scalar frame or be collapsed into a horizontal sum. */
    best.scratch_bytes = best.columns ? best.vector_bytes : 0;
    if (best.columns) {
      best.reds[0].scratch_off = 0;
      best.scratch = -(int64_t)(f->frame_size + (int)best.scratch_bytes);
    }
  }
  int emitted = air_vp_execute(f, w, &best, resident, trial);
  if (emitted) {
    if (target == AIR_TARGET_RV64 && (features & AIR_CPU_RV_V))
      w->target_features |= AIR_FEATURE_RV_V;
    if (target == AIR_TARGET_S390X && (features & AIR_CPU_S390_VX)) {
      w->target_features |= AIR_FEATURE_S390_VX;
      if (features & AIR_CPU_S390_VXE) w->target_features |= AIR_FEATURE_S390_VXE;
    }
  }
  if (emitted && !trial && target == AIR_TARGET_X64_SYSV && best.nrecipes == 1 &&
      (best.recipes[0].lane == AIR_LANE_PAIR_ADD64 || best.recipes[0].lane == AIR_LANE_PAIR_MUL32))
    air_pt_try(f, w, &best);
  return emitted;
}

static inline int air_cv_policy_mode(const AirFunction *f, AirFunction *w, AirTarget target,
                                     unsigned features, const AirCvPolicy *policy,
                                     AirVpTrial *trial) {
  AirFunction cur = *f;
  int owned = 0;
  unsigned budget = policy->max_loops ? policy->max_loops : 1;
  if (trial && (target != AIR_TARGET_X64_SYSV || budget > AIR_VP_TRIAL_LOOPS))
    return 0;
  unsigned total = 0;
  unsigned nvec = 0;
  for (unsigned round = 0; round < budget; ++round) {
    unsigned rem = policy->max_total_values
        ? (total < policy->max_total_values ? policy->max_total_values - total : 0u)
        : 0u;
    if (policy->max_total_values && !rem) break;
    AirFunction next;
    if (!air_cv_try_one(&cur, &next, target, features, policy, rem, trial)) break;
    unsigned grew = next.nv > cur.nv ? next.nv - cur.nv : 0;
    if (owned) {
      if (next.vars == cur.vars) cur.vars = f->vars;
      if (next.calls == cur.calls) cur.calls = f->calls;
      if (next.call_args == cur.call_args) cur.call_args = f->call_args;
      if (next.block_counts == cur.block_counts) cur.block_counts = f->block_counts;
      if (next.branch_prob == cur.branch_prob) cur.branch_prob = f->branch_prob;
      air_vectorize_dispose(f, &cur);
    }
    cur = next;
    owned = 1;
    nvec++;
    total += grew;
    if (policy->max_total_values && total >= policy->max_total_values) break;
  }
  if (!owned) return 0;
  *w = cur;
  return (int)nvec;
}

static inline int air_vectorize_counted_loop_policy(const AirFunction *f, AirFunction *w,
    AirTarget target, unsigned features, const AirCvPolicy *policy) {
  return air_cv_policy_mode(f, w, target, features, policy, NULL);
}

/* Target features for a given compilation. JIT uses the host probe; AOT
 * uses the configured target and -march selection, never the build host. */
static inline unsigned air_cv_target_features(const AirFunction *f,
                                              AirTarget target) {
  if (target == AIR_TARGET_WASM32 || target == AIR_TARGET_WASM64)
    return AIR_CPU_SIMD128;
  if (target == AIR_TARGET_AARCH64) return AIR_CPU_ASIMD;
  if (target == AIR_TARGET_RV64) {
    if (f->march_explicit)
      return (f->target_features & AIR_FEATURE_RV_V) ? AIR_CPU_RV_V : 0u;
    return !f->is_aot ? (air_cpu_features() & AIR_CPU_RV_V) : 0u;
  }
  if (target == AIR_TARGET_S390X) {
    unsigned features = 0u;
    if (f->march_explicit) {
      if (f->target_features & AIR_FEATURE_S390_VX) features |= AIR_CPU_S390_VX;
      if (f->target_features & AIR_FEATURE_S390_VXE) features |= AIR_CPU_S390_VXE;
      if (f->target_features & AIR_FEATURE_S390_VXE2) features |= AIR_CPU_S390_VXE2;
      return features;
    }
    return !f->is_aot ? (air_cpu_features() & (AIR_CPU_S390_VX | AIR_CPU_S390_VXE | AIR_CPU_S390_VXE2)) : 0u;
  }
  if (target != AIR_TARGET_X64_SYSV && target != AIR_TARGET_X64_WIN64)
    return 0;
  if (f->march_explicit) {
    unsigned features = AIR_CPU_SSE2;
    if (f->target_features & AIR_FEATURE_SSE4_1) features |= AIR_CPU_SSE4_1;
    if (f->use_avx) {
      if (f->target_features & AIR_FEATURE_AVX2) features |= AIR_CPU_AVX | AIR_CPU_AVX2;
      if (f->target_features & AIR_FEATURE_FMA3) features |= AIR_CPU_FMA3;
      if (f->target_features & AIR_FEATURE_AVX512F) features |= AIR_CPU_AVX512F;
    }
    return features;
  }
  if (!f->is_aot) {
    unsigned features = air_cpu_features();
    if (!f->use_avx)
      features &= ~(unsigned)(AIR_CPU_AVX | AIR_CPU_AVX2 | AIR_CPU_FMA3 | AIR_CPU_AVX512F);
    return features;
  }
  return AIR_CPU_SSE2;
}

static inline int air_vectorize_counted_loop_features(const AirFunction *f,
                                                      AirFunction *w,
                                                      AirTarget target,
                                                      unsigned features) {
  AirCvPolicy policy = {AIR_CV_UNROLL, AIR_CV_MAX_NEW_VALUES, 16, 16384};
  return air_vectorize_counted_loop_policy(f, w, target, features, &policy);
}

static inline int air_cv_counted_mode(const AirFunction *f, AirFunction *w,
                                      AirTarget target, AirVpTrial *trial) {
  unsigned features = air_cv_target_features(f, target);
  AirCvPolicy policy = {
    f->loop_vectorize_unroll ? f->loop_vectorize_unroll : AIR_CV_UNROLL,
    f->loop_vectorize_max_values ? f->loop_vectorize_max_values : AIR_CV_MAX_NEW_VALUES,
    f->loop_vectorize_max_loops ? f->loop_vectorize_max_loops : 16,
    f->loop_vectorize_max_total ? f->loop_vectorize_max_total : 16384
  };
  return air_cv_policy_mode(f, w, target, features, &policy, trial);
}

static inline int air_vectorize_counted_loop(const AirFunction *f, AirFunction *w,
                                             AirTarget target) {
  return air_cv_counted_mode(f, w, target, NULL);
}
