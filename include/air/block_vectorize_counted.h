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
#include "block_vectorize.h"
#include "air.h"
#include "block_aa.h"
#include "cpu.h"
#include <stdio.h>
#include <stdlib.h>

enum {
  AIR_CV_MAX_BODY = 96,
  AIR_CV_MAX_FUNCTION = 8192,
  AIR_CV_MAX_NEW_VALUES = 4096,
  AIR_CV_MIN_CHUNKS = 2,
  AIR_CV_UNROLL = 4,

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
  int has_avx2;
  int has_sse41;
  int has_lane_ops;
  int has_cmp_mask;
  int has_hreduce;
  unsigned sc_load, sc_store, sc_alu, sc_shift, sc_mul, sc_cmp, sc_sel, sc_branch, sc_loop;
  unsigned vec_fill, vec_bin, vec_lane, vec_mul, vec_shift, vec_min_emul;
  unsigned vec_widen, vec_narrow, vec_cmp, vec_movemask, vec_andn;
  unsigned vec_loop_ovh, guard_base, guard_pair;
} AirVpTargetModel;

static AirVpTargetModel air_vp_target_model(AirTarget target, unsigned features) {
  AirVpTargetModel m = {0};
  m.target = target;
  m.features = features;
  m.is_x64 = target == AIR_TARGET_X64_SYSV || target == AIR_TARGET_X64_WIN64;
  m.has_sse41 = m.is_x64 && ((features & AIR_CPU_SSE4_1) != 0);
  m.has_avx2 = m.is_x64 && ((features & AIR_CPU_AVX2) != 0);
  m.max_vec_bytes = m.has_avx2 ? 32u : 16u;
  m.has_lane_ops = m.is_x64;
  m.has_cmp_mask = m.is_x64;
  m.has_hreduce = m.is_x64;
  if (m.is_x64) {
    m.sc_load = 2; m.sc_store = 2; m.sc_alu = 1; m.sc_shift = 2;
    m.sc_mul = 4; m.sc_cmp = 2; m.sc_sel = 2; m.sc_branch = 4; m.sc_loop = 4;
    m.vec_fill = 8; m.vec_bin = 10; m.vec_lane = 10; m.vec_mul = 12;
    m.vec_shift = 10; m.vec_min_emul = 28;
    m.vec_widen = 12; m.vec_narrow = 14; m.vec_cmp = 10;
    m.vec_movemask = 6; m.vec_andn = 10;
    m.vec_loop_ovh = 4; m.guard_base = 32; m.guard_pair = 16;
  } else if (target == AIR_TARGET_AARCH64) {
    m.sc_load = 2; m.sc_store = 2; m.sc_alu = 2; m.sc_shift = 2;
    m.sc_mul = 4; m.sc_cmp = 2; m.sc_sel = 2; m.sc_branch = 4; m.sc_loop = 5;
    m.vec_fill = 8; m.vec_bin = 10; m.vec_lane = 10; m.vec_mul = 12;
    m.vec_shift = 10; m.vec_min_emul = 28;
    m.vec_widen = 12; m.vec_narrow = 14; m.vec_cmp = 10;
    m.vec_movemask = 8; m.vec_andn = 10;
    m.vec_loop_ovh = 5; m.guard_base = 32; m.guard_pair = 16;
  } else {
    /* Wasm SIMD128 */
    m.sc_load = 4; m.sc_store = 4; m.sc_alu = 2; m.sc_shift = 2;
    m.sc_mul = 4; m.sc_cmp = 3; m.sc_sel = 3; m.sc_branch = 5; m.sc_loop = 6;
    m.vec_fill = 10; m.vec_bin = 12; m.vec_lane = 12; m.vec_mul = 14;
    m.vec_shift = 12; m.vec_min_emul = 32;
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
  AIR_VPR_SEARCH
} AirVpRecipeKind;

typedef struct {
  unsigned base_id;    /* Cloneable base pointer expression in f. */
  unsigned width;      /* Element byte width: 1, 2, 4, or 8. */
  int is_signed;       /* Load sign-extension bit. */
  int is_store;        /* 1 for store, 0 for load. */
  int cond_only;       /* 1 if only touched inside a 1-sided conditional arm. */
  uint32_t type_tag;   /* Source type class from load/store imm. */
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
  int64_t scratch_off;  /* Offset from plan->scratch, assigned before execute. */
} AirVpBcast;

typedef struct {
  unsigned acc_slot;    /* Scalar AirVar slot for the reduction accumulator. */
  unsigned width;       /* Element width in bytes. */
  int lane;             /* AirVecLaneOp (XOR, ADD, MIN_*, MAX_*, ADDW32, MADDW). */
  int is_signed;
  int widen_sum;        /* 32-bit unsigned -> 64-bit lanes (ADDW32). */
  int madd;             /* 16-bit masked dot product (PMADDWD). */
  int64_t scratch_off;  /* Base offset from plan->scratch. */
  unsigned bytes_total; /* Total scratch bytes for this accumulator. */
} AirVpRed;

typedef struct {
  AirVpRecipeKind kind;
  AirVpOpnd dst, lhs, rhs;
  unsigned width;       /* Operating lane width (for WIDEN/NARROW: dst_w). */
  unsigned src_width;   /* For WIDEN/NARROW: src_w. */
  int is_signed;        /* For WIDEN (SEXT vs ZEXT) or REDUCE. */
  int lane;             /* AirVecLaneOp, or -1 for AIR_V128_BIN_MEM. */
  AirVecBitOp bit;      /* Bitwise op when lane < 0. */
  unsigned cmp_aux;     /* For AIR_VPR_CMP: 0..9. */
  int mask_any, mask_ne;
  unsigned search_flip;
  unsigned acc_slot;    /* For MASK. */
} AirVpRecipe;

typedef struct {
  /* Loop CFG structure */
  unsigned head, body, latch, pre, index;
  unsigned then_blk, else_blk, merge_blk; /* UINT_MAX when absent. */
  int has_if_conv;     /* 1 = 1-sided, 2 = 2-sided diamond. */
  int cond_invert;     /* 1 when then_blk is the false/fallthrough arm. */
  int is_search;       /* 1 for early-exit search loop. */
  int signed_header;   /* Header predicate is signed (< or >=). */
  int iv_narrow_sign;  /* 0 = 64-bit, 1 = 32-bit signed wrap, 2 = 32-bit unsigned. */
  unsigned limit_id;   /* Cloneable header limit expression. */
  int limit_is_const;  /* 1 when exclusive limit is const_trip (e.g., i <= C -> C+1). */
  int has_const_trip;
  uint64_t const_trip;
  uint64_t members;    /* Bitmask of all blocks in the loop. */

  /* Accesses & alias-proved runtime checks */
  AirVpAccess accesses[AIR_VP_MAX_ACCESSES];
  unsigned naccesses;
  AirVpRtCheck rt_checks[AIR_VP_MAX_RT_CHECKS];
  unsigned nrt_checks;
  unsigned aa_elided;  /* Count of overlap checks proved disjoint by AirAA. */
  unsigned max_width;  /* Max element width across all accesses/recipes. */
  unsigned min_width;  /* Min element width across all accesses/recipes. */

  /* Broadcasts, scratch temps, reductions, recipes */
  AirVpBcast bcasts[AIR_VP_MAX_BCASTS];
  unsigned nbcasts;
  unsigned ntemps;
  int64_t temp_off[AIR_VP_MAX_TEMPS];
  AirVpRed reds[AIR_VP_MAX_REDS];
  unsigned nreds;
  AirVpRecipe recipes[AIR_VP_MAX_RECIPES];
  unsigned nrecipes;

  /* Scalar body cost estimate (quarter-cycles per scalar iteration) */
  unsigned scalar_iter_cost;

  /* Selected vectorization parameters (filled by cost model) */
  unsigned vector_bytes; /* 16 or 32 */
  int wide;              /* vector_bytes == 32 */
  unsigned vf;           /* Logical elements per vector chunk (vector_bytes / max_width) */
  unsigned uf;           /* Unroll factor (chunks per vector iteration) */
  unsigned step;         /* vf * uf */
  unsigned min_trip;     /* Runtime guard minimum trip count */
  int hreduce;           /* Horizontal vector fold supported */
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
} AirVpPlan;

/* ---------------------------------------------------------------------------
 * Basic IR value inspection & cloning helpers
 * ------------------------------------------------------------------------- */
static int air_cv_width(const AirValue *v) {
  return v->op == AIR_IMM && air_int_width(v->type) == 64;
}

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
  switch (v->op) {
  case AIR_IMM:
    *imm = v->imm;
    return 1;
  case AIR_COPY:
    return air_vp_eval_const_rec(f, v->a, imm, depth + 1);
  case AIR_ZEXT: {
    uint64_t a;
    if (!air_vp_eval_const_rec(f, v->a, &a, depth + 1)) return 0;
    unsigned w = (unsigned)v->aux;
    if (w == 1 || w == 2 || w == 4) a &= (UINT64_C(1) << (w * 8)) - 1;
    *imm = a;
    return 1;
  }
  case AIR_SEXT: {
    uint64_t a;
    if (!air_vp_eval_const_rec(f, v->a, &a, depth + 1)) return 0;
    unsigned w = (unsigned)v->aux;
    if (w == 1 || w == 2 || w == 4) {
      unsigned sh = 64u - w * 8u;
      a = (uint64_t)((int64_t)(a << sh) >> sh);
    }
    *imm = a;
    return 1;
  }
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_AND: case AIR_OR: case AIR_XOR:
  case AIR_SHL: case AIR_SHR: case AIR_SAR: {
    uint64_t a, b;
    if (!air_vp_eval_const_rec(f, v->a, &a, depth + 1) ||
        !air_vp_eval_const_rec(f, v->b, &b, depth + 1)) return 0;
    switch (v->op) {
    case AIR_ADD: *imm = a + b; return 1;
    case AIR_SUB: *imm = a - b; return 1;
    case AIR_MUL: *imm = a * b; return 1;
    case AIR_AND: *imm = a & b; return 1;
    case AIR_OR:  *imm = a | b; return 1;
    case AIR_XOR: *imm = a ^ b; return 1;
    case AIR_SHL: *imm = a << (b & 63u); return 1;
    case AIR_SHR: *imm = a >> (b & 63u); return 1;
    case AIR_SAR: *imm = (uint64_t)((int64_t)a >> (b & 63u)); return 1;
    default: return 0;
    }
  }
  default:
    return 0;
  }
}

static int air_cv_const(const AirFunction *f, unsigned id, uint64_t *imm) {
  return air_vp_eval_const_rec(f, id, imm, 0);
}

static int air_cv_is_index(const AirFunction *f, unsigned id, unsigned index) {
  id = air_cv_core(f, id);
  const AirValue *v = &f->v[id];
  return v->op == AIR_VGET && v->imm == index;
}

static unsigned air_cv_block_of(const AirFunction *f, unsigned id) {
  for (unsigned k = 0; k < f->nb; ++k)
    if (id >= f->block[k].start && id < f->block[k].end) return k;
  return UINT_MAX;
}

static int air_vp_slot_written_in_loop(const AirFunction *f, uint64_t members,
                                       unsigned slot) {
  for (uint64_t m = members; m;) {
    unsigned k = air_cfg_take(&m);
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; ++i)
      if (f->v[i].op == AIR_VSET && f->v[i].imm == slot) return 1;
  }
  return 0;
}

/* Values that can be re-emitted in the guard/init/vector blocks without
 * moving their definition. Supports pure roots, loop-invariant VGET slots,
 * extension/copy wrappers, and constant-offset pointer arithmetic (struct
 * array fields like s->hashTable). */
static int air_vp_cloneable(const AirFunction *f, unsigned id,
                            const AirVpPlan *p, unsigned depth) {
  if (depth > 8 || id >= f->nv) return 0;
  uint64_t cv;
  if (air_vp_eval_const_rec(f, id, &cv, 0)) return air_int_width(f->v[id].type) == 64;
  const AirValue *v = &f->v[id];
  switch (v->op) {
  case AIR_FRAME_ADDR: case AIR_ARG: case AIR_IMM:
  case AIR_DATA_ADDR: case AIR_SHORT_ADDR: case AIR_PIN_GET: case AIR_PIN_ADDR:
    return air_int_width(v->type) == 64;
  case AIR_VGET:
    if (air_int_width(v->type) != 64) return 0;
    if (v->imm == p->index) return 0;
    if (p->members && air_vp_slot_written_in_loop(f, p->members, (unsigned)v->imm))
      return 0;
    return 1;
  case AIR_SEXT: case AIR_ZEXT: case AIR_COPY:
    return air_vp_cloneable(f, v->a, p, depth + 1);
  case AIR_ADD:
    if (air_int_width(v->type) != 64) return 0;
    if (f->v[v->b].op == AIR_IMM && air_int_width(f->v[v->b].type) == 64)
      return air_vp_cloneable(f, v->a, p, depth + 1);
    if (f->v[v->a].op == AIR_IMM && air_int_width(f->v[v->a].type) == 64)
      return air_vp_cloneable(f, v->b, p, depth + 1);
    return 0;
  case AIR_SUB:
    if (air_int_width(v->type) != 64) return 0;
    if (f->v[v->b].op == AIR_IMM && air_int_width(f->v[v->b].type) == 64)
      return air_vp_cloneable(f, v->a, p, depth + 1);
    return 0;
  default:
    return 0;
  }
}

static unsigned air_vp_clone(AirFunction *w, const AirFunction *f, unsigned id,
                             const AirVpPlan *p, unsigned depth) {
  if (depth > 8 || id >= f->nv) return UINT_MAX;
  uint64_t cv;
  if (f->v[id].op != AIR_IMM && air_vp_eval_const_rec(f, id, &cv, 0))
    return air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = cv});
  const AirValue *v = &f->v[id];
  switch (v->op) {
  case AIR_FRAME_ADDR: case AIR_ARG: case AIR_IMM:
  case AIR_DATA_ADDR: case AIR_SHORT_ADDR: case AIR_PIN_GET: case AIR_PIN_ADDR:
    return air_vec_emit(w, *v);
  case AIR_VGET:
    if (v->imm == p->index) return UINT_MAX;
    return air_vec_emit(w, *v);
  case AIR_SEXT: case AIR_ZEXT: case AIR_COPY: {
    unsigned a = air_vp_clone(w, f, v->a, p, depth + 1);
    if (a == UINT_MAX) return UINT_MAX;
    AirValue out = *v;
    out.a = a;
    return air_vec_emit(w, out);
  }
  case AIR_ADD:
  case AIR_SUB: {
    unsigned a = air_vp_clone(w, f, v->a, p, depth + 1);
    unsigned b = air_vp_clone(w, f, v->b, p, depth + 1);
    if (a == UINT_MAX || b == UINT_MAX) return UINT_MAX;
    AirValue out = *v;
    out.a = a; out.b = b;
    return air_vec_emit(w, out);
  }
  default:
    return UINT_MAX;
  }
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

static int air_vp_same_root(const AirFunction *f, unsigned a, unsigned b) {
  if (a == b) return 1;
  unsigned ra, rb;
  int64_t oa, ob;
  air_vp_root_and_off(f, a, &ra, &oa);
  air_vp_root_and_off(f, b, &rb, &ob);
  if (oa != ob) return 0;
  if (ra == rb) return 1;
  const AirValue *x = &f->v[ra], *y = &f->v[rb];
  if (x->op != y->op) return 0;
  switch (x->op) {
  case AIR_ARG: case AIR_VGET: case AIR_FRAME_ADDR:
  case AIR_DATA_ADDR: case AIR_SHORT_ADDR:
    return x->imm == y->imm;
  default:
    return 0;
  }
}

static int air_vp_scaled_index(const AirFunction *f, unsigned id, unsigned index,
                               unsigned width) {
  unsigned core = air_cv_core(f, id);
  const AirValue *v = &f->v[core];
  if (v->op == AIR_VGET && v->imm == index) return width == 1;
  if (v->op == AIR_SHL) {
    unsigned a = air_cv_core(f, v->a);
    uint64_t sh;
    return f->v[a].op == AIR_VGET && f->v[a].imm == index &&
           air_cv_const(f, v->b, &sh) && sh == (unsigned)__builtin_ctz(width);
  }
  if (v->op == AIR_MUL) {
    unsigned a = air_cv_core(f, v->a), b = air_cv_core(f, v->b);
    uint64_t imm;
    if (f->v[a].op == AIR_VGET && f->v[a].imm == index &&
        air_cv_const(f, v->b, &imm) && imm == width)
      return 1;
    if (f->v[b].op == AIR_VGET && f->v[b].imm == index &&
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

/* Describe an array base for air_aa_access_disjoint(). Frame bases use the
 * full logical frame extent so a disjoint answer cannot be narrower than the
 * loop's actual span. Carries the load/store type_tag from v->imm. */
static AirAaAccess air_vp_aa_access(const AirAaFacts *facts, const AirFunction *f,
                                    unsigned base_id, unsigned mem_id, int store) {
  uint32_t tag = (mem_id < f->nv) ? (uint32_t)f->v[mem_id].imm : 0u;
  AirAaAccess acc = {
    .frame = air_aa_unknown(),
    .width = 1,
    .is_store = store,
    .type_tag = tag
  };
  int64_t off;
  if (air_aa_frame_offset(f, base_id, &off)) {
    unsigned width = f->frame_size > 0 ? (unsigned)f->frame_size : 16u;
    acc.frame = (AirFrameRange){off, width, 1};
    acc.width = width;
  }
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
  a->aa = have_aa ? air_vp_aa_access(facts, f, base_id, mem_id, is_store)
                  : (AirAaAccess){.frame = air_aa_unknown(), .width = 1,
                                  .is_store = is_store, .type_tag = a->type_tag};
  if (width > p->max_width) p->max_width = width;
  if (!p->min_width || width < p->min_width) p->min_width = width;
  return idx;
}

static unsigned air_vp_add_bcast(AirVpPlan *p, const AirFunction *f,
                                 unsigned val_id, uint64_t imm_val,
                                 unsigned width, int is_shift_count,
                                 int xor_signbit) {
  for (unsigned i = 0; i < p->nbcasts; ++i) {
    const AirVpBcast *b = &p->bcasts[i];
    if (b->width != width || b->is_shift_count != is_shift_count ||
        b->xor_signbit != xor_signbit) continue;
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
    .is_shift_count = is_shift_count, .xor_signbit = xor_signbit
  };
  p->needs_scratch = 1;
  return idx;
}

static unsigned air_vp_alloc_temp(AirVpPlan *p) {
  if (p->ntemps >= AIR_VP_MAX_TEMPS) return UINT_MAX;
  p->needs_scratch = 1;
  return p->ntemps++;
}

static int air_vp_emit_recipe(AirVpPlan *p, AirVpRecipe r) {
  if (p->nrecipes >= AIR_VP_MAX_RECIPES) return 0;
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
  for (unsigned i = b->start; i < b->end; ++i) {
    const AirValue *v = &f->v[i];
    switch (v->op) {
    case AIR_NOP: case AIR_VGET: case AIR_IMM: case AIR_FRAME_ADDR:
    case AIR_ARG: case AIR_DATA_ADDR: case AIR_SHORT_ADDR:
    case AIR_ADD: case AIR_MUL: case AIR_SHL: case AIR_SHR: case AIR_SAR:
    case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SUB:
    case AIR_COPY: case AIR_ICMP: case AIR_SELECT: case AIR_ZERO:
    case AIR_ZEXT: case AIR_SEXT:
      break;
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
 * Phase 1: Loop Discovery & CFG Classification
 * ------------------------------------------------------------------------- */
static int air_vp_match_cfg(const AirFunction *f, const AirCfg *cfg,
                            const uint64_t *pred, unsigned head, AirVpPlan *p) {
  const AirBlock *h = &f->block[head];
  if (h->exit != AIR_JNZ || h->target == head + 1 || h->end - h->start > 24)
    return 0;
  unsigned rel_id;
  int invert;
  if (!air_cv_relation(f, h->result, &rel_id, &invert)) return 0;
  const AirValue *cmp = &f->v[rel_id];
  if (cmp->op != AIR_ICMP || (cmp->type != AIR_BOOL && air_int_width(cmp->type) != 64))
    return 0;
  unsigned body;
  int inclusive = 0;
  switch (cmp->aux) {
  case AIR_CC_SLT: case AIR_CC_ULT: body = h->target; break;
  case AIR_CC_SGE: case AIR_CC_UGE: body = head + 1; break;
  case AIR_CC_SLE: case AIR_CC_ULE: body = h->target; inclusive = 1; break;
  case AIR_CC_SGT: case AIR_CC_UGT: body = head + 1; inclusive = 1; break;
  default: return 0;
  }
  if (invert) body = body == h->target ? head + 1 : h->target;
  if (!body || body == head || pred[body] != air_cfg_bit(head)) return 0;
  uint64_t members = cfg->members[head];
  if (!members) members = air_cfg_bit(head) | air_cfg_bit(body);
  if (!(members & air_cfg_bit(body))) return 0;

  /* Locate the unique backedge latch block. */
  unsigned latch = UINT_MAX;
  for (uint64_t rest = members & ~air_cfg_bit(head); rest;) {
    unsigned k = air_cfg_take(&rest);
    const AirBlock *q = &f->block[k];
    if (q->exit == AIR_JMP && q->target == head) {
      if (latch != UINT_MAX) return 0;
      latch = k;
    }
  }
  if (latch == UINT_MAX) return 0;

  /* Classify the loop interior:
   *   - Canonical: {head, body} (latch == body)
   *   - Rotated:   {head, body, latch} (body -> latch, or JNZ for SEARCH)
   *   - 1-sided diamond: {head, body, then, [merge,] latch}
   *   - 2-sided diamond: {head, body, then, else, [merge,] latch} */
  unsigned then_blk = UINT_MAX, else_blk = UINT_MAX, merge_blk = UINT_MAX;
  int has_if_conv = 0, cond_invert = 0, is_search_cfg = 0;
  const AirBlock *b = &f->block[body];
  if (members == (air_cfg_bit(head) | air_cfg_bit(body) | air_cfg_bit(latch))) {
    if (latch == body) {
      if (b->exit != AIR_JMP || b->target != head) return 0;
    } else {
      int to_latch = (b->exit == AIR_JMP && b->target == latch) ||
                     (b->exit == AIR_NEXT && body + 1 == latch) ||
                     (b->exit == AIR_JNZ && (b->target == latch || body + 1 == latch));
      if (!to_latch || pred[latch] != air_cfg_bit(body)) return 0;
      is_search_cfg = b->exit == AIR_JNZ;
    }
  } else if (b->exit == AIR_JNZ && b->target != body + 1 && latch != body) {
    unsigned t_edge = b->target, fl_edge = body + 1;
    if (!(members & air_cfg_bit(t_edge)) || !(members & air_cfg_bit(fl_edge))) return 0;
    /* Peel optional empty forwarder trampoline blocks (emitted by the C23
     * frontend when a JNZ fallthrough is not physically adjacent to its target). */
    unsigned t = t_edge, fl = fl_edge;
    unsigned t_tramp = UINT_MAX, fl_tramp = UINT_MAX;
    unsigned dst_tmp;
    if (pred[t_edge] == air_cfg_bit(body) && air_vp_is_forwarder(f, t_edge, &dst_tmp) &&
        dst_tmp != fl_edge && (members & air_cfg_bit(dst_tmp))) {
      t_tramp = t_edge; t = dst_tmp;
    }
    if (pred[fl_edge] == air_cfg_bit(body) && air_vp_is_forwarder(f, fl_edge, &dst_tmp) &&
        dst_tmp != t_edge && (members & air_cfg_bit(dst_tmp))) {
      fl_tramp = fl_edge; fl = dst_tmp;
    }
    uint64_t t_pred_want = t_tramp != UINT_MAX ? air_cfg_bit(t_tramp) : air_cfg_bit(body);
    uint64_t fl_pred_want = fl_tramp != UINT_MAX ? air_cfg_bit(fl_tramp) : air_cfg_bit(body);
    unsigned t_next = UINT_MAX, f_next = UINT_MAX;
    if (f->block[t].exit == AIR_JMP) t_next = f->block[t].target;
    else if (f->block[t].exit == AIR_NEXT) t_next = t + 1;
    if (f->block[fl].exit == AIR_JMP) f_next = f->block[fl].target;
    else if (f->block[fl].exit == AIR_NEXT) f_next = fl + 1;

    if (t != fl && t_next != UINT_MAX && t_next == f_next &&
        pred[t] == t_pred_want && pred[fl] == fl_pred_want &&
        pred[t_next] == (air_cfg_bit(t) | air_cfg_bit(fl))) {
      /* 2-sided diamond: body -> [tramp] -> {t, fl} -> merge -> [latch] */
      then_blk = t; else_blk = fl; merge_blk = t_next;
      has_if_conv = 2;
    } else if (t_next == fl && pred[t] == t_pred_want &&
               pred[fl] == (fl_pred_want | air_cfg_bit(t))) {
      /* 1-sided diamond: taken arm is `then`, fallthrough is `merge`. */
      then_blk = t; merge_blk = fl; has_if_conv = 1; cond_invert = 0;
    } else if (f_next == t && pred[fl] == fl_pred_want &&
               pred[t] == (t_pred_want | air_cfg_bit(fl))) {
      /* 1-sided diamond: fallthrough arm is `then`, taken is `merge`. */
      then_blk = fl; merge_blk = t; has_if_conv = 1; cond_invert = 1;
    } else {
      return 0;
    }
    /* Verify merge -> latch (either merge == latch, or merge is an empty forwarder). */
    uint64_t expected = air_cfg_bit(head) | air_cfg_bit(body) | air_cfg_bit(then_blk) |
                        air_cfg_bit(merge_blk) | air_cfg_bit(latch);
    if (else_blk != UINT_MAX) expected |= air_cfg_bit(else_blk);
    if (t_tramp != UINT_MAX) expected |= air_cfg_bit(t_tramp);
    if (fl_tramp != UINT_MAX) expected |= air_cfg_bit(fl_tramp);
    if (members != expected) return 0;
    if (merge_blk != latch) {
      unsigned after_merge;
      if (!air_vp_is_forwarder(f, merge_blk, &after_merge) ||
          after_merge != latch || pred[latch] != air_cfg_bit(merge_blk))
        return 0;
    }
  } else {
    return 0;
  }

  /* Unique dominating preheader. */
  uint64_t pre_set = pred[head] & ~air_cfg_bit(latch);
  if (!pre_set || (pre_set & (pre_set - 1))) return 0;
  unsigned pre = air_cfg_take(&pre_set);
  if (pre == head || !(air_cfg_dominator_chain(cfg, head) & air_cfg_bit(pre)))
    return 0;

  /* Induction variable in header compare. */
  unsigned idx_core = air_cv_core(f, cmp->a);
  const AirValue *index = &f->v[idx_core];
  if (index->op != AIR_VGET || air_int_width(index->type) != 64 ||
      air_int_width(f->vars[index->imm].type) != 64) return 0;
  unsigned slot = (unsigned)index->imm;
  const unsigned init = air_vec_find_set(f, pre, slot);
  uint64_t iv0;
  if (init == UINT_MAX || !air_cv_const(f, init, &iv0) || iv0 != 0) return 0;

  /* Check ops in all interior blocks. */
  if (!air_vp_block_ops_ok(f, body, 1, 1)) return 0;
  if (latch != body && !air_vp_block_ops_ok(f, latch, 0, 1)) return 0;
  if (then_blk != UINT_MAX && !air_vp_block_ops_ok(f, then_blk, 1, 0)) return 0;
  if (else_blk != UINT_MAX && !air_vp_block_ops_ok(f, else_blk, 1, 0)) return 0;

  /* Verify header limit is loop-invariant and cloneable. */
  *p = (AirVpPlan){0};
  p->head = head; p->body = body; p->latch = latch; p->pre = pre; p->index = slot;
  p->then_blk = then_blk; p->else_blk = else_blk; p->merge_blk = merge_blk;
  p->has_if_conv = has_if_conv; p->cond_invert = cond_invert;
  p->is_search = is_search_cfg;
  p->limit_id = cmp->b;
  p->members = members;
  p->signed_header = cmp->aux == AIR_CC_SLT || cmp->aux == AIR_CC_SLE ||
                     cmp->aux == AIR_CC_SGT || cmp->aux == AIR_CC_SGE;

  if (air_int_width(f->v[cmp->b].type) != 64 ||
      !air_vp_cloneable(f, cmp->b, p, 0)) return 0;
  unsigned limit_core = air_cv_core(f, cmp->b);
  const AirValue *limit = &f->v[limit_core];
  uint64_t lim_const;
  if (air_cv_const(f, cmp->b, &lim_const)) {
    if (inclusive) {
      if (p->signed_header && (int64_t)lim_const < 0) return 0;
      if (lim_const >= (uint64_t)INT64_MAX) return 0;
      p->has_const_trip = 1;
      p->const_trip = lim_const + 1u;
      p->limit_is_const = 1;
    } else {
      p->has_const_trip = 1;
      p->const_trip = lim_const;
    }
  } else if (inclusive) {
    return 0; /* Only constant inclusive bounds avoid n+1 wraparound. */
  } else if (limit->op == AIR_VGET) {
    if (limit->imm == slot) return 0;
    unsigned set = UINT_MAX;
    for (unsigned k = 0; k < f->nb; ++k) {
      const AirBlock *q = &f->block[k];
      int in_loop = (members & air_cfg_bit(k)) != 0;
      for (unsigned i = q->start; i < q->end; ++i)
        if (f->v[i].op == AIR_VSET && f->v[i].imm == limit->imm) {
          if (in_loop || set != UINT_MAX) return 0;
          set = i;
        }
    }
    if (set == UINT_MAX || !(air_cfg_dominator_chain(cfg, head) &
                            air_cfg_bit(air_cv_block_of(f, set)))) return 0;
  } else if (limit->op != AIR_ARG) {
    return 0;
  }

  /* Verify the unique induction update i = i + 1 (possibly wrapped in SEXT/ZEXT). */
  unsigned iv_set = UINT_MAX;
  for (uint64_t m = members & ~air_cfg_bit(head); m;) {
    unsigned k = air_cfg_take(&m);
    const AirBlock *q = &f->block[k];
    for (unsigned i = q->start; i < q->end; ++i)
      if (f->v[i].op == AIR_VSET && f->v[i].imm == slot) {
        if (iv_set != UINT_MAX) return 0;
        iv_set = i;
      }
  }
  if (iv_set == UINT_MAX) return 0;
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
    const AirValue *inc = &f->v[cur];
    if (inc->op != AIR_ADD || air_int_width(inc->type) != 64) return 0;
    unsigned one = UINT_MAX;
    if (air_cv_is_index(f, inc->a, slot)) one = inc->b;
    else if (air_cv_is_index(f, inc->b, slot)) one = inc->a;
    else return 0;
    uint64_t step;
    if (!air_cv_const(f, one, &step) || step != 1) return 0;
  }
  return 1;
}

/* ---------------------------------------------------------------------------
 * Phase 2: Recipe Construction (expression DAGs, mixed-width, multi-store,
 * if-conversion, reductions, mask, search)
 * ------------------------------------------------------------------------- */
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
      int ar = air_arity(v->op);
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
  const AirValue *v = &f->v[id];
  if (v->op == AIR_LOAD) {
    unsigned w = (unsigned)v->aux & 15u;
    if (is_signed_out) *is_signed_out = ((unsigned)v->aux & 16u) != 0;
    return w;
  }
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
  if (v->op == AIR_LOAD) {
    unsigned lw = (unsigned)v->aux & 15u;
    int ls = ((unsigned)v->aux & 16u) != 0;
    if (lw == w && ls == want_signed) return 1;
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
      !air_vp_slot_written_in_loop(f, ctx->p->members, (unsigned)v->imm)) {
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
  if (v->op == AIR_IMM) {
    uint64_t u = v->imm;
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
  if (!air_cv_relation(f, cond_id, &rel_id, &inv)) return 0;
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

  /* Loop-invariant value -> broadcast slot. */
  if (air_vp_cloneable(f, id, p, 0)) {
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

  /* Direct memory load. */
  if (v->op == AIR_LOAD) {
    unsigned lw = (unsigned)v->aux & 15u;
    int ls = ((unsigned)v->aux & 16u) != 0;
    if (lw != 1 && lw != 2 && lw != 4 && lw != 8) return 0;
    unsigned base;
    if (!air_vp_address(f, v->a, p->index, lw, p, &base)) return 0;
    if (ctx->in_cond_arm && !air_vp_base_is_uncond(ctx, base)) return 0;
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

  /* Ternary / AIR_SELECT inside body. */
  if (v->op == AIR_SELECT) {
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

  /* Binary ALU / bitwise / shift operations. */
  if (v->op == AIR_AND || v->op == AIR_OR || v->op == AIR_XOR ||
      v->op == AIR_ADD || v->op == AIR_SUB || v->op == AIR_MUL ||
      v->op == AIR_SHL || v->op == AIR_SHR || v->op == AIR_SAR) {
    int is_shift = v->op == AIR_SHL || v->op == AIR_SHR || v->op == AIR_SAR;
    int sa = 0, sb = 0;
    unsigned wa = air_vp_infer_width(ctx, v->a, &sa, 0);
    unsigned wb = is_shift ? 0 : air_vp_infer_width(ctx, v->b, &sb, 0);
    unsigned comp_w = target_w;
    if (wa > comp_w) comp_w = wa;
    if (wb > comp_w) comp_w = wb;
    if (comp_w != 1 && comp_w != 2 && comp_w != 4 && comp_w != 8) return 0;

    AirVpOpnd lo, ro;
    if (is_shift) {
      if (comp_w == 1) return 0;
      if (v->op == AIR_SAR && (comp_w == 8 || !air_vp_has_ext(ctx, v->a, comp_w, 1, 0)))
        return 0;
      if (v->op == AIR_SHR && comp_w < 8 && !air_vp_has_ext(ctx, v->a, comp_w, 0, 0))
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
          .width = comp_w, .lane = lane, .bit = bit}))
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
  for (uint64_t m = p->members & ~air_cfg_bit(p->head); m;) {
    unsigned k = air_cfg_take(&m);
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
          if (av->a >= b->start && av->a < b->end &&
              (f->v[av->a].op == AIR_SHL || f->v[av->a].op == AIR_MUL || f->v[av->a].op == AIR_ADD))
            is_addr[av->a - b->start] = 1;
          if (av->b >= b->start && av->b < b->end &&
              (f->v[av->b].op == AIR_SHL || f->v[av->b].op == AIR_MUL || f->v[av->b].op == AIR_ADD))
            is_addr[av->b - b->start] = 1;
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

/* Pairwise legality check using air_aa_access_disjoint(). Any pair where at
 * least one access is a store and they are not the exact same (root, width)
 * is checked via air_aa_access_disjoint(); unproven pairs are queued for the
 * runtime overlap guard. */
static int air_vp_check_legality(const AirFunction *f, AirVpPlan *p) {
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
      /* Ask the shared AirAA disjointness query! */
      if (air_aa_access_disjoint(&wi->aa, &oj->aa)) {
        p->aa_elided++;
        continue;
      }
      if (p->nrt_checks >= AIR_VP_MAX_RT_CHECKS) return 0;
      p->rt_checks[p->nrt_checks++] = (AirVpRtCheck){i, j};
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

  /* Lower then-arm values into temps (never writing dst until blend). */
  AirVpLowerCtx tctx = {
    .f = f, .facts = facts, .have_aa = have_aa, .p = p,
    .blk = p->then_blk, .blk_start = tb->start,
    .in_cond_arm = 1, .nuncond_bases = nuncond
  };
  memcpy(tctx.uncond_bases, uncond_bases, nuncond * sizeof(unsigned));
  unsigned t_base[4];
  AirVpOpnd t_val[4];
  int t_zero[4], t_matched[4] = {0};
  for (unsigned j = 0; j < nt; ++j) {
    const AirValue *st = &f->v[t_stores[j]];
    if (!air_vp_address(f, st->a, p->index, store_w, p, &t_base[j])) return 0;
    uint64_t imm;
    t_zero[j] = air_cv_const(f, st->b, &imm) && imm == 0;
    if (!t_zero[j]) {
      if (!air_vp_lower_expr(&tctx, st->b, store_w, (AirVpOpnd){0}, &t_val[j], 0))
        return 0;
    } else {
      t_val[j] = (AirVpOpnd){0};
    }
  }

  /* Lower else-arm values into temps (if 2-sided). */
  unsigned e_base[4];
  AirVpOpnd e_val[4];
  int e_zero[4], e_matched[4] = {0};
  if (p->has_if_conv == 2) {
    const AirBlock *eb = &f->block[p->else_blk];
    AirVpLowerCtx ectx = {
      .f = f, .facts = facts, .have_aa = have_aa, .p = p,
      .blk = p->else_blk, .blk_start = eb->start,
      .in_cond_arm = 1, .nuncond_bases = nuncond
    };
    memcpy(ectx.uncond_bases, uncond_bases, nuncond * sizeof(unsigned));
    for (unsigned j = 0; j < ne; ++j) {
      const AirValue *st = &f->v[e_stores[j]];
      if (!air_vp_address(f, st->a, p->index, store_w, p, &e_base[j])) return 0;
      uint64_t imm;
      e_zero[j] = air_cv_const(f, st->b, &imm) && imm == 0;
      if (!e_zero[j]) {
        if (!air_vp_lower_expr(&ectx, st->b, store_w, (AirVpOpnd){0}, &e_val[j], 0))
          return 0;
      } else {
        e_val[j] = (AirVpOpnd){0};
      }
    }
  }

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

/* Build recipes for a straight-line loop body (multi-statement maps, fills,
 * mixed-width conversions, reductions, any/all masks, early-exit search). */
static int air_vp_build_straight(const AirFunction *f, const AirAaFacts *facts,
                                 int have_aa, AirVpPlan *p) {
  const AirBlock *b = &f->block[p->body];
  unsigned loads[16], stores[8], sets[16];
  unsigned nloads = 0, nstores = 0, nsets = 0;

  for (unsigned i = b->start; i < b->end; ++i) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_LOAD) {
      if (nloads == 16) return 0;
      loads[nloads++] = i;
    } else if (v->op == AIR_STORE) {
      if (nstores == 8) return 0;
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
    int exit_false = (p->members & air_cfg_bit(b->target)) != 0;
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
          .search_flip = flip}))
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
      if (air_int_width(f->vars[acc_slot].type) != 64) return 0;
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

    /* any/all mask reduction: acc = acc OR/AND (a[i] EQ/NE k). */
    {
      const AirValue *raw = &f->v[air_cv_core(f, f->v[acc_set].a)];
      if ((raw->op == AIR_OR || raw->op == AIR_AND) && width != 8) {
        unsigned cid = UINT_MAX;
        if (air_cv_core(f, raw->a) == acc_read) cid = raw->b;
        else if (air_cv_core(f, raw->b) == acc_read) cid = raw->a;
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
                    .acc_slot = acc_slot}))
                return 0;
              return air_vp_check_legality(f, p);
            }
          }
        }
      }
    }

    /* Direct reduction: XOR / ADD / MIN / MAX. */
    const AirValue *x = &f->v[f->v[acc_set].a];
    int lane = -1, widen_sum = 0, red_signed = 0;
    if (x->op == AIR_XOR || x->op == AIR_ADD) {
      if (!((x->a == loads[0] && x->b == acc_read) ||
            (x->b == loads[0] && x->a == acc_read))) return 0;
      lane = x->op == AIR_ADD ? AIR_LANE_ADD : AIR_LANE_XOR;
      if (x->op == AIR_ADD && width != 8) {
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
      .is_signed = red_signed, .widen_sum = widen_sum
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
  unsigned real_stores = 0;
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
    unsigned sw = (unsigned)v->aux;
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
    real_stores++;
    unsigned dst_base;
    if (!air_vp_address(f, v->a, p->index, sw, p, &dst_base)) return 0;
    unsigned dst_ai = air_vp_add_access(p, f, facts, have_aa, dst_base, sw,
                                        0, 1, 0, i);
    if (dst_ai == UINT_MAX) return 0;
    AirVpOpnd dst = {AIR_VPO_MEM, dst_ai};

    /* Check if the stored expression can write directly into `dst` (safe when
     * no later store or expression reuses this SSA value as a temp). */
    unsigned val_id = air_vp_resolve_local(&ctx, v->b);
    unsigned val_uses = 0;
    for (unsigned u = i + 1; u < b->end; ++u) {
      const AirValue *uv = &f->v[u];
      int ar = air_arity(uv->op);
      if ((ar >= 1 && uv->a == val_id) || (ar >= 2 && uv->b == val_id) ||
          (ar == 3 && uv->c == val_id))
        val_uses++;
    }
    AirVpOpnd pref = val_uses == 0 ? dst : (AirVpOpnd){0};
    AirVpOpnd res;
    if (!air_vp_lower_expr(&ctx, val_id, sw, pref, &res, 0)) return 0;

    if (res.kind == AIR_VPO_BCAST) {
      if (!air_vp_emit_recipe(p, (AirVpRecipe){
            .kind = AIR_VPR_FILL, .dst = dst, .lhs = res,
            .width = sw, .lane = -1, .bit = AIR_VEC_OR}))
        return 0;
    } else if (res.kind == AIR_VPO_MEM && res.idx == dst.idx) {
      /* Already written directly to dst by pref! */
    } else {
      /* Copy from MEM or TEMP to dst. */
      if (!air_vp_emit_recipe(p, (AirVpRecipe){
            .kind = AIR_VPR_COPY, .dst = dst, .lhs = res,
            .width = sw, .lane = -1, .bit = AIR_VEC_OR}))
        return 0;
    }
  }

  return real_stores > 0 && p->nrecipes > 0 && air_vp_check_legality(f, p);
}

/* ---------------------------------------------------------------------------
 * Phase 3: Per-Target Legality, Cost Model & (VF, UF) Selection
 * ------------------------------------------------------------------------- */
static int air_vp_recipe_supported(const AirVpTargetModel *tm,
                                   const AirVpRecipe *r, unsigned vec_bytes) {
  int wide = vec_bytes == 32;
  if (wide && !tm->has_avx2) return 0;

  switch (r->kind) {
  case AIR_VPR_FILL:
  case AIR_VPR_COPY:
    return 1; /* V128_BIN_MEM OR on all targets; V256_LANE_MEM OR on AVX2. */
  case AIR_VPR_MASK:
  case AIR_VPR_SEARCH:
    return tm->has_cmp_mask && r->width < 8;
  case AIR_VPR_CMP:
    if (!tm->has_cmp_mask) return 0;
    if (r->cmp_aux > 9) return 0;
    return 1;
  case AIR_VPR_WIDEN:
    if (!tm->has_lane_ops) return 0;
    if (r->src_width >= r->width) return 0;
    if ((vec_bytes / r->width) * r->src_width < 4) return 0;
    return 1;
  case AIR_VPR_NARROW:
    if (!tm->has_lane_ops) return 0;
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
      return r->width == 4;
    case AIR_LANE_MADDW_LO: case AIR_LANE_MADDW_HI:
      return !wide && r->width == 2;
    case AIR_LANE_MUL:
      return r->width == 2 || (r->width == 4 && tm->has_sse41);
    case AIR_LANE_MIN_U: case AIR_LANE_MAX_U:
      return r->width == 1;
    case AIR_LANE_MIN_S: case AIR_LANE_MAX_S:
      return r->width == 2 || r->width == 4;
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
  case AIR_VPR_FILL:
  case AIR_VPR_COPY:
    return tm->vec_fill;
  case AIR_VPR_WIDEN:
    return wide ? (tm->vec_widen > 2 ? tm->vec_widen - 2 : tm->vec_widen) : tm->vec_widen;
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
    if (r->lane < 0) return tm->vec_bin;
    switch (r->lane) {
    case AIR_LANE_AND: case AIR_LANE_OR: case AIR_LANE_XOR:
      return tm->vec_bin;
    case AIR_LANE_ANDN:
      return tm->vec_andn;
    case AIR_LANE_ADD: case AIR_LANE_SUB:
      return tm->vec_lane;
    case AIR_LANE_MUL:
      return tm->vec_mul;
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
    case AIR_VPR_MASK: per_chunk += 14; break;
    case AIR_VPR_SEARCH: per_chunk += 18; break;
    case AIR_VPR_REDUCE: per_chunk += (p->nreds && (p->reds[0].widen_sum || p->reds[0].madd)) ? 10 : 6; break;
    default: per_chunk += 5; break;
    }
  }
  v += uf * per_chunk + 12;
  /* fold block */
  for (unsigned i = 0; i < p->nreds; ++i)
    v += 16 + 10 * uf * (vec_bytes / 16);
  (void)vf;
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
  if (p->nrecipes >= 4u && max_uf > 2u) max_uf = 2u;
  if (max_uf > 4u) max_uf = 4u;
  unsigned max_val_cap = policy->max_new_values ? policy->max_new_values : AIR_CV_MAX_NEW_VALUES;
  if (rem_func_budget && rem_func_budget < max_val_cap) max_val_cap = rem_func_budget;

  unsigned widths[2] = {16u, 32u};
  unsigned nwidths = tm->max_vec_bytes >= 32u ? 2u : 1u;
  unsigned ufs[3] = {1u, 2u, 4u};

  int found = 0;
  uint64_t best_score = UINT64_MAX;
  unsigned best_vb = 16, best_uf = 1, best_min_trip = 0, best_est = 0;
  uint64_t best_sc = 0, best_vc = 0;

  for (unsigned wi = 0; wi < nwidths; ++wi) {
    unsigned vb = widths[wi];
    unsigned vf = vb / p->max_width;
    if (vf < 2u) continue;
    /* Check all recipes are legal at this vector width. */
    int legal = 1;
    unsigned chunk_cost = 0;
    for (unsigned r = 0; r < p->nrecipes; ++r) {
      if (!air_vp_recipe_supported(tm, &p->recipes[r], vb)) { legal = 0; break; }
      chunk_cost += air_vp_recipe_cost(tm, &p->recipes[r], vb);
    }
    if (!legal) continue;

    /* For mixed-width loops, require each access spans a whole byte count >= 1
     * and stays consistent with VF. */
    for (unsigned ui = 0; ui < 3; ++ui) {
      unsigned uf = ufs[ui];
      if (uf > max_uf) continue;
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

      uint64_t N = p->has_const_trip ? p->const_trip : 256u;
      if (p->has_const_trip && (N < step || N < 2u * vf)) continue;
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
  p->vf = best_vb / p->max_width;
  p->uf = best_uf;
  p->step = p->vf * p->uf;
  p->min_trip = best_min_trip;
  p->est_new_values = best_est;
  p->scalar_cost = best_sc;
  p->vec_cost = best_vc;
  p->hreduce = tm->has_hreduce;
  p->sse41 = tm->has_sse41;
  p->max_new_values = max_val_cap;

  /* Lay out private frame scratch (all 16/32-byte aligned offsets from scratch). */
  unsigned off = 0;
  for (unsigned i = 0; i < p->nbcasts; ++i) {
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

static unsigned air_vp_emit_ext(AirFunction *w, unsigned n, unsigned width,
                                unsigned ext_cache[4]) {
  unsigned slot = (unsigned)__builtin_ctz(width);
  if (ext_cache[slot] != UINT_MAX) return ext_cache[slot];
  unsigned wv = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = width});
  ext_cache[slot] = air_vec_emit(w, (AirValue){.op = AIR_MUL, .type = AIR_U64,
                                               .a = n, .b = wv});
  return ext_cache[slot];
}

static void air_vp_emit_guard(AirFunction *w, const AirFunction *f,
                              const AirVpPlan *p, unsigned *fail_out) {
  int forced = 0;
  unsigned n = p->limit_is_const
      ? air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = p->const_trip})
      : air_vp_clone(w, f, p->limit_id, p, 0);
  if (n == UINT_MAX) { n = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}); forced = 1; }
  unsigned fail = UINT_MAX;
#define VP_OR_FAIL(cond) do { \
    unsigned _c = (cond); \
    if (fail == UINT_MAX) fail = _c; \
    else fail = air_vec_emit(w, (AirValue){.op = AIR_OR, .type = AIR_BOOL, \
                                           .a = fail, .b = _c}); \
  } while (0)

  if (p->signed_header)
    VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
        .a = n, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}),
        .aux = AIR_CC_SLT}));

  uint64_t max_count = UINT64_MAX / p->max_width;
  if (p->signed_header && max_count > (uint64_t)INT64_MAX)
    max_count = (uint64_t)INT64_MAX;
  if (p->iv_narrow_sign == 1 && max_count > (uint64_t)INT32_MAX)
    max_count = (uint64_t)INT32_MAX;
  if (p->iv_narrow_sign == 2 && max_count > (uint64_t)UINT32_MAX)
    max_count = (uint64_t)UINT32_MAX;

  unsigned minv = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                             .imm = p->min_trip});
  VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
      .a = n, .b = minv, .aux = AIR_CC_ULT}));
  unsigned maxn = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                             .imm = max_count});
  VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
      .a = n, .b = maxn, .aux = AIR_CC_UGT}));

  unsigned ext_cache[4] = {UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX};
  unsigned maxv = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                             .imm = UINT64_MAX});
  int need_align16 = 0;
  for (unsigned r = 0; r < p->nrecipes; ++r)
    if ((p->recipes[r].lane == AIR_LANE_MIN_S || p->recipes[r].lane == AIR_LANE_MAX_S) &&
        p->recipes[r].width == 4)
      need_align16 = 1;

  /* Address-wrap, NULL (for 1-sided conditional stores), and alignment checks. */
  unsigned checked_base[AIR_VP_MAX_ACCESSES];
  unsigned checked_w[AIR_VP_MAX_ACCESSES];
  unsigned nchecked = 0;
  for (unsigned j = 0; j < p->naccesses; ++j) {
    const AirVpAccess *acc = &p->accesses[j];
    int dup = 0;
    for (unsigned k = 0; k < nchecked; ++k)
      if (checked_w[k] == acc->width && air_vp_same_root(f, checked_base[k], acc->base_id)) {
        dup = 1; break;
      }
    if (dup && !acc->cond_only) continue;
    unsigned base = air_vp_clone(w, f, acc->base_id, p, 0);
    if (base == UINT_MAX) { base = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}); forced = 1; }
    if (!dup) {
      checked_base[nchecked] = acc->base_id;
      checked_w[nchecked] = acc->width;
      nchecked++;
      unsigned ext = air_vp_emit_ext(w, n, acc->width, ext_cache);
      unsigned hi = air_vec_emit(w, (AirValue){.op = AIR_SUB, .type = AIR_U64,
                                               .a = maxv, .b = ext});
      VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
          .a = base, .b = hi, .aux = AIR_CC_UGT}));
      if (need_align16) {
        unsigned low = air_vec_emit(w, (AirValue){.op = AIR_AND, .type = AIR_U64,
            .a = base, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 15})});
        VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
            .a = low, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}),
            .aux = AIR_CC_NE}));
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
   * Exact asymmetric interval overlap: (W - R) < ext_R || (R - W) < ext_W. */
  for (unsigned k = 0; k < p->nrt_checks; ++k) {
    const AirVpAccess *wa = &p->accesses[p->rt_checks[k].write_acc];
    const AirVpAccess *oa = &p->accesses[p->rt_checks[k].other_acc];
    unsigned wv = air_vp_clone(w, f, wa->base_id, p, 0);
    unsigned ov = air_vp_clone(w, f, oa->base_id, p, 0);
    if (wv == UINT_MAX || ov == UINT_MAX) { forced = 1; break; }
    unsigned ext_w = air_vp_emit_ext(w, n, wa->width, ext_cache);
    unsigned ext_o = air_vp_emit_ext(w, n, oa->width, ext_cache);
    unsigned d1 = air_vec_emit(w, (AirValue){.op = AIR_SUB, .type = AIR_U64, .a = wv, .b = ov});
    VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
        .a = d1, .b = ext_o, .aux = AIR_CC_ULT}));
    unsigned d2 = air_vec_emit(w, (AirValue){.op = AIR_SUB, .type = AIR_U64, .a = ov, .b = wv});
    VP_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
        .a = d2, .b = ext_w, .aux = AIR_CC_ULT}));
  }
#undef VP_OR_FAIL
  if (forced) fail = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 1});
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

static int air_vp_emit_init(AirFunction *w, const AirFunction *f,
                            const AirVpPlan *p) {
  /* Initialize broadcasts (including shift counts and unsigned sign-bit biases). */
  for (unsigned i = 0; i < p->nbcasts; ++i) {
    const AirVpBcast *bc = &p->bcasts[i];
    int64_t base_off = p->scratch + bc->scratch_off;
    unsigned val;
    if (bc->val_id == UINT_MAX) {
      uint64_t v = bc->imm_val;
      if (bc->xor_signbit) v ^= UINT64_C(1) << (bc->width * 8 - 1);
      val = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = v});
    } else {
      val = air_vp_clone(w, f, bc->val_id, p, 0);
      if (val == UINT_MAX) return 0;
      if (bc->xor_signbit) {
        unsigned sb = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
            .imm = UINT64_C(1) << (bc->width * 8 - 1)});
        val = air_vec_emit(w, (AirValue){.op = AIR_XOR, .type = AIR_U64, .a = val, .b = sb});
      }
    }
    if (bc->is_shift_count) {
      unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                                                 .imm = (uint64_t)base_off});
      air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
          .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}), .aux = 8});
      air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
                                 .b = val, .aux = (int)bc->width});
    } else if (bc->val_id == UINT_MAX) {
      /* Constant broadcast: pack into 8-byte stores! */
      uint64_t lane_v = bc->imm_val;
      if (bc->xor_signbit) lane_v ^= UINT64_C(1) << (bc->width * 8 - 1);
      uint64_t mask = bc->width == 8 ? ~UINT64_C(0) : (UINT64_C(1) << (bc->width * 8)) - 1;
      lane_v &= mask;
      uint64_t rep = 0;
      for (unsigned k = 0; k < 8; k += bc->width) rep |= lane_v << (k * 8);
      unsigned rv = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = rep});
      for (unsigned off = 0; off < p->vector_bytes; off += 8) {
        unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
            .imm = (uint64_t)(base_off + (int64_t)off)});
        air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
                                   .b = rv, .aux = 8});
      }
    } else {
      unsigned nlanes = p->vector_bytes / bc->width;
      for (unsigned j = 0; j < nlanes; ++j) {
        unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
            .imm = (uint64_t)(base_off + (int64_t)j * bc->width)});
        air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
                                   .b = val, .aux = (int)bc->width});
      }
    }
  }

  /* Initialize reduction accumulators. */
  for (unsigned i = 0; i < p->nreds; ++i) {
    const AirVpRed *rd = &p->reds[i];
    int64_t base_off = p->scratch + rd->scratch_off;
    uint64_t idv = (rd->widen_sum || rd->madd) ? 0u : air_vp_identity(rd->lane, rd->width);
    uint64_t rep = 0;
    unsigned rw = (rd->widen_sum || rd->madd) ? 8u : rd->width;
    for (unsigned k = 0; k < 8; k += rw) rep |= idv << (k * 8);
    unsigned rv = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = rep});
    for (unsigned off = 0; off < rd->bytes_total; off += 8) {
      unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)(base_off + (int64_t)off)});
      air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
                                 .b = rv, .aux = 8});
    }
  }
  return 1;
}

static unsigned air_vp_opnd_addr(AirFunction *w, const AirFunction *f,
                                 const AirVpPlan *p, AirVpOpnd op,
                                 unsigned u, unsigned idx_off[4]) {
  switch (op.kind) {
  case AIR_VPO_MEM: {
    const AirVpAccess *acc = &p->accesses[op.idx];
    unsigned slot = (unsigned)__builtin_ctz(acc->width);
    unsigned off = idx_off[slot];
    if (u) {
      unsigned delta = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
          .imm = (uint64_t)u * p->vf * acc->width});
      off = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = off, .b = delta});
    }
    unsigned base = air_vp_clone(w, f, acc->base_id, p, 0);
    if (base == UINT_MAX) return UINT_MAX;
    return air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = base, .b = off});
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

static int air_cv_lane_of_bit(AirVecBitOp bit) {
  return bit == AIR_VEC_AND ? AIR_LANE_AND :
         bit == AIR_VEC_OR ? AIR_LANE_OR : AIR_LANE_XOR;
}

static unsigned air_vp_emit_chunk(AirFunction *w, const AirFunction *f,
                                  const AirVpPlan *p) {
  unsigned i = air_vec_emit(w, (AirValue){.op = AIR_VGET, .type = AIR_U64,
                                          .imm = p->index});
  /* Precompute scaled index i * width for every access width used. */
  unsigned idx_off[4] = {UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX};
  for (unsigned a = 0; a < p->naccesses; ++a) {
    unsigned slot = (unsigned)__builtin_ctz(p->accesses[a].width);
    if (idx_off[slot] == UINT_MAX)
      idx_off[slot] = air_vp_scaled(w, i, p->accesses[a].width);
  }

  for (unsigned u = 0; u < p->uf; ++u) {
    for (unsigned ri = 0; ri < p->nrecipes; ++ri) {
      const AirVpRecipe *r = &p->recipes[ri];
      switch (r->kind) {
      case AIR_VPR_FILL:
      case AIR_VPR_COPY: {
        unsigned dst = air_vp_opnd_addr(w, f, p, r->dst, u, idx_off);
        unsigned src = air_vp_opnd_addr(w, f, p, r->lhs, u, idx_off);
        if (dst == UINT_MAX || src == UINT_MAX) return UINT_MAX;
        if (p->wide)
          air_vec_emit(w, (AirValue){.op = AIR_V256_LANE_MEM, .type = AIR_U64,
              .a = dst, .b = src, .c = src, .aux = AIR_LANE_OR, .imm = r->width});
        else
          air_vec_emit(w, (AirValue){.op = AIR_V128_BIN_MEM, .type = AIR_U64,
              .a = dst, .b = src, .c = src, .aux = AIR_VEC_OR});
        break;
      }
      case AIR_VPR_BIN: {
        unsigned dst = air_vp_opnd_addr(w, f, p, r->dst, u, idx_off);
        unsigned lhs = air_vp_opnd_addr(w, f, p, r->lhs, u, idx_off);
        unsigned rhs = air_vp_opnd_addr(w, f, p, r->rhs, u, idx_off);
        if (dst == UINT_MAX || lhs == UINT_MAX || rhs == UINT_MAX) return UINT_MAX;
        int lane = r->lane < 0 ? air_cv_lane_of_bit(r->bit) : r->lane;
        if (p->wide)
          air_vec_emit(w, (AirValue){.op = AIR_V256_LANE_MEM, .type = AIR_U64,
              .a = dst, .b = lhs, .c = rhs, .aux = lane, .imm = r->width});
        else if (r->lane < 0)
          air_vec_emit(w, (AirValue){.op = AIR_V128_BIN_MEM, .type = AIR_U64,
              .a = dst, .b = lhs, .c = rhs, .aux = r->bit});
        else
          air_vec_emit(w, (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64,
              .a = dst, .b = lhs, .c = rhs, .aux = r->lane, .imm = r->width});
        break;
      }
      case AIR_VPR_WIDEN:
      case AIR_VPR_NARROW: {
        unsigned dst = air_vp_opnd_addr(w, f, p, r->dst, u, idx_off);
        unsigned src = air_vp_opnd_addr(w, f, p, r->lhs, u, idx_off);
        if (dst == UINT_MAX || src == UINT_MAX) return UINT_MAX;
        uint64_t enc = (uint64_t)r->src_width | ((uint64_t)r->width << 4);
        air_vec_emit(w, (AirValue){.op = p->wide ? AIR_V256_LANE_MEM : AIR_V128_LANE_MEM,
            .type = AIR_U64, .a = dst, .b = src, .c = src,
            .aux = r->lane, .imm = enc});
        break;
      }
      case AIR_VPR_CMP: {
        unsigned dst = air_vp_opnd_addr(w, f, p, r->dst, u, idx_off);
        unsigned lhs = air_vp_opnd_addr(w, f, p, r->lhs, u, idx_off);
        unsigned rhs = air_vp_opnd_addr(w, f, p, r->rhs, u, idx_off);
        if (dst == UINT_MAX || lhs == UINT_MAX || rhs == UINT_MAX) return UINT_MAX;
        air_vec_emit(w, (AirValue){.op = p->wide ? AIR_X64_V256_CMP : AIR_X64_V128_CMP,
            .type = AIR_U64, .a = dst, .b = lhs, .c = rhs, .aux = (int)r->cmp_aux});
        break;
      }
      case AIR_VPR_MASK: {
        unsigned src = air_vp_opnd_addr(w, f, p, r->lhs, u, idx_off);
        unsigned bcast = air_vp_opnd_addr(w, f, p, r->rhs, u, idx_off);
        if (src == UINT_MAX || bcast == UINT_MAX) return UINT_MAX;
        unsigned full = p->wide ? 0xffffffffu : 0xffffu;
        unsigned maskaddr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
            .type = AIR_U64, .imm = (uint64_t)(p->scratch + p->mask_tmp_off +
                                               (int64_t)u * p->vector_bytes)});
        unsigned aux = (unsigned)__builtin_ctz(r->width);
        air_vec_emit(w, (AirValue){.op = p->wide ? AIR_X64_V256_CMP : AIR_X64_V128_CMP,
            .type = AIR_U64, .a = maskaddr, .b = src, .c = bcast, .aux = (int)aux});
        unsigned mm = air_vec_emit(w, (AirValue){
            .op = p->wide ? AIR_X64_V256_MOVEMASK : AIR_X64_V128_MOVEMASK,
            .type = AIR_U64, .a = maskaddr});
        if (r->mask_ne)
          mm = air_vec_emit(w, (AirValue){.op = AIR_XOR, .type = AIR_U64, .a = mm,
              .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = full})});
        unsigned zero = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64});
        unsigned cond = r->mask_any
            ? air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                         .a = mm, .b = zero, .aux = AIR_CC_NE})
            : air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                .a = mm, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                                         .imm = full}), .aux = AIR_CC_EQ});
        unsigned acc = air_vec_emit(w, (AirValue){.op = AIR_VGET, .type = AIR_U64,
                                                  .imm = r->acc_slot});
        unsigned merged = air_vec_emit(w, (AirValue){
            .op = r->mask_any ? AIR_OR : AIR_AND, .type = AIR_U64, .a = acc, .b = cond});
        air_vec_emit(w, (AirValue){.op = AIR_VSET, .type = AIR_U64,
                                   .a = merged, .imm = r->acc_slot});
        break;
      }
      case AIR_VPR_REDUCE: {
        const AirVpRed *rd = &p->reds[r->dst.idx];
        if (rd->madd) {
          unsigned src_a = air_vp_opnd_addr(w, f, p, r->lhs, u, idx_off);
          unsigned src_b = air_vp_opnd_addr(w, f, p, r->rhs, u, idx_off);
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
          unsigned src = air_vp_opnd_addr(w, f, p, r->lhs, u, idx_off);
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
          unsigned src = air_vp_opnd_addr(w, f, p, r->lhs, u, idx_off);
          unsigned acc = air_vp_opnd_addr(w, f, p, r->dst, u, idx_off);
          if (src == UINT_MAX || acc == UINT_MAX) return UINT_MAX;
          if (p->wide) {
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
  unsigned step = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                             .imm = p->step});
  unsigned next = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64,
                                             .a = i, .b = step});
  air_vec_emit(w, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = next,
                             .imm = p->index});
  return next;
}

static unsigned air_vp_emit_search_chunk(AirFunction *w, const AirFunction *f,
                                         const AirVpPlan *p, unsigned *has) {
  const AirVpRecipe *r = &p->recipes[0];
  unsigned i = air_vec_emit(w, (AirValue){.op = AIR_VGET, .type = AIR_U64,
                                          .imm = p->index});
  unsigned idx_off[4] = {UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX};
  unsigned slot = (unsigned)__builtin_ctz(r->width);
  idx_off[slot] = air_vp_scaled(w, i, r->width);
  unsigned src = air_vp_opnd_addr(w, f, p, r->lhs, 0, idx_off);
  unsigned bcast = air_vp_opnd_addr(w, f, p, r->rhs, 0, idx_off);
  if (src == UINT_MAX || bcast == UINT_MAX) return UINT_MAX;
  unsigned maskaddr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
      .imm = (uint64_t)(p->scratch + p->mask_tmp_off)});
  air_vec_emit(w, (AirValue){.op = p->wide ? AIR_X64_V256_CMP : AIR_X64_V128_CMP,
      .type = AIR_U64, .a = maskaddr, .b = src, .c = bcast,
      .aux = (int)__builtin_ctz(r->width)});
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
  unsigned tz = air_vec_emit(w, (AirValue){.op = AIR_X64_CTZ, .type = AIR_U64,
                                           .a = bits, .aux = 8});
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
  air_vec_emit(w, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = chosen,
                             .imm = p->index});
  return next;
}

static void air_vp_emit_fold_one_scalar(AirFunction *w, const AirVpPlan *p,
                                        const AirVpRed *rd) {
  unsigned acc = air_vec_emit(w, (AirValue){.op = AIR_VGET, .type = AIR_U64,
                                            .imm = rd->acc_slot});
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
    unsigned nlanes = (p->vector_bytes / rd->width) * p->uf;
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
  air_vec_emit(w, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = acc,
                             .imm = rd->acc_slot});
}

static void air_vp_emit_fold(AirFunction *w, const AirVpPlan *p) {
  for (unsigned ri = 0; ri < p->nreds; ++ri) {
    const AirVpRed *rd = &p->reds[ri];
    int aligned_mem_ops = (rd->lane == AIR_LANE_MIN_S || rd->lane == AIR_LANE_MAX_S) &&
                          rd->width == 4;
    if (!p->hreduce || rd->madd || aligned_mem_ops) {
      air_vp_emit_fold_one_scalar(w, p, rd);
      continue;
    }
    unsigned acc = air_vec_emit(w, (AirValue){.op = AIR_VGET, .type = AIR_U64,
                                              .imm = rd->acc_slot});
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
    air_vec_emit(w, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = acc,
                               .imm = rd->acc_slot});
  }
}

static int air_vp_emit_vec_blocks(AirFunction *w, const AirFunction *f,
                                  const AirVpPlan *p, unsigned guard,
                                  unsigned scalar_header) {
  unsigned init = guard + 1;
  unsigned vec = init + (p->needs_scratch ? 1 : 0);

  unsigned start = w->nv;
  unsigned fail;
  air_vp_emit_guard(w, f, p, &fail);
  w->block[w->nb++] = (AirBlock){start, w->nv, fail, scalar_header, AIR_JNZ, 0};

  if (p->needs_scratch) {
    start = w->nv;
    if (!air_vp_emit_init(w, f, p)) return 0;
    w->block[w->nb++] = (AirBlock){start, w->nv, 0, vec, AIR_JMP, 0};
  }

  start = w->nv;
  if (p->is_search) {
    unsigned has;
    unsigned next = air_vp_emit_search_chunk(w, f, p, &has);
    if (next == UINT_MAX) return 0;
    w->block[w->nb++] = (AirBlock){start, w->nv, has, scalar_header, AIR_JNZ, 0};
    start = w->nv;
    unsigned j = air_vec_emit(w, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = p->index});
    unsigned n = p->limit_is_const
        ? air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = p->const_trip})
        : air_vp_clone(w, f, p->limit_id, p, 0);
    if (n == UINT_MAX) n = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64});
    unsigned mask = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
        .imm = ~((uint64_t)p->step - 1)});
    unsigned bulk = air_vec_emit(w, (AirValue){.op = AIR_AND, .type = AIR_U64, .a = n, .b = mask});
    unsigned cond = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                               .a = j, .b = bulk, .aux = AIR_CC_ULT});
    w->block[w->nb++] = (AirBlock){start, w->nv, cond, vec, AIR_JNZ, 0};
    if (p->append_mode) {
      /* Fallthrough after cont must reach scalar_header. */
      start = w->nv;
      w->block[w->nb++] = (AirBlock){start, w->nv, 0, scalar_header, AIR_JMP, 0};
    }
  } else {
    unsigned next = air_vp_emit_chunk(w, f, p);
    if (next == UINT_MAX) return 0;
    unsigned n = p->limit_is_const
        ? air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = p->const_trip})
        : air_vp_clone(w, f, p->limit_id, p, 0);
    if (n == UINT_MAX) n = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64});
    unsigned mask = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
        .imm = ~((uint64_t)p->step - 1)});
    unsigned bulk = air_vec_emit(w, (AirValue){.op = AIR_AND, .type = AIR_U64, .a = n, .b = mask});
    unsigned cond = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                               .a = next, .b = bulk, .aux = AIR_CC_ULT});
    w->block[w->nb++] = (AirBlock){start, w->nv, cond, vec, AIR_JNZ, 0};
    if (p->nreds) {
      start = w->nv;
      air_vp_emit_fold(w, p);
      w->block[w->nb++] = (AirBlock){start, w->nv, 0, scalar_header, AIR_JMP, 0};
    } else if (p->append_mode) {
      /* In append mode, the block after `vec` is not `scalar_header`; jump explicitly. */
      start = w->nv;
      w->block[w->nb++] = (AirBlock){start, w->nv, 0, scalar_header, AIR_JMP, 0};
    }
  }
  return 1;
}

static unsigned air_cv_shift(unsigned head, unsigned k, unsigned inserted) {
  return k < head ? k : k + inserted;
}

static int air_vp_execute(const AirFunction *f, AirFunction *w, const AirVpPlan *p) {
  unsigned inserted = 2u + (p->nreds ? 1u : 0u) + (p->is_search ? 1u : 0u) +
                      (p->needs_scratch ? 1u : 0u) +
                      (p->append_mode && !p->nreds ? 1u : 0u);
  if (f->nb + inserted > AIR_CFG_MAX_BLOCKS) return 0;

  *w = *f;
  for (unsigned r = 0; r < p->nrecipes; ++r)
    if (p->recipes[r].lane == AIR_LANE_MUL && p->recipes[r].width == 4 && p->sse41)
      w->target_features |= AIR_FEATURE_SSE4_1;
  w->nv = w->nb = 0;
  w->vcap = f->nv + (p->max_new_values ? p->max_new_values + 256u : AIR_CV_MAX_NEW_VALUES);
  if (w->vcap < f->nv + AIR_CV_MAX_NEW_VALUES) w->vcap = f->nv + AIR_CV_MAX_NEW_VALUES;
  w->bcap = f->nb + inserted;
  w->frame_size = f->frame_size + (p->needs_scratch ? (int)p->scratch_bytes : 0);
  w->block_counts = NULL;
  w->branch_prob = NULL;
  w->v = (AirValue *)malloc(w->vcap * sizeof *w->v);
  w->block = (AirBlock *)malloc(w->bcap * sizeof *w->block);
  if (!w->v || !w->block) goto fail;

  if (p->append_mode) {
    /* Append-mode: every original block and value keeps its exact index so
     * borrowed f->calls/call_args/switches/switch_cases remain valid! */
    unsigned guard = f->nb;
    for (unsigned k = 0; k < f->nb; ++k) {
      const AirBlock *b = &f->block[k];
      for (unsigned i = b->start; i < b->end; ++i)
        w->v[w->nv++] = f->v[i];
      AirBlock out = *b;
      if (k == p->pre) {
        if (out.exit == AIR_NEXT && k + 1 == p->head) {
          out.exit = AIR_JMP;
          out.target = guard;
        } else if ((out.exit == AIR_JMP || out.exit == AIR_JNZ) &&
                   out.target == p->head) {
          out.target = guard;
        } else {
          goto fail;
        }
      }
      w->block[w->nb++] = out;
    }
    if (!air_vp_emit_vec_blocks(w, f, p, guard, p->head)) goto fail;
  } else {
    /* Insert-before-header mode: guard sits at block[p->head]. */
    unsigned scalar_header = p->head + inserted;
    unsigned guard = p->head;
    for (unsigned k = 0; k < f->nb; ++k) {
      if (k == p->head) {
        if (!air_vp_emit_vec_blocks(w, f, p, guard, scalar_header)) goto fail;
      }
      const AirBlock *b = &f->block[k];
      unsigned start = w->nv;
      for (unsigned i = b->start; i < b->end; ++i) {
        AirValue v = f->v[i];
        int arity = air_arity(v.op);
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
      w->block[w->nb++] = out;
    }
  }

  if (w->nb != w->bcap || w->nv > w->vcap || w->nv - f->nv > p->max_new_values)
    goto fail;
  if (air_valid(w)) {
    if (getenv("AIR_CV_TRACE")) {
      const char *shape = p->is_search ? "search" :
                          p->has_if_conv ? "ifconv" :
                          p->nreds ? "reduce" :
                          (p->max_width != p->min_width) ? "mixed" :
                          (p->nrecipes > 1) ? "multi" :
                          (p->recipes[0].kind == AIR_VPR_FILL ? "fill" :
                           p->recipes[0].kind == AIR_VPR_MASK ? "mask" : "map");
      fprintf(stderr,
              "AIR_CV_VEC shape=%s vf=%u uf=%u vb=%u rec=%u rt=%u aa_elided=%u "
              "sc=%llu vc=%llu grow=%u append=%d\n",
              shape, p->vf, p->uf, p->vector_bytes, p->nrecipes, p->nrt_checks,
              p->aa_elided, (unsigned long long)p->scalar_cost,
              (unsigned long long)p->vec_cost, w->nv - f->nv, p->append_mode);
    }
    return 1;
  }
fail:
  free(w->v);
  free(w->block);
  *w = (AirFunction){0};
  return 0;
}

/* ---------------------------------------------------------------------------
 * Top-level multi-loop driver with code-size budget
 * ------------------------------------------------------------------------- */
static int air_cv_try_one(const AirFunction *f, AirFunction *w,
                          AirTarget target, unsigned features,
                          const AirCvPolicy *policy, unsigned rem_func_budget) {
  if (!f || !w || !f->loop_vectorize) return 0;
  if (target != AIR_TARGET_X64_SYSV && target != AIR_TARGET_X64_WIN64 &&
      target != AIR_TARGET_AARCH64 && target != AIR_TARGET_WASM32 &&
      target != AIR_TARGET_WASM64) return 0;
  if (f->nb < 4 || f->nb > AIR_CFG_MAX_BLOCKS || f->nv > AIR_CV_MAX_FUNCTION ||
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

  AirCfg cfg;
  uint64_t pred[AIR_CFG_MAX_BLOCKS] = {0};
  if (!air_cfg_analyze_predecessors(f, &cfg, pred)) return 0;

  AirVpTargetModel tm = air_vp_target_model(target, features);
  AirAaFacts aa_facts;
  int have_aa = air_aa_facts_build(f, &aa_facts);
  int need_append = f->ncalls != 0 || f->nswitches != 0;

  /* Plan every legal, profitable loop in the function and pick the highest
   * benefit-per-code-size candidate that fits the remaining budget. */
  AirVpPlan best = {0};
  int have_best = 0;
  uint64_t best_rank = 0;

  for (unsigned h = 1; h < f->nb; ++h) {
    AirVpPlan p;
    if (!air_vp_match_cfg(f, &cfg, pred, h, &p)) continue;
    int use_append = need_append;
    if (use_append) {
      const AirBlock *pb = &f->block[p.pre];
      /* Append mode cannot redirect a JNZ fallthrough edge without rewriting pre. */
      if (pb->exit == AIR_JNZ && pb->target != p.head) continue;
      if (pb->exit != AIR_NEXT && pb->exit != AIR_JMP && pb->exit != AIR_JNZ) continue;
    }
    int ok = p.has_if_conv ? air_vp_build_if_conv(f, &aa_facts, have_aa, &p)
                           : air_vp_build_straight(f, &aa_facts, have_aa, &p);
    if (!ok) continue;
    p.scalar_iter_cost = air_vp_estimate_scalar_cost(f, &p, &tm);
    if (!air_vp_select_vf_uf(&p, &tm, policy, rem_func_budget)) continue;
    p.append_mode = use_append;
    if (p.needs_scratch) p.scratch = -(int64_t)(f->frame_size + (int)p.scratch_bytes);

    uint64_t gain = p.scalar_cost > p.vec_cost ? p.scalar_cost - p.vec_cost : 0;
    uint64_t rank = (gain * 1024u) / (p.est_new_values ? p.est_new_values : 1u);
    if (!have_best || rank > best_rank) {
      have_best = 1;
      best_rank = rank;
      best = p;
    }
  }

  if (have_aa) air_aa_facts_dispose(&aa_facts);
  if (!have_best) return 0;
  return air_vp_execute(f, w, &best);
}

static inline int air_vectorize_counted_loop_policy(const AirFunction *f,
                                                    AirFunction *w,
                                                    AirTarget target,
                                                    unsigned features,
                                                    const AirCvPolicy *policy) {
  AirFunction cur = *f;
  int owned = 0;
  unsigned budget = policy->max_loops ? policy->max_loops : 1;
  unsigned total = 0;
  for (unsigned round = 0; round < budget; ++round) {
    unsigned rem = policy->max_total_values
        ? (total < policy->max_total_values ? policy->max_total_values - total : 0u)
        : 0u;
    if (policy->max_total_values && !rem) break;
    AirFunction next;
    if (!air_cv_try_one(&cur, &next, target, features, policy, rem)) break;
    unsigned grew = next.nv > cur.nv ? next.nv - cur.nv : 0;
    if (owned) { free(cur.v); free(cur.block); }
    cur = next;
    owned = 1;
    total += grew;
    if (policy->max_total_values && total >= policy->max_total_values) break;
  }
  if (!owned) return 0;
  *w = cur;
  return 1;
}

/* Target features for a given compilation. JIT uses the host probe; AOT
 * uses the configured target and -march selection, never the build host. */
static inline unsigned air_cv_target_features(const AirFunction *f,
                                              AirTarget target) {
  if (target == AIR_TARGET_WASM32 || target == AIR_TARGET_WASM64)
    return AIR_CPU_SIMD128;
  if (!f->is_aot) return air_cpu_features();
  if (target == AIR_TARGET_AARCH64) return AIR_CPU_ASIMD;
  unsigned features = AIR_CPU_SSE2;
  if (f->march_explicit) {
    if (f->target_features & AIR_FEATURE_SSE4_1) features |= AIR_CPU_SSE4_1;
    if (f->target_features & AIR_FEATURE_AVX2) features |= AIR_CPU_AVX | AIR_CPU_AVX2;
  }
  return features;
}

static inline int air_vectorize_counted_loop_features(const AirFunction *f,
                                                      AirFunction *w,
                                                      AirTarget target,
                                                      unsigned features) {
  AirCvPolicy policy = {AIR_CV_UNROLL, AIR_CV_MAX_NEW_VALUES, 4, 8192};
  return air_vectorize_counted_loop_policy(f, w, target, features, &policy);
}

static inline int air_vectorize_counted_loop(const AirFunction *f, AirFunction *w,
                                             AirTarget target) {
  unsigned features = air_cv_target_features(f, target);
  AirCvPolicy policy = {
    f->loop_vectorize_unroll ? f->loop_vectorize_unroll : AIR_CV_UNROLL,
    f->loop_vectorize_max_values ? f->loop_vectorize_max_values : AIR_CV_MAX_NEW_VALUES,
    f->loop_vectorize_max_loops ? f->loop_vectorize_max_loops : 4,
    f->loop_vectorize_max_total ? f->loop_vectorize_max_total : 8192
  };
  return air_vectorize_counted_loop_policy(f, w, target, features, &policy);
}
