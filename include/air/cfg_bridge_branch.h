/* Checked extension of the direct edge test to one nonempty bridge. */
#pragma once
#include "cfg_slot_join.h"

typedef struct {
  const AirFunction *owner;
  AirCfgEdgeFact first,through,chosen;
  AirEdgeTest earlier,later;
  unsigned source_result,later_result,source_target,later_target,slot;
  AirType type;
} AirCfgBridgeBranch;

static inline bool air_cfg_bridge_branch_test_equal(AirEdgeTest a,AirEdgeTest b) {
  return a.id==b.id && a.mask==b.mask && a.family==b.family && a.imm==b.imm && a.width==b.width;
}

static inline bool air_cfg_bridge_outside_cycles(const AirCfg *cfg,uint64_t region) {
  uint64_t loops=cfg->headers;
  while (loops)
    if (cfg->members[air_cfg_take(&loops)]&region) return false;
  return true;
}

/* Source arm -> nonempty bridge -> later branch. The analysis is the same
 * immutable, effect-gated graph as an explicit checked slot join. Neither
 * nonempty block is skipped or copied. Only the later JNZ is resolved. */
static inline bool air_cfg_prove_bridge_branch(const AirCfgSlotJoinGraph *g,unsigned source,
                                                AirCfgEdgeKind arm,AirCfgBridgeBranch *out) {
  if (!g || !g->owner || !out || source>=g->owner->nb ||
      (arm!=AIR_CFG_EDGE_TAKEN && arm!=AIR_CFG_EDGE_NOT_TAKEN))
    return false;
  const AirFunction *f=g->owner;
  const AirBlock *src=&f->block[source];
  if (src->exit!=AIR_JNZ) return false;

  unsigned via=arm==AIR_CFG_EDGE_TAKEN?src->target:air_jnz_false(src,source);
  AirCfgEdgeFact first,through,chosen;
  if (!via || !air_cfg_query_edge(f,&g->cfg,source,via,&first) || first.kind!=arm ||
      first.backedge || g->pred[via]!=air_cfg_bit(source))
    return false;
  const AirBlock *mid=&f->block[via];
  if (mid->start==mid->end || (mid->exit!=AIR_NEXT && mid->exit!=AIR_JMP)) return false;
  unsigned dst=mid->exit==AIR_NEXT?via+1:mid->target;
  if (!dst || !air_cfg_query_edge(f,&g->cfg,via,dst,&through) || through.backedge ||
      g->pred[dst]!=air_cfg_bit(via))
    return false;
  if (!air_cfg_bridge_outside_cycles(&g->cfg,air_cfg_bit(source)|air_cfg_bit(via)|air_cfg_bit(dst)))
    return false;
  const AirBlock *end=&f->block[dst];
  if (end->exit!=AIR_JNZ || end->target==air_jnz_false(end,dst)) return false;

  AirEdgeTest earlier,later;
  if (!air_edge_test(f,src,&earlier) || !air_edge_test(f,end,&later)) return false;
  const AirValue *first_read=&f->v[earlier.id], *last_read=&f->v[later.id];
  if (air_int_width(first_read->type)<32 || first_read->type!=last_read->type ||
      first_read->imm!=last_read->imm)
    return false;
  unsigned slot=(unsigned)first_read->imm;
  /* The graph gate precludes addressing a virtual slot. In production
   * it can retain validated volatile scalar memory ops, which stay in
   * place and cannot change this slot. Only VSET can change its value. */
  if (!air_edge_slot_unchanged(f,earlier.id+1,src->end,slot) ||
      !air_edge_slot_unchanged(f,mid->start,mid->end,slot) ||
      !air_edge_slot_unchanged(f,end->start,later.id,slot))
    return false;
  bool does_work=false;
  for (unsigned i=mid->start;i<mid->end;i++)
    does_work|=f->v[i].op==AIR_VSET;
  if (!does_work) return false; /* Do not duplicate the empty forwarding rule. */

  AirEdgeTest observed=earlier;
  if (arm==AIR_CFG_EDGE_NOT_TAKEN) observed.mask^=7;
  unsigned outcomes=air_edge_outcomes(&observed,&later);
  unsigned hits=outcomes&later.mask;
  if (!outcomes || (hits && hits!=outcomes) ||
      !air_cfg_query_edge(f,&g->cfg,dst,hits?end->target:air_jnz_false(end,dst),&chosen) || chosen.backedge)
    return false;

  *out=(AirCfgBridgeBranch){.owner=f,.first=first,.through=through,.chosen=chosen,
    .earlier=earlier,.later=later,.source_result=src->result,.later_result=end->result,
    .source_target=src->target,.later_target=end->target,.slot=slot,.type=first_read->type};
  return true;
}

static inline bool air_cfg_commit_bridge_branch_mode(AirFunction *f,const AirCfgBridgeBranch *p,
                                                      bool retain_volatile) {
  AirCfgSlotJoinGraph g;
  AirCfgBridgeBranch now;
  if (!p || p->owner!=f || !air_cfg_open_slot_join_graph_mode(f,&g,retain_volatile) ||
      !air_cfg_prove_bridge_branch(&g,p->first.from,p->first.kind,&now) ||
      !air_cfg_edge_equal(now.first,p->first) || !air_cfg_edge_equal(now.through,p->through) ||
      !air_cfg_edge_equal(now.chosen,p->chosen) || now.slot!=p->slot || now.type!=p->type ||
      !air_cfg_bridge_branch_test_equal(now.earlier,p->earlier) ||
      !air_cfg_bridge_branch_test_equal(now.later,p->later) ||
      now.source_result!=p->source_result || now.later_result!=p->later_result ||
      now.source_target!=p->source_target || now.later_target!=p->later_target)
    return false;
  AirBlock *b=&f->block[now.chosen.from];
  unsigned chosen_dst = now.chosen.to;
  b->exit = (chosen_dst == now.chosen.from + 1) ? AIR_NEXT : AIR_JMP;
  b->target = (b->exit == AIR_NEXT) ? 0 : chosen_dst;
  b->result=0;
  air_block_clear_jnz_false(b);
  return true;
}

static inline bool air_cfg_commit_bridge_branch(AirFunction *f,const AirCfgBridgeBranch *p) {
  return air_cfg_commit_bridge_branch_mode(f,p,false);
}

#define AIR_REWRITE_CFG_BRIDGE_BRANCH 1
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_cfg_optin.h>
#else
#include "bootstrap/rewrite_cfg_optin.h"
#endif
#undef AIR_REWRITE_CFG_BRIDGE_BRANCH
