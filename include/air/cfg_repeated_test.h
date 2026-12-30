/* Explicit repeated-test join proof. Includes the shared edge-predicate helpers. */
#pragma once
#include "block_cfg.h"

enum {
  AIR_CFG_REPEATED_TEST_VALUES = 1024,
  AIR_CFG_REPEATED_BRIDGE_HOPS = 8,
  AIR_CFG_REPEATED_BRIDGE_VALUES = 32,
};

typedef struct {
  const AirFunction *owner;
  uint64_t incoming, taken, fallthrough;
  uint8_t bridge_prev[AIR_CFG_MAX_BLOCKS]; /* Predecessor + 1; zero if not traversed. */
  unsigned join, slot, old_target, old_result;
  AirType type;
  AirEdgeTest query;
  unsigned truth;
} AirCfgRepeatedTest;

/* This proof reads only an addressless virtual slot, not a loaded value.
 * Unrelated normal/volatile loads and stores stay in place; no general
 * alias claim is needed. Admit only known ordinary control and a closed
 * list of body operations for which recomputing liveness preserves effects. */
static inline int air_cfg_repeated_test_supported(const AirFunction *f) {
  if (!f || !f->block || !f->v || !f->vars || !f->nb ||
      f->nb>AIR_CFG_MAX_BLOCKS || !f->nv || f->nv>AIR_CFG_REPEATED_TEST_VALUES ||
      !f->nvars || f->nvars>AIR_CFG_REPEATED_TEST_VALUES || f->nasms || f->npins ||
      f->ncalls || f->ncall_args || f->nswitches || f->nswitch_cases ||
      f->has_setjmp || f->x64_gnu_setjmp || f->x64_cfi || f->x64_debug ||
      f->x64_place_raw || f->block_counts || f->branch_prob || f->e2k_blocks ||
      f->e2k_stats || f->bc_fail_fn)
    return 0;
  if (!f->skip_verify && !air_valid(f)) return 0;
  for (unsigned k=0;k<f->nb;k++)
    if (f->block[k].exit==AIR_SWITCH || f->block[k].exit==AIR_JMPI) return 0;
  for (unsigned i=0;i<f->nv;i++) {
    const AirValue *v=&f->v[i];
    if (v->debug_location ||
        (!air_edge_pure(v->op) && v->op!=AIR_VSET &&
         v->op!=AIR_LOAD && v->op!=AIR_STORE && v->op!=AIR_FRAME_ADDR))
      return 0;
  }
  return 1;
}

/* Allow only known pure body operations through an unconditional bridge.
 * We neither assume alias facts nor move the bridge's instructions. In
 * particular a bridge with any slot write, memory access or hidden entry
 * cannot carry an earlier predicate. */
static inline int air_cfg_repeated_test_transparent(const AirFunction *f,
                                                    const AirBlock *b) {
  if (b->end-b->start>AIR_CFG_REPEATED_BRIDGE_VALUES) return 0;
  for (unsigned i=b->start;i<b->end;i++)
    if (!air_edge_pure(f->v[i].op) || air_is_float_type(f->v[i].type)) return 0;
  return 1;
}

/* Each exact reachable join edge contributes its own truth fact: direct
 * from a JNZ, or carried over a bounded chain entered only from that arm.
 * Different dynamic slot definitions are fine; only their outcomes meet. */
static inline int air_cfg_prove_repeated_test(const AirFunction *f, unsigned join,
                                               AirCfgRepeatedTest *out) {
  if (!out || !f || !join || join>=f->nb || !air_cfg_repeated_test_supported(f))
    return 0;
  const AirBlock *b=&f->block[join];
  AirEdgeTest query;
  unsigned j_ft = b->exit == AIR_JNZ ? air_jnz_false(b, join) : f->nb;
  if (b->exit!=AIR_JNZ || j_ft>=f->nb || b->target==j_ft ||
      !air_edge_test(f,b,&query) || !query.mask)
    return 0;
  const AirValue *q=&f->v[query.id];
  if (q->imm>=f->nvars || q->type!=f->vars[q->imm].type ||
      !air_edge_slot_unchanged(f,b->start,query.id,q->imm))
    return 0;
  uint64_t preds[AIR_CFG_MAX_BLOCKS]={0};
  if (!air_cfg_walk_acyclic_impl(f,join,NULL,preds)) return 0;
  uint64_t remaining=preds[join];
  if (!(remaining&(remaining-1))) return 0;

  AirCfgRepeatedTest p={.owner=f,.incoming=remaining,.join=join,.slot=(unsigned)q->imm,
      .old_target=b->target,.old_result=b->result,.type=q->type,.query=query};
  while (remaining) {
    unsigned src=air_cfg_take(&remaining), dst=join, hops=0;
    const AirBlock *from=&f->block[src];
    while (from->exit==AIR_JMP || from->exit==AIR_NEXT) {
      uint64_t prev=preds[src];
      /* Entry also has an implicit incoming edge. The acyclic walk gives
       * every reachable predecessor, even edges to already visited nodes. */
      if (!src || !prev || (prev&(prev-1)) || hops++==AIR_CFG_REPEATED_BRIDGE_HOPS ||
          !air_cfg_repeated_test_transparent(f,from))
        return 0;
      dst=src;
      src=air_cfg_take(&prev);
      p.bridge_prev[dst]=(uint8_t)(src+1);
      from=&f->block[src];
    }
    unsigned src_ft = from->exit == AIR_JNZ ? air_jnz_false(from, src) : UINT_MAX;
    if (from->exit!=AIR_JNZ || from->target==src_ft) return 0;
    int taken=from->target==dst;
    if (!taken && src_ft!=dst) return 0;
    AirEdgeTest fact;
    if (!air_edge_test(f,from,&fact) || !fact.mask) return 0;
    const AirValue *v=&f->v[fact.id];
    if (v->imm!=p.slot || v->type!=p.type ||
        !air_edge_slot_unchanged(f,fact.id+1,from->end,p.slot))
      return 0;
    if (!taken) fact.mask^=7;
    unsigned outcomes=air_edge_outcomes(&fact,&query);
    unsigned hits=outcomes&query.mask;
    if (!outcomes || (hits && hits!=outcomes) ||
        ((p.taken|p.fallthrough) && p.truth!=(hits!=0)))
      return 0;
    p.truth=hits!=0;
    if (taken) p.taken|=air_cfg_bit(src);
    else p.fallthrough|=air_cfg_bit(src);
  }
  *out=p;
  return 1;
}

static inline int air_cfg_commit_repeated_test(AirFunction *f, AirAllocation *a,
                                                 const AirCfgRepeatedTest *p) {
  AirCfgRepeatedTest now;
  /* Recompute topology + facts, not just rows named by the old proof. */
  if (!p || p->owner!=f || !f || !a || !a->last || a->cap<f->nv ||
      !air_cfg_prove_repeated_test(f,p->join,&now) ||
      p->incoming!=now.incoming || p->taken!=now.taken || p->fallthrough!=now.fallthrough ||
      memcmp(p->bridge_prev,now.bridge_prev,sizeof now.bridge_prev) ||
      p->slot!=now.slot || p->type!=now.type || p->old_target!=now.old_target ||
      p->old_result!=now.old_result || p->truth!=now.truth ||
      p->query.id!=now.query.id || p->query.imm!=now.query.imm ||
      p->query.family!=now.query.family || p->query.mask!=now.query.mask)
    return 0;

  AirBlock *b=&f->block[now.join];
  unsigned dst = now.truth ? now.old_target : air_jnz_false(b, now.join);
  b->exit = (dst == now.join + 1) ? AIR_NEXT : AIR_JMP;
  b->target = (b->exit == AIR_NEXT) ? 0 : dst;
  b->result=0;
  air_block_clear_jnz_false(b);
  air_liveness_block(f,a,b);
  return 1;
}

#define AIR_REWRITE_CFG_REPEATED_TEST 1
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_cfg_optin.h>
#else
#include "bootstrap/rewrite_cfg_optin.h"
#endif
#undef AIR_REWRITE_CFG_REPEATED_TEST
