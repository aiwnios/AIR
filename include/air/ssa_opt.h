/* Direct Mid-End Optimizer directly over Unified SSA AirFunction.
 *
 * Eliminates the AirSsa build -> optimize -> air_ssa_destroy round-trip when
 * AirFunction is already in SSA form (f->ssa_mode != 0). Uses AirFlow,
 * AirLoopInfo, AirAaFacts, AirPassState, and shared ssa_edit.h tombstones:
 *   1. Sparse Conditional Constant Propagation (SCCP) + constant JNZ folding
 *   2. Dominator-scoped Global Value Numbering (GVN) + algebraic identities
 *   3. Dominated Load Forwarding & Store-to-Load Forwarding (via AirAaFacts)
 *   4. Loop-Invariant Code Motion (LICM) into dominating preheaders
 *   5. Dead Code Elimination (DCE) & Trivial/Dead PHI Column Erasure
 *   6. Single shared air_ssa_compact_ex() pass removing tombstones & dead blocks. */
#pragma once
#include "ssa_edit.h"
#include "pass_state.h"
#include "canonicalize.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
  unsigned sccp_consts;
  unsigned sccp_branches;
  unsigned gvn_reused;
  unsigned gvn_identities;
  unsigned mem_forwarded;
  unsigned licm_hoists;
  unsigned dce_erased;
  unsigned phis_erased;
  unsigned blocks_pruned;
} AirDirectSsaOptStats;

/* ---------------------------------------------------------------------------
 * 1. Direct SSA SCCP over f->v[], AIR_PHI, and f->edge_args[]
 * ------------------------------------------------------------------------- */
typedef struct {
  uint8_t state; /* 0=UNSEEN, 1=CONST, 2=OVER */
  AirType type;
  uint64_t imm;
} AirDirectLat;

static inline int air_dssa_lat_meet(AirDirectLat *dst, AirType ty, uint64_t imm, uint8_t st) {
  if (st == 0 || dst->state == 2) return 0;
  if (st == 2) {
    dst->state = 2; dst->imm = 0; return 1;
  }
  if (dst->state == 0) {
    dst->state = 1; dst->type = ty; dst->imm = imm; return 1;
  }
  if (dst->state == 1 && dst->type == ty && dst->imm == imm) return 0;
  dst->state = 2; dst->imm = 0; return 1;
}

static inline int air_dssa_val_equiv(const AirValue *x, const AirValue *y) {
  return x->op == y->op && x->type == y->type && x->mode == y->mode &&
         x->flags == y->flags && x->form == y->form && x->aux == y->aux && x->imm == y->imm &&
         x->a == y->a && x->b == y->b && x->c == y->c &&
         x->vec_bytes == y->vec_bytes && x->symbol_kind == y->symbol_kind &&
         x->symbol_id == y->symbol_id;
}

/* A comparison of a PHI against a literal can already be decided by
 * predecessor branches. Follow only single-entry jump bridges, and require
 * exactly the incoming SSA value on each path. Parallel arms of one branch
 * are ambiguous here and cannot establish a fact. */
static inline int air_dssa_join_truth(const AirFunction *f, const AirFlow *g,
                                      uint32_t k) {
  const AirBlock *b = &f->block[k];
  if (!k || !g || b->exit != AIR_JNZ || !air_block_nparams(b) ||
      b->result < b->start || b->result >= b->end) return -1;
  const AirValue *cmp = &f->v[b->result];
  uint32_t ps = air_block_param_start(b);
  if (cmp->op != AIR_ICMP || cmp->form != AIR_FORM_REG || cmp->mode ||
      cmp->a < ps || cmp->a >= b->start || f->v[cmp->a].op != AIR_PHI ||
      (unsigned)cmp->aux > AIR_CC_UGE) return -1;
  const AirValue *lit = &f->v[cmp->b];
  if (lit->op != AIR_IMM || lit->aux || lit->symbol_kind || !air_int_width(lit->type))
    return -1;
  int answer = -1;
  for (uint32_t j = g->roff[k]; j < g->roff[k+1]; j++) {
    uint32_t p = g->from[j], dst = k;
    const AirBlock *pred = &f->block[p];
    if (pred->exit != AIR_JMP) return -1;
    uint32_t e = air_block_edge_first(pred);
    if (e >= f->nedges) return -1;
    uint32_t id = f->edge_args[f->edge_arg_off[e] + (cmp->a - ps)];
    for (unsigned depth = 0; pred->exit == AIR_JMP; depth++) {
      if (!p || p == k || depth >= 16 || g->roff[p+1] - g->roff[p] != 1) return -1;
      dst = p;
      p = g->from[g->roff[p]];
      pred = &f->block[p];
    }
    if (p == k || pred->exit != AIR_JNZ || pred->target == air_jnz_false(pred,p)) return -1;
    const AirValue *test = &f->v[pred->result];
    if (test->op != AIR_ICMP || test->form != AIR_FORM_REG || test->mode ||
        test->a != id || !air_dssa_val_equiv(lit, &f->v[test->b])) return -1;
    int truth = pred->target == dst;
    if (test->aux == (int)air_scev_invert_cc((AirCc)cmp->aux)) truth = !truth;
    else if (test->aux != cmp->aux) return -1;
    if (answer >= 0 && answer != truth) return -1;
    answer = truth;
  }
  return answer;
}

static inline int air_dssa_sccp(AirFunction *f, const AirFlow *flow,
                                AirDirectSsaOptStats *st) {
  if (!f || !f->ssa_mode || !f->nb || !f->nv) return 0;
  uint32_t nv = f->nv, nb = f->nb;
  AirDirectLat *lat = (AirDirectLat *)calloc(nv, sizeof *lat);
  uint8_t *blk_exec = (uint8_t *)calloc(nb, 1);
  if (!lat || !blk_exec) { free(lat); free(blk_exec); return 0; }
  blk_exec[0] = 1;

  int changed = 1;
  unsigned iter = 0;
  while (changed && iter++ < 32u) {
    changed = 0;
    for (uint32_t k = 0; k < nb; k++) {
      if (!blk_exec[k]) continue;
      const AirBlock *b = &f->block[k];
      for (uint32_t i = b->start; i < b->end; i++) {
        const AirValue *v = &f->v[i];
        if (v->op == AIR_NOP || lat[i].state == 2) continue;
        if (v->op == AIR_IMM && v->symbol_kind == AIR_SYMBOL_NONE && !v->aux && v->type != AIR_SVEC) {
          unsigned w = air_int_width(v->type);
          if (w == 64u || w == 32u || v->type == AIR_BOOL) {
            uint64_t val = (w == 32u)
                ? (v->type == AIR_I32 ? (uint64_t)(int64_t)(int32_t)v->imm : (uint32_t)v->imm)
                : v->imm;
            changed |= air_dssa_lat_meet(&lat[i], v->type, val, 1);
            continue;
          }
        }
        if (!air_val_is_pure(v) || v->op == AIR_ARG || v->op == AIR_FRAME_ADDR ||
            v->op == AIR_DATA_ADDR || v->op == AIR_SHORT_ADDR || v->op == AIR_LADDR ||
            v->op == AIR_X64_ABS_ADDR32 || v->op == AIR_RESULT || v->form != 0) {
          changed |= air_dssa_lat_meet(&lat[i], v->type, 0, 2);
          continue;
        }
        int ar = air_val_inline_arity(v);
        if (ar <= 0) { changed |= air_dssa_lat_meet(&lat[i], v->type, 0, 2); continue; }
        AirDirectLat lx = lat[v->a];
        AirDirectLat ly = ar >= 2 ? lat[v->b] : (AirDirectLat){0};
        AirDirectLat lz = ar >= 3 ? lat[v->c] : (AirDirectLat){0};
        if (v->op == AIR_SELECT) {
          if (lx.state == 0) continue;
          if (lx.state == 1) {
            AirDirectLat ch = lx.imm ? ly : lz;
            if (ch.state == 0) continue;
            changed |= air_dssa_lat_meet(&lat[i], v->type, ch.imm, ch.state == 1 && ch.type == v->type ? 1 : 2);
          } else if (ly.state == 2 || lz.state == 2) {
            changed |= air_dssa_lat_meet(&lat[i], v->type, 0, 2);
          } else if (ly.state == 1 && lz.state == 1) {
            if (ly.imm == lz.imm && ly.type == v->type && lz.type == v->type)
              changed |= air_dssa_lat_meet(&lat[i], v->type, ly.imm, 1);
            else
              changed |= air_dssa_lat_meet(&lat[i], v->type, 0, 2);
          }
          continue;
        }
        if (lx.state == 0 || (ar >= 2 && ly.state == 0) || (ar >= 3 && lz.state == 0)) continue;
        if (lx.state == 2 || (ar >= 2 && ly.state == 2) || (ar >= 3 && lz.state == 2)) {
          changed |= air_dssa_lat_meet(&lat[i], v->type, 0, 2);
          continue;
        }
        unsigned vw = air_int_width(v->type), xw = air_int_width(lx.type);
        unsigned yw = ar >= 2 ? air_int_width(ly.type) : 0u;
        uint64_t folded = 0;
        int ok = 0;
        if (v->op == AIR_ICMP && (unsigned)v->aux <= AIR_CC_UGE) {
          unsigned cw = (lx.type == AIR_BOOL && ly.type == AIR_BOOL) ? 64u :
                        (xw == yw && (xw == 64u || xw == 32u)) ? xw : 0u;
          if (cw) { folded = air_eval_icmp_width((AirCc)v->aux, cw, lx.imm, ly.imm); ok = 1; }
        } else if (ar == 2 && (vw == 64u || vw == 32u) && xw == vw && yw == vw &&
                   air_eval_bin_width(v->op, vw, lx.imm, ly.imm, 1, &folded)) {
          if (v->type == AIR_I32) folded = (uint64_t)(int64_t)(int32_t)folded;
          ok = 1;
        } else if (ar == 1 && (vw == 64u || v->type == AIR_BOOL) &&
                   (xw == 64u || lx.type == AIR_BOOL) && v->op != AIR_WORD_BUILTIN &&
                   air_eval_un(v->op, v->aux, lx.imm, &folded)) {
          ok = 1;
        }
        changed |= air_dssa_lat_meet(&lat[i], v->type, folded, ok ? 1 : 2);
      }

      /* Propagate along executable outgoing edges into destination PHIs. */
      unsigned ned = 0;
      if (!air_flow_edge_count(f, k, 0, 0, &ned)) continue;
      uint32_t ef = air_block_edge_first(b);
      for (unsigned j = 0; j < ned; j++) {
        if (b->exit == AIR_JNZ && lat[b->result].state == 1) {
          int take_true = lat[b->result].imm != 0;
          if ((int)j != take_true) continue; /* edge 0 = false, edge 1 = true */
        }
        unsigned dst = air_flow_edge_at(f, k, j, NULL, 0);
        if (dst >= nb) continue;
        if (!blk_exec[dst]) { blk_exec[dst] = 1; changed = 1; }
        if (ef != AIR_SSA_NONE && f->edge_arg_off && f->edge_args) {
          uint32_t e = ef + j;
          uint32_t a0 = f->edge_arg_off[e], a1 = f->edge_arg_off[e + 1u];
          uint32_t dps = air_block_param_start(&f->block[dst]);
          for (uint32_t p = 0; p < a1 - a0; p++) {
            uint32_t pid = dps + p;
            uint32_t arg = f->edge_args[a0 + p];
            if (arg == AIR_SSA_NONE || f->v[pid].op == AIR_NOP) continue;
            changed |= air_dssa_lat_meet(&lat[pid], lat[arg].type, lat[arg].imm, lat[arg].state);
          }
        }
      }
    }
  }

  /* A late backedge can still turn an apparent constant into a variant. */
  if (changed) {
    free(lat);
    free(blk_exec);
    return 0;
  }

  /* Evaluate before mutating terminators so every query sees the same CFG. */
  for (uint32_t k = 1; k < nb; k++) {
    if (!blk_exec[k]) continue;
    int truth = air_dssa_join_truth(f, flow, k);
    if (truth < 0) continue;
    uint32_t id = f->block[k].result;
    lat[id] = (AirDirectLat){1, f->v[id].type, (uint64_t)truth};
  }

  /* Materialize folded constants & folded constant JNZ terminators. */
  int any = 0;
  for (uint32_t k = 0; k < nb; k++) {
    if (!blk_exec[k]) continue;
    AirBlock *b = &f->block[k];
    for (uint32_t i = b->start; i < b->end; i++) {
      AirValue *v = &f->v[i];
      if (v->op == AIR_NOP || v->op == AIR_IMM || lat[i].state != 1) continue;
      v->op = AIR_IMM;
      v->a = v->b = v->c = 0;
      v->aux = 0; v->mode = 0; v->form = 0; v->flags = 0;
      v->imm = lat[i].imm;
      any = 1;
      if (st) st->sccp_consts++;
    }
    if (b->exit == AIR_JNZ && lat[b->result].state == 1) {
      int take_true = lat[b->result].imm != 0;
      unsigned dst = take_true ? b->target : air_jnz_false(b, k);
      uint32_t ef = air_block_edge_first(b);
      b->exit = AIR_JMP;
      b->target = dst;
      b->result = 0;
      air_block_clear_jnz_false(b);
      if (ef != AIR_SSA_NONE) {
        /* Point edge_first to the surviving physical edge (ef+1 if true, ef if false). */
        b->edge_first = ef + (uint32_t)take_true;
      }
      any = 1;
      if (st) st->sccp_branches++;
    }
  }

  free(lat);
  free(blk_exec);
  return any;
}

/* ---------------------------------------------------------------------------
 * 2. Dominator-Scoped GVN + Algebraic Identities directly on f->v[]
 * ------------------------------------------------------------------------- */
typedef struct {
  uint32_t key_hash;
  uint32_t val_id;
  uint32_t blk_id;
} AirDirectGvnEnt;

static inline uint32_t air_dssa_hash_val(const AirValue *v) {
  uint64_t h = (uint64_t)v->op * UINT64_C(0x9e3779b97f4a7c15);
  h ^= ((uint64_t)v->flags << 40) ^ ((uint64_t)v->type << 32) ^
       ((uint64_t)v->mode << 16) ^ v->form;
  h = (h ^ v->a) * UINT64_C(0xbf58476d1ce4e5b9);
  h = (h ^ v->b) * UINT64_C(0x94d049bb133111eb);
  h = (h ^ v->c) * UINT64_C(0x9e3779b97f4a7c15);
  h ^= (uint64_t)(uint32_t)v->aux ^ (v->imm * UINT64_C(0x9e3779b97f4a7c15));
  return (uint32_t)(h ^ (h >> 32)) | 1u;
}

static inline uint32_t air_dssa_next_dom(const AirFlow *g, uint32_t k) {
  if (g->child[k] != AIR_FLOW_NONE) return g->child[k];
  while (k && g->next[k] == AIR_FLOW_NONE) k = g->idom[k];
  return k ? g->next[k] : AIR_FLOW_NONE;
}

static inline int air_dssa_gvn(AirFunction *f, const AirFlow *flow,
                               AirDirectSsaOptStats *st) {
  if (!f || !f->ssa_mode || !flow || !flow->idom || !f->nv) return 0;
  AirSsaDefUse du;
  if (!air_ssa_du_build(f, &du)) return 0;
  uint32_t ht_sz = 256u;
  while (ht_sz < f->nv * 2u && ht_sz < (1u << 18)) ht_sz *= 2u;
  AirDirectGvnEnt *ht = (AirDirectGvnEnt *)calloc(ht_sz, sizeof *ht);
  if (!ht) { air_ssa_du_free(&du); return 0; }
  uint32_t mask = ht_sz - 1u;
  int any = 0;

  /* Widen (x + k) before hashing either operand. With a signed no-wrap
   * proof we can reuse the two private rows for sext(x) and a wide literal.
   * Only the literal's use changes sites, from the old add to the new add. */
  for (uint32_t i = 0; i < f->nv; i++) {
    AirValue *sx = &f->v[i];
    if (sx->op != AIR_SEXT || sx->aux != 4 || sx->form != AIR_FORM_REG ||
        sx->mode || air_int_width(sx->type) != 64 || du.uses[sx->a] != 1) continue;
    uint32_t id = sx->a;
    AirValue *add = &f->v[id];
    if (add->op != AIR_ADD || add->mode || add->form != AIR_FORM_REG ||
        !air_val_has_nsw32(add) || du.uses[add->b] != 1) continue;
    uint32_t cid = add->b;
    AirValue *c = &f->v[cid];
    if (c->op != AIR_IMM || c->aux || c->symbol_kind || !air_int_width(c->type)) continue;
    c->imm = (uint64_t)(int64_t)(int32_t)c->imm;
    c->type = sx->type;
    *add = (AirValue){.op=AIR_SEXT, .type=sx->type, .a=add->a, .aux=4, .line=add->line};
    *sx = (AirValue){.op=AIR_ADD, .type=sx->type, .a=id, .b=cid, .line=sx->line};
    du.sites[du.head[cid]].index = i;
    any = 1;
    if (st) st->gvn_identities++;
  }

  /* Complete each definition's substitutions before canonicalizing its
   * users. Numeric block order need not follow the dominator tree. */
  for (uint32_t k = 0; k != AIR_FLOW_NONE; k = air_dssa_next_dom(flow, k)) {
    AirBlock *b = &f->block[k];
    for (uint32_t i = b->start; i < b->end; i++) {
      AirValue *v = &f->v[i];
      if (v->op == AIR_NOP || !air_val_is_pure(v) || v->op == AIR_PHI ||
          v->op == AIR_ARG || v->op == AIR_RESULT ||
          (air_op_meta(v->op).effects & AIR_EFF_MULTI_RES))
        continue;

      /* Intra-block AIR_IMM deduplication only (so identical constants in the same
       * block share an ID for CSE/GVN without creating cross-block IMM live ranges). */
      if (v->op == AIR_IMM) {
        if (!v->symbol_kind && !v->aux && v->type != AIR_SVEC) {
          uint32_t h = air_dssa_hash_val(v);
          uint32_t slot = h & mask;
          uint32_t found = AIR_SSA_NONE;
          for (unsigned probe = 0; probe < 16u; probe++) {
            AirDirectGvnEnt *e = &ht[(slot + probe) & mask];
            if (!e->key_hash) {
              e->key_hash = h; e->val_id = i; e->blk_id = k;
              break;
            }
            if (e->key_hash == h && e->blk_id == k && f->v[e->val_id].op == AIR_IMM &&
                air_dssa_val_equiv(v, &f->v[e->val_id])) {
              found = e->val_id;
              break;
            }
          }
          if (found != AIR_SSA_NONE && air_ssa_du_replace_uses(f, flow, &du, i, found)) {
            air_make_nop(v);
            any = 1;
            if (st) st->gvn_reused++;
          }
        }
        continue;
      }

      /* Canonicalize commutative operands (smaller ID first, or IMM right). */
      if (v->op == AIR_ADD || v->op == AIR_MUL || v->op == AIR_AND ||
          v->op == AIR_OR || v->op == AIR_XOR || v->op == AIR_MIN || v->op == AIR_MAX) {
        if (v->a > v->b && f->v[v->b].op != AIR_IMM) {
          uint32_t tmp = v->a; v->a = v->b; v->b = tmp;
          any = 1;
        }
      }

      /* Algebraic identities: x+0->x, x-0->x, x*1->x, x&x->x, x|x->x, x^x->0, x-x->0, copy->a. */
      uint32_t repl = AIR_SSA_NONE;
      if (v->op == AIR_COPY && f->v[v->a].type == v->type) {
        repl = v->a;
      } else if ((v->op == AIR_ADD || v->op == AIR_SUB || v->op == AIR_OR || v->op == AIR_XOR) &&
                 f->v[v->b].op == AIR_IMM && f->v[v->b].imm == 0 && !f->v[v->b].symbol_kind &&
                 f->v[v->a].type == v->type) {
        repl = v->a;
      } else if (v->op == AIR_MUL && f->v[v->b].op == AIR_IMM && f->v[v->b].imm == 1 &&
                 !f->v[v->b].symbol_kind && f->v[v->a].type == v->type) {
        repl = v->a;
      } else if ((v->op == AIR_AND || v->op == AIR_OR) && v->a == v->b && f->v[v->a].type == v->type) {
        repl = v->a;
      } else if ((v->op == AIR_SUB || v->op == AIR_XOR) && v->a == v->b) {
        v->op = AIR_IMM; v->a = v->b = v->c = 0; v->aux = 0; v->imm = 0; v->flags = 0;
        any = 1;
        if (st) st->gvn_identities++;
        continue;
      }
      if (repl != AIR_SSA_NONE && air_ssa_du_replace_uses(f, flow, &du, i, repl)) {
        air_ssa_du_erase_ex(f, &du, i, 1);
        any = 1;
        if (st) st->gvn_identities++;
        continue;
      }

      /* Peel lossless truth-preserving COPY on SELECT condition:
       * SELECT(COPY(ICMP/FCMP/BOOL), t, f) -> SELECT(ICMP/FCMP/BOOL, t, f). */
      if (v->op == AIR_SELECT && v->a < f->nv && f->v[v->a].op == AIR_COPY) {
        uint32_t ca = f->v[v->a].a;
        if (ca < f->nv && (f->v[ca].op == AIR_ICMP || f->v[ca].op == AIR_FCMP ||
                           f->v[ca].op == AIR_TEST || f->v[ca].type == AIR_BOOL)) {
          if (du.uses[v->a] > 0) du.uses[v->a]--;
          v->a = ca;
          du.uses[ca]++;
          any = 1;
          if (st) st->gvn_identities++;
        }
      }

      /* Dominator-scoped GVN lookup. */
      uint32_t h = air_dssa_hash_val(v);
      uint32_t slot = h & mask;
      uint32_t found = AIR_SSA_NONE;
      for (unsigned probe = 0; probe < 16u; probe++) {
        AirDirectGvnEnt *e = &ht[(slot + probe) & mask];
        if (!e->key_hash) {
          e->key_hash = h; e->val_id = i; e->blk_id = k;
          break;
        }
        if (e->key_hash == h && f->v[e->val_id].op != AIR_NOP &&
            air_dssa_val_equiv(v, &f->v[e->val_id]) &&
            (e->blk_id == k || air_flow_dominates(flow, e->blk_id, k))) {
          found = e->val_id;
          break;
        }
      }
      if (found != AIR_SSA_NONE && air_ssa_du_replace_uses(f, flow, &du, i, found)) {
        air_ssa_du_erase_ex(f, &du, i, 1);
        any = 1;
        if (st) st->gvn_reused++;
      }
    }
    /* Peel redundant truth wrapper on JNZ:
     * JNZ(ICMP([COPY(]cmp[)], 0, NE)) -> JNZ(cmp) and JNZ(COPY(cmp)) -> JNZ(cmp)
     * when cmp already produces 0/1 (AIR_ICMP, AIR_FCMP, AIR_TEST, AIR_BOOL).
     * Lets SELECT and JNZ share a single comparator and flag-producing CMP. */
    if (b->exit == AIR_JNZ && b->result < f->nv) {
      uint32_t cur = b->result;
      const AirValue *rv = &f->v[cur];
      if (rv->op == AIR_ICMP && rv->aux == AIR_CC_NE &&
          rv->a < f->nv && rv->b < f->nv &&
          f->v[rv->b].op == AIR_IMM && f->v[rv->b].imm == 0 && !f->v[rv->b].symbol_kind) {
        uint32_t cand = rv->a;
        if (f->v[cand].op == AIR_COPY && f->v[cand].a < f->nv) cand = f->v[cand].a;
        const AirValue *inner = &f->v[cand];
        if (inner->op == AIR_ICMP || inner->op == AIR_FCMP ||
            inner->op == AIR_TEST || inner->type == AIR_BOOL) {
          b->result = cand;
          any = 1;
          if (st) st->gvn_identities++;
        }
      } else if (rv->op == AIR_COPY && rv->a < f->nv) {
        const AirValue *inner = &f->v[rv->a];
        if (inner->op == AIR_ICMP || inner->op == AIR_FCMP ||
            inner->op == AIR_TEST || inner->type == AIR_BOOL) {
          b->result = rv->a;
          any = 1;
          if (st) st->gvn_identities++;
        }
      }
    }
  }
  free(ht);
  air_ssa_du_free(&du);
  return any;
}

/* ---------------------------------------------------------------------------
 * 3. Linear-time O(V + E) Direct SSA DCE + Trivial & Unused PHI Elimination
 *    Uses AirSsaDefUse maintained use counts and worklist propagation!
 * ------------------------------------------------------------------------- */
typedef struct {
  AirSsaDefUse *du;
  uint32_t *work;
  uint8_t *in_work;
  uint32_t *wtop;
} AirDssaDceCtx;

static inline void air_dssa_dce_dec_cb(uint32_t *slot, AirOperandRole role, void *ctx) {
  AirDssaDceCtx *dc = (AirDssaDceCtx *)ctx;
  (void)role;
  uint32_t u = *slot;
  if (u < dc->du->nv && dc->du->uses[u] > 0) {
    dc->du->uses[u]--;
    if (dc->du->uses[u] == 0 && !dc->in_work[u]) {
      dc->in_work[u] = 1;
      dc->work[(*dc->wtop)++] = u;
    }
  }
}

static inline int air_dssa_dce_and_phis(AirFunction *f, const AirFlow *flow,
                                        AirDirectSsaOptStats *st) {
  if (!f || !f->ssa_mode || !f->nb || !f->nv) return 0;
  AirSsaDefUse du;
  if (!air_ssa_du_build(f, &du)) return 0;
  uint32_t *val_blk = (uint32_t *)malloc(f->nv * sizeof(uint32_t));
  uint32_t *work = (uint32_t *)malloc(f->nv * sizeof(uint32_t));
  uint8_t *in_work = (uint8_t *)calloc(f->nv, 1);
  if (!val_blk || !work || !in_work) {
    free(val_blk); free(work); free(in_work); air_ssa_du_free(&du);
    return 0;
  }
  for (uint32_t i = 0; i < f->nv; i++) val_blk[i] = AIR_SSA_NONE;
  for (uint32_t k = 0; k < f->nb; k++) {
    uint32_t ps = air_block_param_start(&f->block[k]);
    for (uint32_t i = ps; i < f->block[k].end; i++) val_blk[i] = k;
  }

  int any = 0;
  /* 3a. Collapse trivial PHIs in O(E) using AirFlow predecessors & AirSsaDefUse. */
  int phi_changed = 1;
  unsigned pass = 0;
  while (phi_changed && pass++ < 4u) {
    phi_changed = 0;
    for (uint32_t k = 0; k < f->nb; k++) {
      if (flow && !flow->reachable[k]) continue;
      const AirBlock *b = &f->block[k];
      uint32_t ps = air_block_param_start(b);
      uint32_t np = air_block_nparams(b);
      if (!np) continue;
      for (uint32_t col = 0; col < np; col++) {
        uint32_t pid = ps + col;
        if (f->v[pid].op != AIR_PHI) continue;
        if (du.uses[pid] == 0) {
          if (air_ssa_du_erase_phi(f, flow, &du, k, col)) {
            phi_changed = any = 1;
            if (st) st->phis_erased++;
          }
          continue;
        }
        uint32_t same = AIR_SSA_NONE;
        int trivial = 1, saw_edge = 0;
        if (flow && flow->roff && flow->from) {
          uint32_t p0 = flow->roff[k], p1 = flow->roff[k + 1u];
          uint32_t last_p = AIR_SSA_NONE;
          for (uint32_t pi = p0; pi < p1 && trivial; pi++) {
            uint32_t p = flow->from[pi];
            if (p == last_p || p >= f->nb || !flow->reachable[p]) continue;
            last_p = p;
            const AirBlock *pb = &f->block[p];
            uint32_t ef = air_block_edge_first(pb);
            if (ef == AIR_SSA_NONE) continue;
            unsigned ned = 0;
            if (!air_flow_edge_count(f, p, 0, 0, &ned)) continue;
            for (unsigned j = 0; j < ned; j++) {
              if (air_flow_edge_at(f, p, j, NULL, 0) != k) continue;
              saw_edge = 1;
              uint32_t arg = f->edge_args[f->edge_arg_off[ef + j] + col];
              if (arg == pid || arg == AIR_SSA_NONE) continue;
              if (same == AIR_SSA_NONE) same = arg;
              else if (same != arg) { trivial = 0; break; }
            }
          }
        }
        if (trivial && saw_edge && same != AIR_SSA_NONE &&
            air_ssa_du_replace_uses(f, flow, &du, pid, same) &&
            air_ssa_du_erase_phi(f, flow, &du, k, col)) {
          phi_changed = any = 1;
          if (st) st->phis_erased++;
        }
      }
    }
  }

  /* 3b. Worklist-driven O(V + E) backward DCE over instructions and dead PHIs. */
  uint32_t wtop = 0;
  for (uint32_t k = 0; k < f->nb; k++) {
    if (flow && !flow->reachable[k]) continue;
    const AirBlock *b = &f->block[k];
    uint32_t ps = air_block_param_start(b);
    for (uint32_t i = ps; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_NOP) continue;
      if (du.uses[i] == 0 && (v->op == AIR_PHI || !air_val_has_effect(v))) {
        in_work[i] = 1;
        work[wtop++] = i;
      }
    }
  }
  AirDssaDceCtx dctx = {.du = &du, .work = work, .in_work = in_work, .wtop = &wtop};
  while (wtop > 0) {
    uint32_t id = work[--wtop];
    if (du.uses[id] != 0) continue;
    AirValue *v = &f->v[id];
    if (v->op == AIR_NOP) continue;
    if (v->op == AIR_PHI) {
      uint32_t blk = val_blk[id];
      if (blk < f->nb) {
        uint32_t col = id - air_block_param_start(&f->block[blk]);
        /* Erase PHI column and enqueue any incoming edge arg whose use count hits 0. */
        air_make_nop(v);
        if (f->edge_arg_off && f->edge_args && flow && flow->roff && flow->from) {
          uint32_t p0 = flow->roff[blk], p1 = flow->roff[blk + 1u];
          uint32_t last_p = AIR_SSA_NONE;
          for (uint32_t pi = p0; pi < p1; pi++) {
            uint32_t p = flow->from[pi];
            if (p == last_p || p >= f->nb) continue;
            last_p = p;
            const AirBlock *pb = &f->block[p];
            uint32_t ef = air_block_edge_first(pb);
            if (ef == AIR_SSA_NONE) continue;
            unsigned ned = 0;
            if (!air_flow_edge_count(f, p, 0, 0, &ned)) continue;
            for (unsigned j = 0; j < ned; j++) {
              if (air_flow_edge_at(f, p, j, NULL, 0) != blk) continue;
              uint32_t e = ef + j;
              if (e < f->nedges) {
                uint32_t a0 = f->edge_arg_off[e], a1 = f->edge_arg_off[e + 1u];
                if (col < a1 - a0) {
                  uint32_t arg = f->edge_args[a0 + col];
                  f->edge_args[a0 + col] = AIR_SSA_NONE;
                  if (arg < du.nv && du.uses[arg] > 0) {
                    du.uses[arg]--;
                    if (du.uses[arg] == 0 && !in_work[arg]) {
                      in_work[arg] = 1;
                      work[wtop++] = arg;
                    }
                  }
                }
              }
            }
          }
        }
        any = 1;
        if (st) st->phis_erased++;
      }
      continue;
    }
    /* A prefetch is a requested hint without a result or a trapping read. */
    if (air_val_has_effect(v) || v->op == AIR_PREFETCH) continue;
    air_val_walk_uses_mut(f, id, air_dssa_dce_dec_cb, &dctx);
    air_make_nop(v);
    any = 1;
    if (st) st->dce_erased++;
  }

  free(val_blk); free(work); free(in_work);
  air_ssa_du_free(&du);
  return any;
}

/* ---------------------------------------------------------------------------
 * 4. Direct SSA Intra-Block Store-to-Load & Dominated Load Forwarding
 * ------------------------------------------------------------------------- */
static inline int air_dssa_ptrs_disjoint(const AirAaFacts *aa, const AirFunction *f,
                                         uint32_t p1, unsigned w1,
                                         uint32_t p2, unsigned w2) {
  if (!aa || !f || !w1 || !w2) return 0;
  AirAaAccess a1 = {0}, a2 = {0};
  if (!air_aa_wide_addr_access(aa, f, p1, w1, 1, &a1) ||
      !air_aa_wide_addr_access(aa, f, p2, w2, 1, &a2))
    return 0;
  return air_aa_access_disjoint(&a1, &a2);
}

static inline int air_dssa_mem_opt(AirFunction *f, const AirFlow *flow,
                                   const AirAaFacts *aa, AirDirectSsaOptStats *st) {
  if (!f || !f->ssa_mode || !flow || !f->nv) return 0;
  AirSsaDefUse du;
  if (!air_ssa_du_build(f, &du)) return 0;
  int any = 0;
  for (uint32_t k = 0; k < f->nb; k++) {
    if (!flow->reachable[k]) continue;
    const AirBlock *b = &f->block[k];
    /* Track recent non-volatile loads/stores in block k for exact-address forwarding. */
    enum { WIN = 32 };
    uint32_t addr_id[WIN], val_id[WIN];
    int aux_k[WIN];
    uint8_t from_store[WIN];
    unsigned nrec = 0;
    for (uint32_t i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_NOP) continue;
      /* Plain scalar register accesses use imm for alias tags. Only
       * forward on identical address values, across no opaque accesses. */
      if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) || v->access_id ||
          (v->op != AIR_STORE && (air_op_meta(v->op).effects &
              (AIR_EFF_WRITE_MEM | AIR_EFF_BARRIER | AIR_EFF_ORDERED)))) {
        nrec = 0;
        continue;
      }
      if (v->op == AIR_STORE) {
        if (v->mode || v->form != AIR_FORM_REG) {
          nrec = 0;
          continue;
        }
        /* Invalidate any tracked entry that may alias this store. */
        unsigned keep = 0;
        for (unsigned r = 0; r < nrec; r++) {
          if (addr_id[r] == v->a) continue; /* overwritten below */
          if (air_dssa_ptrs_disjoint(aa, f, addr_id[r], (unsigned)(aux_k[r] & 15),
                                     v->a, (unsigned)(v->aux & 15))) {
            addr_id[keep] = addr_id[r]; val_id[keep] = val_id[r];
            aux_k[keep] = aux_k[r];
            from_store[keep] = from_store[r];
            keep++;
          }
        }
        nrec = keep;
        if (nrec < WIN) {
          addr_id[nrec] = v->a; val_id[nrec] = v->b;
          aux_k[nrec] = v->aux & 63;
          from_store[nrec] = 1;
          nrec++;
        }
      } else if (v->op == AIR_LOAD) {
        if (v->mode || v->form != AIR_FORM_REG) continue;
        int matched = 0;
        for (unsigned r = nrec; r-- > 0;) {
          unsigned lw = (unsigned)(v->aux & 15);
          unsigned sw = (unsigned)(aux_k[r] & 15);
          if (addr_id[r] == v->a &&
              f->v[val_id[r]].type == v->type) {
            int exact_ok = 0;
            if (!from_store[r]) {
              /* Load-to-load: width and sign-extension mode must match exactly. */
              exact_ok = aux_k[r] == v->aux;
            } else if (sw == lw) {
              /* Store-to-load: only forward raw stored value without truncation or
               * sign-extension when the value's full bit-width equals storage width
               * (and signedness matches for sub-64-bit integer types). */
              unsigned tb = air_is_float_type(v->type)
                  ? (v->type == AIR_F32 ? 4u : v->type == AIR_F64 ? 8u : 0u)
                  : (air_int_width(v->type) / 8u);
              int load_sext = (v->aux & 16) != 0;
              if (tb && lw == tb) {
                if (air_is_float_type(v->type) || lw == 8u) {
                  exact_ok = 1;
                } else {
                  int ty_signed = air_int_signed(v->type);
                  exact_ok = (load_sext == ty_signed);
                }
              }
            }
            if (exact_ok && air_ssa_du_replace_uses(f, flow, &du, i, val_id[r])) {
              air_ssa_du_erase_ex(f, &du, i, 1);
              any = 1; matched = 1;
              if (st) st->mem_forwarded++;
            }
            break;
          }
        }
        if (!matched && nrec < WIN) {
          addr_id[nrec] = v->a; val_id[nrec] = i;
          aux_k[nrec] = v->aux & 63;
          from_store[nrec] = 0;
          nrec++;
        }
      }
    }
  }
  air_ssa_du_free(&du);
  return any;
}

/* ---------------------------------------------------------------------------
 * 5. Direct SSA Loop-Invariant Code Motion (LICM) via AirLoopInfo
 * ------------------------------------------------------------------------- */
static inline int air_dssa_licm(AirFunction *f, const AirFlow *flow,
                                const AirLoopInfo *li, AirDirectSsaOptStats *st) {
  if (!f || !f->ssa_mode || !flow || !li || !li->nloops || !f->nv) return 0;
  uint32_t *hoist_dst = (uint32_t *)malloc(f->nv * sizeof(uint32_t));
  uint32_t *val_blk = (uint32_t *)malloc(f->nv * sizeof(uint32_t));
  uint8_t *in_loop = (uint8_t *)calloc(f->nb, 1);
  if (!hoist_dst || !val_blk || !in_loop) {
    free(hoist_dst); free(val_blk); free(in_loop);
    return 0;
  }
  for (uint32_t i = 0; i < f->nv; i++) {
    hoist_dst[i] = AIR_SSA_NONE;
    val_blk[i] = AIR_SSA_NONE;
  }
  for (uint32_t k = 0; k < f->nb; k++) {
    uint32_t ps = air_block_param_start(&f->block[k]);
    for (uint32_t i = ps; i < f->block[k].end; i++) val_blk[i] = k;
  }

  unsigned total_hoists = 0;
  for (uint32_t lid = 0; lid < li->nloops; lid++) {
    const AirLoop *lp = &li->loops[lid];
    if (lp->irreducible || lp->preheader == AIR_FLOW_NONE || lp->preheader >= f->nb)
      continue;
    uint32_t pre = lp->preheader;
    if (!air_flow_dominates(flow, pre, lp->header)) continue;
    /* Never hoist into a block whose terminator is not a simple jump/branch. */
    AirExit pex = f->block[pre].exit;
    if (pex != AIR_JMP && pex != AIR_JNZ && pex != AIR_NEXT) continue;

    memset(in_loop, 0, f->nb);
    for (uint32_t bi = 0; bi < lp->block_cnt; bi++) {
      uint32_t b = li->blocks[lp->block_off + bi];
      if (b < f->nb) in_loop[b] = 1;
    }

    /* Match the scalar backend's pressure budget. */
    unsigned budget = f->ncalls ? 4u : 8u;
    int changed = 1;
    while (changed && budget) {
      changed = 0;
      for (uint32_t bi = 0; bi < lp->block_cnt; bi++) {
        uint32_t b = li->blocks[lp->block_off + bi];
        if (b >= f->nb) continue;
        const AirBlock *blk = &f->block[b];
        for (uint32_t i = blk->start; i < blk->end && budget; i++) {
          if (hoist_dst[i] != AIR_SSA_NONE) continue;
          const AirValue *v = &f->v[i];
          /* Only speculate non-trapping integer operations. In particular
           * FP arithmetic can observe a rounding-mode change in the loop. */
          if (!air_int_width(v->type) || v->vec_bytes ||
              v->op == AIR_NOP || v->op == AIR_PHI || v->op == AIR_ARG ||
              v->op == AIR_RESULT || v->op == AIR_IMM || v->op == AIR_FRAME_ADDR ||
              !air_val_is_pure(v) || air_val_may_trap(v) ||
              (air_op_meta(v->op).effects & AIR_EFF_MULTI_RES))
            continue;
          int ar = air_val_inline_arity(v);
          if (ar <= 0) continue;
          uint32_t ops[3] = {v->a, v->b, v->c};
          unsigned move_inputs = 0;
          int inv = 1;
          for (int j = 0; j < ar; j++) {
            uint32_t u = ops[j];
            if (u >= f->nv || !air_int_width(f->v[u].type)) { inv = 0; break; }
            uint32_t ub = (hoist_dst[u] != AIR_SSA_NONE) ? hoist_dst[u] : val_blk[u];
            /* A literal or fixed frame address can move with its first
             * invariant consumer. Keep local-only constants in place. */
            if (ub < f->nb && in_loop[ub] && u < i && hoist_dst[u] == AIR_SSA_NONE &&
                ((f->v[u].op == AIR_IMM && !f->v[u].symbol_kind && !f->v[u].aux) ||
                 f->v[u].op == AIR_FRAME_ADDR)) {
              move_inputs |= 1u << j;
              continue;
            }
            if (ub == pre && hoist_dst[u] == pre && u >= i) { inv = 0; break; }
            if (ub >= f->nb || in_loop[ub] ||
                (ub != pre && !air_flow_dominates(flow, ub, pre))) {
              inv = 0; break;
            }
          }
          if (inv) {
            for (int j = 0; j < ar; j++)
              if (move_inputs & (1u << j)) hoist_dst[ops[j]] = pre;
            hoist_dst[i] = pre;
            total_hoists++;
            budget--;
            changed = 1;
          }
        }
      }
    }
  }

  int applied = 0;
  if (total_hoists && air_ssa_apply_hoists(f, hoist_dst)) {
    applied = 1;
    if (st) st->licm_hoists += total_hoists;
  }
  free(hoist_dst); free(val_blk); free(in_loop);
  return applied;
}

/* ---------------------------------------------------------------------------
 * Unified Direct SSA Mid-End Pipeline Entry Point
 * ------------------------------------------------------------------------- */
static inline int air_direct_ssa_optimize_ex(AirFunction *f, AirPassState *ps,
                                             AirDirectSsaOptStats *st_out,
                                             int enable_licm) {
  if (!f || !f->ssa_mode || !f->nb) return 0;
  AirDirectSsaOptStats st = {0};
  AirPassState local_ps;
  int owned_ps = 0;
  if (!ps) {
    air_pass_state_init(&local_ps, f);
    ps = &local_ps;
    owned_ps = 1;
  }
  int total_changed = 0;
  for (unsigned round = 0; round < 2u; round++) {
    AirFlow *flow = air_ps_flow_mode(ps, 0);
    if (!flow || !flow->idom) break;
    int rchg = 0;
    if (air_dssa_sccp(f, flow, &st)) {
      rchg = 1;
      air_pass_invalidate(ps, AIR_MUT_CFG | AIR_MUT_VALUES);
      flow = air_ps_flow_mode(ps, 0);
      if (!flow || !flow->idom) break;
    }
    if (air_dssa_gvn(f, flow, &st)) rchg = 1;
    const AirAaFacts *aa = air_ps_aa(ps);
    if (air_dssa_mem_opt(f, flow, aa, &st)) rchg = 1;
    const AirLoopInfo *li = enable_licm ? air_ps_loops(ps) : NULL;
    if (li && li->nloops && air_dssa_licm(f, flow, li, &st)) {
      rchg = 1;
      air_pass_invalidate(ps, AIR_MUT_VALUES);
      flow = air_ps_flow_mode(ps, 0);
      if (!flow || !flow->idom) break;
    }
    if (air_dssa_dce_and_phis(f, flow, &st)) rchg = 1;
    if (rchg) {
      total_changed = 1;
      air_pass_invalidate(ps, AIR_MUT_VALUES | AIR_MUT_MEM);
    } else {
      break;
    }
  }

  /* Compact tombstones and unreachable blocks ONCE via shared air_ssa_compact_ex(). */
  AirFlow *flow = air_ps_flow_mode(ps, 0);
  if (flow) {
    uint8_t *dead_blk = NULL;
    unsigned n_unreach = 0;
    for (uint32_t k = 0; k < f->nb; k++)
      if (!flow->reachable[k]) n_unreach++;
    if (n_unreach) {
      dead_blk = (uint8_t *)calloc(f->nb, 1);
      if (dead_blk) {
        for (uint32_t k = 0; k < f->nb; k++)
          if (!flow->reachable[k]) dead_blk[k] = 1;
      }
    }
    int compact = total_changed || dead_blk;
    for (uint32_t i = 0; !compact && i < f->nv; i++)
      compact = (f->v[i].op == AIR_NOP);
    if (compact) {
      if (air_ssa_compact_ex(f, dead_blk, NULL, NULL, NULL)) {
        if (dead_blk) st.blocks_pruned += n_unreach;
        total_changed = 1;
        air_pass_invalidate(ps, dead_blk ? AIR_MUT_ALL : AIR_MUT_VALUES);
      }
    }
    free(dead_blk);
  }
  if (owned_ps) air_pass_state_dispose(&local_ps);
  if (st_out) *st_out = st;
  return total_changed;
}

static inline int air_direct_ssa_optimize(AirFunction *f, AirPassState *ps,
                                          AirDirectSsaOptStats *st_out) {
  return air_direct_ssa_optimize_ex(f, ps, st_out, 1);
}
