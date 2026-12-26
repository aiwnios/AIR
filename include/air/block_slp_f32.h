/* Multi-arch 4-lane F32 (16-byte v128) store-rooted SLP vectorizer.
 *
 * Targets x86-64 (SSE2/AVX), AArch64 (NEON), and Wasm32/64 (SIMD128) via
 * target-independent AIR_V128_LANE_MEM ops (SPLAT, FMUL, FADD, FSUB).
 *
 * Unlike slp.c's leaf-only frame-to-frame pass, this pass runs on arbitrary
 * functions (including large multi-block functions with calls in other blocks)
 * and leverages air_aa_facts_build() / air_aa_access_disjoint() for alias
 * proofs:
 *   Pattern 1 (in-place, zero guard): 4 F32 stores to a non-escaping frame
 *     array computing dst[0..3] (+)= p0[0..3]*s0 (+/-) p1[0..3]*s1
 *     (e.g. minimp3 mp3d_synth S0/S1/S2).
 *   Pattern 2 (disjoint in-place, or 1-insn overlap-guarded split): 4 F32
 *     stores computing dst[0..3] += src[0..3] * coeff
 *     (e.g. stb_image_resize RGBA case-4 horizontal/vertical loops). */
#pragma once

#include "block_aa.h"
#include "block_ir.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  int is_frame;
  unsigned base_key; /* SSA id, or (0x80000000u | vget_slot) */
  unsigned idx_key;  /* UINT_MAX if no index, else normalized index key */
  int64_t off;       /* byte offset */
} AirSlpF32Addr;

static inline unsigned air_slp_f32_key(const AirFunction *f, unsigned id) {
  for (unsigned d = 0; d < 4; d++) {
    const AirValue *v = &f->v[id];
    if (v->op == AIR_COPY || v->op == AIR_SEXT || v->op == AIR_ZEXT) {
      id = v->a;
      continue;
    }
    break;
  }
  if (f->v[id].op == AIR_VGET) return 0x80000000u | (unsigned)f->v[id].imm;
  if (f->v[id].op == AIR_LOAD) {
    int64_t home = 0;
    if (air_aa_frame_offset(f, f->v[id].a, &home))
      return 0x40000000u | ((unsigned)home & 0x3fffffffu);
  }
  return id;
}

/* Decompose a pointer address into (base_key, idx_key, byte_off) so
 * base + (sext32(idx + j) << 2) and base + 4*j both yield consecutive
 * byte offsets 0, 4, 8, 12 with identical (base_key, idx_key). */
static int air_slp_f32_addr(const AirFunction *f, const AirBlock *b,
                            unsigned id, unsigned depth, AirSlpF32Addr *out) {
  if (depth > 5 || id < b->start || id >= b->end) return 0;
  const AirValue *v = &f->v[id];
  if (v->op == AIR_COPY)
    return air_slp_f32_addr(f, b, v->a, depth + 1, out);
  if (v->op == AIR_FRAME_ADDR) {
    *out = (AirSlpF32Addr){1, 0, UINT_MAX, (int64_t)v->imm};
    return 1;
  }
  if (v->op == AIR_ADD || v->op == AIR_SUB) {
    unsigned a = v->a, rhs = v->b;
    if (rhs >= b->start && rhs < b->end && f->v[rhs].op == AIR_IMM) {
      if (!air_slp_f32_addr(f, b, a, depth + 1, out)) return 0;
      int64_t k = (int64_t)f->v[rhs].imm;
      out->off += (v->op == AIR_ADD) ? k : -k;
      return 1;
    }
    if (v->op == AIR_ADD && a >= b->start && a < b->end && f->v[a].op == AIR_IMM) {
      if (!air_slp_f32_addr(f, b, rhs, depth + 1, out)) return 0;
      out->off += (int64_t)f->v[a].imm;
      return 1;
    }
    if (v->op == AIR_ADD) {
      /* Check base + (scaled_idx << {2,3}) or (scaled_idx * {4,8}) + base. */
      for (int swap = 0; swap < 2; swap++) {
        unsigned base_id = swap ? rhs : a;
        unsigned sh_id = swap ? a : rhs;
        if (sh_id < b->start || sh_id >= b->end) continue;
        const AirValue *sh = &f->v[sh_id];
        int64_t scale = 0;
        if (sh->op == AIR_SHL && sh->b >= b->start && sh->b < b->end &&
            f->v[sh->b].op == AIR_IMM && (f->v[sh->b].imm == 2 || f->v[sh->b].imm == 3))
          scale = (int64_t)1 << f->v[sh->b].imm;
        else if (sh->op == AIR_MUL && sh->b >= b->start && sh->b < b->end &&
                 f->v[sh->b].op == AIR_IMM && (f->v[sh->b].imm == 4 || f->v[sh->b].imm == 8))
          scale = (int64_t)f->v[sh->b].imm;
        if (scale) {
          unsigned inner = sh->a;
          while (inner >= b->start && inner < b->end &&
                 (f->v[inner].op == AIR_COPY || f->v[inner].op == AIR_SEXT ||
                  f->v[inner].op == AIR_ZEXT))
            inner = f->v[inner].a;
          if (inner >= b->start && inner < b->end && f->v[inner].op == AIR_IMM) {
            AirSlpF32Addr base_a;
            if (!air_slp_f32_addr(f, b, base_id, depth + 1, &base_a)) continue;
            base_a.off += (int64_t)f->v[inner].imm * scale;
            *out = base_a;
            return 1;
          }
          int64_t elem_off = 0;
          if (inner >= b->start && inner < b->end && f->v[inner].op == AIR_ADD) {
            unsigned ia = f->v[inner].a, ib = f->v[inner].b;
            if (ib >= b->start && ib < b->end && f->v[ib].op == AIR_IMM) {
              elem_off = (int64_t)f->v[ib].imm;
              inner = ia;
            } else if (ia >= b->start && ia < b->end && f->v[ia].op == AIR_IMM) {
              elem_off = (int64_t)f->v[ia].imm;
              inner = ib;
            }
          }
          AirSlpF32Addr base_a;
          if (!air_slp_f32_addr(f, b, base_id, depth + 1, &base_a)) continue;
          if (base_a.idx_key != UINT_MAX) continue;
          base_a.idx_key = air_slp_f32_key(f, inner);
          base_a.off += elem_off * scale;
          *out = base_a;
          return 1;
        }
      }
    }
  }
  *out = (AirSlpF32Addr){0, air_slp_f32_key(f, id), UINT_MAX, 0};
  return 1;
}

static inline int air_slp_f32_addr_step(const AirSlpF32Addr *a0,
                                        const AirSlpF32Addr *aj, int64_t delta) {
  return a0->is_frame == aj->is_frame && a0->base_key == aj->base_key &&
         a0->idx_key == aj->idx_key && aj->off == a0->off + delta;
}

/* Normalize a scalar F32 operand for broadcast matching: same SSA id, same
 * VGET slot, or same LOAD address (checked for no intervening store). */
static int air_slp_f32_same_scalar(const AirFunction *f, const AirBlock *b,
                                   unsigned a, unsigned c) {
  if (a == c) return 1;
  if (a < b->start || a >= b->end || c < b->start || c >= b->end) return 0;
  const AirValue *va = &f->v[a], *vc = &f->v[c];
  if (va->op == AIR_VGET && vc->op == AIR_VGET && va->imm == vc->imm) return 1;
  if (va->op == AIR_LOAD && vc->op == AIR_LOAD && va->aux == vc->aux) {
    AirSlpF32Addr aa, ac;
    if (air_slp_f32_addr(f, b, va->a, 0, &aa) &&
        air_slp_f32_addr(f, b, vc->a, 0, &ac) &&
        air_slp_f32_addr_step(&aa, &ac, 0))
      return 1;
  }
  return 0;
}

static int air_slp_f32_is_load(const AirFunction *f, const AirBlock *b, unsigned id) {
  return id >= b->start && id < b->end && f->v[id].op == AIR_LOAD &&
         f->v[id].type == AIR_F32 && f->v[id].aux == (32 | 4);
}

/* Match a*s where one operand is a scalar F32 load and the other is a scalar F32. */
static int air_slp_f32_match_mul(const AirFunction *f, const AirBlock *b,
                                 unsigned id, unsigned *ld_out, unsigned *s_out,
                                 AirSlpF32Addr *addr_out) {
  if (id < b->start || id >= b->end) return 0;
  const AirValue *v = &f->v[id];
  if (v->op != AIR_FMUL || v->type != AIR_F32) return 0;
  if (air_slp_f32_is_load(f, b, v->a) &&
      air_slp_f32_addr(f, b, f->v[v->a].a, 0, addr_out)) {
    *ld_out = v->a; *s_out = v->b; return 1;
  }
  if (air_slp_f32_is_load(f, b, v->b) &&
      air_slp_f32_addr(f, b, f->v[v->b].a, 0, addr_out)) {
    *ld_out = v->b; *s_out = v->a; return 1;
  }
  return 0;
}

/* Pattern 1 lane: dst[j] (+)= p0[j]*s0 (+/-) p1[j]*s1 */
typedef struct {
  unsigned store, top, acc_ld, combine;
  unsigned mul0, ld0, s0;
  unsigned mul1, ld1, s1;
  int accum;    /* 1 if dst[j] += (...) */
  int is_sub;   /* 1 if p0*s0 - p1*s1, 0 if + */
  AirSlpF32Addr dst, a0, a1;
} AirSlpDualLane;

static int air_slp_match_dual_lane(const AirFunction *f, const AirBlock *b,
                                   const uint8_t *uses, unsigned st_id,
                                   AirSlpDualLane *L) {
  const AirValue *st = &f->v[st_id];
  if (st->op != AIR_STORE || st->aux != (32 | 4) || uses[st_id]) return 0;
  AirSlpF32Addr dst_a;
  if (!air_slp_f32_addr(f, b, st->a, 0, &dst_a) || !dst_a.is_frame) return 0;
  unsigned rhs = st->b;
  if (rhs < b->start || rhs >= b->end || uses[rhs] != 1) return 0;
  const AirValue *rv = &f->v[rhs];
  if (rv->type != AIR_F32) return 0;
  int accum = 0;
  unsigned acc_ld = UINT_MAX, comb = rhs;
  if (rv->op == AIR_FADD) {
    /* Check if one arm is LOAD(dst[j]) -> accum = 1. */
    AirSlpF32Addr la;
    if (air_slp_f32_is_load(f, b, rv->a) && uses[rv->a] == 1 &&
        air_slp_f32_addr(f, b, f->v[rv->a].a, 0, &la) &&
        air_slp_f32_addr_step(&dst_a, &la, 0)) {
      accum = 1; acc_ld = rv->a; comb = rv->b;
    } else if (air_slp_f32_is_load(f, b, rv->b) && uses[rv->b] == 1 &&
               air_slp_f32_addr(f, b, f->v[rv->b].a, 0, &la) &&
               air_slp_f32_addr_step(&dst_a, &la, 0)) {
      accum = 1; acc_ld = rv->b; comb = rv->a;
    }
  }
  if (comb < b->start || comb >= b->end || uses[comb] != 1) return 0;
  const AirValue *cv = &f->v[comb];
  if ((cv->op != AIR_FADD && cv->op != AIR_FSUB) || cv->type != AIR_F32) return 0;
  if (uses[cv->a] != 1 || uses[cv->b] != 1) return 0;
  AirSlpF32Addr a0, a1;
  unsigned ld0, s0, ld1, s1;
  if (!air_slp_f32_match_mul(f, b, cv->a, &ld0, &s0, &a0) ||
      !air_slp_f32_match_mul(f, b, cv->b, &ld1, &s1, &a1))
    return 0;
  if (uses[ld0] != 1 || uses[ld1] != 1) return 0;
  *L = (AirSlpDualLane){
      .store = st_id, .top = rhs, .acc_ld = acc_ld, .combine = comb,
      .mul0 = cv->a, .ld0 = ld0, .s0 = s0,
      .mul1 = cv->b, .ld1 = ld1, .s1 = s1,
      .accum = accum, .is_sub = cv->op == AIR_FSUB,
      .dst = dst_a, .a0 = a0, .a1 = a1};
  return 1;
}

/* Pattern 2 lane: dst[j] += src[j] * coeff */
typedef struct {
  unsigned store, add, dst_ld, mul, src_ld, coeff;
  AirSlpF32Addr dst, src;
} AirSlpFmaLane;

static int air_slp_match_fma_lane(const AirFunction *f, const AirBlock *b,
                                  const uint8_t *uses, unsigned st_id,
                                  AirSlpFmaLane *L) {
  const AirValue *st = &f->v[st_id];
  if (st->op != AIR_STORE || st->aux != (32 | 4) || uses[st_id]) return 0;
  AirSlpF32Addr dst_a;
  if (!air_slp_f32_addr(f, b, st->a, 0, &dst_a)) return 0;
  unsigned add_id = st->b;
  if (add_id < b->start || add_id >= b->end || uses[add_id] != 1) return 0;
  const AirValue *av = &f->v[add_id];
  if (av->op != AIR_FADD || av->type != AIR_F32) return 0;
  unsigned dst_ld = UINT_MAX, mul_id = UINT_MAX;
  AirSlpF32Addr la;
  if (air_slp_f32_is_load(f, b, av->a) && uses[av->a] == 1 &&
      air_slp_f32_addr(f, b, f->v[av->a].a, 0, &la) &&
      air_slp_f32_addr_step(&dst_a, &la, 0)) {
    dst_ld = av->a; mul_id = av->b;
  } else if (air_slp_f32_is_load(f, b, av->b) && uses[av->b] == 1 &&
             air_slp_f32_addr(f, b, f->v[av->b].a, 0, &la) &&
             air_slp_f32_addr_step(&dst_a, &la, 0)) {
    dst_ld = av->b; mul_id = av->a;
  } else {
    return 0;
  }
  if (mul_id < b->start || mul_id >= b->end || uses[mul_id] != 1) return 0;
  unsigned src_ld = UINT_MAX, coeff = UINT_MAX;
  AirSlpF32Addr src_a;
  if (!air_slp_f32_match_mul(f, b, mul_id, &src_ld, &coeff, &src_a)) return 0;
  if (uses[src_ld] != 1) return 0;
  *L = (AirSlpFmaLane){.store = st_id, .add = add_id, .dst_ld = dst_ld,
                       .mul = mul_id, .src_ld = src_ld, .coeff = coeff,
                       .dst = dst_a, .src = src_a};
  return 1;
}

/* Check that no store/call/barrier in [lo..hi] aliases a frame range [off, off+16)
 * or mutates any VGET slot used by the matched lanes. */
static int air_slp_f32_span_safe(const AirFunction *f, const AirAaFacts *fa,
                                 unsigned lo, unsigned hi, const uint8_t *dead,
                                 const AirAaAccess *dst_acc, int allow_disjoint_stores) {
  for (unsigned i = lo; i <= hi; i++) {
    if (dead[i - lo]) continue;
    AirOp op = f->v[i].op;
    if (op == AIR_CALL || op == AIR_RAW_ASM || op == AIR_ATOMIC_RMW ||
        op == AIR_ATOMIC_CAS || op == AIR_BITOP || op == AIR_STACK_ALLOC ||
        op == AIR_STACK_RESTORE || op == AIR_BOUNDS_CHECK ||
        op == AIR_MEMCPY_SMALL || op == AIR_MEMSET_SMALL ||
        op == AIR_V128_BIN_MEM || op == AIR_V128_LANE_MEM ||
        op == AIR_VSET)
      return 0;
    if (op == AIR_STORE) {
      if (!allow_disjoint_stores) return 0;
      AirAaAccess sa;
      if (!air_aa_access(fa, f, i, &sa) || !air_aa_access_disjoint(dst_acc, &sa))
        return 0;
    }
  }
  return 1;
}

/* Count intra-block uses of each value ID in block b. */
static void air_slp_f32_block_uses(const AirFunction *f, const AirBlock *b,
                                   uint8_t *uses) {
  memset(uses + b->start, 0, b->end - b->start);
  for (unsigned i = b->start; i < b->end; i++) {
    const AirValue *v = &f->v[i];
    int ar = air_arity(v->op);
    if (ar >= 1 && v->a >= b->start && v->a < b->end && uses[v->a] < 2) uses[v->a]++;
    if (ar >= 2 && v->b >= b->start && v->b < b->end && uses[v->b] < 2) uses[v->b]++;
    if (ar >= 3 && v->c >= b->start && v->c < b->end && uses[v->c] < 2) uses[v->c]++;
    if (v->op == AIR_CALL && f->calls && f->call_args) {
      const AirCall *c = &f->calls[v->aux];
      for (unsigned j = 0; j < c->nargs; j++) {
        unsigned a = f->call_args[c->arg_start + j].val;
        if (a >= b->start && a < b->end && uses[a] < 2) uses[a]++;
      }
    }
  }
  if (air_exit_has_value(b->exit) && b->result >= b->start && b->result < b->end &&
      uses[b->result] < 2)
    uses[b->result]++;
}

static int air_slp_f32_grow_v(AirFunction *w, unsigned add) {
  if (w->nv + add <= w->vcap) return 1;
  unsigned nc = w->vcap ? w->vcap * 2u : 256u;
  while (nc < w->nv + add) nc *= 2u;
  if (nc > AIR_MAX_VALUES) nc = AIR_MAX_VALUES;
  if (w->nv + add > nc) return 0;
  AirValue *p = (AirValue *)realloc(w->v, (size_t)nc * sizeof *p);
  if (!p) return 0;
  w->v = p;
  w->vcap = nc;
  return 1;
}

static int air_slp_f32_grow_b(AirFunction *w, unsigned add) {
  if (w->nb + add <= w->bcap) return 1;
  unsigned nc = w->bcap ? w->bcap * 2u : 32u;
  while (nc < w->nb + add) nc *= 2u;
  if (nc > AIR_MAX_BLOCKS) nc = AIR_MAX_BLOCKS;
  if (w->nb + add > nc) return 0;
  AirBlock *p = (AirBlock *)realloc(w->block, (size_t)nc * sizeof *p);
  if (!p) return 0;
  w->block = p;
  w->bcap = nc;
  return 1;
}

/* Clone pure value def-chain of `id` from block `b` into `w->v[w->nv..]`
 * using `map[id - b->start]` to preserve DAG sharing. */
static unsigned air_slp_f32_clone_val(AirFunction *w, const AirValue *orig_v,
                                      const AirBlock *b, unsigned id,
                                      unsigned *map, unsigned depth) {
  if (depth > 12 || id < b->start || id >= b->end) return UINT_MAX;
  unsigned rel = id - b->start;
  if (map[rel] != UINT_MAX) return map[rel];
  const AirValue *v = &orig_v[id];
  switch (v->op) {
  case AIR_IMM: case AIR_VGET: case AIR_FRAME_ADDR: case AIR_ARG:
  case AIR_DATA_ADDR: case AIR_COPY: case AIR_SEXT: case AIR_ZEXT:
  case AIR_NEG: case AIR_BNOT: case AIR_ADD: case AIR_SUB: case AIR_MUL:
  case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SHL: case AIR_SHR:
  case AIR_SAR: case AIR_LOAD:
    break;
  default:
    return UINT_MAX;
  }
  AirValue out = *v;
  int ar = air_arity(v->op);
  if (ar >= 1) {
    out.a = air_slp_f32_clone_val(w, orig_v, b, v->a, map, depth + 1);
    if (out.a == UINT_MAX) return UINT_MAX;
  }
  if (ar >= 2) {
    out.b = air_slp_f32_clone_val(w, orig_v, b, v->b, map, depth + 1);
    if (out.b == UINT_MAX) return UINT_MAX;
  }
  if (ar >= 3) {
    out.c = air_slp_f32_clone_val(w, orig_v, b, v->c, map, depth + 1);
    if (out.c == UINT_MAX) return UINT_MAX;
  }
  if (!air_slp_f32_grow_v(w, 1)) return UINT_MAX;
  unsigned nid = w->nv++;
  w->v[nid] = out;
  map[rel] = nid;
  return nid;
}

/* Attempt to pack 4-lane F32 mul-add/sub groups in-place (zero value/block
 * index shifts, so call_args and all CFG edges remain 100% intact).
 * For pointer-to-pointer Pattern 2 where AA cannot prove disjointness, appends
 * a 1-instruction overlap guard + SIMD block + scalar fallback block at the
 * end of w (still keeping 0..f->nv-1 and 0..f->nb-1 unshifted). */
static int air_slp_f32_pack(const AirFunction *f, AirFunction *w, AirTarget target) {
  int is_x64 = target == AIR_TARGET_X64_SYSV || target == AIR_TARGET_X64_WIN64;
  /* Register-SSA AIR_V128 values currently bypass x64 global/graph regalloc
   * (x64_layout.h falls back to block-local RA so 128-bit spills get 16B slots).
   * Only emit RR chains on small functions (nb <= 6) or when global/graph RA is
   * disabled; larger multi-block C functions keep global RA + FMA_ACCUM_MEM. */
  int rr_ok = is_x64 &&
      (!(f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_GRAPH_REGALLOC)) ||
       f->nb <= 6);
  int is_arm64 = target == AIR_TARGET_AARCH64;
  int is_wasm = target == AIR_TARGET_WASM32 || target == AIR_TARGET_WASM64;
  /* Strict-IEEE mul-then-add (imm=1 on AIR_V128_FMA_ACCUM_MEM) works on all
   * x86-64 SSE2/AVX2 and AArch64 NEON with zero scratch store-to-load stalls. */
  int fma_ok = is_x64 || is_arm64;
  if (!f || !w || !f->v || !f->block || !f->nb || !f->nv) return 0;
  if (!is_x64 && !is_arm64 && !is_wasm) return 0;
  if (is_x64 && f->x64_no_sse) return 0;
  if (is_wasm && !(f->target_features & AIR_FEATURE_SIMD128)) return 0;
  if (f->nasms || f->x64_gnu_setjmp || f->has_setjmp || f->x64_debug || f->x64_cfi)
    return 0;
  if (f->nv > 32768 || f->nb > AIR_MAX_BLOCKS) return 0;

  /* Quick pre-scan: does f have >= 4 F32 stores or >= 2 F64 stores? */
  unsigned f32_stores = 0, f64_stores = 0;
  for (unsigned i = 0; i < f->nv; i++) {
    if (f->v[i].op == AIR_STORE) {
      if (f->v[i].aux == (32 | 4)) f32_stores++;
      else if (((unsigned)f->v[i].aux & 15u) == 8u && f->v[i].b < f->nv &&
               f->v[f->v[i].b].type == AIR_F64)
        f64_stores++;
      if (f32_stores >= 4 || f64_stores >= 2) break;
    }
  }
  if (f32_stores < 4 && f64_stores < 2) return 0;

  AirAaFacts fa;
  if (!air_aa_facts_build(f, &fa)) return 0;

  AirValue *nv = (AirValue *)malloc((size_t)f->nv * sizeof *nv);
  AirBlock *nb = (AirBlock *)malloc((size_t)f->nb * sizeof *nb);
  uint8_t *uses = (uint8_t *)malloc(f->nv);
  if (!nv || !nb || !uses) {
    free(nv); free(nb); free(uses);
    air_aa_facts_dispose(&fa);
    return 0;
  }
  memcpy(nv, f->v, (size_t)f->nv * sizeof *nv);
  memcpy(nb, f->block, (size_t)f->nb * sizeof *nb);
  *w = *f;
  w->v = nv;
  w->vcap = f->nv;
  w->block = nb;
  w->bcap = f->nb;

  /* Reserve 64 bytes of 16-byte-aligned scratch below the existing frame:
   *   scratch + 0:  splat0 (16B)
   *   scratch + 16: splat1 (16B)
   *   scratch + 32: tmp0   (16B)
   *   scratch + 48: tmp1   (16B) */
  int64_t fsz = ((int64_t)w->frame_size + 15) & ~(int64_t)15;
  int64_t scratch = -(fsz + 64);
  unsigned packs = 0;
  unsigned need_scratch = 0;
  unsigned orig_nb = w->nb;

  for (unsigned bk = 0; bk < orig_nb; bk++) {
    const AirBlock *b = &w->block[bk];
    if (b->end - b->start < 16) continue;
    air_slp_f32_block_uses(w, b, uses);

    for (unsigned i = b->start; i < b->end; i++) {
      /* --- Pattern 3: 2-lane F64 binary op dst[0..1] = a[0..1] op b[0..1] ---
       * Accelerates HolyC F64 (2D/3D CD2/CD3 vectors, DSP, physics) and C
       * double pairs on x86-64 SSE2/AVX2, AArch64 NEON, and WASM64 SIMD128. */
      if (w->v[i].op == AIR_STORE && ((unsigned)w->v[i].aux & 15u) == 8u &&
          !air_mem_is_volatile(&w->v[i]) && !air_mem_has_unknown_mode(&w->v[i])) {
        unsigned op_id[2], la[2], lb[2], st_id[2];
        AirSlpF32Addr da[2], aa0[2], bb0[2];
        AirOp bop = AIR_NOP;
        int ok2 = 0;
        for (unsigned lane_i = 0; lane_i < 1; lane_i++) {
          unsigned s0 = i, o0 = w->v[s0].b;
          if (o0 < b->start || o0 >= s0 || uses[o0] != 1) break;
          AirOp k = w->v[o0].op;
          if (k != AIR_FADD && k != AIR_FSUB && k != AIR_FMUL && k != AIR_FDIV) break;
          if (w->v[o0].type != AIR_F64) break;
          unsigned a0 = w->v[o0].a, b0 = w->v[o0].b;
          if (a0 < b->start || b0 < b->start || uses[a0] != 1 || uses[b0] != 1) break;
          if (w->v[a0].op != AIR_LOAD || ((unsigned)w->v[a0].aux & 15u) != 8u || w->v[a0].type != AIR_F64) break;
          if (w->v[b0].op != AIR_LOAD || ((unsigned)w->v[b0].aux & 15u) != 8u || w->v[b0].type != AIR_F64) break;
          if (!air_slp_f32_addr(w, b, w->v[s0].a, 0, &da[0]) ||
              !air_slp_f32_addr(w, b, w->v[a0].a, 0, &aa0[0]) ||
              !air_slp_f32_addr(w, b, w->v[b0].a, 0, &bb0[0])) break;
          bop = k; st_id[0] = s0; op_id[0] = o0; la[0] = a0; lb[0] = b0;
          for (unsigned j = s0 + 1; j < b->end && j - s0 < 64; j++) {
            if (w->v[j].op != AIR_STORE || ((unsigned)w->v[j].aux & 15u) != 8u ||
                air_mem_is_volatile(&w->v[j]) || air_mem_has_unknown_mode(&w->v[j])) continue;
            unsigned o1 = w->v[j].b;
            if (o1 < b->start || o1 >= j || uses[o1] != 1 || w->v[o1].op != bop || w->v[o1].type != AIR_F64) break;
            unsigned a1 = w->v[o1].a, b1 = w->v[o1].b;
            if (a1 < b->start || b1 < b->start || uses[a1] != 1 || uses[b1] != 1) break;
            if (w->v[a1].op != AIR_LOAD || ((unsigned)w->v[a1].aux & 15u) != 8u || w->v[a1].type != AIR_F64) break;
            if (w->v[b1].op != AIR_LOAD || ((unsigned)w->v[b1].aux & 15u) != 8u || w->v[b1].type != AIR_F64) break;
            if (!air_slp_f32_addr(w, b, w->v[j].a, 0, &da[1]) ||
                !air_slp_f32_addr(w, b, w->v[a1].a, 0, &aa0[1]) ||
                !air_slp_f32_addr(w, b, w->v[b1].a, 0, &bb0[1])) break;
            if (air_slp_f32_addr_step(&da[0], &da[1], 8) &&
                air_slp_f32_addr_step(&aa0[0], &aa0[1], 8) &&
                air_slp_f32_addr_step(&bb0[0], &bb0[1], 8)) {
              st_id[1] = j; op_id[1] = o1; la[1] = a1; lb[1] = b1;
              ok2 = 1;
            }
            break;
          }
        }
        if (ok2) {
          AirAaAccess dst_acc, a_acc, b_acc;
          int ok_aa = air_aa_access(&fa, f, st_id[0], &dst_acc) &&
                      air_aa_access(&fa, f, la[0], &a_acc) &&
                      air_aa_access(&fa, f, lb[0], &b_acc);
          int same_a = air_slp_f32_addr_step(&da[0], &aa0[0], 0);
          int same_b = air_slp_f32_addr_step(&da[0], &bb0[0], 0);
          int disj_a = same_a, disj_b = same_b;
          if (ok_aa) {
            dst_acc.width = 16; if (dst_acc.frame.known) dst_acc.frame.width = 16;
            a_acc.width = 16; if (a_acc.frame.known) a_acc.frame.width = 16;
            b_acc.width = 16; if (b_acc.frame.known) b_acc.frame.width = 16;
            if (!disj_a) disj_a = air_aa_access_disjoint(&dst_acc, &a_acc);
            if (!disj_b) disj_b = air_aa_access_disjoint(&dst_acc, &b_acc);
          }
          unsigned lo = st_id[0], hi = st_id[1];
          for (unsigned m = 0; m < 2; m++) {
            if (la[m] < lo) lo = la[m];
            if (lb[m] < lo) lo = lb[m];
          }
          if (disj_a && disj_b && hi - lo < 256) {
            uint8_t dead[256] = {0};
            for (unsigned m = 0; m < 2; m++) {
              dead[st_id[m] - lo] = 1;
              dead[op_id[m] - lo] = 1;
              dead[la[m] - lo] = 1;
              dead[lb[m] - lo] = 1;
            }
            unsigned dst_a0 = w->v[st_id[0]].a, a_a0 = w->v[la[0]].a, b_a0 = w->v[lb[0]].a;
            unsigned min_pos = dst_a0;
            if (a_a0 > min_pos) min_pos = a_a0;
            if (b_a0 > min_pos) min_pos = b_a0;
            unsigned slots[4], nslots = 0;
            for (unsigned p = min_pos + 1; p <= hi && nslots < 4; p++)
              if (p >= lo && dead[p - lo]) slots[nslots++] = p;
            if (nslots >= 1 &&
                air_slp_f32_span_safe(w, &fa, lo, hi, dead, &dst_acc, 0)) {
              int lane_op = bop == AIR_FADD ? AIR_LANE_FADD :
                            bop == AIR_FSUB ? AIR_LANE_FSUB :
                            bop == AIR_FMUL ? AIR_LANE_FMUL : AIR_LANE_FDIV;
              int line = w->v[hi].line;
              for (unsigned p = lo; p <= hi; p++)
                if (dead[p - lo])
                  w->v[p] = (AirValue){.op = AIR_NOP, .type = AIR_U64};
              if (rr_ok && nslots == 4) {
                /* Register-SSA 2xF64 SIMD: keeps vectors in XMM registers so
                 * AIR's regalloc/scheduler avoid hidden scratch traffic. */
                unsigned va = slots[0], vb = slots[1], vr = slots[2];
                w->v[va] = (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC, .vec_bytes = 16, .a = a_a0, .line = line};
                w->v[vb] = (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC, .vec_bytes = 16, .a = b_a0, .line = line};
                w->v[vr] = (AirValue){.op = AIR_V128_LANE_RR, .type = AIR_SVEC, .vec_bytes = 16,
                                      .a = va, .b = vb, .aux = lane_op, .imm = 8, .line = line};
                w->v[slots[3]] = (AirValue){.op = AIR_V128_STORE, .type = AIR_SVEC, .vec_bytes = 16,
                                            .a = dst_a0, .b = vr, .line = line};
              } else {
                w->v[slots[0]] = (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64,
                                            .a = dst_a0, .b = a_a0, .c = b_a0,
                                            .aux = lane_op, .imm = 8, .line = line};
              }
              packs++;
              air_slp_f32_block_uses(w, b, uses);
              continue;
            }
          }
        }
      }
      if (w->v[i].op != AIR_STORE || w->v[i].aux != (32 | 4)) continue;

      /* --- Pattern 1: Frame-dest dual-term mul-add/sub (minimp3 S0/S1/S2) --- */
      AirSlpDualLane dl[4];
      if (air_slp_match_dual_lane(w, b, uses, i, &dl[0])) {
        unsigned got = 1;
        for (unsigned j = i + 1; j < b->end && got < 4 && j - i < 160; j++) {
          if (w->v[j].op != AIR_STORE || w->v[j].aux != (32 | 4)) continue;
          AirSlpDualLane cand;
          if (!air_slp_match_dual_lane(w, b, uses, j, &cand)) continue;
          if (cand.accum != dl[0].accum || cand.is_sub != dl[0].is_sub) continue;
          int64_t delta = (int64_t)got * 4;
          if (!air_slp_f32_addr_step(&dl[0].dst, &cand.dst, delta)) continue;
          int direct = air_slp_f32_addr_step(&dl[0].a0, &cand.a0, delta) &&
                       air_slp_f32_addr_step(&dl[0].a1, &cand.a1, delta) &&
                       air_slp_f32_same_scalar(w, b, dl[0].s0, cand.s0) &&
                       air_slp_f32_same_scalar(w, b, dl[0].s1, cand.s1);
          int swapped = !dl[0].is_sub &&
                        air_slp_f32_addr_step(&dl[0].a0, &cand.a1, delta) &&
                        air_slp_f32_addr_step(&dl[0].a1, &cand.a0, delta) &&
                        air_slp_f32_same_scalar(w, b, dl[0].s0, cand.s1) &&
                        air_slp_f32_same_scalar(w, b, dl[0].s1, cand.s0);
          if (!direct && !swapped) continue;
          dl[got++] = cand;
        }
        if (got == 4) {
          /* Prove dst[0..16) is a clean non-escaping frame range disjoint from p0/p1. */
          AirAaAccess dst_acc;
          if (air_aa_access(&fa, f, dl[0].store, &dst_acc) && dst_acc.frame.known) {
            dst_acc.frame.width = 16;
            dst_acc.width = 16;
            AirAaAccess p0_acc, p1_acc;
            int disj = air_aa_access(&fa, f, dl[0].ld0, &p0_acc) &&
                       air_aa_access(&fa, f, dl[0].ld1, &p1_acc);
            if (disj) {
              p0_acc.width = 16; if (p0_acc.frame.known) p0_acc.frame.width = 16;
              p1_acc.width = 16; if (p1_acc.frame.known) p1_acc.frame.width = 16;
              disj = air_aa_access_disjoint(&dst_acc, &p0_acc) &&
                     air_aa_access_disjoint(&dst_acc, &p1_acc);
            }
            unsigned lo = dl[0].store, hi = dl[3].store;
            for (unsigned k = 0; k < 4; k++) {
              if (dl[k].ld0 < lo) lo = dl[k].ld0;
              if (dl[k].ld1 < lo) lo = dl[k].ld1;
              if (dl[k].accum && dl[k].acc_ld < lo) lo = dl[k].acc_ld;
            }
            if (disj && hi - lo < 256) {
              uint8_t dead[256] = {0};
              for (unsigned k = 0; k < 4; k++) {
                dead[dl[k].store - lo] = 1;
                dead[dl[k].top - lo] = 1;
                dead[dl[k].combine - lo] = 1;
                dead[dl[k].mul0 - lo] = 1;
                dead[dl[k].mul1 - lo] = 1;
                dead[dl[k].ld0 - lo] = 1;
                dead[dl[k].ld1 - lo] = 1;
                if (dl[k].accum) dead[dl[k].acc_ld - lo] = 1;
              }
              /* Ensure all inputs (dst_addr0, p0_addr0, p1_addr0, s0, s1) are
               * defined BEFORE the first dead slot we will overwrite, and the
               * span has no aliasing intervening stores/calls. */
              unsigned dst_a0 = w->v[dl[0].store].a;
              unsigned p0_a0 = w->v[dl[0].ld0].a;
              unsigned p1_a0 = w->v[dl[0].ld1].a;
              unsigned s0_id = dl[0].s0;
              unsigned s1_id = dl[0].s1;
              int use_rr = rr_ok && !(fma_ok && dl[0].accum && !dl[0].is_sub);
              int use_fma_dual = !use_rr && fma_ok && dl[0].accum && !dl[0].is_sub;
              unsigned need = use_rr ? (dl[0].accum ? 10u : 8u)
                            : (use_fma_dual ? 8u : (dl[0].accum ? 12u : 11u));
              unsigned slots[16], nslots = 0;
              unsigned min_pos = dst_a0;
              if (p0_a0 > min_pos) min_pos = p0_a0;
              if (p1_a0 > min_pos) min_pos = p1_a0;
              if (s0_id > min_pos) min_pos = s0_id;
              if (s1_id > min_pos) min_pos = s1_id;
              for (unsigned p = min_pos + 1; p <= hi && nslots < need; p++)
                if (p >= lo && dead[p - lo]) slots[nslots++] = p;
              if (nslots == need &&
                  !dead[dst_a0 >= lo ? dst_a0 - lo : 0] &&
                  air_slp_f32_span_safe(w, &fa, lo, hi, dead, &dst_acc, 1)) {
                int line = w->v[hi].line;
                for (unsigned p = lo; p <= hi; p++)
                  if (dead[p - lo])
                    w->v[p] = (AirValue){.op = AIR_NOP, .type = AIR_U64};
                unsigned n = 0;
                if (use_rr) {
                  /* Register-SSA 4xF32 dual mul-add/sub: zero stack scratch slots! */
                  int comb_op = dl[0].is_sub ? AIR_LANE_FSUB : AIR_LANE_FADD;
                  unsigned sp0 = slots[n++];
                  w->v[sp0] = (AirValue){.op = AIR_V128_SPLAT_RR, .type = AIR_SVEC, .vec_bytes = 16, .a = s0_id, .imm = 4, .line = line};
                  unsigned sp1 = slots[n++];
                  w->v[sp1] = (AirValue){.op = AIR_V128_SPLAT_RR, .type = AIR_SVEC, .vec_bytes = 16, .a = s1_id, .imm = 4, .line = line};
                  unsigned vp0 = slots[n++];
                  w->v[vp0] = (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC, .vec_bytes = 16, .a = p0_a0, .line = line};
                  unsigned vp1 = slots[n++];
                  w->v[vp1] = (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC, .vec_bytes = 16, .a = p1_a0, .line = line};
                  unsigned m0 = slots[n++];
                  w->v[m0] = (AirValue){.op = AIR_V128_LANE_RR, .type = AIR_SVEC, .vec_bytes = 16, .a = vp0, .b = sp0, .aux = AIR_LANE_FMUL, .imm = 4, .line = line};
                  unsigned m1 = slots[n++];
                  w->v[m1] = (AirValue){.op = AIR_V128_LANE_RR, .type = AIR_SVEC, .vec_bytes = 16, .a = vp1, .b = sp1, .aux = AIR_LANE_FMUL, .imm = 4, .line = line};
                  unsigned res = slots[n++];
                  w->v[res] = (AirValue){.op = AIR_V128_LANE_RR, .type = AIR_SVEC, .vec_bytes = 16, .a = m0, .b = m1, .aux = comb_op, .imm = 4, .line = line};
                  if (dl[0].accum) {
                    unsigned vd = slots[n++];
                    w->v[vd] = (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC, .vec_bytes = 16, .a = dst_a0, .line = line};
                    unsigned acc = slots[n++];
                    w->v[acc] = (AirValue){.op = AIR_V128_LANE_RR, .type = AIR_SVEC, .vec_bytes = 16, .a = vd, .b = res, .aux = AIR_LANE_FADD, .imm = 4, .line = line};
                    res = acc;
                  }
                  w->v[slots[n++]] = (AirValue){.op = AIR_V128_STORE, .type = AIR_SVEC, .vec_bytes = 16, .a = dst_a0, .b = res, .line = line};
                } else {
                  need_scratch = 1;
                  unsigned sp0 = slots[n++];
                  w->v[sp0] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)(scratch + 0), .line = line};
                  w->v[slots[n++]] = (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = sp0, .b = s0_id, .aux = 32 | 4, .line = line};
                  w->v[slots[n++]] = (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64, .a = sp0, .b = sp0, .c = sp0, .aux = AIR_LANE_SPLAT, .imm = 4, .line = line};
                  unsigned sp1 = slots[n++];
                  w->v[sp1] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)(scratch + 16), .line = line};
                  w->v[slots[n++]] = (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = sp1, .b = s1_id, .aux = 32 | 4, .line = line};
                  w->v[slots[n++]] = (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64, .a = sp1, .b = sp1, .c = sp1, .aux = AIR_LANE_SPLAT, .imm = 4, .line = line};
                  if (use_fma_dual) {
                    /* Strict-IEEE 2x mul-add: dst += p0*sp0; dst += p1*sp1 (zero tmp scratch stalls). */
                    w->v[slots[n++]] = (AirValue){.op = AIR_V128_FMA_ACCUM_MEM, .type = AIR_U64, .a = dst_a0, .b = p0_a0, .c = sp0, .aux = 4, .imm = 1, .line = line};
                    w->v[slots[n++]] = (AirValue){.op = AIR_V128_FMA_ACCUM_MEM, .type = AIR_U64, .a = dst_a0, .b = p1_a0, .c = sp1, .aux = 4, .imm = 1, .line = line};
                  } else {
                    unsigned t0 = slots[n++];
                    w->v[t0] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)(scratch + 32), .line = line};
                    w->v[slots[n++]] = (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64, .a = t0, .b = p0_a0, .c = sp0, .aux = AIR_LANE_FMUL, .imm = 4, .line = line};
                    unsigned t1 = slots[n++];
                    w->v[t1] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)(scratch + 48), .line = line};
                    w->v[slots[n++]] = (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64, .a = t1, .b = p1_a0, .c = sp1, .aux = AIR_LANE_FMUL, .imm = 4, .line = line};
                    int comb_op = dl[0].is_sub ? AIR_LANE_FSUB : AIR_LANE_FADD;
                    if (!dl[0].accum) {
                      w->v[slots[n++]] = (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64, .a = dst_a0, .b = t0, .c = t1, .aux = comb_op, .imm = 4, .line = line};
                    } else {
                      w->v[slots[n++]] = (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64, .a = t0, .b = t0, .c = t1, .aux = comb_op, .imm = 4, .line = line};
                      w->v[slots[n++]] = (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64, .a = dst_a0, .b = t0, .c = t0, .aux = AIR_LANE_FADD | AIR_LANE_ACCUMULATE, .imm = 4, .line = line};
                    }
                  }
                }
                packs++;
                air_slp_f32_block_uses(w, b, uses);
                continue;
              }
            }
          }
        }
      }

      /* --- Pattern 2: dst[0..3] += src[0..3] * coeff (disjoint or guarded) --- */
      AirSlpFmaLane fl[4];
      if (air_slp_match_fma_lane(w, b, uses, i, &fl[0])) {
        unsigned got = 1;
        for (unsigned j = i + 1; j < b->end && got < 4 && j - i < 128; j++) {
          if (w->v[j].op != AIR_STORE || w->v[j].aux != (32 | 4)) continue;
          AirSlpFmaLane cand;
          if (!air_slp_match_fma_lane(w, b, uses, j, &cand)) break;
          int64_t delta = (int64_t)got * 4;
          if (!air_slp_f32_addr_step(&fl[0].dst, &cand.dst, delta) ||
              !air_slp_f32_addr_step(&fl[0].src, &cand.src, delta) ||
              !air_slp_f32_same_scalar(w, b, fl[0].coeff, cand.coeff))
            break;
          fl[got++] = cand;
        }
        if (got == 4) {
          AirAaAccess dst_acc, src_acc;
          int ok_aa = air_aa_access(&fa, f, fl[0].store, &dst_acc) &&
                      air_aa_access(&fa, f, fl[0].src_ld, &src_acc);
          int same_loc = air_slp_f32_addr_step(&fl[0].dst, &fl[0].src, 0);
          int disjoint = same_loc;
          if (!disjoint && ok_aa) {
            dst_acc.width = 16; if (dst_acc.frame.known) dst_acc.frame.width = 16;
            src_acc.width = 16; if (src_acc.frame.known) src_acc.frame.width = 16;
            disjoint = air_aa_access_disjoint(&dst_acc, &src_acc);
          }
          unsigned lo = fl[0].store, hi = fl[3].store;
          for (unsigned k = 0; k < 4; k++) {
            if (fl[k].dst_ld < lo) lo = fl[k].dst_ld;
            if (fl[k].src_ld < lo) lo = fl[k].src_ld;
          }
          if (disjoint && hi - lo < 256) {
            uint8_t dead[256] = {0};
            for (unsigned k = 0; k < 4; k++) {
              dead[fl[k].store - lo] = 1;
              dead[fl[k].add - lo] = 1;
              dead[fl[k].dst_ld - lo] = 1;
              dead[fl[k].mul - lo] = 1;
              dead[fl[k].src_ld - lo] = 1;
            }
            unsigned dst_a0 = w->v[fl[0].store].a;
            unsigned src_a0 = w->v[fl[0].src_ld].a;
            unsigned c_id = fl[0].coeff;
            unsigned min_pos = dst_a0;
            if (src_a0 > min_pos) min_pos = src_a0;
            if (c_id > min_pos) min_pos = c_id;
            unsigned slots[8], nslots = 0;
            for (unsigned p = min_pos + 1; p <= hi && nslots < 6; p++)
              if (p >= lo && dead[p - lo]) slots[nslots++] = p;
            if (nslots == 6 &&
                air_slp_f32_span_safe(w, &fa, lo, hi, dead, &dst_acc, 0)) {
              int line = w->v[hi].line;
              for (unsigned p = lo; p <= hi; p++)
                if (dead[p - lo])
                  w->v[p] = (AirValue){.op = AIR_NOP, .type = AIR_U64};
              if (rr_ok) {
                /* Register-SSA 4xF32 mul-accum: zero stack scratch traffic! */
                unsigned sp0 = slots[0], vs = slots[1], vd = slots[2], m0 = slots[3], sum = slots[4];
                w->v[sp0] = (AirValue){.op = AIR_V128_SPLAT_RR, .type = AIR_SVEC, .vec_bytes = 16, .a = c_id, .imm = 4, .line = line};
                w->v[vs]  = (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC, .vec_bytes = 16, .a = src_a0, .line = line};
                w->v[vd]  = (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC, .vec_bytes = 16, .a = dst_a0, .line = line};
                w->v[m0]  = (AirValue){.op = AIR_V128_LANE_RR, .type = AIR_SVEC, .vec_bytes = 16, .a = vs, .b = sp0, .aux = AIR_LANE_FMUL, .imm = 4, .line = line};
                w->v[sum] = (AirValue){.op = AIR_V128_LANE_RR, .type = AIR_SVEC, .vec_bytes = 16, .a = vd, .b = m0, .aux = AIR_LANE_FADD, .imm = 4, .line = line};
                w->v[slots[5]] = (AirValue){.op = AIR_V128_STORE, .type = AIR_SVEC, .vec_bytes = 16, .a = dst_a0, .b = sum, .line = line};
              } else {
                need_scratch = 1;
                unsigned sp0 = slots[0];
                w->v[sp0] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)(scratch + 0), .line = line};
                w->v[slots[1]] = (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = sp0, .b = c_id, .aux = 32 | 4, .line = line};
                w->v[slots[2]] = (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64, .a = sp0, .b = sp0, .c = sp0, .aux = AIR_LANE_SPLAT, .imm = 4, .line = line};
                unsigned t0 = slots[3];
                w->v[t0] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)(scratch + 32), .line = line};
                w->v[slots[4]] = (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64, .a = t0, .b = src_a0, .c = sp0, .aux = AIR_LANE_FMUL, .imm = 4, .line = line};
                w->v[slots[5]] = (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64, .a = dst_a0, .b = t0, .c = t0, .aux = AIR_LANE_FADD | AIR_LANE_ACCUMULATE, .imm = 4, .line = line};
              }
              packs++;
              i = hi;
              air_slp_f32_block_uses(w, b, uses);
            }
          } else if (!disjoint && (b->exit == AIR_JMP || b->exit == AIR_JNZ) &&
                     hi - lo < 256 && b->end - b->start <= 256 &&
                     w->nb + 5 <= AIR_MAX_BLOCKS && w->nvars + 3 <= 1024) {
            /* Guarded pointer-to-pointer 4xF32 SLP (e.g. stb_image_resize
             * RGBA case-4 loops without restrict): verify no side effects
             * before lo and no values from [b->start..hi] escape into
             * [hi+1..b->end), then emit a 1-insn overlap check
             * (uint64_t)(dst - src - 1) >= 15 -> SIMD block vs scalar copy. */
            uint8_t dead[256] = {0};
            for (unsigned k = 0; k < 4; k++) {
              dead[fl[k].store - lo] = 1;
              dead[fl[k].add - lo] = 1;
              dead[fl[k].dst_ld - lo] = 1;
              dead[fl[k].mul - lo] = 1;
              dead[fl[k].src_ld - lo] = 1;
            }
            int clean = air_slp_f32_span_safe(w, &fa, lo, hi, dead, &dst_acc, 0);
            /* For AIR_JNZ, exit result must be defined in [hi+1..b->end). */
            if (b->exit == AIR_JNZ && (b->result <= hi || b->result >= b->end))
              clean = 0;
            /* Allow pure preamble ops + non-self-mutating VSETs (e.g.
             * in_pixel_index = x*4, coeff = arr[...]) in [b->start..lo). */
            uint64_t pre_vget_lo = 0;
            for (unsigned p = b->start; p < lo && clean; p++) {
              AirOp op = w->v[p].op;
              if (op == AIR_VGET && w->v[p].imm < 64)
                pre_vget_lo |= UINT64_C(1) << w->v[p].imm;
              if (op == AIR_VSET) {
                if (w->v[p].imm >= 64 || (pre_vget_lo & (UINT64_C(1) << w->v[p].imm)))
                  clean = 0;
                continue;
              }
              if (op == AIR_STORE || op == AIR_CALL ||
                  op == AIR_RAW_ASM || op == AIR_ATOMIC_RMW || op == AIR_ATOMIC_CAS ||
                  op == AIR_MEMCPY_SMALL || op == AIR_MEMSET_SMALL ||
                  op == AIR_V128_BIN_MEM || op == AIR_V128_LANE_MEM ||
                  op == AIR_STACK_ALLOC || op == AIR_STACK_RESTORE ||
                  op == AIR_BOUNDS_CHECK)
                clean = 0;
            }
            for (unsigned p = hi + 1; p < b->end && clean; p++) {
              const AirValue *tv = &w->v[p];
              if (tv->op == AIR_CALL || tv->op == AIR_RAW_ASM || tv->op == AIR_LADDR)
                { clean = 0; break; }
              int ar = air_arity(tv->op);
              if ((ar >= 1 && tv->a <= hi) || (ar >= 2 && tv->b <= hi) ||
                  (ar >= 3 && tv->c <= hi))
                clean = 0;
            }
            if (clean) {
              AirBlock orig_b = *b;
              int is_jnz = orig_b.exit == AIR_JNZ;
              unsigned add_b = is_jnz ? 5u : 3u;
              unsigned blen = orig_b.end - orig_b.start;
              unsigned pre_len = lo - orig_b.start;
              unsigned tail_len = orig_b.end - (hi + 1);
              unsigned dst_a0 = w->v[fl[0].store].a;
              unsigned src_a0 = w->v[fl[0].src_ld].a;
              unsigned c_id = fl[0].coeff;
              int line = w->v[hi].line;
              /* Snapshot original block values before growing w->v. */
              AirValue saved_v[256];
              memcpy(saved_v, w->v + orig_b.start, blen * sizeof *saved_v);
              /* Allocate 3 temporary AirVars for (dst_a0, src_a0, coeff). */
              unsigned v_dst = w->nvars, v_src = w->nvars + 1, v_c = w->nvars + 2;
              AirVar *new_vars = (AirVar *)malloc((size_t)(w->nvars + 3) * sizeof *new_vars);
              unsigned map[256];
              for (unsigned m = 0; m < blen; m++) map[m] = UINT_MAX;
              unsigned saved_nv = w->nv;
              if (new_vars && air_slp_f32_grow_b(w, add_b) &&
                  air_slp_f32_grow_v(w, pre_len + blen + tail_len + 48)) {
                if (w->nvars && w->vars)
                  memcpy(new_vars, w->vars, (size_t)w->nvars * sizeof *new_vars);
                new_vars[v_dst] = (AirVar){.type = AIR_U64, .uses = 2, .vec_bytes = 0};
                new_vars[v_src] = (AirVar){.type = AIR_U64, .uses = 2, .vec_bytes = 0};
                new_vars[v_c]   = (AirVar){.type = AIR_F32, .uses = 2, .vec_bytes = 0};
                /* Layout:
                 *   AIR_JMP: guard_bk, scal_bk, simd_bk
                 *   AIR_JNZ: guard_bk, scal_bk, scal_fall(JMP bk+1), simd_bk, simd_fall(JMP bk+1) */
                unsigned guard_bk = w->nb;
                unsigned scal_bk = w->nb + 1;
                unsigned simd_bk = is_jnz ? (w->nb + 3) : (w->nb + 2);
                unsigned g_start = w->nv;
                for (unsigned m = 0; m < pre_len; m++) {
                  AirValue pv = saved_v[m];
                  int ar = air_arity(pv.op);
                  if (ar >= 1 && pv.a >= orig_b.start && pv.a < lo)
                    pv.a = g_start + (pv.a - orig_b.start);
                  if (ar >= 2 && pv.b >= orig_b.start && pv.b < lo)
                    pv.b = g_start + (pv.b - orig_b.start);
                  if (ar >= 3 && pv.c >= orig_b.start && pv.c < lo)
                    pv.c = g_start + (pv.c - orig_b.start);
                  map[m] = w->nv;
                  w->v[w->nv++] = pv;
                }
                unsigned gd = air_slp_f32_clone_val(w, w->v, &orig_b, dst_a0, map, 0);
                unsigned gs = air_slp_f32_clone_val(w, w->v, &orig_b, src_a0, map, 0);
                unsigned gc = air_slp_f32_clone_val(w, w->v, &orig_b, c_id, map, 0);
                if (gd != UINT_MAX && gs != UINT_MAX && gc != UINT_MAX &&
                    w->v[gd].type == w->v[gs].type &&
                    air_int_width(w->v[gd].type) == 64 &&
                    air_slp_f32_grow_v(w, blen + tail_len + 24)) {
                  AirType pt = w->v[gd].type;
                  new_vars[v_dst].type = pt;
                  new_vars[v_src].type = pt;
                  w->v[w->nv++] = (AirValue){.op = AIR_VSET, .type = pt, .a = gd, .imm = v_dst, .line = line};
                  w->v[w->nv++] = (AirValue){.op = AIR_VSET, .type = pt, .a = gs, .imm = v_src, .line = line};
                  w->v[w->nv++] = (AirValue){.op = AIR_VSET, .type = AIR_F32, .a = gc, .imm = v_c, .line = line};
                  unsigned diff = w->nv++;
                  w->v[diff] = (AirValue){.op = AIR_SUB, .type = pt, .a = gd, .b = gs, .line = line};
                  unsigned one = w->nv++;
                  w->v[one] = (AirValue){.op = AIR_IMM, .type = pt, .imm = 1, .line = line};
                  unsigned dm1 = w->nv++;
                  w->v[dm1] = (AirValue){.op = AIR_SUB, .type = pt, .a = diff, .b = one, .line = line};
                  unsigned k15 = w->nv++;
                  w->v[k15] = (AirValue){.op = AIR_IMM, .type = pt, .imm = 15, .line = line};
                  unsigned okc = w->nv++;
                  w->v[okc] = (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = dm1, .b = k15, .aux = AIR_CC_UGE, .line = line};
                  unsigned g_end = w->nv;
                  /* 2) Scalar fallback block at scal_bk (exact copy of orig_b) */
                  unsigned sc_start = w->nv;
                  for (unsigned m = 0; m < blen; m++) {
                    AirValue sv = saved_v[m];
                    int ar = air_arity(sv.op);
                    if (ar >= 1 && sv.a >= orig_b.start && sv.a < orig_b.end)
                      sv.a = sc_start + (sv.a - orig_b.start);
                    if (ar >= 2 && sv.b >= orig_b.start && sv.b < orig_b.end)
                      sv.b = sc_start + (sv.b - orig_b.start);
                    if (ar >= 3 && sv.c >= orig_b.start && sv.c < orig_b.end)
                      sv.c = sc_start + (sv.c - orig_b.start);
                    w->v[w->nv++] = sv;
                  }
                  unsigned sc_end = w->nv;
                  unsigned sc_res = is_jnz ? (sc_start + (orig_b.result - orig_b.start)) : orig_b.result;
                  /* 3) SIMD fast block at simd_bk */
                  unsigned sm_start = w->nv;
                  unsigned rd = w->nv++;
                  w->v[rd] = (AirValue){.op = AIR_VGET, .type = pt, .imm = v_dst, .line = line};
                  unsigned rs = w->nv++;
                  w->v[rs] = (AirValue){.op = AIR_VGET, .type = pt, .imm = v_src, .line = line};
                  unsigned rc = w->nv++;
                  w->v[rc] = (AirValue){.op = AIR_VGET, .type = AIR_F32, .imm = v_c, .line = line};
                  if (rr_ok) {
                    unsigned sp0 = w->nv++;
                    w->v[sp0] = (AirValue){.op = AIR_V128_SPLAT_RR, .type = AIR_SVEC, .vec_bytes = 16, .a = rc, .imm = 4, .line = line};
                    unsigned vs = w->nv++;
                    w->v[vs] = (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC, .vec_bytes = 16, .a = rs, .line = line};
                    unsigned vd = w->nv++;
                    w->v[vd] = (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC, .vec_bytes = 16, .a = rd, .line = line};
                    unsigned m0 = w->nv++;
                    w->v[m0] = (AirValue){.op = AIR_V128_LANE_RR, .type = AIR_SVEC, .vec_bytes = 16, .a = vs, .b = sp0, .aux = AIR_LANE_FMUL, .imm = 4, .line = line};
                    unsigned sum = w->nv++;
                    w->v[sum] = (AirValue){.op = AIR_V128_LANE_RR, .type = AIR_SVEC, .vec_bytes = 16, .a = vd, .b = m0, .aux = AIR_LANE_FADD, .imm = 4, .line = line};
                    w->v[w->nv++] = (AirValue){.op = AIR_V128_STORE, .type = AIR_SVEC, .vec_bytes = 16, .a = rd, .b = sum, .line = line};
                  } else {
                    need_scratch = 1;
                    unsigned sp0 = w->nv++;
                    w->v[sp0] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)(scratch + 0), .line = line};
                    w->v[w->nv++] = (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = sp0, .b = rc, .aux = 32 | 4, .line = line};
                    w->v[w->nv++] = (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64, .a = sp0, .b = sp0, .c = sp0, .aux = AIR_LANE_SPLAT, .imm = 4, .line = line};
                    if (fma_ok) {
                      w->v[w->nv++] = (AirValue){.op = AIR_V128_FMA_ACCUM_MEM, .type = AIR_U64, .a = rd, .b = rs, .c = sp0, .aux = 4, .imm = 1, .line = line};
                    } else {
                      unsigned t0 = w->nv++;
                      w->v[t0] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)(scratch + 32), .line = line};
                      w->v[w->nv++] = (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64, .a = t0, .b = rs, .c = sp0, .aux = AIR_LANE_FMUL, .imm = 4, .line = line};
                      w->v[w->nv++] = (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64, .a = rd, .b = t0, .c = t0, .aux = AIR_LANE_FADD | AIR_LANE_ACCUMULATE, .imm = 4, .line = line};
                    }
                  }
                  unsigned tail_base = w->nv;
                  for (unsigned m = 0; m < tail_len; m++) {
                    AirValue tv = saved_v[(hi + 1 - orig_b.start) + m];
                    int ar = air_arity(tv.op);
                    if (ar >= 1 && tv.a > hi && tv.a < orig_b.end)
                      tv.a = tail_base + (tv.a - (hi + 1));
                    if (ar >= 2 && tv.b > hi && tv.b < orig_b.end)
                      tv.b = tail_base + (tv.b - (hi + 1));
                    if (ar >= 3 && tv.c > hi && tv.c < orig_b.end)
                      tv.c = tail_base + (tv.c - (hi + 1));
                    w->v[w->nv++] = tv;
                  }
                  unsigned sm_end = w->nv;
                  unsigned sm_res = is_jnz ? (tail_base + (orig_b.result - (hi + 1))) : orig_b.result;
                  /* Commit blocks & vars; NOP out original block bk and jump to guard_bk. */
                  for (unsigned p = orig_b.start; p < orig_b.end; p++)
                    w->v[p] = (AirValue){.op = AIR_NOP, .type = AIR_U64};
                  w->block[bk].exit = AIR_JMP;
                  w->block[bk].result = 0;
                  w->block[bk].target = guard_bk;
                  w->block[guard_bk] = (AirBlock){.start = g_start, .end = g_end, .exit = AIR_JNZ, .result = okc, .target = simd_bk, .line = line};
                  w->block[scal_bk]  = (AirBlock){.start = sc_start, .end = sc_end, .exit = orig_b.exit, .result = sc_res, .target = orig_b.target, .line = orig_b.line};
                  if (is_jnz)
                    w->block[scal_bk + 1] = (AirBlock){.start = sc_end, .end = sc_end, .exit = AIR_JMP, .target = bk + 1, .line = orig_b.line};
                  w->block[simd_bk]  = (AirBlock){.start = sm_start, .end = sm_end, .exit = orig_b.exit, .result = sm_res, .target = orig_b.target, .line = orig_b.line};
                  if (is_jnz)
                    w->block[simd_bk + 1] = (AirBlock){.start = sm_end, .end = sm_end, .exit = AIR_JMP, .target = bk + 1, .line = orig_b.line};
                  w->nb += add_b;
                  if (w->vars != f->vars) free((void *)w->vars);
                  w->vars = new_vars;
                  w->nvars += 3;
                  w->varcap = w->nvars;
                  packs++;
                  break; /* done with block bk */
                }
                w->nv = saved_nv;
              }
              free(new_vars);
            }
          }
        }
      }
    }
  }

  free(uses);
  air_aa_facts_dispose(&fa);
  if (!packs) {
    if (w->vars != f->vars) free((void *)w->vars);
    free(w->v); free(w->block);
    *w = (AirFunction){0};
    return 0;
  }
  if (need_scratch)
    w->frame_size = (unsigned)(fsz + 64);
  if (!air_valid(w)) {
    if (w->vars != f->vars) free((void *)w->vars);
    free(w->v); free(w->block);
    *w = (AirFunction){0};
    return 0;
  }
  return 1;
}
