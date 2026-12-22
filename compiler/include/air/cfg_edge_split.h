/* One checked edge split: append an empty bridge block on one explicit arm
 * into a real join. Explicit entry point, not part of the default optimizer. */
#pragma once
#include "cfg_edge_transfer.h"

enum { AIR_CFG_SPLIT_VALUES = 1024 };

typedef struct {
  const AirFunction *owner;
  AirCfgEdgeFact edge;   /* The exact src -> dst edge being split. */
  unsigned bridge;       /* Appended block, always the old f->nb. */
  AirExit old_exit;
  unsigned old_target;
  uint64_t old_pred_dst;
} AirCfgEdgeSplit;

/* Only an explicit target arm can move: a JNZ fallthrough is implicit in
 * block numbering and would need renumbering. The destination must already
 * be a join, so the new edge is inserted into a real multi-predecessor set. */
static inline bool air_cfg_prove_edge_split(const AirFunction *f, unsigned src,
                                            unsigned dst, AirCfgEdgeSplit *out) {
  AirCfg cfg;
  uint64_t pred[AIR_CFG_MAX_BLOCKS];
  if (!out || !f || !f->block || !f->v || !f->nb ||
      f->nb >= AIR_CFG_MAX_BLOCKS || f->nb >= AIR_MAX_BLOCKS ||
      f->nv > AIR_CFG_SPLIT_VALUES || f->nasms || f->npins ||
      f->nswitches || f->nswitch_cases || f->block_counts || f->branch_prob ||
      f->e2k_blocks || f->e2k_stats || !air_valid(f) ||
      !air_cfg_analyze_predecessors(f, &cfg, pred))
    return false;
  for (unsigned k = 0; k < f->nb; k++)
    if (f->block[k].exit == AIR_JMPI) return false;
  if (src >= f->nb || dst >= f->nb || src == dst) return false;
  /* A switch exit stores a table index in target, not a single block ID. */
  if (f->block[src].exit == AIR_SWITCH) return false;
  AirCfgEdgeFact edge;
  if (!air_cfg_query_edge(f, &cfg, src, dst, &edge)) return false;
  if (edge.kind == AIR_CFG_EDGE_NOT_TAKEN) return false;
  uint64_t incoming = pred[dst];
  if (!incoming || !(incoming & (incoming - 1))) return false;
  *out = (AirCfgEdgeSplit){.owner = f, .edge = edge, .bridge = f->nb,
                           .old_exit = f->block[src].exit,
                           .old_target = f->block[src].target,
                           .old_pred_dst = incoming};
  return true;
}

/* Revalidate the exact edge and join, append the bridge, and retarget only
 * that arm. A fresh predecessor/dominance analysis must confirm the proposed
 * topology or the edit is rolled back. */
static inline bool air_cfg_commit_edge_split(AirFunction *f,
                                             const AirCfgEdgeSplit *old) {
  AirCfgEdgeSplit now;
  if (!old || old->owner != f || !f ||
      !air_cfg_prove_edge_split(f, old->edge.from, old->edge.to, &now) ||
      now.bridge != old->bridge || now.old_exit != old->old_exit ||
      now.old_target != old->old_target || now.old_pred_dst != old->old_pred_dst ||
      !air_cfg_edge_equal(now.edge, old->edge))
    return false;
  unsigned src = now.edge.from, dst = now.edge.to, bridge = now.bridge;
  if (f->bcap < bridge + 1) {
    AirBlock *grown = (AirBlock *)realloc(f->block, (bridge + 1) * sizeof *grown);
    if (!grown) return false;
    f->block = grown;
    f->bcap = bridge + 1;
  }
  AirBlock *from = &f->block[src];
  /* Propagate the source block's line so diagnostics stay anchored to the
   * branch arm that was split. */
  f->block[bridge] = (AirBlock){.start = f->nv, .end = f->nv,
                                .exit = AIR_JMP, .target = dst,
                                .line = from->line};
  f->nb = bridge + 1;
  if (from->exit == AIR_JNZ) from->target = bridge;
  else if (from->exit == AIR_JMP) from->target = bridge;
  else {
    from->exit = AIR_JMP;
    from->target = bridge;
  }

  AirCfg cfg;
  uint64_t pred[AIR_CFG_MAX_BLOCKS];
  bool ok = air_valid(f) && air_cfg_analyze_predecessors(f, &cfg, pred) &&
            pred[bridge] == air_cfg_bit(src) &&
            pred[dst] == ((now.old_pred_dst & ~air_cfg_bit(src)) | air_cfg_bit(bridge));
  if (!ok) {
    /* Restore the only fields this edit changed. The grown block array and
     * its capacity may stay; nb and the source arm are exactly as before. */
    f->nb = bridge;
    f->block[src].exit = now.old_exit;
    f->block[src].target = now.old_target;
  }
  return ok;
}

#define AIR_REWRITE_CFG_EDGE_SPLIT 1
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_cfg_optin.h>
#else
#include "bootstrap/rewrite_cfg_optin.h"
#endif
#undef AIR_REWRITE_CFG_EDGE_SPLIT
