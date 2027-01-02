/* Direct SSA VPlan-lite Counted-Loop Planner & Executor over AirFunction.
 *
 * Recognize induction and reduction PHIs from shared loop analysis and
 * physical edge tuples. Only fixed byte fills have a direct executor here.
 * The counted vectorizer still handles the other recipes. */
#pragma once
#include "ssa_edit.h"
#include "block_vectorize_counted.h"
#include "pass_state.h"

typedef enum {
  AIR_SSAVP_NONE = 0,
  AIR_SSAVP_FILL,          /* dst[i] = inv_val */
  AIR_SSAVP_COPY,          /* dst[i] = src[i] */
  AIR_SSAVP_MAP_BIN,       /* dst[i] = a[i] op b[i] (or inv_b) */
  AIR_SSAVP_REDUCE_SUM,    /* acc += src[i] (int or fp) */
  AIR_SSAVP_MEMLOGIC       /* dst[i] op= src[i] (and/or/xor) */
} AirSsaVpKind;

typedef struct {
  AirSsaVpKind kind;
  uint32_t loop_id;
  uint32_t header, preheader, latch, exit_blk;
  uint32_t pre_edge, back_edge;
  /* Induction PHI (0..nparams-1 in header): counts 0..limit or rem down to 0. */
  uint32_t iv_col, iv_phi, iv_init, iv_next;
  uint32_t limit_id;
  int64_t step;
  int is_countdown;
  /* Reduction PHI (when kind == AIR_SSAVP_REDUCE_SUM). */
  uint32_t red_col, red_phi, red_init, red_next;
  AirOp red_op;
  /* Pointer/memory accesses (base + iv*width, or pointer PHI). */
  uint32_t dst_base, src0_base, src1_base;
  uint32_t fill_val;
  AirOp bin_op;
  AirType elem_type;
  unsigned elem_width;
  unsigned vec_bytes;
  unsigned vf, uf;
  int prefer_storage_op; /* 1 = rich storage op (MEM.fill/copy/MEMLOGIC) beats vector loop */
  int need_alias_guard;
} AirSsaVpPlan;

/* Helper: find edge index from block `pred` to block `dst` in SSA AirFunction. */
static inline uint32_t air_ssavp_find_edge(const AirFunction *f, uint32_t pred, uint32_t dst) {
  if (!f || pred >= f->nb) return AIR_SSA_NONE;
  const AirBlock *pb = &f->block[pred];
  uint32_t ef = air_block_edge_first(pb);
  if (ef == AIR_SSA_NONE) return AIR_SSA_NONE;
  unsigned ned = 0;
  if (!air_flow_edge_count(f, pred, 0, 0, &ned)) return AIR_SSA_NONE;
  for (unsigned j = 0; j < ned; j++) {
    if (air_flow_edge_at(f, pred, j, NULL, 0) == dst) return ef + j;
  }
  return AIR_SSA_NONE;
}

/* Match affine address `base + iv * scale` directly in SSA without slot tracing. */
static inline int air_ssavp_match_affine(const AirFunction *f, uint32_t addr_id,
                                         uint32_t iv_phi, unsigned width,
                                         uint32_t *base_out) {
  if (addr_id >= f->nv) return 0;
  const AirValue *v = &f->v[addr_id];
  if (v->op == AIR_ADDR_INDEX && air_form_has_index(v->form) &&
      v->b == iv_phi && air_form_scale(v->form) == width &&
      air_val_disp(v) == 0) {
    *base_out = v->a;
    return 1;
  }
  if (v->op != AIR_ADD || v->form != AIR_FORM_REG || air_int_width(v->type) != 64) return 0;
  uint32_t ops[2] = {v->a, v->b};
  for (int side = 0; side < 2; side++) {
    uint32_t idx = ops[side], base = ops[1 - side];
    if (width == 1u && idx == iv_phi) { *base_out = base; return 1; }
    if (idx < f->nv) {
      const AirValue *iv = &f->v[idx];
      if (iv->form != AIR_FORM_REG || iv->b >= f->nv || f->v[iv->b].symbol_kind) continue;
      if (iv->op == AIR_SHL && iv->a == iv_phi &&
          f->v[iv->b].op == AIR_IMM && f->v[iv->b].imm < 4u &&
          (1u << f->v[iv->b].imm) == width) {
        *base_out = base;
        return 1;
      }
      if (iv->op == AIR_MUL && iv->a == iv_phi && iv->b < f->nv &&
          f->v[iv->b].op == AIR_IMM && f->v[iv->b].imm == width) {
        *base_out = base;
        return 1;
      }
    }
  }
  return 0;
}

/* 1. Recognize counted SSA loop directly from header AIR_PHIs & edge tuples. */
static inline int air_ssavp_analyze(const AirFunction *f, const AirLoopInfo *li,
                                    const AirAaFacts *aa, AirTarget target,
                                    AirSsaVpPlan *plan) {
  if (!f || !f->ssa_mode || !li || !li->nloops || !plan) return 0;
  *plan = (AirSsaVpPlan){0};
  AirVpTargetModel tm = air_vp_target_model(target, f->target_features);

  for (uint32_t lid = 0; lid < li->nloops; lid++) {
    const AirLoop *lp = &li->loops[lid];
    /* Innermost single-block or 2-block single-latch counted loop with preheader. */
    if (lp->first_child != AIR_FLOW_NONE || lp->irreducible ||
        !lp->single_latch || !lp->single_exit ||
        lp->preheader == AIR_FLOW_NONE || lp->block_cnt > 2u)
      continue;
    uint32_t hdr = lp->header;
    uint32_t pre = lp->preheader;
    uint32_t latch = li->latches[lp->latch_off];
    uint32_t exit_blk = li->exits[lp->exit_off].target;
    uint32_t pre_edge = air_ssavp_find_edge(f, pre, hdr);
    uint32_t back_edge = air_ssavp_find_edge(f, latch, hdr);
    if (pre_edge == AIR_SSA_NONE || back_edge == AIR_SSA_NONE) continue;

    const AirBlock *hb = &f->block[hdr];
    const AirBlock *lb = &f->block[latch];
    uint32_t hps = air_block_param_start(hb);
    uint32_t hnp = air_block_nparams(hb);
    if (hnp == 0 || hnp > 4u) continue;
    if (lb->exit != AIR_JNZ) continue;

    /* Identify IV PHI (step +1 or -1) and optional reduction PHI from edge tuples. */
    uint32_t iv_col = AIR_SSA_NONE, red_col = AIR_SSA_NONE;
    uint32_t iv_init = 0, iv_next = 0, red_init = 0, red_next = 0;
    int64_t iv_step = 0;
    AirOp red_op = AIR_NOP;

    uint32_t pa0 = f->edge_arg_off[pre_edge];
    uint32_t ba0 = f->edge_arg_off[back_edge];
    for (uint32_t c = 0; c < hnp; c++) {
      uint32_t pid = hps + c;
      if (f->v[pid].op != AIR_PHI) continue;
      uint32_t init_v = f->edge_args[pa0 + c];
      uint32_t next_v = f->edge_args[ba0 + c];
      if (next_v >= f->nv) continue;
      const AirValue *nv = &f->v[next_v];
      if (nv->form == AIR_FORM_REG && (nv->op == AIR_ADD || (nv->op == AIR_SUB && nv->a == pid)) &&
          (nv->a == pid || nv->b == pid)) {
        uint32_t other = (nv->a == pid) ? nv->b : nv->a;
        if (other < f->nv && f->v[other].op == AIR_IMM && !f->v[other].symbol_kind &&
            f->v[other].imm == 1 && air_int_width(nv->type) >= 32 &&
            iv_col == AIR_SSA_NONE) {
          iv_col = c;
          iv_init = init_v;
          iv_next = next_v;
          iv_step = (nv->op == AIR_ADD) ? 1 : -1;
          continue;
        }
      }
      if ((nv->op == AIR_ADD || nv->op == AIR_FADD || nv->op == AIR_OR ||
           nv->op == AIR_XOR || nv->op == AIR_AND) &&
          (nv->a == pid || nv->b == pid) && red_col == AIR_SSA_NONE) {
        red_col = c;
        red_init = init_v;
        red_next = next_v;
        red_op = nv->op;
      }
    }
    if (iv_col == AIR_SSA_NONE) continue;
    uint32_t iv_phi = hps + iv_col;

    /* Match latch exit comparison, verifying which JNZ arm continues the loop!
     * AIR JNZ convention: edge 0 = false (air_jnz_false), edge 1 = true (lb->target). */
    uint32_t t_blk = lb->target;
    uint32_t f_blk = air_jnz_false(lb, latch);
    int cont_on_true = -1;
    if (t_blk == hdr && f_blk == exit_blk) cont_on_true = 1;
    else if (f_blk == hdr && t_blk == exit_blk) cont_on_true = 0;
    else continue;

    const AirValue *cond = &f->v[lb->result];
    if (cond->op != AIR_ICMP || cond->form != AIR_FORM_REG) continue;
    uint32_t limit_id = AIR_SSA_NONE;
    int is_countdown = (iv_step == -1);
    if (cont_on_true) {
      if (is_countdown && cond->a == iv_next && cond->aux == AIR_CC_NE &&
          cond->b < f->nv && f->v[cond->b].op == AIR_IMM && f->v[cond->b].imm == 0) {
        limit_id = iv_init;
      } else if (!is_countdown && cond->a == iv_next &&
                 (cond->aux == AIR_CC_ULT || cond->aux == AIR_CC_SLT || cond->aux == AIR_CC_NE)) {
        limit_id = cond->b;
      } else {
        continue;
      }
    } else {
      /* False branch loops back; true branch exits -> require negated continuation test. */
      if (is_countdown && cond->a == iv_next && cond->aux == AIR_CC_EQ &&
          cond->b < f->nv && f->v[cond->b].op == AIR_IMM && f->v[cond->b].imm == 0) {
        limit_id = iv_init;
      } else if (!is_countdown && cond->a == iv_next &&
                 (cond->aux == AIR_CC_UGE || cond->aux == AIR_CC_SGE || cond->aux == AIR_CC_EQ)) {
        limit_id = cond->b;
      } else {
        continue;
      }
    }

    /* Inspect loop body memory accesses (single-block or header+body). */
    uint32_t body_blk = (lp->block_cnt == 1u) ? hdr : latch;
    const AirBlock *bb = &f->block[body_blk];
    uint32_t loads[2] = {0, 0}, stores[1] = {0};
    unsigned nld = 0, nst = 0;
    int bad = 0;
    for (uint32_t i = bb->start; i < bb->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_NOP) continue;
      if ((v->op == AIR_LOAD || v->op == AIR_STORE) &&
          (v->form != AIR_FORM_REG || v->mode || v->access_id)) { bad = 1; break; }
      if (v->op == AIR_CALL || v->op == AIR_RAW_ASM || v->op == AIR_ATOMIC_CAS ||
          v->op == AIR_ATOMIC_RMW || v->op == AIR_FENCE || air_mem_is_volatile(v)) {
        bad = 1; break;
      }
      if (v->op == AIR_LOAD) {
        if (nld < 2u) loads[nld++] = i; else { bad = 1; break; }
      } else if (v->op == AIR_STORE) {
        if (nst < 1u) stores[nst++] = i; else { bad = 1; break; }
      }
    }
    if (bad || (nld == 0 && nst == 0)) continue;

    /* Classify into FILL / COPY / MAP_BIN / REDUCE_SUM. */
    AirSsaVpPlan cand = {
      .loop_id = lid, .header = hdr, .preheader = pre, .latch = latch,
      .exit_blk = exit_blk, .pre_edge = pre_edge, .back_edge = back_edge,
      .iv_col = iv_col, .iv_phi = iv_phi, .iv_init = iv_init, .iv_next = iv_next,
      .limit_id = limit_id, .step = iv_step, .is_countdown = is_countdown,
      .red_col = red_col, .red_phi = (red_col != AIR_SSA_NONE) ? hps + red_col : AIR_SSA_NONE,
      .red_init = red_init, .red_next = red_next, .red_op = red_op
    };

    if (nst == 1u && nld == 0u && red_col == AIR_SSA_NONE) {
      const AirValue *sv = &f->v[stores[0]];
      unsigned w = (unsigned)(sv->aux & 15u);
      if (w != 1 && w != 2 && w != 4 && w != 8) continue;
      if (!air_ssavp_match_affine(f, sv->a, iv_phi, w, &cand.dst_base)) continue;
      cand.kind = AIR_SSAVP_FILL;
      cand.fill_val = sv->b;
      cand.elem_width = w;
      cand.elem_type = f->v[sv->b].type;
      cand.prefer_storage_op = (w == 1 && sv->aux == 1 && f->v[sv->b].op == AIR_IMM &&
                                !f->v[sv->b].symbol_kind);
    } else if (nst == 1u && nld == 1u && red_col == AIR_SSA_NONE) {
      const AirValue *sv = &f->v[stores[0]];
      const AirValue *lv = &f->v[loads[0]];
      unsigned w = (unsigned)(sv->aux & 15u);
      if (w != (unsigned)(lv->aux & 15u) || (w != 1 && w != 2 && w != 4 && w != 8)) continue;
      if (!air_ssavp_match_affine(f, sv->a, iv_phi, w, &cand.dst_base)) continue;
      if (!air_ssavp_match_affine(f, lv->a, iv_phi, w, &cand.src0_base)) continue;
      if (sv->b == loads[0]) {
        cand.kind = AIR_SSAVP_COPY;
      } else {
        const AirValue *bv = &f->v[sv->b];
        if ((bv->op == AIR_AND || bv->op == AIR_OR || bv->op == AIR_XOR ||
             bv->op == AIR_ADD || bv->op == AIR_SUB) &&
            (bv->a == loads[0] || bv->b == loads[0])) {
          cand.kind = AIR_SSAVP_MAP_BIN;
          cand.bin_op = bv->op;
          cand.src1_base = (bv->a == loads[0]) ? bv->b : bv->a;
        } else continue;
      }
      cand.elem_width = w;
      cand.elem_type = lv->type;
      AirAaAccess dacc = {0}, sacc = {0};
      int disj = aa && air_aa_wide_addr_access(aa, f, cand.dst_base, w, 1, &dacc) &&
                 air_aa_wide_addr_access(aa, f, cand.src0_base, w, 0, &sacc) &&
                 air_aa_access_disjoint(&dacc, &sacc);
      cand.need_alias_guard = !disj;
    } else if (nst == 0u && nld == 1u && red_col != AIR_SSA_NONE) {
      const AirValue *lv = &f->v[loads[0]];
      unsigned w = (unsigned)(lv->aux & 15u);
      if (w != 4 && w != 8) continue;
      if (!air_ssavp_match_affine(f, lv->a, iv_phi, w, &cand.src0_base)) continue;
      const AirValue *rv = &f->v[red_next];
      if (rv->a != loads[0] && rv->b != loads[0]) continue;
      cand.kind = AIR_SSAVP_REDUCE_SUM;
      cand.elem_width = w;
      cand.elem_type = lv->type;
    } else {
      continue;
    }

    /* 3. Choose vector width / UF via VPlan-lite's target cost model. */
    cand.vec_bytes = tm.max_vec_bytes >= 32u ? 32u : 16u;
    cand.vf = cand.vec_bytes / cand.elem_width;
    if (cand.vf < 2u) continue;
    cand.uf = (cand.kind == AIR_SSAVP_REDUCE_SUM) ? 2u : 1u;

    /* Cost check: charge guard, tail, reduction fold, and loop overhead. */
    unsigned sc_cost = (tm.sc_load * nld + tm.sc_store * nst + tm.sc_alu + tm.sc_loop) * cand.vf;
    unsigned vec_cost = tm.vec_lane + tm.vec_loop_ovh + (cand.need_alias_guard ? 2u : 0u);
    if (vec_cost >= sc_cost) continue;

    *plan = cand;
    return 1;
  }
  return 0;
}

/* Safe tail helper: emit `active = SETVL(rem)` feeding an explicit span-form
 * vector load/store (`AIR_FORM_SPAN`, `c = active` on store / `b = active` on load).
 * On IBM Z (s390x), guards `active > 0` before VLL/VSTL and passes `bytes - 1`! */
static inline uint32_t air_ssavp_emit_setvl_tail_load(AirSsaBuilder *b, AirType elem_ty,
                                                      uint32_t addr, uint32_t rem_lanes) {
  uint32_t active = air_ssa_b_emit(b, AIR_SVEC_SETVL, 0, AIR_U64, AIR_FORM_REG,
                                   rem_lanes, 0, 0, 0, (uint64_t)elem_ty);
  /* Explicitly bind `active` as the span operand of SVEC_LOAD! */
  return air_ssa_b_emit(b, AIR_SVEC_LOAD, 0, AIR_SVEC,
                        air_form_pack(AIR_FORM_SPAN, 0, AIR_IDX_EXT_NONE, 0),
                        addr, active, 0, 0, (uint64_t)elem_ty);
}

static inline uint32_t air_ssavp_emit_setvl_tail_store(AirSsaBuilder *b, AirType elem_ty,
                                                       uint32_t addr, uint32_t vec_val,
                                                       uint32_t rem_lanes) {
  uint32_t active = air_ssa_b_emit(b, AIR_SVEC_SETVL, 0, AIR_U64, AIR_FORM_REG,
                                   rem_lanes, 0, 0, 0, (uint64_t)elem_ty);
  return air_ssa_b_emit(b, AIR_SVEC_STORE, 0, AIR_U64,
                        air_form_pack(AIR_FORM_SPAN, 0, AIR_IDX_EXT_NONE, 0),
                        addr, vec_val, active, 0, (uint64_t)elem_ty);
}

typedef struct {
  uint32_t lo;
  uint32_t hi;
  int escaped;
} AirSsaVpEscapeCtx;

static inline void air_ssavp_escape_cb(uint32_t *slot, AirOperandRole role, void *ctx) {
  AirSsaVpEscapeCtx *ec = (AirSsaVpEscapeCtx *)ctx;
  (void)role;
  if (*slot >= ec->lo && *slot < ec->hi) ec->escaped = 1;
}

/* 4. Direct SSA VPlan-lite Executor.
 * Emits a guarded rich storage op (for byte FILL with constant byte) directly
 * in-place on verified single-block counted loops, proving that continuation
 * semantics and all live-outs outside the loop header are preserved. */
static inline int air_ssavp_execute_storage_fill(AirFunction *f, const AirSsaVpPlan *plan) {
  if (!f || !f->ssa_mode || !plan || plan->kind != AIR_SSAVP_FILL ||
      !plan->prefer_storage_op || plan->elem_width != 1u || plan->is_countdown)
    return 0;
  /* Single-block counted loop `for (i = 0; i < N; i++) dst[i] = byte_imm` where
   * N is a constant > 0, iv_init == 0, and exit_blk has 0 PHIs. */
  if (plan->header != plan->latch || plan->header >= f->nb || plan->exit_blk >= f->nb ||
      plan->pre_edge >= f->nedges || plan->back_edge >= f->nedges ||
      plan->dst_base >= f->nv || plan->iv_col != 0) return 0;
  const AirBlock *hb = &f->block[plan->header];
  uint32_t hps = air_block_param_start(hb);
  uint32_t hend = hb->end;
  if (plan->dst_base >= hps && plan->dst_base < hend) return 0;
  if (plan->fill_val >= hps && plan->fill_val < hend) return 0;
  if (plan->iv_init >= f->nv || f->v[plan->iv_init].op != AIR_IMM || f->v[plan->iv_init].imm != 0)
    return 0;
  if (plan->limit_id >= f->nv || f->v[plan->limit_id].op != AIR_IMM)
    return 0;
  uint64_t nbytes = f->v[plan->limit_id].imm;
  if (nbytes == 0 || nbytes > 128u || f->v[plan->limit_id].symbol_kind ||
      f->v[plan->iv_init].symbol_kind) return 0;
  if (air_block_nparams(&f->block[plan->exit_blk]) != 0) return 0;
  if (plan->fill_val >= f->nv || f->v[plan->fill_val].op != AIR_IMM ||
      f->v[plan->fill_val].symbol_kind) return 0;
  uint64_t byte_val = f->v[plan->fill_val].imm & 0xffu;

  /* Verify header has only the IV PHI and no extra side effects beyond the single STORE. */
  if (air_block_nparams(hb) != 1u) return 0;
  unsigned nstores = 0;
  for (uint32_t i = hb->start; i < hend; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_NOP) continue;
    if (v->op == AIR_STORE) {
      if (v->form != AIR_FORM_REG || v->mode || v->aux != 1 || v->b != plan->fill_val)
        return 0;
      nstores++;
      continue;
    }
    if (!air_val_is_pure(v) || air_val_has_effect(v)) return 0;
  }
  if (nstores != 1u) return 0;

  /* Prove NO value defined in header [hps..hend) escapes to any other block,
   * exit value, call argument, or outgoing edge tuple outside header's backedge! */
  AirSsaVpEscapeCtx ec = {.lo = hps, .hi = hend, .escaped = 0};
  for (uint32_t k = 0; k < f->nb; k++) {
    if (k == plan->header) continue;
    const AirBlock *bk = &f->block[k];
    for (uint32_t i = bk->start; i < bk->end; i++) {
      if (f->v[i].op == AIR_NOP) continue;
      air_val_walk_uses_mut(f, i, air_ssavp_escape_cb, &ec);
      if (ec.escaped) return 0;
    }
    if (air_exit_has_value(bk->exit) && bk->result >= hps && bk->result < hend)
      return 0;
    uint32_t ef = air_block_edge_first(bk);
    if (ef != AIR_SSA_NONE && f->edge_arg_off && f->edge_args) {
      unsigned ned = 0;
      if (!air_flow_edge_count(f, k, 0, 0, &ned)) return 0;
      for (unsigned j = 0; j < ned; j++) {
        if (air_flow_edge_at(f, k, j, NULL, 0) == plan->header && ef + j != plan->pre_edge)
          return 0;
        uint32_t a0 = f->edge_arg_off[ef + j], a1 = f->edge_arg_off[ef + j + 1u];
        for (uint32_t a = a0; a < a1; a++) {
          uint32_t u = f->edge_args[a];
          if (u >= hps && u < hend) return 0;
        }
      }
    }
  }

  /* Compaction commits only on success. Keep the small edited range and
   * the single remaining incoming argument for rollback on allocation failure. */
  AirBlock saved = *hb;
  size_t bytes = (size_t)(hend - hps) * sizeof(AirValue);
  AirValue *rows = (AirValue *)malloc(bytes);
  if (!rows) return 0;
  memcpy(rows, f->v + hps, bytes);
  uint32_t pre_arg = f->edge_arg_off[plan->pre_edge];
  uint32_t saved_arg = f->edge_args[pre_arg];
  for (uint32_t i = hb->start; i < hend; i++) {
    if (f->v[i].op == AIR_STORE) {
      /* Replace the single-byte store in-place with AIR_MEMORY(FILL_BYTE, nbytes). */
      f->v[i] = (AirValue){
        .op = AIR_MEMORY, .type = AIR_U64, .a = plan->dst_base,
        .aux = air_memory_aux(AIR_MEM_FILL_BYTE, (unsigned)byte_val),
        .imm = nbytes, .line = f->v[i].line
      };
    } else if (f->v[i].op != AIR_NOP) {
      air_make_nop(&f->v[i]);
    }
  }
  /* Turn header into a single-execution block jumping straight to exit_blk,
   * erase the now-unused IV PHI column, and rewrite edge tuples cleanly. */
  AirBlock *hbm = &f->block[plan->header];
  uint32_t ef = air_block_edge_first(hbm);
  uint32_t exit_arm = (hbm->target == plan->exit_blk) ? 1u : 0u;
  hbm->exit = AIR_JMP;
  hbm->target = plan->exit_blk;
  hbm->result = 0;
  air_block_clear_jnz_false(hbm);
  if (ef != AIR_SSA_NONE && ef + exit_arm < f->nedges) {
    /* Point edge_first to the surviving exit_blk edge (0 args). */
    hbm->edge_first = ef + exit_arm;
  }
  int ok = air_ssa_erase_phi(f, plan->header, plan->iv_col) && air_ssa_compact(f);
  if (!ok) {
    *hbm = saved;
    memcpy(f->v + hps, rows, bytes);
    f->edge_args[pre_arg] = saved_arg;
  }
  free(rows);
  return ok;
}
