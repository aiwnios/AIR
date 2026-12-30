/* One checked edge split: append an empty bridge block on one explicit arm
 * into a real join. Uses AirBlockStore for O(1) bridge insertion and clean
 * explicit-false AIR_JNZ handling. Explicit entry point, not part of the
 * default optimizer. */
#pragma once
#include "cfg_edge_transfer.h"
#include "block_store.h"

enum { AIR_CFG_SPLIT_VALUES = 16384 };

typedef struct {
  const AirFunction *owner;
  AirCfgEdgeFact edge;   /* The exact src -> dst edge being split. */
  unsigned bridge;       /* Appended block, always the old f->nb. */
  AirExit old_exit;
  unsigned old_target;
  unsigned old_target_false;
  uint8_t old_flags;
  uint64_t old_pred_dst;
} AirCfgEdgeSplit;

/* Any explicit target arm (including explicit-false 2-target AIR_JNZ) can
 * move without renumbering; legacy implicit fallthrough NOT_TAKEN arms stay
 * declined. The destination must already be a join. */
static inline bool air_cfg_prove_edge_split(const AirFunction *f, unsigned src,
                                            unsigned dst, AirCfgEdgeSplit *out) {
  AirCfg cfg;
  uint64_t pred[AIR_CFG_MAX_BLOCKS];
  if (!out || !f || !f->block || !f->v || !f->nb ||
      f->nb >= AIR_CFG_MAX_BLOCKS || f->nb >= AIR_MAX_BLOCKS ||
      f->nv > AIR_CFG_SPLIT_VALUES || f->nasms || f->npins ||
      f->nswitches || f->nswitch_cases || f->block_counts || f->branch_prob ||
      f->e2k_blocks || f->e2k_stats || (!f->skip_verify && !air_valid(f)) ||
      !air_cfg_analyze_predecessors(f, &cfg, pred))
    return false;
  for (unsigned k = 0; k < f->nb; k++)
    if (f->block[k].exit == AIR_JMPI) return false;
  if (src >= f->nb || dst >= f->nb || src == dst) return false;
  /* A switch exit stores a table index in target, not a single block ID. */
  if (f->block[src].exit == AIR_SWITCH) return false;
  AirCfgEdgeFact edge;
  if (!air_cfg_query_edge(f, &cfg, src, dst, &edge)) return false;
  if (edge.kind == AIR_CFG_EDGE_NOT_TAKEN &&
      !(f->block[src].flags & AIR_BLOCK_EXPLICIT_FALSE))
    return false;
  uint64_t incoming = pred[dst];
  if (!incoming || !(incoming & (incoming - 1))) return false;
  *out = (AirCfgEdgeSplit){.owner = f, .edge = edge, .bridge = f->nb,
                           .old_exit = f->block[src].exit,
                           .old_target = f->block[src].target,
                           .old_target_false = f->block[src].target_false,
                           .old_flags = f->block[src].flags,
                           .old_pred_dst = incoming};
  return true;
}

/* Revalidate the exact edge and join, split via AirBlockStore, and confirm
 * the resulting topology or roll back cleanly. */
static inline bool air_cfg_commit_edge_split(AirFunction *f,
                                             const AirCfgEdgeSplit *old) {
  AirCfgEdgeSplit now;
  if (!old || old->owner != f || !f ||
      !air_cfg_prove_edge_split(f, old->edge.from, old->edge.to, &now) ||
      now.bridge != old->bridge || now.old_exit != old->old_exit ||
      now.old_target != old->old_target ||
      now.old_target_false != old->old_target_false ||
      now.old_flags != old->old_flags ||
      now.old_pred_dst != old->old_pred_dst ||
      !air_cfg_edge_equal(now.edge, old->edge))
    return false;
  unsigned src = now.edge.from, dst = now.edge.to, bridge = now.bridge;
  int is_false_arm = now.edge.kind == AIR_CFG_EDGE_NOT_TAKEN;
  if (!f->bcap) return false;
  AirBlockStore bs;
  if (!air_bstore_from_fn(&bs, f)) return false;
  uint32_t nb_id = air_bstore_split_edge(&bs, src, dst, is_false_arm);
  int committed = (nb_id == bridge) && air_bstore_commit_to_fn(&bs, f);
  air_bstore_free(&bs);
  if (!committed) return false;

  AirCfg cfg;
  uint64_t pred[AIR_CFG_MAX_BLOCKS];
  bool ok = (f->skip_verify || air_valid(f)) && air_cfg_analyze_predecessors(f, &cfg, pred) &&
            pred[bridge] == air_cfg_bit(src) &&
            pred[dst] == ((now.old_pred_dst & ~air_cfg_bit(src)) | air_cfg_bit(bridge));
  if (!ok) {
    /* Restore the only fields this edit changed. The grown block array and
     * its capacity may stay; nb and the source arm are exactly as before. */
    f->nb = bridge;
    f->block[src].exit = now.old_exit;
    f->block[src].target = now.old_target;
    f->block[src].target_false = now.old_target_false;
    f->block[src].flags = now.old_flags;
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
