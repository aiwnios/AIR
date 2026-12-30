/* Merge one redundant PHI incoming edge into an empty bridge. This is an
 * explicit checked PHI rewrite, not a new SSA representation. */
#pragma once
#include "cfg_phi_operands.h"

typedef struct {
  const AirFunction *owner;
  AirCfgPhiOperands operands; /* Exact predecessor rows at head/read. */
  AirCfgEdgeFact from_edge, bridge_edge;
  unsigned head, read, slot, from, bridge, value;
  AirType type;
  AirExit old_exit;
  unsigned old_target;
  uint64_t old_pred_head, old_pred_bridge;
} AirCfgPhiMerge;

/* The empty bridge must transfer the slot unchanged from every one of its
 * predecessors, and the retargeted edge must deliver exactly the value the
 * bridge already delivers. Both arms then still reach head with that value. */
static inline bool air_cfg_prove_phi_merge(const AirFunction *f, unsigned head,
                                           unsigned read, unsigned from,
                                           unsigned bridge, AirCfgPhiMerge *out) {
  AirCfgSlotJoinGraph g;
  AirCfgPhiOperands p;
  if (!out || !f || !f->block || !f->v || head >= f->nb || from >= f->nb ||
      bridge >= f->nb || read >= f->nv ||
      from == bridge || from == head || bridge == head ||
      !air_cfg_open_slot_join_graph(f, &g) ||
      !air_cfg_query_phi_operands(f, head, read, &p))
    return false;
  const AirCfgPhiOperand *a = air_cfg_phi_operand_at(&p, from);
  const AirCfgPhiOperand *b = air_cfg_phi_operand_at(&p, bridge);
  if (!a || !b || a->value != b->value || a->type != b->type) return false;
  /* Retargeting only the taken arm of a JNZ cannot remove an implicit
   * fallthrough edge that still reaches head. */
  if (f->block[from].exit == AIR_JNZ && air_jnz_false(&f->block[from], from) == head) return false;
  const AirBlock *bb = &f->block[bridge];
  if (bb->start != bb->end || (bb->exit != AIR_JMP && bb->exit != AIR_NEXT))
    return false;
  unsigned through = bb->exit == AIR_NEXT ? bridge + 1 : bb->target;
  if (through != head) return false; /* exact single exit into the join */
  AirCfgEdgeFact from_edge, bridge_edge;
  if (!air_cfg_query_edge(f, &g.cfg, from, head, &from_edge) ||
      (from_edge.kind != AIR_CFG_EDGE_JUMP && from_edge.kind != AIR_CFG_EDGE_TAKEN) ||
      !air_cfg_query_edge(f, &g.cfg, bridge, head, &bridge_edge))
    return false;
  /* Retargeting must not close a cycle: bridge may not dominate from, and
   * head may not already feed back into bridge in a 2-block cycle. */
  if (air_cfg_dominator_chain(&g.cfg, from) & air_cfg_bit(bridge)) return false;
  if (g.pred[bridge] & air_cfg_bit(head)) return false;
  uint64_t work = g.pred[bridge];
  if (!work) return false;
  while (work) {
    unsigned q = air_cfg_take(&work);
    AirCfgEdgeFact qe;
    AirCfgSlotInput input;
    if (!air_cfg_query_edge(f, &g.cfg, q, bridge, &qe) ||
        !air_cfg_trace_phi_input(&g, qe, (unsigned)f->v[read].imm, &input) ||
        input.value != b->value || input.type != b->type)
      return false;
  }
  *out = (AirCfgPhiMerge){.owner = f, .operands = p, .from_edge = from_edge,
                          .bridge_edge = bridge_edge, .head = head, .read = read,
                          .slot = p.slot, .from = from, .bridge = bridge,
                          .value = b->value, .type = b->type,
                          .old_exit = f->block[from].exit,
                          .old_target = f->block[from].target,
                          .old_pred_head = g.pred[head],
                          .old_pred_bridge = g.pred[bridge]};
  return true;
}

/* Recompute the exact rows and edges, then retarget one explicit arm. The
 * source terminator may become degenerate (both arms to the bridge); the
 * ordinary jump threading canonicalizes that later. */
static inline bool air_cfg_commit_phi_merge(AirFunction *f,
                                            const AirCfgPhiMerge *old) {
  AirCfgPhiMerge now;
  if (!old || old->owner != f || !f ||
      !air_cfg_prove_phi_merge(f, old->head, old->read, old->from, old->bridge, &now) ||
      !air_cfg_same_phi_operands(&now.operands, &old->operands) ||
      !air_cfg_edge_equal(now.from_edge, old->from_edge) ||
      !air_cfg_edge_equal(now.bridge_edge, old->bridge_edge) ||
      now.value != old->value || now.type != old->type ||
      now.old_exit != old->old_exit || now.old_target != old->old_target ||
      now.old_pred_head != old->old_pred_head ||
      now.old_pred_bridge != old->old_pred_bridge)
    return false;
  AirBlock *b = &f->block[now.from];
  b->target = now.bridge;
  AirCfg cfg;
  uint64_t pred[AIR_CFG_MAX_BLOCKS];
  bool ok = (f->skip_verify || air_valid(f)) && air_cfg_analyze_predecessors(f, &cfg, pred) &&
            pred[now.head] == (now.old_pred_head & ~air_cfg_bit(now.from)) &&
            pred[now.bridge] == (now.old_pred_bridge | air_cfg_bit(now.from));
  if (!ok) {
    f->block[now.from].exit = now.old_exit;
    f->block[now.from].target = now.old_target;
  }
  return ok;
}

#define AIR_REWRITE_CFG_PHI_MERGE 1
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_cfg_optin.h>
#else
#include "bootstrap/rewrite_cfg_optin.h"
#endif
#undef AIR_REWRITE_CFG_PHI_MERGE
