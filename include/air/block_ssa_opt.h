/* Unified target-independent sparse fixpoint optimizer over canonical AirSsa:
 *   1. Sparse Conditional Constant Propagation (SCCP) + JNZ/SWITCH folding +
 *      unreachable-edge pruning & trivial phi simplification
 *   2. Dominator-scoped Global Value Numbering (GVN) + algebraic identities
 *      (cross-block reuse across guards, e.g. `r << 5`, address calcs, casts)
 *   3. Dominated/alias load forwarding + redundant/dead store elimination
 *      (`block_mem_opt.h` over `AirAaFacts` + `AirFlow` dominators)
 *   4. Unified SSA LICM over `AirLoopInfo` (innermost-to-outermost, lazy
 *      preheader edge splitting, pure ops + alias-proved invariant loads)
 *
 * All four phases operate directly on `AirSsa` with zero `memmove` array
 * shifting and compose cleanly for x86-64, AArch64, RV64, s390x, E2K, Wasm.
 */
#pragma once

#include "block_mem_opt.h"
#include "block_spl_mem_pre.h"

typedef struct {
  unsigned max_rounds;     /* 0 defaults to 2 */
  int enable_sccp;         /* 1 = enabled */
  int enable_gvn;          /* 1 = enabled */
  int enable_mem_opt;      /* 1 = enabled */
  int enable_licm;         /* 1 = enabled */
  int enable_licm_loads;   /* 1 = hoist proven-safe loop-invariant loads */
  int enable_frame_loop_cells; /* explicit native frame cell forwarding trial */
  int enable_spl_mem_pre; /* explicit structured region trial; append for legacy initializers */
  int enable_total_call_licm; /* entered-only certified scalar calls */
  int require_total_call_win; /* newly admitted call-only functions */
} AirSsaOptConfig;

typedef struct {
  unsigned rounds;
  unsigned sccp_consts;
  unsigned sccp_branches;
  unsigned sccp_phis;
  unsigned gvn_reused;
  unsigned gvn_identities;
  unsigned mem_loads_fwd;
  unsigned mem_store_to_load;
  unsigned mem_stores_dead;
  unsigned licm_hoists;
  unsigned licm_loads;
  unsigned licm_splits;
  unsigned interval_guards;
  unsigned frame_loop_cells;
  unsigned spl_mem_pre;
  unsigned spl_mem_loop;
  unsigned pure_call_cse, pure_call_hoists;
} AirSsaOptStats;

static inline AirSsaOptConfig air_ssa_opt_config_default(void) {
  return (AirSsaOptConfig){
      .max_rounds = 2u,
      .enable_sccp = 1,
      .enable_gvn = 1,
      .enable_mem_opt = 1,
      .enable_licm = 1,
      .enable_licm_loads = 1,
  };
}

/* ---------------------------------------------------------------------------
 * Phase 1: Sparse Conditional Constant Propagation (SCCP) + CFG Cleanup
 * ------------------------------------------------------------------------- */

/* Keep the exact three-state meet, but update the resident cell directly
 * instead of passing/returning 16-byte aggregates for each solver visit.
 * Return true only if the logical fields changed. */
static inline int air_ssa_clat_merge(AirConstLat *dst, const AirConstLat *src) {
  if (dst->kind == AIR_CLAT_UNSEEN) {
    if (dst->kind == src->kind && dst->type == src->type && dst->imm == src->imm)
      return 0;
    dst->kind = src->kind;
    dst->type = src->type;
    dst->imm = src->imm;
    return 1;
  }
  if (src->kind == AIR_CLAT_UNSEEN ||
      (dst->kind == AIR_CLAT_CONST && src->kind == AIR_CLAT_CONST &&
       dst->type == src->type && dst->imm == src->imm)) return 0;
  if (dst->kind == AIR_CLAT_OVER && dst->type == AIR_I64 && !dst->imm) return 0;
  dst->kind = AIR_CLAT_OVER;
  dst->type = AIR_I64;
  dst->imm = 0;
  return 1;
}

/* Evaluate and meet directly into the resident zero-initialized cell. OVER
 * is absorbing, and only CONST carries an instruction-typed payload. The
 * phi meet remains fully general. This avoids returning a 16-byte temporary
 * on every solver visit (including for loads, arguments and unknowns). */
static inline int air_ssa_sccp_update_inst(const AirSsaVal *v,
                                           AirConstLat *lat, AirValueId id) {
  AirConstLat *dst = &lat[id];
  if (dst->kind == AIR_CLAT_OVER) return 0;
  uint64_t bits;
  if (v->symbol_kind != AIR_SYMBOL_NONE) goto set_over;
  if (v->op == AIR_IMM) {
    unsigned width = air_int_width(v->type);
    if (width == 64u || width == 32u || v->type == AIR_BOOL) {
      bits = (width == 32u)
          ? (v->type == AIR_I32 ? (uint64_t)(int64_t)(int32_t)v->imm : (uint32_t)v->imm)
          : v->imm;
      goto set_constant;
    }
    goto set_over;
  }
  if (v->op == AIR_ARG || v->op == AIR_VGET || v->op == AIR_LOAD ||
      v->op == AIR_CALL || v->op == AIR_FRAME_ADDR || v->op == AIR_DATA_ADDR ||
      v->op == AIR_SHORT_ADDR || v->op == AIR_STACK_ALLOC ||
      air_has_side_effect(v->op)) {
    goto set_over;
  }
  int ar = air_arity(v->op);
  if (ar <= 0) {
    goto set_over;
  }
  /* SCCP's use rebuild canonicalizes every reachable operand before the
   * analysis; forwarding links are unchanged until the commit phase. */
  AirValueId a_id = v->a;
  AirValueId b_id = ar >= 2 ? v->b : 0;
  AirValueId c_id = ar == 3 ? v->c : 0;
  static const AirConstLat over = {.kind = AIR_CLAT_OVER};
  const AirConstLat *lx = a_id ? lat + a_id : &over;
  const AirConstLat *ly = b_id ? lat + b_id : &over;
  const AirConstLat *lz = c_id ? lat + c_id : &over;

  if (v->op == AIR_SELECT) {
    if (lx->kind == AIR_CLAT_UNSEEN) return 0;
    if (lx->kind == AIR_CLAT_CONST) {
      const AirConstLat *chosen = lx->imm ? ly : lz;
      if (chosen->kind == AIR_CLAT_CONST && chosen->type == v->type) {
        bits = chosen->imm;
        goto set_constant;
      }
      if (chosen->kind == AIR_CLAT_UNSEEN) return 0;
      goto set_over;
    }
    if (ly->kind == AIR_CLAT_CONST && lz->kind == AIR_CLAT_CONST &&
        ly->imm == lz->imm && ly->type == v->type && lz->type == v->type) {
      bits = ly->imm;
      goto set_constant;
    }
    goto set_over;
  }

  if (lx->kind == AIR_CLAT_UNSEEN || (ar >= 2 && ly->kind == AIR_CLAT_UNSEEN) ||
      (ar == 3 && lz->kind == AIR_CLAT_UNSEEN)) {
    return 0;
  }
  if (lx->kind == AIR_CLAT_OVER || (ar >= 2 && ly->kind == AIR_CLAT_OVER) ||
      (ar == 3 && lz->kind == AIR_CLAT_OVER)) {
    goto set_over;
  }
  /* Fold exact 64-bit, 32-bit, and boolean ops. */
  unsigned vw = air_int_width(v->type);
  unsigned xw = air_int_width(lx->type);
  unsigned yw = ar >= 2 ? air_int_width(ly->type) : 0u;
  if (vw != 64u && vw != 32u && v->type != AIR_BOOL) {
    goto set_over;
  }
  if (xw != 64u && xw != 32u && lx->type != AIR_BOOL) {
    goto set_over;
  }
  if (ar >= 2 && yw != 64u && yw != 32u && ly->type != AIR_BOOL) {
    goto set_over;
  }
  uint64_t folded = 0;
  if (v->op == AIR_ICMP) {
    unsigned cw = (lx->type == AIR_BOOL && ly->type == AIR_BOOL) ? 64u :
                  (xw == yw && (xw == 64u || xw == 32u)) ? xw : 0u;
    if (cw && (unsigned)v->aux <= (unsigned)AIR_CC_UGE) {
      folded = air_eval_icmp_width((AirCc)v->aux, cw, lx->imm, ly->imm);
      goto constant;
    }
  } else if (ar == 2 && (vw == 64u || vw == 32u) && xw == vw && yw == vw &&
             air_eval_bin_width(v->op, vw, lx->imm, ly->imm, 1, &folded)) {
    if (v->type == AIR_I32) folded = (uint64_t)(int64_t)(int32_t)folded;
    goto constant;
  } else if (ar == 1 && (vw == 64u || v->type == AIR_BOOL) &&
             (xw == 64u || lx->type == AIR_BOOL) &&
             v->op != AIR_X64_ROR_IMM && v->op != AIR_X64_CTZ &&
             air_eval_un(v->op, v->aux, lx->imm, &folded)) {
    goto constant;
  }
  goto set_over;
 constant:
  bits = folded;
 set_constant:
  if (dst->kind == AIR_CLAT_UNSEEN) {
    dst->kind = AIR_CLAT_CONST;
    dst->type = v->type;
    dst->imm = bits;
    return 1;
  }
  if (dst->type == v->type && dst->imm == bits) return 0;
 set_over:
  dst->kind = AIR_CLAT_OVER;
  dst->type = AIR_I64;
  dst->imm = 0;
  return 1;
}

/* Use precisely the same switch key domain and edge ordinal during initial
 * visitation, phi/user notification and final branch folding. BOOL is a
 * valid switch selector even though air_int_width(BOOL) is zero. */
static inline int air_ssa_switch_const_key(const AirConstLat *lat) {
  return lat->kind == AIR_CLAT_CONST &&
         (air_int_width(lat->type) == 64u || lat->type == AIR_BOOL);
}

static inline unsigned air_ssa_switch_ordinal(const AirSsa *ssa,
                                               const AirSwitch *sw,
                                               uint64_t key) {
  for (unsigned j = 0; j < sw->count; j++) {
    const AirSwitchCase *c = &ssa->switch_cases[sw->start + j];
    if ((uint64_t)(key - c->key) <= c->span) return 1u + j;
  }
  return 0u; /* default is first in forward CSR */
}

static inline int air_ssa_sccp_pass(AirSsa *ssa, AirSsaOptStats *stats) {
  if (!ssa || !ssa->flow.idom || !air_ssa_rebuild_uses(ssa)) return 0;
  const AirFlow *g = &ssa->flow;
  unsigned nb = ssa->nb, nv = ssa->nvals, ne = g->off[nb];

  size_t ne_sz = ne ? (size_t)ne : 1u;
  AirConstLat *lat = (AirConstLat *)calloc((size_t)nv + 1u, sizeof *lat);
  uint8_t *flags_buf = (uint8_t *)calloc((size_t)nb + ne_sz + (size_t)nv + 1u, 1);
  AirValueId *q_buf = (AirValueId *)malloc(((size_t)ne + nb + nv + 4u) * sizeof *q_buf);
  if (!lat || !flags_buf || !q_buf) {
    free(lat); free(flags_buf); free(q_buf);
    return 0;
  }
  uint8_t *blk_exec = flags_buf;
  uint8_t *edge_exec = blk_exec + nb;
  uint8_t *val_in_q = edge_exec + ne_sz;
  AirBlockId *cfg_q = q_buf;
  AirValueId *ssa_q = cfg_q + (ne + nb + 2u);

  unsigned cfg_h = 0, cfg_t = 0, ssa_h = 0, ssa_t = 0;
  unsigned ssa_qcap = nv + 2u;

#define SCCP_PUSH_VAL(id_)                                                    \
  do {                                                                        \
    AirValueId vid_ = (id_);                                                  \
    if (vid_ && !val_in_q[vid_] && lat[vid_].kind != AIR_CLAT_OVER) {         \
      val_in_q[vid_] = 1;                                                     \
      ssa_q[ssa_t++] = vid_;                                                  \
      if (ssa_t == ssa_qcap) ssa_t = 0;                                       \
    }                                                                         \
  } while (0)

#define SCCP_MARK_EDGE(e_)                                                    \
  do {                                                                        \
    unsigned ed_ = (e_);                                                      \
    if (!edge_exec[ed_]) {                                                    \
      edge_exec[ed_] = 1;                                                     \
      AirBlockId dst_ = g->to[ed_];                                           \
      if (!blk_exec[dst_]) {                                                  \
        blk_exec[dst_] = 1;                                                   \
        cfg_q[cfg_t++] = dst_;                                                \
      } else {                                                                \
        for (AirValueId pp_ = ssa->blocks[dst_].first_phi; pp_;               \
             pp_ = ssa->vals[pp_].next)                                       \
          SCCP_PUSH_VAL(pp_);                                                 \
      }                                                                       \
    }                                                                         \
  } while (0)

  blk_exec[0] = 1;
  cfg_q[cfg_t++] = 0;

  unsigned budget = 16u * (nv + nb + ne + 32u);
  while ((cfg_h < cfg_t || ssa_h != ssa_t) && budget) {
    while (cfg_h < cfg_t && budget) {
      budget--;
      AirBlockId b = cfg_q[cfg_h++];
      const AirSsaBlock *bb = &ssa->blocks[b];
      for (AirValueId p = bb->first_phi; p; p = ssa->vals[p].next)
        SCCP_PUSH_VAL(p);
      for (AirValueId id = bb->first_inst; id; id = ssa->vals[id].next) {
        if (air_ssa_sccp_update_inst(&ssa->vals[id], lat, id)) {
          for (uint32_t u = ssa->use_head[id]; u; u = ssa->uses[u].next) {
            AirValueId user = ssa->uses[u].user;
            if (user) {
              AirBlockId ub = ssa->vals[user].block;
              if (blk_exec[ub] &&
                  (ub != b || ssa->vals[user].kind == AIR_SSA_KIND_PHI))
                SCCP_PUSH_VAL(user);
            }
          }
        }
      }
      /* Mark executable outgoing edges from block b. */
      unsigned first = g->off[b], end = g->off[b + 1u];
      if (bb->exit == AIR_JMP || bb->exit == AIR_NEXT) {
        if (first < end) SCCP_MARK_EDGE(first);
      } else if (bb->exit == AIR_JNZ) {
        AirValueId cond = bb->result;
        AirConstLat cl = cond ? lat[cond] : (AirConstLat){.kind = AIR_CLAT_OVER};
        if (cl.kind == AIR_CLAT_CONST &&
            (air_int_width(cl.type) == 64u || air_int_width(cl.type) == 32u ||
             cl.type == AIR_BOOL)) {
          uint64_t cv = (air_int_width(cl.type) == 32u) ? (uint32_t)cl.imm : cl.imm;
          /* Edge 0 = false, Edge 1 = true (matching block_flow.h). */
          SCCP_MARK_EDGE(cv ? first + 1u : first);
        } else if (cl.kind == AIR_CLAT_OVER) {
          SCCP_MARK_EDGE(first);
          SCCP_MARK_EDGE(first + 1u);
        }
      } else if (bb->exit == AIR_SWITCH) {
        AirValueId key = bb->result;
        AirConstLat kl = key ? lat[key] : (AirConstLat){.kind = AIR_CLAT_OVER};
        if (air_ssa_switch_const_key(&kl)) {
          const AirSwitch *sw = &ssa->switches[bb->target];
          SCCP_MARK_EDGE(first + air_ssa_switch_ordinal(ssa, sw, kl.imm));
        } else if (kl.kind != AIR_CLAT_UNSEEN) {
          for (unsigned e = first; e < end; e++) SCCP_MARK_EDGE(e);
        }
      }
    }

    while (ssa_h != ssa_t && budget) {
      budget--;
      AirValueId id = ssa_q[ssa_h++];
      if (ssa_h == ssa_qcap) ssa_h = 0;
      val_in_q[id] = 0;
      const AirSsaVal *v = &ssa->vals[id];
      /* OVER is absorbing in the solver's lattice. Keep the queue pop and
       * budget accounting exactly as before, but no reevaluation can change
       * this cell or wake any of its users. */
      if (lat[id].kind == AIR_CLAT_OVER || v->dead || !blk_exec[v->block]) continue;

      int changed;
      if (v->kind == AIR_SSA_KIND_PHI) {
        AirConstLat next = {0};
        for (uint32_t j = 0; j < v->arg_count; j++) {
          const AirSsaPhiArg *arg = &ssa->phi_args[v->arg_first + j];
          if (arg->edge < ne && edge_exec[arg->edge]) {
            AirValueId av = arg->val;
            if (av) {
              air_ssa_clat_merge(&next, &lat[av]);
              if (next.kind == AIR_CLAT_OVER) break;
            }
          }
        }
        changed = air_ssa_clat_merge(&lat[id], &next);
      } else {
        changed = air_ssa_sccp_update_inst(v, lat, id);
      }
      if (changed) {
        const AirConstLat *merged = &lat[id];
        for (uint32_t u = ssa->use_head[id]; u; u = ssa->uses[u].next) {
          AirValueId user = ssa->uses[u].user;
          if (user) {
            if (blk_exec[ssa->vals[user].block]) SCCP_PUSH_VAL(user);
          } else {
            AirBlockId ub = ssa->uses[u].block;
            if (!blk_exec[ub]) continue;
            const AirSsaBlock *ubb = &ssa->blocks[ub];
            unsigned first = g->off[ub], end = g->off[ub + 1u];
            if (ubb->exit == AIR_JNZ) {
              if (merged->kind == AIR_CLAT_CONST &&
                  (air_int_width(merged->type) == 64u ||
                   air_int_width(merged->type) == 32u ||
                   merged->type == AIR_BOOL)) {
                uint64_t cv = (air_int_width(merged->type) == 32u)
                                  ? (uint32_t)merged->imm : merged->imm;
                SCCP_MARK_EDGE(cv ? first + 1u : first);
              } else if (merged->kind == AIR_CLAT_OVER) {
                SCCP_MARK_EDGE(first);
                SCCP_MARK_EDGE(first + 1u);
              }
            } else if (ubb->exit == AIR_SWITCH) {
              if (air_ssa_switch_const_key(merged)) {
                const AirSwitch *sw = &ssa->switches[ubb->target];
                SCCP_MARK_EDGE(first + air_ssa_switch_ordinal(ssa, sw, merged->imm));
              } else if (merged->kind != AIR_CLAT_UNSEEN) {
                for (unsigned e = first; e < end; e++) SCCP_MARK_EDGE(e);
              }
            }
          }
        }
      }
    }
  }
#undef SCCP_PUSH_VAL
#undef SCCP_MARK_EDGE

  int changed = 0, cfg_changed = 0;
  /* Commit constant values and branches only if SCCP reached fixpoint. */
  if (cfg_h == cfg_t && ssa_h == ssa_t) {
    /* Fold terminators using the immutable analysis snapshot, before any
     * phi replacement can redirect operands to newly allocated values. */
    for (unsigned b = 0; b < nb; b++) {
      if (!blk_exec[b]) continue;
      AirSsaBlock *bb = &ssa->blocks[b];
      if (bb->exit == AIR_JNZ) {
        AirValueId cond = air_ssa_root(ssa, bb->result);
        if (bb->target == bb->target_false) {
          bb->exit = AIR_JMP;
          bb->result = 0;
          bb->target_false = 0;
          cfg_changed = changed = 1;
          stats->sccp_branches++;
        } else if (cond && lat[cond].kind == AIR_CLAT_CONST &&
                   (air_int_width(lat[cond].type) == 64u ||
                    air_int_width(lat[cond].type) == 32u ||
                    lat[cond].type == AIR_BOOL)) {
          uint64_t cv = (air_int_width(lat[cond].type) == 32u)
                            ? (uint32_t)lat[cond].imm : lat[cond].imm;
          AirBlockId taken = cv ? bb->target : bb->target_false;
          bb->exit = AIR_JMP;
          bb->target = taken;
          bb->target_false = 0;
          bb->result = 0;
          cfg_changed = changed = 1;
          stats->sccp_branches++;
        }
      } else if (bb->exit == AIR_SWITCH) {
        AirValueId key = air_ssa_root(ssa, bb->result);
        if (key && air_ssa_switch_const_key(&lat[key])) {
          const AirSwitch *sw = &ssa->switches[bb->target];
          unsigned ord = air_ssa_switch_ordinal(ssa, sw, lat[key].imm);
          AirBlockId taken = ord ? ssa->switch_cases[sw->start + ord - 1u].block
                                 : sw->default_block;
          bb->exit = AIR_JMP;
          bb->target = taken;
          bb->target_false = 0;
          bb->result = 0;
          cfg_changed = changed = 1;
          stats->sccp_branches++;
        }
      }

    }

    /* Materialize constant phis only after every terminator was folded. */
    for (unsigned b = 0; b < nb; b++) {
      if (!blk_exec[b]) continue;
      AirSsaBlock *bb = &ssa->blocks[b];
      for (AirValueId p = bb->first_phi; p;) {
        AirValueId nxt = ssa->vals[p].next;
        AirSsaVal *pv = &ssa->vals[p];
        if (!ssa->use_head[p]) {
          air_ssa_unlink_phi(ssa, p);
          pv->dead = 1;
          if (ssa->nphis) ssa->nphis--;
          p = nxt;
          continue;
        }
        if (lat[p].kind == AIR_CLAT_CONST && lat[p].type == pv->type) {
          AirValueId imm_id = air_ssa_add_inst(
              ssa, b, (AirSsaVal){.op = AIR_IMM, .type = pv->type,
                                  .imm = lat[p].imm, .line = bb->line});
          if (imm_id) {
            /* Insert the new constant at the front of block b so all users see it. */
            air_ssa_unlink_inst(ssa, imm_id);
            ssa->vals[imm_id].prev = 0;
            ssa->vals[imm_id].next = bb->first_inst;
            if (bb->first_inst) ssa->vals[bb->first_inst].prev = imm_id;
            else bb->last_inst = imm_id;
            bb->first_inst = imm_id;
            air_ssa_replace_with(ssa, p, imm_id);
            stats->sccp_consts++;
            stats->sccp_phis++;
            changed = 1;
          }
          p = nxt;
          continue;
        }
        /* Check for trivial phi over executable incoming edges! */
        AirValueId unique = 0;
        int trivial = 1;
        for (uint32_t j = 0; j < pv->arg_count; j++) {
          const AirSsaPhiArg *arg = &ssa->phi_args[pv->arg_first + j];
          if (arg->edge < ne && !edge_exec[arg->edge]) continue;
          AirValueId av = air_ssa_root(ssa, arg->val);
          if (av == p) continue;
          if (!unique) unique = av;
          else if (unique != av) { trivial = 0; break; }
        }
        if (trivial && unique && unique != p &&
            ssa->vals[unique].type == pv->type &&
            ssa->vals[unique].vec_bytes == pv->vec_bytes &&
            air_flow_dominates(g, ssa->vals[unique].block, b) &&
            (ssa->vals[unique].block != b || ssa->vals[unique].kind == AIR_SSA_KIND_PHI)) {
          air_ssa_replace_with(ssa, p, unique);
          stats->sccp_phis++;
          changed = 1;
        }
        p = nxt;
      }

      /* 3. Replace pure instructions proven constant with AIR_IMM in place. */
      for (AirValueId id = bb->first_inst; id; id = ssa->vals[id].next) {
        AirSsaVal *v = &ssa->vals[id];
        if (id > nv || v->dead || v->op == AIR_IMM || !ssa->use_head[id] || v->op == AIR_VSET ||
            v->op == AIR_ARG || air_ssa_inst_is_root(ssa, v))
          continue;
        if (lat[id].kind == AIR_CLAT_CONST && lat[id].type == v->type) {
          v->op = AIR_IMM;
          v->imm = lat[id].imm;
          v->a = v->b = v->c = 0;
          v->aux = 0;
          v->symbol_kind = AIR_SYMBOL_NONE;
          v->symbol_id = 0;
          v->orig_id = 0;
          v->debug_location = 0;
          stats->sccp_consts++;
          changed = 1;
        }
      }
    }
  }

  free(lat); free(flags_buf); free(q_buf);

  if (cfg_changed) {
    /* Rebuild flow CSR and compact surviving phi arguments to match new edges! */
    if (!air_ssa_rebuild_flow(ssa)) return -1;
    const AirFlow *ng = &ssa->flow;
    for (unsigned b = 0; b < ssa->nb; b++) {
      if (!ng->reachable[b]) continue;
      /* Map (pred) -> new forward edge index for edges into b. */
      for (AirValueId p = ssa->blocks[b].first_phi; p;) {
        AirValueId nxt = ssa->vals[p].next;
        AirSsaVal *pv = &ssa->vals[p];
        if (pv->dead) { p = nxt; continue; }
        /* Compact phi_args to keep one entry per reachable incoming edge in ng. */
        int count = air_ssa_remap_phi_inputs(ssa, pv, b);
        if (count < 0) return -1;
        uint32_t w = (uint32_t)count;
        /* If phi now has 1 unique non-self arg, collapse immediately! */
        AirValueId uniq = 0;
        int triv = 1;
        for (uint32_t k = 0; k < w; k++) {
          AirValueId av = ssa->phi_args[pv->arg_first + k].val;
          if (av == p) continue;
          if (!uniq) uniq = av;
          else if (uniq != av) { triv = 0; break; }
        }
        if (triv && uniq && uniq != p && ssa->vals[uniq].type == pv->type &&
            ssa->vals[uniq].vec_bytes == pv->vec_bytes &&
            air_flow_dominates(ng, ssa->vals[uniq].block, b) &&
            (ssa->vals[uniq].block != b || ssa->vals[uniq].kind == AIR_SSA_KIND_PHI)) {
          air_ssa_replace_with(ssa, p, uniq);
          stats->sccp_phis++;
        }
        p = nxt;
      }
    }
  }
  if (changed) { ssa->uses_valid = 0; ssa->pruned_clean = 0; }
  return changed;
}

/* ---------------------------------------------------------------------------
 * Phase 2: Dominator-Scoped GVN + Algebraic Identities
 * ------------------------------------------------------------------------- */

typedef struct {
  uint64_t imm;
  uint32_t op, type, aux;
  AirValueId a, b, c;
  uint8_t vec_bytes;
} AirSsaGvnKey;

typedef struct {
  uint32_t slot;
  AirValueId prev_val;
} AirSsaGvnUndo;

static inline int air_ssa_gvn_is_pure(const AirSsaVal *v) {
  if (v->dead || v->kind != AIR_SSA_KIND_INST ||
      v->symbol_kind != AIR_SYMBOL_NONE)
    return 0;
  switch (v->op) {
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI:
  case AIR_AND: case AIR_OR: case AIR_XOR:
  case AIR_SHL: case AIR_SHR: case AIR_SAR:
  case AIR_NEG: case AIR_BNOT: case AIR_ZERO:
  case AIR_SEXT: case AIR_ZEXT: case AIR_ICMP: case AIR_SELECT:
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
  case AIR_FNEG: case AIR_FABS: case AIR_FSQRT: case AIR_FCMP:
  case AIR_FCONVERT: case AIR_I2F: case AIR_U2F: case AIR_F2I: case AIR_F2U:
  case AIR_BITCAST_I2F: case AIR_BITCAST_F2I:
  case AIR_X64_ROR_IMM: case AIR_X64_CTZ: case AIR_X64_TZCNT:
  case AIR_X64_BSR32: case AIR_X64_BSR64: case AIR_X64_BMI: case AIR_X64_CRC32:
    return 1;
  default:
    return 0;
  }
}

/* Algebraic simplifications preserving exact type and width semantics.
 * Returns replacement AirValueId (existing value) or 0 if none. */
static inline AirValueId air_ssa_simplify_rooted_identity(AirSsa *ssa, int ar,
                                                   AirSsaVal *v,
                                                   int *const_folded) {
  *const_folded = 0;
  if (v->symbol_kind != AIR_SYMBOL_NONE || air_int_width(v->type) != 64u)
    return 0;
  if (ar == 1) {
    AirValueId a = v->a;
    const AirSsaVal *va = &ssa->vals[a];
    if ((v->op == AIR_ZEXT || v->op == AIR_SEXT) &&
        va->kind == AIR_SSA_KIND_INST && va->op == v->op &&
        va->aux <= v->aux && va->type == v->type)
      return a;
    return 0;
  }
  if (ar == 2) {
    AirValueId a = v->a;
    AirValueId b = v->b;
    uint64_t ca = 0, cb = 0;
    int has_a = air_ssa_is_const_i64_root(ssa, a, &ca);
    int has_b = air_ssa_is_const_i64_root(ssa, b, &cb);
    int same_ta = ssa->vals[a].type == v->type;
    int same_tb = ssa->vals[b].type == v->type;
    switch (v->op) {
    case AIR_ADD:
      if (has_a && ca == 0 && same_tb) return b;
      if (has_b && cb == 0 && same_ta) return a;
      break;
    case AIR_SUB:
      if (has_b && cb == 0 && same_ta) return a;
      if (a == b) { v->op = AIR_IMM; v->imm = 0; v->a = v->b = v->aux = 0; v->orig_id = 0; v->debug_location = 0; *const_folded = 1; return 0; }
      break;
    case AIR_MUL:
      if (has_a && ca == 1 && same_tb) return b;
      if (has_b && cb == 1 && same_ta) return a;
      if ((has_a && ca == 0) || (has_b && cb == 0)) {
        v->op = AIR_IMM; v->imm = 0; v->a = v->b = v->aux = 0; v->orig_id = 0; v->debug_location = 0; *const_folded = 1; return 0;
      }
      break;
    case AIR_AND:
      if (a == b && same_ta) return a;
      if (has_a && ca == UINT64_MAX && same_tb) return b;
      if (has_b && cb == UINT64_MAX && same_ta) return a;
      if ((has_a && ca == 0) || (has_b && cb == 0)) {
        v->op = AIR_IMM; v->imm = 0; v->a = v->b = v->aux = 0; v->orig_id = 0; v->debug_location = 0; *const_folded = 1; return 0;
      }
      break;
    case AIR_OR:
      if (a == b && same_ta) return a;
      if (has_a && ca == 0 && same_tb) return b;
      if (has_b && cb == 0 && same_ta) return a;
      if ((has_a && ca == UINT64_MAX) || (has_b && cb == UINT64_MAX)) {
        v->op = AIR_IMM; v->imm = UINT64_MAX; v->a = v->b = v->aux = 0; v->orig_id = 0; v->debug_location = 0; *const_folded = 1; return 0;
      }
      break;
    case AIR_XOR:
      if (has_a && ca == 0 && same_tb) return b;
      if (has_b && cb == 0 && same_ta) return a;
      if (a == b) { v->op = AIR_IMM; v->imm = 0; v->a = v->b = v->aux = 0; v->orig_id = 0; v->debug_location = 0; *const_folded = 1; return 0; }
      break;
    case AIR_SHL: case AIR_SHR: case AIR_SAR:
      if (has_b && cb == 0 && same_ta) return a;
      break;
    case AIR_ICMP:
      if (a == b) {
        uint64_t r = air_eval_icmp_width((AirCc)v->aux, 64u, 0, 0);
        v->op = AIR_IMM; v->imm = r; v->a = v->b = v->aux = 0; v->orig_id = 0; v->debug_location = 0; *const_folded = 1; return 0;
      }
      break;
    default:
      break;
    }
  } else if (ar == 3 && v->op == AIR_SELECT) {
    AirValueId b = v->b;
    AirValueId c = v->c;
    if (b == c && ssa->vals[b].type == v->type) return b;
  }
  return 0;
}

static inline int air_ssa_gvn_allow_cross_block(const AirSsa *ssa,
                                                const AirSsaVal *v) {
  switch (v->op) {
  /* Keep cheap locally-foldable ops (base+disp32 addressing, cmp+jcc fusion,
   * narrow extensions) local unless reused in the same block, avoiding new
   * cross-block live ranges and callee-saved register pressure. */
  case AIR_ICMP:
  case AIR_FCMP:
  case AIR_ZERO:
  case AIR_ZEXT:
  case AIR_SEXT:
    return 0;
  case AIR_ADD:
  case AIR_SUB: {
    uint64_t imm = 0;
    if (air_ssa_is_const_i64_root(ssa, v->b, &imm) &&
        (int64_t)imm >= INT32_MIN && (int64_t)imm <= INT32_MAX)
      return 0;
    if (v->op == AIR_ADD && air_ssa_is_const_i64_root(ssa, v->a, &imm) &&
        (int64_t)imm >= INT32_MIN && (int64_t)imm <= INT32_MAX)
      return 0;
    return 1;
  }
  default:
    return 1;
  }
}
static inline uint32_t air_ssa_gvn_hash(const AirSsaGvnKey *k) {
  uint32_t h = 2166136261u;
  h = (h ^ k->op) * 16777619u;
  h = (h ^ k->type) * 16777619u;
  h = (h ^ k->aux) * 16777619u;
  h = (h ^ k->a) * 16777619u;
  h = (h ^ k->b) * 16777619u;
  h = (h ^ k->c) * 16777619u;
  h = (h ^ (uint32_t)k->imm) * 16777619u;
  h = (h ^ (uint32_t)(k->imm >> 32)) * 16777619u;
  h = (h ^ k->vec_bytes) * 16777619u;
  return h;
}

static inline int air_ssa_gvn_key_eq(const AirSsaGvnKey *x, const AirSsaGvnKey *y) {
  return x->op == y->op && x->type == y->type && x->aux == y->aux &&
         x->a == y->a && x->b == y->b && x->c == y->c &&
         x->imm == y->imm && x->vec_bytes == y->vec_bytes;
}

/* Value-number key for canonicalizing operands: numeric literals with identical
 * (type, imm) get the same canonical value number so `r << 5` in block A and
 * `r << 5` (with a separate AIR_IMM 5!) in block B hash to the EXACT same key! */
static inline AirValueId air_ssa_gvn_canon_root_op(AirSsa *ssa, AirValueId id,
                                              AirValueId *imm_table,
                                              uint32_t imm_mask) {
  if (!air_ssa_is_literal_root(ssa, id)) return id;
  const AirSsaVal *v = &ssa->vals[id];
  uint32_t h = ((uint32_t)v->imm ^ (uint32_t)(v->imm >> 32)) * 2654435761u ^
               ((uint32_t)v->type * 16777619u);
  for (unsigned p = 0; p < 16u; p++) {
    uint32_t idx = (h + p) & imm_mask;
    AirValueId cur = imm_table[idx];
    if (!cur) { imm_table[idx] = id; return id; }
    const AirSsaVal *cv = &ssa->vals[cur];
    if (cv->type == v->type && cv->imm == v->imm) return cur;
  }
  return id;
}

static inline int air_ssa_total_call_args(AirSsa *ssa,const AirSsaVal *v,
                                          AirValueId args[3],unsigned *n) {
  if(v->op!=AIR_CALL||v->call_idx>=ssa->ncalls||
     !air_aa_call_is_scalar_total(ssa->src,v->call_idx)||
     !air_int_width(v->type)||v->vec_bytes)return 0;
  const AirCall *c=&ssa->calls[v->call_idx].desc;
  if(!c->is_short||c->nargs>3||c->arg_start>ssa->ncall_args||
     c->nargs>ssa->ncall_args-c->arg_start)return 0;
  *n=c->nargs;
  for(unsigned j=0;j<*n;j++){
    AirSsaCallArg *a=&ssa->call_args[c->arg_start+j];
    AirValueId r=air_ssa_root(ssa,a->val);
    if(!r||ssa->vals[r].dead||a->is_f64||a->on_stack.size||
       !air_int_width(ssa->vals[r].type)||ssa->vals[r].vec_bytes)return 0;
    args[j]=r;
  }
  return 1;
}

/* Equal-width integer COPY is a register-bit identity on an argument.
 * Keep the actual argument's type separately in the call key, so a
 * different ABI sign/width cannot be equated by walking through it.
 * This handles CIR's signed-constant to unsigned-argument COPY without
 * running another sparse solver or inventing a constant representation. */
static inline AirValueId air_ssa_total_call_key_operand(AirSsa *ssa,AirValueId id,
    AirValueId *imm_tbl,uint32_t hmask) {
  for(unsigned n=0;n<3u;n++){
    const AirSsaVal *v=&ssa->vals[id];
    if(v->op!=AIR_COPY||v->aux||v->symbol_kind!=AIR_SYMBOL_NONE)break;
    AirValueId a=air_ssa_root(ssa,v->a);
    if(!a||ssa->vals[a].dead||!air_int_width(v->type)||
       air_int_width(v->type)!=air_int_width(ssa->vals[a].type))break;
    id=a;
  }
  return air_ssa_gvn_canon_root_op(ssa,id,imm_tbl,hmask);
}

static inline int air_ssa_gvn_pass(AirSsa *ssa, AirSsaOptStats *stats) {
  if (!ssa || !ssa->flow.idom || !ssa->nb) return 0;
  const AirFlow *g = &ssa->flow;
  unsigned nv = ssa->nvals, nb = ssa->nb;

  uint32_t hcap = 64u;
  while (hcap < nv * 2u + 32u) hcap *= 2u;
  uint32_t hmask = hcap - 1u;

  AirSsaGvnKey *ht_keys = (AirSsaGvnKey *)malloc((size_t)hcap * sizeof *ht_keys);
  AirValueId *ht_vals = (AirValueId *)calloc(hcap, sizeof *ht_vals);
  AirValueId *imm_tbl = (AirValueId *)calloc(hcap, sizeof *imm_tbl);
  AirSsaGvnUndo *undo = (AirSsaGvnUndo *)malloc(((size_t)nv + 16u) * sizeof *undo);
  uint32_t *undo_mark = (uint32_t *)malloc((size_t)nb * sizeof *undo_mark);
  AirBlockId *stk_blk = (AirBlockId *)malloc((size_t)nb * sizeof *stk_blk);
  AirBlockId *stk_child = (AirBlockId *)malloc((size_t)nb * sizeof *stk_child);
  if (!ht_keys || !ht_vals || !imm_tbl || !undo || !undo_mark ||
      !stk_blk || !stk_child) {
    free(ht_keys); free(ht_vals); free(imm_tbl); free(undo);
    free(undo_mark); free(stk_blk); free(stk_child);
    return 0;
  }

  unsigned sp = 0, processed = 0, undo_top = 0;
  int changed = 0;
  stk_blk[sp] = 0;
  stk_child[sp] = g->child[0];
  sp++;

  while (sp) {
    unsigned idx = sp - 1u;
    if (processed < sp) {
      processed = sp;
      undo_mark[idx] = undo_top;
      AirBlockId b = stk_blk[idx];
      AirSsaBlock *bb = &ssa->blocks[b];
      int is_leaf = (g->child[b] == AIR_FLOW_NONE);
      int leaf_cross_only = is_leaf && ssa->borrowed_flow;

      /* Collapse trivial phis during dominator walk too. */
      for (AirValueId p = bb->first_phi; p;) {
        AirValueId nxt = ssa->vals[p].next;
        AirSsaVal *pv = &ssa->vals[p];
        AirValueId uniq = 0;
        int triv = 1;
        for (uint32_t j = 0; j < pv->arg_count; j++) {
          const AirSsaPhiArg *arg = &ssa->phi_args[pv->arg_first + j];
          if (!g->reachable[arg->pred]) continue;
          AirValueId av = air_ssa_root(ssa, arg->val);
          if (av == p) continue;
          if (!uniq) uniq = av;
          else if (uniq != av) { triv = 0; break; }
        }
        if (triv && uniq && uniq != p && ssa->vals[uniq].type == pv->type &&
            ssa->vals[uniq].vec_bytes == pv->vec_bytes &&
            air_flow_dominates(g, ssa->vals[uniq].block, b) &&
            (ssa->vals[uniq].block != b || ssa->vals[uniq].kind == AIR_SSA_KIND_PHI)) {
          air_ssa_replace_with(ssa, p, uniq);
          stats->sccp_phis++;
          changed = 1;
        }
        p = nxt;
      }

      for (AirValueId id = bb->first_inst; id;) {
        AirValueId nxt = ssa->vals[id].next;
        AirSsaVal *v = &ssa->vals[id];
        if (v->dead) { id = nxt; continue; }

        int ar = air_arity(v->op);
        if (ar >= 1) v->a = air_ssa_root(ssa, v->a);
        if (ar >= 2) v->b = air_ssa_root(ssa, v->b);
        if (ar == 3) v->c = air_ssa_root(ssa, v->c);

        /* 1. Try algebraic identity first. */
        int cfold = 0;
        AirValueId simp = air_ssa_simplify_rooted_identity(ssa, ar, v, &cfold);
        if (simp) {
          air_ssa_replace_with(ssa, id, simp);
          stats->gvn_identities++;
          changed = 1;
          id = nxt;
          continue;
        }
        if (cfold) {
          stats->gvn_identities++;
          changed = 1;
          id = nxt;
          continue;
        }

        /* 2. Dominator-scoped value numbering for pure ops. */
        AirValueId call_args[3]={0};
        unsigned ncall=0;
        int total_call=v->op==AIR_CALL&&air_ssa_total_call_args(ssa,v,call_args,&ncall);
        if (!total_call&&!air_ssa_gvn_is_pure(v)) { id = nxt; continue; }
        if (leaf_cross_only&&!total_call) {
          /* In a dom-tree leaf after local air_optimize, only expressions whose
           * operands strictly dominate `b` can match a dominating ancestor, and
           * nothing in `b` can ever be reused by a descendant. */
          if (!air_ssa_gvn_allow_cross_block(ssa, v)) { id = nxt; continue; }
          if ((ar >= 1 && v->a && ssa->vals[v->a].block == b && !air_ssa_is_literal(ssa, v->a)) ||
              (ar >= 2 && v->b && ssa->vals[v->b].block == b && !air_ssa_is_literal(ssa, v->b)) ||
              (ar == 3 && v->c && ssa->vals[v->c].block == b && !air_ssa_is_literal(ssa, v->c))) {
            id = nxt;
            continue;
          }
        }

        AirSsaGvnKey key = {
            .imm = v->imm,
            .op = (uint32_t)v->op,
            .type = (uint32_t)v->type,
            .aux = (uint32_t)v->aux,
            .a = ar >= 1 ? air_ssa_gvn_canon_root_op(ssa, v->a, imm_tbl, hmask) : 0,
            .b = ar >= 2 ? air_ssa_gvn_canon_root_op(ssa, v->b, imm_tbl, hmask) : 0,
            .c = ar == 3 ? air_ssa_gvn_canon_root_op(ssa, v->c, imm_tbl, hmask) : 0,
            .vec_bytes = v->vec_bytes,
        };
        if(total_call){
          key.imm=(uint64_t)(unsigned)ssa->calls[v->call_idx].desc.short_data_idx;
          key.aux=ncall;
          for(unsigned j=0;j<ncall;j++)
            key.aux|=(uint32_t)ssa->vals[call_args[j]].type<<(4u+8u*j);
          key.a=ncall>=1?air_ssa_total_call_key_operand(ssa,call_args[0],imm_tbl,hmask):0;
          key.b=ncall>=2?air_ssa_total_call_key_operand(ssa,call_args[1],imm_tbl,hmask):0;
          key.c=ncall>=3?air_ssa_total_call_key_operand(ssa,call_args[2],imm_tbl,hmask):0;
        }
        if (ar == 2 && air_op_commutes(v->op, v->aux) && key.a > key.b) {
          AirValueId t = key.a; key.a = key.b; key.b = t;
        } else if (v->op == AIR_ICMP && key.a > key.b) {
          AirValueId t = key.a; key.a = key.b; key.b = t;
          key.aux = (uint32_t)air_swap_icmp((AirCc)key.aux);
        }

        uint32_t h = air_ssa_gvn_hash(&key);
        AirValueId leader = 0;
        uint32_t empty_slot = UINT32_MAX;
        for (unsigned probe = 0; probe < 16u; probe++) {
          uint32_t slot = (h + probe) & hmask;
          AirValueId cur = ht_vals[slot];
          if (!cur) {
            if (empty_slot == UINT32_MAX) empty_slot = slot;
            break;
          }
          if (air_ssa_gvn_key_eq(&ht_keys[slot], &key)) {
            leader = cur;
            break;
          }
        }
        if (leader && !ssa->vals[leader].dead &&
            ssa->vals[leader].type == v->type &&
            ssa->vals[leader].vec_bytes == v->vec_bytes &&
            (ssa->vals[leader].block == b ||
             air_ssa_gvn_allow_cross_block(ssa, v))) {
          if(total_call)stats->pure_call_cse++;
          if(total_call&&getenv("AIR_SSA_PURE_CALL_TRACE"))
            fprintf(stderr,"AIR_PURE_CALL_CSE callee=%u args=%u block=%u leader=%u\n",
              (unsigned)key.imm,ncall,b,ssa->vals[leader].block);
          air_ssa_replace_with(ssa, id, leader);
          stats->gvn_reused++;
          changed = 1;
        } else if ((!leaf_cross_only||total_call) && empty_slot != UINT32_MAX && undo_top < nv + 16u) {
          ht_keys[empty_slot] = key;
          ht_vals[empty_slot] = id;
          undo[undo_top++] = (AirSsaGvnUndo){.slot = empty_slot, .prev_val = 0};
        }
        id = nxt;
      }
    }

    AirBlockId child = stk_child[idx];
    if (child != AIR_FLOW_NONE) {
      stk_child[idx] = g->next[child];
      if (sp < nb) {
        stk_blk[sp] = child;
        stk_child[sp] = g->child[child];
        sp++;
      }
    } else {
      while (undo_top > undo_mark[idx]) {
        AirSsaGvnUndo u = undo[--undo_top];
        ht_vals[u.slot] = u.prev_val;
      }
      sp--;
      if (processed > sp) processed = sp;
    }
  }

  free(ht_keys); free(ht_vals); free(imm_tbl); free(undo);
  free(undo_mark); free(stk_blk); free(stk_child);
  if (changed) ssa->pruned_clean = 0;
  return changed;
}

/* ---------------------------------------------------------------------------
 * Phase 2.5: Range-Check Combining (x >= lo && x <= hi -> (u)(x - lo) <= hi - lo)
 *
 * Collapses two chained single-pred JNZ range checks on the same SSA value
 * (both short-circuit `&&` and De Morgan `||` forms, signed or unsigned,
 * 32-bit or 64-bit) into a single unsigned range test in block A.
 * ------------------------------------------------------------------------- */

static inline AirCc air_ssa_cc_invert(AirCc cc) {
  switch (cc) {
  case AIR_CC_EQ:  return AIR_CC_NE;
  case AIR_CC_NE:  return AIR_CC_EQ;
  case AIR_CC_SLT: return AIR_CC_SGE;
  case AIR_CC_SLE: return AIR_CC_SGT;
  case AIR_CC_SGT: return AIR_CC_SLE;
  case AIR_CC_SGE: return AIR_CC_SLT;
  case AIR_CC_ULT: return AIR_CC_UGE;
  case AIR_CC_ULE: return AIR_CC_UGT;
  case AIR_CC_UGT: return AIR_CC_ULE;
  case AIR_CC_UGE: return AIR_CC_ULT;
  default:         return cc;
  }
}

static inline AirCc air_ssa_cc_swap(AirCc cc) {
  switch (cc) {
  case AIR_CC_SLT: return AIR_CC_SGT;
  case AIR_CC_SLE: return AIR_CC_SGE;
  case AIR_CC_SGT: return AIR_CC_SLT;
  case AIR_CC_SGE: return AIR_CC_SLE;
  case AIR_CC_ULT: return AIR_CC_UGT;
  case AIR_CC_ULE: return AIR_CC_UGE;
  case AIR_CC_UGT: return AIR_CC_ULT;
  case AIR_CC_UGE: return AIR_CC_ULE;
  default:         return cc;
  }
}

static inline int air_ssa_is_const_int(const AirSsa *ssa, AirValueId id,
                                       uint64_t *out) {
  for (unsigned step = 0; step < 4u; step++) {
    id = air_ssa_root_const(ssa, id);
    if (!id) return 0;
    const AirSsaVal *v = &ssa->vals[id];
    if (v->dead || v->kind != AIR_SSA_KIND_INST ||
        v->symbol_kind != AIR_SYMBOL_NONE)
      return 0;
    unsigned w = air_int_width(v->type);
    if (w != 32u && w != 64u) return 0;
    if (v->op == AIR_IMM && !v->aux) {
      if (out) *out = (w == 32u) ? (v->imm & UINT64_C(0xffffffff)) : v->imm;
      return 1;
    }
    if (v->op == AIR_COPY && !v->aux) {
      id = v->a;
      continue;
    }
    if ((v->op == AIR_ZEXT || v->op == AIR_SEXT) &&
        (v->aux == 1 || v->aux == 2 || v->aux == 4)) {
      uint64_t inner = 0;
      if (!air_ssa_is_const_int(ssa, v->a, &inner)) return 0;
      unsigned bits = (unsigned)v->aux * 8u;
      uint64_t mask = (bits == 64u) ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
      uint64_t val = inner & mask;
      if (v->op == AIR_SEXT && (val & (UINT64_C(1) << (bits - 1u))))
        val |= ~mask;
      if (w == 32u) val &= UINT64_C(0xffffffff);
      if (out) *out = val;
      return 1;
    }
    return 0;
  }
  return 0;
}

static inline int air_ssa_is_bool_val(const AirSsa *ssa, AirValueId id) {
  id = air_ssa_root_const(ssa, id);
  if (!id || ssa->vals[id].dead) return 0;
  const AirSsaVal *v = &ssa->vals[id];
  if (v->type == AIR_BOOL) return 1;
  return v->kind == AIR_SSA_KIND_INST &&
         (v->op == AIR_ICMP || v->op == AIR_FCMP || v->op == AIR_ZERO);
}

static inline int air_ssa_extract_range_cmp(AirSsa *ssa, AirValueId cid, int inv,
                                            AirValueId *out_x, AirType *out_ty,
                                            AirCc *out_cc, uint64_t *out_k) {
  for (unsigned step = 0; step < 8u; step++) {
    cid = air_ssa_root(ssa, cid);
    if (!cid || ssa->vals[cid].dead || ssa->vals[cid].kind != AIR_SSA_KIND_INST)
      return 0;
    const AirSsaVal *v = &ssa->vals[cid];
    if ((v->op == AIR_COPY || v->op == AIR_ZEXT || v->op == AIR_SEXT) &&
        v->symbol_kind == AIR_SYMBOL_NONE) {
      if (v->op == AIR_COPY && v->aux) return 0;
      if (v->op != AIR_COPY && !air_ssa_is_bool_val(ssa, v->a)) return 0;
      cid = v->a;
      continue;
    }
    if (v->op == AIR_ZERO && !v->aux && v->symbol_kind == AIR_SYMBOL_NONE) {
      if (air_ssa_is_bool_val(ssa, v->a)) {
        inv ^= 1;
        cid = v->a;
        continue;
      }
      return 0;
    }
    if (v->op != AIR_ICMP || v->symbol_kind != AIR_SYMBOL_NONE)
      return 0;
    AirValueId a = air_ssa_root(ssa, v->a);
    AirValueId b = air_ssa_root(ssa, v->b);
    if (!a || !b || ssa->vals[a].dead || ssa->vals[b].dead) return 0;
    AirCc cc = (AirCc)v->aux;
    uint64_t k = 0;
    /* Unwrap truth-cast wrappers `ICMP(NE/EQ, inner_cmp, 0)` produced by C23. */
    if ((cc == AIR_CC_NE || cc == AIR_CC_EQ)) {
      if (air_ssa_is_const_int(ssa, b, &k) && k == 0u &&
          air_ssa_is_bool_val(ssa, a)) {
        if (cc == AIR_CC_EQ) inv ^= 1;
        cid = a;
        continue;
      }
      if (air_ssa_is_const_int(ssa, a, &k) && k == 0u &&
          air_ssa_is_bool_val(ssa, b)) {
        if (cc == AIR_CC_EQ) inv ^= 1;
        cid = b;
        continue;
      }
    }
    AirType ta = ssa->vals[a].type, tb = ssa->vals[b].type;
    unsigned wa = air_int_width(ta), wb = air_int_width(tb);
    if (wa != wb || (wa != 32u && wa != 64u)) return 0;
    AirValueId x = 0;
    AirType xty = ta;
    if (air_ssa_is_const_int(ssa, b, &k) && !air_ssa_is_const_int(ssa, a, NULL)) {
      x = a;
      xty = ta;
    } else if (air_ssa_is_const_int(ssa, a, &k) && !air_ssa_is_const_int(ssa, b, NULL)) {
      x = b;
      xty = tb;
      cc = air_ssa_cc_swap(cc);
    } else {
      return 0;
    }
    if (inv) cc = air_ssa_cc_invert(cc);
    if (cc < AIR_CC_SLT || cc > AIR_CC_UGE) return 0;
    *out_x = x;
    *out_ty = xty;
    *out_cc = cc;
    *out_k = k;
    return 1;
  }
  return 0;
}

static inline int air_ssa_combine_range_bounds(AirCc cc1, uint64_t k1,
                                               AirCc cc2, uint64_t k2,
                                               unsigned width,
                                               uint64_t *out_lo,
                                               uint64_t *out_span) {
  int s1_signed = (cc1 >= AIR_CC_SLT && cc1 <= AIR_CC_SGE);
  int s2_signed = (cc2 >= AIR_CC_SLT && cc2 <= AIR_CC_SGE);
  if (s1_signed != s2_signed) return 0;
  uint64_t maskW = (width == 32u) ? UINT64_C(0xffffffff) : UINT64_MAX;
  if (s1_signed) {
    int64_t smin = (width == 32u) ? (int64_t)INT32_MIN : INT64_MIN;
    int64_t smax = (width == 32u) ? (int64_t)INT32_MAX : INT64_MAX;
    int has_lo = 0, has_hi = 0;
    int64_t lo = 0, hi = 0;
    AirCc ccs[2] = {cc1, cc2};
    uint64_t ks[2] = {k1, k2};
    for (int i = 0; i < 2; i++) {
      int64_t sv = (width == 32u) ? (int64_t)(int32_t)(uint32_t)ks[i] : (int64_t)ks[i];
      if (ccs[i] == AIR_CC_SGE) {
        if (has_lo) return 0;
        has_lo = 1; lo = sv;
      } else if (ccs[i] == AIR_CC_SGT) {
        if (has_lo || sv == smax) return 0;
        has_lo = 1; lo = sv + 1;
      } else if (ccs[i] == AIR_CC_SLE) {
        if (has_hi) return 0;
        has_hi = 1; hi = sv;
      } else if (ccs[i] == AIR_CC_SLT) {
        if (has_hi || sv == smin) return 0;
        has_hi = 1; hi = sv - 1;
      } else {
        return 0;
      }
    }
    if (!has_lo || !has_hi || lo > hi) return 0;
    uint64_t span = ((uint64_t)hi - (uint64_t)lo) & maskW;
    if (span == maskW) return 0;
    if (lo < (int64_t)INT32_MIN || lo > (int64_t)INT32_MAX) return 0;
    if (span > (uint64_t)INT32_MAX) return 0;
    *out_lo = (uint64_t)lo & maskW;
    *out_span = span;
    return 1;
  } else {
    int has_lo = 0, has_hi = 0;
    uint64_t lo = 0, hi = 0;
    AirCc ccs[2] = {cc1, cc2};
    uint64_t ks[2] = {k1 & maskW, k2 & maskW};
    for (int i = 0; i < 2; i++) {
      uint64_t uv = ks[i];
      if (ccs[i] == AIR_CC_UGE) {
        if (has_lo) return 0;
        has_lo = 1; lo = uv;
      } else if (ccs[i] == AIR_CC_UGT) {
        if (has_lo || uv == maskW) return 0;
        has_lo = 1; lo = uv + 1u;
      } else if (ccs[i] == AIR_CC_ULE) {
        if (has_hi) return 0;
        has_hi = 1; hi = uv;
      } else if (ccs[i] == AIR_CC_ULT) {
        if (has_hi || uv == 0u) return 0;
        has_hi = 1; hi = uv - 1u;
      } else {
        return 0;
      }
    }
    if (!has_lo || !has_hi || lo > hi) return 0;
    uint64_t span = hi - lo;
    if (span == maskW) return 0;
    if (lo > (uint64_t)INT32_MAX || span > (uint64_t)INT32_MAX) return 0;
    *out_lo = lo;
    *out_span = span;
    return 1;
  }
}

static inline AirValueId air_ssa_add_inst_before(AirSsa *ssa, AirBlockId b,
                                                 AirValueId before,
                                                 AirSsaVal tmpl) {
  AirValueId id = air_ssa_new_val(ssa);
  if (!id) return 0;
  tmpl.kind = AIR_SSA_KIND_INST;
  tmpl.dead = 0;
  tmpl.root = id;
  tmpl.block = b;
  AirValueId p = ssa->vals[before].prev;
  tmpl.prev = p;
  tmpl.next = before;
  ssa->vals[id] = tmpl;
  if (p) ssa->vals[p].next = id;
  else ssa->blocks[b].first_inst = id;
  ssa->vals[before].prev = id;
  ssa->uses_valid = 0;
  ssa->pruned_clean = 0;
  return id;
}

/* Push SEXT(ADD/SUB/MUL.nsw32(x, imm), 4) -> ADD/SUB/MUL(SEXT(x, 4), sext(imm))
 * before GVN so multi-use loop IV updates (`++i` CSE'd with `a[i+1]`) still
 * expose `(sext(i) + c) << s` for addressing-mode folding while sharing one
 * SEXT(i, 4) across sibling `a[i+1]` / `a[i+2]` accesses. */
static inline int air_ssa_nsw_sext_pass(AirSsa *ssa) {
  int changed = 0;
  for (uint32_t bi = 0; bi < ssa->nb; bi++) {
    if (!ssa->flow.reachable[bi]) continue;
    for (AirValueId id = ssa->blocks[bi].first_inst; id;) {
      AirValueId nxt = ssa->vals[id].next;
      AirSsaVal *ext = &ssa->vals[id];
      if (ext->dead || ext->kind != AIR_SSA_KIND_INST ||
          ext->op != AIR_SEXT || ext->aux != 4 ||
          ext->symbol_kind != AIR_SYMBOL_NONE ||
          air_int_width(ext->type) != 64u) {
        id = nxt;
        continue;
      }
      AirValueId vid = air_ssa_root(ssa, ext->a);
      if (!vid || ssa->vals[vid].dead ||
          ssa->vals[vid].kind != AIR_SSA_KIND_INST) {
        id = nxt;
        continue;
      }
      AirSsaVal *v = &ssa->vals[vid];
      if (!(v->flags & AIR_FLAG_NSW32) || v->aux ||
          v->symbol_kind != AIR_SYMBOL_NONE ||
          (v->op != AIR_ADD && v->op != AIR_SUB && v->op != AIR_MUL) ||
          air_int_width(v->type) < 32u) {
        id = nxt;
        continue;
      }
      AirValueId x = air_ssa_root(ssa, v->a);
      AirValueId c = air_ssa_root(ssa, v->b);
      if (!x || !c || ssa->vals[x].dead || ssa->vals[c].dead) {
        id = nxt;
        continue;
      }
      uint64_t raw_c = 0;
      if (v->op != AIR_SUB && !air_ssa_is_const_int(ssa, c, &raw_c) &&
          air_ssa_is_const_int(ssa, x, &raw_c)) {
        AirValueId tmp = x;
        x = c;
        c = tmp;
      }
      if (!air_ssa_is_const_int(ssa, c, &raw_c) ||
          air_ssa_is_const_int(ssa, x, NULL) ||
          air_int_width(ssa->vals[x].type) < 32u) {
        id = nxt;
        continue;
      }
      int64_t sc = (int64_t)(int32_t)(uint32_t)raw_c;
      if (v->op == AIR_MUL && sc != 2 && sc != 4 && sc != 8) {
        id = nxt;
        continue;
      }
      AirOp orig_op = v->op;
      AirType dst_ty = ext->type;
      int line = ext->line;
      AirValueId sx = air_ssa_add_inst_before(
          ssa, bi, id,
          (AirSsaVal){.op = AIR_SEXT, .type = dst_ty, .a = x, .aux = 4,
                      .line = line, .debug_location = 0u});
      if (!sx) return changed;
      AirValueId ci = air_ssa_add_inst_before(
          ssa, bi, id,
          (AirSsaVal){.op = AIR_IMM, .type = dst_ty, .imm = (uint64_t)sc,
                      .line = line, .debug_location = 0u});
      if (!ci) return changed;
      ext = &ssa->vals[id];
      ext->op = orig_op;
      ext->a = sx;
      ext->b = ci;
      ext->aux = 0;
      ext->flags |= AIR_FLAG_NSW32;
      ssa->uses_valid = 0;
      changed = 1;
      id = nxt;
    }
  }
  return changed;
}

static inline int air_ssa_range_combine_pass(AirSsa *ssa, AirSsaOptStats *stats) {
  const AirFlow *g = &ssa->flow;
  uint32_t nb = ssa->nb;
  if (nb < 3u) return 0;
  if (!ssa->uses_valid && !air_ssa_rebuild_uses(ssa)) return 0;
  uint32_t use_nvals = ssa->nvals;

  /* Bit 1: dead/eliminated middle block B.
   * Bit 2: block whose instructions or incoming CFG edges changed this pass
   *        (cannot be safely analyzed as a middle block B against stale g/use_head). */
  uint8_t *blk_flags = (uint8_t *)calloc(nb, 1);
  if (!blk_flags) return 0;
  int changed = 0;

  for (unsigned a = 0; a < nb; a++) {
    if (!g->reachable[a] || (blk_flags[a] & 1u)) continue;
    if (ssa->blocks[a].exit != AIR_JNZ) continue;
    AirBlockId s_yes = ssa->blocks[a].target;
    AirBlockId s_no = ssa->blocks[a].target_false;
    if (s_yes == s_no || s_yes >= nb || s_no >= nb) continue;

    for (int dir = 0; dir < 2; dir++) {
      AirBlockId b = dir ? s_no : s_yes;
      AirBlockId fblk = dir ? s_yes : s_no;
      int inv1 = dir;
      if (b == 0u || b == a || b == fblk || !g->reachable[b] ||
          blk_flags[b] || (blk_flags[fblk] & 1u))
        continue;
      if (ssa->blocks[b].exit != AIR_JNZ) continue;

      /* B must have exactly one reachable predecessor: A. */
      unsigned npred = 0;
      AirBlockId sole_pred = AIR_FLOW_NONE;
      for (unsigned j = g->roff[b]; j < g->roff[b + 1u]; j++) {
        AirBlockId pr = g->from[j];
        if (!g->reachable[pr] || (blk_flags[pr] & 1u)) continue;
        npred++;
        sole_pred = pr;
      }
      if (npred != 1u || sole_pred != a) continue;

      /* B must have no live phis. */
      int has_phi = 0;
      for (AirValueId p = ssa->blocks[b].first_phi; p; p = ssa->vals[p].next)
        if (!ssa->vals[p].dead) { has_phi = 1; break; }
      if (has_phi) continue;

      AirBlockId b_yes = ssa->blocks[b].target;
      AirBlockId b_no = ssa->blocks[b].target_false;
      if (b_yes == b_no || b_yes >= nb || b_no >= nb) continue;
      AirBlockId tblk = AIR_FLOW_NONE;
      int inv2 = 0;
      if (b_no == fblk && b_yes != fblk) {
        tblk = b_yes; inv2 = 0;
      } else if (b_yes == fblk && b_no != fblk) {
        tblk = b_no; inv2 = 1;
      } else {
        continue;
      }
      if (tblk == a || tblk == b || tblk == fblk || (blk_flags[tblk] & 1u)) continue;

      /* Every live instruction in B must be pure and used only inside B. */
      int b_pure = 1;
      for (AirValueId id = ssa->blocks[b].first_inst; id && b_pure;
           id = ssa->vals[id].next) {
        const AirSsaVal *v = &ssa->vals[id];
        if (v->dead) continue;
        if (id > use_nvals) { b_pure = 0; break; }
        if (v->op != AIR_IMM && v->op != AIR_COPY && v->op != AIR_ZERO &&
            v->op != AIR_ICMP && v->op != AIR_ZEXT && v->op != AIR_SEXT &&
            v->op != AIR_ADD && v->op != AIR_SUB && v->op != AIR_AND &&
            v->op != AIR_OR && v->op != AIR_XOR && v->op != AIR_SHL &&
            v->op != AIR_SHR && v->op != AIR_SAR) {
          b_pure = 0;
          break;
        }
        for (uint32_t u = ssa->use_head[id]; u; u = ssa->uses[u].next) {
          const AirSsaUse *use = &ssa->uses[u];
          if (use->user == 0u) {
            if (use->block != b) { b_pure = 0; break; }
          } else if (!ssa->vals[use->user].dead &&
                     ssa->vals[use->user].block != b) {
            b_pure = 0;
            break;
          }
        }
      }
      if (!b_pure) continue;

      AirValueId x1 = 0, x2 = 0;
      AirType ty1 = AIR_I64, ty2 = AIR_I64;
      AirCc cc1 = AIR_CC_EQ, cc2 = AIR_CC_EQ;
      uint64_t k1 = 0, k2 = 0;
      if (!air_ssa_extract_range_cmp(ssa, ssa->blocks[a].result, inv1,
                                     &x1, &ty1, &cc1, &k1) ||
          !air_ssa_extract_range_cmp(ssa, ssa->blocks[b].result, inv2,
                                     &x2, &ty2, &cc2, &k2))
        continue;
      if (x1 != x2 || ty1 != ty2 || ssa->vals[x1].block == b) continue;

      uint64_t lo = 0, span = 0;
      if (!air_ssa_combine_range_bounds(cc1, k1, cc2, k2, air_int_width(ty1),
                                        &lo, &span))
        continue;

      /* Every live phi in F must receive the exact same root value from A and B. */
      int phis_ok = 1;
      for (AirValueId p = ssa->blocks[fblk].first_phi; p && phis_ok;
           p = ssa->vals[p].next) {
        const AirSsaVal *pv = &ssa->vals[p];
        if (pv->dead) continue;
        AirValueId va = 0, vb = 0;
        for (uint32_t j = 0; j < pv->arg_count; j++) {
          const AirSsaPhiArg *arg = &ssa->phi_args[pv->arg_first + j];
          if (arg->pred == a) va = air_ssa_root(ssa, arg->val);
          else if (arg->pred == b) vb = air_ssa_root(ssa, arg->val);
        }
        if (!va || !vb || va != vb) phis_ok = 0;
      }
      /* T must not already have a phi arg from A (A only targeted {B, F}). */
      for (AirValueId p = ssa->blocks[tblk].first_phi; p && phis_ok;
           p = ssa->vals[p].next) {
        const AirSsaVal *pv = &ssa->vals[p];
        if (pv->dead) continue;
        for (uint32_t j = 0; j < pv->arg_count; j++)
          if (ssa->phi_args[pv->arg_first + j].pred == a) { phis_ok = 0; break; }
      }
      if (!phis_ok) continue;

      /* Synthesize unsigned range check in block A: ((x - lo) <=u span).
       * Synthesized instructions have orig_id == 0 and must keep debug_location == 0
       * so air_ssa_destroy's line-ownership invariant holds under -g. */
      int line = ssa->blocks[a].line;
      AirValueId lhs = x1;
      if (lo != 0u) {
        AirValueId lo_id = air_ssa_add_inst(
            ssa, a, (AirSsaVal){.op = AIR_IMM, .type = ty1, .imm = lo,
                                .line = line, .debug_location = 0u});
        if (!lo_id) break;
        AirValueId sub_id = air_ssa_add_inst(
            ssa, a, (AirSsaVal){.op = AIR_SUB, .type = ty1, .a = x1, .b = lo_id,
                                .line = line, .debug_location = 0u});
        if (!sub_id) break;
        lhs = sub_id;
      }
      AirValueId span_id = air_ssa_add_inst(
          ssa, a, (AirSsaVal){.op = AIR_IMM, .type = ty1, .imm = span,
                              .line = line, .debug_location = 0u});
      if (!span_id) break;
      AirValueId cond_id = air_ssa_add_inst(
          ssa, a, (AirSsaVal){.op = AIR_ICMP, .type = AIR_BOOL, .a = lhs,
                              .b = span_id, .aux = AIR_CC_ULE,
                              .line = line, .debug_location = 0u});
      if (!cond_id) break;

      ssa->blocks[a].result = cond_id;
      ssa->blocks[a].target = tblk;
      ssa->blocks[a].target_false = fblk;

      /* Redirect T's incoming phi edge from B to A. */
      for (AirValueId p = ssa->blocks[tblk].first_phi; p; p = ssa->vals[p].next) {
        AirSsaVal *pv = &ssa->vals[p];
        if (pv->dead) continue;
        for (uint32_t j = 0; j < pv->arg_count; j++) {
          if (ssa->phi_args[pv->arg_first + j].pred == b)
            ssa->phi_args[pv->arg_first + j].pred = a;
        }
      }
      /* Mark B dead/unreachable and mark A & T modified so stale g/use_head
       * cannot treat them as a middle block B later in this sweep. */
      for (AirValueId id = ssa->blocks[b].first_inst; id; id = ssa->vals[id].next)
        ssa->vals[id].dead = 1;
      blk_flags[b] |= 1u;
      blk_flags[a] |= 2u;
      blk_flags[tblk] |= 2u;
      stats->sccp_branches++;
      changed = 1;
      break;
    }
  }

  free(blk_flags);
  if (!changed) return 0;

  /* Rebuild flow CSR and compact surviving phi arguments to match new edges. */
  if (!air_ssa_rebuild_flow(ssa)) return -1;
  const AirFlow *ng = &ssa->flow;
  for (unsigned b = 0; b < ssa->nb; b++) {
    if (!ng->reachable[b]) continue;
    for (AirValueId p = ssa->blocks[b].first_phi; p;) {
      AirValueId nxt = ssa->vals[p].next;
      AirSsaVal *pv = &ssa->vals[p];
      if (pv->dead) { p = nxt; continue; }
      int count = air_ssa_remap_phi_inputs(ssa, pv, b);
      if (count < 0) return -1;
      uint32_t w = (uint32_t)count;
      if (w == 1u) {
        AirValueId only = air_ssa_root(ssa, ssa->phi_args[pv->arg_first].val);
        if (only && only != p && ssa->vals[only].type == pv->type &&
            ssa->vals[only].vec_bytes == pv->vec_bytes &&
            air_flow_dominates(ng, ssa->vals[only].block, b) &&
            (ssa->vals[only].block != b || ssa->vals[only].kind == AIR_SSA_KIND_PHI)) {
          air_ssa_replace_with(ssa, p, only);
          stats->sccp_phis++;
        }
      }
      p = nxt;
    }
  }
  ssa->uses_valid = 0;
  return 1;
}

/* ---------------------------------------------------------------------------
 * Phase 4: Unified SSA LICM over AirLoopInfo + AirAaFacts
 * ------------------------------------------------------------------------- */

static inline int air_ssa_licm_pure_cost(const AirSsa *ssa, const AirSsaVal *v) {
  if (v->dead || v->kind != AIR_SSA_KIND_INST || v->type == AIR_SVEC || v->vec_bytes)
    return -1;
  switch (v->op) {
  case AIR_IMM:
    /* Only hoist symbolic addresses; plain numeric literals stay local. */
    return v->symbol_kind != AIR_SYMBOL_NONE ? 2 : -1;
  case AIR_DATA_ADDR:
    return 2;
  case AIR_ADD: case AIR_SUB: {
    if (air_int_width(v->type) != 64u) return -1;
    /* Do not hoist base + disp32 address adjustments out of loops: they fold
     * into [base + disp32] memory operands and hoisting them inflates register
     * pressure / breaks SLP lane-offset matching (xxhash, stb). */
    uint64_t k = 0;
    if (air_ssa_is_const_i64(ssa, v->b, &k) && (int64_t)(int32_t)k == (int64_t)k)
      return -1;
    if (v->op == AIR_ADD && air_ssa_is_const_i64(ssa, v->a, &k) &&
        (int64_t)(int32_t)k == (int64_t)k)
      return -1;
    return 1;
  }
  case AIR_AND: case AIR_OR: case AIR_XOR:
  case AIR_SHL: case AIR_SHR: case AIR_SAR: case AIR_NEG: case AIR_BNOT:
  case AIR_SELECT:
    return (air_int_width(v->type) == 64u || v->type == AIR_BOOL) ? 1 : -1;
  case AIR_ZERO: case AIR_SEXT: case AIR_ZEXT: case AIR_ICMP:
    /* Cheap locally-folded compares/extensions increase cross-block pressure. */
    return -1;
  case AIR_MUL: case AIR_UMULHI:
    return air_int_width(v->type) == 64u ? 3 : -1;
  case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD: {
    uint64_t div = 0;
    if (!air_ssa_is_const_i64(ssa, v->b, &div)) return -1;
    unsigned bits = air_int_width(v->type);
    if (bits != 64u) return -1;
    int is_signed = (v->op == AIR_SDIV || v->op == AIR_SMOD);
    return (div != 0 && (!is_signed || div != UINT64_MAX)) ? 8 : -1;
  }
  case AIR_FNEG: case AIR_FABS: case AIR_BITCAST_I2F: case AIR_BITCAST_F2I:
    return 1;
  default:
    return -1;
  }
}

/* Split preheader -> header into preheader -> split_pre -> header when
 * preheader has multiple successors (e.g. zero-trip JNZ guard). Updates
 * header phi args cleanly so SSA stays valid. */
static inline AirBlockId air_ssa_split_preheader(AirSsa *ssa, AirBlockId pre,
                                                 AirBlockId header) {
  AirBlockId split = air_ssa_add_block(ssa, AIR_JMP, header, 0,
                                       ssa->blocks[pre].line);
  if (split == AIR_FLOW_NONE) return AIR_FLOW_NONE;
  AirSsaBlock *pb = &ssa->blocks[pre];
  if (pb->exit == AIR_JNZ) {
    if (pb->target == header) pb->target = split;
    if (pb->target_false == header) pb->target_false = split;
  } else if (pb->exit == AIR_SWITCH) {
    AirSwitch *sw = &ssa->switches[pb->target];
    if (sw->default_block == header) sw->default_block = split;
    for (unsigned j = 0; j < sw->count; j++)
      if (ssa->switch_cases[sw->start + j].block == header)
        ssa->switch_cases[sw->start + j].block = split;
  } else {
    return AIR_FLOW_NONE;
  }
  /* Redirect header's phi arguments coming from `pre` to come from `split`. */
  for (AirValueId p = ssa->blocks[header].first_phi; p; p = ssa->vals[p].next) {
    AirSsaVal *pv = &ssa->vals[p];
    for (uint32_t j = 0; j < pv->arg_count; j++) {
      if (ssa->phi_args[pv->arg_first + j].pred == pre)
        ssa->phi_args[pv->arg_first + j].pred = split;
    }
  }
  return split;
}

/* Literal materialization uses the existing LICM machinery. A call
 * descriptor and its argument slice must be unique before an operand is
 * replaced by a newly dominating literal. Never mutate a shared slice. */
static inline int air_ssa_call_operands_unique(const AirSsa *ssa,AirValueId id) {
  unsigned ci=ssa->vals[id].call_idx;
  const AirCall *c=&ssa->calls[ci].desc;
  for(AirValueId j=1;j<=ssa->nvals;j++)
    if(j!=id&&!ssa->vals[j].dead&&ssa->vals[j].op==AIR_CALL&&ssa->vals[j].call_idx==ci)
      return 0;
  for(unsigned j=0;j<ssa->ncalls;j++)if(j!=ci){
    const AirCall *other=&ssa->calls[j].desc;
    if(c->nargs&&other->nargs&&c->arg_start<other->arg_start+other->nargs&&
       other->arg_start<c->arg_start+c->nargs)return 0;
  }
  return 1;
}
/* Prior instructions in the actual loop entry block must be ordinary
 * nontrapping scalar work. This is intentionally more restrictive than
 * the ordinary load/LICM barrier test (notably FP status). */
static inline int air_ssa_total_call_prefix_safe(const AirSsaVal *v) {
  if(air_ssa_is_volatile(v)||air_has_side_effect(v->op))return 0;
  switch(v->op){
  case AIR_IMM:case AIR_ARG:case AIR_COPY:case AIR_VGET:
  case AIR_ADD:case AIR_SUB:case AIR_MUL:case AIR_AND:case AIR_OR:case AIR_XOR:
  case AIR_BNOT:case AIR_NEG:case AIR_SHL:case AIR_SHR:case AIR_SAR:
  case AIR_ICMP:case AIR_ZERO:case AIR_SEXT:case AIR_ZEXT:case AIR_SELECT:
    return air_int_width(v->type)!=0||v->type==AIR_BOOL;
  default:return 0;
  }
}
/* A top-tested loop's predecessor is not an entered path. Reuse the
 * structured first-visit guard from SPL: its true/false edge is cloned
 * from the same initial phi operands, an entered-only seed is merged
 * with a dummy on bypass, then the original header re-tests the same
 * pure initial condition. Body dominance ensures the dummy cannot be
 * observed on zero trips. One retained call uses the original descriptor. */
static inline int air_ssa_total_call_guarded(AirSsa *ssa,AirBlockId h,AirBlockId pre,
    AirBlockId body,AirValueId id,const AirValueId args[3],unsigned nargs) {
  AirSplMemGuard guard={0};
  if(!air_spl_mem_guard_plan(ssa,h,pre,body,&guard))return 0;
  const AirFlow *g=&ssa->flow;
  const AirSsaBlock *pb=&ssa->blocks[pre];
  if(pb->exit==AIR_NEXT?pre+1u!=h:
     pb->exit==AIR_JMP?pb->target!=h:
     pb->exit==AIR_JNZ?(pb->target==h)==(pb->target_false==h):1)return 0;
  unsigned edge=UINT32_MAX;
  for(unsigned e=g->off[pre];e<g->off[pre+1];e++)if(g->to[e]==h){
    if(edge!=UINT32_MAX)return 0;
    edge=e;
  }
  if(edge==UINT32_MAX)return 0;
  /* All editable call argument slices are unique. Guard/merge creation
     may reallocate SSA values, so preserve the original typed call now. */
  if(!air_ssa_call_operands_unique(ssa,id))return 0;
  AirSsaVal call=ssa->vals[id];
  AirValueId actual[3]={0};
  for(unsigned j=0;j<nargs;j++){
    AirValueId a=args[j];
    if(air_flow_dominates(g,ssa->vals[a].block,pre))actual[j]=a;
    else if(!air_ssa_is_literal(ssa,a))return 0;
  }
  unsigned count=guard.n+nargs+3u; /* guard, literals, call/dummy/phi */
  if(!air_flow_charge(&ssa->budget,count+5u))return 0;
  void *p=air_ssa_grow(ssa->vals,&ssa->vcap,ssa->nvals+count+1u,
                       sizeof *ssa->vals,2u*AIR_MAX_VALUES);
  if(!p)return 0;
  ssa->vals=p;
  p=air_ssa_grow(ssa->phi_args,&ssa->phi_arg_cap,ssa->nphi_args+2u,
                       sizeof *ssa->phi_args,4u*AIR_MAX_VALUES);
  if(!p)return 0;
  ssa->phi_args=p;
  AirSplMemArm entry={.pred=pre,.edge=edge};
  /* All failures after CFG mutation abort/discard the canonical trial. */
  if(!air_spl_mem_guard_blocks(ssa,h,&entry,&guard)||
     !air_spl_mem_guard_clone(ssa,&guard))return -1;
  AirValueId dummy=air_ssa_add_inst(ssa,guard.block,(AirSsaVal){.op=AIR_IMM,.type=call.type});
  for(unsigned j=0;j<nargs;j++){
    if(!actual[j]){
      const AirSsaVal *a=&ssa->vals[args[j]];
      actual[j]=air_ssa_add_inst(ssa,guard.seed,(AirSsaVal){.op=AIR_IMM,.type=a->type,.imm=a->imm});
      if(!actual[j])return -1;
    }
    ssa->call_args[ssa->calls[call.call_idx].desc.arg_start+j].val=actual[j];
  }
  call.line=0;call.debug_location=0;
  AirValueId init=air_ssa_add_inst(ssa,guard.seed,call);
  AirValueId phi=air_spl_mem_guard_phi(ssa,&guard,call.type,dummy,init);
  if(!phi)return -1;
  air_ssa_replace_with(ssa,id,phi);
  return 1;
}

static inline int air_ssa_licm_pass(AirSsa *ssa, const AirAaFacts *fa,
                                    int ordinary, int hoist_loads, int hoist_calls,
                                    AirSsaOptStats *stats) {
  if (!ssa || !ssa->flow.idom || ssa->nb < 2u) return 0;
  int any_cyclic = 0;
  for (unsigned b = 0; b < ssa->nb; b++) {
    if (ssa->flow.reachable[b] && ssa->flow.cyclic[b]) { any_cyclic = 1; break; }
  }
  if (!any_cyclic) return 0;
  AirLoopInfo li;
  if (!air_loop_info_build(ssa->src, &ssa->flow, &li)) return 0;
  if (!li.nloops) { air_loop_info_free(&li); return 0; }

  unsigned nb = ssa->nb;
  uint32_t *in_loop = (uint32_t *)calloc(nb, sizeof *in_loop);
  uint32_t *exec_guar = (uint32_t *)calloc(nb, sizeof *exec_guar);
  if (!in_loop || !exec_guar) {
    free(in_loop); free(exec_guar);
    air_loop_info_free(&li);
    return 0;
  }

  int changed = 0, cfg_split = 0, guard_rebuilt = 0;
  uint32_t epoch = 0;

  /* Innermost-to-outermost loop order enables multi-level hoisting automatically! */
  for (uint32_t idx = li.nloops; idx-- > 0;) {
    const AirLoop *lp = &li.loops[idx];
    if (lp->irreducible || lp->preheader == AIR_FLOW_NONE ||
        lp->preheader >= nb || lp->block_cnt > 512u)
      continue;

    AirBlockId h = lp->header;
    AirBlockId pre = lp->preheader;
    if (!air_flow_dominates(&ssa->flow, pre, h)) continue;

    ++epoch;
    for (uint32_t k = 0; k < lp->block_cnt; k++)
      in_loop[li.blocks[lp->block_off + k]] = epoch;

    /* Compute must-execute header prefix (stops at first branch or trapping barrier). */
    {
      AirBlockId cur = h;
      while (cur < nb && in_loop[cur] == epoch && exec_guar[cur] != epoch) {
        exec_guar[cur] = epoch;
        int stop = 0;
        for (AirValueId id = ssa->blocks[cur].first_inst; id; id = ssa->vals[id].next) {
          const AirSsaVal *v = &ssa->vals[id];
          if (v->dead) continue;
          if (air_ssa_is_volatile(v) || air_has_side_effect(v->op)) {
            stop = 1;
            break;
          }
        }
        if (stop) break;
        const AirFlow *g = &ssa->flow;
        if (g->off[cur + 1u] - g->off[cur] != 1u) break;
        AirBlockId nxt = g->to[g->off[cur]];
        if (nxt == h || nxt >= nb || in_loop[nxt] != epoch) break;
        cur = nxt;
      }
    }

    /* Summarize loop writes & calls for invariant load alias proofs. */
    AirMemStoreRec writes[64];
    unsigned nwrites = 0;
    int writes_overflow = 0, frame_calls_write = 0, has_call = 0;
    for (uint32_t k = 0; k < lp->block_cnt; k++) {
      AirBlockId b = li.blocks[lp->block_off + k];
      for (AirValueId id = ssa->blocks[b].first_inst; id; id = ssa->vals[id].next) {
        const AirSsaVal *v = &ssa->vals[id];
        if (v->dead) continue;
        if (v->op == AIR_STORE) {
          AirMemKey sk;
          if (!air_mem_build_key(ssa, v, &sk) || nwrites >= 64u)
            writes_overflow = 1;
          else
            writes[nwrites++] = (AirMemStoreRec){.key = sk, .orig_id = v->orig_id};
        } else if (v->op == AIR_CALL) {
          has_call = 1;
          const AirSsaCall *c = &ssa->calls[v->call_idx];
          if (!c->desc.mem_read_only) writes_overflow = 1;
          if (!c->desc.frame_read_only || c->desc.sysv_ret_abi)
            frame_calls_write = 1;
        } else if (air_mem_inst_is_barrier(ssa, v)) {
          writes_overflow = 1;
          frame_calls_write = 1;
        }
      }
    }

    AirBlockId guard_body=AIR_FLOW_NONE;
    if(hoist_calls&&ssa->blocks[h].exit==AIR_JNZ){
      AirBlockId t=ssa->blocks[h].target,f=ssa->blocks[h].target_false;
      int ti=t<nb&&in_loop[t]==epoch,fi=f<nb&&in_loop[f]==epoch;
      if(ti!=fi){
        AirBlockId b=ti?t:f;
        if(b!=h&&ssa->flow.roff[b+1u]-ssa->flow.roff[b]==1u&&
           ssa->flow.from[ssa->flow.roff[b]]==h)guard_body=b;
      }
    }
    /* Bound hoisted values per loop to avoid inflating register pressure. */
    unsigned hoist_budget = has_call ? 4u : 8u;
    unsigned hoisted_here = 0;
    AirBlockId dst_pre = lp->preheader_dedicated ? pre : AIR_FLOW_NONE;

    for (uint32_t k = 0; k < lp->block_cnt && hoisted_here < hoist_budget && !guard_rebuilt; k++) {
      AirBlockId b = li.blocks[lp->block_off + k];
      int guar_here = (exec_guar[b] == epoch);
      int call_guar = hoist_calls&&(b==h||b==guard_body); /* actual loop entry, before an exit/branch */

      for (AirValueId id = ssa->blocks[b].first_inst;
           id && hoisted_here < hoist_budget;) {
        AirValueId nxt = ssa->vals[id].next;
        AirSsaVal *v = &ssa->vals[id];
        if (v->dead) { id = nxt; continue; }

        int guar_before = guar_here;
        if (guar_here && (air_ssa_is_volatile(v) || air_has_side_effect(v->op)))
          guar_here = 0;

        int call_before=call_guar;
        if(call_guar&&!air_ssa_total_call_prefix_safe(v))call_guar=0;
        AirValueId call_args[3]={0};unsigned call_nargs=0;
        int is_call=hoist_calls&&call_before&&v->op==AIR_CALL&&
                    air_ssa_total_call_args(ssa,v,call_args,&call_nargs);
        int is_load = (v->op == AIR_LOAD);
        int cost = is_call?8:!ordinary?-1:
            is_load ? (hoist_loads ? 4 : -1) : air_ssa_licm_pure_cost(ssa, v);
        if (cost < 0) { id = nxt; continue; }
        /* A symbolic/data address is one RIP-relative lea that backends
         * rematerialize at each use. Hoisting it out of a loop that calls
         * pins a copy in a callee-saved register or a spill slot for the
         * whole loop, which costs more than recomputing it. */
        if (has_call && (v->op == AIR_DATA_ADDR ||
                         (v->op == AIR_IMM && v->symbol_kind != AIR_SYMBOL_NONE))) {
          id = nxt;
          continue;
        }

        /* Every operand must be defined outside the loop (and dominate preheader). */
        int ar = air_arity(v->op);
        AirValueId ops[3] = {v->a, v->b, v->c};
        if(is_call){ar=(int)call_nargs;memcpy(ops,call_args,sizeof ops);}
        int all_inv = 1, need_literal=0;
        for (int o = 0; o < ar; o++) {
          AirValueId r = air_ssa_root(ssa, ops[o]);
          if (!r || ssa->vals[r].dead) { all_inv = 0; break; }
          if (air_ssa_is_literal(ssa, r)) {
            if(is_call){
              AirBlockId rb=ssa->vals[r].block;
              if(rb!=dst_pre&&(rb>=nb||in_loop[rb]==epoch||
                  !air_flow_dominates(&ssa->flow,rb,pre)))need_literal=1;
            }
            continue;
          }
          AirBlockId rb = ssa->vals[r].block;
          if (rb >= nb || in_loop[rb] == epoch) { all_inv = 0; break; }
          if (rb != dst_pre && !air_flow_dominates(&ssa->flow, rb, pre)) {
            all_inv = 0;
            break;
          }
        }
        if (!all_inv || (is_call&&need_literal&&!air_ssa_call_operands_unique(ssa,id))) {
          id = nxt; continue;
        }

        if(is_call&&b==guard_body){
          /* Ordinary LICM may already have split the old preheader.
             The original loop/flow snapshot is no longer a guard proof. */
          if(cfg_split){id=nxt;continue;}
          int r=air_ssa_total_call_guarded(ssa,h,pre,b,id,call_args,call_nargs);
          if(r<0){
            free(in_loop);free(exec_guar);air_loop_info_free(&li);return -1;
          }
          if(!r){id=nxt;continue;}
          stats->pure_call_hoists++;stats->licm_hoists++;stats->licm_splits+=3;
          if(getenv("AIR_SSA_PURE_CALL_TRACE"))
            fprintf(stderr,"AIR_PURE_CALL_GUARDED_LICM header=%u body=%u args=%u\n",h,b,call_nargs);
          changed=1;cfg_split=1;guard_rebuilt=1;break;
        }

        /* Avoid hoisting trivial ADD(x, imm32) or compare-only ops if cheap,
         * unless it feeds a load or another hoisted op; hoist cost >= 1 ops
         * (including shifts/muls/casts/address bases & invariant loads). */
        if (is_load) {
          AirMemKey lk;
          if (!air_mem_build_key(ssa, v, &lk)) { id = nxt; continue; }
          int safe_load = 0;
          if (!writes_overflow) {
            int frame_safe = (lk.base_kind == AIR_MEM_BASE_FRAME && fa &&
                              fa->frame_no_escape && !frame_calls_write &&
                              lk.offset < 0 &&
                              ssa->src && lk.offset >= -(int64_t)ssa->src->frame_size &&
                              lk.offset + (int64_t)lk.width <= 0);
            if (guar_before || frame_safe) {
              int alias = 0;
              for (unsigned w = 0; w < nwrites; w++) {
                if (air_mem_may_alias(ssa, fa, &lk, v->orig_id,
                                      &writes[w].key, writes[w].orig_id)) {
                  alias = 1;
                  break;
                }
              }
              if (!alias) safe_load = 1;
            }
          }
          if (!safe_load) { id = nxt; continue; }
        }

        /* Materialize dedicated split preheader lazily on first hoist! */
        if (dst_pre == AIR_FLOW_NONE) {
          dst_pre = air_ssa_split_preheader(ssa, pre, h);
          if (dst_pre == AIR_FLOW_NONE) break;
          cfg_split = 1;
          stats->licm_splits++;
        }

        /* Clone any numeric literal operands not dominating dst_pre into dst_pre
         * BEFORE moving `id` (so dominance holds strictly inside dst_pre!). */
        for (int o = 0; o < ar; o++) {
          AirValueId r = air_ssa_root(ssa, ops[o]);
          if (r && air_ssa_is_literal(ssa, r)) {
            AirBlockId rb = ssa->vals[r].block;
            if (rb != dst_pre &&
                (rb >= nb || in_loop[rb] == epoch ||
                 !air_flow_dominates(&ssa->flow, rb, pre))) {
              AirType rt = ssa->vals[r].type;
              uint64_t rimm = ssa->vals[r].imm;
              AirValueId cloned = air_ssa_add_inst(
                  ssa, dst_pre,
                  (AirSsaVal){.op = AIR_IMM, .type = rt,
                              .imm = rimm, .line = ssa->blocks[dst_pre].line});
              if (!cloned) { all_inv = 0; break; }
              /* air_ssa_add_inst may realloc ssa->vals; reload v! */
              v = &ssa->vals[id];
              if(is_call)ssa->call_args[ssa->calls[v->call_idx].desc.arg_start+o].val=cloned;
              else if (o == 0) v->a = cloned;
              else if (o == 1) v->b = cloned;
              else v->c = cloned;
            }
          }
        }
        if (!all_inv) { id = nxt; continue; }

        air_ssa_move_inst(ssa, id, dst_pre);
        v = &ssa->vals[id];
        v->line = ssa->blocks[dst_pre].line;
        v->debug_location = 0;
        hoisted_here++;
        stats->licm_hoists++;
        if (is_load) stats->licm_loads++;
        if(is_call){
          stats->pure_call_hoists++;
          if(getenv("AIR_SSA_PURE_CALL_TRACE"))
            fprintf(stderr,"AIR_PURE_CALL_LICM header=%u entered_pre=%u args=%u\n",h,dst_pre,call_nargs);
        }
        changed = 1;
        id = nxt;
      }
    }
    /* If we split a preheader, rebuild flow before outer loops run so
     * dominators stay consistent for subsequent iterations! */
    if (cfg_split) break;
  }

  free(in_loop);
  free(exec_guar);
  air_loop_info_free(&li);
  if (cfg_split&&!guard_rebuilt) {
    if (!air_ssa_rebuild_flow(ssa)) return -1;
  }
  if (changed) { ssa->uses_valid = 0; ssa->pruned_clean = 0; }
  return changed;
}

/* A short-circuit signed range test on one exact SSA value is also an
 * unsigned interval. Keep the existing CFG/SCCP machinery: strengthen
 * the first guard and materialize the second guard's determined value.
 * The second guard may not have observable operations or a distinct
 * rejection-phi edge. Do not change unrelated uses of either comparison. */
typedef struct {
  AirValueId cmp, value, limit;
  AirCc cc;
  unsigned width,nchain;
  AirValueId chain[8];
  bool accept_cmp;
  uint64_t bits;
} AirSsaIntervalGuard;

static inline bool air_ssa_interval_guard(const AirSsa *ssa,AirBlockId block,
                                          bool accept_true,AirSsaIntervalGuard *g){
  const AirSsaBlock *bb=&ssa->blocks[block];
  if(bb->exit!=AIR_JNZ||!bb->result)return false;
  AirValueId id=air_ssa_root_const(ssa,bb->result),user=0;
  *g=(AirSsaIntervalGuard){0};
  for(;;){
    if(!id||g->nchain==8)return false;
    const AirSsaVal *v=&ssa->vals[id];
    if(v->kind!=AIR_SSA_KIND_INST||v->dead||v->block!=block||
       v->symbol_kind!=AIR_SYMBOL_NONE)return false;
    unsigned use=ssa->use_head[id];
    if(!use||ssa->uses[use].next||ssa->uses[use].user!=user||ssa->uses[use].block!=block)return false;
    g->chain[g->nchain++]=id;
    if(v->op==AIR_ZERO)accept_true=!accept_true;
    else if(v->op==AIR_ICMP&&(v->aux==AIR_CC_EQ||v->aux==AIR_CC_NE)){
      AirValueId lit=air_ssa_root_const(ssa,v->b);
      if(!air_ssa_is_literal_root(ssa,lit)||ssa->vals[lit].imm)return false;
      if(v->aux==AIR_CC_EQ)accept_true=!accept_true;
    }else if(v->op!=AIR_ZEXT&&v->op!=AIR_SEXT&&v->op!=AIR_COPY)break;
    user=id;id=air_ssa_root_const(ssa,v->a);
  }
  const AirSsaVal *v=&ssa->vals[id];
  if(v->op!=AIR_ICMP||
     (v->type!=AIR_BOOL&&air_int_width(v->type)!=64u)||
     (unsigned)v->aux>AIR_CC_UGE)return false;
  AirValueId a=air_ssa_root_const(ssa,v->a),b=air_ssa_root_const(ssa,v->b);
  if(!a||!b)return false;
  AirCc cc=(AirCc)v->aux;
  if(!accept_true)cc=air_invert_icmp(cc);
  if(!air_ssa_is_literal_root(ssa,b)){
    if(!air_ssa_is_literal_root(ssa,a))return false;
    AirValueId x=a;a=b;b=x;cc=air_swap_icmp(cc);
  }
  if(air_ssa_is_literal_root(ssa,a))return false;
  unsigned w=air_int_width(ssa->vals[a].type);
  if((w!=32&&w!=64)||air_int_width(ssa->vals[b].type)!=w)return false;
  uint64_t mask=w==64?UINT64_MAX:(UINT64_C(1)<<w)-1;
  g->cmp=id;g->value=a;g->limit=b;g->cc=cc;g->width=w;
  g->bits=ssa->vals[b].imm&mask;g->accept_cmp=accept_true;
  return true;
}

static inline bool air_ssa_interval_lower(const AirSsaIntervalGuard *g){
  uint64_t max=g->width==64?UINT64_MAX:UINT32_MAX;
  return (g->cc==AIR_CC_SGE&&!g->bits)||(g->cc==AIR_CC_SGT&&g->bits==max);
}

static inline bool air_ssa_interval_upper(const AirSsaIntervalGuard *g){
  uint64_t sign=UINT64_C(1)<<(g->width-1);
  return g->bits<sign&&(g->cc==AIR_CC_SLE||(g->cc==AIR_CC_SLT&&g->bits));
}

static inline int air_ssa_interval_guard_pass(AirSsa *ssa){
  if(!ssa->uses_valid&&!air_ssa_rebuild_uses(ssa))return 0;
  unsigned changed=0,original_nvals=ssa->nvals;
  const AirFlow *flow=&ssa->flow;
  for(unsigned b=0;b<ssa->nb;b++){
    AirSsaBlock *head=&ssa->blocks[b];
    if(!flow->reachable[b]||head->exit!=AIR_JNZ||head->target==head->target_false)continue;
    for(unsigned arm=0;arm<2;arm++){
      AirBlockId mid=arm?head->target_false:head->target;
      AirBlockId fail=arm?head->target:head->target_false;
      if(mid==b||fail==b||mid>=ssa->nb||fail>=ssa->nb||
         flow->roff[mid+1]-flow->roff[mid]!=1||
         flow->from[flow->roff[mid]]!=b||ssa->blocks[fail].first_phi)continue;
      AirSsaBlock *guard=&ssa->blocks[mid];
      if(guard->exit!=AIR_JNZ||guard->first_phi||guard->target==guard->target_false)continue;
      bool mid_true=guard->target_false==fail;
      if(!mid_true&&guard->target!=fail)continue;
      AirBlockId success=mid_true?guard->target:guard->target_false;
      if(success==mid||success==b||success==fail)continue;
      AirSsaIntervalGuard g1,g2;
      if(!air_ssa_interval_guard(ssa,b,!arm,&g1)||
         !air_ssa_interval_guard(ssa,mid,mid_true,&g2)||
         g1.cmp>original_nvals||g2.cmp>original_nvals||
         g1.value!=g2.value||g1.width!=g2.width)continue;
      bool first_upper=air_ssa_interval_upper(&g1);
      if(!(first_upper?air_ssa_interval_lower(&g2):
          air_ssa_interval_lower(&g1)&&air_ssa_interval_upper(&g2)))continue;
      /* Skip only a comparison and its literals. No calls, volatile reads,
       * trapping expressions, or writes may disappear from failure paths. */
      bool pure=true;
      for(AirValueId id=guard->first_inst;id;id=ssa->vals[id].next){
        const AirSsaVal *v=&ssa->vals[id];
        if(v->dead)continue;
        if(v->symbol_kind!=AIR_SYMBOL_NONE){pure=false;break;}
        switch(v->op){
        case AIR_IMM:case AIR_ZERO:case AIR_ZEXT:case AIR_SEXT:
        case AIR_COPY:case AIR_ICMP:break;
        default:pure=false;break;
        }
        if(!pure)break;
      }
      if(!pure)continue;
      AirSsaIntervalGuard limit=first_upper?g1:g2;
      AirValueId upper=limit.limit;
      if(!first_upper){
        /* Literal from the second block does not necessarily dominate the
         * first guard. Place an unlocated copy before the first comparison. */
        AirType t=ssa->vals[upper].type;
        upper=air_ssa_add_inst(ssa,b,(AirSsaVal){.op=AIR_IMM,.type=t,.imm=ssa->vals[upper].imm});
        if(!upper)continue;
        air_ssa_unlink_inst(ssa,upper);
        AirSsaVal *before=&ssa->vals[g1.cmp],*ins=&ssa->vals[upper];
        ins->prev=before->prev;ins->next=g1.cmp;
        if(before->prev)ssa->vals[before->prev].next=upper;
        else head->first_inst=upper;
        before->prev=upper;
      }
      AirCc cc=limit.cc==AIR_CC_SLT?AIR_CC_ULT:AIR_CC_ULE;
      if(!g1.accept_cmp)cc=air_invert_icmp(cc);
      AirSsaVal *v=&ssa->vals[g1.cmp],*next=&ssa->vals[g2.cmp];
      v->aux=cc;v->a=g1.value;v->b=upper;
      next->op=AIR_IMM;next->a=next->b=next->c=0;next->aux=0;
      next->imm=g2.accept_cmp;next->orig_id=0;next->debug_location=0;next->line=0;
      changed++;
      break;
    }
  }
  if(changed) { ssa->uses_valid=0; ssa->pruned_clean=0; }
  return (int)changed;
}

/* ---------------------------------------------------------------------------
 * Unified Fixpoint Driver: air_ssa_optimize
 * ------------------------------------------------------------------------- */

/* Initialized frame cells carried through an entered self-loop.
 * Keep write-through stores: no exit writeback, speculative loads or CFG
 * edits. Preheader incoming value is an actual reaching store RHS, never
 * reconstructed from an address or guessed initialization. Only complete
 * scalar accesses to an in-bounds frame range qualify. The same alias and
 * effect proof as ordinary memory forwarding is required; address escape
 * assumptions are not needed because the original stores remain observable. */
typedef struct {
  AirMemKey key;
  AirValueId load, init, next;
} AirSsaFrameLoopCell;

static inline int air_ssa_loop_cell_bounded(const AirSsa *ssa,
                                            const AirAaFacts *fa,
                                            const AirMemKey *k) {
  const AirFunction *f = ssa->src;
  if (!f || !fa || k->base_kind != AIR_MEM_BASE_FRAME ||
      (k->width != 4u && k->width != 8u) ||
      air_int_width(k->type) != k->width * 8u ||
      k->offset >= 0 || k->offset < -(int64_t)f->frame_size ||
      k->offset > -(int64_t)k->width)
    return 0;
  return 1;
}

/* Find the exact reaching initialized scalar along a bounded, single-
 * predecessor chain ending at the dedicated loop entry. No store movement:
 * if a join, opaque effect, or potentially aliasing intervening store is
 * encountered before a matching definition, decline. */
static inline AirValueId air_ssa_loop_cell_init(const AirSsa *ssa,
                                               const AirAaFacts *fa,
                                               AirBlockId pre,
                                               const AirMemKey *key,
                                               uint32_t orig) {
  const AirFlow *g = &ssa->flow;
  AirBlockId b = pre;
  unsigned visited = 0;
  for (unsigned depth = 0; depth < 8u; ++depth) {
    for (AirValueId id = ssa->blocks[b].last_inst; id; id = ssa->vals[id].prev) {
      const AirSsaVal *v = &ssa->vals[id];
      if (v->dead) continue;
      if (++visited > 256u || v->op == AIR_CALL || air_mem_inst_is_barrier(ssa, v)) return 0;
      if (v->op != AIR_STORE) continue;
      AirMemKey sk;
      if (!air_mem_build_key(ssa, v, &sk)) return 0;
      if (air_mem_same_location(key, &sk)) {
        AirValueId rhs = air_ssa_root_const(ssa, v->b);
        return sk.type == key->type && rhs &&
               ssa->vals[rhs].type == key->type ? rhs : 0;
      }
      if (air_mem_may_alias(ssa, fa, key, orig, &sk, v->orig_id)) return 0;
    }
    AirBlockId pred = AIR_FLOW_NONE;
    unsigned n = 0;
    for (unsigned i = g->roff[b]; i < g->roff[b + 1u]; ++i) {
      AirBlockId p = g->from[i];
      if (!g->reachable[p]) continue;
      pred = p; ++n;
    }
    if (n != 1u || pred == b || !air_flow_dominates(g,pred,b)) return 0;
    b = pred;
  }
  return 0;
}

/* Return the number of actual header loads replaced with loop phis.
 * Plan all updates to each loop before mutation. New phis are ordinary
 * canonical SSA values without original AirVar slots. */
static inline unsigned air_ssa_frame_loop_cells_pass(AirSsa *ssa,
                                                        const AirAaFacts *fa) {
  const AirFunction *f = ssa->src;
  if (!fa || !f || f->has_setjmp || f->nasms || f->npins || f->bc_fail_fn ||
      f->is_vararg || f->x64_cfi || f->x64_place_raw ||
      f->frame_size <= 0 || ssa->nb < 3u)
    return 0;
  /* The first implementation deliberately targets already-entered one-block
   * loops. The self-edge store executes once for every taken loop iteration,
   * and the unique incoming entry already contains an initialized value. */
  const AirFlow *g = &ssa->flow;
  unsigned changed = 0;
  /* A self-loop with exactly one other incoming edge is already represented
   * in the indexed CFG. No separate natural-loop/alias analysis is needed. */
  for (AirBlockId h = 1u; h < ssa->nb; ++h) {
    if (!g->reachable[h] || ssa->blocks[h].exit != AIR_JNZ ||
        g->off[h + 1u] - g->off[h] != 2u ||
        g->roff[h + 1u] - g->roff[h] != 2u) continue;
    unsigned aedge = g->to[g->off[h]], bedge = g->to[g->off[h] + 1u];
    if ((aedge == h) == (bedge == h)) continue; /* exactly one self edge */
    AirBlockId pa = g->from[g->roff[h]], pb = g->from[g->roff[h]+1u];
    if ((pa == h) == (pb == h)) continue;
    AirBlockId pre = pa == h ? pb : pa;
    if (pre >= ssa->nb || !g->reachable[pre] ||
        !air_flow_dominates(g,pre,h) ||
        g->off[pre + 1u] - g->off[pre] != 1u ||
        g->to[g->off[pre]] != h) continue;

    typedef struct { AirMemKey key; AirValueId id; uint8_t store; } Access;
    Access a[64];
    unsigned na = 0, ni = 0;
    int bad = 0;
    for (AirValueId id = ssa->blocks[h].first_inst; id; id = ssa->vals[id].next) {
      const AirSsaVal *v = &ssa->vals[id];
      if (v->dead) continue;
      if (++ni > 160u || v->op == AIR_CALL || air_mem_inst_is_barrier(ssa,v)) {
        bad = 1; break;
      }
      if (v->op != AIR_LOAD && v->op != AIR_STORE) continue;
      if (na == 64u || !air_mem_build_key(ssa,v,&a[na].key)) {
        bad = 1; break;
      }
      a[na].id = id;
      a[na].store = v->op == AIR_STORE;
      ++na;
    }
    if (bad || na < 4u) continue;
    AirSsaFrameLoopCell plan[4];
    unsigned np = 0;
    for (unsigned q = 0; q < na && np < 4u; ++q) {
      const Access *x = &a[q];
      if (x->store || !air_ssa_loop_cell_bounded(ssa,fa,&x->key)) continue;
      unsigned nr = 0, nw = 0, sw = 0;
      int alias = 0;
      for (unsigned j = 0; j < na; ++j) {
        const Access *y = &a[j];
        if (air_mem_same_location(&x->key,&y->key)) {
          if (y->key.type != x->key.type) { alias = 1; break; }
          if (y->store) { ++nw; sw = j; } else ++nr;
        } else if (y->store && air_mem_may_alias(ssa,fa,&x->key,
                       ssa->vals[x->id].orig_id,&y->key,
                       ssa->vals[y->id].orig_id)) {
          alias = 1; break;
        }
      }
      if (alias || nr != 1u || nw != 1u || sw <= q) continue;
      AirValueId next = air_ssa_root_const(ssa,ssa->vals[a[sw].id].b);
      if (!next || next == x->id || ssa->vals[next].type != x->key.type) continue;
      AirValueId init = air_ssa_loop_cell_init(ssa,fa,pre,&x->key,
                                             ssa->vals[x->id].orig_id);
      if (!init) continue;
      plan[np++] = (AirSsaFrameLoopCell){x->key,x->id,init,next};
    }
    /* A group of at least two cells amortizes extra cross-block live ranges;
     * each removed per-iteration memory read is already initialized. */
    if (np < 2u || ssa->budget < 3u*np) continue;

    /* Exact reverse-edge ordinals: do not infer them from borrowed CSR order.
     * Reserve both value and operand storage before making any change. */
    unsigned edge_end = g->roff[h + 1u];
    uint32_t *edge_of_rev = (uint32_t *)calloc(edge_end,sizeof *edge_of_rev);
    if (!edge_of_rev) continue;
    unsigned seen = 0;
    for (unsigned j = g->roff[h]; j < edge_end; ++j) {
      AirBlockId p = g->from[j];
      if (!g->reachable[p] || (p != h && p != pre) ||
          (seen & (p == h ? 1u : 2u))) { bad = 1; break; }
      seen |= p == h ? 1u : 2u;
      unsigned edge = AIR_FLOW_NONE;
      for (unsigned e = g->off[p]; e < g->off[p + 1u]; ++e) {
        if (g->to[e] != h) continue;
        if (edge != AIR_FLOW_NONE) { bad = 1; break; }
        edge = e;
      }
      if (edge == AIR_FLOW_NONE || bad) { bad = 1; break; }
      edge_of_rev[j] = edge;
    }
    if (bad || seen != 3u) { free(edge_of_rev); continue; }
    void *vals = air_ssa_grow(ssa->vals,&ssa->vcap,ssa->nvals+np+1u,
                             sizeof *ssa->vals,2u*AIR_MAX_VALUES);
    if (!vals) { free(edge_of_rev); continue; }
    ssa->vals = vals;
    void *args = air_ssa_grow(ssa->phi_args,&ssa->phi_arg_cap,
                             ssa->nphi_args+2u*np,sizeof *ssa->phi_args,
                             4u*AIR_MAX_VALUES);
    if (!args) { free(edge_of_rev); continue; }
    ssa->phi_args = args;
    for (unsigned j = 0; j < np; ++j) {
      AirSsaFrameLoopCell *p = &plan[j];
      if (!air_ssa_create_phi(ssa,h,AIR_FLOW_NONE,p->key.type,0,edge_of_rev)) break;
      AirValueId phi = ssa->nvals;
      AirSsaVal *pv = &ssa->vals[phi];
      /* Synthetic phi moves have no producer-owned source location.
       * The eliminated load's original source row may disappear. */
      for (unsigned k = 0; k < pv->arg_count; ++k) {
        AirSsaPhiArg *arg = &ssa->phi_args[pv->arg_first+k];
        arg->val = arg->pred == h ? p->next : p->init;
      }
      air_ssa_replace_with(ssa,p->load,phi);
      ++changed;
    }
    free(edge_of_rev);
  }
  return changed;
}

static inline int air_ssa_optimize_borrowed_impl(AirSsa *ssa,
                                            const AirSsaOptConfig *cfg,
                                            const AirAaFacts *borrowed_fa,
                                            AirSsaOptStats *stats_out,
                                            int *freshly_pruned) {
  if (freshly_pruned) *freshly_pruned = 0;
  AirSsaOptConfig c = cfg ? *cfg : air_ssa_opt_config_default();
  if (!c.max_rounds) c.max_rounds = 2u;
  AirSsaOptStats st = {0};
  if (!ssa || !ssa->flow.idom) {
    if (stats_out) *stats_out = st;
    return 0;
  }

  /* The interval matcher proves exact single uses. Borrowed SSA construction
   * can skip initial dead pruning, retaining unused comparisons that look
   * like extra users of a guard. Restore that proof prerequisite only for
   * this explicit trial, before building or borrowing AA facts. */
  static int ig_trial_cached = -1;
  int igt = __atomic_load_n(&ig_trial_cached, __ATOMIC_ACQUIRE);
  if (__builtin_expect(igt < 0, 0)) { igt = getenv("AIR_SSA_INTERVAL_GUARD_TRIAL") != NULL; __atomic_store_n(&ig_trial_cached, igt, __ATOMIC_RELEASE); }
  bool interval_trial = c.enable_sccp && (igt != 0);
  if (interval_trial && !ssa->pruned_clean && !air_ssa_prune_dead(ssa)) {
    if (stats_out) *stats_out = st;
    return 0;
  }

  /* Reuse borrowed AirAaFacts from AirPassState when available. */
  AirAaFacts fa_local = {0};
  const AirAaFacts *fa_ptr = NULL;
  int own_fa = 0;
  if (c.enable_mem_opt || c.enable_licm_loads || c.enable_spl_mem_pre) {
    if (borrowed_fa) {
      fa_ptr = borrowed_fa;
    } else if (ssa->src && air_aa_facts_build(ssa->src, &fa_local)) {
      fa_ptr = &fa_local;
      own_fa = 1;
    }
  }

  int any_changed = 0;
  int skip_local_only = (ssa->borrowed_flow && ssa->promoted_slots == 0);
  int repeat_total=air_aa_repeated_total_call(ssa->src);
  int run_sccp = c.enable_sccp && (!skip_local_only || interval_trial);
  int run_gvn = c.enable_gvn && (!skip_local_only||repeat_total);
  int run_mem = c.enable_mem_opt;
  int run_licm = c.enable_licm||c.enable_total_call_licm;
  for (unsigned r = 0; r < c.max_rounds; r++) {
    /* Do not carry the sealed prune witness through another pass. */
    if (freshly_pruned) *freshly_pruned = 0;
    int round_changed = 0;
    AirSsaOptStats pre = st;
    st.rounds++;

    int c_sccp = 0, c_gvn = 0, c_mem = 0, c_licm = 0;
    if (run_sccp) {
      if (interval_trial) {
        int n = air_ssa_interval_guard_pass(ssa);
        st.interval_guards += (unsigned)n;
        c_sccp = n != 0;
      }
      int cfg_result = air_ssa_sccp_pass(ssa, &st);
      if (cfg_result < 0) {
        if (own_fa) air_aa_facts_dispose(&fa_local);
        if (stats_out) *stats_out = st;
        return 0;
      }
      c_sccp |= cfg_result;
      round_changed |= c_sccp;
    }

    int c_nsw = 0;
    if ((c.enable_sccp || c.enable_gvn) && (run_sccp || run_gvn || c_sccp)) {
      if (air_ssa_nsw_sext_pass(ssa)) {
        c_nsw = 1;
        round_changed = 1;
        ssa->pruned_clean = 0;
        if (!air_ssa_prune_dead(ssa)) {
          if (own_fa) air_aa_facts_dispose(&fa_local);
          if (stats_out) *stats_out = st;
          return 0;
        }
      }
    }

    if (c.enable_gvn && (run_gvn || c_sccp || c_nsw)) {
      c_gvn = air_ssa_gvn_pass(ssa, &st);
      round_changed |= c_gvn;
    }

    if (c.enable_mem_opt && (run_mem || c_sccp || c_gvn)) {
      AirMemOptStats mst = {0};
      if (air_mem_opt_ssa(ssa, fa_ptr, &mst)) {
        st.mem_loads_fwd += mst.loads_forwarded;
        st.mem_store_to_load += mst.store_to_load;
        st.mem_stores_dead += mst.redundant_stores + mst.dead_stores;
        ssa->pruned_clean = 0;
        c_mem = 1;
        round_changed = 1;
      }
    }

    int c_range = 0;
    if (c.enable_sccp && (r == 0u || run_sccp || c_sccp || c_gvn || c_mem)) {
      c_range = air_ssa_range_combine_pass(ssa, &st);
      if (c_range < 0) {
        if (own_fa) air_aa_facts_dispose(&fa_local);
        if (stats_out) *stats_out = st;
        return 0;
      }
      if (c_range) ssa->pruned_clean = 0;
      round_changed |= c_range;
    }

    if ((c.enable_licm||c.enable_total_call_licm) && (run_licm || c_sccp || c_gvn || c_mem || c_range)) {
      c_licm = air_ssa_licm_pass(ssa, fa_ptr,c.enable_licm,
                                 c.enable_licm_loads,c.enable_total_call_licm,&st);
      if(c_licm<0){
        if(own_fa)air_aa_facts_dispose(&fa_local);
        if(stats_out)*stats_out=st;
        return 0;
      }
      round_changed |= c_licm;
    }

    if (round_changed) {
      any_changed = 1;
      if (!air_ssa_prune_dead(ssa)) {
        if (own_fa) air_aa_facts_dispose(&fa_local);
        if (stats_out) *stats_out = st;
        return 0;
      }
      if (freshly_pruned) *freshly_pruned = 1;
      /* Gate follow-up round sub-passes to only those whose inputs changed. */
      int d_consts = (st.interval_guards != pre.interval_guards) ||
                     (st.sccp_consts != pre.sccp_consts) ||
                     (st.sccp_branches != pre.sccp_branches) ||
                     (st.gvn_identities != pre.gvn_identities) ||
                     (st.mem_loads_fwd != pre.mem_loads_fwd);
      int d_fwd_hoist = (st.mem_loads_fwd != pre.mem_loads_fwd) ||
                        (st.licm_hoists != pre.licm_hoists);
      run_sccp = c.enable_sccp && d_consts;
      run_gvn  = c.enable_gvn  && d_fwd_hoist;
      run_mem  = c.enable_mem_opt && (st.licm_hoists != pre.licm_hoists);
      run_licm = (c.enable_licm||c.enable_total_call_licm) && (st.licm_splits != pre.licm_splits);
      if (!run_sccp && !run_gvn && !run_mem && !run_licm) break;
    } else {
      break;
    }
  }

  if(c.enable_frame_loop_cells&&c.enable_mem_opt){
    unsigned n=air_ssa_frame_loop_cells_pass(ssa,fa_ptr);
    if(n){
      st.frame_loop_cells+=n;
      st.mem_loads_fwd+=n;
      any_changed=1;
      if(freshly_pruned)*freshly_pruned=0;
      if(!air_ssa_prune_dead(ssa)){
        if(own_fa)air_aa_facts_dispose(&fa_local);
        if(stats_out)*stats_out=st;
        return 0;
      }
      if(freshly_pruned)*freshly_pruned=1;
    }
  }
  /* PRE can split a critical edge of a triangular region. Run it last so
   * loop and other analyses never consume a stale original block map. */
  if (c.enable_spl_mem_pre) {
    int n = air_spl_mem_pre(ssa, fa_ptr);
    int loops = n < 0 ? -1 : air_spl_mem_loop_pre(ssa, fa_ptr);
    if (n < 0 || loops < 0 || ((n || loops) && !air_ssa_prune_dead(ssa))) {
      if (own_fa) air_aa_facts_dispose(&fa_local);
      if (stats_out) *stats_out = st;
      return 0;
    }
    if (n || loops) {
      st.spl_mem_loop += (unsigned)loops;
      st.spl_mem_pre += (unsigned)(n + loops);
      st.mem_loads_fwd += (unsigned)(n + loops);
      any_changed = 1;
      if (freshly_pruned) *freshly_pruned = 1;
    }
  }
  if (own_fa) air_aa_facts_dispose(&fa_local);
  if (stats_out) *stats_out = st;
  return any_changed;
}

static inline int air_ssa_optimize_borrowed(AirSsa *ssa,
                                            const AirSsaOptConfig *cfg,
                                            const AirAaFacts *borrowed_fa,
                                            AirSsaOptStats *stats_out) {
  return air_ssa_optimize_borrowed_impl(ssa, cfg, borrowed_fa, stats_out, NULL);
}

static inline int air_ssa_optimize_impl(AirSsa *ssa, const AirSsaOptConfig *cfg,
                                        AirSsaOptStats *stats_out, int *freshly_pruned) {
  return air_ssa_optimize_borrowed_impl(ssa, cfg, NULL, stats_out, freshly_pruned);
}

static inline int air_ssa_optimize(AirSsa *ssa, const AirSsaOptConfig *cfg,
                                   AirSsaOptStats *stats_out) {
  return air_ssa_optimize_borrowed(ssa, cfg, NULL, stats_out);
}

/* ---------------------------------------------------------------------------
 * Target-Independent -O2/-O3 Pipeline Hook Helper
 * ------------------------------------------------------------------------- */

/* Build canonical AirSsa from `f` (when `f->is_aot` / -O2+ is active), run
 * unified `air_ssa_optimize`, verify, and destroy back into `out` iff a
 * cross-block optimization fired without inflating non-SSA AirVar pressure.
 * Returns 1 when `out` holds newly allocated valid IR (release with
 * `air_ssa_destroy_free(out)`), or 0 when declined / unchanged (no output
 * allocated, caller keeps `f` intact). */
static inline int air_ssa_run_canonical_mapped(const AirFunction *f,
                                                 const AirSsaOptConfig *cfg,
                                                 AirFlow *borrowed_flow,
                                                 const AirAaFacts *borrowed_fa,
                                                 AirFunction *out,
                                                 AirSsaOptStats *stats_out,
                                                 int *all_promoted_out, AirSsaLowering *lower) {
  if (lower) *lower = (AirSsaLowering){0};
  if (stats_out) *stats_out = (AirSsaOptStats){0};
  if (all_promoted_out) *all_promoted_out = 0;
  if (!f || !out || !f->is_aot || !f->nb ||
      (f->nb<2u&&!air_aa_repeated_total_call(f)) || f->nb > 4096u || f->nv > 32768u)
    return 0;
  AirSsa ssa;
  if (!air_ssa_build_borrowed(f, borrowed_flow, &ssa)) return 0;
  int all_prom = (ssa.promoted_slots == f->nvars);
  AirSsaOptStats st = {0};
  int freshly_pruned;
  int changed = air_ssa_optimize_borrowed_impl(&ssa, cfg, borrowed_fa, &st, &freshly_pruned);
  if (all_promoted_out) *all_promoted_out = all_prom;
  int cross_win = (st.sccp_consts || st.sccp_branches || st.sccp_phis ||
                   st.gvn_reused || st.mem_loads_fwd || st.mem_store_to_load ||
                   st.mem_stores_dead || st.licm_hoists || st.interval_guards);
  if (!changed || !cross_win ||
      (cfg&&cfg->require_total_call_win&&!st.pure_call_cse&&!st.pure_call_hoists)||
      ((!f->skip_verify || st.interval_guards || st.frame_loop_cells || st.spl_mem_pre ||
          st.pure_call_cse || st.pure_call_hoists) && !air_ssa_verify(&ssa))) {
    air_ssa_free(&ssa);
    return 0;
  }
  /* Only the read-only verifier separates the sealed witness from destruction. */
  if (!air_ssa_destroy_mapped(&ssa, out, freshly_pruned, lower)) {
    air_ssa_free(&ssa);
    return 0;
  }
  /* When lowering back to block-local AirVars for non-SSA allocators, avoid
   * inflating cross-block AirVar pressure past the caller's original budget
   * unless structural wins (CFG/branch folding, LICM, or dead-store removal)
   * or low-pressure cross-block GVN outweigh the extra live range. */
  if (out->nvars > f->nvars &&
      !st.licm_hoists && !st.sccp_branches && !st.mem_stores_dead &&
      !(st.spl_mem_pre && out->nvars - f->nvars <= 2u) &&
      (out->nvars > 4u || st.gvn_reused == 0u)) {
    air_ssa_lowering_free(lower);
    air_ssa_destroy_free(out);
    air_ssa_free(&ssa);
    return 0;
  }
  /* Preserve source branch-probability hints when block indices are unchanged;
   * decline if CFG edits would invalidate __builtin_expect metadata. */
  if (f->source_hints) {
    if (out->nb == f->nb && ssa.nsplits == 0) {
      out->source_hints = f->source_hints;
    } else {
      air_ssa_lowering_free(lower);
      air_ssa_destroy_free(out);
      air_ssa_free(&ssa);
      return 0;
    }
  }
  static int ssa_opt_trace_cached = -1;
  int sot = __atomic_load_n(&ssa_opt_trace_cached, __ATOMIC_ACQUIRE);
  if (__builtin_expect(sot < 0, 0)) {
    sot = (getenv("AIR_SSA_FRAME_LOOP_CELLS_TRACE") != NULL ? 1 : 0) |
          (getenv("AIR_SSA_INTERVAL_GUARD_TRACE") != NULL ? 2 : 0);
    __atomic_store_n(&ssa_opt_trace_cached, sot, __ATOMIC_RELEASE);
  }
  if(st.frame_loop_cells&&(sot&1))
    fprintf(stderr,"SSA_FRAME_LOOP_CELLS cells=%u blocks=%u->%u values=%u->%u homes=%u->%u\n",
      st.frame_loop_cells,f->nb,out->nb,f->nv,out->nv,f->nvars,out->nvars);
  if(st.interval_guards&&(sot&2))
    fprintf(stderr,"SSA_INTERVAL_GUARDS hits=%u blocks=%u->%u values=%u->%u\n",
            st.interval_guards,f->nb,out->nb,f->nv,out->nv);
  if (st.spl_mem_pre && getenv("AIR_SSA_SPL_MEM_PRE_TRACE"))
    fprintf(stderr, "SSA_SPL_MEM_PRE loads=%u loop=%u blocks=%u->%u homes=%u->%u\n",
            st.spl_mem_pre, st.spl_mem_loop, f->nb, out->nb, f->nvars, out->nvars);
  if((st.pure_call_cse||st.pure_call_hoists)&&getenv("AIR_SSA_PURE_CALL_TRACE"))
    fprintf(stderr,"AIR_PURE_CALL_ACCEPT cse=%u licm=%u calls=%u->%u blocks=%u->%u\n",
       st.pure_call_cse,st.pure_call_hoists,f->ncalls,out->ncalls,f->nb,out->nb);
  if (stats_out) *stats_out = st;
  if (lower && !ssa.borrowed_flow) {
    lower->owned = ssa.flow;
    ssa.flow = (AirFlow){0};
  }
  air_ssa_free(&ssa);
  return 1;
}

static inline int air_ssa_run_canonical_borrowed(const AirFunction *f,
                                                 const AirSsaOptConfig *cfg,
                                                 AirFlow *borrowed_flow,
                                                 const AirAaFacts *borrowed_fa,
                                                 AirFunction *out,
                                                 AirSsaOptStats *stats_out,
                                                 int *all_promoted_out) {
  return air_ssa_run_canonical_mapped(f, cfg, borrowed_flow, borrowed_fa, out, stats_out,
                                      all_promoted_out, NULL);
}

static inline int air_ssa_run_canonical(const AirFunction *f,
                                        const AirSsaOptConfig *cfg,
                                        AirFunction *out,
                                        AirSsaOptStats *stats_out) {
  return air_ssa_run_canonical_borrowed(f, cfg, NULL, NULL, out, stats_out, NULL);
}
